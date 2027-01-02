// --emit=core --shape: a straight-line kernel of a device for the cards of a shape, as LLVM IR text (docs/core.md, "Kernels by
// shape"). What it computes: straight/. Its bodies and `admit` are made by LLVM's builder, its entries stand in
// core_kernel_entries.h. The noise, the cold start and the pattern at DC are the model's own, which it links with.
#include "core_kernel_entries.h"

#include <algorithm>
#include <cmath>
#include <numeric>

#include "../../runtime/vams_core.h"
#include "core_entries.h"
#include "core_facts.h"
#include "core_limit.h"
#include "kernel/card_only.h"
#include "straight/emit.h"

namespace vams {
using namespace be;
namespace {

class CoreKernel : CoreTables {
 public:
  CoreKernel(const CoreShape& s, const CoreFacts& f, StraightKernel& kernel) : shape(s), facts(f), k(kernel) {
    for (const uint32_t node : facts.nodeOf) place.push_back(node < k.place.size() ? k.place[node] : uint8_t(255));
    if (facts.limits) limitPoint(kernel, facts.limitPlan, place);
  }

  // The image for a graphics card: one module, one entry, everything in it.
  std::string image(const CodegenOptions& options, const TargetInfo& host) const {
    TargetInfo card = host;
    card.triple = options.gpu[0].kind == GpuTarget::Amdgcn ? "amdgcn-amd-amdhsa" : "nvptx64-nvidia-cuda";
    card.cpu = options.gpu[0].cpu, card.features = "";
    CoreUnit unit(options, card);
    StraightCode code(unit, k, {facts.given, facts.temperature, facts.simparams}, facts.fields);
    if (!code.hasWindow())
      throw Refused("a window of steps is for a kernel without state whose unknowns are its terminals", 0);
    code.window(shape.kernel + "_window", VAMS_CORE_WINDOW_GROUP);
    if (std::string error = invalidity(unit.mod, "the LLVM IR of a kernel"); !error.empty()) throw Refused(error, 0);
    std::string out = std::format(
        "; the window of kernel {} of model {} for a graphics card, made by vera --emit=core\n"
        "target triple = \"{}\"\n",
        shape.kernel, shape.model, card.triple);
    // A call would hand its numbers over through memory.
    std::string text = portableIr(textOf(unit.mod));
    for (size_t at = 0; (at = text.find("define internal ", at)) != std::string::npos; ++at)
      text.insert(text.find(" {\n", at), " alwaysinline");
    // Launched in groups of so many (vams_core_window_args). Unsaid, LLVM allows for 1,024 and to fit those gives each thread 64 to
    // 192 of the 256 vector registers: the rest of its values go through memory.
    if (options.gpu[0].kind == GpuTarget::Amdgcn)
      text.insert(text.find(" {\n", text.find("define amdgpu_kernel ")),
                  std::format(" \"amdgpu-flat-work-group-size\"=\"1,{}\"", VAMS_CORE_WINDOW_GROUP));
    return out + text;
  }

  std::string make(const CodegenOptions& options, const TargetInfo& host) {
    CoreUnit unit(options, host);
    const auto n = static_cast<uint32_t>(k.unknowns.size()), all = static_cast<uint32_t>(facts.nodeOf.size()),
               states = static_cast<uint32_t>(k.states.size()), inputs = n + facts.fields + states;
    bodies(unit);
    places();
    settings();
    values["made"] = facts.made;
    values["symbol"] = std::format("vera_v{}_{}__", VAMS_CORE_VERSION, shape.kernel);
    values["model"] = std::format("vera_v{}_{}__", VAMS_CORE_VERSION, shape.model);
    const auto generators = static_cast<uint32_t>(facts.generators.size()),
               rest = facts.fields + static_cast<uint32_t>(facts.state.size());
    for (const auto& [key, v] : {std::pair<const char*, uint64_t>{"unknowns", n},
                                 {"twice", 2 * uint64_t(n)},
                                 {"all", all},
                                 {"fields", facts.fields},
                                 {"states", states},
                                 {"stateRoom", std::max(states, 1u)},
                                 {"inputs", inputs},
                                 {"outputs", k.outputs(true).size()},
                                 {"static", k.outputs(false).size()},
                                 {"tableAt", facts.words + 1},
                                 {"modelSeeds", facts.seeds},
                                 {"modelRest", rest},
                                 {"modelInputs", all + rest},
                                 {"ownLimitInputs", 2 * n + facts.fields},
                                 {"densities", 2 * generators},
                                 {"densityRoom", std::max(2 * generators, 1u)}})
      values[key] = std::to_string(v);
    layout(n);
    std::string out = std::format(
        "; kernel {} of model {}, made by vera --emit=core, interface version {}\n; a point: {}\n; at rest: {}\n",
        shape.kernel, shape.model, VAMS_CORE_VERSION, k.count(true).text(), k.count(false).text());
    out += portableIr(textOf(unit.mod)) + std::string(kCoreTypes) + "%core.setting = type { ptr, i64, double, i8 }\n";
    for (const auto& [intrinsic, declaration] : kKernelIntrinsics)
      if (!LLVMGetNamedFunction(unit.mod, intrinsic.data())) out += declaration;
    return out + tables + coreFilled(kKernelEntries, values) +
           coreFilled(facts.limits ? kKernelLimits : kCoreNoLimit, values);
  }

