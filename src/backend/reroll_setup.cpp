// Parameter set-up code whose parameters repeat (a flattened hierarchy has those of every instance): reroll.h.
#include <algorithm>
#include <numeric>

#include "reroll_writer.h"
#include "reroll.h"

namespace vams::be {

// <m>_param_setup (vams_model.param_setup) of a module whose parameters repeat.
LLVMValueRef emitRolledParamSetup(Unit& x, const AmirModule& setup, const std::string& name) {
  if (rerolling() == Reroll::Off) return nullptr;
  const bool always = rerolling() == Reroll::All;
  const ir::Body& body = setup.body;
  const uint32_t n = static_cast<uint32_t>(body.insts.size()), P = static_cast<uint32_t>(setup.params.size());
  if (body.blocks.size() != 1 || (P < 128 && !always))
    return nullptr;  // a compact model: its straight-line code is the smaller one
  // One component per parameter: its value, and whether the value is allowed. The parameters
  // it reads come first: `level` is the length of that chain.
  std::vector<uint32_t> first(P + 1, 0), level(P, 0),
      reads(n, 0);  // reads: 1 + the highest level of the parameters an instruction depends on
  uint32_t levels = 0;
  for (uint32_t i = 0; i < n; ++i) {
    const ir::Inst& in = body.insts[i];
    const AOp op = static_cast<AOp>(in.op);
    if (in.type == Type::String || in.type == Type::Long) return nullptr;
    eachOperand(in, [&](uint32_t v) { reads[i] = std::max(reads[i], reads[v]); });
    switch (op) {
      case AOp::Param: reads[i] = level[in.a] + 1; break;
      case AOp::ParamSet:
        if (body.insts[in.b].type == Type::String || body.insts[in.b].type == Type::Long) return nullptr;
        level[in.a] = reads[i];
        levels = std::max(levels, reads[i] + 1);
        ++first[in.a + 1];
        break;
      case AOp::ParamCheck:
        if (reads[i] > level[in.a]) return nullptr;  // a bound that reads more than the value does
        ++first[in.a + 1];
        break;
      case AOp::CallN:
        if (static_cast<Builtin>(in.a) != Builtin::ParamGiven || in.b == kNone32 ||
            static_cast<AOp>(body.insts[in.b].op) != AOp::Arg || body.insts[in.b].b != kNone32 ||
            static_cast<AOp>(body.insts[body.insts[in.b].a].op) != AOp::Const)
          return nullptr;
        break;
      case AOp::Pow:
        if (in.type == Type::Integer) return nullptr;
        break;
      case AOp::Arg:
      case AOp::Ret:
      case AOp::ParamIn: break;
      default:
        if (!(kAmirOps[in.op].flags & ir::Pure) || op == AOp::Potential || op == AOp::Ddt || op == AOp::FlowUnknown ||
            op == AOp::SysQuery || (op >= AOp::Shl && op <= AOp::Same))
          return nullptr;
        break;
    }
  }
  std::partial_sum(first.begin(), first.end(), first.begin());
  std::vector<uint32_t> effects(first.back()), at(first.begin(), first.end() - 1);
  for (uint32_t i = 0; i < n; ++i)
    if (AOp op = static_cast<AOp>(body.insts[i].op); op == AOp::ParamSet || op == AOp::ParamCheck)
      effects[at[body.insts[i].a]++] = i;
  for (uint32_t p = 0; p < P; ++p)
    if (first[p + 1] == first[p] || static_cast<AOp>(body.insts[effects[first[p]]].op) != AOp::ParamSet ||
        first[p + 1] - first[p] > 2)
      return nullptr;
  RollPlan plan;
  plan.slot.assign(n, kNone32);
  if (!classify(setup, first, effects, {}, nullptr, always, plan)) return nullptr;
  std::vector<ClassValues> values;
  for (size_t c = 0; c < plan.classes.size(); ++c) {
    auto v = emitClassValues(x, plan.classes[c].sub, name + "_param_class" + std::to_string(c));
    if (!v) return nullptr;
    values.push_back(std::move(*v));
  }

  LLVMTypeRef params[6] = {x.ptr, x.ptr, x.ptr, x.ptr, x.ptr, x.ptr};  // (in, in_text, given, P, text, refused)
  LLVMValueRef fn = LLVMAddFunction(x.mod, (name + "_param_setup").c_str(), LLVMFunctionType(x.i32, params, 6, 0));
  x.exported(fn);
  x.attr(fn, LLVMAttributeFunctionIndex, "nounwind");
  for (unsigned i = 1; i <= 6; ++i) x.attr(fn, i, "noalias");
  LLVMBuilderRef b = x.b;
  LLVMPositionBuilderAtEnd(b, LLVMAppendBasicBlockInContext(x.c, fn, "entry"));
  Writer w{x, b, fn, 1};
  LLVMValueRef in = LLVMGetParam(fn, 0), given = LLVMGetParam(fn, 2), out = LLVMGetParam(fn, 3),
               refused = LLVMGetParam(fn, 5), zero = x.ci64(0), one = x.ci64(1);
  const uint32_t C = static_cast<uint32_t>(plan.classes.size());
  std::vector<std::vector<uint32_t>> members(size_t(levels) * C);
  for (uint32_t p = 0; p < P; ++p) members[size_t(level[p]) * C + plan.classOf[p]].push_back(p);
  std::vector<LLVMValueRef> ranges, words, constants, slots, results;
  std::vector<uint32_t> width;
  for (uint32_t c = 0; c < C; ++c) {
    const RollClass& r = plan.classes[c];
    std::vector<uint32_t> range, row;  // per level; per component: its parameter, then what its slots read
    std::vector<double> constant;
    for (uint32_t l = 0; l < levels; ++l) {
      range.push_back(static_cast<uint32_t>(row.size() / (1 + r.cards)));
      for (uint32_t p : members[size_t(l) * C + c]) {
        const size_t i = plan.indexOf[p];
        row.push_back(p);
        for (uint32_t k = 0; k < r.cards; ++k) row.push_back(r.card[i * r.cards + k] & ((1u << kCardKindShift) - 1));
        for (uint32_t k = 0; k < r.tables; ++k) constant.push_back(r.constant[i * r.tables + k]);
      }
    }
    range.push_back(static_cast<uint32_t>(row.size() / (1 + r.cards)));
    ranges.push_back(x.table(range, ".params.level"));
    words.push_back(x.table(row, ".params"));
    constants.push_back(constant.empty() ? nullptr : x.table(constant, ".params.constants"));
    slots.push_back(LLVMBuildAlloca(b, LLVMArrayType2(x.f64, r.cards + r.tables + 1), "slots"));
    results.push_back(LLVMBuildAlloca(b, LLVMArrayType2(x.f64, values[c].count + 1), "values"));
  }
  w.loop(zero, x.ci64(levels), 1, "level", [&](LLVMValueRef l) {
    for (uint32_t c = 0; c < C; ++c) {
      const RollClass& r = plan.classes[c];
      w.loop(w.word(ranges[c], l), w.word(ranges[c], w.add(l, one)), 1, "param", [&](LLVMValueRef i) {
        LLVMValueRef row = w.at(x.i32, words[c], LLVMBuildMul(b, i, x.ci64(1 + r.cards), "")),
                     param = w.word(row, zero);
        for (uint32_t k = 0; k < r.cards; ++k) {
          LLVMValueRef which = w.word(row, x.ci64(k + 1)), v;
          const uint32_t kind = r.card[k] >> kCardKindShift;  // the same in every component
          if (kind == CardGiven)
            v = LLVMBuildUIToFP(
                b, LLVMBuildICmp(b, LLVMIntNE, w.load(x.i8, w.at(x.i8, given, which), 1), LLVMConstNull(x.i8), ""),
                x.f64, "");
          else
            v = w.load(x.f64, w.at(x.f64, kind == CardIn ? in : out, which), 8);
          w.store(v, w.at(x.f64, slots[c], x.ci64(k)), 8);
        }
        for (uint32_t k = 0; k < r.tables; ++k)
          w.store(
              w.load(x.f64, w.at(x.f64, constants[c], w.add(LLVMBuildMul(b, i, x.ci64(r.tables), ""), x.ci64(k))), 8),
              w.at(x.f64, slots[c], x.ci64(r.cards + k)), 8);
        LLVMValueRef args[] = {slots[c], LLVMConstReal(x.f64, 0.0), results[c], LLVMConstNull(x.ptr), zero, one};
        LLVMBuildCall2(b, LLVMGlobalGetValueType(values[c].setup), values[c].setup, args, 6, "");
        auto result = [&](uint32_t k) {
          return w.load(x.f64, w.at(x.f64, results[c], x.ci64(values[c].slot[k])), 8);
        };
        w.store(result(0), w.at(x.f64, out, param), 8);
        if (r.contribs > 1) {
          LLVMValueRef bad =
              values[c].slot[1] == kNone32
                  ? LLVMConstNull(x.i8)
                  : LLVMBuildZExt(b, LLVMBuildFCmp(b, LLVMRealOEQ, result(1), LLVMConstReal(x.f64, 0.0), ""), x.i8, "");
          w.store(bad, w.at(x.i8, refused, param), 1);
        }
      });
    }
  });
  LLVMBuildRet(b, x.ci32(0));
  return fn;
}

}  // namespace vams::be
