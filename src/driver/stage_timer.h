// The time of a stage, and who is told of it (Compilation::stageMs, onStage).
#pragma once
#include <chrono>

#include "vams/driver/compilation.h"

namespace vams {

inline double nowMs() {
  using namespace std::chrono;
  return duration<double, std::milli>(steady_clock::now().time_since_epoch()).count();
}

struct StageTimer {
  Compilation& c;
  Stage stage;
  double start = nowMs();
  StageTimer(Compilation& comp, Stage s) : c(comp), stage(s) {
    if (c.onStage) c.onStage(stage, true);
  }
  ~StageTimer() {
    if (c.onStage) c.onStage(stage, false);
    c.stageMs[idx(stage)] += nowMs() - start;
    c.lastStage = static_cast<int>(stage);
  }
};

inline bool dumping(const Compilation& c, std::string_view what) {
  return c.options.dump == what;
}

}  // namespace vams
