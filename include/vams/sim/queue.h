// The stochastic analysis queues of IEEE 1364-2005 17.6 ($q_initialize, $q_add,
// $q_remove, $q_full, $q_exam), with the status codes of Table 17-16 and the statistics
// of Table 17-15. Times are whatever unit the caller uses.
#pragma once
#include <cstdint>
#include <deque>
#include <map>

namespace vams::sim {

class QueueSet {
 public:
  enum Status : int32_t { Ok = 0, Full = 1, Undefined = 2, Empty = 3, BadType = 4, BadLength = 5, Duplicate = 6 };
  Status initialize(int32_t id, int32_t type, int32_t maxLength);
  Status add(int32_t id, int32_t job, int32_t inform, double now);
  Status remove(int32_t id, int32_t& job, int32_t& inform, double now);
  Status full(int32_t id, bool& isFull) const;
  Status exam(int32_t id, int32_t code, double now, double& value) const;
  template <class Fn>
  void state(Fn&& f) {  // for a run that is saved
    f(queues_);
  }

 private:
  struct Entry {
    int32_t job, inform;
    double arrived;
    template <class Fn>
    void state(Fn&& f) {
      f(job, inform, arrived);
    }
  };
  struct Queue {
    bool lifo = false;
    int32_t maxLength = 0;
    std::deque<Entry> entries;
    int32_t peak = 0;
    uint64_t arrivals = 0, departures = 0;
    double firstArrival = 0, lastArrival = 0, totalWait = 0, shortestWait = -1;
    template <class Fn>
    void state(Fn&& f) {
      f(lifo, maxLength, entries, peak, arrivals, departures, firstArrival, lastArrival, totalWait, shortestWait);
    }
  };
  std::map<int32_t, Queue> queues_;
};

}  // namespace vams::sim
