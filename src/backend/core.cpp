// --emit=core: a model as LLVM IR text, for a simulator that compiles it with an LLVM of its own (docs/core.md).
//
// Nothing here computes anything of the model. The text has two parts:
//
//   the kernels    the node form of the module without the run-time library, as a GPU's thread has it
//                  (emitGpuLaneKernels), and its parameter set-up code: made by LLVM's builder and printed
//   the entries    core_entries.h: what the simulator calls, IR written by hand over tables, with this model's counts
//                  in it
//
// Both are parsed again and verified as one module. Only the entries can be seen from outside; whatever is left without
// a body is a compiler bug (undefined()).
//
// A card is doubles: the parameters, a byte per parameter for "given" (whole words of them), the temperature, what
// $simparam reads, then what the set-up computes.
//
// The text names no machine, and older versions of LLVM read it: `portable` takes out what depends on either.
#include <algorithm>
#include <cmath>
#include <format>
#include <map>

#include "../../runtime/vams_core.h"
#include "../../runtime/vams_device.h"
#include "../../runtime/vams_model.h"
#include "core_entries.h"
#include "core_limit.h"
#include "core_limit_entries.h"
#include "descriptor.h"
#include "kernel/card_only.h"
#include "kernel/deps.h"
#include "llvm_unit.h"
#include "vams/sim/device.h"

namespace vams {
using namespace be;
namespace {

constexpr uint32_t kVersion = VAMS_CORE_VERSION;  // of the interface: part of every symbol
static_assert(sizeof(vams_core_layout) == 176 && sizeof(vams_core_chunk) == 72 &&
              offsetof(vams_core_layout, outputs) == 120);
constexpr uint32_t kMost = 63;  // unknowns and charge sites: a bit each in 64, and one for ground

struct Simparam {
  std::string_view name;
  double value;
};
// What a card has before the simulator says otherwise.
constexpr Simparam kSimparams[] = {{"gmin", 1e-12}, {"reltol", 1e-3}, {"abstol", 1e-12},
                                   {"vntol", 1e-6}, {"tnom", 27.0},   {"sourceScaleFactor", 1.0}};

std::string number(double v) {
  return std::format("double 0x{:016X}", std::bit_cast<uint64_t>(v));
}

// The text of LLVM's constant `[n x type] [...]`, one element for an empty list: a table always has an address.
std::string arrayOf(std::string_view type, const std::vector<std::string>& elements) {
  if (elements.empty()) return std::format("[1 x {}] zeroinitializer", type);
  std::string text = std::format("[{} x {}] [", elements.size(), type);
  for (size_t k = 0; k < elements.size(); ++k) text += (k ? ", " : "") + elements[k];
  return text + "]";
}
template <class T>
std::string numbers(std::string_view type, const std::vector<T>& values) {
  std::vector<std::string> e;
  for (const T& v : values)
    if constexpr (std::is_same_v<T, double>)
      e.push_back(number(v));
    else
      e.push_back(std::format("{} {}", type, v));
  return arrayOf(type, e);
}

class CoreModel {
 public:
  CoreModel(Unit& unit, const ModelInput& input, const AmirModule& module, const StringInterner& interner,
            const std::string& symbol)
      : x(unit), in(input), m(module), strings(interner), name(symbol) {}

  // The whole text, or an error.
  std::expected<CoreText, std::string> make();

 private:
  std::expected<void, std::string> kernels();
  void unknowns();
  void outputs();
  void sources();
  void parameters();
  void shorts();
  void limits();
  void layout();
  std::string filled(std::string_view text) const;

  void set(const std::string& key, uint64_t v) { values[key] = std::to_string(v); }
  void table(const std::string& name_, const std::string& constant) {
    tables += std::format("@core.{} = private unnamed_addr constant {}, align 8\n", name_, constant);
  }
  // The address of a text of its own.
  std::string text(std::string_view s) {
    std::string bytes;
    for (const char ch : s) bytes += std::format("\\{:02X}", static_cast<unsigned char>(ch));
    tables +=
        std::format("@core.text{} = private unnamed_addr constant [{} x i8] c\"{}\\00\"\n", texts, s.size() + 1, bytes);
    return std::format("ptr @core.text{}", texts++);
  }
  // A name that is looked for: in small letters.
  std::string entry(std::string_view s, uint32_t index) {
    std::string small(s);
    for (char& ch : small) ch = static_cast<char>(ch >= 'A' && ch <= 'Z' ? ch + 32 : ch);
    return std::format("%core.name {{ {}, i64 {}, i32 {} }}", text(small), small.size(), index);
  }
  uint8_t unknown(uint32_t node) const { return node < unknownOf.size() ? unknownOf[node] : uint8_t(255); }

