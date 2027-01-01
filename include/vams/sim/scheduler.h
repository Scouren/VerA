// The stratified event queue of IEEE 1364-2005 clause 11, independent of what an event is.
//
// One time slot holds four regions, emptied in this order (11.3, 11.4):
//   Active     process resumptions, continuous-assignment and primitive evaluations,
//              driver updates; first in, first out
//   Inactive   #0 resumptions: moved to Active when Active is empty
//   Nba        non-blocking assignment updates: moved to Active when both are empty
//   Postponed  $strobe and $monitor: run once nothing else is left at this time
// Then time advances to the next slot that holds events.
//
// The client owns what an event means. `run(client)` calls
//   client.beginSlot(time)      before the first event of a time slot
//   client.execute(event)       for every event, in order
//   client.readWrite()          (optional) when Active and Inactive are empty, before the
//                               Nba updates; true if it ran something (it may schedule)
//   client.endOfSlot()          when the slot is empty ($monitor runs here); it may
//                               schedule more events at the same time
// and returns when no event is left or stop() was called. A process is resumed by an
// event the client defines (a process id and a generation that drops stale wake-ups):
// the interpreter's threads and compiled code use the same queue.
#pragma once
#include <cstdint>
#include <deque>
#include <map>
#include <vector>
#include <utility>

namespace vams::sim {

enum class Region : uint8_t { Active, Inactive, Nba, Postponed };

template <class Event>
class Scheduler {
 public:
  void schedule(uint64_t time, Event ev, Region r = Region::Active) {
    Slot& s = queue_[time];
    (r == Region::Active     ? s.active
     : r == Region::Inactive ? s.inactive
     : r == Region::Nba      ? s.nba
                             : s.postponed)
        .push_back(std::move(ev));
  }
  uint64_t now() const { return now_; }
  bool empty() const { return queue_.empty(); }
  void stop() { stopped_ = true; }
  bool stopped() const { return stopped_; }

  // The time of the earliest slot that holds events (false: none).
  bool nextTime(uint64_t& t) const {
    if (queue_.empty()) return false;
    t = queue_.begin()->first;
    return true;
  }

  // The times of the slots that hold events, in order (the VPI's time queues, 26.6.39).
  std::vector<uint64_t> times() const {
    std::vector<uint64_t> r;
    for (const auto& kv : queue_) r.push_back(kv.first);
    return r;
  }

  // Whether the slot at `time` still holds an event (the VPI's current time queue, 26.6.39 c).
  bool holds(uint64_t time) const {
    auto it = queue_.find(time);
    if (it == queue_.end()) return false;
    const Slot& s = it->second;
    return !s.active.empty() || !s.inactive.empty() || !s.nba.empty() || !s.postponed.empty();
  }

  // Runs the slots up to and including time `limit` (all of them: UINT64_MAX).
  template <class Client>
  void run(Client& client, uint64_t limit = UINT64_MAX) {
    runUntil(client, limit);
  }
  // The slots at times <= horizon (a mixed-signal run steps the digital half this way).
  template <class Client>
  void runUntil(Client& client, uint64_t horizon) {
    while (!stopped_ && !queue_.empty() && queue_.begin()->first <= horizon) {
      auto it = queue_.begin();
      now_ = it->first;
      Slot& slot = it->second;
      client.beginSlot(now_);
      for (;;) {
        if (stopped_) break;
        if (!slot.active.empty()) {
          Event ev = std::move(slot.active.front());
          slot.active.pop_front();
          client.execute(ev);
          continue;
        }
        if (!slot.inactive.empty()) {
          slot.active.swap(slot.inactive);
          continue;
        }
        // A client with read-write synchronisation (the VPI's cbReadWriteSynch, IEEE
        // 1364-2005 27.33, Verilog-AMS 8.5.1): an inactive event, so once Active and
        // Inactive are empty and before the non-blocking updates.
        if constexpr (requires { client.readWrite(); }) {
          if (client.readWrite()) continue;
        }
        if (!slot.nba.empty()) {
          slot.active.swap(slot.nba);
          continue;
        }
        if (!slot.postponed.empty()) {
          std::deque<Event> postponed;
          postponed.swap(slot.postponed);
          for (Event& ev : postponed) client.execute(ev);
        }
        client.endOfSlot();
        if (slot.active.empty() && slot.inactive.empty() && slot.nba.empty() && slot.postponed.empty()) break;
      }
      queue_.erase(it);
    }
  }

 private:
  struct Slot {
    std::deque<Event> active, inactive, nba, postponed;
  };
  std::map<uint64_t, Slot> queue_;
  uint64_t now_ = 0;
  bool stopped_ = false;
};

}  // namespace vams::sim
