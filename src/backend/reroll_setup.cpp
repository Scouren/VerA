// Parameter set-up code whose parameters repeat (a flattened hierarchy has those of every instance): reroll.h.
#include <algorithm>
#include <numeric>

#include "reroll_writer.h"
#include "reroll.h"

namespace vams::be {
namespace {

// <m>_param_setup (vams_model.param_setup) of a module whose parameters repeat.
class RolledParamSetup {
 public:
  RolledParamSetup(Unit& unit, const AmirModule& code, const std::string& prefix)
      : x(unit),
        setup(code),
        body(code.body),
        name(prefix),
        n(static_cast<uint32_t>(code.body.insts.size())),
        P(static_cast<uint32_t>(code.params.size())) {}

  LLVMValueRef make(bool always) {
    if (!findLevels() || !findComponents()) return nullptr;
    plan.slot.assign(n, kNone32);
    if (!classify(setup, first, effects, {}, nullptr, always, plan)) return nullptr;
    for (const RollClass& r : plan.classes) {
      auto v = emitClassValues(x, r.sub, name + "_param_class" + std::to_string(values.size()));
      if (!v) return nullptr;
      values.push_back(std::move(*v));
    }
    return emitFunction();
  }

 private:
  // One component per parameter: its value, and whether the value is allowed. The parameters it reads come first:
  // `level` is the length of that chain. False: code of another kind.
  bool findLevels() {
    first.assign(P + 1, 0), level.assign(P, 0);
    std::vector<uint32_t> reads(n, 0);  // 1 + the highest level of the parameters an instruction depends on
    for (uint32_t i = 0; i < n; ++i) {
      const ir::Inst& in = body.insts[i];
      if (in.type == Type::String || in.type == Type::Long) return false;
      eachOperand(in, [&](uint32_t v) { reads[i] = std::max(reads[i], reads[v]); });
      switch (static_cast<AOp>(in.op)) {
        case AOp::Param: reads[i] = level[in.a] + 1; break;
        case AOp::ParamSet:
          if (const Type t = body.insts[in.b].type; t == Type::String || t == Type::Long) return false;
          level[in.a] = reads[i];
          levels = std::max(levels, reads[i] + 1);
          ++first[in.a + 1];
          break;
        case AOp::ParamCheck:
          if (reads[i] > level[in.a]) return false;  // a bound that reads more than the value does
          ++first[in.a + 1];
          break;
        default:
          if (!computes(in)) return false;
      }
    }
    return true;
  }
  // Whether a class can compute it from parameters alone.
  bool computes(const ir::Inst& in) const {
    const AOp op = static_cast<AOp>(in.op);
    switch (op) {
      case AOp::CallN:  // $param_given of a constant parameter, alone
        return static_cast<Builtin>(in.a) == Builtin::ParamGiven && in.b != kNone32 &&
               static_cast<AOp>(body.insts[in.b].op) == AOp::Arg && body.insts[in.b].b == kNone32 &&
               static_cast<AOp>(body.insts[body.insts[in.b].a].op) == AOp::Const;
      case AOp::Pow: return in.type != Type::Integer;
      case AOp::Arg:
      case AOp::Ret:
      case AOp::ParamIn: return true;
      case AOp::Potential:
      case AOp::Ddt:
      case AOp::FlowUnknown:
      case AOp::SysQuery: return false;
      default: return (kAmirOps[in.op].flags & ir::Pure) && !(op >= AOp::Shl && op <= AOp::Same);
    }
  }
  // The effects of component p: effects[first[p]], its value, and perhaps one more, the check.
  bool findComponents() {
    std::partial_sum(first.begin(), first.end(), first.begin());
    effects.resize(first.back());
    std::vector<uint32_t> at(first.begin(), first.end() - 1);
    for (uint32_t i = 0; i < n; ++i)
      if (AOp op = static_cast<AOp>(body.insts[i].op); op == AOp::ParamSet || op == AOp::ParamCheck)
        effects[at[body.insts[i].a]++] = i;
    for (uint32_t p = 0; p < P; ++p) {
      const uint32_t count = first[p + 1] - first[p];
      if (count == 0 || count > 2 || static_cast<AOp>(body.insts[effects[first[p]]].op) != AOp::ParamSet) return false;
    }
    return true;
  }

  // What the loops over the components of a class read.
  struct ClassTables {
    LLVMValueRef ranges;     // per level: its first component; and the end
    LLVMValueRef rows;       // per component: its parameter, then what its slots read
    LLVMValueRef constants;  // per component
    LLVMValueRef slots, results;
  };
  ClassTables emitTables(const std::vector<std::vector<uint32_t>>& members, uint32_t c) {
    const RollClass& r = plan.classes[c];
    std::vector<uint32_t> range, row;
    std::vector<double> constant;
    for (uint32_t l = 0; l < levels; ++l) {
      range.push_back(static_cast<uint32_t>(row.size() / (1 + r.cards)));
      for (uint32_t p : members[size_t(l) * plan.classes.size() + c]) {
        const size_t i = plan.indexOf[p];
        row.push_back(p);
        for (uint32_t k = 0; k < r.cards; ++k) row.push_back(r.card[i * r.cards + k] & ((1u << kCardKindShift) - 1));
        for (uint32_t k = 0; k < r.tables; ++k) constant.push_back(r.constant[i * r.tables + k]);
      }
    }
    range.push_back(static_cast<uint32_t>(row.size() / (1 + r.cards)));
    ClassTables t;
    t.ranges = x.table(range, ".params.level");
    t.rows = x.table(row, ".params");
    t.constants = constant.empty() ? nullptr : x.table(constant, ".params.constants");
    t.slots = LLVMBuildAlloca(x.b, LLVMArrayType2(x.f64, r.cards + r.tables + 1), "slots");
    t.results = LLVMBuildAlloca(x.b, LLVMArrayType2(x.f64, values[c].count + 1), "values");
    return t;
  }

