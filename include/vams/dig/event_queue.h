// The stratified event queue of IEEE 1364-2005 clause 11 (the semantics and the client
// interface of sim/scheduler.h), laid out for a run that schedules millions of events:
//
//   * a time slot is four flat vectors (Active, Inactive, Nba, Postponed) read from a head
//     index; slots are recycled with their capacity, so a run in steady state allocates
//     nothing per event and nothing per slot (std::deque allocated a block per few events
//     and four maps per slot);
//   * the pending times are a min-heap of (time, slot) beside an open-addressing table
//     time -> slot.
//
// Order: first in, first out within a region, the regions in the order of 11.3/11.4.
#pragma once
#include <algorithm>
#include <cstdint>
#include <utility>
#include <vector>

#include "vams/sim/scheduler.h"  // sim::Region

namespace vams::dig {

template <class Event>
class EventQueue {
 public:
  // A time that has passed is now: processes that waited for their delay run later than their edge, with its time
  // (Kernel::now), and what they wake is woken now.
  void schedule(uint64_t time, Event ev, sim::Region r = sim::Region::Active) {
    Slot& s = slots_[slotFor(std::max(time, now_))];
    (r == sim::Region::Active     ? s.active
     : r == sim::Region::Inactive ? s.inactive
     : r == sim::Region::Nba      ? s.nba
                                  : s.postponed)
        .items.push_back(std::move(ev));
  }
  uint64_t now() const { return now_; }
  bool empty() const { return heap_.empty(); }
  void stop() { stopped_ = true; }
  bool stopped() const { return stopped_; }

  bool nextTime(uint64_t& t) const {
    if (heap_.empty()) return false;
    t = heap_.front().first;
    return true;
  }
  std::vector<uint64_t> times() const {
    std::vector<uint64_t> r;
    for (const auto& e : heap_) r.push_back(e.first);
    std::ranges::sort(r);
    return r;
  }
  // Every event still to run, with its time (in no particular order).
  template <class Fn>
  void forEachPending(Fn&& fn) const {
    for (const auto& e : heap_) {
      const Slot& s = slots_[e.second];
      for (const Region* r : {&s.active, &s.inactive, &s.nba, &s.postponed})
        for (size_t i = r->head; i < r->items.size(); ++i) fn(e.first, r->items[i]);
    }
  }
  bool holds(uint64_t time) const {
    for (const auto& e : heap_)
      if (e.first == time) {
        const Slot& s = slots_[e.second];
        return !s.active.done() || !s.inactive.done() || !s.nba.done() || !s.postponed.done();
      }
    return false;
  }

  // While a slot runs: no event is left in its active region.
  bool idleNow() const {
    const Slot& s = slots_[heap_.front().second];
    return s.active.done() && s.inactive.done() && s.nba.done() && s.postponed.done();
  }
  // ... whether an event of its non-blocking region is one of those.
  template <class Fn>
  bool anyNba(Fn&& fn) const {
    const Region& r = slots_[heap_.front().second].nba;
    return std::any_of(r.items.begin() + static_cast<std::ptrdiff_t>(r.head), r.items.end(), fn);
  }
  // ... the time of the next slot, if any.
  bool nextAfterNow(uint64_t& t) const {
    if (heap_.size() < 2) return false;
    t = heap_[1].first;
    if (heap_.size() > 2) t = std::min(t, heap_[2].first);
    return true;
  }

  // While a slot runs: every event there is goes; the running slot stays.
  void clear() {
    const Entry mine = heap_.front();
    for (const Entry& e : heap_) {
      slots_[e.second].clear();
      if (e.second == mine.second) continue;
      erase(e.first);
      free_.push_back(e.second);
    }
    heap_.assign(1, mine);
    lastTime_ = mine.first, lastSlot_ = mine.second;
  }

  // The running slot, in which nothing is left, becomes the slot of time `t`: later than now,
  // before every other slot.
  void advance(uint64_t t) {
    const uint32_t id = heap_.front().second;
    erase(now_);
    insert(t, id);
    heap_.front().first = now_ = lastTime_ = t;
    lastSlot_ = id;
  }

  template <class Client>
  void run(Client& client, uint64_t limit = UINT64_MAX) {
    runUntil(client, limit);
  }
  template <class Client>
  void runUntil(Client& client, uint64_t horizon) {
    while (!stopped_ && !heap_.empty() && heap_.front().first <= horizon) {
      const uint32_t id = heap_.front().second;
      now_ = heap_.front().first;
      client.beginSlot(now_);
      for (;;) {
        if (stopped_) break;
        Slot& slot = slots_[id];  // re-read: scheduling may grow slots_
        if (!slot.active.done()) {
          Event ev = std::move(slot.active.items[slot.active.head++]);
          if (slot.active.done()) slot.active.reset();
          client.execute(ev);
          continue;
        }
        if constexpr (requires { client.explicitEvents(); }) {  // Verilog-AMS 8.5.1 region 1b
          if (client.explicitEvents()) continue;
        }
        if (!slots_[id].inactive.done()) {
          Slot& s = slots_[id];
          s.active.take(s.inactive);
          continue;
        }
        if constexpr (requires { client.readWrite(); }) {
          if (client.readWrite()) continue;
        }
        if constexpr (requires { client.beforeNba(); }) {  // cbNBASynch (IEEE 1364-2005 27.33.2)
          if (client.beforeNba()) continue;
        }
        if (!slots_[id].nba.done()) {
          Slot& s = slots_[id];
          s.active.take(s.nba);
          continue;
        }
        if constexpr (requires { client.macroProcess(); }) {  // Verilog-AMS 8.5.1 region 3b
          if (client.macroProcess()) continue;
        }
        if constexpr (requires { client.beforeReadOnly(); }) {  // cbAtEndOfSimTime (27.33.2)
          if (client.beforeReadOnly()) continue;
        }
        if (!slots_[id].postponed.done()) {
          std::vector<Event> postponed;
          postponed.swap(slots_[id].postponed.items);
          slots_[id].postponed.head = 0;
          for (Event& ev : postponed) client.execute(ev);
          postponed.clear();
          if (slots_[id].postponed.items.empty()) slots_[id].postponed.items.swap(postponed);  // keep the capacity
        }
        client.endOfSlot();
        const Slot& s = slots_[id];
        if (s.active.done() && s.inactive.done() && s.nba.done() && s.postponed.done()) break;
      }
      // The slot leaves the queue (also when stopped: as sim::Scheduler erases it).
      popFront();
    }
  }

