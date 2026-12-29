// The history of an operator's state (vams_op_state.hist, runtime/vams_sim.h), for the
// operators that keep one. Every history is allocated here.
//
// Behind its hist_cap doubles a history has two marks: which content it holds, and which
// content its first part is. A delay line's next state is the accepted one and one more
// point, so with marks the copies between the two move what is new and not the whole
// history (vams_op_state_copy, vams_op_absdelay). Mark 0: nothing is known, all is copied.
#pragma once
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "vams_sim.h"

namespace vams::sim {

struct HistMarks {
  uint64_t content;   // the same number: the same doubles, hist_len of them
  uint64_t begins;    // the history begins with all of the content of this number
};
inline HistMarks histMarks(const vams_op_state* s) {
  HistMarks m{};
  if (s->hist) std::memcpy(&m, s->hist + s->hist_cap, sizeof m);
  return m;
}
inline void histMark(vams_op_state* s, HistMarks m) {
  if (s->hist) std::memcpy(s->hist + s->hist_cap, &m, sizeof m);
}
// Room for n doubles; what is there stays, and so do its marks.
inline void histReserve(vams_op_state* s, uint32_t n) {
  if (n <= s->hist_cap && s->hist) return;
  const HistMarks m = histMarks(s);
  const uint32_t cap = std::max<uint32_t>(n, s->hist_cap ? s->hist_cap * 2 : 8);
  s->hist = static_cast<double*>(std::realloc(s->hist, cap * sizeof(double) + sizeof m));
  if (!s->hist) {   // an operator without its history has no value, and no way to say so
    std::fputs("out of memory for the history of an analog operator\n", stderr);
    std::abort();
  }
  s->hist_cap = cap;
  histMark(s, m);
}
// Room for a history of n doubles that the caller writes: no marks.
inline double* histWrite(vams_op_state* s, uint32_t n) {
  histReserve(s, n);
  histMark(s, {});
  s->hist_len = n;
  return s->hist;
}

}  // namespace vams::sim