 private:
  void bodies(Unit& x) {
    StraightCode code(x, k, {facts.given, facts.temperature, facts.simparams}, facts.fields);
    struct {
      std::string_view name;
      StraightCode::Of of;
      std::vector<NodeRef> outputs;
    } const list[] = {{"transient", StraightCode::Of::Evaluation, k.outputs(true)},
                      {"static", StraightCode::Of::Evaluation, k.outputs(false)},
                      {"accept", StraightCode::Of::State, k.accepted},
                      {"limit", StraightCode::Of::Limit, k.limited}};
    for (const auto& [name, of, outputs] : list) {
      if (of == StraightCode::Of::Limit && outputs.empty()) continue;
      std::vector<std::string> widths;
      for (const unsigned width : {1u, 2u, 4u, 8u}) {
        widths.push_back(std::format("ptr @kernel.{}.{}", name, width));
        code.body(std::format("kernel.{}.{}", name, width), of, outputs, width, false);
      }
      code.body(std::format("kernel.{}.mixed", name), of, outputs, 4, true);
      table(std::string(name), arrayOf("ptr", widths));
    }
    std::vector<std::string> widths;
    for (const unsigned width : {1u, 2u, 4u, 8u}) {
      widths.push_back(std::format("ptr @kernel.carry.{}", width));
      code.carry(std::format("kernel.carry.{}", width), width);
    }
    table("carries", arrayOf("ptr", widths));
    code.admit("kernel.admit");
    words = code.tableSize();
    if (code.hasWindow()) code.window("kernel.window", 0);
    values["window"] = code.hasWindow() ? "call void @kernel.window(ptr %args, i64 %element)\n  ret void"
                                        : "call void @llvm.trap()\n  unreachable";
    if (std::string error = invalidity(x.mod, "the LLVM IR of a kernel"); !error.empty()) throw Refused(error, 0);
  }

  // Where the model's unknowns and states are in the kernel's.
  void places() {
    table("place", numbers("i8", place));
    std::vector<uint64_t> conducts(k.unknowns.size(), k.reference != 255 ? uint64_t(1) << k.reference : 0);
    for (const StraightKernel::Entry& e : k.conductances) conducts[e.row] |= uint64_t(1) << e.column;
    if (k.reference != 255) conducts[k.reference] = ~uint64_t(0);
    table("conducts", numbers("i64", conducts));
    // Behind the unknowns: the fields, then each state's column or its first value.
    std::vector<int32_t> from(facts.fields);
    std::iota(from.begin(), from.end(), static_cast<int32_t>(k.unknowns.size()));
    std::vector<double> first(facts.fields, 0.0);
    for (uint32_t s = 0; s < facts.state.size(); ++s) {
      const auto at = std::ranges::find(k.states, s);
      from.push_back(at == k.states.end()
                         ? -1
                         : static_cast<int32_t>(k.unknowns.size() + facts.fields + size_t(at - k.states.begin())));
      first.push_back(facts.state[s]);
    }
    table("restFrom", numbers("i32", from));
    table("rest", numbers("double", first));
  }

  void settings() {
    const CoreShape::Card& c = shape.cards[0];
    std::vector<std::string> list;
    auto add = [&](std::string_view name, double v, bool simulator) {
      list.push_back(std::format("%core.setting {{ {}, i64 {}, {}, i8 {} }}", text(name), name.size(), number(v),
                                 simulator ? 1 : 0));
    };
    add("$temperature", c.temperature, true);
    for (const auto& [name, v] : c.simulator) add(name, v, true);
    for (const auto& [name, v] : c.settings) add(name, v, false);
    values["settings"] = std::to_string(list.size());
    table("settings", arrayOf("%core.setting", list));
  }

