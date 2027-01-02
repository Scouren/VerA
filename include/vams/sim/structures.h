// A device whose structure depends on its card (a parameter in a generate condition, a genvar
// loop or an array bound; LRM 3.4, 6.6): one device per combination of the values of those
// parameters, chosen when the runner binds a card. Its unknowns are those of the device in use:
// the runner looks at them again after each card.
#pragma once
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "vams/sim/device.h"

namespace vams {

using ShapeValues = std::vector<std::pair<std::string, double>>;  // structural parameters a card gives

class StructuredDevice final : public Device {
 public:
  static constexpr size_t kMost = 64;
  // The device for these values, or null and why not. It lives as long as this object.
  using Make = std::function<Device*(const ShapeValues& shape, std::string& why)>;
  // `names`: the structural parameters. `first`: a device whose structure has the values `given`
  // (the rest at their defaults; the values are the defaults of that device).
  StructuredDevice(std::vector<std::string> names, Device& first, ShapeValues given, Make make)
      : names_(std::move(names)), make_(std::move(make)), now_(&first) {
    known_.emplace_back(std::move(given), &first);
  }

  std::string_view moduleName() const override { return now_->moduleName(); }
  std::span<const DeviceUnknown> unknowns() const override { return now_->unknowns(); }
  std::span<const DeviceParam> params() const override { return now_->params(); }
  void add(ShapeValues given, Device& d) { known_.emplace_back(std::move(given), &d); }  // one made before
  // without making one
  bool serves(std::span<const ParamSetting> settings) { return find(settings).second != nullptr; }
  bool bind(std::span<const ParamSetting> settings, std::string& report) override;
  void setSimParams(std::span<const SimParam> table) override {
    table_.assign(table.begin(), table.end());
    for (auto& [shape, d] : known_) d->setSimParams(table);
  }
  void eval(const DevicePoint& point, DeviceResult& result) override { now_->eval(point, result); }
  std::span<const uint32_t> jacobianCells() const override { return now_->jacobianCells(); }
  std::span<const uint32_t> smallSignalCells() const override { return now_->smallSignalCells(); }
  void accept() override { now_->accept(); }
  bool acceptWaveforms() override { return now_->acceptWaveforms(); }
  bool holdsWaveforms() const override { return now_->holdsWaveforms(); }
  void keepEvents() override { now_->keepEvents(); }
  bool holdsCrossings() const override { return now_->holdsCrossings(); }
  void reset() override { now_->reset(); }
  bool noise(const DevicePoint& point, std::vector<NoiseGen>& out, std::string& why) override {
    return now_->noise(point, out, why);
  }
  bool abstolOf(std::string_view name, double& out) const override { return now_->abstolOf(name, out); }
  bool callsLimit() const override { return now_->callsLimit(); }
  bool limit(const DevicePoint& before, std::span<const double> now, std::vector<double>& to,
             std::string& why) override {
    return now_->limit(before, now, to, why);
  }
  bool seed(const DevicePoint& point, std::vector<double>& to, std::vector<uint8_t>& set, std::string& why) override {
    return now_->seed(point, to, set, why);
  }
  bool chargeSites(std::vector<ChargeSite>& out, std::string& why) const override {
    return now_->chargeSites(out, why);
  }
  bool charges(std::span<double> q, std::span<double> slope) const override { return now_->charges(q, slope); }
  void chargeHistory(std::span<const double> from) override { now_->chargeHistory(from); }
  bool declMeta(std::vector<DeclMeta>& out, std::string& why) const override { return now_->declMeta(out, why); }

 private:
  // what they give, and the device with it
  std::pair<ShapeValues, Device*> find(std::span<const ParamSetting> settings) const;
  std::vector<std::string> names_;
  Make make_;
  Device* now_;
  std::vector<std::pair<ShapeValues, Device*>> known_;
  std::vector<SimParam> table_;
};

}  // namespace vams
