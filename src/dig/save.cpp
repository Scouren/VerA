// $save, $incsave and $restart (IEEE 1364-2005 Annex C.8).
//
// A run follows from its design, its command line and the files it reads. So a state is saved as the way there: which of the run's $save
// calls it is at, and the command lines it had until then (more than one where it was restarted itself). $restart ends the run, and its
// host starts the design again, as after a $reset. That run says nothing until it comes to the call, and goes on from there by the
// command line of the run that asked for it.
// ponytail: a restart takes as long as the run took to its $save. A copy of the whole process would be there at once, but on one system
// and for one build of this library; that is the way if somebody waits for it.
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iterator>
#include <sstream>

#include "vams/base/hash.h"
#include "vams/dig/kernel.h"

namespace vams::dig {

namespace {
constexpr const char* kMagic = "vera-state";
constexpr int kFormat = 1;

// The contents of a file as a number; 0: it cannot be read.
uint64_t contents(const std::string& path) {
  std::ifstream file(path, std::ios::binary);
  if (!file) return 0;
  return hashString(std::string(std::istreambuf_iterator<char>(file), {})) | 1;
}

// A state as a file has it: words, strings in quotes.
std::string textOf(const Kernel::SavedState& s) {
  std::ostringstream to;
  to << kMagic << ' ' << kFormat << "\ndesign " << s.design << "\ntime " << s.time << '\n';
  for (const Kernel::SavedState::Part& p : s.history) {
    to << "part " << p.upTo << ' ' << p.plusargs.size();
    for (const std::string& a : p.plusargs) to << ' ' << std::quoted(a);
    to << '\n';
  }
  for (const auto& [path, hash] : s.inputs) to << "read " << std::quoted(path) << ' ' << hash << '\n';
  for (const auto& [path, size] : s.appended) to << "appended " << std::quoted(path) << ' ' << size << '\n';
  if (!s.base.first.empty()) to << "base " << std::quoted(s.base.first) << ' ' << s.base.second << '\n';
  to << "end\n";
  return to.str();
}

bool readState(const std::string& path, Kernel::SavedState& s) {
  std::ifstream from(path, std::ios::binary);
  std::string word;
  int format = 0;
  if (!(from >> word >> format) || word != kMagic || format != kFormat) return false;
  while (from >> word) {
    if (word == "end") return !s.history.empty();
    std::pair<std::string, uint64_t> file;
    if (word == "design") {
      from >> s.design;
    } else if (word == "time") {
      from >> s.time;
    } else if (word == "part") {
      size_t n = 0;
      from >> s.history.emplace_back().upTo >> n;
      for (std::string a; n-- > 0 && from >> std::quoted(a);) s.history.back().plusargs.push_back(a);
    } else if ((word == "read" || word == "appended" || word == "base") &&
               from >> std::quoted(file.first) >> file.second) {
      if (word == "base")
        s.base = file;
      else
        (word == "read" ? s.inputs : s.appended).push_back(file);
    } else {
      return false;
    }
  }
  return false;
}
}  // namespace

// The design, by the names and sizes of what it consists of.
uint64_t Kernel::designDigest() const {
  uint64_t h = hashString("design");
  for (const Scope& s : scopes) h = hashString(s.path, h);
  for (const Object& o : objects) h = hashString(std::to_string(o.width), hashString(symText(o.name), h));
  return h;
}

void Kernel::saveState(uint32_t node, const std::string& name, bool incremental) {
  const std::string task = incremental ? "`$incsave`" : "`$save`";
  const char* why = !restartable       ? "only a digital design that runs on its own can be restarted"
                    : vpiOn            ? "what a VPI application holds is not known here"
                    : fio.readsStdin() ? "the run has read its standard input, which is gone"
                                       : nullptr;
  if (why) return runTimeWarning(node, task + " saves nothing: " + why + " (IEEE 1364-2005 Annex C.8)");
  SavedState s;
  s.design = designDigest(), s.time = now;
  s.history = history, s.history.push_back({saves, plusargs});
  fio.flush(0);
  for (const std::string& path : fio.inputs)  // (what the run has written itself it will write again)
    if (!std::ranges::contains(fio.outputs, path) &&
        !std::ranges::contains(s.inputs, path, [](const auto& f) { return f.first; }))
      s.inputs.emplace_back(path, contents(path));
  s.appended = fio.appended;
  if (incremental) s.base = lastSave;
  const std::string path = fio.resolve(name, false);
  std::ofstream to(path, std::ios::binary);
  to << textOf(s);
  to.close();
  if (!to) return runTimeWarning(node, task + ": cannot write `" + name + "`");
  if (!incremental) lastSave = {std::filesystem::absolute(path).string(), contents(path)};
}

void Kernel::restartFrom(uint32_t node, const std::string& name) {
  finished = true;
  auto fail = [&](const std::string& why) {
    runTimeError(node, "`$restart`: " + why + " (IEEE 1364-2005 Annex C.8)");
  };
  if (!restartable || vpiOn)
    return fail("only a digital design that runs on its own, without a VPI application, can be restarted");
  auto state = std::make_unique<SavedState>();
  if (!readState(fio.resolve(name, true), *state)) return fail("`" + name + "` has no state that `$save` has written");
  if (state->design != designDigest()) return fail("`" + name + "` has the state of another design");
  if (!state->base.first.empty() && contents(state->base.first) != state->base.second)
    return fail("`" + state->base.first + "`, on which `" + name + "` is based, has changed");
  for (const auto& [path, hash] : state->inputs)
    if (contents(path) != hash) return fail("the run read `" + path + "`, which has changed since");
  restart = std::move(state);
  reset.requested = true;
}

// A $save or an $incsave of a run on its way to a state.
void Kernel::replaySave(uint32_t node, const std::string& name, bool incremental) {
  if (const std::string path = fio.resolve(name, false); !incremental)
    lastSave = {std::filesystem::absolute(path).string(), contents(path)};
  if (saves != replay->history[replayPart].upTo) return;
  if (++replayPart < replay->history.size()) {
    plusargs = replay->history[replayPart].plusargs;
    return;
  }
  const bool there = now == replay->time;
  endReplay();
  if (there) return;
  runTimeError(node, "`$restart`: the design has not come to the saved state again (IEEE 1364-2005 Annex C.8)");
  finished = true;
}

void Kernel::endReplay() {
  plusargs = std::move(ownPlusargs);
  history = std::move(replay->history);
  replay.reset();
  fio.quiet = false;
}

// The run after a $reset, or after a $restart.
void Kernel::continueFrom(Kernel& old) {
  if (old.restart) {
    replay = std::move(old.restart);
    ownPlusargs = std::move(old.plusargs);
    plusargs = replay->history[0].plusargs;
    fio.quiet = true;
    fio.cutTo = replay->appended;
    return;
  }
  reset.count = old.reset.count + 1;
  reset.value = old.reset.next;
  saves = old.saves, history = std::move(old.history), lastSave = std::move(old.lastSave);
  replay = std::move(old.replay), replayPart = old.replayPart, ownPlusargs = std::move(old.ownPlusargs);
  plusargs = std::move(old.plusargs);
  fio.takeRun(old.fio);
}

}  // namespace vams::dig
