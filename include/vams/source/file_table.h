// Every file the front end reads, through one door: the source, `include, library files and
// maps, netlists, a VPI application's banner. While a program that takes VPI applications is
// compiled (src/run/program_vpi.h) a table records them, and what was looked for and not there; in
// that program the table answers and the disk is not asked, so that it elaborates the
// text it was compiled from wherever it runs. (What a run reads, $readmemh, SDF, $fopen, is not here.)
#pragma once
#include <expected>
#include <filesystem>
#include <map>
#include <mutex>
#include <optional>
#include <string>

namespace vams {

struct FileTable {
  std::map<std::string, std::optional<std::string>> files;   // by absolute name; nothing: there was none
  std::string dir;     // the directory it was compiled in: relative names start there
  bool only = false;   // a program: the disk is not asked
  std::mutex lock;
};
// The process's table: one, as the VPI has one state per process (vpi::Vpi::get). Null: the disk alone.
extern FileTable* fileTable;

std::expected<std::string, std::string> readSource(const std::string& path);   // the error: why it cannot be read
bool sourceExists(const std::filesystem::path& path);
std::filesystem::path absolutePath(const std::filesystem::path& path);

}  // namespace vams
