// vams_ctx as C++ sees it: the state behind the `vams_sys_*` functions of
// runtime/vams_sim.h. C code and compiled models hold only the pointer; the reference
// interpreter and the tests read the fields.
//
// Part of `vamssim`: the standard library only.
#pragma once
#include <cmath>
#include <deque>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "vams/sim/format.h"
#include "vams_sim.h"

// Files (LRM 9.5). An evaluation may be repeated or discarded (a Newton iteration), so
// what the model does to files is state like everything else: the content of every file
// it touched and its open descriptors, as of the last accepted point and as of the
// evaluation in progress. vams_ctx_accept writes what changed to disk.
struct vams_files {
  struct Open {
    std::string path;
    size_t pos = 0;
    bool read = false, write = false, eof = false, append = false;
    int error = 0;
  };
  std::vector<std::pair<std::string, std::string>> content;   // path -> bytes
  std::vector<std::pair<int64_t, Open>> open;                 // descriptor -> state
  std::vector<std::string> dirty;                             // paths to write on accept
  std::vector<std::string> truncated;                         // paths a "w" open emptied in this evaluation
  int64_t nextFd = 3, nextChannel = 1;
  int lastError = 0;                                          // of the last $fopen that failed (for $ferror(0, ...))
  std::vector<int64_t> foreignClosing;                        // descriptors of the other half closed in this evaluation (closed there on accept)
  std::vector<std::pair<uint32_t, std::string>> monitors;     // $monitor site -> what it reported last (its non-time arguments)
};

struct vams_ctx {
  vams_step step{};
  // What the simulator told the model.
  std::string hierName, libraryCell, reportAt, analysisName;
  std::vector<std::pair<std::string, double>> simparams;
  uint64_t simparamsId = 0;   // a 64-bit hash of them (vams_ctx_simparams_id)
  std::vector<std::pair<std::string, std::string>> simparamStrings;

  // What the evaluation in progress produced.
  std::string text, strobeText, debugText;
  // The lines of the display calls of the last evaluation, in the order of the calls: a compact model that warns
  // about its card does so at every iterate, with the same arguments (vams_sys_display).
  struct Shown {
    uint32_t what = 0;
    uint32_t site = 0;            // the call, if its arguments follow from the card alone (vams_ctx_again)
    std::vector<vams_arg> args;   // their strings are in `strings`, one after the other
    std::string strings, line;
  };
  std::vector<Shown> shown;
  uint32_t shownSite = 0;         // the site vams_ctx_again was asked for last
  size_t shownCount = 0;          // calls of this evaluation
  std::vector<std::string> messages;
  bool finish = false, stop = false, fatal = false, discontinuity = false, veto = false;
  uint8_t fatalCode = 1;   // $fatal's finish number as an exit status (9.7.3: "implementation-specific"): 2 for 2, else 1
  std::string fatalText;   // the line $fatal printed
  bool outsideDomain = false;   // `failure` is a function outside its domain (LRM 4.2.4, 4.3.2): of no account at an iterate that is no solution
  bool unknownRead = false;   // an analog expression used a discrete value with x or z bits (LRM 7.3.2)
  bool initialStop = false, initialError = false;   // a task of an analog initial block ended the run (vams_sys_initial_task)
  uint32_t errors = 0;
  double boundStep = INFINITY;
  std::string failure;

  // State: committed by vams_ctx_accept, reverted by vams_ctx_begin.
  vams_files filesAccepted, files;
  static constexpr uint64_t kRandomSeed = 0x2545F4914F6CDD1Dull;
  uint64_t randomAccepted = kRandomSeed, random = kRandomSeed;   // $random and its relatives without a seed
  // Paths a "w" open has emptied since the context was made: vams_ctx_reset keeps them,
  // so a later analysis that opens one with "w" again appends to what the run wrote.
  std::vector<std::string> truncatedInRun;
  std::vector<vams::ScanItem> scanned;   // what the last scan read (vams_sys_scan_*)
  // A mixed design (LRM 9.5.1, 9.5.1.2): the descriptors the digital half opened are the
  // analog half's too. foreignFile(fd, path, write) names the file of one it has open;
  // foreignClose(fd) closes it there (when the $fclose is accepted). foreignSeen: the
  // ones taken over so far (a rejected iterate takes them over again).
  std::function<bool(int64_t, std::string&, bool&)> foreignFile;
  std::function<void(int64_t)> foreignClose;
  std::vector<std::pair<int64_t, std::pair<std::string, bool>>> foreignSeen;

  // Strings handed out through the C interface: each distinct text once, at a stable address.
  std::deque<std::string> strings;
  vams_str intern(std::string_view text);
};

namespace vams {
inline std::string_view view(vams_str s) { return std::string_view(s.ptr ? s.ptr : "", s.ptr ? s.len : 0); }
inline vams_str str(std::string_view s) { return vams_str{s.data(), s.size()}; }

struct DeviceResult;
// What the tasks of the last evaluation did (after vams_ctx_end), as a device reports it to
// the runner: one reading of the context for the interpreter and for compiled devices.
// `messages` is appended to; a failure already in `r` is kept.
void takeOutcome(const vams_ctx& ctx, DeviceResult& r);
}  // namespace vams
