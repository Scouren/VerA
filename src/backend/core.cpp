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
// The text names no machine, and older versions of LLVM read it: `portableIr` takes out what depends on either.
#include <algorithm>
#include <cmath>
#include <format>
#include <limits>
#include <map>

#include "../../runtime/vams_core.h"
#include "../../runtime/vams_device.h"
#include "../../runtime/vams_model.h"
#include "kernel/card_pattern.h"
#include "core_entries.h"
#include "core_four_entries.h"
#include "core_facts.h"
#include "core_limit.h"
#include "core_limit_entries.h"
#include "core_limit_four.h"
#include "descriptor.h"
#include "kernel/card_only.h"
#include "kernel/deps.h"
#include "llvm_unit.h"
#include "vams/base/hash.h"
#include "vams/ir/control_deps.h"
#include "vams/ir/observers.h"
#include "vams/ir/runtime_calls.h"
#include "vams/sim/device.h"
#include "vams/sim/format.h"

namespace vams {
using namespace be;
namespace {

constexpr uint32_t kVersion = VAMS_CORE_VERSION;  // of the interface: part of every symbol
static_assert(sizeof(vams_core_layout) == 208 && sizeof(vams_core_chunk) == 72 &&
              offsetof(vams_core_layout, outputs) == 120 && offsetof(vams_core_layout, jumped) == 200);
static_assert(kCoreLevel == VAMS_CORE_LEVEL && kCoreUntil == VAMS_CORE_UNTIL && kCoreDelay == VAMS_CORE_DELAY);
constexpr uint32_t kMost = 63;  // unknowns and charge sites: a bit each in 64, and one for ground

struct Simparam {
  std::string_view name;
  double value;
};
// What a card has before the simulator says otherwise.
constexpr Simparam kSimparams[] = {{"gmin", 1e-12}, {"reltol", 1e-3}, {"abstol", 1e-12},
                                   {"vntol", 1e-6}, {"tnom", 27.0},   {"sourceScaleFactor", 1.0}};

}  // namespace

double be::simparamStandard(std::string_view name) {
  const auto* known = std::ranges::find(kSimparams, name, &Simparam::name);
  return known != std::end(kSimparams) ? known->value : std::nan("");
}

namespace {

// What the entries call a value of one element, and of four side by side.
constexpr std::string_view kKind[] = {"double", "<4 x double>"};
std::string ofFour(double v) {
  return std::format("<{0}, {0}, {0}, {0}>", number(v));
}

class CoreModel : CoreTables {
 public:
  CoreModel(Unit& unit, const ModelInput& input, const AmirModule& module, const StringInterner& interner,
            const std::string& symbol)
      : x(unit), in(input), m(module), strings(interner), name(symbol) {}

  // The whole text, or an error.
  std::expected<CoreText, std::string> make();
  CoreFacts facts;  // after make()

 private:
  std::expected<void, std::string> kernels();
  void unknowns();
  void outputs();
  std::string valuesText();
  std::string messagesText();
  std::string hidden(const std::string& text_) const;
  struct Message {  // vams_core_message
    std::string format;
    std::vector<std::string> kinds;
    uint32_t task;
  };
  Message messageOf(const ir::Inst& in) const;
  std::string restSteps(const std::vector<uint64_t>& pattern) const;
  std::string storeSteps(const std::vector<uint32_t>& from, const std::vector<uint32_t>& columns,
                         const std::vector<uint32_t>& rowOf, uint32_t rows, bool four, bool row) const;
  void sources();
  void parameters();
  void shorts();
  void limits();
  void layout();
  std::string unknownName(uint32_t node) const;
  std::string filled(std::string_view text) const { return coreFilled(text, values); }

