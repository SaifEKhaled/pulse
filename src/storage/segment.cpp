// src/storage/segment.cpp

#include "segment.h"

#include "crc32.h"
#include "encoding.h"

#include <fcntl.h>
#include <stdexcept>
#include <unistd.h>

namespace pulse::storage {
namespace {

constexpr std::string_view kHead = "PSEG0001";
constexpr std::string_view kTail = "PSEGEND1";
constexpr std::size_t kTrailer = 8 + kTail.size();

[[noreturn]] void corrupt(const fs::path& p, const std::string& why) {
    throw std::runtime_error("corrupt segment " + p.string() + ": " + why);
}

}  // namespace

void write_segment(const fs::path& path, int64_t partition, const std::vector<SeriesData>& series) {
    std::string file(kHead);
    std::string footer;
    enc::put_varint(footer, series.size());
    for (const auto& s : series) {
        if (s.ts.empty() || s.ts.size() != s.values.size())
            throw std::invalid_argument("write_segment: bad series");
        const std::string ts = enc::encode_timestamps(s.ts);
        const std::string vals = enc::encode_values(s.values);
        enc::put_bytes(footer, s.key);
        enc::put_varint(footer, s.ts.size());
        enc::put_svarint(footer, s.ts.front());
        enc::put_svarint(footer, s.ts.back());
        enc::put_varint(footer, file.size());
        enc::put_varint(footer, ts.size());
        enc::put_varint(footer, vals.size());
        enc::put_u32(footer, crc32(vals.data(), vals.size(), crc32(ts)));
        file += ts;
        file += vals;
    }
    enc::put_svarint(footer, partition);
    file += footer;
    enc::put_u32(file, static_cast<uint32_t>(footer.size()));
    enc::put_u32(file, crc32(footer));
    file += kTail;
    write_file_atomic(path, file);
}

std::shared_ptr<const Segment> Segment::open(const fs::path& path) {
    std::shared_ptr<Segment> s(new Segment());
    s->path_ = path;
    s->fd_ = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (s->fd_ < 0) throw_errno("open", path);
    s->size_ = fs::file_size(path);
    if (s->size_ < kHead.size() + kTrailer) corrupt(path, "too short");

    std::string head(kHead.size(), '\0'), trailer(kTrailer, '\0');
    pread_all(s->fd_, head.data(), head.size(), 0, path);
    pread_all(s->fd_, trailer.data(), trailer.size(), s->size_ - kTrailer, path);
    if (head != kHead || trailer.substr(8) != kTail) corrupt(path, "bad magic");
    const uint32_t flen = enc::load_u32(trailer.data());
    const uint32_t fcrc = enc::load_u32(trailer.data() + 4);
    if (flen > s->size_ - kHead.size() - kTrailer) corrupt(path, "bad footer length");
    const uint64_t data_end = s->size_ - kTrailer - flen;
    std::string footer(flen, '\0');
    pread_all(s->fd_, footer.data(), flen, data_end, path);
    if (crc32(footer) != fcrc) corrupt(path, "footer CRC mismatch");

    try {
        enc::Reader r(footer);
        const uint64_t n = r.varint();
        for (uint64_t i = 0; i < n; ++i) {
            SeriesEntry e;
            e.key = r.bytes();
            e.count = r.varint();
            e.min_ts = r.svarint();
            e.max_ts = r.svarint();
            e.offset = r.varint();
            e.ts_len = r.varint();
            e.val_len = r.varint();
            e.crc = r.u32();
            if (e.offset < kHead.size() || e.offset > data_end ||
                e.ts_len + e.val_len > data_end - e.offset)
                corrupt(path, "block out of range");
            s->entries_.push_back(std::move(e));
        }
        s->partition_ = r.svarint();
        if (!r.done()) corrupt(path, "trailing footer bytes");
    } catch (const enc::DecodeError& e) {
        corrupt(path, e.what());
    }
    return s;
}

Segment::~Segment() {
    if (fd_ >= 0) ::close(fd_);
}

void Segment::read(std::size_t i, std::vector<int64_t>& ts, std::vector<double>& values) const {
    const SeriesEntry& e = entries_.at(i);
    std::string buf(e.ts_len + e.val_len, '\0');
    pread_all(fd_, buf.data(), buf.size(), e.offset, path_);
    if (crc32(buf) != e.crc) corrupt(path_, "block CRC mismatch");
    try {
        const std::string_view v(buf);
        ts = enc::decode_timestamps(v.substr(0, e.ts_len), e.count);
        values = enc::decode_values(v.substr(e.ts_len), e.count);
    } catch (const enc::DecodeError& err) {
        corrupt(path_, err.what());
    }
}

}  // namespace pulse::storage