 private:
  struct Region {
    std::vector<Event> items;
    size_t head = 0;
    bool done() const { return head == items.size(); }
    void reset() {
      items.clear();
      head = 0;
    }
    void take(Region& from) {  // this region is empty: it becomes `from`'s events
      items.swap(from.items);
      head = from.head;
      from.reset();
    }
  };
  struct Slot {
    Region active, inactive, nba, postponed;
    void clear() { active.reset(), inactive.reset(), nba.reset(), postponed.reset(); }
  };
  using Entry = std::pair<uint64_t, uint32_t>;  // (time, slot)
  static bool later(const Entry& x, const Entry& y) { return x.first > y.first; }

  // time -> slot: open addressing with linear probing (no allocation per insertion;
  // deletion shifts the run back, so there are no tombstones).
  static uint64_t hashOf(uint64_t t) { return t * 0x9E3779B97F4A7C15ull; }
  size_t home(uint64_t t) const { return static_cast<size_t>(hashOf(t) >> shift_); }
  uint32_t find(uint64_t t) const {
    if (keys_.empty()) return UINT32_MAX;
    const size_t mask = keys_.size() - 1;
    for (size_t i = home(t);; i = (i + 1) & mask) {
      if (vals_[i] == UINT32_MAX) return UINT32_MAX;
      if (keys_[i] == t) return vals_[i];
    }
  }
  void insert(uint64_t t, uint32_t v) {
    if ((count_ + 1) * 2 > keys_.size()) grow();
    const size_t mask = keys_.size() - 1;
    size_t i = home(t);
    while (vals_[i] != UINT32_MAX) i = (i + 1) & mask;
    keys_[i] = t;
    vals_[i] = v;
    ++count_;
  }
  void erase(uint64_t t) {
    const size_t mask = keys_.size() - 1;
    size_t i = home(t);
    while (keys_[i] != t || vals_[i] == UINT32_MAX) {
      if (vals_[i] == UINT32_MAX) return;
      i = (i + 1) & mask;
    }
    vals_[i] = UINT32_MAX;
    --count_;
    for (size_t j = (i + 1) & mask; vals_[j] != UINT32_MAX; j = (j + 1) & mask) {  // backward shift
      size_t h = home(keys_[j]);
      bool movable = i <= j ? (h <= i || h > j) : (h <= i && h > j);
      if (!movable) continue;
      keys_[i] = keys_[j], vals_[i] = vals_[j], vals_[j] = UINT32_MAX;
      i = j;
    }
  }
  void grow() {
    std::vector<uint64_t> oldKeys = std::move(keys_);
    std::vector<uint32_t> oldVals = std::move(vals_);
    size_t n = std::max<size_t>(16, oldKeys.size() * 2);
    keys_.assign(n, 0);
    vals_.assign(n, UINT32_MAX);
    shift_ = 64;
    for (size_t k = n; k > 1; k >>= 1) --shift_;
    count_ = 0;
    for (size_t i = 0; i < oldKeys.size(); ++i)
      if (oldVals[i] != UINT32_MAX) insert(oldKeys[i], oldVals[i]);
  }

  uint32_t slotFor(uint64_t time) {
    if (time == lastTime_ && lastSlot_ != UINT32_MAX) return lastSlot_;
    uint32_t id = find(time);
    if (id == UINT32_MAX) {
      if (!free_.empty()) {
        id = free_.back();
        free_.pop_back();
      } else {
        id = static_cast<uint32_t>(slots_.size());
        slots_.emplace_back();
      }
      heap_.emplace_back(time, id);
      std::push_heap(heap_.begin(), heap_.end(), later);
      insert(time, id);
    }
    lastTime_ = time;
    lastSlot_ = id;
    return id;
  }
  void popFront() {  // the slot at now_ leaves the queue
    size_t at = 0;
    if (heap_.front().first != now_)  // something was scheduled in the past: find the slot (not expected)
      for (size_t i = 0; i < heap_.size(); ++i)
        if (heap_[i].first == now_) at = i;
    const Entry e = heap_[at];
    if (at == 0) {
      std::pop_heap(heap_.begin(), heap_.end(), later);
      heap_.pop_back();
    } else {
      heap_[at] = heap_.back();
      heap_.pop_back();
      std::make_heap(heap_.begin(), heap_.end(), later);
    }
    erase(e.first);
    if (lastSlot_ == e.second) lastSlot_ = UINT32_MAX;
    slots_[e.second].clear();
    free_.push_back(e.second);
  }

  std::vector<uint64_t> keys_;
  std::vector<uint32_t> vals_;
  size_t count_ = 0;
  unsigned shift_ = 64;
  uint64_t lastTime_ = 0;
  uint32_t lastSlot_ = UINT32_MAX;
  std::vector<Slot> slots_;
  std::vector<uint32_t> free_;
  std::vector<Entry> heap_;
  uint64_t now_ = 0;
  bool stopped_ = false;
};

}  // namespace vams::dig