  void set(const std::string& key, uint64_t v) { values[key] = std::to_string(v); }
  // A name that is looked for: in small letters.
  struct Name {
    std::string small;
    uint32_t index;
  };
  static Name entry(std::string_view s, uint32_t index) {
    std::string small(s);
    for (char& ch : small) ch = static_cast<char>(ch >= 'A' && ch <= 'Z' ? ch + 32 : ch);
    return {std::move(small), index};
  }
  // The table that core.find halves.
  std::string sorted(std::vector<Name> names) {
    std::ranges::stable_sort(names, {},
                             [](const Name& n) { return std::pair(n.small.size(), std::string_view(n.small)); });
    std::vector<std::string> list;
    for (const Name& n : names)
      list.push_back(std::format("%core.name {{ {}, i64 {}, i32 {} }}", text(n.small), n.small.size(), n.index));
    return arrayOf("%core.name", list);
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
  // An instance field of its own then, behind the multiplier: elements side by side may be at different times.
  const bool readsTime = std::ranges::any_of(m.body.insts, [](const ir::Inst& i) {
    return static_cast<AOp>(i.op) == AOp::SysQuery && static_cast<Builtin>(i.a) == Builtin::Abstime;
  });
  // Whether an initial condition holds (coreNets): the simulator says it, as it says the time.
  const bool readsStatic = std::ranges::any_of(m.body.insts, [&](const ir::Inst& i) {
    if (static_cast<AOp>(i.op) != AOp::CallN || static_cast<Builtin>(i.a) != Builtin::Analysis) return false;
    const std::vector<uint32_t> cells = argCellsOf(m, i);
    return std::ranges::any_of(cells, [&](uint32_t c) { return constantText(m, c) == kStaticField; });
  });
  std::vector<uint32_t> fieldColumn;  // per AmirModule::Core::fields: its column
  const uint32_t version = m.core.mixed ? VAMS_CORE_DIGITAL_VERSION : kVersion;
  CoreLimits limited;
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
  for (const bool four : {false, true}) {
    std::string& gather = values[four ? "fourGatherSteps" : "gatherSteps"];
    for (uint32_t u = 0; u < nodeOf.size(); ++u)
      gather += std::format(
          "  %column.at{0} = getelementptr ptr, ptr %{2}, i32 {0}\n  %column{0} = load ptr, ptr %column.at{0}\n"
          "  %value.at{0} = getelementptr double, ptr %column{0}, i64 %e\n  %value{0} = load {3}, ptr %value.at{0}, "
          "align 8\n"
          "  %x.at{0} = getelementptr {3}, ptr %x, i32 {1}\n  store {3} %value{0}, ptr %x.at{0}, align {4}\n",
          u, nodeOf[u], four ? "inputs" : "columns", kKind[four], four ? 32 : 8);
  }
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
    if (!e.resist || lanes.idle[k]) continue;
    add(1, unknown(e.row), unknown(e.col), 2 * n + k);
    columns.push_back(unknown(e.col)), rowOf.push_back(place(rows, unknown(e.row)));
    pattern[unknown(e.row)] |= uint64_t(1) << unknown(e.col);
    facts.conductive.emplace_back(unknown(e.row), unknown(e.col));
  }
  set("static", list.size());
  for (uint32_t s = 0; s < sites.size(); ++s) {
    add(2, s, 0, n + nodeOf[sites[s]]);
    stamps.push_back(std::format("[3 x i8] [i8 {}, i8 {}, i8 0]", s, sites[s]));
    for (uint32_t u = 0; u < lanes.twin.size(); ++u)
      if (twin(u) == sites[s]) stamps.push_back(std::format("[3 x i8] [i8 {}, i8 {}, i8 1]", s, u));
  }
  for (uint32_t k = 0; k < entries; ++k)
    if (const NodeEntry& e = t.entries[k]; e.react) {
      facts.capacitive.emplace_back(unknown(e.row), unknown(e.col));
      if (twin(unknown(e.row)) == kNone32) add(3, place(sites, unknown(e.row)), unknown(e.col), 2 * n + entries + k);
    }
  set("rows", rows.size()), set("sites", sites.size()), set("stamps", stamps.size()), set("outputs", list.size()),
      set("entries", entries);
  set("partials", rowOf.size()), set("room", 2 * size_t(n) + 2 * size_t(entries));
  table("outputs", arrayOf("[3 x i8]", list));
  table("stamps", arrayOf("[3 x i8]", stamps));
  values["restSteps"] = restSteps(pattern);
  for (const bool four : {false, true})
    for (const bool row : {false, true})
      values[std::string(four ? "four" : "one") + (row ? "RowSteps" : "StoreSteps")] =
          storeSteps(from, columns, rowOf, static_cast<uint32_t>(rows.size()), four, row);
}

// Per unknown the set its current depends on at rest, of the declared one `pattern`, into %own: the program of
// GpuLaneKernels::restOps, a line an operation.
std::string CoreModel::restSteps(const std::vector<uint64_t>& pattern) const {
  std::string text;
  std::vector<std::string> sets;
  auto byUnknown = [&](uint64_t nodes) {
    uint64_t set = 0;
    for (uint32_t u = 0; u < nodeOf.size(); ++u) set |= (nodes >> nodeOf[u] & 1) << u;
    return set;
  };
  for (const vams_dev_set_op& o : lanes.restOps) {
    const size_t k = sets.size();
    if (o.what == VAMS_SET_IS) {
      sets.push_back(std::to_string(byUnknown(lanes.restSets[o.a])));
      continue;
    }
    sets.push_back(std::format("%set{}", k));
    if (o.what == VAMS_SET_OR || o.what == VAMS_SET_AND) {
      text += std::format("  %set{} = {} i64 {}, {}\n", k, o.what == VAMS_SET_OR ? "or" : "and", sets[o.a], sets[o.b]);
      continue;
    }
    if (o.b & CardPattern::kParameter) {
      text += std::format(
          "  %cell.at{0} = getelementptr double, ptr %card, i32 {1}\n  %cell{0} = load double, ptr %cell.at{0}\n"
          "  %holds{0} = fcmp {2} double %cell{0}, 0.0\n  %set{0} = select i1 %holds{0}, i64 {3}, i64 0\n",
          k, o.b & ~CardPattern::kParameter, o.what == VAMS_SET_UNLESS_ZERO ? "une" : "oeq", sets[o.a]);
      continue;
    }
    const bool number = o.what == VAMS_SET_UNLESS_ZERO;
    text += std::format("  %cell.at{0} = getelementptr double, ptr %cache, i32 {1}\n", k, number ? o.b : o.b / 64);
    text += number ? std::format(
                         "  %cell{0} = load double, ptr %cell.at{0}\n  %holds{0} = fcmp une double %cell{0}, 0.0\n", k)
                   : std::format(
                         "  %cell{0} = load i64, ptr %cell.at{0}\n  %bit{0} = and i64 %cell{0}, {1}\n"
                         "  %holds{0} = icmp {2} i64 %bit{0}, 0\n",
                         k, uint64_t(1) << o.b % 64, o.what == VAMS_SET_IF ? "ne" : "eq");
    text += std::format("  %set{0} = select i1 %holds{0}, i64 {1}, i64 0\n", k, sets[o.a]);
  }
  for (uint32_t u = 0; u < nodeOf.size(); ++u) {
    const uint32_t row = nodeOf[u] < lanes.restRows.size() ? lanes.restRows[nodeOf[u]] : kNone32;
    text += std::format(
        "  %own{0} = and i64 {1}, {2}\n  %own.at{0} = getelementptr i64, ptr %own, i32 {0}\n  store i64 %own{0}, ptr "
        "%own.at{0}\n",
        u, row == kNone32 ? "-1" : sets[row], pattern[u]);
  }
  return text;
}

// core.store as straight code: `from` has the place of each output in %out, the conductances' columns and rows stand beside.
// `four`: of four elements, core.four.store. `row`: into places side by side, not into columns (core.store.row).
std::string CoreModel::storeSteps(const std::vector<uint32_t>& from, const std::vector<uint32_t>& columns,
                                  const std::vector<uint32_t>& rowOf, uint32_t rows, bool four, bool row) const {
  const std::string_view type = kKind[four], near = four ? ", align 32" : "", far = four ? ", align 8" : "";
  const auto partials = static_cast<uint32_t>(columns.size()), count = static_cast<uint32_t>(from.size());
  std::string text;
  auto scaled = [&](const std::string& way, uint32_t k) {
    text += std::format(
        "  %{0}raw.at{1} = getelementptr {3}, ptr %out, i32 {2}\n  %{0}raw{1} = load {3}, ptr %{0}raw.at{1}{4}\n"
        "  %{0}v{1} = fmul {3} %m, %{0}raw{1}\n",
        way, k, from[k], type, near);
    return std::format("%{}v{}", way, k);
  };
  auto store = [&](const std::string& way, uint32_t k, const std::string& value) {
    if (row) {
      text += std::format("  %{0}into{1} = getelementptr {3}, ptr %row, i32 {1}\n  store {3} {2}, ptr %{0}into{1}{4}\n",
                          way, k, value, type, near);
      return;
    }
    text += std::format(
        "  %{0}column.at{1} = getelementptr ptr, ptr %columns, i32 {1}\n  %{0}column{1} = load ptr, ptr "
        "%{0}column.at{1}\n"
        "  %{0}into{1} = getelementptr double, ptr %{0}column{1}, i64 %to\n  store {3} {2}, ptr %{0}into{1}{4}\n",
        way, k, value, type, far);
  };
  for (const bool carried : {false, true}) {
    const std::string way = carried ? "c." : "h.";
    text += carried ? "there:\n" : "here:\n";
    std::vector<uint8_t> stepped(nodeOf.size(), 0);
    for (uint32_t u : columns)
      if (carried && !stepped[u]++)
        text += std::format(
            "  %there.at.at{0} = getelementptr ptr, ptr %iterate, i32 {0}\n  %there.at{0} = load ptr, ptr "
            "%there.at.at{0}\n"
            "  %there.e{0} = getelementptr double, ptr %there.at{0}, i64 %e\n  %there{0} = load {2}, ptr "
            "%there.e{0}{4}\n"
            "  %here.at{0} = getelementptr {2}, ptr %x, i32 {1}\n  %here{0} = load {2}, ptr %here.at{0}{3}\n"
            "  %way{0} = fsub {2} %there{0}, %here{0}\n",
            u, nodeOf[u], type, near, far);
    for (uint32_t r = 0; r < rows; ++r) {
      std::string f = scaled(way, r);
      for (uint32_t p = 0; p < partials; ++p) {
        if (rowOf[p] != r) continue;
        const std::string g = scaled(way, rows + p);
        store(way, rows + p, g);
        if (!carried) continue;
        text += std::format("  %share{0} = fmul {4} {1}, %way{2}\n  %sum{0} = fadd {4} {3}, %share{0}\n", p, g,
                            columns[p], f, type);
        f = std::format("%sum{}", p);
      }
      store(way, r, f);
    }
    text += "  br label %joined\n";
  }
  text += "joined:\n  br i1 %static, label %done, label %rest\nrest:\n";
  for (uint32_t k = rows + partials; k < count; ++k) store("r.", k, scaled("r.", k));
  return text + "  br label %done\ndone:\n  ret void\n";
}

// The noise generators: one per call and branch. The rows of one call are one source.
void CoreModel::sources() {
  const std::vector<NodeTable::Source>& noise = lanes.table.noise;
  std::vector<std::string> list, kinds, tableOf;
  for (const NodeTable::Source& s : noise) {
    const auto first = std::ranges::find(noise, s.site, &NodeTable::Source::site) - noise.begin();
    const bool flicker = s.kind == VAMS_NOISE_FLICKER,
               shared = std::ranges::count(noise, s.site, &NodeTable::Source::site) > 1;
    const uint32_t row = s.pos == kNone32 ? s.neg : s.pos, back = s.pos == kNone32 ? kNone32 : s.neg;
    const auto knots = std::ranges::find(m.core.tables, s.site, &AmirModule::Core::Table::source);
    const bool tabled = knots != m.core.tables.end();
    const auto kind = static_cast<uint8_t>(tabled    ? knots->log ? VAMS_CORE_TABLE_LOG : VAMS_CORE_TABLE
                                           : flicker ? VAMS_CORE_FLICKER
                                                     : VAMS_CORE_WHITE);
    tableOf.push_back(std::format("[2 x i32] [i32 {}, i32 {}]", tabled ? m.memory[knots->first].first : 0,
                                  tabled ? knots->count / 2 : 0));
    facts.generators.push_back({s.name, unknown(row), unknown(back), kind, static_cast<uint8_t>(first)});
    list.push_back(std::format("%core.generator {{ {}, i8 {}, i8 {}, i8 {}, i8 {} }}", text(s.name), unknown(row),
                               unknown(back), kind, first));
    kinds.push_back(std::format("i8 {}", (flicker ? 1 : 0) | (shared ? 2 : 0)));
  }
  if (!m.core.tables.empty()) table("tableOf", arrayOf("[2 x i32]", tableOf));
  // Of a table that hangs on more than the card no entry says anything: its name, for who wants to tell.
  std::vector<std::string> omitted;
  for (const ir::Inst& in : m.body.insts) {
    if (static_cast<AOp>(in.op) != AOp::CallN) continue;
    const Builtin b = static_cast<Builtin>(in.a);
    if (b != Builtin::NoiseTable && b != Builtin::NoiseTableLog) continue;
    const std::vector<uint32_t> cells = argCellsOf(m, in);
    const std::string label = cells.empty() ? std::string() : constantText(m, cells[0]).value_or("");
    omitted.push_back(text(label.empty() ? std::string(info(b).spelling) : label));
  }
  set("omitted", omitted.size());
  values["omittedAt"] = omitted.empty() ? "@core.fieldValues" : "@core.omitted";  // (nobody reads an empty list)
  if (!omitted.empty()) table("omitted", arrayOf("ptr", omitted));
  set("generators", noise.size());
  table("generators", arrayOf("%core.generator", list));
  table("noiseKinds", arrayOf("i8", kinds));
}

// The parameters' names, defaults and ranges, the instance's fields, what $simparam reads; where a card has them.
void CoreModel::parameters() {
  const uint32_t n = static_cast<uint32_t>(m.params.size());
  const std::vector<std::string> asked = cfgSimparams(m);
  const std::vector<vams_param_info> about = paramInfo(m, in.hir, paramSetup != nullptr);
  std::vector<Name> names, fields{entry("mfactor", 0), entry("$mfactor", 0)}, simulator;
  std::vector<std::string> info_;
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
        names.push_back(entry(plain, i));  // an element of an array, `c[3]`, as VerA 0.23 names it: cZ5b3Z5d
    }
    info_.push_back(
        std::format("%core.parameter {{ {}, {}, i32 {} }}", number(about[i].lo), number(about[i].hi), about[i].flags));
  }
  for (const HAlias& a : in.hir ? in.hir->aliases : std::vector<HAlias>()) {
    if (a.param < n) names.push_back(entry(strings.str(a.name), a.param));
    if (a.param == kNone32 && a.system.valid() && strings.str(a.system) == "$mfactor")
      fields.push_back(entry(strings.str(a.name), 0));
  }
  const auto [givenAt, temperatureAt, simparamAt] = CoreCard(n);
  const uint32_t cacheAt = simparamAt + static_cast<uint32_t>(asked.size());
  words.resize(cacheAt, 0.0);
  facts.words = static_cast<uint32_t>(words.size());
  facts.given = givenAt, facts.temperature = temperatureAt, facts.simparams = simparamAt,
  facts.fields = 1 + readsTime + readsStatic + static_cast<uint32_t>(m.core.fields.size());
  words[temperatureAt] = 300.15;
  // What the simulator says: by the name, into the word that $simparam reads, the parameter that a default reads, or both.
  // The index: the word, and in the upper half the parameter's number plus 1.
  std::map<std::string, uint32_t> told{{"$temperature", temperatureAt}};
  for (uint32_t k = 0; k < asked.size(); ++k) {
    words[simparamAt + k] = simparamStandard(asked[k]);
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
  set("temperature", temperatureAt), set("simparams", simparamAt), set("words", words.size());
  // Between the card and what `prepare` writes a word is the simulator's, as before a kernel's table.
  set("cache", cacheAt + 1), set("preparedWords", cacheAt + 1 + lanes.cache);
  set("cacheRoom", std::max(lanes.cache, 1u)), set("cacheNumbers", lanes.cache);
  // The fields behind the multiplier: a column each, and where an evaluation has them.
  facts.fieldNames = {"mfactor"}, facts.fieldValues = {1.0};
  std::vector<std::string> titles{text("mfactor")};
  auto field = [&](std::string_view called, uint32_t place, double standard) {
    const size_t column = facts.fieldNames.size();
    fields.push_back(entry(called, static_cast<uint32_t>(column)));
    titles.push_back(text(called)), facts.fieldNames.emplace_back(called), facts.fieldValues.push_back(standard);
    for (const bool four : {false, true})
      values[four ? "fourFieldSteps" : "fieldSteps"] += std::format(
          "  %field.column.at{0} = getelementptr ptr, ptr %m.column.at, i32 {0}\n  %field.column{0} = load ptr, ptr "
          "%field.column.at{0}\n"
          "  %field.value.at{0} = getelementptr double, ptr %field.column{0}, i64 %e\n  %field.value{0} = load {2}, "
          "ptr %field.value.at{0}, align 8\n"
          "  %field.at{0} = getelementptr {2}, ptr %fields, i32 {1}\n  store {2} %field.value{0}, ptr "
          "%field.at{0}, align {3}\n",
          column, place, kKind[four], four ? 32 : 8);
  };
  values["fieldSteps"], values["fourFieldSteps"];
  if (readsTime) field("$abstime", kCoreTime, 0.0);
  if (readsStatic) field(kStaticField, kCoreStatic, 1.0);
  for (uint32_t k = 0; k < m.core.fields.size(); ++k) {
    fieldColumn.push_back(static_cast<uint32_t>(facts.fieldNames.size()));
    field(m.core.fields[k].name, kCoreFields + k, m.core.fields[k].standard);
  }
  table("fieldValues", numbers("double", facts.fieldValues));
  table("fieldNames", arrayOf("ptr", titles));
  static_assert(kCoreTime == 1 && kCoreStatic == 2 && kCoreFields == 3);
  std::vector<double> atRest{1.0, 0.0, 1.0};
  for (const AmirModule::Core::Field& f : m.core.fields) atRest.push_back(f.standard);
  table("fieldsAtRest", numbers("double", atRest));
  set("fieldRoom", atRest.size());
  values["fieldsRest"] = "double 0.0, double 0.0, double 1.0";  // (the multiplier is written behind it)
  for (const AmirModule::Core::Field& f : m.core.fields) values["fieldsRest"] += ", " + number(f.standard);
  set("names", names.size()), set("fieldNames", fields.size()), set("fields", facts.fields);
  set("simulator", simulator.size());
  table("defaults", numbers("double", words));
  table("names", sorted(names));
  table("fields", sorted(fields));
  table("simulator", sorted(simulator));
  table("about", arrayOf("%core.parameter", info_));
  table("givenRead", numbers("i8", reads));
  std::ranges::fill(reads, uint8_t(lanes.noise && !lanes.noiseGiven ? 255 : 0));  // (none: by a computed number)
  if (lanes.noiseGiven)
    for (uint32_t k : *lanes.noiseGiven) reads[k] = 255;
  table("givenNoise", numbers("i8", reads));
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
  facts.seeds = limited.seeds, facts.limits = !limited.steps.empty(), facts.limitPlan = limited.plan;
}

// The states that a step is bounded by, as SPICE bounds it by each of the gate's three charges and not by their sum at a node: a
// model that adds up Meyer's charges from point to point keeps them, and gives each to a `ddt` of its own, alone or beside other
// terms. None unless there are three.
static std::array<uint32_t, 3> boundingStates(const AmirModule& m, const std::vector<uint32_t>& cellOf) {
  const std::vector<ir::Inst>& insts = m.body.insts;
  std::map<uint32_t, uint32_t> stateOf;  // per value that a point leaves in a state, the state
  for (const ir::Inst& in : insts)
    if (static_cast<AOp>(in.op) == AOp::Store && in.b == kNone32)
      if (const auto at = std::ranges::find(cellOf, m.memory[in.a].first); at != cellOf.end())
        stateOf[in.c] = static_cast<uint32_t>(at - cellOf.begin());
  std::vector<uint32_t> found;
  for (const ir::Inst& ddt : insts) {
    if (static_cast<AOp>(ddt.op) != AOp::Ddt) continue;
    std::vector<uint32_t> terms{ddt.a};
    for (size_t k = 0; k < terms.size() && k < 64; ++k) {
      const uint32_t term = terms[k];  // (the list grows)
      if (const auto at = stateOf.find(term); at != stateOf.end())
        found.push_back(at->second);
      else if (const ir::Inst& in = insts[term]; static_cast<AOp>(in.op) == AOp::Add)
        terms.push_back(in.a), terms.push_back(in.b);
    }
  }
  if (found.size() != 3) return {kNone32, kNone32, kNone32};
  return {found[0], found[1], found[2]};
}

// vams_core_layout.rejects: whether the model can call `$discontinuity(-1)` (LRM 9.17.1), whatever the card decides.
static bool rejects(const AmirModule& m) {
  return std::ranges::any_of(m.body.insts, [&](const ir::Inst& in) {
    if (static_cast<AOp>(in.op) != AOp::SysTask || static_cast<SysTask>(in.a) != SysTask::Discontinuity) return false;
    const std::vector<uint32_t> cells = argCellsOf(m, in);
    if (cells.empty() || m.body.insts[cells[0]].a == kNone32) return false;
    const ir::Inst& degree = m.body.insts[m.body.insts[cells[0]].a];
    return static_cast<AOp>(degree.op) != AOp::Const || m.consts[degree.a] <= -0.5;  // (a real one is rounded)
  });
}

// vams_core_layout.copies, the other way round: whether the model goes by how many devices stand side by side, in anything but the output
// variables and the texts. Then that many are not one with that multiplier.
static bool readsMultiplier(const AmirModule& m) {
  const std::vector<ir::Inst>& insts = m.body.insts;
  auto reads = [](const ir::Inst& in) {
    return (static_cast<AOp>(in.op) == AOp::CallN || static_cast<AOp>(in.op) == AOp::SysQuery) &&
           static_cast<Builtin>(in.a) == Builtin::Mfactor && in.b == kNone32;
  };
  if (std::ranges::none_of(insts, reads)) return false;
  // All that has an effect, and with it what it reads; the branches are kept anyway. Not a variable that nothing of that loads.
  const std::vector<uint8_t> written = storedFirst(m);
  std::vector<uint8_t> kept(insts.size(), 0);
  for (uint32_t i = 0; i < insts.size(); ++i) {
    const ir::Inst& in = insts[i];
    const AOp op = static_cast<AOp>(in.op);
    if (op == AOp::Load || op == AOp::Store)
      kept[i] = in.b != kNone32 || m.core.asked(in.a) || (m.memory[in.a].retained && !written[in.a]);
    else
      kept[i] = !(kAmirOps[in.op].flags & ir::Pure) && !reads(in) && !onlyPrints(in);
  }
  const std::optional<AmirModule> does = onlyWith(m, std::vector<uint8_t>(insts.size(), 0), kept);
  return !does || std::ranges::any_of(does->body.insts, reads);
}

// The name of an unknown: its net's, or of the flow that it is.
std::string CoreModel::unknownName(uint32_t node) const {
  auto netName = [&](uint32_t net) {
    return std::string(strings.str(m.nets[net]));
  };
  const uint32_t nets = lanes.table.nets;
  if (node < nets) return node < m.nets.size() ? netName(node) : "";
  if (node - nets >= m.flows.size()) return std::format("ddt{}", node - nets - m.flows.size());
  const AmirModule::FlowBranch& f = m.flows[node - nets];
  if (f.port) return "flow(<" + netName(f.pos) + ">)";
  return std::format("flow({}{})", f.pos == kNone32 ? "0" : netName(f.pos),
                     f.neg == kNone32 ? "" : "," + netName(f.neg));
}

void CoreModel::layout() {
  const NodeTable& t = lanes.table;
  // A variable that every evaluation writes before it reads it carries nothing from one point to the next.
  std::vector<double> cells(t.state, 0.0), state;
  std::vector<uint32_t> cellOf;
  size_t jumped = VAMS_CORE_NO_STATE;
  const std::vector<uint8_t> written = storedFirst(m);
  CoreAcross& across = facts.across;
  across.stateOf.assign(cells.size(), kNone32), across.fieldOf = across.stateOf;
  for (uint32_t k = 0; k < m.memory.size(); ++k) {
    const AmirModule::MemoryVar& v = m.memory[k];
    const bool told = k == m.core.jumped || std::ranges::contains(m.core.told, k);  // (somebody outside reads it)
    for (uint32_t j = 0; j < v.count && v.first + j < cells.size(); ++j) {
      if (j < v.init.size()) cells[v.first + j] = v.init[j];
      if (v.retained && (!written[k] || told)) {
        if (k == m.core.jumped) jumped = state.size();
        if (k == m.core.noValue) across.noValue = static_cast<uint32_t>(state.size());
        if (std::ranges::contains(m.core.carried, k)) across.carried.push_back(static_cast<uint32_t>(state.size()));
        if (std::ranges::contains(m.core.kept, v.first + j)) across.kept.push_back(static_cast<uint32_t>(state.size()));
        across.stateOf[v.first + j] = static_cast<uint32_t>(state.size());
        cellOf.push_back(v.first + j), state.push_back(cells[v.first + j]);
      }
    }
  }
  for (const auto& [cell, place] : m.core.given) across.fieldOf[cell] = fieldColumn[place - kCoreFields];
  facts.cellOf = cellOf, facts.state = state, facts.bounding = boundingStates(m, cellOf);
  set("state", state.size()), set("cells", cells.size());
  table("cells", numbers("double", cells));
  table("cellOf", numbers("i32", cellOf));
  table("state", numbers("double", state));
  const bool linear = lanes.straight && state.empty();
  facts.copies = !readsMultiplier(m), facts.remembers = remembers(m, state.size());
  auto v = [&](const char* key) -> const std::string& {
    return values.at(key);
  };
  if (lanes.returnNet != kNone32) facts.returnRow = unknown(lanes.returnNet);
  std::string counts;
  for (const std::string& c :
       {v("unknowns"), v("terminals"), v("rows"), v("sites"), v("fields"), v("generators"), v("omitted"),
        std::string(limited.steps.empty() ? "0" : "1"), std::string(facts.copies ? "1" : "0"),
        std::string(linear ? "1" : "0"), std::string("255"), std::to_string(facts.returnRow)})
    counts += (counts.empty() ? "i8 " : ", i8 ") + c;
  std::vector<std::string> unknownNames, watches, delays;
  std::vector<uint32_t> watchCells;
  for (uint32_t node : nodeOf)
    facts.unknownNames.push_back(unknownName(node)), unknownNames.push_back(text(facts.unknownNames.back()));
  table("unknownNames", arrayOf("ptr", unknownNames));
  auto watchOf = [&](uint8_t kind, size_t site) {
    return std::ranges::find_if(m.core.watches, [&](const auto& w) { return w.kind == kind && w.site == site; }) -
           m.core.watches.begin();
  };
  for (const AmirModule::Core::Watch& w : m.core.watches)
    watches.push_back(std::format("[2 x i8] [i8 {}, i8 {}]", w.kind, w.site)),
        watchCells.push_back(m.memory[w.memory].first);
  for (size_t k = 0; k < m.core.delays.size(); ++k) {
    const AmirModule::Core::Delay& d = m.core.delays[k];
    delays.push_back(std::format("[5 x i8] [i8 {}, i8 {}, i8 {}, i8 {}, i8 {}]",
                                 d.net == kNone32 ? 255 : unknown(d.net), fieldColumn[d.then - kCoreFields],
                                 fieldColumn[d.share - kCoreFields], watchOf(kCoreDelayed, k), watchOf(kCoreDelay, k)));
  }
  set("watchCount", watches.size());
  // (nobody reads an empty list)
  if (!watches.empty()) table("watches", arrayOf("[2 x i8]", watches)), table("watchCells", numbers("i32", watchCells));
  if (!delays.empty()) table("delays", arrayOf("[5 x i8]", delays));
  tables += std::format(
      "@{}layout = constant %core.layout {{ i32 {}, i32 208, i32 72, {}, [12 x i8] [{}], i64 0, [4 x i64] "
      "zeroinitializer, "
      "i64 {}, i64 {}, i32 {}, i32 {}, {}, i8 {}, i32 {}, i32 {}, i32 {}, ptr @core.outputs, "
      "ptr @core.stamps, ptr @core.generators, ptr {}, ptr @core.fieldValues, ptr @core.fieldNames, ptr "
      "@core.state, ptr @core.unknownNames, ptr {}, ptr {}, i32 {}, i8 {}, i8 {}, i8 {}, i8 {} }}\n",
      v("symbol"), version, text(name), counts, v("flows"), v("seeds"), v("words"), state.size(),
      boundingText(facts.bounding), facts.remembers, v("outputs"), v("stamps"), v("preparedWords"), v("omittedAt"),
      watches.empty() ? "@core.unknownNames" : "@core.watches", delays.empty() ? "@core.unknownNames" : "@core.delays",
      static_cast<uint32_t>(jumped), watches.size(), delays.size(), m.core.sampled ? 1 : 0, rejects(m) ? 1 : 0);
}

// What a statement prints, as one format for its numbers: the strings are constants (gpuGaps) and stand in it.
CoreModel::Message CoreModel::messageOf(const ir::Inst& in) const {
  const SysTask task = static_cast<SysTask>(in.a);
  const uint32_t what = runtimeTask(task).what;
  const char radix = static_cast<char>(what >> 8 & 0xff);
  const SysTaskKind kind = info(task).kind;
  const uint32_t behind = kind == SysTaskKind::Severity  ? uint32_t(VAMS_CORE_INFO)
                          : kind == SysTaskKind::Control ? uint32_t(VAMS_CORE_FINISH_TEXT)
                                                         : 0u;
  Message out{{}, {}, (what & 0xff) + behind};
  const std::vector<uint32_t> cells = argCellsOf(m, in);
  auto classOf = [&](uint32_t cell) {
    const uint32_t c = m.body.insts[cell].c;
    return c == kNone32 ? 0 : c;
  };
  auto plain = [&](std::string_view s) {
    for (const char ch : s) out.format += ch == '%' ? "%%" : std::string(1, ch);
  };
  auto put = [&](uint32_t cell, std::string_view spec) {
    const ir::Inst& a = m.body.insts[cell];
    const bool none = a.a == kNone32 || (classOf(cell) & argclass::kNull) != 0;
    if (none || a.type == Type::String) {
      const std::string words = none ? std::string() : constantText(m, cell).value_or("");
      const FormatArg arg = none ? FormatArg::null() : FormatArg::string(words);
      std::string made;
      spec.empty() ? formatDisplay({&arg, 1}, {}, made) : formatString(spec, {&arg, 1}, {}, made);
      return plain(made);
    }
    std::string how = !spec.empty()          ? std::string(spec)
                      : a.type == Type::Real ? "%g"
                                             : std::string("%") + (radix ? radix : 'd');
    uint32_t bits = 0;
    if (a.type != Type::Real) {
      bits = argclass::bitsOf(classOf(cell));
      const bool isSigned = bits == 0 || (classOf(cell) & argclass::kSigned) != 0;
      if (bits == 0) bits = a.type == Type::Long ? 64 : 32;
      // The field that the type of an integer asks for where the source names none (1364 17.1.1.3).
      if (const FormatSpec s = readSpec(how, 0); !s.hasWidth && !s.zero) {
        const uint32_t each = s.conversion == 'b'                          ? 1
                              : s.conversion == 'o'                        ? 3
                              : s.conversion == 'h' || s.conversion == 'x' ? 4
                                                                           : 0;
        if (each != 0)
          how = std::format("%0{}{}", (bits + each - 1) / each, how.back());
        else if (s.conversion == 'd' && s.plain())
          how = std::format("%{}d", decimalFieldWidth(bits, isSigned));
      }
    }
    out.format += how;
    out.kinds.push_back(std::format("i8 {}", bits | (classOf(cell) & argclass::kTime ? uint32_t(VAMS_CORE_TIME) : 0u)));
  };
  for (size_t k = task == SysTask::Fatal ? 1 : 0; k < cells.size();) {
    const uint32_t cell = cells[k++];
    if (!(classOf(cell) & argclass::kLiteral)) {
      put(cell, {});
      continue;
    }
    const std::string format = constantText(m, cell).value_or("");
    size_t at = 0;
    for (const FormatSpec& s : parseFormat(format)) {
      const std::string_view spec = std::string_view(format).substr(s.begin, s.end - s.begin);
      out.format.append(format, at, s.begin - at), at = s.end;
      if (s.conversion == 0)
        plain(spec);
      else if (s.conversion == '%')
        out.format += "%%";
      else if (s.conversion == 'm' || s.conversion == 'l')
        out.format += spec;  // (the simulator has the names)
      else if (k < cells.size())
        put(cells[k++], spec);
    }
    out.format.append(format, at);
  }
  return out;
}

// --values: `names` and `values`.
std::string CoreModel::valuesText() {
  std::vector<std::string> names, cells, adds;
  for (const AmirModule::OutputVar& o : m.outputs) {
    const AmirModule::MemoryVar& v = m.memory[o.memory];
    if (v.count != 1 || v.type == Type::String || !o.units.valid()) continue;
    const std::string_view units = strings.str(o.units);
    names.push_back(text(strings.str(o.name))), cells.push_back(std::format("i32 {}", v.first));
    // Devices side by side add up their currents, charges, powers and the slopes of them.
    constexpr std::string_view kAddsUp[] = {"A", "S", "A/V", "mho", "C", "coul", "F", "W"};
    adds.push_back(std::format("i8 {}", std::ranges::contains(kAddsUp, units) ? 1 : 0));
  }
  set("valueCount", names.size());
  table("valueCells", arrayOf("i32", cells)), table("valueAdds", arrayOf("i8", adds)),
      table("valueNames", arrayOf("ptr", names));
  return tables + filled(kCoreValues) +
         std::format("\n@{}names = constant {{ i32, ptr }} {{ i32 {}, ptr @core.valueNames }}\n", values.at("symbol"),
                     names.size());
}

// --messages: `messages` and `say`.
std::string CoreModel::messagesText() {
  std::vector<std::string> messages;
  for (const uint32_t i : lanes.messages) {
    const Message said = messageOf(m.body.insts[i]);
    table(std::format("kinds{}", messages.size()), arrayOf("i8", said.kinds));
    messages.push_back(std::format("%core.message {{ {}, ptr @core.kinds{}, i8 {}, i8 {}, i8 {} }}", text(said.format),
                                   messages.size(), said.task, said.kinds.size(),
                                   (m.body.insts[i].flags & ir::kFirstPointTask ? VAMS_CORE_ONCE : 0) |
                                       (m.body.insts[i].flags & ir::kInitialTask ? VAMS_CORE_INITIAL : 0)));
  }
  table("messages", arrayOf("%core.message", messages));
  return "%core.message = type { ptr, ptr, i8, i8, i8 }\n" + tables + filled(kCoreSay) +
         std::format("\n@{}messages = constant {{ i32, ptr }} {{ i32 {}, ptr @core.messages }}\n", values.at("symbol"),
                     messages.size());
}

// Of the device in `text` only what an object beside it calls: nothing else can be seen from outside.
std::string CoreModel::hidden(const std::string& text_) const {
  std::string out;
  for (size_t at = 0; at < text_.size();) {
    const size_t end = std::min(text_.find('\n', at), text_.size() - 1) + 1;
    std::string line = text_.substr(at, end - at);
    if (line.contains("@" + values.at("symbol")))
      for (const std::string_view seen : {"define ", " = constant "})
        if (const size_t k = line.find(seen); k != std::string::npos && (k == 0 || seen[0] == ' '))
          line.insert(k + seen.size() - (seen[0] == ' ' ? 9 : 0), "internal ");
    if (!line.starts_with("declare void @core.say(")) out += line;  // (kCoreSay has it)
    at = end;
  }
  return out;
}

std::expected<CoreText, std::string> CoreModel::make() {
  if (auto ok = kernels(); !ok) return std::unexpected(ok.error());
  if (lanes.table.size() > kMost || m.params.size() + lanes.cache > 60000)
    return std::unexpected("it has more than 63 unknowns, or a card of more than 60,000 numbers");
  if (!lanes.table.ac.empty() || !lanes.table.dyn.empty())
    return std::unexpected("it has a source or a delay of small signals");
  values["symbol"] = std::format("vera_v{}_{}__", version, name);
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
  values["flags"] = rejects(m) ? std::format(
                                     "  %vetoes = and i32 %status, {}\n  %does.veto = icmp ne i32 %vetoes, 0\n"
                                     "  %again = select i1 %does.veto, i32 {}, i32 0\n"
                                     "  %stops = or i32 %fatal, %finish\n  %flags = or i32 %stops, %again",
                                     VAMS_STATUS_VETO, VAMS_CORE_LIMITED)
                               : "  %flags = or i32 %fatal, %finish";
  set("failed", kFailed), set("ended", VAMS_STATUS_FINISH | VAMS_STATUS_STOP);
  set("refusing", VAMS_STATUS_FATAL | VAMS_STATUS_INDEX | VAMS_STATUS_RUNAWAY | VAMS_STATUS_ERROR);
  set("flagLow", VAMS_PARAM_LO_INCLUSIVE), set("flagHigh", VAMS_PARAM_HI_INCLUSIVE), set("flagRange", VAMS_PARAM_RANGE);
  set("flagShape", VAMS_PARAM_SHAPE), set("flagInteger", VAMS_PARAM_INTEGER);
  // The optional kernels are called where they are; the entries call one name.
  values["paramSetup"] = paramSetup ? "call i32 @model_param_setup(ptr %in, ptr %texts, ptr %given, ptr %card, ptr "
                                      "%textsOut, ptr %refused)"
                                    : "add i32 0, 0";
  values["hasParamSetup"] = paramSetup ? "true" : "false";
  set("checkNodes", lanes.checkNodes), set("checkRoom", std::max(lanes.checkNodes + lanes.checkEntries, 1u));
  size_t length = 0;
  const char* check = lanes.check ? LLVMGetValueName2(lanes.check, &length) : "";
  values["check"] = lanes.check ? std::format("call i32 @{}(ptr %x, ptr %card, ptr null, double %T, double 0.0, ptr %out, ptr "
                                              "%conductance, ptr @core.cells, ptr %next, ptr %env, i64 0, i64 1, i64 0)",
                                              std::string_view(check, length))
                                : "add i32 0, 0";
  values["noise"] =
      lanes.noise ? "call i32 @model_noise_lane(ptr %x, ptr %card, ptr null, double %T, double %time, ptr %out, ptr "
                    "%conductance, ptr %state, ptr %next, ptr %env, i64 0, i64 1, i64 0)"
                  : "add i32 0, 0";
  auto part = [&](LLVMValueRef fn, const char* called, const char* state) {
    return fn ? std::format(
                    "call i32 @{}(ptr {}, ptr %card, ptr %cache, double %part.T, double %part.time, ptr %out, ptr "
                    "%part.conductance, ptr {}, ptr %next, ptr %env, i64 0, i64 1, i64 0) alwaysinline",
                    called, called[6] == 'l' ? "%nodes" : "%x", state)
              : std::format(
                    "call i32 @core.evaluate(ptr {}, ptr {}, ptr %fields, ptr %card, ptr %cache, ptr %out, ptr %next, "
                    "ptr "
                    "%env, i1 false)",
                    called[6] == 'l' ? "%nodes" : "%x", state);
  };
  values["evaluateLimits"] = part(lanes.limits, "model_limits_lane", "%state");
  values["evaluateSeed"] = part(lanes.limits, "model_limits_lane", "@core.cells");
  values["evaluateValues"] = part(lanes.values, "model_values_lane", "%state");
  values["evaluateSay"] = part(lanes.say, "model_say_lane", "%state");
  for (const auto& [key, at] :
       {std::pair{"sayRecords", 0}, {"sayRoom", 8}, {"sayAt", 16}, {"sayBase", 24}, {"sayElement", 32}, {"sayEnv", 40}})
    set(key, sizeof(vams_lane_env) + static_cast<size_t>(at));
  values["evaluateStates"] = part(lanes.states, "model_states_lane", "%state");
  values["evaluateWatch"] = part(lanes.watch, "model_watch_lane", "%state");
  values["evaluateKnots"] = part(lanes.knots, "model_knots_lane", "@core.cells");
  values["setup"] =
      lanes.setup ? "call void @model_setup_lane(ptr %card, double %T, ptr %cache, ptr null, i64 0, i64 1)" : "";

  const bool fours = lanes.four != nullptr;
  auto four = [&](const char* called) {
    return std::format(
        "call i32 @{}(ptr %x, ptr %card, ptr %cache, double %T, ptr %out, ptr %charge, ptr %conductance, ptr "
        "%capacitance, "
        "ptr %state, ptr %next, ptr %fields, ptr %statuses, ptr null)",
        called);
  };
  const bool limitsInFours = lanes.fourLimits && !limited.steps.empty();
  if (limitsInFours) {
    mathFunction(x, "log", 4);
    std::string steps = values.at("limitSteps");
    for (size_t at = 0; (at = steps.find("@core.", at)) != std::string::npos; at += 10) steps.insert(at + 6, "four.");
    values["fourLimitSteps"] = steps;
    set("limitArguments", 5 * uint64_t(limited.sites)), set("fourArgumentsBytes", 160 * uint64_t(limited.sites));
    set("fourPointsBytes", 32 * (uint64_t(nodeOf.size()) + 1));
    for (const char* v : {"2", "3", "4", "0.5", "3.5", "-0.5", "-1"})
      values[std::string("four") + v] = ofFour(std::stod(v));
  }
  values["four1"] = ofFour(1.0);
  set("fourNodesBytes", 32 * uint64_t(lanes.table.size()));
  if (fours) {
    values["evaluateFour"] = four("model_four"),
    values["evaluateFourStatic"] = four(lanes.fourResist ? "model_four_resist" : "model_four");
    values["fourNaN"] = ofFour(std::numeric_limits<double>::quiet_NaN());
    set("fourInputs", nodeOf.size() + facts.fields + facts.state.size());
  }
  for (LLVMValueRef f = LLVMGetFirstFunction(x.mod); f; f = LLVMGetNextFunction(f))
    if (LLVMGetFirstBasicBlock(f)) LLVMSetLinkage(f, LLVMInternalLinkage);
  if (std::string error = invalidity(x.mod, "the LLVM IR of a kernel"); !error.empty()) return std::unexpected(error);
  // The outputs of an element that share columns, one after the other: without a loop where they are few, for its end is a branch that is
  // missed at every element.
  constexpr size_t kFewOutputs = 48;
  values["sharedLoop"] = std::stoull(values.at("outputs")) <= kFewOutputs ? ", !llvm.loop !900000" : "";
  std::string out = std::format("; model {}, made by vera --emit=core, interface version {}\n", name, version);
  out += portableIr(textOf(x.mod)) + std::string(kCoreTypes);
  for (const auto& [intrinsic, declaration] : kCoreIntrinsics)
    if (!LLVMGetNamedFunction(x.mod, intrinsic.data())) out += declaration;
  if (limitsInFours && !LLVMGetNamedFunction(x.mod, "llvm.fabs.v4f64"))
    out += "declare <4 x double> @llvm.fabs.v4f64(<4 x double>)\n";
  out += tables + filled(kCoreEntries) + filled(fours ? kCoreFour : kCoreOne) +
         filled(lanes.fourStates && !facts.state.empty() ? kCoreAcceptFour : kCoreAcceptOne) +
         filled(limited.steps.empty() ? kCoreNoLimits : kCoreLimitEntries) +
         (m.core.watches.empty() ? std::string() : filled(kCoreWatch)) +
         (m.core.tables.empty() ? std::string() : filled(kCoreKnots));
  if (!limited.steps.empty()) out += filled(limitsInFours ? kCoreLimitFour : kCoreLimitOne);
  // The values of a device are made of the same files with other macros, and read its card and its state: a symbol of both holds them
  // together.
  const uint64_t card =
      fnv1a(std::format("{} {} {}", values.at("words"), values.at("state"), values.at("nodes")), x.opt.coreSource);
  values["cardSymbol"] = std::format("{}card_{:016x}", values.at("symbol"), card);
  out += "\n!900000 = distinct !{!900000, !900001}\n!900001 = !{!\"llvm.loop.unroll.full\"}\n";
  if (x.opt.coreValues || x.opt.coreMessages) {
    tables.clear();  // (they stand in `out`)
    return CoreText{hidden(out) + (x.opt.coreValues ? valuesText() : messagesText()), {}};
  }
  out += std::format("\n@{} = constant i8 0\n", values.at("cardSymbol"));
  // The kernels of the model refer to a symbol that tells this source and this compiler from all others.
  facts.made = std::format("{}made_{:016x}", values.at("symbol"), fnv1a(out));
  out += std::format("\n@{} = constant i8 0\n", facts.made);
  if (std::string error = mistakeInIr(out); !error.empty()) return std::unexpected(error);
  facts.nodeOf = nodeOf;
  return CoreText{std::move(out), std::move(limited.dropped), facts.across};
}

}  // namespace

