// The digital half of a split Verilog-AMS design over the kernel (dig/half.h).
#include "vams/dig/half.h"

#include <bit>
#include <cmath>

namespace vams::dig {

double KernelHalf::tick() const { return std::pow(10.0, k_->precision); }
bool KernelHalf::nextTime(uint64_t& t) const { return !k_->finished && k_->sched.nextTime(t); }

void KernelHalf::end() {
  if (k_->finished) k_->checkMonitors();
  if (k_->vpiOn) k_->vpiEndOfSimulation();   // cbEndOfSimulation of a mixed-signal run
  k_->flushFiles();
}

double KernelHalf::read(uint32_t sig) { return readElement(sig, 0); }

double KernelHalf::readElement(uint32_t sig, uint32_t elem) {
  uint32_t obj = handle(sig);
  if (obj == kNone32) return 0.0;
  const elab::Decl& o = k_->objects[obj];
  if (elem >= std::max<uint32_t>(o.count, 1)) return 0.0;
  if (o.kind == elab::ObjKind::Real) return k_->objReal(k_->rep(obj), elem);
  const LogicVec& v = k_->objVal(k_->rep(obj), elem);
  if (v.hasUnknown()) return 0.0;   // EXTEND: x and z (LRM 7.3.2, Table 7-1); an undriven wreal is 0.0
  uint64_t u = 0;
  if (!lv::toUint64(v, u)) return 0.0;
  if (sig < wreal_.size() && wreal_[sig]) return std::bit_cast<double>(u);
  if (o.isSigned && v.width() < 64 && v.width() > 0 && (u >> (v.width() - 1)) & 1) return static_cast<double>(static_cast<int64_t>(u | (~uint64_t(0) << v.width())));
  return static_cast<double>(u);
}

double KernelHalf::readPlane(uint32_t sig, int plane) {
  uint32_t obj = handle(sig);
  if (obj == kNone32) return 0.0;
  if (k_->objects[obj].kind == elab::ObjKind::Real) return plane == 1 ? read(sig) : 0.0;
  const LogicVec& v = k_->objVal(k_->rep(obj), 0);
  uint64_t w = (plane == 1 ? v.a()[0] : v.b()[0]) & 0xffffffffu;
  if (v.width() < 32) w &= (uint64_t(1) << v.width()) - 1;
  return static_cast<double>(w);
}

double KernelHalf::readSelect(uint32_t sig, int64_t first, int64_t last, int plane) {
  uint32_t obj = handle(sig);
  if (obj == kNone32) return 0.0;
  const elab::Decl& o = k_->objects[obj];
  const LogicVec& v = k_->objVal(k_->rep(obj), 0);
  int64_t hiPos = o.range.offset(first), loPos = o.range.offset(last);
  if (hiPos < 0 || loPos < 0) return 0.0;
  if (hiPos < loPos) std::swap(hiPos, loPos);
  uint64_t r = 0;
  for (int64_t p = hiPos; p >= loPos; --p) {
    Bit b = v.bit(static_cast<uint32_t>(p));
    const bool set = plane == 0 ? b == Bit::One : plane == 1 ? b == Bit::One || b == Bit::X : b == Bit::X || b == Bit::Z;
    r = (r << 1) | (set ? 1u : 0u);
  }
  return static_cast<double>(r);
}

void KernelHalf::write(uint32_t sig, double v, uint64_t at) {
  uint32_t obj = handle(sig);
  if (obj == kNone32) return;
  obj = k_->rep(obj);
  const elab::Decl& o = k_->objects[obj];
  Event ev;
  ev.a = obj;
  ev.b = 0;
  if (o.kind == elab::ObjKind::Real) {
    ev.kind = Event::NbaReal;
    ev.real = v;
  } else {
    ev.kind = Event::Nba;
    ev.lo = 0;
    ev.width = o.width;
    ev.value = LogicVec::fromInt(o.width, static_cast<int64_t>(std::llround(v)));
  }
  k_->schedule(std::max(at, k_->now), std::move(ev), 0);
}

void KernelHalf::writeNow(uint32_t sig, double v) {
  uint32_t obj = handle(sig);
  if (obj == kNone32) return;
  obj = k_->rep(obj);
  if (k_->objects[obj].kind == elab::ObjKind::Real) k_->writeReal(obj, 0, v);
  else k_->writeBits(obj, 0, 0, LogicVec::fromInt(k_->objects[obj].width, static_cast<int64_t>(std::llround(v))), true);
}

void KernelHalf::trigger(uint32_t sig, uint64_t at, uint32_t elem) {
  uint32_t obj = handle(sig);
  if (obj == kNone32) return;
  obj = k_->rep(obj);
  if (elem >= k_->objects[obj].count) return;
  uint64_t cur = 0;
  lv::toUint64(k_->objVal(obj, elem), cur);
  uint64_t& next = nextCount_[(uint64_t(elem) << 32) | obj];
  next = std::max(next, cur) + 1;
  Event ev;
  ev.kind = Event::Nba;
  ev.a = obj;
  ev.b = elem;
  ev.lo = 0;
  ev.width = 32;
  ev.value = LogicVec::fromInt(32, static_cast<int64_t>(next & 0xffffffffu));
  k_->schedule(std::max(at, k_->now), std::move(ev), 0);
}

}  // namespace vams::dig
