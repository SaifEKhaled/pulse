// src/storage/manifest.cpp

#include "manifest.h"

#include "crc32.h"
#include "encoding.h"

#include <stdexcept>

namespace pulse::storage {
namespace {
constexpr std::string_view kMagic = "PMAN0001";
}

void write_manifest(const fs::path& dir, const Manifest& m) {
    std::string out(kMagic);
    enc::put_varint(out, m.flushed_wal);
    enc::put_varint(out, m.next_file);
    enc::put_varint(out, m.segments.size());
    for (const auto& s : m.segments) enc::put_bytes(out, s);
    enc::put_u32(out, crc32(out));
    write_file_atomic(dir / "MANIFEST", out);
}

std::optional<Manifest> read_manifest(const fs::path& dir) {
    const fs::path path = dir / "MANIFEST";
    if (!fs::exists(path)) return std::nullopt;
    const std::string data = read_file(path);
    if (data.size() < kMagic.size() + 4 || data.compare(0, kMagic.size(), kMagic) != 0 ||
        crc32(data.data(), data.size() - 4) != enc::load_u32(data.data() + data.size() - 4))
        throw std::runtime_error("corrupt MANIFEST in " + dir.string());
    enc::Reader r(std::string_view(data).substr(kMagic.size(), data.size() - kMagic.size() - 4));
    Manifest m;
    m.flushed_wal = r.varint();
    m.next_file = r.varint();
    const uint64_t n = r.varint();
    for (uint64_t i = 0; i < n; ++i) m.segments.emplace_back(r.bytes());
    return m;
}

}  // namespace pulse::storage
