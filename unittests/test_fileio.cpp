// What a $restart does to files (sim/fileio.h, FileTable::restore): a state says paths and contents, and no file may be lost by it.
#include <unistd.h>

#include <filesystem>
#include <fstream>
#include <iterator>

#include "ut.h"
#include "vams/sim/fileio.h"

using vams::sim::FileState;
using vams::sim::FileTable;
namespace fs = std::filesystem;

namespace {
struct Folder {
  fs::path at = fs::temp_directory_path() / ("vera-ut-files-" + std::to_string(getpid()));
  Folder() { fs::remove_all(at), fs::create_directories(at); }
  ~Folder() { fs::remove_all(at); }
  void put(const char* name, const std::string& text) const { std::ofstream(at / name, std::ios::binary) << text; }
  std::string get(const char* name) const {
    std::ifstream from(at / name, std::ios::binary);
    return {std::istreambuf_iterator<char>(from), {}};
  }
  // A run that has written `result` and closed it, and has `log` open; `later`: what it writes when it has been saved.
  FileTable::Saved saved(const std::string& log, const std::string& later) const {
    FileTable run;
    run.workDir = at;
    const uint32_t result = run.open("result", "w"), fd = run.open("log", "w");
    run.write(result, "the result\n");
    run.close(result);
    run.write(fd, log);
    FileTable::Saved s = run.save();
    run.write(fd, later);
    return s;
  }
};
bool refused(const std::string& why) {
  return !why.empty();
}
}  // namespace

TEST(a_restart_loses_no_file) {
  const Folder d;
  {  // A log that has grown is cut, and goes on; a closed file that somebody has edited since is left alone.
    const FileTable::Saved s = d.saved("one\n", "two\n");
    d.put("result", "edited");
    FileTable run;
    CHECK_EQ(run.restore(s, {}), std::string());
    CHECK_EQ(d.get("log"), std::string("one\n"));
    CHECK_EQ(d.get("result"), std::string("edited"));
    run.write(s.files[0].id, "again\n");
    run.flush(0);
    CHECK_EQ(d.get("log"), std::string("one\nagain\n"));
  }
  {  // The run that restarts has opened both at time 0, and so emptied them: they get back what they held.
    const FileTable::Saved s = d.saved("one\n", "two\n");
    FileTable run, next;
    run.workDir = d.at;
    run.open("log", "w"), run.open("result", "w"), run.closeAll();
    next.takeWritten(run);
    CHECK_EQ(next.restore(s, {}), std::string());
    CHECK_EQ(d.get("log") + d.get("result"), std::string("one\nthe result\n"));
  }
  {  // ... also one that the saved run was reading.
    FileTable run, again, next;
    run.workDir = again.workDir = d.at;
    run.close(run.open("result", "w"));
    d.put("result", "first\nsecond\n");
    const uint32_t in = run.open("result", "r");
    CHECK_EQ(run.gets(in, 100), std::string("first\n"));
    const FileTable::Saved s = run.save();
    again.close(again.open("result", "w"));
    next.takeWritten(again);
    CHECK_EQ(next.restore(s, {}), std::string());
    CHECK_EQ(next.gets(in, 100), std::string("second\n"));
  }
  {  // ... but one that it has opened to append to was not emptied: what somebody has made of it stays.
    const FileTable::Saved s = d.saved("one\n", "two\n");
    d.put("log", "edited");
    FileTable run, next;
    run.workDir = d.at;
    run.open("log", "a"), run.closeAll();
    next.takeWritten(run);
    CHECK(refused(next.restore(s, {})));
    CHECK_EQ(d.get("log"), std::string("edited"));
  }
  {  // Results that many runs append to: the saved run had closed them, and nobody's line is lost.
    FileTable run, again, next;
    run.workDir = again.workDir = d.at;
    d.put("all", "run 1\n");
    const uint32_t all = run.open("all", "a");
    run.write(all, "run 2\n"), run.close(all);
    const FileTable::Saved s = run.save();
    d.put("all", "run 1\nrun 2\nrun 3\n");
    again.close(again.open("all", "a"));
    next.takeWritten(again);
    CHECK_EQ(next.restore(s, {}), std::string());
    CHECK_EQ(d.get("all"), std::string("run 1\nrun 2\nrun 3\n"));
  }
  // A state that names a file of somebody else: nothing is touched, the run's own log neither.
  const std::string path = d.at / "victim", text(6000, 'v');
  for (const int how : {0, 1, 2, 3, 4}) {
    FileTable::Saved s = d.saved("one\n", "two\n");
    d.put("victim", text);
    std::vector<FileState> dumps;
    FileState other = s.files[0].file;
    other.path = path, other.text = "harm";
    if (how == 1) other = FileState{.path = path, .size = 0, .tail = 0, .regular = true, .text = {}};
    if (how == 2) other.regular = false;
    if (how == 3) {
      dumps.push_back(other);
    } else if (how == 4) {
      s.logOpen = true, s.log = other;
    } else {
      s.files.push_back(s.files[0]), s.files.back().id++, s.files.back().file = other;
    }
    s.written.push_back(other);
    FileTable run;
    CHECK(refused(run.restore(s, dumps)));
    CHECK_EQ(d.get("victim"), text);
    CHECK_EQ(d.get("log"), std::string("one\ntwo\n"));
    CHECK_EQ(d.get("result"), std::string("the result\n"));
  }
  {  // Two that are missing, and the second cannot be made: it is named, and the first is not there either.
    FileTable::Saved s = d.saved("", "");
    fs::remove(d.at / "log");
    const FileState missing{.path = d.at / "none" / "other", .size = 0, .tail = 0, .regular = true, .text = {}};
    FileTable run;
    CHECK(run.restore(s, {missing}).contains("none/other"));
    CHECK(!fs::exists(d.at / "log"));
  }
  {  // One that was empty is made if it is missing, never taken over.
    const FileTable::Saved s = d.saved("", "two\n");
    FileTable run;
    CHECK(refused(run.restore(s, {})));
    CHECK_EQ(d.get("log"), std::string("two\n"));
    fs::remove(d.at / "log");
    CHECK_EQ(run.restore(s, {}), std::string());
    CHECK(fs::exists(d.at / "log"));
  }
}
