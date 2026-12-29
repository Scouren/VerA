// A short run of the design in the compiler: how often its values change, where its statements go (vams/dig/trial.h).
// It has a budget in work, not in time, so that the same source always gives the same code, and it leaves no trace:
// nothing is printed, no file is opened but a memory image that is a constant name, and no application runs.
#include "digital_trial.h"

#include <filesystem>
#include <pthread.h>

namespace vams::dig {
namespace {

constexpr uint64_t kWork = 1'500'000;  // statements, evaluations and changes
constexpr uint32_t kSlots = 1024;
constexpr size_t kBytes = size_t(32) << 20;

struct Trial final : Sim {
  using Sim::Sim;
  TrialRun seen;
  uint64_t work = 0;
  uint32_t slot = 0;

  struct Branch {
    uint64_t times = 0, missed[2] = {0, 0};
    uint32_t last = 0;
  };
  std::vector<std::vector<uint64_t>> times;  // per code and instruction
  std::map<std::pair<uint32_t, uint32_t>, Branch> branches;
  std::vector<uint32_t> table = std::vector<uint32_t>(1 << 14);
  uint32_t history = 0;
  std::pair<uint32_t, uint32_t> open{kNone32, 0};  // the branch whose target the next statement shows

  void spend(uint64_t n = 1) {
    if ((work += n) > kWork) finished = true;
  }

  // Tasks that would leave a trace are left out; a function of files gives 0.
  void hush() {
    for (Code& code : codes)
      for (uint32_t pc = 0; pc < code.ins.size(); ++pc) {
        Instr& in = code.ins[pc];
        if (in.op != SOp::SysTask) continue;
        const Sys sys = static_cast<Sys>(in.a);
        bool keep = !(in.a & kUserSys) && (sys == Sys::Finish || sys == Sys::Stop);
        if (!(in.a & kUserSys) && (sys == Sys::Readmemb || sys == Sys::Readmemh) && extra[in.b] > 0) {
          const Expr& e = exprs[extra[in.b + 1]];
          std::error_code ec;
          if (e.op == EOp::Const && !(e.flags & elab::EF_StrId)) {
            const std::string name = stringArg(extra[in.b + 1]);
            const std::filesystem::path p(name);
            keep =
                std::filesystem::is_regular_file(p, ec) ||
                (p.is_relative() && std::filesystem::is_regular_file(std::filesystem::path(options.sourceDir) / p, ec));
          }
        }
        if (!keep) in.op = SOp::Jump, in.a = pc + 1;
      }
    const uint32_t zero = static_cast<uint32_t>(consts.size());
    consts.push_back(LogicVec(32, 0));
    for (Expr& e : exprs) {
      if (e.op != EOp::SysCall) continue;
      bool files = e.a & kUserSys;
      switch (files ? Sys::Count : static_cast<Sys>(e.a)) {
        case Sys::Fopen:
        case Sys::Fgetc:
        case Sys::Ungetc:
        case Sys::Fgets:
        case Sys::Fscanf:
        case Sys::Fread:
        case Sys::Ftell:
        case Sys::Fseek:
        case Sys::Rewind:
        case Sys::Feof:
        case Sys::Ferror: files = true; break;
        default: break;
      }
      if (files && e.width == 32)
        e.op = EOp::Const, e.a = zero;
      else if (files)
        mute = true;
    }
  }
  bool mute = false;  // something is left that could reach a file

