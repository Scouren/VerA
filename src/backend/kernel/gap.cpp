// What the kernels can compile, and what of the run-time library a module needs: questions about a module, asked before and while
// its kernels are made.
#include <algorithm>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "../../../runtime/vams_model.h"
#include "../../ir/domain.h"
#include "vams/ir/runtime_calls.h"
#include "deps.h"

namespace vams::be {

// A calln the kernels compute: pure, or from the point and the run-time library.
static bool cfgCallN(Builtin b) {
  if (isPureMath(b)) return true;
  switch (b) {
    case Builtin::Vt:
    case Builtin::Temperature:
    case Builtin::Abstime:
    case Builtin::Realtime:
    case Builtin::Mfactor:
    case Builtin::Hflip:
    case Builtin::Vflip:
    case Builtin::Xposition:
    case Builtin::Yposition:
    case Builtin::Angle:
    case Builtin::AcStim:
    case Builtin::WhiteNoise:
    case Builtin::FlickerNoise:
    case Builtin::Analysis:
    case Builtin::Simparam:
    case Builtin::SimparamStr:
    case Builtin::ParamGiven:
    case Builtin::PortConnected:
    case Builtin::AnalogInitial:
    case Builtin::AnalogNodeAlias:  // what the flattener did not resolve: 0 (the interpreter's callN)
    case Builtin::AnalogPortAlias:
    case Builtin::NoiseTable:  // 0 in every large-signal analysis (analog3: a generator for AmirDevice::noise)
    case Builtin::NoiseTableLog: return true;
    default: return false;
  }
}

bool callNNeedsEnv(Builtin b) {
  switch (b) {
    case Builtin::Mfactor:
    case Builtin::AcStim:
    case Builtin::WhiteNoise:
    case Builtin::FlickerNoise:
    case Builtin::Analysis:
    case Builtin::Simparam:
    case Builtin::SimparamStr:
    case Builtin::ParamGiven:
    case Builtin::PortConnected:
    case Builtin::KnownBits:  // an x or z bit read is an error of the run (LRM 7.3.2)
    case Builtin::AnalogInitial: return true;
    default: return false;
  }
}

// A callop the kernels compile: an operator or event of the run-time library, an
// initial/final step test, ddx along a known unknown, a function with an effect.
static bool cfgCallOp(const AmirModule& m, const ir::Inst& in) {
  Builtin b = static_cast<Builtin>(in.a);
  if (b == Builtin::InitialStep || b == Builtin::FinalStep || b == Builtin::TableModel) return true;
  if (b == Builtin::Ddx) {  // argument 1: the index of the unknown, a constant
    uint32_t second = in.b == kNone32 ? kNone32 : m.body.insts[in.b].b;
    if (second == kNone32) return false;
    uint32_t v = m.body.insts[second].a;
    return v != kNone32 && static_cast<AOp>(m.body.insts[v].op) == AOp::Const;
  }
  if (info(b).cls == BuiltinClass::Impure) {
    RuntimeFn fn = runtimeFn(b);
    return b == Builtin::ScanItem || fn.fn || fn.strFn;
  }
  return runtimeOp(b).fn != nullptr;
}

// The ops a value of Type::Long (a 64-bit integer, its bits in the double slot) may come
// from: the arithmetic, comparison, logic and bitwise ops (CfgFn::
// longArith), and what only moves the slot.
static bool cfgLongOp(AOp op) {
  switch (op) {
    case AOp::Const:
    case AOp::Param:
    case AOp::ParamIn:
    case AOp::Select:
    case AOp::Phi:
    case AOp::Arg:
    case AOp::Load:
    case AOp::Neg:
    case AOp::LogNot:
    case AOp::BitNot:
    case AOp::Add:
    case AOp::Sub:
    case AOp::Mul:
    case AOp::Div:
    case AOp::Mod:
    case AOp::Pow:
    case AOp::CmpLt:
    case AOp::CmpLe:
    case AOp::CmpGt:
    case AOp::CmpGe:
    case AOp::CmpEq:
    case AOp::CmpNe:
    case AOp::LogAnd:
    case AOp::LogOr:
    case AOp::BitAnd:
    case AOp::BitOr:
    case AOp::BitXor:
    case AOp::Shl:
    case AOp::LShr:
    case AOp::AShr:
    case AOp::UDiv:
    case AOp::UMod:
    case AOp::Cvt:
    case AOp::Bitcast: return true;
    default: return false;
  }
}

uint32_t constantIndex(const AmirModule& m, const ir::Inst& in) {
  const std::vector<uint32_t> cells = argCellsOf(m, in);
  if (cells.empty() || m.body.insts[cells[0]].a == kNone32) return kNone32;
  const ir::Inst& v = m.body.insts[m.body.insts[cells[0]].a];
  return static_cast<AOp>(v.op) == AOp::Const && v.type != Type::String ? static_cast<uint32_t>(m.consts[v.a])
                                                                        : kNone32;
}

std::optional<std::vector<uint32_t>> cfgGiven(const AmirModule& m) {
  std::vector<uint32_t> given;
  for (const ir::Inst& in : m.body.insts) {
    if (static_cast<AOp>(in.op) != AOp::CallN || static_cast<Builtin>(in.a) != Builtin::ParamGiven) continue;
    const uint32_t k = constantIndex(m, in);
    if (k == kNone32) return std::nullopt;
    if (!std::ranges::contains(given, k)) given.push_back(k);
  }
  return given;
}

// $simparam("name", number): the simulator's table answers it, with the default where that has no such name.
static bool numberWithDefault(const AmirModule& m, const ir::Inst& in) {
  const std::vector<uint32_t> cells = argCellsOf(m, in);
  if (cells.size() < 2 || constantText(m, cells[0]).value_or("iteration") == "iteration") return false;
  const ir::Inst& second = m.body.insts[cells[1]];
  return second.a != kNone32 && second.type != Type::Long && second.type != Type::String &&
         !(second.c != kNone32 && (second.c & argclass::kNull));
}

CfgEnvUse cfgEnvUse(const AmirModule& m, bool skipSysTasks) {
  CfgEnvUse use;
  for (const ir::Inst& in : m.body.insts) {
    const AOp op = static_cast<AOp>(in.op);
    if (op == AOp::SysTask && !skipSysTasks && !(in.flags & ir::kToldLater)) use.ctx = true;
    if (op != AOp::CallOp && op != AOp::CallN) continue;
    const Builtin b = static_cast<Builtin>(in.a);
    if (b == Builtin::Ddx || b == Builtin::Limit) continue;
    if (op == AOp::CallOp) {
      if (info(b).cls == BuiltinClass::Impure) use.ctx = true;
      if (runtimeOp(b).fn || b == Builtin::TableModel) use.ops = true;
      if (b == Builtin::TableModel) use.ctx = true;
      use.step = true;
    } else {
      if (b == Builtin::Simparam && numberWithDefault(m, in))
        use.numbers = true;
      else if (b == Builtin::Simparam || b == Builtin::SimparamStr)
        use.ctx = true;
      if (b == Builtin::Analysis || b == Builtin::AnalogInitial || b == Builtin::AcStim || b == Builtin::KnownBits)
        use.step = true;
    }
  }
  if (use.ctx || use.ops) use.step = true;
  return use;
}

std::vector<std::string> cfgSimparams(const AmirModule& m) {
  std::vector<std::string> names;
  for (const ir::Inst& in : m.body.insts) {
    if ((static_cast<AOp>(in.op) != AOp::CallN && static_cast<AOp>(in.op) != AOp::CallOp) ||
        static_cast<Builtin>(in.a) != Builtin::Simparam)
      continue;
    const std::vector<uint32_t> cells = argCellsOf(m, in);
    std::string name = cells.empty() ? std::string() : constantText(m, cells[0]).value_or("");
    if (name != "iteration" && !std::ranges::contains(names, name)) names.push_back(std::move(name));
  }
  return names;
}

// What a GPU's kernel cannot do of the run-time library's work: the construct as a diagnostic
// names it, or nothing. `needsEnv` is set for what reads vams_lane_env.
std::string cfgDeviceGap(const AmirModule& m, const ir::Inst& in, bool& needsEnv) {
  auto constantNames = [&](size_t count) {
    const std::vector<uint32_t> cells = argCellsOf(m, in);
    for (size_t k = 0; k < cells.size() && k < count; ++k)
      if (!constantText(m, cells[k])) return false;
    return true;
  };
  const AOp op = static_cast<AOp>(in.op);
  if (op == AOp::SysTask) {
    const SysTask t = static_cast<SysTask>(in.a);
    const SysTaskKind kind = info(t).kind;
    return kind == SysTaskKind::FileDisplay || kind == SysTaskKind::FileControl
               ? "`" + std::string(info(t).spelling) + "`"
               : std::string();
  }
  const Builtin bi = static_cast<Builtin>(in.a);
  const std::string name = "`" + std::string(info(bi).spelling) + "`";
  if (op == AOp::CallN && !callNNeedsEnv(bi)) return {};
  switch (bi) {
    case Builtin::Ddx: return {};
    case Builtin::WhiteNoise:  // a column of the node form each: written to arrays, if the caller has any
    case Builtin::FlickerNoise:
    case Builtin::AcStim: return {};
    case Builtin::Analysis:
    case Builtin::InitialStep:
    case Builtin::FinalStep:
      needsEnv = true;
      return constantNames(~size_t(0)) ? "" : name + " with a name that is not constant";
    case Builtin::Simparam: needsEnv = true; return constantNames(1) ? "" : name + " with a name that is not constant";
    case Builtin::Limit:
    case Builtin::Mfactor:
    case Builtin::ParamGiven:
    case Builtin::PortConnected:
    case Builtin::AnalogInitial: needsEnv = true; return {};
    default: return name;
  }
}

}  // namespace vams::be

