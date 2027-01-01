#include "vams/sim/structures.h"

#include <algorithm>
#include <ranges>

#include "vams/sim/runner.h"

namespace vams {

std::pair<ShapeValues, Device*> StructuredDevice::find(std::span<const ParamSetting> settings) const {
  ShapeValues shape;
  for (const std::string& name : names_)
    for (const ParamSetting& s : settings | std::views::reverse)  // the last one holds
      if (s.name == name && !s.isString) {
        shape.emplace_back(name, s.value);
        break;
      }
  auto at = std::ranges::find_if(known_, [&](const auto& k) {
    auto hasValue = [&](const auto& want) {
      return std::ranges::any_of(k.second->params(), [&](const DeviceParam& p) {
        return p.name == want.first && p.defaultValue == want.second;
      });
    };
    auto inCard = [&](const auto& given) {
      return std::ranges::any_of(shape, [&](const auto& s) { return s.first == given.first; });
    };
    return std::ranges::all_of(shape, hasValue) && std::ranges::all_of(k.first, inCard);
  });
  return {std::move(shape), at == known_.end() ? nullptr : at->second};
}

bool StructuredDevice::bind(std::span<const ParamSetting> settings, std::string& report) {
  auto [shape, use] = find(settings);
  if (!use) {
    std::string why =
        known_.size() == kMost ? "more than " + std::to_string(kMost) + " structures in one run" : std::string();
    use = why.empty() ? make_(shape, why) : nullptr;
    if (!use) {
      report += "error: the structure of module `" + std::string(moduleName()) + "` for";
      for (const auto& [name, value] : shape) report += " " + name + "=" + formatShortest(value);
      report += ": " + why + "\n";
      return false;
    }
    use->setSimParams(table_);
    known_.emplace_back(std::move(shape), use);
  }
  if (now_ != use) use->reset();
  now_ = use;
  return now_->bind(settings, report);
}

}  // namespace vams