  uint64_t at_ = ~uint64_t(0);  // the time of `slot`
  void vpiChanged(uint32_t obj, uint32_t) override {
    spend();
    if (at_ == ~uint64_t(0))
      seen.moved.assign(size_t(seen.words) * objects.size(), 0), seen.high = seen.moved;  // (the plan has made some)
    else if (at_ != now)
      ++slot;
    at_ = now;
    if (slot >= seen.slots) finished = true;
    if (finished || (size_t(obj) + 1) * seen.words > seen.moved.size()) return;
    const size_t at = size_t(obj) * seen.words + slot / 64;
    const uint64_t bit = uint64_t(1) << (slot % 64);
    seen.moved[at] |= bit;
    if (objects[obj].width != 1 || objects[obj].count != 1 || objects[obj].kind == ObjKind::Real || !ort(obj).ready)
      return;
    const LogicVec v = objVal(obj, 0);
    if (v.a()[0] & ~v.b()[0] & 1)
      seen.high[at] |= bit;
    else
      seen.high[at] &= ~bit;
  }
  void vpiStatement(uint32_t code, uint32_t pc, uint32_t) override {
    spend();
    if (open.first == code) {
      Branch& b = branches[open];
      const uint32_t h = (open.first * 0x9e3779b1u ^ open.second * 0x85ebca6bu ^ history * 0xc2b2ae35u) >> 18;
      ++b.times;
      b.missed[0] += b.last != pc, b.missed[1] += table[h] != pc + 1;
      b.last = pc, table[h] = pc + 1;
      history = (history << 1 ^ (pc - open.second)) & 0xfff;
    }
    if (code >= times.size()) times.resize(codes.size());
    if (times[code].empty()) times[code].resize(codes[code].ins.size());
    ++times[code][pc];
    const SOp op = codes[code].ins[pc].op;
    open = {op == SOp::JumpIfNot || op == SOp::Case ? code : kNone32, pc};
  }
  void report(Severity, uint32_t, const std::string&) override {}
  void reportNoProgress(uint32_t) override { finished = true; }

  bool look() {
    if (!elaborate()) return false;
    seen.words =
        static_cast<uint32_t>(std::min<size_t>(kSlots / 64, kBytes / (16 * std::max<size_t>(objects.size(), 1))));
    if (seen.words < 4) return false;
    seen.slots = seen.words * 64;
    hush();
    if (mute) return false;
    closed = true;
    eventBudget = kWork;
    vpiWatching = hot.stepping = true;
    run();
    if (seen.moved.empty()) return false;
    seen.slots = std::min(seen.slots, slot + 1);
    for (uint32_t c = 0; c < times.size(); ++c)
      for (uint32_t pc = 0; pc < times[c].size(); ++pc) {
        if (!times[c][pc]) continue;
        const Instr& in = codes[c].ins[pc];
        TrialRun::Statement& s = seen.statements[{in.scope, in.node, static_cast<uint32_t>(in.op)}];
        s.times += times[c][pc];
        if (auto b = branches.find({c, pc}); b != branches.end())
          s.missed += std::min(b->second.missed[0], b->second.missed[1]);
      }
    return true;
  }
};

}  // namespace

std::unique_ptr<TrialRun> tryDesign(const Ast& ast, const TokenStream& ts, const SourceManager& sm,
                                    StringInterner& strings, const TokenValues& tokenValues,
                                    const DigitalRunOptions& options, const elab::Options& eo) {
  struct Job {
    const Ast& ast;
    const TokenStream& ts;
    const SourceManager& sm;
    StringInterner& strings;
    const TokenValues& values;
    const DigitalRunOptions& options;
    const elab::Options& eo;
    std::unique_ptr<TrialRun> seen;
  } job{ast, ts, sm, strings, tokenValues, options, eo, nullptr};
  // On a stack of its own, as a run (runDigital): calls recurse.
  pthread_attr_t attr;
  pthread_t thread;
  const bool ok = pthread_attr_init(&attr) == 0 && pthread_attr_setstacksize(&attr, size_t(512) << 20) == 0 &&
                  pthread_create(
                      &thread, &attr,
                      [](void* p) -> void* {
                        Job& j = *static_cast<Job*>(p);
                        DiagSink quiet;
                        std::string out;
                        Trial t(j.ast, j.ts, j.sm, j.strings, j.values, j.options, quiet, out, j.eo);
                        if (t.look()) j.seen = std::make_unique<TrialRun>(std::move(t.seen));
                        return nullptr;
                      },
                      &job) == 0;
  pthread_attr_destroy(&attr);
  if (ok) pthread_join(thread, nullptr);
  return std::move(job.seen);
}

}  // namespace vams::dig
