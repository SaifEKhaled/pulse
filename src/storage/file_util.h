// src/storage/file_util.h

#pragma once

#include <cstddef>
#include <filesystem>
#include <string>
#include <string_view>

namespace pulse::storage {

namespace fs = std::filesystem;

// Throws std::system_error with the path in the message.
[[noreturn]] void throw_errno(const std::string& what, const fs::path& path);

void write_all(int fd, std::string_view data, const fs::path& path);
void pread_all(int fd, char* buf, std::size_t n, std::size_t offset, const fs::path& path);
std::string read_file(const fs::path& path);

void fsync_dir(const fs::path& dir);

// tmp file, fsync, rename over `path`, fsync the directory: readers see the
// old file or the new one, never a partial one, even after a crash.
void write_file_atomic(const fs::path& path, std::string_view data);

}  // namespace pulse::storage