std::vector<GpuGap> coreGaps(const ModelInput& in, const CodegenOptions& options, const StringInterner& strings) {
  std::vector<GpuGap> gaps = gpuGaps(*in.analog, options, strings);
  auto add = [&](std::string what, uint32_t origin) {
    if (!std::ranges::contains(gaps, what, &GpuGap::what)) gaps.push_back({std::move(what), origin});
  };
  if (in.hir)
    for (const HParam& p : in.hir->params)
      if (p.type == Type::String)
        add("the parameter `" + std::string(strings.str(p.name)) + "`, which is neither real nor a 32-bit integer",
            p.node.v);
  // Their numbers are bytes of the layout, and 255 is none of them.
  if (const AmirModule::Core& c = in.analog->core; c.watches.size() > 255 || c.fields.size() > 250)
    add("more than 255 events, delays and the like", 0);
  const ir::Body& body = in.analog->body;
  for (size_t i = 0; i < body.insts.size(); ++i) {
    const AOp op = static_cast<AOp>(body.insts[i].op);
    const uint32_t origin = i < body.origin.size() ? body.origin[i] : 0;
    if (op == AOp::SysTask && static_cast<SysTask>(body.insts[i].a) == SysTask::BoundStep) add("`$bound_step`", origin);
    if (op != AOp::CallN && op != AOp::CallOp && op != AOp::SysQuery) continue;
    switch (const Builtin b = static_cast<Builtin>(body.insts[i].a)) {
      case Builtin::AcStim:
      case Builtin::FinalStep: add("`" + std::string(info(b).spelling) + "`", origin); break;
      case Builtin::Simparam:  // (nothing says which iterate this is)
        if (const std::vector<uint32_t> cells = argCellsOf(*in.analog, body.insts[i]);
            !cells.empty() && constantText(*in.analog, cells[0]) == "iteration")
          add("`$simparam(\"iteration\")`", origin);
        break;
      default: break;
    }
  }
  return gaps;
}

