// The persistent object cache: LLVM never runs twice on the same input.
//
//   key    BLAKE3 of the LLVM bitcode that goes into LLVM and of everything else that decides
//          what LLVM makes of it (llvm_compile.cpp: ModuleConfig). Nothing is invalidated in
//          place: another input is another key.
//   value  one record: the hashes and sizes of one or more blobs (object files, bitcode of an
//          LTO module, a linked output), each stored under the hash of its own bytes.
//
//   <dir>/v1/ac/ab/<key>      records (`Kind`: a module, a unit's list of objects, a link, a probed tool)
//   <dir>/v1/cas/cd/<hash>    blobs, raw bytes
//   <dir>/v1/tmp/<pid>.<n>    written here, then renamed into place: a reader never sees half a file
//   <dir>/v1/lto/             lld's own ThinLTO cache (link.cpp)
//   <dir>/v1/stamp            time of the last prune, and its lock
//
// Any number of vamsc processes may share a directory: there is no lock on the path of a
// build; two of them may compile the same module twice, the second write replaces equal
// bytes. An entry that is missing, short or does not have its hash is a miss (and removed).
// No failure of the cache fails a build. See docs/notes/objcache.md.
#pragma once
#include <array>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "vams/backend/codegen.h"

namespace vams::be {

struct Hash256 {
  std::array<uint8_t, 32> bytes{};
  bool operator==(const Hash256&) const = default;
  std::string hex() const;
  std::string_view view() const { return {reinterpret_cast<const char*>(bytes.data()), bytes.size()}; }
};
// BLAKE3 (libLLVM's, llvm-c/blake3.h). Every field is hashed with its length, so that two
// different sequences of fields never hash the same bytes.
class Hasher {
 public:
  Hasher();
  Hasher& field(std::string_view bytes);
  Hash256 finish() const;

 private:
  alignas(8) std::array<unsigned char, 2048> state_;
};
Hash256 hashOf(std::string_view bytes);   // of the bytes alone (the name of a blob)

class ObjectCache {
 public:
  enum class Kind : uint8_t { Module, Unit, Link, Probe, Count_ };
  struct Blob {
    Hash256 hash;
    uint64_t size = 0;
  };

  // The cache of this run, or null (switched off, or no usable directory: `why`).
  static std::unique_ptr<ObjectCache> open(const CacheOptions& options, std::string& why);
  ~ObjectCache();   // prunes, at most once an hour

  // --cache-verify: a hit is compiled again and compared.
  bool verifying() const { return options_.verify; }
  void mismatch(std::string what);
  std::vector<std::string> mismatches() const;

  // The bytes of every blob of the record `key`, or false: a miss (counted).
  bool get(Kind kind, const Hash256& key, std::vector<std::string>& blobs, std::vector<Blob>* refs = nullptr);
  Blob putBlob(std::string_view bytes);
  void putRecord(Kind kind, const Hash256& key, std::span<const Blob> blobs);
  void put(Kind kind, const Hash256& key, std::string_view bytes) {
    Blob b = putBlob(bytes);
    putRecord(kind, key, {&b, 1});
  }

  std::filesystem::path ltoDir() const { return root_ / "lto"; }
  uint64_t limitBytes() const { return options_.maxBytes; }
  std::string statsReport() const;   // --cache-stats: this run's counters, then the directory
  void prune(bool force = false);

 private:
  explicit ObjectCache(CacheOptions options) : options_(std::move(options)) {}
  std::filesystem::path recordPath(const Hash256& key) const;
  std::filesystem::path blobPath(const Hash256& hash) const;
  bool writeFile(const std::filesystem::path& to, std::string_view bytes);

  CacheOptions options_;
  std::filesystem::path root_;   // <dir>/v1
  struct Counter {
    std::atomic<uint64_t> hits{0}, misses{0};
  };
  std::array<Counter, static_cast<size_t>(Kind::Count_)> count_;
  std::atomic<uint64_t> readBytes_{0}, writtenBytes_{0}, damaged_{0}, serial_{0};
  mutable std::mutex mismatchLock_;
  std::vector<std::string> mismatches_;
};

// What identifies the machine code of a loaded program or library: the GNU build id of the
// object that holds `address`, else its path, size and modification time.
std::string imageIdentity(const void* address);
// A file by path, size and modification time (a tool or a system library).
std::string fileIdentity(const std::filesystem::path& path);

}  // namespace vams::be
