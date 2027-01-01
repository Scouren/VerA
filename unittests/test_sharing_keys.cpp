// Mutation tests of the keys by which instances share machine code: dig::Canon (bodies and
// expressions, src/backend/digital_codegen.cpp), cyc::Shape (the lanes of a clocked kernel,
// digital_cycle.cpp) and the re-roller's (reroll.cpp). Every field of every record a key describes
// is changed, one at a time, in the bound tables. The key must change, or the per-member table (then the
// shared function reads what differs), or the field must be named here with the reason why no
// generator reads it. The fields come from structured bindings and the operands from
// dig/operands.h and amir_ops.def: a new one does not compile, or fails here, until somebody decides.
#include <functional>
#include <map>
#include <set>

#include "../src/backend/digital_design.h"
#include "../src/backend/reroll.h"
#include "../src/run/digital_sim.h"
#include "helpers.h"
#include "vams/dig/canon.h"
#include "vams/dig/operands.h"

using namespace vams;
using namespace vams::dig;

namespace {

// ---- a bound design ---------------------------------------------------------------------------------
struct Bound {
  std::unique_ptr<Compilation> c;
  DigitalRunOptions ro;
  elab::Options eo;
  std::string out;
  std::unique_ptr<Sim> sim;
  explicit Bound(const std::string& text) {
    c = compileText(text, {"--stop-after=parse"}, "test.v");
    resolveTokens(c->tokens, c->sm, c->strings, c->pool, c->tokenValues);
    ro.elaborateOnly = true;
    ro.inputs = {"test.v"};
    sim = std::make_unique<Sim>(c->ast, c->tokens, c->sm, c->strings, c->tokenValues, ro, c->diags, out, eo);
    CHECK(sim->elaborate());
    for (const Diagnostic& d : c->diags.all())
      if (d.severity >= Severity::Error) std::fprintf(stderr, "%s\n", std::string(info(d.id).code).c_str());
    sim->allocateStorage();
    sim->buildPlan();
  }
};

using Seen = std::map<std::string, std::string>;  // a field -> what was changed there and not noticed (empty: noticed)

// Changes fields and asks whether anybody noticed.
struct Mutator {
  Kernel& k;
  std::function<std::string()> key;  // the key and what goes into the per-member table
  std::string before;
  Seen seen;
  std::set<uint32_t> exprs, lvals, objs;  // visited

  Mutator(Kernel& kernel, std::function<std::string()> fn) : k(kernel), key(std::move(fn)), before(key()) {}

  template <class T, class U>
  void change(const std::string& field, T& at, U to) {
    const T old = at;
    if (at == static_cast<T>(to)) return;
    at = static_cast<T>(to);
    const bool noticed = key() != before;
    at = old;
    std::string& s = seen[field];
    if (!noticed && s.empty()) s = std::format("{} at a value of {}", field, ut::show(old));
  }
  void flip(const std::string& field, bool& at) { change(field, at, !at); }

