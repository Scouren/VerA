// AmirDevice: one instance of a lowered module, executed by the AMIR interpreter
// (ir/amir_machine.h), as a device of the reference runner (sim/device.h).
//
// This is the compiler's side of the device interface: it knows HIR (parameter
// declarations, ranges, natures) and AMIR; the runner on the other side knows neither.
#pragma once
#include <memory>
#include <string>
#include <vector>

#include "vams/driver/compilation.h"
#include "vams/ir/amir_machine.h"
#include "vams/ir/limit_plan.h"
#include "vams/sim/device.h"

namespace vams {

class AmirDevice final : public Device {
 public:
  // `module` indexes c.hir.modules and c.amir.modules. `c` must outlive the device.
  AmirDevice(const Compilation& c, size_t module);

  std::string_view moduleName() const override { return name_; }
  std::span<const DeviceUnknown> unknowns() const override { return unknowns_; }
  std::span<const DeviceParam> params() const override { return params_; }
  bool bind(std::span<const ParamSetting> settings, std::string& report) override;
  void setSimParams(std::span<const SimParam> table) override;
  void eval(const DevicePoint& point, DeviceResult& result) override;
  void accept() override { machine_.accept(); }
  bool acceptWaveforms() override { return machine_.acceptWaveforms(); }
  bool holdsWaveforms() const override { return machine_.holdsWaveforms(); }
  void keepEvents() override { machine_.keepEvents(); }
  bool holdsCrossings() const override { return machine_.holdsCrossings(); }
  bool chargeSites(std::vector<ChargeSite>& out, std::string&) const override { return out = sites_, true; }
  bool charges(std::span<double> q, std::span<double> slope) const override {
    return machine_.charges(sites_, q, slope);
  }
  void chargeHistory(std::span<const double> from) override { machine_.chargeHistory(sites_, from); }
  void reset() override { machine_.reset(); }
  bool noise(const DevicePoint& point, std::vector<NoiseGen>& out, std::string& why) override;
  bool callsLimit() const override;
  bool limit(const DevicePoint& before, std::span<const double> now, std::vector<double>& to,
             std::string& why) override;
  bool seed(const DevicePoint& point, std::vector<double>& to, std::vector<uint8_t>& set, std::string& why) override;
  bool abstolOf(std::string_view name, double& out) const override;
  bool declMeta(std::vector<DeclMeta>& out, std::string& why) const override;

  const std::vector<double>& ddtAbstols() const { return ddtAbstol_; }
  const std::vector<uint32_t>& ddtNodes() const { return ddtNode_; }
  AmirMachine& machine() { return machine_; }
  const MachineResult& lastResult() const { return scratch_; }  // the last evaluation (its trace, if machine().trace)

 private:
  void findChargeSites();
  bool limitPlan(const DevicePoint& point, LimitPlan& plan, LimitArguments& args, std::string& why);
  const Compilation& c_;
  const HModule& hir_;
  const AmirModule& amir_;
  AmirMachine machine_;
  std::unique_ptr<AmirMachine> setup_;  // runs AmirModule::setup for bind
  std::string name_;
  std::vector<DeviceUnknown> unknowns_;
  std::vector<DeviceParam> params_;
  std::vector<double>
      ddtAbstol_;  // ddt$k: the k-th ddt() off a contribution's spine, in source order (NaN: no tolerance given)
  std::vector<uint32_t> ddtNode_;  // ... its AST node
  std::vector<ChargeSite> sites_;
  MachineResult scratch_;
};

}  // namespace vams
