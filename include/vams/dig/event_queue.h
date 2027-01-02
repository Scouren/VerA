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
#include <deque>
#include <type_traits>
#include <utility>
#include <vector>

#include "vams/sim/scheduler.h"  // sim::Region

namespace vams::dig {

template <class Event>
class EventQueue {
  static_assert(std::is_trivially_copyable_v<Event>);

 public:
  // An event for a time that has passed is one for now: processes that waited for `<= #d` run late when their component
  // leaves its kernel, at the time of their edge (cycle.cpp), and what they wake is woken now.
  void schedule(uint64_t time, const Event& ev, sim::Region r = sim::Region::Active) { list(time, r).push() = ev; }

  // The events of a region, in the order in which they run.
  static inline bool tight = false;  // for tests: a list is always full, and moves with every event (VERA_DIG_SHAKE)
  struct List {
    Event* items = nullptr;
    uint32_t head = 0, size = 0, capacity = 0;  // [head, size) are still to run
    List() = default;
    List(const List&) = delete;
    List& operator=(const List&) = delete;
    ~List() { delete[] items; }
    bool done() const { return head == size; }
    Event* last() const { return done() ? nullptr : items + size - 1; }
    Event& push() {
      if (size == capacity) [[unlikely]]
        grow();
      return items[size++];
    }
    void clear() { head = size = 0; }
    void take(List& from) {  // this one is empty: it becomes `from`
      clear();
      std::swap(items, from.items), std::swap(capacity, from.capacity);
      std::swap(head, from.head), std::swap(size, from.size);
    }
    // There is no place behind the last one: those before the first are used again when they are half of all (a loop
    // without time never empties its list), else the list gets longer.
    [[gnu::noinline]] void grow() {
      if (head && head >= capacity / 2) {
        std::copy(items + head, items + size, items);
        size -= std::exchange(head, 0);
        return;
      }
      capacity = tight ? capacity + 1 : std::max<uint32_t>(16, capacity * 2);
      Event* const more = new Event[capacity];
      std::copy(items, items + size, more);
      delete[] std::exchange(items, more);
    }
  };
  // Where an event for `time` goes; good until the next call.
  List& list(uint64_t time, sim::Region r = sim::Region::Active) {
    Slot* const s = time <= now_ && running_ ? running_ : slotFor(std::max(time, now_));
    return s->region[static_cast<size_t>(r)];
  }
  uint64_t now() const { return now_; }
  bool empty() const { return !near_.any() && heap_.empty(); }
  void stop() { stopped_ = true; }
  // The time step that runs stands still, as it is, and the next `runUntil` goes on there.
  void pause() { stopped_ = paused_ = true; }
  bool paused() const { return paused_; }
  bool stopped() const { return stopped_; }

  bool nextTime(uint64_t& t) const {
    Slot* s;
    return front(t, s);
  }
  std::vector<uint64_t> times() const {
    std::vector<uint64_t> r;
    forEachSlot([&](uint64_t t, const Slot&) { r.push_back(t); });
    std::ranges::sort(r);
    return r;
  }
  // Every list with events that are still to run: fn(time, region, list).
  template <class Fn>
  void forEachList(Fn&& fn) const {
    forEachSlot([&](uint64_t t, const Slot& s) {
      for (size_t r = 0; r < s.region.size(); ++r)
        if (!s.region[r].done()) fn(t, static_cast<sim::Region>(r), s.region[r]);
    });
  }
  // Of an empty queue: the time begins at `t`.
  void startAt(uint64_t t) { now_ = t; }
  // Something runs in the time slot of now before the events there; that slot is run to its end by `run`.
  template <class Fn>
  void before(Fn&& fn) {
    begin(now_, *slotFor(now_));
    fn();
    running_ = nullptr;
  }
  // Every event still to run, with its time (the times in no particular order).
  template <class Fn>
  void forEachPending(Fn&& fn) const {
    forEachSlot([&](uint64_t t, const Slot& s) {
      for (const List& r : s.region)
        for (uint32_t i = r.head; i < r.size; ++i) fn(t, r.items[i]);
    });
  }
  bool holds(uint64_t time) const {
    const Slot* s = inWheel(time) ? near_.test(time) ? wheel_[time % kWheel] : nullptr : lookUp(time);
    return s && !s->done();
  }