  void layout(uint32_t n) {
    std::vector<std::string> outputs, stamps, generators;
    auto add = [&](int plane, uint32_t row, uint32_t column) {
      outputs.push_back(std::format("[3 x i8] [i8 {}, i8 {}, i8 {}]", plane, row, column));
    };
    // The entries that the model has by the reference: a sum that is 0 by its form is none of them.
    uint64_t rows[2] = {0, 0}, columns[2] = {0, 0};
    for (const bool react : {false, true})
      for (const auto& [row, column] : react ? facts.capacitive : facts.conductive) {
        const uint8_t r = place[row], c = place[column];
        if (r == 255 || c == 255 || k.reference == 255) continue;
        if (r == k.reference) columns[react] |= uint64_t(1) << c;
        if (c == k.reference) rows[react] |= uint64_t(1) << r;
      }
    std::array<uint32_t, 3> bounding = facts.bounding;
    for (uint32_t& s : bounding) {
      const auto at = std::ranges::find(k.states, s);
      s = at == k.states.end() ? kNone32 : static_cast<uint32_t>(at - k.states.begin());
    }
    if (std::ranges::contains(bounding, kNone32)) bounding.fill(kNone32);
    auto site = [&](uint8_t row) {
      return static_cast<uint32_t>(std::ranges::find(k.charges, row, &StraightKernel::Entry::row) - k.charges.begin());
    };
    for (const auto& e : k.currents) add(0, e.row, 0);
    for (const auto& e : k.conductances) add(1, e.row, e.column);
    for (uint32_t s = 0; s < k.charges.size(); ++s) add(2, s, 0);
    for (const auto& e : k.capacitances) add(3, site(e.row), e.column);
    for (uint32_t s = 0; s < k.charges.size(); ++s) {
      stamps.push_back(std::format("[3 x i8] [i8 {}, i8 {}, i8 0]", s, k.charges[s].row));
      if (columns[1] && k.floating >> k.charges[s].row & 1)
        stamps.push_back(std::format("[3 x i8] [i8 {}, i8 {}, i8 1]", s, k.reference));
    }
    for (const CoreFacts::Generator& g : facts.generators) {
      const uint8_t a = place[g.row], b = g.back == 255 ? uint8_t(255) : place[g.back];
      // Between ground and an unknown: into the unknown; ground and itself: into one and out of it again.
      const auto [row, back] = a != 255   ? std::pair(a, b)
                               : b != 255 ? std::pair(b, uint8_t(255))
                                          : std::pair(uint8_t(0), uint8_t(0));
      generators.push_back(std::format("%core.generator {{ {}, i8 {}, i8 {}, i8 {}, i8 {} }}", text(g.name), row, back,
                                       g.kind, g.first));
    }
    table("outputs", arrayOf("[3 x i8]", outputs));
    table("stamps", arrayOf("[3 x i8]", stamps));
    table("generators", arrayOf("%core.generator", generators));
    std::vector<double> first;
    for (uint32_t s : k.states) first.push_back(facts.state[s]);
    table("state", numbers("double", first));
    // The point at which `admit` asks for numbers: the unknowns apart from each other, the fields and the state as they begin.
    std::vector<double> point;
    for (uint32_t u = 0; u < n; ++u) point.push_back(0.1 * (u + 1));
    point.insert(point.end(), facts.fieldValues.begin(), facts.fieldValues.end());
    point.insert(point.end(), first.begin(), first.end());
    table("point", numbers("double", point));
    std::vector<std::string> inputs;
    for (size_t i = 0; i < point.size(); ++i)
      inputs.push_back(std::format("ptr getelementptr (double, ptr @core.point, i64 {})", i));
    table("probe", arrayOf("ptr", inputs));
    table("fieldValues", numbers("double", facts.fieldValues));
    std::vector<std::string> names;
    for (const std::string& f : facts.fieldNames) names.push_back(text(f));
    table("fieldNames", arrayOf("ptr", names));
    uint64_t seeds = 0;
    for (uint32_t u = 0; u < place.size(); ++u)
      if (facts.seeds >> u & 1 && place[u] != 255) seeds |= uint64_t(1) << place[u];
    std::vector<std::string> unknowns;
    for (uint32_t u = 0; u < n; ++u)
      unknowns.push_back(text(facts.unknownNames[static_cast<size_t>(std::ranges::find(place, u) - place.begin())]));
    table("unknownNames", arrayOf("ptr", unknowns));
    std::string counts;
    for (const size_t c : {size_t(n), size_t(k.terminals), k.currents.size(), k.charges.size(), size_t(facts.fields),
                           generators.size(), size_t(0), size_t(facts.limits), size_t(facts.copies), size_t(0),
                           size_t(k.reference), size_t(facts.returnRow == 255 ? 255 : place[facts.returnRow])})
      counts += std::format("{}i8 {}", counts.empty() ? "" : ", ", c);
    tables += std::format(
        "@{}layout = constant %core.layout {{ i32 {}, i32 208, i32 72, {}, [12 x i8] [{}], i64 {}, [4 x i64] [i64 {}, "
        "i64 {}, i64 {}, "
        "i64 {}], i64 0, i64 {}, i32 {}, i32 {}, {}, i8 {}, i32 {}, i32 {}, i32 {}, ptr @core.outputs, "
        "ptr "
        "@core.stamps, ptr @core.generators, ptr @core.fieldValues, ptr @core.fieldValues, ptr @core.fieldNames, ptr "
        "@core.state, ptr @core.unknownNames, ptr @core.unknownNames, ptr @core.unknownNames, i32 {}, i8 0, i8 0, i8 "
        "0, i8 0 "
        "}}\n",
        values.at("symbol"), VAMS_CORE_VERSION, text(shape.kernel), counts, k.floating, columns[0], rows[0], columns[1],
        rows[1], seeds, words, k.states.size(), boundingText(bounding), k.states.empty() ? 0 : facts.remembers,
        outputs.size(), stamps.size(), words, VAMS_CORE_NO_STATE);
  }