be::CoreMachine::CoreMachine(const CodegenOptions& o, const TargetInfo& host) : options(o), target(host) {
  initLlvm();
  options.emit = EmitKind::StaticLib;  // nothing hidden by Unit::exported
  options.vectorMath = true;
  target.vectorWidth = 1;
  target.gpu = target.fma = true;
  target.avx2 = target.avx512 = false;
}

std::expected<CoreText, std::string> compileCore(const ModelInput& in, const StringInterner& strings,
                                                 const CodegenOptions& options, const TargetInfo& host,
                                                 const std::string& name) {
  return be::makeCore(in, strings, options, host, name, nullptr);
}

std::expected<CoreText, std::string> be::makeCore(const ModelInput& in, const StringInterner& strings,
                                                  const CodegenOptions& o, const TargetInfo& host, const std::string& name,
                                                  CoreFacts* facts) {
  CoreUnit x(o, host);
  const uint32_t nets = static_cast<uint32_t>(in.analog->nets.size());
  x.terminals =
      o.testbenchDevice ? nets : portCount(in.hir, nets);  // (a testbench knows the source's unknowns: no net merges)
  const std::unique_ptr<AmirModule> active = withoutIdleState(*in.analog);
  const AmirModule& module = active ? *active : *in.analog;
  const std::unique_ptr<AmirModule> charged = o.testbenchDevice ? nullptr : withChargePaths(module);
  CoreModel model(x, in, charged ? *charged : module, strings, name);
  auto text = model.make();
  if (facts) *facts = std::move(model.facts);
  return text;
}

