// What a library or program has once (compileRegistry): the table of its models, a program's testbench (runtime/vams_tb.cpp
// runs it) and the digital half of a split mixed-signal design.
#include "../../runtime/vams_model.h"
#include "struct_constant.h"

namespace vams {

using namespace be;

namespace {

class Registry {
 public:
  Registry(Unit& unit, const std::string& topModel) : x(unit), top(topModel) {}

  void exported(LLVMValueRef init, const char* name) {
    LLVMValueRef g = LLVMAddGlobal(x.mod, LLVMTypeOf(init), name);
    LLVMSetInitializer(g, init);
    LLVMSetGlobalConstant(g, 1);
    x.exported(g);
  }
  LLVMValueRef mixed(const TestbenchEmbed::Mixed& half);
  LLVMValueRef testbench(const TestbenchEmbed& tb);

 private:
  using Values = std::vector<LLVMValueRef>;
  LLVMValueRef function(const char* name, LLVMTypeRef result, std::vector<LLVMTypeRef> parameters);
  LLVMValueRef text(const std::string& s) { return s.empty() ? nullptr : x.cstring(s); }
  LLVMValueRef addresses(Values e, const char* label) {
    return e.empty() ? nullptr : x.privateConstant(LLVMConstArray2(x.ptr, e.data(), e.size()), label);
  }
  void cards(const TestbenchEmbed& tb, StructConstant<vams_testbench>& d);
  void names(const TestbenchEmbed& tb, StructConstant<vams_testbench>& d);
  void structures(const TestbenchEmbed& tb, StructConstant<vams_testbench>& d);