  uint32_t leafButNot(uint32_t id) const {  // another expression, without operands: so no loop is made
    for (uint32_t e = 0; e < k.exprs.size(); ++e)
      if (k.exprs[e].op == EOp::Read && (k.exprs[id].op != EOp::Read || k.rep(k.exprs[e].a) != k.rep(k.exprs[id].a)) &&
          k.objects[k.exprs[e].a].dims.empty() && !k.exprs[e].isReal())
        return e;
    return id;
  }
  // Another id of the same kind; every element of a list; every number of a range.
  void arg(const std::string& field, Arg kind, uint32_t& v) {
    auto other = [&](size_t n) {
      if (n > 1) change(field, v, v == 0 ? n - 1 : v - 1);
    };
    auto word = [&](const std::string& what, uint32_t at, bool ofLvals) {
      if (ofLvals)
        change(field + what, k.extra[at], k.extra[at] ? k.extra[at] - 1 : 1);
      else
        change(field + what, k.extra[at], leafButNot(k.extra[at]));
    };
    switch (kind) {
      case Arg::None: return;
      case Arg::Number: change(field, v, v + 1); return;
      case Arg::Node: change(field, v, v + 1); return;
      case Arg::Expr:
        change(field, v, leafButNot(v));
        return expr(v,
                    selects && (k.exprs[v].op == EOp::Read || k.exprs[v].op == EOp::ReadElem) ? ", selected from" : "");
      case Arg::LVal:
        for (uint32_t l = 0; l < k.lvals.size(); ++l)  // of another variable
          if (k.lvals[l].op == LOp::Whole && !k.lvals[l].isReal &&
              (k.lvals[v].op == LOp::Concat || k.rep(k.lvals[l].obj) != k.rep(k.lvals[v].obj))) {
            change(field, v, l);
            break;
          }
        return lval(v);
      case Arg::Object:  // one with as many dimensions: an index list still fits
        for (uint32_t o = 0; o < k.objects.size(); ++o)
          if (k.rep(o) != k.rep(v) && k.rep(o) == o && k.objects[o].dims.size() == k.objects[v].dims.size() &&
              k.objects[o].kind == k.objects[v].kind) {
            change(field, v, o);
            break;
          }
        return object(v);
      case Arg::Scope: return other(k.scopes.size());
      case Arg::Routine: return change(field, v, v + 1);  // (any other: the key does not look it up)
      case Arg::Event: return other(k.eventControls.size());
      case Arg::System: return change(field, v, v + 1);
      case Arg::Message: return change(field, v, v + 1);
      case Arg::Const: {
        for (uint32_t c = 0; c < k.consts.size(); ++c)
          if (!(k.consts[c] == k.consts[v])) {
            change(field, v, c);
            break;
          }
        LogicVec& c = k.consts[v];
        change(field + " value", c.a()[0], c.a()[0] ^ 1);
        change(field + " x", c.b()[0], c.b()[0] ^ 1);
        return;
      }
      case Arg::Real: change(field, k.realConsts[v], k.realConsts[v] + 1.0); return;
      case Arg::Pc: change(field, v, v + 1); return;
      case Arg::Exprs:
      case Arg::LVals: {
        if (k.extra[v]) change(field + " length", k.extra[v], k.extra[v] - 1);
        for (uint32_t i = 0; i < k.extra[v]; ++i) {
          word(" element", v + 1 + i, kind == Arg::LVals);
          kind == Arg::Exprs
              ? expr(k.extra[v + 1 + i], k.exprs[k.extra[v + 1 + i]].op == EOp::Const ? ", an index" : "")
              : lval(k.extra[v + 1 + i]);
        }
        return;
      }
      case Arg::Dim:
      case Arg::DimDown:
        for (uint32_t i = 0; i < (kind == Arg::Dim ? 4u : 5u); ++i)
          change(field + (i < 4 ? " range" : " direction"), k.extra[v + i], k.extra[v + i] ^ 1);
        return;
      case Arg::Items:
        if (k.extra[v]) change(field + " length", k.extra[v], k.extra[v] - 2);
        for (uint32_t i = 0; i < k.extra[v]; i += 2) {
          word(" item", v + 1 + i, false);
          change(field + " target", k.extra[v + 2 + i], k.extra[v + 2 + i] + 1);
          expr(k.extra[v + 1 + i]);
        }
        return;
      case Arg::Timing: change(field, v, v == kNone32 ? 0 : kNone32); return;
      case Arg::Call:
      case Arg::Entries: change(field, v, v + 1); return;
    }
  }
  void expr(uint32_t id, const char* role = "") {
    if (!exprs.insert(id).second) return;
    auto& [op, flags, width, a, b, c, node] = k.exprs[id];
    const std::string name = std::format("Expr {}{} ", static_cast<int>(op), role);
    const Args as = argsOf(op);
    // (another operation of the same operands)
    for (uint32_t o = 0; o <= static_cast<uint32_t>(EOp::Resolve); ++o)
      if (static_cast<EOp>(o) != op && argsOf(static_cast<EOp>(o)) == as) {
        change(name + "op", op, static_cast<EOp>(o));
        break;
      }
    for (int bit = 0; bit < 6; ++bit) change(name + "flags", flags, flags ^ (1 << bit));
    change(name + "width", width, width + 1);
    change("Expr node", node, node + 1);
    selects = op == EOp::PartSel || op == EOp::BitSel;
    arg(name + "a", as[0], a);
    selects = false;
    arg(name + "b", as[1], b), arg(name + "c", as[2], c);
  }
  bool selects = false;  // the operand is what a select picks bits from
  void lval(uint32_t id) {
    if (!lvals.insert(id).second) return;
    auto& [op, obj, width, index, a, b, isReal, isString, node] = k.lvals[id];
    const std::string name = std::format("LVal {} ", static_cast<int>(op));
    const auto as = argsOf(op);
    if (op == LOp::Whole) change(name + "op", op, LOp::Elem);
    change(name + "width", width, width + 1);
    flip("LVal isReal", isReal), flip("LVal isString", isString);
    change("LVal node", node, node + 1);
    if (op != LOp::Concat) {
      if (obj != kNone32) arg(name + "obj", Arg::Object, obj);
      if (index != kNone32) arg(name + "index", Arg::Exprs, index);
    }
    arg(name + "a", as[0], a), arg(name + "b", as[1], b);
  }
  void object(uint32_t id) {
    if (!objs.insert(id).second) return;
    if (k.rep(id) != id) {  // a port that is its net: nothing of its own counts
      change("ObjRt alias", k.objRt[id].alias, kNone32);
      return object(k.rep(id));
    }
    auto& [name, scope, kind, net, var, dir, isSigned, hasRange, isAuto, implicit, initialised, isPort, portDecl,
           typeDecl, range, width, dims, count, routine, node, declTok, chargeStrength, delayNode, delayScope,
           discipline] = k.objects[id];
    auto& [slot, ready, alias] = k.objRt[id];
    change("Decl name", name, Symbol(name.v + 1));
    change("Decl scope", scope, scope + 1);
    change("Decl kind", kind, kind == ObjKind::Var ? ObjKind::Net : ObjKind::Var);
    change("Decl net", net, net == NetType::Wire ? NetType::Tri0 : NetType::Wire);
    change("Decl var", var, var == VarType::Reg ? VarType::Integer : VarType::Reg);
    change("Decl dir", dir, dir == elab::PortDir::Input ? elab::PortDir::Output : elab::PortDir::Input);
    flip("Decl isSigned", isSigned), flip("Decl hasRange", hasRange), flip("Decl isAuto", isAuto),
        flip("Decl implicit", implicit), flip("Decl initialised", initialised);
    flip("Decl isPort", isPort), flip("Decl portDecl", portDecl), flip("Decl typeDecl", typeDecl);
    const bool indexed = std::any_of(k.lvals.begin(), k.lvals.end(), [&](const LVal& l) {
      return (l.op == LOp::Bit || l.op == LOp::IdxPart) && l.obj != kNone32 && k.rep(l.obj) == k.rep(id);
    });
    change(indexed ? "Decl range, written by index" : "Decl range", range.left, range.left + 1);
    change(indexed ? "Decl range, written by index" : "Decl range", range.right, range.right + 1);
    change("Decl width", width, width + 1);
    const std::string how = memory && memory(k.rep(id)) ? ", a memory" : "";
    change("Decl count" + how, count, count + 1);
    for (Dim& d : dims) change("Decl dims" + how, d.left, d.left + 1), change("Decl dims" + how, d.right, d.right + 1);
    change("Decl routine", routine, 0u);
    change("Decl node", node, node + 1), change("Decl declTok", declTok, declTok + 1),
        change("Decl chargeStrength", chargeStrength, chargeStrength + 1);
    change("Decl delayNode", delayNode, delayNode + 1), change("Decl delayScope", delayScope, delayScope + 1),
        change("Decl discipline", discipline, Symbol(discipline.v + 1));
    change("ObjRt slot", slot, slot == kNone32 ? 0 : slot + 1);
    flip("ObjRt ready", ready);
    (void)alias;
  }
  std::function<bool(uint32_t)> memory;         // an array indexed by a variable, when the key tells them apart
  void code(uint32_t id, bool inner = false) {  // inner: without the event control at the head and the jump back
    Code& body = k.codes[id];
    for (size_t pc = inner; pc + inner < body.ins.size(); ++pc) {
      auto& [op, flags, a, b, c, node, scope] = body.ins[pc];
      const std::string name = std::format("Instr {} ", static_cast<int>(op));
      const Args as = argsOf(op);
      if (op == SOp::Assign) change(name + "op", op, SOp::ProcAssign);
      if (op == SOp::JumpIfNot) change(name + "op", op, SOp::Assign);
      change(name + "flags", flags, flags ^ 1);
      change("Instr node", node, node + 1);
      arg("Instr scope", Arg::Scope, scope);
      // What the kernel takes from the thread's own body (Gen::body: vd_step), whatever its operands are.
      if (op == SOp::SysTask || op == SOp::WaitEvent) continue;
      if (op == SOp::AssignNB && c != kNone32) {
        arg(name + "c", as[2], c);
        continue;
      }
      arg(name + "a", as[0], a), arg(name + "b", as[1], b), arg(name + "c", as[2], c);
    }
  }
};

// Fields that nobody noticed and that are not in `unread`; rows of `unread` that never were unnoticed.
void judge(const Seen& seen, const std::map<std::string, std::string>& unread) {
  for (auto& [field, what] : seen)
    if (!what.empty() && !unread.count(field))
      ut::fail(__FILE__, __LINE__, "two instances that differ in this alone would share code: " + what);
  for (auto& [field, why] : unread)
    if (auto it = seen.find(field); it == seen.end() || it->second.empty())
      ut::fail(
          __FILE__, __LINE__,
          "`" + field + "` is listed as unread, but it was " + (it == seen.end() ? "never changed" : "always noticed"));
}
void merge(Seen& into, const Seen& from) {
  for (auto& [f, w] : from)
    if (std::string& s = into[f]; s.empty()) s = w;
}

// Every operation that the generators compile, in clocked blocks, combinational ones and threads.
const char* const kDesign = R"(
module cell_t(input clk, input rst, input [7:0] d, input signed [7:0] e, output [15:0] q);
  parameter K = 3;
  reg [15:0] r; reg [7:0] m [0:15]; reg [1:0] s; reg [0:7] up; reg signed [9:0] t; reg [70:0] wide;
  reg [3:0] fix [2:1]; reg [15:0] c; integer i;
  wire [15:0] n; wire [7:0] lo, hi; wire b;
  wire [7:0] bus; assign bus = s[0] ? d : 8'bz; assign bus = s[0] ? 8'bz : e;
  assign n = r + d * K;
  assign {hi, lo} = n ^ {2{d}};
  assign b = &d ^ |e ^ ^n ^ ~&lo ^ ~|hi ^ ~^r;
  always @* begin
    c = n;
    if (d[3:0] < e[4]) c[3:0] = lo[7:4];
    else c[d[2:0] +: 4] = up[1:4];
  end
  always @(posedge clk) begin
    if (rst) begin r <= 16'h1; s <= 2'b0; t <= 0; for (i = 0; i < 4; i = i + 1) m[i] <= i; end
    else begin
      r <= (d > 8'd9 && !b || d == 8'h7) ? (r << d[2:0]) - (r >> 2) : ~r % (d | 8'h1);
      case (s) 2'd0: s <= 2'd1; 2'd1: s <= d[1:0]; default: s <= 2'd2; endcase
      casez (d) 8'b1???_???0: up[d[2:0]] <= b; 8'b0??1_????: up[d[2:0] -: 2] <= d[1:0]; default: up <= -e; endcase
      casex (e) 8'b1xxx_xxx0: t <= e >>> 1; default: t <= $signed(d) + (e <<< 2); endcase
      m[d[3:0]] <= m[r[3:0]] & r[d[3:0]] | r[d[2:0] +: 8] / (d + 8'd1);
      fix[1] <= fix[2] ^ {fix[1][0], d[6:4]}; fix[2] <= (d <= 4) + (d >= 100) + (d != e) * 2 + (e < -3) + (d === 8'd3) + (d !== e);
    end
  end
  assign q = c ^ t ^ up ^ s ^ {fix[1], fix[2]} ^ m[2] ^ (d ~^ hi) ^ bus;
endmodule
module bench(input [7:0] seed);
  reg clk; reg [7:0] v, w [0:3]; real x; integer j;
  function [7:0] f(input [7:0] a); f = a + 1; endfunction
  always #5 clk = ~clk;
  initial begin
    x = 1.5; v = seed; j = 0;
    #(x * 2.0) v = f(v);
    #3 v <= v + 1;
    repeat (v) begin #1 w[v[1:0]] = v; v = v ** v[1:0]; end
    if (x > 1.0) j = j + $time;
    while (j < 9) begin j = j + 1; {v[0], v[7:4]} = v; x = j; w[1] = x; @(posedge clk); end
    v <= #1 8'd3;
    case (v) 8'd1, 8'd2: v = 0; default: v = $unsigned(v); endcase
    $display("%d", v);
  end
endmodule
module top;
  reg clk, rst; reg [7:0] d, e; wire [15:0] q0, q1;
  cell_t #(3) a(clk, rst, d, e, q0); cell_t #(3) b(clk, rst, d, e, q1);
  bench x(d); bench y(e);
  initial #1 $display("%h %h", q0, q1);
endmodule
)";

TEST(sharing_key_of_digital_bodies) {
  Bound b(kDesign);
  Kernel& k = *b.sim;
  CHECK_EQ(verifyTables(k), "");
  CHECK_EQ(verifyPlan(k), "");
  Seen seen;
  std::map<std::string, uint32_t> shapes;
  bool shared = false;
  std::set<int> ops, eops;
  for (uint32_t c = 0; c < k.codes.size(); ++c) {
    auto key = [&] {
      Canon canon(k);
      canon.code(c);
      std::vector<uint32_t> table;
      canon.table(table);
      canon.key.append(reinterpret_cast<const char*>(table.data()), table.size() * 4);
      return canon.key;
    };
    Canon plain(k);
    plain.code(c);
    shared = !shapes.try_emplace(plain.key, c).second || shared;
    Mutator m(k, key);
    m.code(c);
    for (const Instr& in : k.codes[c].ins) ops.insert(static_cast<int>(in.op));
    for (uint32_t e : m.exprs) eops.insert(static_cast<int>(k.exprs[e].op));
    merge(seen, m.seen);
  }
  CHECK(shared);
  for (const ContAssign& a : k.assigns) {  // expressions as functions of their own
    Mutator m(k, [&] {
      Canon canon(k);
      canon.expr(a.expr);
      std::vector<uint32_t> table;
      canon.table(table);
      return canon.key + std::string(reinterpret_cast<const char*>(table.data()), table.size() * 4);
    });
    m.expr(a.expr);
    for (uint32_t e : m.exprs) eops.insert(static_cast<int>(k.exprs[e].op));
    merge(seen, m.seen);
  }
  auto ex = [](EOp o, const char* operand) {
    return std::format("Expr {} {}", static_cast<int>(o), operand);
  };
  const std::string byId = "the kernel evaluates it by the expression's id, which is in the table";
  std::map<std::string, std::string> unread = {
      {"Expr node", "diagnostics: the kernel looks it up by id"},
      {"LVal node", "as above"},
      {"Instr node", "as above"},
      {"LVal isString", "assignments of strings are the kernel's (vd_assign_expr)"},
      {"Decl name", "not in code"},
      {"Decl scope", "as above"},
      {"Decl var", "the width and sign say it"},
      {"Decl dir", "the elaborator's"},
      {"Decl hasRange", "as above"},
      {"Decl implicit", "as above"},
      {"Decl initialised", "as above"},
      {"Decl isPort", "as above"},
      {"Decl portDecl", "as above"},
      {"Decl typeDecl", "as above"},
      {"Decl routine", "the kernel's frames, by the object's id"},
      {"Decl node", "diagnostics"},
      {"Decl declTok", "as above"},
      {"Decl chargeStrength", "the kernel resolves nets"},
      {"Decl delayNode", "as above"},
      {"Decl delayScope", "as above"},
      {"Decl discipline", "the splitter's"},
      {"ObjRt ready", "storage is laid out before code is made"},
      {ex(EOp::Call, "a"), byId},
      {ex(EOp::SysCall, "c"), "diagnostics"}};
  judge(seen, unread);
  // The design has everything a body can share: every statement but those that the kernel takes whole.
  for (SOp o : {SOp::Assign, SOp::AssignNB, SOp::Jump, SOp::JumpIfNot, SOp::Case, SOp::RepeatBegin, SOp::RepeatTest,
                SOp::Delay, SOp::WaitEvent, SOp::SysTask})
    CHECK(ops.count(static_cast<int>(o)));
  for (int o = 0; o <= static_cast<int>(EOp::Resolve); ++o)
    if (o != static_cast<int>(EOp::Scope) && o != static_cast<int>(EOp::Empty) && !eops.count(o))
      ut::fail(__FILE__, __LINE__, std::format("no expression of operation {} in the design", o));
}

TEST(sharing_key_of_clocked_kernels) {
  std::string text = kDesign;  // without the loop: a kernel is made from the body with its loops written out
  const std::string loop = "for (i = 0; i < 4; i = i + 1) m[i] <= i;";
  text.replace(text.find(loop), loop.size(), "m[2] <= d;");
  Bound b(text);
  Kernel& k = *b.sim;
  const std::map<uint32_t, std::string> none;
  be::cyc::Design d(k, none);
  d.classify();
  CHECK(d.procs.size() >= 2);
  const std::vector<uint8_t> memory = d.memory;
  std::set<uint32_t> known;  // constant expressions: their values are per lane
  std::vector<std::string> keys;
  Seen seen;
  for (const auto& proc : d.procs) {
    auto key = [&]() -> std::string {
      try {
        be::cyc::Design now(k, none);
        now.classify();
        be::cyc::Shape s(now, {proc});
        std::string all = s.key;
        for (const be::cyc::Ref& r : s.refs) all += std::format(",{}.{}", r.obj, r.elem);
        for (uint64_t c : s.consts) all += std::format(";{}", c);
        return all;
      } catch (const be::cyc::Refuse& r) {
        return r.why;
      }
    };
    be::cyc::Shape shape(d, {proc});
    keys.push_back(shape.key);
    Mutator m(k, key);
    m.memory = [&](uint32_t o) {
      return memory[o] != 0;
    };
    // What the kernel is made of: the body and the logic it reads. A constant expression counts by
    // its value: under it nothing is changed but that.
    for (auto& [id, n] : shape.constN) {
      m.exprs.insert(id);
      const Expr& e = k.exprs[id];
      if (e.op == EOp::Const) m.change("a constant's value", k.consts[e.a].a()[0], k.consts[e.a].a()[0] ^ 1);
    }
    m.code(k.processes[proc.first].first, true);
    for (auto& [u, n] : shape.unitN) {
      const Plan::Unit& unit = k.plan.units[u];
      if (unit.proc) {
        m.code(k.processes[unit.id].first, true);
        continue;
      }
      const ContAssign& a = k.assigns[unit.id];
      m.expr(a.expr);
      m.change("a net's target width", k.lvals[a.lval].width, k.lvals[a.lval].width + 1);
      for (uint32_t x : a.drivers) {
        auto& [obj, elem, lo, width, value, str0, str1, strength, scope] = k.drivers[x];
        m.change("Driver lo", lo, lo + 1), m.change("Driver width", width, width + 1);
        m.change("Driver str0", str0, 5), m.change("Driver str1", str1, 5), m.change("Driver scope", scope, scope + 1);
      }
    }
    merge(seen, m.seen);
  }
  CHECK(keys.size() >= 2 && keys[0] == keys[1]);

  const std::string planned = "the plan takes one kind only (Planner::cell, assignOk, body)",
                    ofExpr = "the expressions say it", lanes = "a kernel's tables have it per lane (vd_field)";
  judge(seen,
        {{"Expr node", "a kernel reports nothing"},
         {"LVal node", "as above"},
         {"Instr node", "as above"},
         {"Decl node", "as above"},
         {"Decl declTok", "as above"},
         {"Instr scope", "no time and no %m in a kernel"},
         {"Driver scope", "as above"},
         {"Decl scope", "as above"},
         {"Decl name", "as above"},
         {std::format("Expr {} c", static_cast<int>(EOp::SysCall)), "a syntax node"},
         {"LVal isReal", planned},
         {"LVal isString", planned},
         {"Decl isAuto", planned},
         {"Decl routine", planned},
         {"Decl kind", planned},
         {"Decl net", planned},
         {"Decl chargeStrength", planned},
         {"Decl delayNode", planned},
         {"Decl delayScope", planned},
         {"Driver str0", planned},
         {"Driver str1", planned},
         {std::format("Instr {} c", static_cast<int>(SOp::AssignNB)), planned},
         {"Decl isSigned", ofExpr},
         {"Decl var", ofExpr},
         {"Decl range", ofExpr},
         {"Decl hasRange", ofExpr},
         {"Decl dir", "the elaborator's"},
         {"Decl implicit", "as above"},
         {"Decl initialised", "as above"},
         {"Decl isPort", "as above"},
         {"Decl portDecl", "as above"},
         {"Decl typeDecl", "as above"},
         {"Decl discipline", "the splitter's"},
         {"Decl count", "of an array without a variable index: its elements are registers of their own (Ref::elem)"},
         {"ObjRt slot", lanes},
         {"ObjRt ready", "storage is laid out before code is made"},
         {std::format("Expr {}, selected from flags", static_cast<int>(EOp::Read)),
          "bits are taken from the variable itself"},
         {std::format("Expr {}, selected from width", static_cast<int>(EOp::Read)), "as above: its own is in the key"},
         {std::format("Expr {}, an index flags", static_cast<int>(EOp::Const)), "the element it names is in the key"},
         {std::format("Expr {}, an index width", static_cast<int>(EOp::Const)), "as above"},
         {std::format("Expr {} b length", static_cast<int>(EOp::ReadElem)), "as many as dimensions, by the binder"},
         {std::format("LVal {} index length", static_cast<int>(LOp::Elem)), "as above"}});
}

// The verifier (--verify-each) says so when a table is wrong: one thing changed at a time.
TEST(digital_verifier_finds_a_wrong_plan) {
  Bound b(kDesign);
  Kernel& k = *b.sim;
  const Plan good = k.plan;
  CHECK_EQ(verifyPlan(k), "");
  auto wrong = [&](const char* what, auto&& change) {
    change(k.plan);
    if (verifyPlan(k).empty()) ut::fail(__FILE__, __LINE__, std::string("the verifier does not see ") + what);
    k.plan = good;
  };
  CHECK(!good.objFan.list.empty() && good.units.size() > good.queuedUnits && !good.groups.empty() &&
        !good.members.empty());
  const uint32_t first = good.queuedUnits;
  wrong("a reader that misses bits", [](Plan& p) { p.objFan.list[0].mask = 1; });
  wrong("a reader that is not marked", [](Plan& p) { p.objFan.list[0].unit += 1; });
  wrong("a unit in no batch", [](Plan& p) { p.batches.pop_back(); });
  wrong("a unit twice", [&](Plan& p) { p.units[first] = p.units[p.batches.back().first]; });
  wrong("units of other shapes in one batch",
        [](Plan& p) { p.batches[p.batches.size() - 2].count += p.batches.back().count, p.batches.pop_back(); });
  wrong("a clock whose edges are not told", [](Plan& p) {
    for (uint8_t& o : p.observed) o = 0;
  });
  wrong("an edge of the other kind", [](Plan& p) { p.senses.list[0].edge ^= 3; });
  wrong("a process that waits for something else", [](Plan& p) { p.senses.list[0].target ^= 1; });
  wrong("a net that somebody waits for in the sweep", [&](Plan& p) {
    const Plan::Unit& u = p.units[p.batches.back().first];
    p.observed[k.rep(k.drivers[k.assigns[u.id].drivers[0]].obj)] = 1;
  });
  wrong("a derived clock", [](Plan& p) { p.groups[0].derived = !p.groups[0].derived; });
  wrong("a net evaluated in part by events", [&](Plan& p) { p.queuedUnits += 64; });
  Instr& in = k.codes[k.processes[good.members[0]].first].ins[1];
  const uint32_t to = in.a;
  CHECK_EQ(verifyTables(k), "");
  in.a = 1u << 30;
  CHECK(!verifyTables(k).empty());
  in.a = to;
}

// ---- the re-roller ----------------------------------------------------------------------------------
// Two components of the body `I(p) <+ op(V(p) + 2, ...)` for every pure operation of the table, and one
// field of one of them changed. What the class says of a component is written out with its row of
// the tables put in: an expression over the body's own nets, parameters, states and constants.
std::string component(const be::RollPlan& plan, uint32_t c) {
  const be::RollClass& r = plan.classes[plan.classOf[c]];
  const AmirModule& sub = r.sub;
  const uint32_t j = plan.indexOf[c];
  std::function<std::string(uint32_t)> text = [&](uint32_t id) -> std::string {
    if (id == kNone32) return "-";
    const auto& [op, type, flags, a, b, cc] = sub.body.insts[id];
    const ir::OpInfo& oi = kAmirOps[op];
    auto operand = [&](ir::Operand kind, uint32_t v) -> std::string {
      switch (kind) {
        case ir::Operand::X: return "";
        case ir::Operand::V:
        case ir::Operand::O: return text(v);
        case ir::Operand::K: return std::format("{}", sub.consts[v]);
        case ir::Operand::P:
          return v < r.cards ? std::format("card {}", r.card[j * r.cards + v])
                             : std::format("{}", r.constant[j * r.tables + v - r.cards]);
        case ir::Operand::N:
          return v == kNone32   ? "gnd"
                 : v < r.inputs ? std::format("net {}", r.net[j * r.inputs + v])
                                : std::format("contribution {}", v - r.inputs);
        case ir::Operand::S: return std::format("state {}", r.state[j * sub.numStates + v]);
        default: return std::format("{}", v);
      }
    };
    return std::format("{}:{}({},{},{})", oi.mnemonic, static_cast<int>(type), operand(oi.a, a), operand(oi.b, b),
                       operand(oi.c, cc));
  };
  std::string all;
  for (uint32_t i = 0; i < sub.body.insts.size(); ++i)
    if (kAmirOps[sub.body.insts[i].op].flags & ir::Effect) all += text(i) + "\n";
  return all;
}

TEST(sharing_key_of_rerolled_components) {
  // Leaves are in every component; a phi needs a second block, which is never re-rolled, nor is a
  // body that reads a branch flow other than as a net.
  const std::set<AOp> leaves = {AOp::Phi,      AOp::Const,     AOp::Param,      AOp::ParamIn,
                                AOp::SysQuery, AOp::Potential, AOp::FlowUnknown};
  Seen seen;
  for (uint32_t code = 0; code < static_cast<uint32_t>(AOp::Count_); ++code) {
    const AOp op = static_cast<AOp>(code);
    const ir::OpInfo& oi = kAmirOps[code];
    if (!(oi.flags & ir::Pure) || leaves.count(op)) continue;
    AmirModule m;
    m.nets.resize(8), m.params.resize(4), m.paramDefaults.assign(4, 1.0), m.numStates = 4;
    m.flows.resize(2), m.keyed.resize(2);
    AmirBuilder b(m, false);
    std::vector<uint32_t> own;  // the second component's instructions
    for (uint32_t i = 0; i < 2; ++i) {
      const uint32_t from = static_cast<uint32_t>(m.body.insts.size());
      const uint32_t v = b.value(AOp::Potential, Type::Real, 3 * i, 3 * i + 1), k = b.constant(2.5 + i),
                     p = b.value(AOp::Param, Type::Real, i), t = b.value(AOp::SysQuery, Type::Real, 0);
      const uint32_t x = b.value(AOp::Add, Type::Real, v, k), y = b.value(AOp::Mul, Type::Real, v, p),
                     z = b.value(AOp::Add, Type::Real, y, t);
      const uint32_t values[] = {x, y, z};
      uint32_t args[3] = {kNone32, kNone32, kNone32};
      const ir::Operand kinds[] = {oi.a, oi.b, oi.c};
      for (int a = 0; a < 3; ++a) switch (kinds[a]) {
          case ir::Operand::V:
          case ir::Operand::O: args[a] = values[a]; break;
          case ir::Operand::N: args[a] = 3 * i + static_cast<uint32_t>(a); break;
          case ir::Operand::B: args[a] = static_cast<uint32_t>(Builtin::Exp); break;
          case ir::Operand::X: break;
          default: args[a] = i;
        }
      const uint32_t r = b.value(op, Type::Real, args[0], args[1], args[2]);
      // all of them are read
      const uint32_t sum = b.value(AOp::Add, Type::Real, b.value(AOp::Add, Type::Real, r, z), x);
      b.effect(AOp::ContribFlow, 3 * i, 3 * i + 1, sum);
      if (i)
        for (uint32_t id = from; id < m.body.insts.size(); ++id) own.push_back(id);
    }
    b.effect(AOp::Ret);
    auto look = [&]() -> std::optional<std::string> {
      auto plan = be::planRoll(be::RollInput{m, {}, static_cast<uint32_t>(m.nets.size())}, true);
      if (!plan) return std::nullopt;
      return component(*plan, plan->component[own.back()]);
    };
    const std::optional<std::string> before = look();
    if (!before) ut::fail(__FILE__, __LINE__, std::format("two components of `{}` are not re-rolled", oi.mnemonic));
    if (!before) continue;
    for (uint32_t id : own) {
      auto& [at, type, flags, a, bb, c] = m.body.insts[id];
      const ir::OpInfo& mine = kAmirOps[at];
      auto change = [&]<class T>(const char* field, T& v, T to) {
        const T old = v;
        if (old == to) return;
        v = to;
        const std::optional<std::string> now = look();
        v = old;
        std::string& s = seen[std::format("{} {}", mine.name, field)];
        if (now == before) s = std::format("{} of `{}`", field, mine.mnemonic);
      };
      for (uint32_t o = 0; o < static_cast<uint32_t>(AOp::Count_); ++o)
        if (const ir::OpInfo& x = kAmirOps[o];
            o != at && x.a == mine.a && x.b == mine.b && x.c == mine.c && x.flags == mine.flags) {
          change("op", at, static_cast<uint8_t>(o));
          break;
        }
      change("type", type, type == Type::Real ? Type::Integer : Type::Real);
      change("flags", flags, static_cast<uint16_t>(flags ^ ir::kTangent));
      auto operand = [&](const char* field, ir::Operand kind, uint32_t& v) {
        if (kind == ir::Operand::X || v == kNone32) return;
        if (kind == ir::Operand::V || kind == ir::Operand::O)
          change(field, v, v == own[0] ? own[1] : v - 1);
        else if (kind == ir::Operand::K)
          change(field, v, v - 1);
        else if (kind != ir::Operand::R)
          change(field, v, v ^ 1);
      };
      operand("a", mine.a, a), operand("b", mine.b, bb), operand("c", mine.c, c);
    }
  }
  std::map<std::string, std::string> unread = {{"ContribFlow a", "the rows of the big body name the nets (emitRolled)"},
                                               {"ContribFlow b", "as above"},
                                               {"ContribFlow type", "an effect has none"}};
  for (auto& [field, what] : seen)
    if (field.ends_with(" flags") && !what.empty()) unread[field] = "kTangent: no code depends on it (ir_core.h)";
  judge(seen, unread);
}

}  // namespace
