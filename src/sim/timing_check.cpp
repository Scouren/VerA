// System timing checks (sim/timing_check.h). The windows are those of IEEE 1364-2005
// Tables 15-1 to 15-12; "( ... )" below is an open end, "[ ... ]" a closed one.
#include "vams/sim/timing_check.h"

#include <algorithm>

namespace vams::sim {

EdgeSet edgeDescriptor(char v, char w) {
  auto idx = [](char c) {
    return c == '0' ? 0 : c == '1' ? 1 : (c == 'x' || c == 'X' || c == 'z' || c == 'Z') ? 2 : -1;
  };
  int a = idx(v), b = idx(w);
  if (a < 0 || b < 0 || a == b) return 0;
  return static_cast<EdgeSet>(1u << (a * 3 + b));
}

EdgeSet reverseEdges(EdgeSet s) {
  EdgeSet r = 0;
  for (int f = 0; f < 3; ++f)
    for (int t = 0; t < 3; ++t)
      if (s >> (f * 3 + t) & 1) r |= static_cast<EdgeSet>(1u << (t * 3 + f));
  return r;
}

void TimingCheck::prune(std::deque<uint64_t>& q, uint64_t t, uint64_t span) {
  while (!q.empty() && t - q.front() > span) q.pop_front();
}

bool TimingCheck::reference(uint64_t t, Bit from, Bit to, bool cond) {
  using K = TimingCheckKind;
  if (spec_.kind == K::Width) {
    // The reference edge opens a pulse; the opposite edge ends it (Table 15-10).
    if (cond && edgeIn(spec_.refEdges, from, to)) {
      lastRef_ = t, widthOpen_ = true;
      return false;
    }
    if (widthOpen_ && edgeIn(reverseEdges(spec_.refEdges), from, to)) {
      widthOpen_ = false;
      if (!cond) return false;
      uint64_t w = t - lastRef_;
      return spec_.limit > 0 && w > spec_.threshold && w < spec_.limit;
    }
    return false;
  }
  if (spec_.kind == K::Nochange) {
    // A leading reference edge opens the window, the opposite edge closes it (Table 15-12).
    if (edgeIn(spec_.refEdges, from, to)) {
      if (!cond) return false;
      inWindow_ = true;
      windowEndSet_ = false;
      const int64_t start = static_cast<int64_t>(t) - spec_.startOffset;
      windowStart_ = static_cast<uint64_t>(std::max<int64_t>(start, 0));
      firstData_ = kNever;
      if (spec_.startOffset > 0)
        for (uint64_t s : datas_)
          if (s > windowStart_ && s <= t) firstData_ = std::min(firstData_, s);
      return firstData_ != kNever && spec_.endOffset >= 0;
    }
    if (inWindow_ && edgeIn(reverseEdges(spec_.refEdges), from, to)) {
      windowEnd_ = static_cast<uint64_t>(std::max<int64_t>(static_cast<int64_t>(t) + spec_.endOffset, 0));
      windowEndSet_ = true;
      inWindow_ = false;
      // A window that ends before this edge: only now is it known what was inside.
      return spec_.endOffset < 0 && firstData_ < windowEnd_;
    }
    return false;
  }
  if (!cond || !edgeIn(spec_.refEdges, from, to)) return false;
  return refEvent(t);
}

bool TimingCheck::data(uint64_t t, Bit from, Bit to, bool cond) {
  using K = TimingCheckKind;
  if (!cond || !edgeIn(spec_.dataEdges, from, to)) return false;
  if (spec_.kind == K::Nochange) {
    datas_.push_back(t);
    prune(datas_, t, static_cast<uint64_t>(std::max<int64_t>(spec_.startOffset, 0)));
    if (t <= windowStart_) return false;
    if (!inWindow_) return windowEndSet_ && t < windowEnd_;
    firstData_ = std::min(firstData_, t);
    return spec_.endOffset >= 0;
  }
  return dataEvent(t);
}

bool TimingCheck::refEvent(uint64_t t) {
  using K = TimingCheckKind;
  bool v = false;
  switch (spec_.kind) {
    case K::Setup:  // data is the stamp: (T - limit, T)
    case K::Removal:
      if (spec_.limit > 0) {
        prune(datas_, t, spec_.limit);
        for (uint64_t s : datas_) v = v || (s + spec_.limit > t && s < t);
      }
      break;
    case K::Hold:  // the reference is the stamp; a data event at the same time already passed: violation
    case K::Recovery:
      if (spec_.limit > 0 && haveData_ && lastData_ == t) v = true;
      refs_.push_back(t);
      prune(refs_, t, spec_.limit);
      break;
    case K::Setuphold:  // setup (T - tSU, T]; simultaneous data when only the hold limit is set
    case K::Recrem: {
      uint64_t first = spec_.kind == K::Setuphold ? spec_.limit : spec_.limit2;   // setup or removal
      uint64_t second = spec_.kind == K::Setuphold ? spec_.limit2 : spec_.limit;  // hold or recovery
      if (first > 0) {
        prune(datas_, t, first);
        for (uint64_t s : datas_) v = v || (s + first > t && (spec_.openAtReference ? s < t : s <= t));
      } else if (second > 0 && haveData_ && lastData_ == t && !spec_.openAtReference) {
        v = true;
      }
      refs_.push_back(t);
      prune(refs_, t, second);
      break;
    }
    case K::Skew: break;
    case K::Timeskew:
      active_ = true;
      refFirst_ = true;
      stamp_ = t;
      timer_ = spec_.eventBased ? kNever : t + spec_.limit;
      break;
    case K::Fullskew:
      if (active_ && !refFirst_) {  // the data event came first: this reference checks it
        if (t - stamp_ > spec_.limit2) v = true;
        if (!spec_.remainActive || !v) active_ = false, timer_ = kNever;
        if (!active_) break;
      }
      active_ = true;
      refFirst_ = true;
      stamp_ = t;
      timer_ = spec_.eventBased ? kNever : t + spec_.limit;
      break;
    case K::Period:  // the same edge is stamp and check (Table 15-11)
      if (haveRef_ && t - lastRef_ < spec_.limit) v = true;
      break;
    default: break;
  }
  haveRef_ = true;
  lastRef_ = t;
  return v;
}

bool TimingCheck::dataEvent(uint64_t t) {
  using K = TimingCheckKind;
  bool v = false;
  switch (spec_.kind) {
    case K::Setup:
    case K::Removal:
      datas_.push_back(t);
      prune(datas_, t, spec_.limit);
      break;
    case K::Hold:  // [s, s + limit)
    case K::Recovery:
      if (spec_.limit > 0) {
        prune(refs_, t, spec_.limit);
        for (uint64_t s : refs_) v = v || (s <= t && t < s + spec_.limit);
      }
      break;
    case K::Setuphold:
    case K::Recrem: {
      uint64_t first = spec_.kind == K::Setuphold ? spec_.limit : spec_.limit2;
      uint64_t second = spec_.kind == K::Setuphold ? spec_.limit2 : spec_.limit;
      if (second > 0) {
        prune(refs_, t, second);
        for (uint64_t s : refs_) v = v || ((spec_.openAtReference ? s < t : s <= t) && t < s + second);
      } else if (first > 0 && haveRef_ && lastRef_ == t && !spec_.openAtReference) {
        v = true;  // simultaneous, the data event second
      }
      datas_.push_back(t);
      prune(datas_, t, first);
      break;
    }
    case K::Skew:  // every data event more than `limit` after the last reference (15.3.1)
      if (haveRef_ && t - lastRef_ > spec_.limit) v = true;
      break;
    case K::Timeskew:
      if (!active_) break;
      if (t - stamp_ > spec_.limit) {
        v = spec_.eventBased || timer_ == kNever;  // timer-based: reported when the timer ran out
        if (!spec_.remainActive) active_ = false, timer_ = kNever;
      } else {
        active_ = false;  // satisfied: dormant until the next reference event
        timer_ = kNever;
      }
      break;
    case K::Fullskew:
      if (active_ && refFirst_) {
        if (t - stamp_ > spec_.limit) v = spec_.eventBased || timer_ == kNever;
        if (!spec_.remainActive || !v) {
          active_ = false;
          timer_ = kNever;
        }
        break;
      }
      active_ = true;
      refFirst_ = false;
      stamp_ = t;
      timer_ = spec_.eventBased ? kNever : t + spec_.limit2;
      break;
    default: break;
  }
  haveData_ = true;
  lastData_ = t;
  return v;
}

bool TimingCheck::expire(uint64_t t) {
  if (timer_ == kNever || t < timer_) return false;
  timer_ = kNever;
  if (!active_) return false;
  if (!spec_.remainActive) active_ = false;
  return true;
}

}  // namespace vams::sim