  // While a slot runs: no event is left in it.
  bool idleNow() const { return running_->done(); }
  // ... whether an event of its non-blocking region is one of those.
  template <class Fn>
  bool anyNba(Fn&& fn) const {
    const List& r = running_->region[kNba];
    return std::any_of(r.items + r.head, r.items + r.size, fn);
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
    forEachSlot([&](uint64_t t, Slot& s) {
      s.clear();
      if (&s == running_) return;
      if (inWheel(t)) near_.reset(t);
      free_.push_back(&s);
    });
    heap_.clear();
    std::ranges::fill(vals_, nullptr);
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
    if (std::exchange(paused_, false)) stopped_ = false;
    uint64_t t;
    Slot* s;
    while (!stopped_ && front(t, s) && t <= horizon) {
      begin(t, *s);
      client.beginSlot(now_);
      do {
        runActive(client, s->region[kActive]);
      } while (!stopped_ && (nextRegion(client, *s) || !s->done()));
      if (paused_) [[unlikely]] {
        running_ = nullptr;
        return;
      }
      end(*s);  // (also when stopped)
    }
  }

 private:
  static constexpr uint64_t kWheel = 4096;  // ticks: a power of two, and at most 64 * 64 (Near)
  enum : size_t { kActive, kInactive, kNba, kPostponed };
  static_assert(size_t(sim::Region::Active) == kActive && size_t(sim::Region::Inactive) == kInactive &&
                size_t(sim::Region::Nba) == kNba && size_t(sim::Region::Postponed) == kPostponed);

