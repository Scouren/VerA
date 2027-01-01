// The digital simulator: the system tasks and functions of IEEE 1364-2005 Annex C (informative)
// that mean something in a batch run. The others are refused or warned about when the design is
// checked (src/elab/systf_check.cpp).
#include "vams/dig/kernel.h"

namespace vams::dig {

namespace {
std::string rangeText(const elab::Dim& d) {
  return "[" + std::to_string(d.left) + ":" + std::to_string(d.right) + "]";
}

std::string typeText(const Object& o) {
  static const char* const kNets[] = {"wire", "wire",  "tri",    "tri0",    "tri1",    "wand", "triand",
                                      "wor",  "trior", "trireg", "supply0", "supply1", "uwire"};
  if (o.kind == ObjKind::Event) return "event";
  if (o.kind == ObjKind::Real) return o.var == elab::VarType::Realtime ? "realtime" : "real";
  std::string t;
  if (o.kind == ObjKind::Net)
    t = kNets[static_cast<size_t>(o.net)];
  else
    t = o.var == elab::VarType::Integer ? "integer" : o.var == elab::VarType::Time ? "time" : "reg";
  if (o.isSigned && t != "integer") t += " signed";
  if (o.hasRange) t += " " + rangeText(o.range);
  return t;
}

const char* kindText(ScopeKind k) {
  switch (k) {
    case ScopeKind::Task: return "task";
    case ScopeKind::Function: return "function";
    case ScopeKind::GenBlock: return "generate block";
    default: return "named block";
  }
}
}  // namespace

// C.7: every activity and event goes with this run; the host starts another one.
bool Kernel::resetRun(int32_t stop, int32_t value, int32_t diagnostics, uint32_t scope) {
  if (!restartable) return false;
  if (diagnostics != 0) {
    char t[64];
    std::snprintf(t, sizeof t, "%.15g", scaledTime(scope));
    fio.write(1, "$reset in " + scopes[scope].path + " at time " + t + "\n");
  }
  if (stop == 0) {  // interactive mode follows the reset: a batch run has none and ends, as at $stop
    finished = true;
    endText = "$reset in " + scopes[scope].path +
              " with stop_value 0: a batch run has no interactive mode to enter and ends (a nonzero value starts the "
              "simulation again)\n";
    if (vpiOn) vpiStopped();
    return true;
  }
  if (vpiOn && !vpiResetting()) return false;
  reset.requested = true;
  reset.next = value;
  finished = true;
  return true;
}

void Kernel::showVariable(uint32_t obj, std::string& text) {
  const Object& o = objects[obj];
  std::string line = "  " + std::string(symText(o.name));
  line += std::string(line.size() < 18 ? 18 - line.size() : 1, ' ') + typeText(o);
  for (const elab::Dim& d : o.dims) line += " " + rangeText(d);
  if (o.dims.empty() && o.kind != ObjKind::Event && !o.isAuto) {
    line += std::string(line.size() < 40 ? 40 - line.size() : 1, ' ');
    if (o.kind == ObjKind::Real) {
      char t[64];
      std::snprintf(t, sizeof t, "%g", objReal(rep(obj), 0));
      line += t;
    } else {
      const LogicVec& v = objVal(rep(obj), 0);
      int64_t i = 0;
      if (o.kind == ObjKind::Var && o.var != elab::VarType::Reg && lv::toInt64(v, o.isSigned, i)) {
        line += std::to_string(i);
      } else {
        line += std::to_string(v.width()) + "'b";
        for (uint32_t b = v.width(); b-- > 0;) line += "01zx"[static_cast<size_t>(v.bit(b))];
      }
    }
  }
  text += line + "\n";
}

// C.1: is the net forced, and how many of its drivers are at 0, 1 or x (one at z drives nothing).
Value Kernel::countDrivers(const Expr& e) {
  uint32_t n = extra[e.b];
  auto arg = [&](uint32_t i) {
    return extra[e.b + 1 + i];
  };
  const Expr& target = exprs[arg(0)];
  uint32_t obj = target.op == EOp::Read ? target.a : exprs[target.a].a;
  int64_t bit = 0;
  Value r;
  r.v = LogicVec(32);
  int32_t counts[5] = {};  // forced, 01x, 0, 1, x
  if (target.op == EOp::BitSel) {
    int64_t index = 0;
    bit = evalInt(target.b, index) ? objects[obj].range.offset(index) : -1;
  }
  uint32_t net = rep(obj);
  if (bit >= 0 && bit < int64_t(objects[net].width)) {
    if (auto it = objOverrides.find(net); it != objOverrides.end())
      for (uint32_t id : it->second) {
        const OverrideRt& ov = overrides[id];
        if (ov.force && ov.elem == 0 && bit >= ov.lo && bit < int64_t(ov.lo) + ov.width) counts[0] = 1;
      }
    if (net < objDrivers.size())
      for (uint32_t di : objDrivers[net]) {
        const Driver& d = drivers[di];
        int64_t at = bit - d.lo;
        if (d.elem != 0 || at < 0 || at >= int64_t(d.width)) continue;
        switch (driven(di).bit(static_cast<uint32_t>(at))) {
          case Bit::Zero: ++counts[2]; break;
          case Bit::One: ++counts[3]; break;
          case Bit::X: ++counts[4]; break;
          default: continue;
        }
        ++counts[1];
      }
  }
  for (uint32_t i = 1; i < n && i <= 5; ++i)
    if (exprs[arg(i)].op != EOp::Empty) {
      Value v;
      v.v = LogicVec::fromInt(32, counts[i - 1]);
      assignToArg(arg(i), v);
    }
  r.v = LogicVec::fromInt(32, counts[1] > 1);
  return r;
}

bool Kernel::annexTask(const Instr& in) {
  uint32_t n = extra[in.b];
  auto arg = [&](uint32_t i) {
    return extra[in.b + 1 + i];
  };
  auto present = [&](uint32_t i) {
    return i < n && exprs[arg(i)].op != EOp::Empty;
  };
  auto intArg = [&](uint32_t i) -> int32_t {
    int64_t v = 0;
    return present(i) && evalInt(arg(i), v) ? static_cast<int32_t>(v) : 0;
  };
  switch (static_cast<Sys>(in.a)) {
    case Sys::Reset:
      if (!resetRun(intArg(0), intArg(1), intArg(2), in.scope))
        runTimeError(in.node, "`$reset` restarts only a digital design run on its own (IEEE 1364-2005 Annex C.7)");
      return true;
    case Sys::Restart: restartFrom(in.node, stringArg(arg(0))); return true;
    case Sys::Save:
    case Sys::Incsave:
      ++saves;
      if (replay)
        replaySave(in.node, stringArg(arg(0)), static_cast<Sys>(in.a) == Sys::Incsave);
      else
        saveState(in.node, stringArg(arg(0)), static_cast<Sys>(in.a) == Sys::Incsave);
      return true;
    case Sys::Input:
    case Sys::Key:
    case Sys::Nokey:  // warned about when the design was checked
      return true;
    case Sys::Log: {
      std::string name = present(0) ? stringArg(arg(0)) : std::string();
      if (!fio.startLog(present(0) ? &name : nullptr))
        runTimeWarning(in.node, "`$log`: cannot open `" + fio.logName + "`");
      return true;
    }
    case Sys::Nolog: fio.logging = false; return true;
    case Sys::SetScope: interactiveScope = exprs[arg(0)].a; return true;
    case Sys::List: {
      uint32_t scope = present(0) ? exprs[arg(0)].a : currentScope();
      fio.write(1, "Listing of " + scopes[scope].path + ":\n" + scopeText(scope));
      return true;
    }
    case Sys::Showscopes: {
      bool deep = intArg(0) != 0;
      uint32_t top = currentScope();
      std::string text = "Scopes " + std::string(deep ? "in and below " : "in ") + scopes[top].path + ":\n";
      auto show = [&](auto&& self, uint32_t s) -> void {
        for (uint32_t c : scopes[s].children) {
          const Scope& sc = scopes[c];
          text += "  " + sc.path + " (" +
                  (sc.kind == ScopeKind::Module ? "module " + std::string(symText(sc.moduleName))
                                                : std::string(kindText(sc.kind))) +
                  ")\n";
          if (deep) self(self, c);
        }
      };
      show(show, top);
      fio.write(1, text);
      return true;
    }
    case Sys::Showvars: {
      std::string text;
      if (n == 0 || (n == 1 && !present(0))) {
        uint32_t scope = currentScope();
        text = "Variables of " + scopes[scope].path + ":\n";
        for (uint32_t i = 0; i < objects.size(); ++i)
          if (objects[i].scope == scope && objects[i].node != 0) showVariable(i, text);
      }
      for (uint32_t i = 0; i < n; ++i) {
        if (!present(i)) continue;
        const Expr* e = &exprs[arg(i)];  // a select shows its whole variable
        while (e->op != EOp::Read && e->op != EOp::ReadElem) e = &exprs[e->a];
        text += "Variable of " + scopes[objects[e->a].scope].path + ":\n";
        showVariable(e->a, text);
      }
      fio.write(1, text);
      return true;
    }
    case Sys::Sreadmemb:
    case Sys::Sreadmemh: readmem(in, static_cast<Sys>(in.a) == Sys::Sreadmemh, true); return true;
    default: return false;
  }
}

}  // namespace vams::dig