  static constexpr std::string_view kCoreNoLimit = "\ndefine i32 @${symbol}limit(ptr %chunk) {\n  ret i32 0\n}\n";
  const CoreShape& shape;
  const CoreFacts& facts;
  const StraightKernel& k;
  std::vector<uint8_t> place;  // per unknown of the model: the kernel's, or 255 at ground
  uint32_t words = 0;          // of the table
  std::map<std::string, std::string> values;
};

}  // namespace

std::expected<CoreText, GpuGap> compileCoreKernel(const ModelInput& in, const StringInterner& strings,
                                                  const CodegenOptions& options, const TargetInfo& host,
                                                  const CoreShape& shape) {
  CoreFacts facts;
  if (const auto whole = makeCore(in, strings, options, host, shape.model, &facts); !whole)
    return std::unexpected(GpuGap{whole.error(), 0});
  // What a model waits for its own entry `watch` says, and its knots `noise_knots`; an event or a delay line would be the kernel's.
  const AmirModule::Core& waits = in.analog->core;
  if (waits.jumped != kNone32 || !waits.delays.empty() || waits.fault != kNone32 || waits.mixed)
    return std::unexpected(GpuGap{"the model has events, a delay line or a digital half", 0});
  std::optional<AmirModule> own = withoutAsked(*in.analog);
  if (own) {
    DiagSink scratch(nullptr);
    PassContext ctx{scratch};
    runDce(*own, ctx);
  }
  const AmirModule& given = own ? *own : *in.analog;
  const std::unique_ptr<AmirModule> active = withoutIdleState(given);
  const AmirModule& module = active ? *active : given;
  const std::unique_ptr<AmirModule> charged = withChargePaths(module);
  const AmirModule& m = charged ? *charged : module;
  StraightInput input{.m = m, .cards = {}, .units = shape.units, .simparams = cfgSimparams(m), .carried = facts.cellOf};
  std::vector<ShapeCard> cards;
  for (const std::vector<CoreShape::Card>* list : {&shape.cards, &shape.near})
    for (const CoreShape::Card& c : *list) {
      ShapeCard& card = cards.emplace_back(ShapeCard{c.params, c.given, c.temperature, {}});
      for (const std::string& name : input.simparams) {
        const auto at = std::ranges::find(c.simulator, name, &std::pair<std::string, double>::first);
        card.simparams.push_back(at == c.simulator.end() ? simparamStandard(name) : at->second);
      }
    }
  input.cards = cards, input.own = static_cast<uint32_t>(shape.cards.size());
  input.terminals = portCount(in.hir, static_cast<uint32_t>(m.nets.size()));
  for (uint32_t n = 0; n < input.terminals; ++n)
    if (strings.str(m.nets[n]) == shape.reference) input.reference = n;
  if (!shape.reference.empty() && input.reference == kNone32)
    return std::unexpected(GpuGap{"there is no terminal `" + shape.reference + "`", 0});
  try {
    const auto kernel = makeStraight(input);
    CoreKernel out(shape, facts, *kernel);
    std::string text = options.gpu.empty() ? out.make(options, host) : out.image(options, host);
    if (std::string error = mistakeInIr(text); !error.empty()) return std::unexpected(GpuGap{error, 0});
    return CoreText{std::move(text), {}};
  } catch (const Refused& r) {
    return std::unexpected(GpuGap{r.what(), r.origin});
  }
}

}  // namespace vams