// What LLVM calls where a text clears or copies more than a few hundred bytes, for a library that has no C library beside it.
// 128 bytes at a time, the last of them up to the end, over those before.
static constexpr std::string_view kCoreMemory = R"(
define hidden ptr @memset(ptr returned %to, i32 %byte, i64 %n) nounwind {
  %b = trunc i32 %byte to i8
  %one = insertelement <128 x i8> poison, i8 %b, i64 0
  %all = shufflevector <128 x i8> %one, <128 x i8> poison, <128 x i32> zeroinitializer
  %long = icmp uge i64 %n, 128
  %last = add i64 %n, -128
  br i1 %long, label %blocks, label %rest
blocks:
  %k = phi i64 [ 0, %0 ], [ %k.next, %blocks ]
  %p = getelementptr i8, ptr %to, i64 %k
  store <128 x i8> %all, ptr %p, align 1
  %k.next = add i64 %k, 128
  %more = icmp ult i64 %k.next, %last
  br i1 %more, label %blocks, label %end
end:
  %q = getelementptr i8, ptr %to, i64 %last
  store <128 x i8> %all, ptr %q, align 1
  ret ptr %to
rest:
  %j = phi i64 [ 0, %0 ], [ %j.next, %byte.at ]
  %done = icmp eq i64 %j, %n
  br i1 %done, label %out, label %byte.at
byte.at:
  %r = getelementptr i8, ptr %to, i64 %j
  store i8 %b, ptr %r, align 1
  %j.next = add i64 %j, 1
  br label %rest
out:
  ret ptr %to
}
define hidden ptr @memcpy(ptr returned noalias %to, ptr noalias %from, i64 %n) nounwind {
  %long = icmp uge i64 %n, 128
  %last = add i64 %n, -128
  br i1 %long, label %blocks, label %rest
blocks:
  %k = phi i64 [ 0, %0 ], [ %k.next, %blocks ]
  %s = getelementptr i8, ptr %from, i64 %k
  %p = getelementptr i8, ptr %to, i64 %k
  %v = load <128 x i8>, ptr %s, align 1
  store <128 x i8> %v, ptr %p, align 1
  %k.next = add i64 %k, 128
  %more = icmp ult i64 %k.next, %last
  br i1 %more, label %blocks, label %end
end:
  %t = getelementptr i8, ptr %from, i64 %last
  %q = getelementptr i8, ptr %to, i64 %last
  %w = load <128 x i8>, ptr %t, align 1
  store <128 x i8> %w, ptr %q, align 1
  ret ptr %to
rest:
  %j = phi i64 [ 0, %0 ], [ %j.next, %byte.at ]
  %done = icmp eq i64 %j, %n
  br i1 %done, label %out, label %byte.at
byte.at:
  %u = getelementptr i8, ptr %from, i64 %j
  %r = getelementptr i8, ptr %to, i64 %j
  %c = load i8, ptr %u, align 1
  store i8 %c, ptr %r, align 1
  %j.next = add i64 %j, 1
  br label %rest
out:
  ret ptr %to
}
)";

