// src/storage/series_key.cpp

#include "series_key.h"

#include <algorithm>

namespace pulse::storage {

std::string encode_series_key(const Point& p) {
    std::vector<std::pair<std::string_view, std::string_view>> tags(p.tags.begin(), p.tags.end());
    std::sort(tags.begin(), tags.end());
    std::string out;
    enc::put_bytes(out, p.metric);
    enc::put_bytes(out, p.job_id);
    enc::put_varint(out, tags.size());
    for (const auto& [k, v] : tags) {
        enc::put_bytes(out, k);
        enc::put_bytes(out, v);
    }
    return out;
}

SeriesKey decode_series_key(std::string_view key) {
    enc::Reader r(key);
    SeriesKey k;
    k.metric = r.bytes();
    k.job_id = r.bytes();
    const auto n = r.varint();
    for (uint64_t i = 0; i < n; ++i) {
        std::string name(r.bytes());
        k.tags.emplace_back(std::move(name), std::string(r.bytes()));
    }
    if (!r.done()) throw enc::DecodeError("trailing bytes in series key");
    return k;
}

}  // namespace pulse::storage