namespace vams {

using namespace be;

std::string cfgKernelGap(const AmirModule& m, bool skipSysTasks, bool pointForm) {
  (void)pointForm;  // the point form and the node form compile the same modules
  for (const ir::Inst& inst : m.body.insts) {
    AOp op = static_cast<AOp>(inst.op);
    switch (op) {
      case AOp::SysTask:
        if (!skipSysTasks && !runtimeTask(static_cast<SysTask>(inst.a)).fn)
          return "system task `" + std::string(kSysTasks[inst.a].spelling) + "`";
        break;
      case AOp::CallOp:
        if (!cfgCallOp(m, inst)) return "`" + std::string(kBuiltins[inst.a].spelling) + "`";
        break;
      case AOp::CallN:
        if (!cfgCallN(static_cast<Builtin>(inst.a))) return "`" + std::string(kBuiltins[inst.a].spelling) + "`";
        break;
      case AOp::Shl:  // Type::Long (analog3; lang-analog.md "For the back end"): CfgFn::longArith
      case AOp::LShr:
      case AOp::AShr:
      case AOp::UDiv:
      case AOp::UMod:
      case AOp::Cvt:
      case AOp::Bitcast: break;
      default:
        if (inst.type == Type::Long && !cfgLongOp(op))
          return "a 64-bit integer value computed by `" + std::string(kAmirOps[inst.op].mnemonic) + "`";
        // Strings are compiled as (pointer, length) values where they come from a
        // constant or the run-time library and go to it, are chosen or compared.
        if (inst.type == Type::String && op != AOp::Const && op != AOp::Arg && op != AOp::Select && op != AOp::Phi &&
            op != AOp::Param && op != AOp::ParamIn && op != AOp::Load)
          return "a string value computed by `" + std::string(kAmirOps[inst.op].mnemonic) + "`";
        break;
    }
  }
  return {};
}

bool cfgNeedsEnv(const AmirModule& m, bool skipSysTasks) {
  if (amirDomainChecks(m)) return true;
  for (const ir::Inst& inst : m.body.insts) {
    switch (static_cast<AOp>(inst.op)) {
      case AOp::Param:  // a string parameter's text comes from vams_env.param_text
        if (inst.type == Type::String) return true;
        break;
      case AOp::SysTask:
        if (!skipSysTasks) return true;
        break;
      case AOp::CallOp:
        if (static_cast<Builtin>(inst.a) != Builtin::Ddx) return true;
        break;
      case AOp::CallN:
        if (callNNeedsEnv(static_cast<Builtin>(inst.a))) return true;
        break;
      default: break;
    }
  }
  return false;
}

}  // namespace vams
