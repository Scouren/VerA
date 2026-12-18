// The digital half of a split Verilog-AMS design in a compiled program: vams::DigitalHalf
// (sim/mixed.h) over the kernel of compiled digital Verilog, as src/mixed/run.cpp's
// DigitalAdapter is over the reference simulator. The analog half is the compiled device
// of runtime/vams_tb.cpp; vamssim's runMixed runs the two (`vams_mixed`, vams_model.h).
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <memory>

#include "vams/sim/mixed.h"
#include "vams_dig.h"

namespace vams::vd {
namespace {

// One analysis' digital half; the diagnostics of every half go to the session's list.
struct Session {
  const vd_program* program;
  Rt::DiagList list;
};

class RtHalf final : public DigitalHalf {
 public:
  RtHalf(Session& s, const uint32_t* objs, uint32_t n, std::string* out) : rt_(makeRt(s.program)), objs_(objs, objs + n) {
    if (!rt_) return;
    rt_->fio.toStdout = [out](std::string_view text) { *out += text; };   // the runner's transcript, in order
    rt_->diagList = &s.list;
    rt_->reportElaboration();
    rt_->start();
  }
  ~RtHalf() override { delete rt_; }
  bool ok() const { return rt_ != nullptr; }

  double tick() const override { return std::pow(10.0, rt_->precision); }
  bool nextTime(uint64_t& t) const override { return !rt_->finished && rt_->sched.nextTime(t); }
  uint64_t now() const override { return rt_->now; }
  void runUntil(uint64_t horizon) override {
    struct Client {
      Rt& s;
      void beginSlot(uint64_t t) {
        s.now = t;
        s.statements = 0;
        s.stepBudget = s.img.eventBudget;
      }
      void execute(Event& ev) {
        s.execute(ev);
        if (s.finished) s.sched.stop();
      }
      void endOfSlot() { s.checkMonitors(); }
    } client{*rt_};
    if (!rt_->finished) rt_->sched.runUntil(client, horizon);
  }
  bool finished() const override { return rt_->finished; }
  int status() const override { return rt_->exitCode; }
  void end() override {
    if (rt_->finished) rt_->checkMonitors();
    rt_->flushFiles();
  }

  double read(uint32_t sig) override {
    uint32_t obj = handle(sig);
    if (obj == kNone) return 0.0;
    const Decl& o = rt_->objects[obj];
    if (o.kind == ObjKind::Real) return rt_->objReal(rt_->rep(obj), 0);
    const LogicVec& v = rt_->objVal(rt_->rep(obj), 0);
    if (v.hasUnknown()) return 0.0;
    uint64_t u = 0;
    if (!lv::toUint64(v, u)) return 0.0;
    if (o.isSigned && v.width() < 64 && v.width() > 0 && (u >> (v.width() - 1)) & 1) return static_cast<double>(static_cast<int64_t>(u | (~uint64_t(0) << v.width())));
    return static_cast<double>(u);
  }
  void write(uint32_t sig, double v, uint64_t at) override {
    uint32_t obj = handle(sig);
    if (obj == kNone) return;
    obj = rt_->rep(obj);
    const Decl& o = rt_->objects[obj];
    Event ev;
    ev.a = obj;
    ev.b = 0;
    if (o.kind == ObjKind::Real) {
      ev.kind = Event::NbaReal;
      ev.real = v;
    } else {
      ev.kind = Event::Nba;
      ev.lo = 0;
      ev.width = o.width;
      ev.value = LogicVec::fromInt(o.width, static_cast<int64_t>(std::llround(v)));
    }
    rt_->schedule(std::max(at, rt_->now), std::move(ev), 0);
  }
  void writeNow(uint32_t sig, double v) override {
    uint32_t obj = handle(sig);
    if (obj == kNone) return;
    obj = rt_->rep(obj);
    if (rt_->objects[obj].kind == ObjKind::Real) rt_->writeReal(obj, 0, v);
    else rt_->writeBits(obj, 0, 0, LogicVec::fromInt(rt_->objects[obj].width, static_cast<int64_t>(std::llround(v))), true);
  }
  void trigger(uint32_t sig, uint64_t at) override {
    uint32_t obj = handle(sig);
    if (obj == kNone) return;
    obj = rt_->rep(obj);
    uint64_t cur = 0;
    lv::toUint64(rt_->objVal(obj, 0), cur);
    uint64_t& next = nextCount_[obj];
    next = std::max(next, cur) + 1;
    Event ev;
    ev.kind = Event::Nba;
    ev.a = obj;
    ev.b = 0;
    ev.lo = 0;
    ev.width = 32;
    ev.value = LogicVec::fromInt(32, static_cast<int64_t>(next & 0xffffffffu));
    rt_->schedule(std::max(at, rt_->now), std::move(ev), 0);
  }

 private:
  uint32_t handle(uint32_t sig) const { return sig < objs_.size() ? objs_[sig] : kNone; }
  Rt* rt_;
  std::vector<uint32_t> objs_;
  std::unordered_map<uint32_t, uint64_t> nextCount_;
};

}  // namespace
}  // namespace vams::vd

using namespace vams::vd;

extern "C" {
void* vd_mixed_session_new(const void* program) { return new Session{static_cast<const vd_program*>(program), {}}; }
// A vams::DigitalHalf*; `objs`: the digital declaration of each link (kNone: none).
void* vd_mixed_half_new(void* session, const uint32_t* objs, uint32_t n, void* out) {
  auto* h = new RtHalf(*static_cast<Session*>(session), objs, n, static_cast<std::string*>(out));
  if (!h->ok()) {
    delete h;
    return nullptr;
  }
  return static_cast<vams::DigitalHalf*>(h);
}
// The halves' diagnostics as `vamsc --run` prints them after the transcript (malloc'd).
char* vd_mixed_session_end(void* session) {
  auto* s = static_cast<Session*>(session);
  std::string text = renderSorted(s->list.diags);
  delete s;
  char* out = static_cast<char*>(std::malloc(text.size() + 1));
  std::memcpy(out, text.c_str(), text.size() + 1);
  return out;
}
}
