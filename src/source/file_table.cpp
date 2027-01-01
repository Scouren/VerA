#include "vams/source/file_table.h"

#include <cerrno>
#include <cstring>
#include <fstream>
#include <sstream>

#include "vams/source/source_manager.h"

namespace vams {
namespace fs = std::filesystem;

FileTable* fileTable = nullptr;

fs::path absolutePath(const fs::path& path) {
  if (fileTable && fileTable->only) return fs::path(fileTable->dir) / path;  // (an absolute `path` stays)
  std::error_code ec;
  fs::path p = fs::absolute(path, ec);
  return ec ? path : p;
}

static std::expected<std::string, std::string> readDisk(const std::string& path) {
  std::error_code ec;
  if (fs::is_directory(path, ec)) return std::unexpected(std::string("is a directory"));
  std::ifstream in(path, std::ios::binary);
  if (!in) return std::unexpected(std::string(std::strerror(errno)));
  std::string text;
  uintmax_t size = fs::file_size(path, ec);
  if (!ec && size < 0x7FFFFFF0u) {                             // a regular file: one read straight into the buffer
    text.reserve(static_cast<size_t>(size) + kSourcePadding);  // (newSegment appends it: no second copy)
    text.resize_and_overwrite(static_cast<size_t>(size), [&](char* p, size_t n) {
      in.read(p, static_cast<std::streamsize>(n));
      return in.gcount();
    });
  } else {  // a pipe or another special file: read until the end
    std::ostringstream ss;
    ss << in.rdbuf();
    text = ss.str();
  }
  return text;
}

std::expected<std::string, std::string> readSource(const std::string& path) {
  if (!fileTable) return readDisk(path);
  const std::lock_guard guard(fileTable->lock);
  auto [it, fresh] = fileTable->files.try_emplace(absolutePath(path).string());
  if (fresh && !fileTable->only) {
    auto text = readDisk(path);
    if (!text) return text;
    it->second = std::move(*text);
  }
  if (!it->second) return std::unexpected(std::string(std::strerror(ENOENT)));
  return *it->second;
}

bool sourceExists(const fs::path& path) {
  std::error_code ec;
  return fileTable ? readSource(path.string()).has_value() : fs::is_regular_file(path, ec);
}

}  // namespace vams