std::expected<std::string, std::string> coreLibrary(std::vector<std::string> objects, const TargetInfo& target) {
  std::string error;
  objects.push_back(coreObject(std::string(kCoreMemory), target, 2, error));
  if (!error.empty()) return std::unexpected(error);
  auto library = linkWithLld(objects, {"-shared", "--no-undefined", "-Bsymbolic", "--build-id=none"});
  if (library) return library;
  std::string missing;  // what LLVM calls by name, having no instruction for it
  constexpr std::string_view kUndefined = "undefined symbol: ";
  const std::string& said = library.error();
  for (size_t at = 0; (at = said.find(kUndefined, at)) != std::string::npos;) {
    const size_t name = at += kUndefined.size();
    missing += (missing.empty() ? "`" : ", `") + said.substr(name, said.find_first_of(" \n", name) - name) + "`";
  }
  if (missing.empty()) return library;
  return std::unexpected(
      std::format("the processor `{}`{} has no instruction for {}, and the library calls no other: "
                  "--target-cpu names one that has (`x86-64-v3`, say, in LLVM's spelling)",
                  target.cpu, target.features.empty() ? "" : " with " + target.features, missing));
}

std::string coreObject(const std::string& text, const TargetInfo& target, int optLevel, std::string& error) {
  initLlvm();
  LLVMContextRef context = LLVMContextCreate();
  LLVMModuleRef mod = nullptr;
  char* message = nullptr;
  std::string object;
  if (LLVMParseIRInContext(context, LLVMCreateMemoryBufferWithMemoryRangeCopy(text.data(), text.size(), "core"), &mod,
                           &message)) {
    error = takeMessage(message);
  } else {
    // Of a loop LLVM makes no call of the C library but memset (kCoreMemory): there may be none. Without memcpy it makes no memmove
    // either. Not "no-builtins": a loop that clears a few numbers, which memset is the name of in LLVM, would stay a loop.
    for (LLVMValueRef f = LLVMGetFirstFunction(mod); f; f = LLVMGetNextFunction(f))
      for (const std::string_view none : {"memcpy", "memmove", "memcmp", "bcmp", "strlen", "wcslen"}) {
        const std::string key = std::format("no-builtin-{}", none);
        LLVMAddAttributeAtIndex(
            f, LLVMAttributeFunctionIndex,
            LLVMCreateStringAttribute(context, key.data(), static_cast<unsigned>(key.size()), "", 0));
      }
    LLVMSetTarget(mod, target.triple.c_str());
    object = compileModuleObject(mod, target, optLevel, error);
  }
  if (mod) LLVMDisposeModule(mod);
  LLVMContextDispose(context);
  return object;
}

}  // namespace vams
