// File input and output of IEEE 1364-2005 17.2: descriptors, reading, writing, positioning.
// ($fscanf and $sscanf: vams/sim/scan.h.)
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
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace vams::sim {

// A file as it was when a run was saved (IEEE 1364-2005 Annex C.8): so long, and a number for what is before its end. Of a
// file that the run has written the contents, too, if they are not large (FileTable::restore).
struct FileState {
  static constexpr uint64_t kKept = uint64_t(16) << 20;
  std::string path;
  uint64_t size = 0, tail = 0;
  bool regular = false;  // (of a pipe or a device there is nothing to say)
  std::string text;      // all of it, or nothing
  static FileState of(const std::string& path, bool written);
  bool stands() const;  // the file still begins so
};

// (Virtual: what the analog half of a mixed design calls, through a pointer: its run-time library,
// which may be in a library of its own, does not need this one.)
class FileTable {
 public:
  static constexpr uint32_t kFdBit = 0x8000'0000u;
  static constexpr int kEof = -1;

  std::function<void(std::string_view)> toStdout;  // channel 0 / descriptor 1
  std::function<void(std::string_view)> toStderr;  // descriptor 2; empty: the process's
  // where relative names are looked up (reads also beside the source)
  std::string workDir, sourceDir;

  virtual ~FileTable() { closeAll(); }
  // $fopen(name): a new mcd channel, 0 when none is free or the file cannot be opened.
  uint32_t openMcd(const std::string& name);
  // The types $fopen takes: r, w or a, then nothing, b, +, +b or b+ (Table 17-7; LRM table 9-24).
  static constexpr bool isType(std::string_view t) {
    if (t.empty() || (t[0] != 'r' && t[0] != 'w' && t[0] != 'a')) return false;
    const std::string_view rest = t.substr(1);
    return rest.empty() || rest == "b" || rest == "+" || rest == "+b" || rest == "b+";
  }
  // $fopen(name, type): a file descriptor, 0 on failure.
  uint32_t open(const std::string& name, const std::string& type);
  // A descriptor (or a channel) for a file that opens when it is first used, or by ready(): the
  // analog half of a mixed design opens files at points that may be evaluated again. `again`, one
  // reserved before, is given back for the same file, or for another one if it was not opened.
  virtual uint32_t reserve(const std::string& name, const std::string& type, bool channel, uint32_t again = 0);
  virtual bool ready(uint32_t fd) { return find(fd) != nullptr; }
  virtual void sync();  // what was written is on the disk
  struct View {
    std::string path;
    size_t pos = 0;
    bool read = false, write = false, append = false, empties = false;  // empties: opening it will empty the file
  };
  virtual bool view(uint32_t fd, View& out);  // the file of one descriptor or channel (not stdout); after sync()
  virtual void close(uint32_t fd);
  void closeAll();
  virtual void write(uint32_t fd, std::string_view text);
  void flush(uint32_t fd);  // fd 0: every file
  bool isOpen(uint32_t fd) const;

  int getc(uint32_t fd);                      // a byte, or kEof
  int ungetc(int c, uint32_t fd);             // c, or kEof
  std::string gets(uint32_t fd, size_t max);  // up to and including a newline; "" at the end or on an error
  int64_t tell(uint32_t fd);                  // -1 on an error
  virtual int seek(uint32_t fd, int64_t offset, int whence);  // 0, or -1 on an error
  bool eof(uint32_t fd);                                      // a read has met the end of the file (17.2.8)
  int error(uint32_t fd, std::string& message);               // 0 when the last operation succeeded
  size_t read(uint32_t fd, uint8_t* dst, size_t n);
  virtual std::string resolve(const std::string& name, bool forRead) const;

  // The open files of a run that is saved, and the log.
  struct Saved {
    struct Open {
      uint32_t id = 0;
      std::string name, type;
      bool isMcd = false;
      int lastError = 0;
      FileState file;
      int64_t at = 0;  // where it was read, or written
      bool atEnd = false;
      int pushed = kEof;  // a character that was given back ($ungetc)
    };
    std::vector<Open> files;
    std::vector<FileState> written;  // every file that it has opened to write, closed or not, and its dumps
    uint32_t nextFd = 3;
    std::string logName;
    bool logOpen = false, logging = false;
    FileState log;
  };
  Saved save();
  // The files as they were then, those of `dumps` too; else why not, and no file has been changed. A state says paths and
  // contents, and it may be old, or somebody else's. So what decides is what this run has done itself:
  //   * a file that it has opened with "w", and so emptied, gets its contents back;
  //   * any other that is written on must begin as it did then, and is shortened to that; one that was empty must be
  //     missing, and is made;
  //   * one that the saved run had closed, and this one has not emptied, is not looked at.
  std::string restore(const Saved& saved, const std::vector<FileState>& dumps);
  void wrote(const std::string& path, bool emptied) { written_[path] |= emptied; }  // somebody has opened it to write
  bool hasWritten(const std::string& path) const { return written_.contains(path); }
  void takeWritten(FileTable& other) { written_ = std::move(other.written_); }  // the run that ends had opened them

  // The VPI view of the mcds (IEEE 1364-2005 27.22-27.26, Verilog-AMS 12.24): with
  // `vpiChannels` set, mcd 2 is the standard error and mcd 4 the log file, and $fopen
  // gives out neither.
  bool vpiChannels = false;
  std::string logName = "vera.log";
  // $log / $nolog (1364-2005 Annex C.6): a copy of the standard output in the log file.
  bool logging = false;
  bool startLog(const std::string* name);           // null: goes on in the current file; false: it cannot be opened
  void toLog(std::string_view text);                // when `logging`
  void takeLog(FileTable& other);                   // the log goes on in another table (a run after $reset)
  uint32_t findMcd(const std::string& name) const;  // the open mcd channel of that file, 0 if none
  bool name(uint32_t fd, std::string& out) const;   // the file of one channel or descriptor
  uint32_t closeMcd(uint32_t mcd);                  // the channels it could not close (0: all closed)

 private:
  struct File {
    uint32_t id = 0;
    std::FILE* f = nullptr;
    std::string name, type = {};  // `type` as $fopen takes it
    bool isMcd = false;
    bool pending = false;  // reserved: opens when it is used
    int lastError = 0;
    int pushed = kEof;  // given back, and not read again yet
  };
  bool opened(File& f);  // opens it if it is reserved
  File* find(uint32_t fd);
  const File* find(uint32_t fd) const;                                    // open, or reserved
  File* input(uint32_t fd) { return fd == kFdBit ? &stdin_ : find(fd); }  // to read and to position
  std::vector<File> files_;
  File stdin_{kFdBit, stdin, "stdin"};  // pre-opened (17.2.1); $fclose leaves it open
  uint32_t nextFd_ = 3;
  std::map<std::string, bool> written_;  // the paths that this run has opened to write: whether that emptied them
  std::FILE* log_ = nullptr;
};

}  // namespace vams::sim
