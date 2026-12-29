// The digital VPI host (digital_vpi.h). Expressions as text: vpiDecompile and names of expressions.
#include "digital_vpi.h"

namespace vams::dig {

// 26.6.26 b: a functionally equivalent expression with a blank on each side of an operator, and
// parentheses only where the precedence needs them (Table 5-4).
int Sim::VpiHost::precedence(TK op) {
  switch (op) {
    case TK::StarStar: return 12;
    case TK::Star:
    case TK::Slash:
    case TK::Percent: return 11;
    case TK::Plus:
    case TK::Minus: return 10;
    case TK::Shl:
    case TK::Shr:
    case TK::AShl:
    case TK::AShr: return 9;
    case TK::Lt:
    case TK::Le:
    case TK::Gt:
    case TK::Ge: return 8;
    case TK::EqEq:
    case TK::NotEq:
    case TK::CaseEq:
    case TK::CaseNe: return 7;
    case TK::Amp: return 6;
    case TK::Caret:
    case TK::TildeCaret:
    case TK::CaretTilde: return 5;
    case TK::Pipe: return 4;
    case TK::AndAnd: return 3;
    case TK::OrOr: return 2;
    default: return 0;
  }
}

// least: the weakest operator that needs no parentheses here
std::string Sim::VpiHost::decompile(uint32_t node, int least) const {
  node = s.unwrap(node);
  const NodeId n(node);
  auto child = [&](uint32_t c, int l = 0) {
    return decompile(c, l);
  };
  auto wrap = [&](std::string t, int prec) {
    return prec < least ? "(" + t + ")" : t;
  };
  switch (s.kind(node)) {
    case NodeKind::Binary: {
      const int p = precedence(s.tokKind(s.ast.mainToken(n)));
      if (!p) return sourceText(node);
      return wrap(
          child(s.ast.lhs(n), p) + " " + std::string(s.tokText(s.ast.mainToken(n))) + " " + child(s.ast.rhs(n), p + 1),
          p);
    }
    case NodeKind::Unary: {
      std::string t = child(s.ast.lhs(n), 14);
      const std::string op(s.tokText(s.ast.mainToken(n)));
      return wrap(op + (!t.empty() && std::string_view("&|~^+-!").find(t[0]) != std::string_view::npos ? " " : "") + t,
                  13);
    }
    case NodeKind::Ternary:
      return wrap(child(s.ast.lhs(n), 2) + " ? " + child(s.ast.pairFirst(s.ast.rhs(n)).v, 1) + " : " +
                      child(s.ast.pairSecond(s.ast.rhs(n)).v, 1),
                  1);
    case NodeKind::Concat: {
      std::string t;
      for (uint32_t c : s.ast.list(n)) t += (t.empty() ? "" : ", ") + child(c);
      return "{" + t + "}";
    }
    case NodeKind::Replicate: return "{" + child(s.ast.lhs(n)) + child(s.ast.rhs(n)) + "}";
    case NodeKind::Index: return child(s.ast.lhs(n)) + "[" + child(s.ast.rhs(n)) + "]";
    case NodeKind::RangeSelect: {
      const std::string op(s.tokText(s.ast.mainToken(n)));
      return child(s.ast.lhs(n)) + "[" + child(s.ast.pairFirst(s.ast.rhs(n)).v) + (op == ":" ? op : " " + op + " ") +
             child(s.ast.pairSecond(s.ast.rhs(n)).v) + "]";
    }
    case NodeKind::Call: {
      std::string t;
      bool first = true;
      for (uint32_t c : s.ast.list(n)) {
        t += (first ? "" : ", ") + (s.kind(c) == NodeKind::EmptyArg ? std::string() : child(c));
        first = false;
      }
      const std::string name(s.tokText(s.ast.mainToken(n)));
      return first && name[0] == '$' ? name : name + "(" + t + ")";
    }
    default: return sourceText(node);
  }
}

bool Sim::VpiHost::exprStr(int32_t prop, Obj* o, std::string& out) {
  const bool listOp = o->type == vpiOperation && o->c != kExpr;
  if (listOp && prop == vpiDecompile && o->c != kEdge && o->c != kEventOr) {
    std::vector<Obj*> parts;
    if (o->c == kPrimPorts)
      passIterate(vpiOperand, o, parts);
    else
      operands(o, parts);
    out.clear();
    for (Obj* x : parts) {
      std::string t;
      if (x && isObject(x))
        getStr(vpiName, x, t);
      else if (x)
        getStr(vpiDecompile, x, t);
      out += (out.empty() ? "" : ", ") + t;
    }
    out = o->c == kTargetConcat ? "{" + out + "}" : "(" + out + ")";
    V().clearError();
    return true;
  }
  uint32_t node = o->c == kEdge || o->c == kEventOr ? static_cast<uint32_t>(o->a) : listOp ? 0 : s.exprs[o->a].node;
  if (prop == vpiDecompile) {
    if (!node && o->type == vpiConstant) {  // an index or a bound the simulator worked out
      const Expr& x = s.exprs[o->a];
      out = x.op == EOp::RealConst ? std::to_string(s.realConsts[x.a]) : lv::toDecimal(s.consts[x.a], x.isSigned());
      return true;
    }
    if (!node) return fail("VPI-PROP", "vpi_get_str: no source text");
    out = o->c == kEdge || o->c == kEventOr ? sourceText(node) : decompile(node);
    return true;
  }
  if ((prop == vpiName || prop == vpiFullName) &&
      (o->type == vpiBitSelect || o->type == vpiVarSelect || o->type == vpiMemoryWord)) {  // 26.6.25
    out = (prop == vpiFullName ? s.scopes[moduleOf(static_cast<uint32_t>(o->b))].path + "." : std::string()) +
          decompile(node);
    return true;
  }
  if (prop == vpiName && (o->type == vpiFuncCall)) {
    out = std::string(s.symText(s.routines[s.exprs[o->a].a].name));
    return true;
  }
  return fail("VPI-PROP", "vpi_get_str: an expression has no string property " + std::to_string(prop));
}

std::string Sim::VpiHost::sourceText(uint32_t node) const {
  std::string text;
  uint32_t last = s.ast.lastToken(NodeId(node));
  // The tokens as written: a blank between two only where the source has one.
  const char* prevEnd = nullptr;
  uint32_t first = s.ast.firstToken(NodeId(node));
  // A sized literal's node can start at its base (`'d9`): the size before it is part of it.
  if (first > 0 && s.tokText(first).starts_with("'") && !s.tokText(first - 1).empty() &&
      std::isdigit(static_cast<unsigned char>(s.tokText(first - 1)[0])))
    --first;
  for (uint32_t t = first; t <= last && t < s.ts.size(); ++t) {
    std::string_view tx = s.tokText(t);
    SourceLoc loc = s.ts.loc(t);
    const char* at = s.sm.expansion(loc) ? nullptr : s.sm.ptr(loc);
    if (!text.empty() && (!at || !prevEnd || at != prevEnd)) text += ' ';
    text += std::string(tx);
    prevEnd = at ? at + tx.size() : nullptr;
  }
  // A node's last token can stop before its closing brackets (`{2{a}}`): take them.
  int open = 0;
  for (char ch : text) open += (ch == '{' || ch == '(' || ch == '[') - (ch == '}' || ch == ')' || ch == ']');
  for (uint32_t t = last + 1; open > 0 && t < s.ts.size(); ++t) {
    std::string_view tx = s.tokText(t);
    if (tx != "}" && tx != ")" && tx != "]") break;
    text += std::string(tx);
    --open;
  }
  return text;
}

}  // namespace vams::dig
