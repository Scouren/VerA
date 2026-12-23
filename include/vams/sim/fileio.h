// File input and output of IEEE 1364-2005 17.2: descriptors, reading, writing,
// positioning, and the scanning engine of $fscanf / $sscanf.
//
// Descriptors (17.2.1): a multichannel descriptor (mcd) has one bit per channel, bit 0
// being the standard output and bits 1 to 30 files opened by `$fopen(name)`; a file
// descriptor has bit 31 set, 0 to 2 being the standard input, output and error and 3
// upwards files opened by `$fopen(name, type)`. The standard output belongs to the
// caller (the simulator's transcript): write() hands its text to `toStdout`.
#pragma once
#include <cstdint>
#include <cstdio>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "vams/base/logic.h"

namespace vams::sim {

// The transcript of a run ($display and what else goes to the standard output) is kept in
// a string of the caller's. A process that prints one as its standard output (vamsc, a
// generated program) names it: what goes there is let out as it comes, through stdio, so
// a run that is stopped has shown what it did, and a long one does not keep it all. Any
// other string is kept (the analog transcript beside a VPI application: src/run/run.cpp).
void streamTranscript(std::string& standardOutput);   // one for the process; before its threads start
void toTranscript(std::string& to, std::string_view text);
void letOut(std::string& collected);   // written and cleared, if it is the standard output
void flushTranscript();                // out of stdio's buffer as well: before anything goes to the standard error
void printAll(std::string_view text, std::FILE* f);   // any bytes, 0 included

class FileTable {
 public:
  static constexpr uint32_t kFdBit = 0x8000'0000u;
  static constexpr int kEof = -1;

  std::function<void(std::string_view)> toStdout;   // channel 0 / descriptor 1
  std::string workDir, sourceDir;                    // where relative names are looked up (reads also beside the source)

  ~FileTable() { closeAll(); }
  // $fopen(name): a new mcd channel, 0 when none is free or the file cannot be opened.
  uint32_t openMcd(const std::string& name);
  // $fopen(name, type): "r", "w", "a", "rb", "r+", ...: a file descriptor, 0 on failure.
  uint32_t open(const std::string& name, const std::string& type);
  void close(uint32_t fd);
  void closeAll();
  void write(uint32_t fd, std::string_view text);
  void flush(uint32_t fd);       // fd 0: every file
  bool isOpen(uint32_t fd) const;

  int getc(uint32_t fd);                 // a byte, or kEof
  int ungetc(int c, uint32_t fd);        // c, or kEof
  std::string gets(uint32_t fd, size_t max);   // up to and including a newline; "" at the end or on an error
  int64_t tell(uint32_t fd);             // -1 on an error
  int seek(uint32_t fd, int64_t offset, int whence);   // 0, or -1 on an error
  bool eof(uint32_t fd);
  int error(uint32_t fd, std::string& message);   // 0 when the last operation succeeded
  size_t read(uint32_t fd, uint8_t* dst, size_t n);
  std::string resolve(const std::string& name, bool forRead) const;

  // The VPI view of the mcds (IEEE 1364-2005 27.22-27.26, Verilog-AMS 12.24): with
  // `vpiChannels` set, mcd 2 is the standard error and mcd 4 the log file, and $fopen
  // gives out neither.
  bool vpiChannels = false;
  std::string logName = "vamsc.log";
  // $log / $nolog (1364-2005 Annex C.6): a copy of the standard output in the log file.
  bool logging = false;
  bool startLog(const std::string* name);            // null: goes on in the current file; false: it cannot be opened
  void toLog(std::string_view text);                 // when `logging`
  void takeLog(FileTable& other);                    // the log goes on in another table (a run after $reset)
  uint32_t findMcd(const std::string& name) const;   // the open mcd channel of that file, 0 if none
  bool name(uint32_t fd, std::string& out) const;    // the file of one channel or descriptor
  bool file(uint32_t fd, std::string& path, bool& write) const;   // the file a descriptor or channel has open (not stdout), and whether it writes
  uint32_t closeMcd(uint32_t mcd);                   // the channels it could not close (0: all closed)

 private:
  struct File {
    uint32_t id = 0;
    std::FILE* f = nullptr;
    std::string name;
    bool isMcd = false, write = false;
    int lastError = 0;
  };
  File* find(uint32_t fd);
  const File* find(uint32_t fd) const;
  std::vector<File> files_;
  uint32_t nextFd_ = 3;
  std::FILE* log_ = nullptr;
  int stdinError_ = 0;
};

// A source of characters for scanning: a file or a string.
struct CharSource {
  virtual ~CharSource() = default;
  virtual int get() = 0;           // a byte, or FileTable::kEof
  virtual void unget(int c) = 0;
};
struct StringSource final : CharSource {
  std::string_view s;
  size_t pos = 0;
  explicit StringSource(std::string_view t) : s(t) {}
  int get() override { return pos < s.size() ? static_cast<unsigned char>(s[pos++]) : -1; }
  void unget(int c) override {
    if (c >= 0 && pos > 0) --pos;
  }
};

// One converted item of a scan (17.2.4.3).
struct ScanItem {
  char conv = 'd';         // the conversion: b o d h x c s e f g t v m u z
  LogicVec value;          // integer conversions, %c, %s (characters), %u / %z (raw bits)
  double real = 0.0;       // %e %f %g %t
  bool isReal = false;
};
// Scans `src` by `format`. Each conversion that is not suppressed (`%*d`) appends an item;
// `widths[i]`, when given, is the width of the i-th destination (for %u, %z and %s).
// Returns the number of items converted, or FileTable::kEof when the input ended before
// the first conversion.
int scan(CharSource& src, std::string_view format, const std::vector<uint32_t>& widths, std::vector<ScanItem>& items);

}  // namespace vams::sim
