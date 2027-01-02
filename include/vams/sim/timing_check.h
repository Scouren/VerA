// System timing checks (IEEE 1364-2005 clause 15), as state machines over event times.
//
// The client tells a check about every transition of its reference and data signals
// (with the value before and after, and whether the event's `&&&` condition holds);
// the check filters them by its edges and answers whether the event reports a violation
// (15.2, 15.3: the windows of Tables 15-1 to 15-12). $timeskew and $fullskew also
// report from a timer: deadline() says when the client has to call expire().
//
// Times are in simulation ticks. Limits are not negative here (negative limits of
// $setuphold and $recrem are the client's to clamp, 15.5.1).
#pragma once
#include <cstdint>
#include <deque>

#include "vams/base/logic.h"

namespace vams::sim {

enum class TimingCheckKind : uint8_t {
  Setup,
  Hold,
  Setuphold,
  Recovery,
  Removal,
  Recrem,
  Skew,
  Timeskew,
  Fullskew,
  Period,
  Width,
  Nochange
};

// A set of transitions: bit from * 3 + to, with 0, 1, x = 0, 1, 2 (z reads as x).
using EdgeSet = uint16_t;
constexpr EdgeSet kAnyEdge = 0x1FF & ~(1u << 0 | 1u << 4 | 1u << 8);  // every change of value
constexpr EdgeSet kPosedge = (1u << 1) | (1u << 2) | (1u << 7);       // 01 0x x1 (15.4)
constexpr EdgeSet kNegedge = (1u << 3) | (1u << 5) | (1u << 6);       // 10 1x x0
inline int edgeIndex(Bit b) {
  return b == Bit::Zero ? 0 : b == Bit::One ? 1 : 2;
}
inline bool edgeIn(EdgeSet s, Bit from, Bit to) {
  return (s >> (edgeIndex(from) * 3 + edgeIndex(to))) & 1;
}
// The edge descriptor `vw` of `edge [...]` (15.4): v and w among 0, 1, x, z; 0 if it is not one.
EdgeSet edgeDescriptor(char v, char w);
// The opposite transitions (a $width's data event).
EdgeSet reverseEdges(EdgeSet s);

struct TimingCheckSpec {
  TimingCheckKind kind = TimingCheckKind::Setup;
  EdgeSet refEdges = kAnyEdge, dataEdges = kAnyEdge;
  uint64_t limit = 0;  // $setuphold: setup limit, $recrem: recovery limit, $fullskew: reference-first limit
  // $setuphold: hold limit, $recrem: removal limit, $fullskew: data-first limit
  uint64_t limit2 = 0;
  uint64_t threshold = 0;                         // $width
  int64_t startOffset = 0, endOffset = 0;         // $nochange: a positive one extends the window (15.3.6)
  bool eventBased = false, remainActive = false;  // $timeskew, $fullskew
  // $setuphold / $recrem whose window was shifted to end or start at the reference (15.5.1): simultaneous events are
  // outside it
  bool openAtReference = false;
};

class TimingCheck {
 public:
  explicit TimingCheck(const TimingCheckSpec& s) : spec_(s) {}
  const TimingCheckSpec& spec() const { return spec_; }
  void setSpec(const TimingCheckSpec& s) { spec_ = s; }  // new limits; the events seen stay
  // A transition of the reference (or data) signal at `t`. True: a violation.
  bool reference(uint64_t t, Bit from, Bit to, bool condition = true);
  bool data(uint64_t t, Bit from, Bit to, bool condition = true);
  static constexpr uint64_t kNever = UINT64_MAX;
  uint64_t deadline() const { return timer_; }  // $timeskew / $fullskew: when expire() is due
  bool expire(uint64_t t);

  // What a run has made of it, for a run that is saved. (Every member is named here: whoever adds one decides.)
  template <class Fn>
  void state(Fn&& f) {
    auto& [spec, refs, datas, haveRef, haveData, lastRef, lastData, active, refFirst, stamp, timer, inWindow,
           windowStart, windowEnd, windowEndSet, firstData, widthOpen] = *this;
    f(refs, datas, haveRef, haveData, lastRef, lastData, active, refFirst, stamp, timer, inWindow, windowStart,
      windowEnd, windowEndSet, firstData, widthOpen);
  }

 private:
  bool refEvent(uint64_t t);
  bool dataEvent(uint64_t t);
  void prune(std::deque<uint64_t>& q, uint64_t t, uint64_t span);
  TimingCheckSpec spec_;
  std::deque<uint64_t> refs_, datas_;  // recent event times
  bool haveRef_ = false, haveData_ = false;
  uint64_t lastRef_ = 0, lastData_ = 0;
  // $timeskew / $fullskew
  bool active_ = false;
  bool refFirst_ = true;
  uint64_t stamp_ = 0;
  uint64_t timer_ = kNever;
  // $nochange
  bool inWindow_ = false;
  uint64_t windowStart_ = 0, windowEnd_ = 0;
  bool windowEndSet_ = false;
  uint64_t firstData_ = kNever;  // the first data event inside the open window
  // $width: the stamp is consumed by its pulse's end
  bool widthOpen_ = false;
};

// The notifier's next value after a violation (15.5, Table 15-13): x -> 0, 0 -> 1, 1 -> 0, z -> z.
inline Bit notifierToggle(Bit b) {
  return b == Bit::X ? Bit::Zero : b == Bit::Zero ? Bit::One : b == Bit::One ? Bit::Zero : Bit::Z;
}

}  // namespace vams::sim
