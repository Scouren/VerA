// Stochastic analysis queues (sim/queue.h).
#include "vams/sim/queue.h"

#include <algorithm>

namespace vams::sim {

QueueSet::Status QueueSet::initialize(int32_t id, int32_t type, int32_t maxLength) {
  if (queues_.count(id)) return Duplicate;
  if (type != 1 && type != 2) return BadType;
  if (maxLength <= 0) return BadLength;
  Queue q;
  q.lifo = type == 2;
  q.maxLength = maxLength;
  queues_[id] = q;
  return Ok;
}

QueueSet::Status QueueSet::add(int32_t id, int32_t job, int32_t inform, double now) {
  auto it = queues_.find(id);
  if (it == queues_.end()) return Undefined;
  Queue& q = it->second;
  if (static_cast<int32_t>(q.entries.size()) >= q.maxLength) return Full;
  if (q.arrivals == 0) q.firstArrival = now;
  q.lastArrival = now;
  ++q.arrivals;
  q.entries.push_back(Entry{job, inform, now});
  q.peak = std::max(q.peak, static_cast<int32_t>(q.entries.size()));
  return Ok;
}

QueueSet::Status QueueSet::remove(int32_t id, int32_t& job, int32_t& inform, double now) {
  auto it = queues_.find(id);
  if (it == queues_.end()) return Undefined;
  Queue& q = it->second;
  if (q.entries.empty()) return Empty;
  Entry e = q.lifo ? q.entries.back() : q.entries.front();
  if (q.lifo) q.entries.pop_back();
  else q.entries.pop_front();
  job = e.job, inform = e.inform;
  double wait = now - e.arrived;
  q.totalWait += wait;
  if (q.shortestWait < 0 || wait < q.shortestWait) q.shortestWait = wait;
  ++q.departures;
  return Ok;
}

QueueSet::Status QueueSet::full(int32_t id, bool& isFull) const {
  auto it = queues_.find(id);
  if (it == queues_.end()) return Undefined;
  isFull = static_cast<int32_t>(it->second.entries.size()) >= it->second.maxLength;
  return Ok;
}

QueueSet::Status QueueSet::exam(int32_t id, int32_t code, double now, double& value) const {
  auto it = queues_.find(id);
  if (it == queues_.end()) return Undefined;
  const Queue& q = it->second;
  switch (code) {
    case 1: value = static_cast<double>(q.entries.size()); return Ok;                                       // current length
    case 2: value = q.arrivals > 1 ? (q.lastArrival - q.firstArrival) / double(q.arrivals - 1) : 0; return Ok;   // mean inter-arrival time
    case 3: value = q.peak; return Ok;                                                                          // maximum length
    case 4: value = q.shortestWait < 0 ? 0 : q.shortestWait; return Ok;                                         // shortest wait ever
    case 5: {                                                                                                   // longest wait of a job still queued
      double w = 0;
      for (const Entry& e : q.entries) w = std::max(w, now - e.arrived);
      value = w;
      return Ok;
    }
    case 6: {   // average wait
      double total = q.totalWait;
      for (const Entry& e : q.entries) total += now - e.arrived;
      uint64_t n = q.departures + q.entries.size();
      value = n ? total / double(n) : 0;
      return Ok;
    }
    default: return BadType;
  }
}

}  // namespace vams::sim
