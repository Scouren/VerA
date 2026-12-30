// vams_ctx as C++ sees it: the state behind the `vams_sys_*` functions of
// runtime/vams_sim.h. C code and compiled models hold only the pointer; the reference
// interpreter and the tests read the fields.
//
// Part of `vamssim`: the standard library only.
#pragma once
#include <cmath>
#include <memory>
#include <span>
#include <limits>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#include "vams/sim/fileio.h"
#include "vams/sim/format.h"
#include "vams_sim.h"

// Files (LRM 9.5). An evaluation may be repeated or discarded (a Newton iteration), so
// what the model does to files is state like everything else: the content of every file
// it touched and its open descriptors, as of the last accepted point and as of the
// evaluation in progress. vams_ctx_accept writes what changed to the disk.
//
// In a mixed design the digital half's table owns every file (vams_ctx::shared; LRM 9.5.1,
// 9.5.1.2: one set of descriptors, with one position each). The state here is then a view of
// it, taken anew by each evaluation, and `log`: what vams_ctx_accept does there.
struct vams_files {
  // What is in a file the model has touched: as of the last accepted point, which both states share, and what has been
  // written since. So neither an evaluation nor an accepted point costs what the file is long.
  struct Content {
    struct Edit {
      size_t pos;
      std::string bytes;
      bool empties = false;  // the file is empty before
    };
    std::string path;
    std::shared_ptr<std::string> accepted;
    std::vector<Edit> edits;
    size_t size = 0;                      // with the edits
    std::shared_ptr<std::string> edited;  // text(), once it was asked for since the last edit

    void empty();
    size_t write(size_t pos, std::string_view text);  // the position after it; a gap before it is zeros (LRM 9.5.5)
    const std::string& text();                        // with the edits
    void accept(bool toDisk);                         // the edits are done
  };
  struct Open {
    std::string path;
    size_t pos = 0;
    bool read = false, write = false, eof = false, append = false;
    bool stale = false;  // a view of the shared table's file that this evaluation has not looked at
    int error = 0;
  };
  struct Op {  // on the shared table
    enum Kind : uint8_t { Open, Write, Seek, Close } kind;
    int64_t fd;
    size_t pos = 0;  // Seek: to there; Write: from there
    std::string path = {}, bytes = {};
    bool append = false;   // Write: at the end
    bool empties = false;  // Open: the file is empty then
    bool operator==(const Op&) const = default;
  };
  std::vector<Op> log;
  std::vector<Content> content;
  std::vector<std::pair<int64_t, Open>> open;  // descriptor -> state
  std::vector<std::string> truncated;          // paths a "w" open emptied in this evaluation
  int lastError = 0;                           // of the last $fopen that failed (for $ferror(0, ...))
  // $monitor site -> what it reported last (its non-time arguments)
  std::vector<std::pair<uint32_t, std::string>> monitors;
};

struct vams_ctx {
  vams_step step{};
  // What the simulator told the model.
  std::string hierName, libraryCell, reportAt, analysisName;
  double reportTime = std::numeric_limits<double>::quiet_NaN();  // not NaN: a report names this time, not reportAt
  std::vector<std::pair<std::string, double>> simparams;
  uint64_t simparamsId = 0;  // a 64-bit hash of them (vams_ctx_simparams_id)
  std::vector<std::pair<std::string, std::string>> simparamStrings;

  // What the evaluation in progress produced.
  std::string text, strobeText, debugText;
  // The lines of the display calls of the last evaluation, in the order of the calls: a compact model that warns
  // about its card does so at every iterate, with the same arguments (vams_sys_display).
  struct Shown {
    uint32_t what = 0;
    uint32_t site = 0;           // the call, if its arguments follow from the card alone (vams_ctx_again)
    std::vector<vams_arg> args;  // their strings are in `strings`, one after the other
    std::string strings, line;
  };
  std::vector<Shown> shown;
  uint32_t shownSite = 0;  // the site vams_ctx_again was asked for last
  size_t shownCount = 0;   // calls of this evaluation
  std::vector<std::string> messages;
  bool finish = false, stop = false, fatal = false, discontinuity = false, veto = false;
  // $fatal's finish number as an exit status (9.7.3: "implementation-specific"): 2 for 2, else 1
  uint8_t fatalCode = 1;
  std::string fatalText;  // the line $fatal printed
  // `failure` is a function outside its domain (LRM 4.2.4, 4.3.2): of no account at an iterate that is no solution
  bool outsideDomain = false;
  bool unknownRead = false;  // an analog expression used a discrete value with x or z bits (LRM 7.3.2)
  // a task of an analog initial block ended the run (vams_sys_initial_task)
  bool initialStop = false, initialError = false;
  uint32_t errors = 0;
  double boundStep = INFINITY;
  std::string failure;

  // State: committed by vams_ctx_accept, reverted by vams_ctx_begin.
  vams_files filesAccepted, files;
  static constexpr uint64_t kRandomSeed = 0x2545F4914F6CDD1Dull;
  uint64_t randomAccepted = kRandomSeed, random = kRandomSeed;  // $random and its relatives without a seed
  // Paths a "w" open has emptied since the context was made: vams_ctx_reset keeps them,
  // so a later analysis that opens one with "w" again appends to what the run wrote.
  std::vector<std::string> truncatedInRun;
  std::vector<vams::ScanItem> scanned;  // what the last scan read (vams_sys_scan_*)
  // A mixed design: the digital half's files (see vams_files). `reserved`: the descriptors its
  // table has given to this point's $fopen calls, in their order (an evaluation again gets the
  // same ones), and how many of them the last evaluation used.
  vams::sim::FileTable* shared = nullptr;
  std::vector<uint32_t> reserved;
  size_t opens = 0;

  // Strings handed out through the C interface: each distinct text once, at a stable address.
  struct TextHash : std::hash<std::string_view> {
    using is_transparent = void;
  };
  std::unordered_set<std::string, TextHash, std::equal_to<>> strings;
  vams_str intern(std::string_view text);
};

namespace vams {
// What the statements of an event did to the shared files and an evaluation without them did not
// (`with`: the log of the one with them): the next evaluations of the point start with it done.
void keepFileOps(vams_ctx& ctx, std::span<const vams_files::Op> with);
// The entries of `all` beyond those of `common`, if `common` is `all` with entries left out; else none.
template <class T>
std::vector<T> entriesBeyond(std::span<const T> all, std::span<const T> common) {
  std::vector<T> extra;
  for (const T& x : all)
    if (!common.empty() && common.front() == x)
      common = common.subspan(1);
    else
      extra.push_back(x);
  return common.empty() ? extra : std::vector<T>();
}

inline std::string_view view(vams_str s) {
  return std::string_view(s.ptr ? s.ptr : "", s.ptr ? s.len : 0);
}
inline vams_str str(std::string_view s) {
  return vams_str{s.data(), s.size()};
}

struct DeviceResult;
// What the tasks of the last evaluation did (after vams_ctx_end), as a device reports it to
// the runner: one reading of the context for the interpreter and for compiled devices.
// `messages` is appended to; a failure already in `r` is kept.
void takeOutcome(const vams_ctx& ctx, DeviceResult& r);
// "t = 1e-09": a time as reports name it, in the shortest form that reads back.
std::string timeText(double t);
}  // namespace vams
