// The digital half of a split Verilog-AMS design (sim/mixed.h) over the digital kernel:
// one implementation for `vamsc --run` (src/mixed/run.cpp, over dig::Sim) and for a
// compiled mixed program (runtime/vams_dig_mixed.cpp, over the kernel its image fills).
#pragma once
#include <unordered_map>
#include <vector>

#include "vams/dig/kernel.h"
#include "vams/sim/mixed.h"

namespace vams::dig {

class KernelHalf : public DigitalHalf {
 public:
  // `handles`: the declaration of each link (kNone32: none); `wreal`: per link, a
  // real-valued net (the 64 bits of a real, LRM 3.7). The kernel must have been started.
  void attach(Kernel* k, std::vector<uint32_t> handles, std::vector<uint8_t> wreal) {
    k_ = k;
    handles_ = std::move(handles);
    wreal_ = std::move(wreal);
  }
  bool found(uint32_t sig) const { return sig < handles_.size() && handles_[sig] != kNone32; }

  double tick() const override;
  bool nextTime(uint64_t& t) const override;
  uint64_t now() const override { return k_->now; }
  void runUntil(uint64_t horizon) override { k_->runUntil(horizon); }
  bool finished() const override { return k_->finished; }
  int status() const override { return k_->exitCode; }
  void end() override;
  double read(uint32_t sig) override;
  double readPlane(uint32_t sig, int plane, uint32_t elem = 0) override;
  double readSelect(uint32_t sig, int64_t first, int64_t last, int plane = 0, uint32_t elem = 0) override;
  double readElement(uint32_t sig, uint32_t elem) override;
  std::string textOf(double v) const override { return v >= 0 && v < 4294967296.0 ? k_->stringOf(static_cast<uint32_t>(v)) : std::string(); }
  double textNumber(std::string_view text) override { return static_cast<double>(k_->stringId(text)); }
  void write(uint32_t sig, double v, uint64_t at, uint32_t elem = 0) override;
  void writeNow(uint32_t sig, double v, uint32_t elem = 0) override;
  void trigger(uint32_t sig, uint64_t at, uint32_t elem = 0) override;
  void setMacroProcess(std::function<bool()> fn) override { k_->macroProcess = std::move(fn); }
  void setExplicitEvents(std::function<bool()> fn) override { k_->explicitEvents = std::move(fn); }
  void touch(uint64_t at) override {
    Event ev;
    ev.kind = Event::VpiMarker;
    k_->schedule(std::max(at, k_->now), std::move(ev), 0);
  }
  bool file(int64_t fd, std::string& path, bool& write) const override { return k_->fio.file(static_cast<uint32_t>(fd), path, write); }
  void closeFile(int64_t fd) override { k_->fio.close(static_cast<uint32_t>(fd)); }

 protected:
  uint32_t handle(uint32_t sig) const { return sig < handles_.size() ? handles_[sig] : kNone32; }
  Kernel* k_ = nullptr;
  std::vector<uint32_t> handles_;
  std::vector<uint8_t> wreal_;
  std::unordered_map<uint64_t, uint64_t> nextCount_;   // (element << 32 | object) -> the count last scheduled
};

}  // namespace vams::dig