  Unit& x;
  const std::string& top;
};

LLVMValueRef Registry::function(const char* name, LLVMTypeRef result, std::vector<LLVMTypeRef> parameters) {
  if (LLVMValueRef f = LLVMGetNamedFunction(x.mod, name)) return f;
  return LLVMAddFunction(x.mod, name,
                         LLVMFunctionType(result, parameters.data(), static_cast<unsigned>(parameters.size()), 0));
}

// vams_mixed: the digital half's program and libvamsdig's entries (runtime/vams_dig_mixed.cpp).
LLVMValueRef Registry::mixed(const TestbenchEmbed::Mixed& half) {
  StructConstant<vams_mixed> d;
  d.numbers.memory_cells = half.memoryCells;
  LLVMValueRef program = LLVMGetNamedGlobal(x.mod, "vd_mixed_program");
  d.address(&vams_mixed::program, program ? program : LLVMAddGlobal(x.mod, x.i8, "vd_mixed_program"));
  d.address(&vams_mixed::session_new, function("vd_mixed_session_new", x.ptr, {x.ptr}));
  d.address(&vams_mixed::links, function("vd_mixed_links", x.i32, {x.ptr, x.ptr}));
  d.address(&vams_mixed::half_new, function("vd_mixed_half_new", x.ptr, {x.ptr, x.ptr}));
  d.address(&vams_mixed::session_end, function("vd_mixed_session_end", x.ptr, {x.ptr}));
  d.address(&vams_mixed::model, x.cstring(half.model));
  return d.value(x);
}

// The cards the compiler bound for the testbench's own settings.
void Registry::cards(const TestbenchEmbed& tb, StructConstant<vams_testbench>& d) {
  std::vector<uint32_t> counts;
  std::vector<double> settings, values;
  Values names;
  for (const TestbenchEmbed::Card& card : tb.cards) {
    counts.push_back(static_cast<uint32_t>(card.settings.size()));
    for (const auto& [name, value] : card.settings) names.push_back(x.cstring(name)), settings.push_back(value);
    values.insert(values.end(), card.values.begin(), card.values.end());
  }
  d.numbers.num_cards = static_cast<uint32_t>(tb.cards.size());
  d.address(&vams_testbench::card_settings, x.table(counts, ".card_settings", 4));
  d.address(&vams_testbench::card_setting_names, addresses(names, ".card_names"));
  d.address(&vams_testbench::card_setting_values, x.table(settings, ".card_setting_values", 8));
  d.address(&vams_testbench::card_values, x.table(values, ".card_values", 8));
}

void Registry::names(const TestbenchEmbed& tb, StructConstant<vams_testbench>& d) {
  Values aliases, targets, unknowns, given;
  for (const auto& [alias, target] : tb.aliases)
    aliases.push_back(x.cstring(alias)), targets.push_back(x.cstring(target));
  d.numbers.num_aliases = static_cast<uint32_t>(aliases.size());
  d.address(&vams_testbench::alias_names, addresses(aliases, ".alias_names"));
  d.address(&vams_testbench::alias_targets, addresses(targets, ".alias_targets"));
  for (const auto& nameAndNets : tb.unknownNames)
    for (const std::string& s : nameAndNets) unknowns.push_back(x.cstring(s));
  d.address(&vams_testbench::unknown_names, addresses(unknowns, ".unknown_names"));
  std::vector<double> values;
  for (const auto* list : {&tb.given, &tb.set})
    for (const auto& [name, value] : *list) given.push_back(x.cstring(name)), values.push_back(value);
  d.numbers.num_given = static_cast<uint32_t>(tb.given.size());
  d.numbers.num_set = static_cast<uint32_t>(tb.set.size());
  d.address(&vams_testbench::given_names, addresses(given, ".given_names"));
  d.address(&vams_testbench::given_values, x.table(values, ".given_values", 8));
}

// The same module with other values of the parameters its structure depends on.
void Registry::structures(const TestbenchEmbed& tb, StructConstant<vams_testbench>& d) {
  Values models, benches;
  for (const TestbenchEmbed& s : tb.structures) {
    models.push_back(LLVMAddGlobal(x.mod, x.i8, ("vams_model_" + top + s.suffix).c_str()));
    benches.push_back(x.privateConstant(testbench(s), ".structure"));
  }
  d.numbers.num_structures = static_cast<uint32_t>(models.size());
  d.address(&vams_testbench::structure_models, addresses(models, ".structure_models"));
  d.address(&vams_testbench::structures, addresses(benches, ".structures"));
}

LLVMValueRef Registry::testbench(const TestbenchEmbed& tb) {
  StructConstant<vams_testbench> d;
  d.address(&vams_testbench::text, x.cstring(tb.text));
  d.address(&vams_testbench::input, x.cstring(tb.input));
  d.address(&vams_testbench::title, x.cstring(tb.title));
  d.address(&vams_testbench::unsupported, text(tb.unsupported));
  d.address(&vams_testbench::diagnostics, text(tb.diagnostics));
  d.address(&vams_testbench::abstol, x.table(tb.abstol, ".abstol", 8));
  d.address(&vams_testbench::nodeset, x.table(tb.nodeset, ".nodeset", 8));
  // It refers to libvamstb.a, so the linker takes that.
  d.address(&vams_testbench::run, function("vams_run_testbench", x.i32, {x.ptr, x.ptr, x.i32, x.ptr}));
  if (tb.mixed.present) d.address(&vams_testbench::mixed, x.privateConstant(mixed(tb.mixed), ".mixed"));
  d.numbers.time_unit = tb.timeUnit;
  d.numbers.time_precision = tb.timePrecision;
  cards(tb, d);
  names(tb, d);
  structures(tb, d);
  std::vector<uint32_t> sites;
  std::vector<double> tolerances;
  for (const ChargeSite& c : tb.charges)
    sites.insert(sites.end(), {static_cast<uint32_t>(c.kind), c.state}), tolerances.push_back(c.abstol);
  d.numbers.num_charges = static_cast<uint32_t>(tb.charges.size());
  d.address(&vams_testbench::charge_sites, x.table(sites, ".charge_sites", 4));
  d.address(&vams_testbench::charge_abstol, x.table(tolerances, ".charge_abstol", 8));
  if (tb.abstol.size() >= kPointCells) {
    LLVMValueRef cells = LLVMAddGlobal(x.mod, x.i32, (top + tb.suffix + "_point_cells").c_str());
    LLVMSetVisibility(cells, LLVMHiddenVisibility);
    d.address(&vams_testbench::jacobian_cells, cells);
    // (only a circuit of repeated components has the other one: rollPoint)
    LLVMValueRef small = LLVMAddGlobal(x.mod, x.i32, (top + tb.suffix + "_small_cells").c_str());
    LLVMSetVisibility(small, LLVMHiddenVisibility);
    LLVMSetLinkage(small, LLVMExternalWeakLinkage);
    d.address(&vams_testbench::small_signal_cells, small);
  }
  return d.value(x);
}

}  // namespace

ObjectCode compileRegistry(std::span<const std::string> names, const std::string& top, const CodegenOptions& o,
                           const TargetInfo& t, const TestbenchEmbed* tb, const TestbenchEmbed::Mixed* libraryMixed) {
  initLlvm();
  Unit x(o, t);
  x.tag = "registry";
  Registry registry(x, top);
  std::vector<LLVMValueRef> models;
  LLVMValueRef topModel = nullptr;
  for (const std::string& name : names) {
    models.push_back(LLVMAddGlobal(x.mod, x.i8, ("vams_model_" + name).c_str()));  // defined in another unit
    if (name == top) topModel = models.back();
  }
  registry.exported(LLVMConstArray2(x.ptr, models.data(), models.size()), "vams_models");
  registry.exported(x.ci32(models.size()), "vams_model_count");
  if (topModel) registry.exported(topModel, "vams_top");
  if (libraryMixed && libraryMixed->present) registry.exported(registry.mixed(*libraryMixed), "vams_library_mixed");
  if (topModel && tb) registry.exported(registry.testbench(*tb), "vams_top_testbench");
  return finish(x, IrDump::None, true);
}

}  // namespace vams
