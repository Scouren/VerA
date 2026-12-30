// The stratified event queue of IEEE 1364-2005 clause 11, laid out for a run that schedules millions of events:
//
//   * a time slot is four flat vectors (Active, Inactive, Nba, Postponed) read from a head index; slots are used again
//     with their capacity, so a run in steady state allocates nothing per event and nothing per slot;
//   * a time less than kWheel ticks ahead has its slot in a wheel, a table by the low bits of the time, with a bit per
//     place that is taken: scheduling is an index, the next time a search for a bit;
//   * times further away wait in a min-heap of (time, slot) beside an open-addressing table time -> slot. They move to
//     the wheel when time has come near enough, slot and all, so the order within a slot does not depend on the way.
//
// Order: first in, first out within a region, the regions in the order of 11.3/11.4.
#pragma once
#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <type_traits>
#include <utility>
#include <vector>

#include "vams/sim/scheduler.h"  // sim::Region

namespace vams::dig {

template <class Event>
class EventQueue {
  static_assert(std::is_trivially_copyable_v<Event>);

 public:
  // (A time that has passed counts as now.)
  void schedule(uint64_t time, const Event& ev, sim::Region r = sim::Region::Active) {
    if (time <= now_ && running_ != kNone) return slots_[running_].region[static_cast<size_t>(r)].items.push_back(ev);
    slots_[slotFor(std::max(time, now_))].region[static_cast<size_t>(r)].items.push_back(ev);
  }
  uint64_t now() const { return now_; }
  bool empty() const { return !near_.any() && heap_.empty(); }
  void stop() { stopped_ = true; }
  bool stopped() const { return stopped_; }

  bool nextTime(uint64_t& t) const {
    uint32_t id;
    return front(t, id);
  }
  std::vector<uint64_t> times() const {
    std::vector<uint64_t> r;
    forEachSlot([&](uint64_t t, const Slot&) { r.push_back(t); });
    std::ranges::sort(r);
    return r;
  }
  // Every event still to run, with its time (the times in no particular order).
  template <class Fn>
  void forEachPending(Fn&& fn) const {
    forEachSlot([&](uint64_t t, const Slot& s) {
      for (const Region& r : s.region)
        for (size_t i = r.head; i < r.items.size(); ++i) fn(t, r.items[i]);
    });
  }
  bool holds(uint64_t time) const {
    const uint32_t id = find(time);
    return id != kNone && !slots_[id].done();
  }

  // While a slot runs: no event is left in it.
  bool idleNow() const { return slots_[running_].done(); }
  // ... whether an event of its non-blocking region is one of those.
  template <class Fn>
  bool anyNba(Fn&& fn) const {
    const Region& r = slots_[running_].region[kNba];
    return std::any_of(r.items.begin() + static_cast<std::ptrdiff_t>(r.head), r.items.end(), fn);
  }
  // ... the time of the next slot, if any.
  bool nextAfterNow(uint64_t& t) const {
    const uint64_t ahead = near_.next(now_);
    if (!ahead && heap_.empty()) return false;
    t = ahead ? now_ + ahead : heap_.front().first;
    return true;
  }

  // While a slot runs: every event there is goes; the running slot stays.
  void clear() {
    forEachSlot([&](uint64_t t, const Slot& s) {
      const uint32_t id = static_cast<uint32_t>(&s - slots_.data());
      slots_[id].clear();
      if (id == running_) return;
      if (inWheel(t)) near_.reset(t);
      free_.push_back(id);
    });
    heap_.clear();
    std::ranges::fill(vals_, kNone);
    count_ = 0;
  }

  // The running slot, in which nothing is left, becomes the slot of time `t`: later than now, before every other slot.
  void advance(uint64_t t) {
    near_.reset(now_);
    now_ = t;
    wheel_[t % kWheel] = running_;
    near_.set(t);
    drawNear();
  }

  template <class Client>
  void run(Client& client, uint64_t limit = UINT64_MAX) {
    runUntil(client, limit);
  }
  template <class Client>
  void runUntil(Client& client, uint64_t horizon) {
    uint64_t t;
    uint32_t id;
    while (!stopped_ && front(t, id) && t <= horizon) {
      begin(t, id);
      client.beginSlot(now_);
      do {
        runActive(client, id);
      } while (!stopped_ && (nextRegion(client, id) || !slots_[id].done()));
      end(id);  // (also when stopped)
    }
  }

 private:
  static constexpr uint32_t kNone = UINT32_MAX;
  static constexpr uint64_t kWheel = 4096;  // ticks: a power of two, and at most 64 * 64 (Near)
  enum : size_t { kActive, kInactive, kNba, kPostponed };
  static_assert(size_t(sim::Region::Active) == kActive && size_t(sim::Region::Inactive) == kInactive &&
                size_t(sim::Region::Nba) == kNba && size_t(sim::Region::Postponed) == kPostponed);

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
    std::array<Region, 4> region;
    bool done() const {
      return region[kActive].done() && region[kInactive].done() && region[kNba].done() && region[kPostponed].done();
    }
    void clear() {
      for (Region& r : region) r.reset();
    }
  };

