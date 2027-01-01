// The noise of a circuit of repeated components (reroll.h, NoiseBody): one scalar kernel per class, one component after
// the other, as it is asked for a few times per operating point.
#include <algorithm>
#include <map>
#include <numeric>

#include "../../runtime/vams_model.h"
#include "reroll_tables.h"
#include "reroll_writer.h"

namespace vams::be {

namespace {

class NoiseLoops {
 public:
  NoiseLoops(Unit& unit, const RollInput& given, const RollPlan& of, const NoiseBody& cutUp, const AmirModule& module,
             const NoisePlan& noise, const std::string& prefix)
      : x(unit), input(given), plan(of), own(cutUp), m(module), np(noise), name(prefix) {}

  bool collect(const NodeTable& table);
  bool classKernels();
  RolledNoise emit();

 private:
  bool collectArguments();
  void collectSources(const NodeTable& table);
  void values();
  void componentsOf(const Writer& w, uint32_t c, LLVMValueRef X, LLVMValueRef values);
  LLVMValueRef evaluate();
  LLVMValueRef sources();
  LLVMValueRef observer(LLVMValueRef sourcesOf);

  Writer function(const char* suffix, LLVMTypeRef result, std::vector<LLVMTypeRef> params, bool exported);
  LLVMValueRef array(uint64_t n, const char* label) {
    return LLVMBuildAlloca(b, LLVMArrayType2(x.f64, std::max<uint64_t>(n, 1)), label);
  }
  // The values at (V, P, temperature, abstime, prev) with source `probe` 1.
  LLVMValueRef valuesAt(const Writer& w, std::initializer_list<unsigned> parameters, LLVMValueRef probe);
  LLVMValueRef value(const Writer& w, LLVMValueRef values, LLVMValueRef which, LLVMValueRef i) const {
    return w.load(x.f64, w.at(x.f64, values, w.word(which, i)), 8);
  }

  Unit& x;
  const RollInput& input;
  const RollPlan& plan;
  const NoiseBody& own;
  const AmirModule& m;
  const NoisePlan& np;
  const std::string& name;
  LLVMBuilderRef b = x.b;
  LLVMValueRef zero = x.ci64(0), one = x.ci64(1);
  const uint32_t C = static_cast<uint32_t>(plan.classes.size()), S = static_cast<uint32_t>(np.sources.size()),
                 U = static_cast<uint32_t>(m.nets.size() + m.flows.size()),
                 contribs = static_cast<uint32_t>(own.contributions.size());