  Unit& x;
  const ModelInput& in;
  const AmirModule& m;
  const StringInterner& strings;
  const std::string& name;

  GpuLaneKernels lanes;
  LLVMValueRef paramSetup = nullptr;
  std::vector<uint8_t> unknownOf;  // per node: its unknown, or 255: the flow of a branch that needs none
  std::vector<uint32_t> nodeOf;    // per unknown

  std::map<std::string, std::string> values;  // ${key} of the entries
  std::string tables;
  // An instance field of its own then, behind the multiplier: elements side by side may be at different times.
  const bool readsTime = std::ranges::any_of(m.body.insts, [](const ir::Inst& i) {
    return static_cast<AOp>(i.op) == AOp::SysQuery && static_cast<Builtin>(i.a) == Builtin::Abstime;
  });
  CoreLimits limited;
  uint32_t texts = 0;
};

std::expected<void, std::string> CoreModel::kernels() {
  auto made = emitGpuLaneKernels(x, m, strings, "model");
  if (!made) return std::unexpected(made.error());
  lanes = std::move(*made);
  if (!m.setup.empty()) {
    auto setup = emitCfgSetupKernel(x, m.setup[0], "model");
    if (!setup) return std::unexpected(setup.error());
    paramSetup = *setup;
  }
  return {};
}

// A net, a branch flow or an implicit unknown each; not the flow of a branch whose contributions are its nodes'.
void CoreModel::unknowns() {
  const NodeTable& t = lanes.table;
  uint64_t flows = 0;
  for (uint32_t node = 0; node < t.size(); ++node) {
    const bool none =
        std::ranges::any_of(t.collapsible, [&](const NodeTable::Collapsible& c) { return c.direct && c.flow == node; });
    unknownOf.push_back(none ? uint8_t(255) : static_cast<uint8_t>(nodeOf.size()));
    if (none) continue;
    if (node >= t.nets) flows |= uint64_t(1) << nodeOf.size();
    nodeOf.push_back(node);
  }
  set("nodes", t.size()), set("unknowns", nodeOf.size()), set("flows", flows);
  set("terminals", portCount(in.hir, t.nets));
  table("nodeOf", numbers("i32", nodeOf));
}

// The lists of outputs, and for each the place of its value in what the kernel writes: RES, CHG, JR, JQ side by side.
void CoreModel::outputs() {
  const NodeTable& t = lanes.table;
  const uint32_t n = t.size(), entries = static_cast<uint32_t>(t.entries.size());
  std::vector<uint32_t> rows, sites, from, columns, rowOf;  // rowOf: per partial of a current, its row's place
  std::vector<uint64_t> pattern(nodeOf.size(), 0);
  std::vector<std::string> list, stamps;
  auto add = [&](uint32_t plane, uint32_t row, uint32_t column, uint32_t at) {
    list.push_back(std::format("[3 x i8] [i8 {}, i8 {}, i8 {}]", plane, row, column));
    from.push_back(at);
  };
  // (A net's unknown has the net's number: branch flows come after.)
  auto twin = [&](uint32_t u) {
    return u < lanes.twin.size() ? lanes.twin[u] : kNone32;
  };
  for (uint32_t u = 0; u < nodeOf.size(); ++u) {
    if (t.resist[nodeOf[u]]) rows.push_back(u);
    if (t.react[nodeOf[u]] && twin(u) == kNone32) sites.push_back(u);
  }
  auto place = [](const std::vector<uint32_t>& in_, uint32_t u) {
    return static_cast<uint32_t>(std::ranges::find(in_, u) - in_.begin());
  };
  for (uint32_t u : rows) add(0, u, 0, nodeOf[u]);
  for (uint32_t k = 0; k < entries; ++k) {
    const NodeEntry& e = t.entries[k];
    if (!e.resist) continue;
    add(1, unknown(e.row), unknown(e.col), 2 * n + k);
    columns.push_back(unknown(e.col)), rowOf.push_back(place(rows, unknown(e.row)));
    pattern[unknown(e.row)] |= uint64_t(1) << unknown(e.col);
  }
  set("static", list.size());
  for (uint32_t s = 0; s < sites.size(); ++s) {
    add(2, s, 0, n + nodeOf[sites[s]]);
    stamps.push_back(std::format("[3 x i8] [i8 {}, i8 {}, i8 0]", s, sites[s]));
    for (uint32_t u = 0; u < lanes.twin.size(); ++u)
      if (twin(u) == sites[s]) stamps.push_back(std::format("[3 x i8] [i8 {}, i8 {}, i8 1]", s, u));
  }
  for (uint32_t k = 0; k < entries; ++k)
    if (const NodeEntry& e = t.entries[k]; e.react && twin(unknown(e.row)) == kNone32)
      add(3, place(sites, unknown(e.row)), unknown(e.col), 2 * n + entries + k);
  set("rows", rows.size()), set("sites", sites.size()), set("stamps", stamps.size()), set("outputs", list.size()),
      set("entries", entries);
  set("partials", rowOf.size()), set("room", 2 * size_t(n) + 2 * size_t(entries));
  table("outputs", arrayOf("[3 x i8]", list));
  table("stamps", arrayOf("[3 x i8]", stamps));
  table("from", numbers("i32", from));
  table("columns", numbers("i32", columns));
  table("rowOf", numbers("i32", rowOf));
  table("pattern", numbers("i64", pattern));
}

// The noise generators: one per call and branch. The rows of one call are one source.
void CoreModel::sources() {
  const std::vector<NodeTable::Source>& noise = lanes.table.noise;
  std::vector<std::string> list, kinds;
  for (const NodeTable::Source& s : noise) {
    const auto first = std::ranges::find(noise, s.site, &NodeTable::Source::site) - noise.begin();
    const bool flicker = s.kind == VAMS_NOISE_FLICKER,
               shared = std::ranges::count(noise, s.site, &NodeTable::Source::site) > 1;
    const uint32_t row = s.pos == kNone32 ? s.neg : s.pos, back = s.pos == kNone32 ? kNone32 : s.neg;
    list.push_back(std::format("%core.generator {{ {}, i8 {}, i8 {}, i8 {}, i8 {} }}", text(s.name), unknown(row),
                               unknown(back), flicker ? 1 : 0, first));
    kinds.push_back(std::format("i8 {}", (flicker ? 1 : 0) | (shared ? 2 : 0)));
  }
  set("generators", noise.size());
  table("generators", arrayOf("%core.generator", list));
  table("noiseKinds", arrayOf("i8", kinds));
}

// The parameters' names, defaults and ranges, the instance's fields, what $simparam reads; where a card has them.
void CoreModel::parameters() {
  const uint32_t n = static_cast<uint32_t>(m.params.size());
  const std::vector<std::string> asked = cfgSimparams(m);
  const std::vector<vams_param_info> about = paramInfo(m, in.hir, paramSetup != nullptr);
  std::vector<std::string> names, info_, fields{entry("mfactor", 0), entry("$mfactor", 0)}, simulator;
  std::vector<double> words = m.paramDefaults;
  auto isHidden = [&](uint32_t i) {
    return strings.str(m.params[i]).starts_with(kSimParamPrefix);
  };
  for (uint32_t i = 0; i < n; ++i) {
    const HParam* p = in.hir && i < in.hir->params.size() ? &in.hir->params[i] : nullptr;
    if (!isHidden(i) && !(p && (p->local || p->isArray()))) {
      const std::string written(strings.str(m.params[i])), plain = exportedName(written);
      names.push_back(entry(written, i));
      if (plain != written)
        names.push_back(entry(plain, i));  // an element of an array, `c[3]`, as VerA names it: cZ5b3Z5d
    }
    info_.push_back(
        std::format("%core.parameter {{ {}, {}, i32 {} }}", number(about[i].lo), number(about[i].hi), about[i].flags));
  }
  for (const HAlias& a : in.hir ? in.hir->aliases : std::vector<HAlias>()) {
    if (a.param < n) names.push_back(entry(strings.str(a.name), a.param));
    if (a.param == kNone32 && a.system.valid() && strings.str(a.system) == "$mfactor")
      fields.push_back(entry(strings.str(a.name), 0));
  }
  const uint32_t givenAt = n, temperatureAt = n + (n + 7) / 8, simparamAt = temperatureAt + 1,
                 cacheAt = simparamAt + static_cast<uint32_t>(asked.size());
  words.resize(cacheAt + lanes.cache, 0.0);
  words[temperatureAt] = 300.15;
  // What the simulator says: by the name, into the word that $simparam reads, the parameter that a default reads, or both.
  // The index: the word, and in the upper half the parameter's number plus 1.
  std::map<std::string, uint32_t> told{{"$temperature", temperatureAt}};
  for (uint32_t k = 0; k < asked.size(); ++k) {
    const auto* known = std::ranges::find(kSimparams, asked[k], &Simparam::name);
    words[simparamAt + k] = known != std::end(kSimparams) ? known->value : std::nan("");
    told[asked[k]] = simparamAt + k;
  }
  for (uint32_t i = 0; i < n; ++i)
    if (isHidden(i))
      told.try_emplace(std::string(strings.str(m.params[i]).substr(kSimParamPrefix.size())), i).first->second |= (i + 1)
                                                                                                                 << 16;
  for (const auto& [text_, at] : told) simulator.push_back(entry(text_, at));

  // The given flags that a kernel reads tell cards apart.
  std::vector<uint8_t> reads(size_t(temperatureAt - givenAt) * 8, 0);
  if (const auto given = cfgGiven(m))
    for (uint32_t k : *given) reads[k] = 255;
  else
    std::ranges::fill(reads, uint8_t(255));
  set("parameters", n), set("given", givenAt), set("givenWords", temperatureAt - givenAt);
  set("temperature", temperatureAt), set("simparams", simparamAt), set("cache", cacheAt), set("words", words.size());
  if (readsTime) fields.push_back(entry("$abstime", 1));
  set("names", names.size()), set("fieldNames", fields.size()), set("fields", readsTime ? 2 : 1);
  values["reads.time"] = readsTime ? "true" : "false";
  set("simulator", simulator.size());
  table("defaults", numbers("double", words));
  table("names", arrayOf("%core.name", names));
  table("fields", arrayOf("%core.name", fields));
  table("simulator", arrayOf("%core.name", simulator));
  table("about", arrayOf("%core.parameter", info_));
  table("givenRead", numbers("i8", reads));
}

// The branches that a card can make a short.
void CoreModel::shorts() {
  const NodeTable& t = lanes.table;
  std::vector<std::string> list;
  for (const NodeTable::Collapsible& c : t.collapsible)
    list.push_back(std::format("[4 x i32] [i32 {}, i32 {}, i32 {}, i32 {}]", unknown(c.node),
                               c.into == kNone32 ? 64u : unknown(c.into), c.direct ? 255u : unknown(c.flow),
                               c.flow - t.nets));
  set("shorts", list.size()), set("branches", t.flows);
  table("shorts", arrayOf("[4 x i32]", list));
}

// What `limit` and `seed` do.
void CoreModel::limits() {
  const uint32_t n = static_cast<uint32_t>(nodeOf.size());
  limited = planCoreLimits(m, unknownOf, n, portCount(in.hir, lanes.table.nets));
  set("limitSites", limited.sites), set("limitSitesBytes", 40 * uint64_t(limited.sites));
  set("points", n + 1), set("pointsBytes", 8 * (uint64_t(n) + 1)), set("seeds", limited.seeds);
  values["limitSteps"] = limited.steps, values["seedSteps"] = limited.seedSteps;
  if (!limited.steps.empty()) mathFunction(x, "log", 1);
}

void CoreModel::layout() {
  const NodeTable& t = lanes.table;
  // A variable that every evaluation writes before it reads it carries nothing from one point to the next.
  std::vector<double> cells(t.state, 0.0), state;
  std::vector<uint32_t> cellOf;
  const std::vector<uint8_t> written = storedFirst(m);
  for (uint32_t k = 0; k < m.memory.size(); ++k) {
    const AmirModule::MemoryVar& v = m.memory[k];
    for (uint32_t j = 0; j < v.count && v.first + j < cells.size(); ++j) {
      if (j < v.init.size()) cells[v.first + j] = v.init[j];
      if (v.retained && !written[k]) cellOf.push_back(v.first + j), state.push_back(cells[v.first + j]);
    }
  }
  set("state", state.size()), set("cells", cells.size());
  table("cells", numbers("double", cells));
  table("cellOf", numbers("i32", cellOf));
  table("state", numbers("double", state));
  table("fieldValues", numbers("double", std::vector<double>{1.0, 0.0}));
  table("fieldNames", arrayOf("ptr", {text("mfactor"), text("$abstime")}));
  const bool linear = t.constResist && t.constReact && state.empty() && !readsTime;
  auto v = [&](const char* key) -> const std::string& {
    return values.at(key);
  };
  std::string counts;
  for (const std::string& c : {v("unknowns"), v("terminals"), v("rows"), v("sites"), v("fields"), v("generators"),
                               std::string("0"), std::string(limited.steps.empty() ? "0" : "1"), std::string("0"),
                               std::string(linear ? "1" : "0"), std::string("255")})
    counts += (counts.empty() ? "i8 " : ", i8 ") + c;
  tables += std::format(
      "@{}layout = constant %core.layout {{ i32 {}, i32 176, i32 72, {}, [11 x i8] [{}], i64 0, [4 x i64] "
      "zeroinitializer, "
      "i64 {}, i64 {}, i32 {}, i32 {}, [3 x i8] [i8 255, i8 255, i8 255], i32 {}, i32 {}, ptr @core.outputs, "
      "ptr @core.stamps, ptr @core.generators, ptr @core.fieldValues, ptr @core.fieldValues, ptr @core.fieldNames, ptr "
      "@core.state "
      "}}\n",
      v("symbol"), kVersion, text(name), counts, v("flows"), v("seeds"), v("words"), state.size(), v("outputs"),
      v("stamps"));
}

// The entries with this model's values in them.
std::string CoreModel::filled(std::string_view rest) const {
  std::string out;
  for (size_t at; (at = rest.find("${")) != std::string_view::npos;) {
    const size_t end = rest.find('}', at);
    out += rest.substr(0, at);
    out += values.at(std::string(rest.substr(at + 2, end - at - 2)));
    rest.remove_prefix(end + 1);
  }
  return out.append(rest);
}

// What LLVM prints, without the machine it was made for, and with constants as every version reads them: LLVM 23 writes
// `f0x3FF0...`, `+inf` and `+qnan` where the ones before have the bits alone.
std::string portable(std::string_view printed) {
  static constexpr std::pair<std::string_view, std::string_view> kSpelled[] = {{"+inf", "0x7FF0000000000000"},
                                                                               {"-inf", "0xFFF0000000000000"},
                                                                               {"+qnan", "0x7FF8000000000000"},
                                                                               {"-qnan", "0xFFF8000000000000"},
                                                                               {"f0x", "0x"}};
  std::string out;
  while (!printed.empty()) {
    const size_t end = std::min(printed.find('\n'), printed.size());
    std::string_view line = printed.substr(0, end);
    printed.remove_prefix(std::min(end + 1, printed.size()));
    if (line.starts_with(';') || line.starts_with("target ") || line.starts_with("source_filename") ||
        line.starts_with("attributes #"))
      continue;
    bool quoted = false;
    for (size_t i = 0; i < line.size();) {
      quoted ^= line[i] == '"';
      const bool word = !quoted && i > 0 && (line[i - 1] == ' ' || line[i - 1] == '(');
      if (word && line[i] == '#') {  // a group of attributes
        while (i < line.size() && line[i] != ' ') ++i;
        continue;
      }
      const auto* spelled =
          word ? std::ranges::find_if(kSpelled, [&](const auto& s) { return line.substr(i).starts_with(s.first); })
               : std::end(kSpelled);
      if (spelled != std::end(kSpelled))
        out += spelled->second, i += spelled->first.size();
      else
        out += line[i++];
    }
    out += '\n';
  }
  return out;
}

// Parses and verifies the whole; everything called has a body.
std::string mistakeIn(const std::string& text) {
  LLVMContextRef context = LLVMContextCreate();
  LLVMMemoryBufferRef buffer = LLVMCreateMemoryBufferWithMemoryRangeCopy(text.data(), text.size(), "core");
  LLVMModuleRef mod = nullptr;
  char* message = nullptr;
  std::string error;
  if (LLVMParseIRInContext(context, buffer, &mod, &message))
    error = "the text of --emit=core is no LLVM IR (a compiler bug): " + takeMessage(message);
  else
    error = invalidity(mod, "the text of --emit=core");
  for (LLVMValueRef f = error.empty() ? LLVMGetFirstFunction(mod) : nullptr; f && error.empty();
       f = LLVMGetNextFunction(f)) {
    size_t length = 0;
    const char* called = LLVMGetValueName2(f, &length);
    if (!LLVMGetFirstBasicBlock(f) && !std::string_view(called, length).starts_with("llvm."))
      error = "--emit=core calls `" + std::string(called, length) + "`, which has no body (a compiler bug)";
  }
  if (mod) LLVMDisposeModule(mod);
  LLVMContextDispose(context);
  return error;
}

std::expected<CoreText, std::string> CoreModel::make() {
  if (auto ok = kernels(); !ok) return std::unexpected(ok.error());
  if (lanes.table.size() > kMost || m.params.size() + lanes.cache > 60000)
    return std::unexpected("it has more than 63 unknowns, or a card of more than 60,000 numbers");
  if (!lanes.table.ac.empty() || !lanes.table.dyn.empty())
    return std::unexpected("it has a source or a delay of small signals");
  values["symbol"] = std::format("vera_v{}_{}__", kVersion, name);
  unknowns();
  outputs();
  sources();
  parameters();
  shorts();
  limits();
  layout();
  for (const auto& [key, field] : {std::pair{"envSize", sizeof(vams_lane_env)},
                                   {"envAnalysis", offsetof(vams_lane_env, analysis)},
                                   {"envSimparam", offsetof(vams_lane_env, simparam)},
                                   {"envMfactor", offsetof(vams_lane_env, mfactor)},
                                   {"envGiven", offsetof(vams_lane_env, param_given)},
                                   {"envNoise", offsetof(vams_lane_env, noise)},
                                   {"envLimits", offsetof(vams_lane_env, lim_next)},
                                   {"envModes", offsetof(vams_lane_env, flow_mode)}})
    set(key, field);
  for (const char* key : {"parameters", "givenWords", "nodes", "words", "cells"})
    set(std::string(key) + "Bytes", 8 * std::stoull(values.at(key)));
  set("generatorsBytes", 24 * lanes.table.noise.size());
  set("analysisDc", VAMS_SIM_DC), set("analysisNoise", VAMS_SIM_NOISE);
  constexpr uint32_t kFailed = VAMS_STATUS_FATAL | VAMS_STATUS_INDEX | VAMS_STATUS_RUNAWAY | VAMS_STATUS_UNSETTLED;
  set("failed", kFailed), set("ended", VAMS_STATUS_FINISH | VAMS_STATUS_STOP);
  set("refusing", VAMS_STATUS_FATAL | VAMS_STATUS_INDEX | VAMS_STATUS_RUNAWAY | VAMS_STATUS_ERROR);
  set("flagLow", VAMS_PARAM_LO_INCLUSIVE), set("flagHigh", VAMS_PARAM_HI_INCLUSIVE), set("flagRange", VAMS_PARAM_RANGE);
  set("flagShape", VAMS_PARAM_SHAPE), set("flagInteger", VAMS_PARAM_INTEGER);
  // The optional kernels are called where they are; the entries call one name.
  values["paramSetup"] = paramSetup ? "call i32 @model_param_setup(ptr %in, ptr %texts, ptr %given, ptr %card, ptr "
                                      "%textsOut, ptr %refused)"
                                    : "add i32 0, 0";
  values["hasParamSetup"] = paramSetup ? "true" : "false";
  values["setup"] =
      lanes.setup ? "call void @model_setup_lane(ptr %card, double %T, ptr %cache, ptr null, i64 0, i64 1)" : "";

  for (LLVMValueRef f = LLVMGetFirstFunction(x.mod); f; f = LLVMGetNextFunction(f))
    if (LLVMGetFirstBasicBlock(f)) LLVMSetLinkage(f, LLVMInternalLinkage);
  if (std::string error = invalidity(x.mod, "the LLVM IR of a kernel"); !error.empty()) return std::unexpected(error);
  std::string out = std::format("; model {}, made by vamsc --emit=core, interface version {}\n", name, kVersion);
  out += portable(textOf(x.mod)) + std::string(kCoreTypes);
  for (const auto& [intrinsic, declaration] : kCoreIntrinsics)
    if (!LLVMGetNamedFunction(x.mod, intrinsic.data())) out += declaration;
  out += tables + filled(kCoreEntries) + filled(limited.steps.empty() ? kCoreNoLimits : kCoreLimitEntries);
  if (std::string error = mistakeIn(out); !error.empty()) return std::unexpected(error);
  return CoreText{std::move(out), std::move(limited.dropped)};
}

}  // namespace

std::vector<GpuGap> coreGaps(const ModelInput& in, const CodegenOptions& options, const StringInterner& strings) {
  std::vector<GpuGap> gaps = gpuGaps(*in.analog, options, strings);
  auto add = [&](std::string what, uint32_t origin) {
    if (!std::ranges::contains(gaps, what, &GpuGap::what)) gaps.push_back({std::move(what), origin});
  };
  if (in.hir)
    for (const HParam& p : in.hir->params)
      if (p.type == Type::Long || p.type == Type::String)
        add("the parameter `" + std::string(strings.str(p.name)) + "`, which is neither real nor a 32-bit integer",
            p.node.v);
  const ir::Body& body = in.analog->body;
  for (size_t i = 0; i < body.insts.size(); ++i) {
    const AOp op = static_cast<AOp>(body.insts[i].op);
    const uint32_t origin = i < body.origin.size() ? body.origin[i] : 0;
    if (op == AOp::SysTask && static_cast<SysTask>(body.insts[i].a) == SysTask::BoundStep) add("`$bound_step`", origin);
    if (op != AOp::CallN && op != AOp::CallOp && op != AOp::SysQuery) continue;
    switch (const Builtin b = static_cast<Builtin>(body.insts[i].a)) {
      case Builtin::AnalogInitial: add("`analog initial`", origin); break;
      case Builtin::AcStim:
      case Builtin::InitialStep:
      case Builtin::FinalStep: add("`" + std::string(info(b).spelling) + "`", origin); break;
      default: break;
    }
  }
  return gaps;
}

std::expected<CoreText, std::string> compileCore(const ModelInput& in, const StringInterner& strings,
                                                 const CodegenOptions& options, const TargetInfo& host,
                                                 const std::string& name) {
  initLlvm();
  CodegenOptions o = options;
  o.emit = EmitKind::StaticLib;  // nothing hidden by Unit::exported
  o.vectorMath = true;
  TargetInfo t = host;
  t.vectorWidth = 1;
  t.gpu = t.fma = true;
  t.avx2 = t.avx512 = false;
  Unit x(o, t);
  x.core = true;
  const uint32_t nets = static_cast<uint32_t>(in.analog->nets.size());
  x.terminals =
      o.testbenchDevice ? nets : portCount(in.hir, nets);  // (a testbench knows the source's unknowns: no net merges)
  const std::unique_ptr<AmirModule> active = withoutIdleState(*in.analog);
  const AmirModule& module = active ? *active : *in.analog;
  const std::unique_ptr<AmirModule> charged = o.testbenchDevice ? nullptr : withChargePaths(module);
  return CoreModel(x, in, charged ? *charged : module, strings, name).make();
}

std::string coreObject(const std::string& text, const TargetInfo& target, int optLevel, std::string& error) {
  initLlvm();
  LLVMContextRef context = LLVMContextCreate();
  LLVMModuleRef mod = nullptr;
  char* message = nullptr;
  std::string object;
  if (LLVMParseIRInContext(context, LLVMCreateMemoryBufferWithMemoryRangeCopy(text.data(), text.size(), "core"), &mod,
                           &message))
    error = takeMessage(message);
  else
    object = compileModuleObject(mod, target, optLevel, error);
  if (mod) LLVMDisposeModule(mod);
  LLVMContextDispose(context);
  return object;
}

}  // namespace vams