  // Which places of the wheel are taken: a bit each, and a bit per word that has some.
  struct Near {
    std::array<uint64_t, kWheel / 64> words{};
    uint64_t some = 0;
    static_assert(kWheel / 64 <= 64);
    bool any() const { return some != 0; }
    bool test(uint64_t t) const { return words[t / 64 % words.size()] >> t % 64 & 1; }
    void set(uint64_t t) {
      const size_t w = t / 64 % words.size();
      words[w] |= uint64_t(1) << t % 64;
      some |= uint64_t(1) << w;
    }
    void reset(uint64_t t) {
      const size_t w = t / 64 % words.size();
      words[w] &= ~(uint64_t(1) << t % 64);
      if (!words[w]) some &= ~(uint64_t(1) << w);
    }
    // How far behind `t` the next taken place is, 0: there is none but that of `t` itself.
    uint64_t next(uint64_t t) const {
      const uint64_t from = t + 1;
      if (const uint64_t rest = words[from / 64 % words.size()] >> from % 64)
        return 1 + static_cast<uint64_t>(std::countr_zero(rest));
      // The words behind that one, round the wheel and back to it.
      const uint64_t w = from / 64 % words.size(), order = std::rotr(some, static_cast<int>((w + 1) % 64));
      if (!order) return 0;
      const uint64_t steps = static_cast<uint64_t>(std::countr_zero(order)) + 1;
      const uint64_t place = (from / 64 + steps) * 64;
      const uint64_t ahead = place + static_cast<uint64_t>(std::countr_zero(words[place / 64 % words.size()])) - t;
      return ahead < kWheel ? ahead : 0;
    }
  };

  bool inWheel(uint64_t t) const { return t - now_ < kWheel; }

  // The earliest slot.
  bool front(uint64_t& t, uint32_t& id) const {
    if (near_.any()) {
      t = near_.test(now_) ? now_ : now_ + near_.next(now_);
      id = wheel_[t % kWheel];
      return true;
    }
    if (heap_.empty()) return false;
    t = heap_.front().first, id = heap_.front().second;
    return true;
  }
  void begin(uint64_t t, uint32_t id) {
    now_ = t;
    running_ = id;
    drawNear();
  }
  void end(uint32_t id) {
    near_.reset(now_);
    slots_[id].clear();
    free_.push_back(id);
    running_ = kNone;
  }

  template <class Client>
  void runActive(Client& client, uint32_t id) {
    while (!stopped_) {
      Region& active = slots_[id].region[kActive];  // read again: scheduling may grow slots_
      if (active.done()) return;
      Event ev = active.items[active.head++];
      if (active.done()) active.reset();
      client.execute(ev);
    }
  }
  // The active region is empty. What comes next moves there; true: something did, or a hook of the client ran.
  template <class Client>
  bool nextRegion(Client& client, uint32_t id) {
    auto activate = [&](size_t r) {
      Slot& s = slots_[id];
      if (s.region[r].done()) return false;
      s.region[kActive].take(s.region[r]);
      return true;
    };
    if constexpr (requires { client.explicitEvents(); })  // Verilog-AMS 8.5.1 region 1b
      if (client.explicitEvents()) return true;
    if (activate(kInactive)) return true;
    if constexpr (requires { client.readWrite(); })
      if (client.readWrite()) return true;
    if constexpr (requires { client.beforeNba(); })  // cbNBASynch (IEEE 1364-2005 27.33.2)
      if (client.beforeNba()) return true;
    if (activate(kNba)) return true;
    if constexpr (requires { client.macroProcess(); })  // Verilog-AMS 8.5.1 region 3b
      if (client.macroProcess()) return true;
    if constexpr (requires { client.beforeReadOnly(); })  // cbAtEndOfSimTime (27.33.2)
      if (client.beforeReadOnly()) return true;
    if (!slots_[id].region[kPostponed].done()) runPostponed(client, id);
    client.endOfSlot();
    return false;
  }
  template <class Client>
  void runPostponed(Client& client, uint32_t id) {
    std::vector<Event> postponed;
    postponed.swap(slots_[id].region[kPostponed].items);
    slots_[id].region[kPostponed].head = 0;
    for (Event& ev : postponed) client.execute(ev);
    postponed.clear();
    std::vector<Event>& items = slots_[id].region[kPostponed].items;
    if (items.empty()) items.swap(postponed);  // keep the capacity
  }