  // The values of the effects stand class after class, then a 0 and a 1: where a class begins, and where the value of
  // each effect is.
  std::vector<uint32_t> from, valueOf;
  // Rows of numbers: (key, value); (argument cell, value); (cell, value, text, length); (power, exponent);
  // (source, value of a slope).
  std::vector<uint32_t> sums, args, texts, powers, slopes;
  std::string chars;                  // the texts
  std::vector<LLVMValueRef> kernels;  // per class
  LLVMValueRef compute = nullptr;     // values()
};

bool NoiseLoops::collect(const NodeTable& table) {
  from.assign(C + 1, 0), valueOf.resize(np.cells + contribs + own.slopes.size());
  for (uint32_t c = 0; c < C; ++c) from[c + 1] = from[c] + plan.classes[c].count * plan.classes[c].contribs;
  if (uint64_t(U) + S + from[C] + 3 > (1u << 18)) return false;  // two megabytes of stack
  for (uint32_t i = 0; i < plan.component.size(); ++i)
    if (const uint32_t comp = plan.component[i]; comp != kNone32) {
      const uint32_t c = plan.classOf[comp];
      valueOf[input.m.body.insts[i].a - (U + S)] =
          from[c] + plan.indexOf[comp] * plan.classes[c].contribs + plan.slot[i];
    }
  for (uint32_t k = 0; k < contribs; ++k)
    sums.insert(sums.end(), {np.keyOf[own.contributions[k]], valueOf[np.cells + k]});
  collectSources(table);
  return collectArguments();
}

bool NoiseLoops::collectArguments() {
  std::unordered_map<std::string_view, uint32_t> charsOf;
  for (uint32_t k = 0; k < S; ++k)
    for (uint32_t j = 0, cell = m.body.insts[np.sources[k]].b; j < np.sites[k].isString.size();
         ++j, cell = m.body.insts[cell].b) {
      const uint32_t to = np.sites[k].firstCell + j;
      if (!np.sites[k].isString[j]) {
        args.insert(args.end(), {to, valueOf[to]});
        continue;
      }
      const ir::Inst& v = m.body.insts[m.body.insts[cell].a];
      if (static_cast<AOp>(v.op) != AOp::Const) return false;
      const std::string& text = m.strings[static_cast<size_t>(m.consts[v.a])];
      const auto [at, fresh] = charsOf.try_emplace(text, static_cast<uint32_t>(chars.size()));
      if (fresh) chars.append(text.c_str(), text.size() + 1);
      texts.insert(texts.end(), {to, valueOf[to], at->second, static_cast<uint32_t>(text.size())});
    }
  return true;
}

// For vams_env.noise: the coefficient, a sum of slopes; the power and the exponent.
void NoiseLoops::collectSources(const NodeTable& table) {
  std::vector<std::array<uint32_t, 2>> of(table.noise.size(), {from[C], from[C]});
  std::map<std::pair<uint32_t, uint32_t>, uint32_t> slopeAt;  // (contribution, call)
  for (uint32_t k = 0; k < own.slopes.size(); ++k)
    slopeAt[{own.contributions[own.slopes[k].first], np.sources[own.slopes[k].second]}] =
        valueOf[np.cells + contribs + k];
  for (const NodeTable::NoiseTerm& t : table.noiseTerms) {
    const NoisePlan::Site& site = np.sites[np.sourceOf[t.call]];
    of[t.source][0] = valueOf[site.firstCell];
    if (site.kind == VAMS_NOISE_SITE_FLICKER)
      of[t.source][1] = site.isString.size() > 1 ? valueOf[site.firstCell + 1] : from[C] + 1;
    if (const auto slope = slopeAt.find({t.contribution, t.call}); slope != slopeAt.end())
      slopes.insert(slopes.end(), {t.source | (t.reversed ? kNegative : 0), slope->second});
  }
  for (const auto& [power, exponent] : of) powers.insert(powers.end(), {power, exponent});
}

bool NoiseLoops::classKernels() {
  for (uint32_t c = 0; c < C; ++c) {
    const RollClass& r = plan.classes[c];
    NoisePlan values;  // no source: every contribution is a key
    values.keyOf.assign(r.sub.body.insts.size(), kNone32), values.sourceOf = values.keyOf;
    for (uint32_t i = 0; i < values.keyOf.size(); ++i)
      if (static_cast<AOp>(r.sub.body.insts[i].op) == AOp::ContribFlow)
        values.keyOf[i] = r.sub.body.insts[i].a - r.inputs;
    auto k = emitCfgNoiseKernel(x, r.sub, name + "_class" + std::to_string(c),
                                std::vector<std::string>(r.sub.params.size()), values);
    if (!k) return false;
    LLVMSetVisibility(*k, LLVMDefaultVisibility);
    LLVMSetLinkage(*k, LLVMInternalLinkage);
    kernels.push_back(*k);
  }
  return true;
}

RolledNoise NoiseLoops::emit() {
  RolledNoise out;
  values();
  out.eval = evaluate();
  out.sources = sources();
  out.observe = observer(out.sources);
  return out;
}

Writer NoiseLoops::function(const char* suffix, LLVMTypeRef result, std::vector<LLVMTypeRef> params, bool exported) {
  LLVMValueRef fn = LLVMAddFunction(x.mod, (name + suffix).c_str(),
                                    LLVMFunctionType(result, params.data(), static_cast<unsigned>(params.size()), 0));
  if (exported)
    x.exported(fn);
  else
    LLVMSetLinkage(fn, LLVMInternalLinkage), x.attr(fn, LLVMAttributeFunctionIndex, "noinline");
  x.attr(fn, LLVMAttributeFunctionIndex, "nounwind");
  LLVMPositionBuilderAtEnd(b, LLVMAppendBasicBlockInContext(x.c, fn, "entry"));
  return Writer{x, b, fn, 1};
}

// (x, P, temperature, abstime, prev, probe, X): X becomes the unknowns, the sources (the probed one 1; behind the last
// one when there is none), the values.
void NoiseLoops::values() {
  Writer w = function("_noise_values", x.voidTy, {x.ptr, x.ptr, x.f64, x.f64, x.ptr, x.i32, x.ptr}, false);
  compute = w.fn;
  LLVMValueRef probe = LLVMGetParam(w.fn, 5), X = LLVMGetParam(w.fn, 6), to = w.at(x.f64, X, x.ci64(U + S + 1));
  LLVMBuildMemCpy(b, X, 8, LLVMGetParam(w.fn, 0), 8, x.ci64(8ull * U));
  LLVMBuildMemSet(b, w.at(x.f64, X, x.ci64(U)), LLVMConstNull(x.i8), x.ci64(8ull * (S + 1)), 8);
  LLVMValueRef source = LLVMBuildSelect(b, LLVMBuildICmp(b, LLVMIntULT, probe, x.ci32(S), ""), probe, x.ci32(S), "");
  w.store(LLVMConstReal(x.f64, 1.0), w.at(x.f64, X, w.add(LLVMBuildZExt(b, source, x.i64, ""), x.ci64(U))), 8);
  w.loop(zero, x.ci64(from[C]), 1, "clear", [&](LLVMValueRef i) {
    w.store(LLVMConstReal(x.f64, -0.0), w.at(x.f64, to, i), 8);
  });  // -0 + v is v, whatever v is
  w.store(LLVMConstReal(x.f64, 0.0), w.at(x.f64, to, x.ci64(from[C])), 8);
  w.store(LLVMConstReal(x.f64, 1.0), w.at(x.f64, to, x.ci64(from[C] + 1)), 8);
  for (uint32_t c = 0; c < C; ++c) componentsOf(w, c, X, to);
  LLVMBuildRetVoid(b);
}

void NoiseLoops::componentsOf(const Writer& w, uint32_t c, LLVMValueRef X, LLVMValueRef values) {
  const RollClass& r = plan.classes[c];
  std::vector<uint32_t> cells;
  for (uint32_t v : r.memory) cells.push_back(input.memory[v].first);
  LLVMValueRef in = array(r.inputs, "inputs"), card = array(r.cards + r.tables, "card"),
               before = array(r.loads.size(), "before"), after = array(r.loads.size(), "after"),
               null = LLVMConstNull(x.ptr);
  LLVMValueRef net = x.table(r.net, ".noise.nets"), cards = x.table(r.card, ".noise.cards"),
               constants = x.table(r.constant, ".noise.constants"), memory = x.table(cells, ".noise.variables");
  w.loop(zero, x.ci64(r.count), 1, "component", [&](LLVMValueRef i) {
    auto fetch = [&](size_t n, LLVMValueRef which, LLVMValueRef base,
                     LLVMValueRef to) {  // to[k] = base[which[i n + k]]
      LLVMValueRef row = LLVMBuildMul(b, i, x.ci64(n), "");
      w.loop(zero, x.ci64(n), 1, "fetch", [&](LLVMValueRef k) {
        w.store(w.load(x.f64, w.at(x.f64, base, w.word(which, w.add(row, k))), 8), w.at(x.f64, to, k), 8);
      });
    };
    fetch(r.inputs, net, X, in);
    fetch(r.cards, cards, LLVMGetParam(w.fn, 1), card);
    fetch(r.loads.size(), memory, LLVMGetParam(w.fn, 4), before);
    if (r.tables)
      LLVMBuildMemCpy(b, w.at(x.f64, card, x.ci64(r.cards)), 8,
                      w.at(x.f64, constants, LLVMBuildMul(b, i, x.ci64(r.tables), "")), 8, x.ci64(8ull * r.tables));
    LLVMValueRef to = w.at(x.f64, values, w.add(LLVMBuildMul(b, i, x.ci64(r.contribs), ""), x.ci64(from[c])));
    LLVMValueRef a[14] = {in,
                          card,
                          LLVMGetParam(w.fn, 2),
                          LLVMGetParam(w.fn, 3),
                          LLVMConstReal(x.f64, 0.0),
                          x.ci32(0),
                          before,
                          after,
                          null,
                          null,
                          null,
                          x.ci32(~0u),
                          to,
                          null};
    LLVMBuildCall2(b, LLVMGlobalGetValueType(kernels[c]), kernels[c], a, 14, "");
  });
}

LLVMValueRef NoiseLoops::valuesAt(const Writer& w, std::initializer_list<unsigned> parameters, LLVMValueRef probe) {
  LLVMValueRef X = array(uint64_t(U) + S + 1 + from[C] + 2, "x"), values = w.at(x.f64, X, x.ci64(U + S + 1));
  std::vector<LLVMValueRef> a;
  for (unsigned k : parameters) a.push_back(LLVMGetParam(w.fn, k));
  a.push_back(probe), a.push_back(X);
  LLVMBuildCall2(b, LLVMGlobalGetValueType(compute), compute, a.data(), static_cast<unsigned>(a.size()), "");
  return values;
}

// <m>_eval_noise(x, P, temperature, abstime, dt, flags, prev, next, residual, jacobian, env, probe, sums, args)
LLVMValueRef NoiseLoops::evaluate() {
  Writer w = function(
      "_eval_noise", x.i32,
      {x.ptr, x.ptr, x.f64, x.f64, x.f64, x.i32, x.ptr, x.ptr, x.ptr, x.ptr, x.ptr, x.i32, x.ptr, x.ptr}, true);
  LLVMValueRef values = valuesAt(w, {0, 1, 2, 3, 6}, LLVMGetParam(w.fn, 11));
  auto cell = [&](LLVMValueRef which, LLVMValueRef i) {
    return w.at(x.f64, LLVMGetParam(w.fn, 13), LLVMBuildMul(b, w.word(which, i), x.ci64(2), ""));
  };
  LLVMValueRef sumTable = x.table(sums, ".noise.sums"), argTable = x.table(args, ".noise.args");
  w.loop(zero, x.ci64(sums.size()), 2, "sum", [&](LLVMValueRef i) {
    LLVMValueRef to = w.at(x.f64, LLVMGetParam(w.fn, 12), w.word(sumTable, i));
    w.store(x.fp(LLVMBuildFAdd(b, w.load(x.f64, to, 8), value(w, values, sumTable, w.add(i, one)), "")), to, 8);
  });
  w.loop(zero, x.ci64(args.size()), 2, "arg",
         [&](LLVMValueRef i) { w.store(value(w, values, argTable, w.add(i, one)), cell(argTable, i), 8); });
  if (!texts.empty()) {  // a text: the bits of its address, then its length; nothing of a call that does not run
    LLVMValueRef textTable = x.table(texts, ".noise.texts"), all = x.cstring(chars);
    w.loop(zero, x.ci64(texts.size()), 4, "text", [&](LLVMValueRef i) {
      LLVMValueRef to = cell(textTable, i),
                   runs = LLVMBuildFCmp(b, LLVMRealUNE, value(w, values, textTable, w.add(i, one)),
                                        LLVMConstReal(x.f64, 0.0), "");
      LLVMValueRef at = LLVMBuildPtrToInt(b, w.at(x.i8, all, w.word(textTable, w.add(i, x.ci64(2)))), x.i64, ""),
                   size = LLVMBuildUIToFP(b, w.word(textTable, w.add(i, x.ci64(3))), x.f64, "");
      w.store(LLVMBuildSelect(b, runs, at, zero, ""), to, 8);
      w.store(LLVMBuildSelect(b, runs, size, LLVMConstReal(x.f64, 0.0), ""), w.at(x.f64, to, one), 8);
    });
  }
  LLVMBuildRet(b, x.ci32(0));
  return w.fn;
}

// (V, P, temperature, abstime, prev, noise): per source its coefficient, power and exponent.
LLVMValueRef NoiseLoops::sources() {
  Writer w = function("_noise_sources", x.voidTy, {x.ptr, x.ptr, x.f64, x.f64, x.ptr, x.ptr}, false);
  LLVMValueRef values = valuesAt(w, {0, 1, 2, 3, 4}, x.ci32(~0u)), to = LLVMGetParam(w.fn, 5), three = x.ci64(3);
  LLVMValueRef sourceTable = x.table(powers, ".noise.sources"), termTable = x.table(slopes, ".noise.slopes");
  w.loop(zero, x.ci64(powers.size() / 2), 1, "source", [&](LLVMValueRef k) {
    LLVMValueRef of = w.at(x.f64, to, LLVMBuildMul(b, k, three, "")), row = LLVMBuildMul(b, k, x.ci64(2), "");
    w.store(LLVMConstReal(x.f64, 0.0), of, 8);
    w.store(value(w, values, sourceTable, row), w.at(x.f64, of, one), 8);
    w.store(value(w, values, sourceTable, w.add(row, one)), w.at(x.f64, of, x.ci64(2)), 8);
  });
  w.loop(zero, x.ci64(slopes.size()), 2, "slope", [&](LLVMValueRef i) {
    LLVMValueRef k = w.word(termTable, i),
                 of = w.at(x.f64, to, LLVMBuildMul(b, LLVMBuildAnd(b, k, x.ci64(kNegative - 1), ""), three, "")),
                 v = value(w, values, termTable, w.add(i, one));
    LLVMValueRef sum = w.load(x.f64, of, 8);
    w.store(LLVMBuildSelect(b, LLVMBuildICmp(b, LLVMIntSLT, k, zero, ""), x.fp(LLVMBuildFSub(b, sum, v, "")),
                            x.fp(LLVMBuildFAdd(b, sum, v, "")), ""),
            of, 8);
  });
  LLVMBuildRetVoid(b);
  return w.fn;
}

// (V, P, cache, temperature, abstime, prev[, next], env): vams_osdi_module.observe has the `next`, eval_nodes_noise not.
LLVMValueRef NoiseLoops::observer(LLVMValueRef sourcesOf) {
  const bool osdi = x.opt.emit == EmitKind::Osdi;
  std::vector<LLVMTypeRef> params{x.ptr, x.ptr, x.ptr, x.f64, x.f64, x.ptr, x.ptr};
  if (osdi) params.push_back(x.ptr);
  Writer w = function(osdi ? "_observe" : "_eval_nodes_noise", x.voidTy, params, true);
  LLVMValueRef env = LLVMGetParam(w.fn, static_cast<unsigned>(params.size()) - 1);
  LLVMValueRef to = w.load(x.ptr, w.at(x.i8, env, x.ci64(offsetof(vams_env, noise))), 8);
  LLVMValueRef a[6] = {LLVMGetParam(w.fn, 0), LLVMGetParam(w.fn, 1), LLVMGetParam(w.fn, 3),
                       LLVMGetParam(w.fn, 4), LLVMGetParam(w.fn, 5), to};
  LLVMBuildCall2(b, LLVMGlobalGetValueType(sourcesOf), sourcesOf, a, 6, "");
  LLVMBuildRetVoid(b);
  return w.fn;
}

}  // namespace

std::optional<RolledNoise> emitRolledNoise(Unit& x, const RollInput& input, const RollPlan& plan, const NoiseBody& own,
                                           const AmirModule& m, const NoisePlan& noise, const NodeTable& table,
                                           const std::string& name) {
  NoiseLoops loops(x, input, plan, own, m, noise, name);
  if (!loops.collect(table) || !loops.classKernels()) return std::nullopt;
  return loops.emit();
}

}  // namespace vams::be
