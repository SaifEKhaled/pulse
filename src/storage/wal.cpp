// src/storage/wal.cpp

#include "wal.h"

#include "crc32.h"
#include "encoding.h"

#include <fcntl.h>
#include <limits>
#include <stdexcept>
#include <unistd.h>

namespace pulse::storage {

WalWriter::WalWriter(fs::path path, bool sync) : path_(std::move(path)), sync_(sync) {
    fd_ = ::open(path_.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    if (fd_ < 0) throw_errno("open", path_);
    // make the new file's directory entry durable too
    fsync_dir(path_.parent_path());
}

WalWriter::~WalWriter() { close(); }

void WalWriter::close() {
    if (fd_ >= 0) ::close(fd_);
    fd_ = -1;
}

void WalWriter::append(std::string_view payload) {
    if (fd_ < 0) throw std::logic_error("WAL is closed");
    if (payload.size() > std::numeric_limits<uint32_t>::max())
        throw std::invalid_argument("WAL record too large");
    std::string frame;
    frame.reserve(8 + payload.size());
    enc::put_u32(frame, static_cast<uint32_t>(payload.size()));
    enc::put_u32(frame, crc32(payload));
    frame.append(payload);
    write_all(fd_, frame, path_);
    if (sync_ && ::fdatasync(fd_) != 0) throw_errno("fdatasync", path_);
}

WalReplay replay_wal(const fs::path& path, const std::function<void(std::string_view)>& apply) {
    const std::string data = read_file(path);
    std::string_view rest = data;
    WalReplay r;
    while (!rest.empty()) {
        if (rest.size() < 8) break;
        const uint32_t len = enc::load_u32(rest.data());
        const uint32_t crc = enc::load_u32(rest.data() + 4);
        if (rest.size() - 8 < len) break;
        const auto payload = rest.substr(8, len);
        if (crc32(payload) != crc) break;
        apply(payload);
        ++r.records;
        rest.remove_prefix(8 + len);
    }
    r.torn_tail = !rest.empty();
    return r;
}

}  // namespace pulse::storage