  struct Slot {
    std::array<List, 4> region;
    bool done() const {
      return region[kActive].done() && region[kInactive].done() && region[kNba].done() && region[kPostponed].done();
    }
    void clear() {
      for (List& r : region) r.clear();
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
  bool front(uint64_t& t, Slot*& s) const {
    if (near_.any()) {
      t = near_.test(now_) ? now_ : now_ + near_.next(now_);
      s = wheel_[t % kWheel];
      return true;
    }
    if (heap_.empty()) return false;
    t = heap_.front().first, s = heap_.front().second;
    return true;
  }
  void begin(uint64_t t, Slot& s) {
    now_ = t;
    running_ = &s;
    drawNear();
  }
  void end(Slot& s) {
    near_.reset(now_);
    s.clear();
    free_.push_back(&s);
    running_ = nullptr;
  }

  template <class Client>
  void runActive(Client& client, List& active) {
    while (!stopped_ && !active.done()) {
      const Event ev = active.items[active.head++];
      if (active.done()) active.clear();
      client.execute(ev);
    }
  }
  // The active region is empty. What comes next moves there; true: something did, or a hook of the client ran.
  template <class Client>
  bool nextRegion(Client& client, Slot& s) {
    auto activate = [&](size_t r) {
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
    List& last = s.region[kPostponed];
    for (const uint32_t there = last.size; last.head < there;) {  // (what comes in the meantime waits for another turn)
      const Event ev = last.items[last.head++];
      client.execute(ev);
    }
    if (last.done()) last.clear();
    client.endOfSlot();
    return false;
  }

  Slot* slotFor(uint64_t time) {
    if (!inWheel(time)) return farSlot(time);
    Slot*& s = wheel_[time % kWheel];
    if (!near_.test(time)) {
      near_.set(time);
      s = newSlot();
    }
    return s;
  }
  Slot* newSlot() {
    if (free_.empty()) return &slots_.emplace_back();
    Slot* const s = free_.back();
    free_.pop_back();
    return s;
  }
  template <class Fn>
  void forEachSlot(Fn&& fn) const {
    for (uint64_t t = now_; t - now_ < kWheel;) {
      if (near_.test(t)) fn(t, *wheel_[t % kWheel]);
      const uint64_t ahead = near_.next(t);
      if (!ahead) break;
      t += ahead;
    }
    for (const Entry& e : heap_) fn(e.first, *e.second);
  }

  // ---- far times ----
  using Entry = std::pair<uint64_t, Slot*>;
  static bool later(const Entry& x, const Entry& y) { return x.first > y.first; }

  Slot* farSlot(uint64_t time) {
    if (Slot* s = lookUp(time)) return s;
    Slot* const s = newSlot();
    heap_.emplace_back(time, s);
    std::push_heap(heap_.begin(), heap_.end(), later);
    insert(time, s);
    return s;
  }
  void popFar() {
    erase(heap_.front().first);
    std::pop_heap(heap_.begin(), heap_.end(), later);
    heap_.pop_back();
  }
  // Time has moved: far times that the wheel reaches go there.
  void drawNear() {
    while (!heap_.empty() && inWheel(heap_.front().first)) {
      const auto [t, s] = heap_.front();
      popFar();
      wheel_[t % kWheel] = s;
      near_.set(t);
    }
  }

  // time -> slot: open addressing with linear probing (no allocation per insertion; deletion shifts the run back, so
  // there are no tombstones).
  static uint64_t hashOf(uint64_t t) { return t * 0x9E3779B97F4A7C15ull; }
  size_t home(uint64_t t) const { return static_cast<size_t>(hashOf(t) >> shift_); }
  Slot* lookUp(uint64_t t) const {
    if (!count_) return nullptr;
    const size_t mask = keys_.size() - 1;
    for (size_t i = home(t);; i = (i + 1) & mask) {
      if (!vals_[i]) return nullptr;
      if (keys_[i] == t) return vals_[i];
    }
  }
  void insert(uint64_t t, Slot* v) {
    if ((count_ + 1) * 2 > keys_.size()) grow();
    const size_t mask = keys_.size() - 1;
    size_t i = home(t);
    while (vals_[i]) i = (i + 1) & mask;
    keys_[i] = t;
    vals_[i] = v;
    ++count_;
  }
  void erase(uint64_t t) {
    const size_t mask = keys_.size() - 1;
    size_t i = home(t);
    while (keys_[i] != t || !vals_[i]) {
      if (!vals_[i]) return;
      i = (i + 1) & mask;
    }
    vals_[i] = nullptr;
    --count_;
    for (size_t j = (i + 1) & mask; vals_[j]; j = (j + 1) & mask) {  // backward shift
      size_t h = home(keys_[j]);
      bool movable = i <= j ? (h <= i || h > j) : (h <= i && h > j);
      if (!movable) continue;
      keys_[i] = keys_[j], vals_[i] = vals_[j], vals_[j] = nullptr;
      i = j;
    }
  }
  void grow() {
    std::vector<uint64_t> oldKeys = std::move(keys_);
    std::vector<Slot*> oldVals = std::move(vals_);
    size_t n = std::max<size_t>(16, oldKeys.size() * 2);
    keys_.assign(n, 0);
    vals_.assign(n, nullptr);
    shift_ = static_cast<unsigned>(64 - std::countr_zero(n));
    count_ = 0;
    for (size_t i = 0; i < oldKeys.size(); ++i)
      if (oldVals[i]) insert(oldKeys[i], oldVals[i]);
  }

  std::deque<Slot> slots_;  // (they stay where they are)
  std::vector<Slot*> free_;
  Near near_;
  std::array<Slot*, kWheel> wheel_;  // of each taken place
  std::vector<Entry> heap_;
  std::vector<uint64_t> keys_;
  std::vector<Slot*> vals_;
  size_t count_ = 0;
  unsigned shift_ = 64;
  uint64_t now_ = 0;
  Slot* running_ = nullptr;
  bool stopped_ = false, paused_ = false;
};

}  // namespace vams::dig
