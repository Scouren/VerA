// The arguments of the system tasks and functions of IEEE 1364-2005 clauses 17 and 18:
// how many there are and what each has to be, and the format strings of the display
// family (17.1.1). Checked once, where the call is bound.
#include "vams/elab/elaborator.h"
#include "vams/elab/eval.h"
#include "vams/lex/lexer.h"
#include "vams/sema/sema.h"
#include "vams/sim/format.h"

namespace vams::elab {

namespace {
struct Arity {
  Sys id;
  uint8_t min, max;  // 255: no limit
};
constexpr uint8_t kMany = 255;
constexpr Arity kArity[] = {
    {Sys::Time, 0, 0},
    {Sys::Stime, 0, 0},
    {Sys::Realtime, 0, 0},
    {Sys::Finish, 0, 1},
    {Sys::Stop, 0, 1},
    {Sys::Monitoron, 0, 0},
    {Sys::Monitoroff, 0, 0},
    {Sys::Fopen, 1, 2},
    {Sys::Fclose, 1, 1},
    {Sys::Fflush, 0, 1},
    {Sys::Fdisplay, 1, kMany},
    {Sys::Fdisplayb, 1, kMany},
    {Sys::Fdisplayo, 1, kMany},
    {Sys::Fdisplayh, 1, kMany},
    {Sys::Fwrite, 1, kMany},
    {Sys::Fwriteb, 1, kMany},
    {Sys::Fwriteo, 1, kMany},
    {Sys::Fwriteh, 1, kMany},
    {Sys::Fstrobe, 1, kMany},
    {Sys::Fstrobeb, 1, kMany},
    {Sys::Fstrobeo, 1, kMany},
    {Sys::Fstrobeh, 1, kMany},
    {Sys::Fmonitor, 1, kMany},
    {Sys::Fmonitorb, 1, kMany},
    {Sys::Fmonitoro, 1, kMany},
    {Sys::Fmonitorh, 1, kMany},
    {Sys::Swrite, 1, kMany},
    {Sys::Swriteb, 1, kMany},
    {Sys::Swriteo, 1, kMany},
    {Sys::Swriteh, 1, kMany},
    {Sys::Sformat, 2, kMany},
    {Sys::Fgetc, 1, 1},
    {Sys::Ungetc, 2, 2},
    {Sys::Fgets, 2, 2},
    {Sys::Fscanf, 2, kMany},
    {Sys::Sscanf, 2, kMany},
    {Sys::Fread, 2, 4},
    {Sys::Ftell, 1, 1},
    {Sys::Fseek, 3, 3},
    {Sys::Rewind, 1, 1},
    {Sys::Feof, 1, 1},
    {Sys::Ferror, 2, 2},
    {Sys::Readmemb, 2, 4},
    {Sys::Readmemh, 2, 4},
    {Sys::Printtimescale, 0, 1},
    {Sys::Timeformat, 0, 4},
    {Sys::Rtoi, 1, 1},
    {Sys::Itor, 1, 1},
    {Sys::Realtobits, 1, 1},
    {Sys::Bitstoreal, 1, 1},
    {Sys::Signed, 1, 1},
    {Sys::Unsigned, 1, 1},
    {Sys::Random, 0, 1},
    {Sys::DistUniform, 3, 3},
    {Sys::DistNormal, 3, 3},
    {Sys::DistExponential, 2, 2},
    {Sys::DistPoisson, 2, 2},
    {Sys::DistChiSquare, 2, 2},
    {Sys::DistT, 2, 2},
    {Sys::DistErlang, 3, 3},
    {Sys::Arandom, 0, 2},
    {Sys::RdistUniform, 3, 4},
    {Sys::RdistNormal, 3, 4},
    {Sys::RdistExponential, 2, 3},
    {Sys::RdistPoisson, 2, 3},
    {Sys::RdistChiSquare, 2, 3},
    {Sys::RdistT, 2, 3},
    {Sys::RdistErlang, 3, 4},
    {Sys::TestPlusargs, 1, 1},
    {Sys::ValuePlusargs, 2, 2},
    {Sys::Clog2, 1, 1},
    {Sys::Ln, 1, 1},
    {Sys::Log10, 1, 1},
    {Sys::Exp, 1, 1},
    {Sys::Sqrt, 1, 1},
    {Sys::Pow, 2, 2},
    {Sys::Floor, 1, 1},
    {Sys::Ceil, 1, 1},
    {Sys::Sin, 1, 1},
    {Sys::Cos, 1, 1},
    {Sys::Tan, 1, 1},
    {Sys::Asin, 1, 1},
    {Sys::Acos, 1, 1},
    {Sys::Atan, 1, 1},
    {Sys::Atan2, 2, 2},
    {Sys::Hypot, 2, 2},
    {Sys::Sinh, 1, 1},
    {Sys::Cosh, 1, 1},
    {Sys::Tanh, 1, 1},
    {Sys::Asinh, 1, 1},
    {Sys::Acosh, 1, 1},
    {Sys::Atanh, 1, 1},
    {Sys::Dumpfile, 0, 1},
    {Sys::Dumpvars, 0, kMany},
    {Sys::Dumpoff, 0, 0},
    {Sys::Dumpon, 0, 0},
    {Sys::Dumpall, 0, 0},
    {Sys::Dumplimit, 1, 1},
    {Sys::Dumpflush, 0, 0},
    {Sys::Dumpports, 0, kMany},
    {Sys::Dumpportsoff, 0, 1},
    {Sys::Dumpportson, 0, 1},
    {Sys::Dumpportsall, 0, 1},
    {Sys::Dumpportsflush, 0, 1},
    {Sys::Dumpportslimit, 1, 2},
    {Sys::QInitialize, 4, 4},
    {Sys::QAdd, 4, 4},
    {Sys::QRemove, 4, 4},
    {Sys::QFull, 2, 2},
    {Sys::QExam, 4, 4},
    {Sys::DriverCount, 1, 1},
    {Sys::DriverState, 2, 2},
    {Sys::DriverStrength, 2, 2},
    {Sys::DriverDelay, 2, 2},
    {Sys::DriverNextState, 2, 2},
    {Sys::DriverNextStrength, 2, 2},
    {Sys::DriverType, 2, 2},
    {Sys::ReceiverCount, 1, 1},
    {Sys::Countdrivers, 1, 6},
    {Sys::Getpattern, 1, 1},
    {Sys::ResetCount, 0, 0},
    {Sys::ResetValue, 0, 0},
    {Sys::Scale, 1, 1},
    {Sys::Input, 1, 1},
    {Sys::Key, 0, 1},
    {Sys::Nokey, 0, 0},
    {Sys::List, 0, 1},
    {Sys::Log, 0, 1},
    {Sys::Nolog, 0, 0},
    {Sys::Reset, 0, 3},
    {Sys::Save, 1, 1},
    {Sys::Incsave, 1, 1},
    {Sys::Restart, 1, 1},
    {Sys::SetScope, 1, 1},
    {Sys::Showscopes, 0, 1},
    {Sys::Showvars, 0, kMany},
    {Sys::Sreadmemb, 4, kMany},
    {Sys::Sreadmemh, 4, kMany},
    {Sys::Abstime, 0, 0},
    {Sys::Ln1p, 1, 1},
    {Sys::Expm1, 1, 1},
};
bool isDisplay(Sys s, uint32_t& first) {
  switch (s) {
    case Sys::Display:
    case Sys::Displayb:
    case Sys::Displayo:
    case Sys::Displayh:
    case Sys::Write:
    case Sys::Writeb:
    case Sys::Writeo:
    case Sys::Writeh:
    case Sys::Strobe:
    case Sys::Strobeb:
    case Sys::Strobeo:
    case Sys::Strobeh:
    case Sys::Monitor:
    case Sys::Monitorb:
    case Sys::Monitoro:
    case Sys::Monitorh: first = 0; return true;
    case Sys::Fdisplay:
    case Sys::Fdisplayb:
    case Sys::Fdisplayo:
    case Sys::Fdisplayh:
    case Sys::Fwrite:
    case Sys::Fwriteb:
    case Sys::Fwriteo:
    case Sys::Fwriteh:
    case Sys::Fstrobe:
    case Sys::Fstrobeb:
    case Sys::Fstrobeo:
    case Sys::Fstrobeh:
    case Sys::Fmonitor:
    case Sys::Fmonitorb:
    case Sys::Fmonitoro:
    case Sys::Fmonitorh:
    case Sys::Swrite:
    case Sys::Swriteb:
    case Sys::Swriteo:
    case Sys::Swriteh: first = 1; return true;
    default: return false;
  }
}
}  // namespace

bool Elaborator::inConnectModule(uint32_t scope) const {
  if (scope >= scopes.size()) return false;
  uint32_t m = scopes[scope].module;
  if (m >= scopes.size() || scopes[m].defNode == 0) return false;
  uint32_t name = ast.mainToken(NodeId(scopes[m].defNode));  // the module's name; its keyword is the token before
  return name > 0 && tokKind(name - 1) == TokenKind::KwConnectmodule;
}

// A variable an output argument can be written to: a reg, integer, time or real (or a
// bit- or part-select or element of one), not a net.
bool Elaborator::isVariableArg(uint32_t expr) const {
  const Expr* e = &exprs[expr];
  while (e->op == EOp::BitSel || e->op == EOp::PartSel || e->op == EOp::IdxPartSel || e->op == EOp::Resize)
    e = &exprs[e->a];
  if (e->op != EOp::Read && e->op != EOp::ReadElem) return false;
  ObjKind k = objects[e->a].kind;
  return k == ObjKind::Var || k == ObjKind::Real;
}

// The format string literal `node`, with escapes replaced; false if it is not one.
bool Elaborator::formatLiteral(uint32_t expr, std::string& out) const {
  const Expr& e = exprs[expr];
  if (e.op != EOp::Const || !(e.flags & EF_String)) return false;
  uint32_t n = unwrap(e.node);
  if (kind(n) != NodeKind::StringLit) return false;
  std::string_view t = tokText(ast.mainToken(NodeId(n)));
  out = unescape(t.substr(1, t.size() >= 2 && t.back() == '"' ? t.size() - 2 : t.size() - 1));
  return true;
}

// Values of type string (Verilog-AMS 3.3) go where a task takes characters: what a format shows, a name, a scanned
// text, and the variable that receives one.
static bool takesString(Sys s, size_t argument) {
  switch (s) {
#define SHOWN(Base)  \
  case Sys::Base:    \
  case Sys::Base##b: \
  case Sys::Base##o: \
  case Sys::Base##h:
    SHOWN(Display) SHOWN(Write) SHOWN(Strobe) SHOWN(Monitor) SHOWN(Swrite) return true;
    SHOWN(Fdisplay) SHOWN(Fwrite) SHOWN(Fstrobe) SHOWN(Fmonitor) return argument > 0;
#undef SHOWN
    case Sys::Sformat:
    case Sys::Fopen:
    case Sys::Sscanf:
    case Sys::TestPlusargs:
    case Sys::ValuePlusargs: return true;
    case Sys::Fscanf: return argument > 0;
    case Sys::Fgets:
    case Sys::Readmemb:
    case Sys::Readmemh:
    case Sys::Dumpfile: return argument == 0;
    case Sys::Timeformat: return argument == 2;
    case Sys::Sreadmemb:
    case Sys::Sreadmemh: return argument >= 3;  // the strings that hold the words (Annex C.10)
    default: return false;
  }
}

// $async$and$array and its like (17.5).
void Elaborator::checkLogicArray(uint32_t node, const std::string& name, const std::vector<uint32_t>& args) {
  auto bad = [&](uint32_t at, const char* why) {
    err(DiagId::DigBadCall, at).arg(name).arg(why);
  };
  if (args.size() != 3)
    return bad(node, "it takes a memory, the input terms and the output terms (IEEE 1364-2005 17.5.1)");
  if (exprs[args[0]].op != EOp::Read || objects[exprs[args[0]].a].dims.size() != 1)
    return bad(exprs[args[0]].node, "the first argument is a memory (IEEE 1364-2005 17.5.1)");
  if (!isVariableArg(args[2]) && !(exprs[args[2]].op == EOp::PartSel && isVariableArg(exprs[args[2]].a)))
    return bad(exprs[args[2]].node, "the output terms are a variable (IEEE 1364-2005 17.5.1)");
  auto descending = [&](uint32_t e) {
    if (exprs[e].op != EOp::Read) return false;
    const Decl& d = objects[exprs[e].a];
    return (d.hasRange && d.range.left > d.range.right) || (!d.dims.empty() && d.dims[0].left > d.dims[0].right);
  };
  for (uint32_t a : args)
    if (descending(a))
      return bad(exprs[a].node,
                 "the memory, the input terms and the output terms of a logic array are declared in ascending order "
                 "(IEEE 1364-2005 17.5.3)");
}

void Elaborator::checkSystemCall(uint32_t node, uint32_t id, const std::vector<uint32_t>& argsIn) {
  Sys s = static_cast<Sys>(id);
  std::string name(kSysTable[id].name);
  std::vector<uint32_t> args = argsIn;
  // `$f()`: one blank argument is no argument.
  if (args.size() == 1 && exprs[args[0]].op == EOp::Empty) args.clear();
  auto bad = [&](uint32_t at, const std::string& why) {
    err(DiagId::DigBadCall, at ? at : node).arg(name).arg(why);
  };
  auto present = [&](size_t i) {
    return i < args.size() && exprs[args[i]].op != EOp::Empty;
  };
  for (const Arity& a : kArity)
    if (a.id == s) {
      if (args.size() < a.min || (a.max != kMany && args.size() > a.max)) {
        std::string want = a.min == a.max   ? std::to_string(a.min)
                           : a.max == kMany ? "at least " + std::to_string(a.min)
                                            : std::to_string(a.min) + " to " + std::to_string(a.max);
        bad(node,
            "it takes " + want + " argument(s), " + std::to_string(args.size()) + " given (IEEE 1364-2005 clause 17)");
        return;
      }
      break;
    }
  auto scopeArg = [&](size_t i, const char* where) {
    if (i < args.size() && (exprs[args[i]].op != EOp::Scope || scopes[exprs[args[i]].a].kind == ScopeKind::Root))
      bad(exprs[args[i]].node,
          std::string("its argument is the name of a module, task, function or named block (IEEE 1364-2005 Annex ") +
              where + ")");
  };
  auto noEffect = [&](const std::string& why) {
    err(DiagId::DigWarning, node).arg("`" + name + "` has no effect: " + why);
  };
  for (size_t i = 0; i < args.size(); ++i)
    if (isString(args[i]) && !takesString(s, i))
      bad(exprs[args[i]].node, "its argument " + std::to_string(i + 1) + " cannot be a string (Verilog-AMS 3.3)");
  auto realArg = [&](size_t i) {
    return present(i) && exprs[args[i]].isReal();
  };
  switch (s) {
    case Sys::Clog2:
      if (realArg(0)) bad(exprs[args[0]].node, "its argument is an integer, not a real (IEEE 1364-2005 17.11.1)");
      return;
    case Sys::Finish:
    case Sys::Stop:
      if (present(0) && isConstExpr(args[0])) {
        Value v = constEval->eval(args[0]);
        int64_t n = 0;
        if (v.isReal || !lv::toInt64(v.v, exprs[args[0]].isSigned(), n) || n < 0 || n > 2)
          err(DiagId::DigWarning, node)
              .arg("`" + name + "`: its argument is 0, 1 or 2 (IEEE 1364-2005 Table 17-12); this one counts as 1");
      }
      return;
    case Sys::Random:
      if (present(0) && !isVariableArg(args[0]))
        bad(exprs[args[0]].node, "the seed is a reg, integer or time variable (IEEE 1364-2005 17.9.1)");
      return;
    case Sys::DistUniform:
    case Sys::DistNormal:
    case Sys::DistExponential:
    case Sys::DistPoisson:
    case Sys::DistChiSquare:
    case Sys::DistT:
    case Sys::DistErlang:
      if (!isVariableArg(args[0]))
        bad(exprs[args[0]].node,
            "the seed is an inout argument: a reg, integer or time variable (IEEE 1364-2005 17.9.2)");
      return;
    case Sys::Arandom:
    case Sys::RdistUniform:
    case Sys::RdistNormal:
    case Sys::RdistExponential:
    case Sys::RdistPoisson:
    case Sys::RdistChiSquare:
    case Sys::RdistT:
    case Sys::RdistErlang:
      if (args.size() > drawArguments(id))
        bad(exprs[args.back()].node, "its type string is only allowed within a paramset (Verilog-AMS 9.13)");
      else if (!args.empty() && (realArg(0) || !(isVariableArg(args[0]) || isConstExpr(args[0]))))
        bad(exprs[args[0]].node,
            "the seed is a reg, integer or time variable, a parameter or an integer constant (Verilog-AMS 9.13)");
      return;
    case Sys::Fopen:
      if (present(1)) {
        std::string t;
        if (formatLiteral(args[1], t)) {
          static const char* const kTypes[] = {"r",   "rb", "w",   "wb",  "a",  "ab",  "r+", "r+b",
                                               "rb+", "w+", "w+b", "wb+", "a+", "a+b", "ab+"};
          bool ok = false;
          for (const char* k : kTypes) ok = ok || t == k;
          if (!ok)
            bad(exprs[args[1]].node,
                "`" + t + "` is not a file type: r, w, a, with b and + (IEEE 1364-2005 Table 17-7)");
        }
      }
      return;
    case Sys::Fread:
      if (exprs[args[0]].op == EOp::Read && objects[exprs[args[0]].a].dims.size() > 1)
        bad(exprs[args[0]].node, "a memory read by `$fread` has one dimension (IEEE 1364-2005 17.2.4.4)");
      return;
    case Sys::Fscanf:
    case Sys::Sscanf:
      for (size_t i = 2; i < args.size(); ++i)
        if (!isVariableArg(args[i]))
          bad(exprs[args[i]].node,
              "the arguments after the format receive values: they are variables (IEEE 1364-2005 17.2.4.3)");
      return;
    case Sys::Fgets:
    case Sys::Ferror:
      if (!isVariableArg(args[s == Sys::Fgets ? 0 : 1]))
        bad(exprs[args[s == Sys::Fgets ? 0 : 1]].node,
            "the string argument receives a value: it is a variable (IEEE 1364-2005 17.2.4)");
      return;
    case Sys::Sformat:
      if (!isVariableArg(args[0]))
        bad(exprs[args[0]].node, "the first argument receives the text: it is a variable (IEEE 1364-2005 17.2.3)");
      if (present(1)) checkFormat(node, name, args, 1, true);
      return;
    case Sys::TestPlusargs:
      if (realArg(0)) bad(exprs[args[0]].node, "the argument is a string (IEEE 1364-2005 17.10.1)");
      return;
    case Sys::ValuePlusargs: {
      std::string f;
      if (formatLiteral(args[0], f)) {
        size_t p = f.find('%');
        bool ok = p != std::string::npos && p + 1 < f.size();
        if (ok) {
          size_t q = p + 1;
          while (q < f.size() && f[q] >= '0' && f[q] <= '9') ++q;
          char c = q < f.size() ? static_cast<char>(f[q] | 0x20) : 0;
          ok = c == 'd' || c == 'o' || c == 'h' || c == 'x' || c == 'b' || c == 'e' || c == 'f' || c == 'g' || c == 's';
        }
        if (!ok)
          bad(exprs[args[0]].node,
              "the format names one conversion of %d %o %h %b %e %f %g %s (IEEE 1364-2005 17.10.2)");
      }
      if (!isVariableArg(args[1]))
        bad(exprs[args[1]].node, "the second argument receives the value: it is a variable (IEEE 1364-2005 17.10.2)");
      return;
    }
    case Sys::Timeformat: {
      Value v;
      if (present(0) && isConstExpr(args[0])) {
        v = constEval->eval(args[0]);
        int64_t u = 0;
        if (!v.isReal && lv::toInt64(v.v, exprs[args[0]].isSigned(), u) && (u > 0 || u < -15))
          bad(exprs[args[0]].node, "the units are a power of ten from 0 (1 s) to -15 (1 fs) (IEEE 1364-2005 17.3.2)");
      }
      return;
    }
    case Sys::QInitialize:
    case Sys::QAdd:
    case Sys::QExam:
    case Sys::QRemove:
    case Sys::QFull: {
      // The status (and $q_remove's job and inform ids, $q_exam's value) are outputs (17.6).
      size_t last = args.size() - 1;
      for (size_t i = 0; i < args.size(); ++i) {
        bool output = i == last || (s == Sys::QRemove && i >= 1) || (s == Sys::QExam && i == 2);
        if (output && !isVariableArg(args[i]))
          bad(exprs[args[i]].node, "this argument receives a value: it is a variable (IEEE 1364-2005 17.6)");
      }
      return;
    }
    case Sys::Dumpports: {
      // 18.3.1: module instances, each once, then the file name.
      size_t scopesEnd = args.size();
      if (!args.empty() && exprs[args.back()].op != EOp::Scope) --scopesEnd;
      for (size_t i = 0; i < scopesEnd; ++i) {
        const Expr& e = exprs[args[i]];
        if (e.op == EOp::Empty) continue;
        if (e.op != EOp::Scope || scopes[e.a].kind != ScopeKind::Module) {
          bad(e.node, "the scope list names module instances (IEEE 1364-2005 18.3.1)");
          return;
        }
        for (size_t k = 0; k < i; ++k)
          if (exprs[args[k]].op == EOp::Scope && exprs[args[k]].a == e.a) {
            bad(e.node, "each module instance of the scope list is unique (IEEE 1364-2005 18.3.1)");
            return;
          }
      }
      return;
    }
    // ---- Annex C (informative)
    case Sys::Countdrivers: {
      const Expr& e = exprs[args[0]];
      bool net = false;
      if (e.op == EOp::Read)
        net = objects[e.a].kind == ObjKind::Net && objects[e.a].width == 1 && objects[e.a].dims.empty();
      else if (e.op == EOp::BitSel)
        net = exprs[e.a].op == EOp::Read && objects[exprs[e.a].a].kind == ObjKind::Net;
      if (!net)
        bad(e.node, "its first argument is a scalar net or a bit-select of a vector net (IEEE 1364-2005 Annex C.1)");
      for (size_t i = 1; i < args.size(); ++i)
        if (present(i) && !isVariableArg(args[i]))
          bad(exprs[args[i]].node, "this argument receives a value: it is a variable (IEEE 1364-2005 Annex C.1)");
      return;
    }
    case Sys::Getpattern:
      if (!getpatternAllowed)
        bad(node,
            "it is written only as the right-hand side of a continuous assignment to a concatenation of scalar nets "
            "(IEEE 1364-2005 Annex C.2)");
      else if (exprs[args[0]].op != EOp::ReadElem)
        bad(exprs[args[0]].node, "its argument is an element of a memory (IEEE 1364-2005 Annex C.2)");
      return;
    case Sys::Scale:
      if (!present(0) || (exprs[args[0]].op == EOp::Read && objects[exprs[args[0]].a].kind == ObjKind::Event))
        bad(node, "its argument is the name of a time value (IEEE 1364-2005 Annex C.9)");
      return;
    case Sys::List: scopeArg(0, "C.5"); return;
    case Sys::SetScope:
      if (args.empty() || !present(0))
        bad(node, "its argument is the name of a module, task, function or named block (IEEE 1364-2005 Annex C.10)");
      else
        scopeArg(0, "C.10");
      return;
    case Sys::Showvars:
      for (uint32_t a : args) {
        const Expr* e = &exprs[a];
        while (e->op == EOp::BitSel || e->op == EOp::PartSel || e->op == EOp::IdxPartSel || e->op == EOp::Resize)
          e = &exprs[e->a];
        if (e->op != EOp::Read && e->op != EOp::ReadElem)
          bad(exprs[a].node, "its arguments name variables and nets (IEEE 1364-2005 Annex C.12)");
      }
      return;
    case Sys::Sreadmemb:
    case Sys::Sreadmemh:
      if (exprs[args[0]].op != EOp::Read || objects[exprs[args[0]].a].dims.size() != 1)
        bad(exprs[args[0]].node, "its first argument is a memory (IEEE 1364-2005 Annex C.13)");
      for (size_t i = 1; i < args.size(); ++i)
        if (!present(i))
          bad(node,
              "the start address, the finish address and at least one string are given (IEEE 1364-2005 Annex C.13)");
      return;
    case Sys::Input: noEffect("a batch run reads no commands (IEEE 1364-2005 Annex C.3)"); return;
    case Sys::Key:
    case Sys::Nokey:
      noEffect("a batch run reads no commands, so there is no key file (IEEE 1364-2005 Annex C.4)");
      return;
    case Sys::Save:
    case Sys::Incsave: noEffect("this simulator does not save the state of a run (IEEE 1364-2005 Annex C.8)"); return;
    case Sys::Restart:
      err(DiagId::DigWarning, node)
          .arg(
              "`$restart` is not supported: there is no saved state to load; the run ends with an error if it gets "
              "here (IEEE 1364-2005 Annex C.8)");
      return;
    case Sys::Dumpvars:
      if (!args.empty() &&
          (exprs[args[0]].op == EOp::Scope || exprs[args[0]].op == EOp::Empty || exprs[args[0]].isReal()))
        bad(exprs[args[0]].node,
            "the first argument is the number of levels to dump; modules and variables follow it (IEEE 1364-2005 "
            "18.1.2)");
      for (size_t i = 1; i < args.size(); ++i) {
        const Expr& e = exprs[args[i]];
        if (e.op == EOp::Scope) continue;
        if (e.op == EOp::Read && objects[e.a].dims.empty()) continue;
        bad(e.node,
            "each argument after the levels names a module instance or a whole variable (IEEE 1364-2005 18.1.2)");
      }
      return;
    default: break;
  }
  if (id >= static_cast<uint32_t>(Sys::PlaSyncAndArray) && id <= static_cast<uint32_t>(Sys::PlaAsyncNorPlane))
    return checkLogicArray(node, name, args);
  uint32_t first = 0;
  if (isDisplay(s, first)) {
    if (first == 1 && args.empty()) {
      bad(node, "the first argument is a descriptor (IEEE 1364-2005 17.2.2)");
      return;
    }
    bool sw = s == Sys::Swrite || s == Sys::Swriteb || s == Sys::Swriteo || s == Sys::Swriteh;
    if (sw && !isVariableArg(args[0]))
      bad(exprs[args[0]].node, "the first argument receives the text: it is a variable (IEEE 1364-2005 17.2.3)");
    checkFormat(node, name, args, first, false);
  }
}

// The format strings among `args` from `first` on (17.1.1): every conversion has an
// argument, a width only where a width means something, `%` not at the end.
void Elaborator::checkFormat(uint32_t node, const std::string& name, const std::vector<uint32_t>& args, size_t first,
                             bool single) {
  auto bad = [&](uint32_t at, const std::string& why) {
    err(DiagId::DigBadCall, at ? at : node).arg(name).arg(why);
  };
  size_t i = first;
  while (i < args.size()) {
    std::string f;
    if (!formatLiteral(args[i], f)) {
      ++i;
      if (single) return;
      continue;
    }
    uint32_t at = exprs[args[i]].node;
    ++i;
    for (size_t k = 0; k < f.size(); ++k) {
      if (f[k] != '%') continue;
      ++k;
      if (k >= f.size()) {
        bad(at, "the format ends with an unterminated `%` (IEEE 1364-2005 17.1.1.2)");
        return;
      }
      bool flags = false, width = false, wide = false;
      while (k < f.size() && (f[k] == '-' || f[k] == '+' || f[k] == ' ' || f[k] == '#')) flags = true, ++k;
      while (k < f.size() && ((f[k] >= '0' && f[k] <= '9') || f[k] == '.')) {
        width = true;
        if (f[k] == '.')
          ++k;
        else
          wide |= fieldWidth(f, k) > kMaxFieldWidth;
      }
      if (wide) {
        bad(at, "a field is at most " + std::to_string(kMaxFieldWidth) + " characters wide");
        return;
      }
      if (k >= f.size()) {
        bad(at, "the format ends inside a conversion (IEEE 1364-2005 17.1.1.2)");
        return;
      }
      char c = static_cast<char>(f[k] >= 'A' && f[k] <= 'Z' ? f[k] - 'A' + 'a' : f[k]);
      if (c == '%') {
        if (flags || width) bad(at, "`%%` takes no width (IEEE 1364-2005 17.1.1.2)");
        continue;
      }
      bool real = c == 'e' || c == 'f' || c == 'g';
      if (flags && !real) {
        bad(at, std::string("the C flags (`-`, `+`, `#`, space) belong to real conversions, not to `%") + f[k] +
                    "` (IEEE 1364-2005 17.1.1.3)");
        return;
      }
      if (c == 'm' || c == 'l') continue;  // no argument
      static const std::string_view kKnown = "hxdobcsvtuzefg";
      if (kKnown.find(c) == std::string_view::npos && !(c == 'r' && elabOptions.analogMath)) {  // %r: Verilog-AMS 9.4.7
        bad(at, std::string("`%") + f[k] + "` is not a conversion (IEEE 1364-2005 Tables 17-1 and 17-2)");
        return;
      }
      if (i >= args.size()) {
        bad(at, std::string("the conversion `%") + f[k] + "` has no argument (IEEE 1364-2005 17.1.1.2)");
        return;
      }
      if (c == 'v' && exprs[args[i]].op != EOp::Empty && exprs[args[i]].width != 1)
        bad(exprs[args[i]].node, "`%v` shows the strength of a scalar net or of one bit (IEEE 1364-2005 17.1.1.5)");
      ++i;
    }
    if (single) return;
  }
}

}  // namespace vams::elab
