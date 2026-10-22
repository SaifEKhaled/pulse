// src/line_format.cpp

#include "line_format.h"

#include <algorithm>
#include <charconv>
#include <stdexcept>
#include <vector>

namespace pulse {
namespace {

std::vector<std::string_view> split(std::string_view s) {
    std::vector<std::string_view> out;
    std::size_t i = 0;
    while (i < s.size()) {
        while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r')) ++i;
        std::size_t j = i;
        while (j < s.size() && s[j] != ' ' && s[j] != '\t' && s[j] != '\r') ++j;
        if (j > i) out.push_back(s.substr(i, j - i));
        i = j;
    }
    return out;
}

template <typename T>
T number(std::string_view s, const char* what) {
    T v{};
    const auto [p, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
    if (ec != std::errc() || p != s.data() + s.size())
        throw std::invalid_argument(std::string("bad ") + what + ": " + std::string(s));
    return v;
}

}  // namespace

std::optional<storage::Point> parse_line(std::string_view line) {
    if (const auto hash = line.find('#'); hash != std::string_view::npos) line = line.substr(0, hash);
    const auto f = split(line);
    if (f.empty()) return std::nullopt;
    if (f.size() < 4) throw std::invalid_argument("need: metric job_id timestamp_ns value [tag=value ...]");
    storage::Point p;
    p.metric = f[0];
    if (f[1] != "-") p.job_id = f[1];
    p.timestamp = number<int64_t>(f[2], "timestamp");
    p.value = number<double>(f[3], "value");
    for (std::size_t i = 4; i < f.size(); ++i) {
        const auto eq = f[i].find('=');
        if (eq == std::string_view::npos || eq == 0)
            throw std::invalid_argument("bad tag: " + std::string(f[i]));
        p.tags.emplace(std::string(f[i].substr(0, eq)), std::string(f[i].substr(eq + 1)));
    }
    return p;
}

std::string format_line(const storage::Point& p) {
    char num[64];
    std::string out = p.metric + " " + (p.job_id.empty() ? "-" : p.job_id) + " " +
                      std::to_string(p.timestamp) + " ";
    const auto r = std::to_chars(num, num + sizeof num, p.value);
    out.append(num, r.ptr);
    std::vector<std::pair<std::string, std::string>> tags(p.tags.begin(), p.tags.end());
    std::sort(tags.begin(), tags.end());
    for (const auto& [k, v] : tags) out += " " + k + "=" + v;
    return out;
}

}  // namespace pulse
