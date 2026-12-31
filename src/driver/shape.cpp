// A shape file: the cards a straight-line kernel of --emit=core is made for (docs/core.md, "Kernels by shape").
//
//   model bsim4va            the model's name, as --name gives it
//   kernel bsim4va_bench     the kernel's
//   reference s              the terminal without a row and a column
//   units | flags            whether values of 0, 1 and -1 are folded as well, or decisions alone
//   card                     then its lines: gmin X, tnom X, reltol X (what $simparam answers), temperature X (kelvin),
//                            p NAME X
//
// The cards are finished by the model's own set-up, run by the interpreter.
#include <algorithm>
#include <cmath>
#include <charconv>
#include <fstream>
#include <sstream>
#include <utility>

#include "steps.h"
#include "vams/run/amir_device.h"

namespace vams {
namespace {

struct ShapeText {
  CoreShape shape;
  struct Card {
    std::vector<ParamSetting> settings;
    std::vector<std::pair<std::string, double>> simulator;
    double temperature = 300.15;
    size_t line = 0;
  };
  std::vector<Card> cards;
};

std::expected<ShapeText, std::string> readShape(const std::string& path) {
  std::ifstream file(path);
  if (!file) return std::unexpected("cannot open `" + path + "`");
  ShapeText out;
  size_t number = 0;
  auto wrong = [&](const std::string& why) {
    return std::unexpected(path + ":" + std::to_string(number) + ": " + why);
  };
  for (std::string line; std::getline(file, line);) {
    ++number;
    std::istringstream words(line);
    std::string key, name, value, more;
    if (!(words >> key) || key[0] == '#') continue;
    words >> name >> value >> more;
    auto numberOf = [](const std::string& s, double& v) {
      const auto [end, error] = std::from_chars(s.data(), s.data() + s.size(), v);
      return error == std::errc() && end == s.data() + s.size();
    };
    double v = 0.0;
    if (key == "model" || key == "kernel" || key == "reference") {
      if (name.empty() || !value.empty()) return wrong("`" + key + "` takes a name");
      (key == "model" ? out.shape.model : key == "kernel" ? out.shape.kernel : out.shape.reference) = name;
    } else if (key == "units" || key == "flags") {
      out.shape.units = key == "units";
    } else if (key == "card") {
      out.cards.emplace_back().line = number;
    } else if (out.cards.empty()) {
      return wrong("`" + key + "` before the first `card`");
    } else if (key == "p") {
      if (!numberOf(value, v) || !more.empty()) return wrong("`p` takes a parameter and a number");
      out.cards.back().settings.push_back({name, v, false, {}});
    } else if (!numberOf(name, v) || !value.empty()) {
      return wrong("`" + key + "` takes a number");
    } else if (key == "temperature") {
      out.cards.back().temperature = v;
    } else {
      out.cards.back().simulator.emplace_back(key, v);
    }
  }
  if (out.shape.kernel.empty() || out.shape.model.empty() || out.cards.empty())
    return wrong("a shape has a `model`, a `kernel` and a `card`");
  return out;
}

std::string lower(std::string_view s) {
  std::string out(s);
  for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return out;
}

}  // namespace

std::expected<CoreShape, std::string> shapeOf(const Compilation& c, size_t module, const std::string& path) {
  auto text = readShape(path);
  if (!text) return std::unexpected(text.error());
  auto finished = [&](const ShapeText::Card& given) -> std::expected<CoreShape::Card, std::string> {
    AmirDevice device(c, module);
    std::vector<SimParam> table;
    std::vector<ParamSetting> settings = given.settings;
    auto wrong = [&](const std::string& why) {
      return std::unexpected(path + ":" + std::to_string(given.line) + ": the card: " + why);
    };
    for (ParamSetting& s : settings) {  // names in any case, as `set` takes them
      const auto at =
          std::ranges::find_if(device.params(), [&](const DeviceParam& p) { return lower(p.name) == lower(s.name); });
      if (at == device.params().end()) return wrong("no parameter `" + s.name + "`");
      s.name = at->aliasOf.empty() ? at->name : at->aliasOf;
    }
    for (const auto& [name, v] : given.simulator) {
      table.push_back({.name = name, .isString = false, .value = v, .text = {}});
      const std::string hidden = std::string(kSimParamPrefix) + name;
      if (std::ranges::contains(device.params(), hidden, &DeviceParam::name))
        settings.push_back({hidden, v, false, {}});
    }
    device.setSimParams(table);
    if (std::string report; !device.bind(settings, report)) return wrong(report);
    CoreShape::Card card;
    const size_t params = c.amir.modules[module].params.size();
    for (size_t k = 0; k < params; ++k)
      card.params.push_back(device.params()[k].value), card.given.push_back(device.params()[k].given);
    card.temperature = given.temperature;
    card.simulator = given.simulator;
    for (const ParamSetting& s : given.settings) card.settings.emplace_back(s.name, s.value);
    return card;
  };
  for (const ShapeText::Card& given : text->cards) {
    auto card = finished(given);
    if (!card) return std::unexpected(card.error());
    text->shape.cards.push_back(std::move(*card));
    // Two neighbours: each number that is not whole 2 to 6 % up or down, each by another part, and the temperature by 3 K. (A whole one is
    // a switch or a count.) Where the model refuses that, a number at the end of its range say, each is moved that can be.
    for (int side = 0; text->shape.units && side < 2; ++side) {
      ShapeText::Card moved = given;
      auto move = [&, k = side](double v) mutable {
        const double part = 0.01 * (2 + 5 * k % 7 % 5);
        return v == std::floor(v) ? v : v * (++k % 2 ? 1.0 + part : 1.0 - part);
      };
      for (ParamSetting& s : moved.settings) s.value = move(s.value);
      moved.temperature += side ? 3.0 : -3.0;
      auto near = finished(moved);
      if (!near) {
        std::vector<ParamSetting> wanted = given.settings;
        std::swap(wanted, moved.settings);
        for (size_t k = 0; k < wanted.size(); ++k) {
          const double before = std::exchange(moved.settings[k].value, wanted[k].value);
          if (before != wanted[k].value && !finished(moved)) moved.settings[k].value = before;
        }
        near = finished(moved);
      }
      if (near) text->shape.near.push_back(std::move(*near));
    }
  }
  return std::move(text->shape);
}

}  // namespace vams