  uint32_t slotFor(uint64_t time) {
    if (!inWheel(time)) return farSlot(time);
    uint32_t& id = wheel_[time % kWheel];
    if (!near_.test(time)) {
      near_.set(time);
      id = newSlot();
    }
    return id;
  }
  uint32_t newSlot() {
    if (free_.empty()) {
      slots_.emplace_back();
      return static_cast<uint32_t>(slots_.size() - 1);
    }
    const uint32_t id = free_.back();
    free_.pop_back();
    return id;
  }
  uint32_t find(uint64_t time) const {
    if (inWheel(time)) return near_.test(time) ? wheel_[time % kWheel] : kNone;
    return lookUp(time);
  }
  template <class Fn>
  void forEachSlot(Fn&& fn) const {
    for (uint64_t t = now_; t - now_ < kWheel;) {
      if (near_.test(t)) fn(t, slots_[wheel_[t % kWheel]]);
      const uint64_t ahead = near_.next(t);
      if (!ahead) break;
      t += ahead;
    }
    for (const Entry& e : heap_) fn(e.first, slots_[e.second]);
  }

  // ---- far times ----
  using Entry = std::pair<uint64_t, uint32_t>;  // (time, slot)
  static bool later(const Entry& x, const Entry& y) { return x.first > y.first; }

  uint32_t farSlot(uint64_t time) {
    uint32_t id = lookUp(time);
    if (id != kNone) return id;
    id = newSlot();
    heap_.emplace_back(time, id);
    std::push_heap(heap_.begin(), heap_.end(), later);
    insert(time, id);
    return id;
  }
  void popFar() {
    erase(heap_.front().first);
    std::pop_heap(heap_.begin(), heap_.end(), later);
    heap_.pop_back();
  }
  // Time has moved: far times that the wheel reaches go there.
  void drawNear() {
    while (!heap_.empty() && inWheel(heap_.front().first)) {
      const auto [t, id] = heap_.front();
      popFar();
      wheel_[t % kWheel] = id;
      near_.set(t);
    }
  }

  // time -> slot: open addressing with linear probing (no allocation per insertion; deletion shifts the run back, so
  // there are no tombstones).
  static uint64_t hashOf(uint64_t t) { return t * 0x9E3779B97F4A7C15ull; }
  size_t home(uint64_t t) const { return static_cast<size_t>(hashOf(t) >> shift_); }
  uint32_t lookUp(uint64_t t) const {
    if (!count_) return kNone;
    const size_t mask = keys_.size() - 1;
    for (size_t i = home(t);; i = (i + 1) & mask) {
      if (vals_[i] == kNone) return kNone;
      if (keys_[i] == t) return vals_[i];
    }
  }
  void insert(uint64_t t, uint32_t v) {
    if ((count_ + 1) * 2 > keys_.size()) grow();
    const size_t mask = keys_.size() - 1;
    size_t i = home(t);
    while (vals_[i] != kNone) i = (i + 1) & mask;
    keys_[i] = t;
    vals_[i] = v;
    ++count_;
  }
  void erase(uint64_t t) {
    const size_t mask = keys_.size() - 1;
    size_t i = home(t);
    while (keys_[i] != t || vals_[i] == kNone) {
      if (vals_[i] == kNone) return;
      i = (i + 1) & mask;
    }
    vals_[i] = kNone;
    --count_;
    for (size_t j = (i + 1) & mask; vals_[j] != kNone; j = (j + 1) & mask) {  // backward shift
      size_t h = home(keys_[j]);
      bool movable = i <= j ? (h <= i || h > j) : (h <= i && h > j);
      if (!movable) continue;
      keys_[i] = keys_[j], vals_[i] = vals_[j], vals_[j] = kNone;
      i = j;
    }
  }
  void grow() {
    std::vector<uint64_t> oldKeys = std::move(keys_);
    std::vector<uint32_t> oldVals = std::move(vals_);
    size_t n = std::max<size_t>(16, oldKeys.size() * 2);
    keys_.assign(n, 0);
    vals_.assign(n, kNone);
    shift_ = static_cast<unsigned>(64 - std::countr_zero(n));
    count_ = 0;
    for (size_t i = 0; i < oldKeys.size(); ++i)
      if (oldVals[i] != kNone) insert(oldKeys[i], oldVals[i]);
  }

  std::vector<Slot> slots_;
  std::vector<uint32_t> free_;
  Near near_;
  std::array<uint32_t, kWheel> wheel_;  // the slot of each taken place
  std::vector<Entry> heap_;
  std::vector<uint64_t> keys_;
  std::vector<uint32_t> vals_;
  size_t count_ = 0;
  unsigned shift_ = 64;
  uint64_t now_ = 0;
  uint32_t running_ = kNone;
  bool stopped_ = false;
};

}  // namespace vams::dig