  LLVMValueRef emitFunction() {
    LLVMTypeRef params[6] = {x.ptr, x.ptr, x.ptr, x.ptr, x.ptr, x.ptr};  // (in, in_text, given, P, text, refused)
    LLVMValueRef fn = LLVMAddFunction(x.mod, (name + "_param_setup").c_str(), LLVMFunctionType(x.i32, params, 6, 0));
    x.exported(fn);
    x.attr(fn, LLVMAttributeFunctionIndex, "nounwind");
    for (unsigned i = 1; i <= 6; ++i) x.attr(fn, i, "noalias");
    LLVMPositionBuilderAtEnd(x.b, LLVMAppendBasicBlockInContext(x.c, fn, "entry"));

    const uint32_t C = static_cast<uint32_t>(plan.classes.size());
    std::vector<std::vector<uint32_t>> members(size_t(levels) * C);  // per level and class: the parameters
    for (uint32_t p = 0; p < P; ++p) members[size_t(level[p]) * C + plan.classOf[p]].push_back(p);
    std::vector<ClassTables> tables;
    for (uint32_t c = 0; c < C; ++c) tables.push_back(emitTables(members, c));

    const Writer w{x, x.b, fn, 1};
    w.loop(x.ci64(0), x.ci64(levels), 1, "level", [&](LLVMValueRef l) {
      for (uint32_t c = 0; c < C; ++c) {
        const LLVMValueRef ranges = tables[c].ranges;
        w.loop(w.word(ranges, l), w.word(ranges, w.add(l, x.ci64(1))), 1, "param",
               [&](LLVMValueRef i) { emitComponent(w, tables[c], c, i); });
      }
    });
    LLVMBuildRet(x.b, x.ci32(0));
    return fn;
  }
  // Component i of class c: fills its slots, calls the class, stores the value and whether it is refused.
  void emitComponent(const Writer& w, const ClassTables& t, uint32_t c, LLVMValueRef i) {
    LLVMBuilderRef b = x.b;
    const RollClass& r = plan.classes[c];
    LLVMValueRef in = LLVMGetParam(w.fn, 0), given = LLVMGetParam(w.fn, 2), out = LLVMGetParam(w.fn, 3),
                 refused = LLVMGetParam(w.fn, 5), zero = x.ci64(0), one = x.ci64(1);
    LLVMValueRef row = w.at(x.i32, t.rows, LLVMBuildMul(b, i, x.ci64(1 + r.cards), "")), param = w.word(row, zero);
    for (uint32_t k = 0; k < r.cards; ++k) {
      LLVMValueRef which = w.word(row, x.ci64(k + 1)), v;
      const uint32_t kind = r.card[k] >> kCardKindShift;  // the same in every component
      if (kind == CardGiven) {
        LLVMValueRef flag = w.load(x.i8, w.at(x.i8, given, which), 1);
        v = LLVMBuildUIToFP(b, LLVMBuildICmp(b, LLVMIntNE, flag, LLVMConstNull(x.i8), ""), x.f64, "");
      } else {
        v = w.load(x.f64, w.at(x.f64, kind == CardIn ? in : out, which), 8);
      }
      w.store(v, w.at(x.f64, t.slots, x.ci64(k)), 8);
    }
    for (uint32_t k = 0; k < r.tables; ++k)
      w.store(w.load(x.f64, w.at(x.f64, t.constants, w.add(LLVMBuildMul(b, i, x.ci64(r.tables), ""), x.ci64(k))), 8),
              w.at(x.f64, t.slots, x.ci64(r.cards + k)), 8);

    LLVMValueRef args[] = {t.slots, LLVMConstReal(x.f64, 0.0), t.results, LLVMConstNull(x.ptr), zero, one};
    LLVMBuildCall2(b, LLVMGlobalGetValueType(values[c].setup), values[c].setup, args, 6, "");
    auto result = [&](uint32_t k) {
      return w.load(x.f64, w.at(x.f64, t.results, x.ci64(values[c].slot[k])), 8);
    };
    w.store(result(0), w.at(x.f64, out, param), 8);
    if (r.contribs < 2) return;
    LLVMValueRef bad = LLVMConstNull(x.i8);
    if (values[c].slot[1] != kNone32)
      bad = LLVMBuildZExt(b, LLVMBuildFCmp(b, LLVMRealOEQ, result(1), LLVMConstReal(x.f64, 0.0), ""), x.i8, "");
    w.store(bad, w.at(x.i8, refused, param), 1);
  }

  Unit& x;
  const AmirModule& setup;
  const ir::Body& body;
  const std::string& name;
  const uint32_t n, P;  // instructions, parameters
  std::vector<uint32_t> first, level, effects;
  uint32_t levels = 0;
  RollPlan plan;
  std::vector<ClassValues> values;  // per class
};

}  // namespace

LLVMValueRef emitRolledParamSetup(Unit& x, const AmirModule& setup, const std::string& name) {
  constexpr size_t kFewParameters = 128;  // a compact model: its straight-line code is the smaller one
  const bool always = rerolling() == Reroll::All;
  if (rerolling() == Reroll::Off || setup.body.blocks.size() != 1) return nullptr;
  if (setup.params.size() < kFewParameters && !always) return nullptr;
  return RolledParamSetup(x, setup, name).make(always);
}

}  // namespace vams::be
