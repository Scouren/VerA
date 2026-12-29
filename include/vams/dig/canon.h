// The shape of a bound body or expression (Canon): the instances of a module that differ only
// in the ids they use have one shape, so one function can serve them (src/backend/digital_codegen.cpp)
// and one batch can run them (src/dig/plan.cpp).
#pragma once
#include <algorithm>
#include <bit>
#include <initializer_list>
#include <string>
#include <vector>

#include "vams/dig/kernel.h"

namespace vams::dig {

// The element a list of constant indices selects of declaration o: false when some index varies;
// kNone32 - 1 when it selects none.
inline bool constantElement(const Kernel& k, uint32_t o, uint32_t list, uint32_t& elem) {
  for (uint32_t i = 0; i < k.extra[list]; ++i) {
    uint32_t e = k.extra[list + 1 + i];
    while (k.exprs[e].op == EOp::Resize) e = k.exprs[e].a;
    if (k.exprs[e].op != EOp::Const) return false;
  }
  if (!const_cast<Kernel&>(k).elemIndex(k.objects[o], list, elem)) elem = kNone32 - 1;
  return true;
}
// What expression `id` reads: read(object, element), the element kNone32 when some index varies;
// call(expression) for a function or a system function.
template <class Read, class Call>
void eachRead(const Kernel& k, uint32_t id, Read&& read, Call&& call) {
  const Expr& e = k.exprs[id];
  auto list = [&](uint32_t at) {
    for (uint32_t i = 0; i < k.extra[at]; ++i) eachRead(k, k.extra[at + 1 + i], read, call);
  };
  switch (e.op) {
    case EOp::Const:
    case EOp::RealConst:
    case EOp::Scope:
    case EOp::Empty: return;
    case EOp::Read: read(k.rep(e.a), 0u); return;
    case EOp::ReadElem: {
      uint32_t elem;
      if (!constantElement(k, k.rep(e.a), e.b, elem))
        read(k.rep(e.a), kNone32);
      else if (elem != kNone32 - 1)
        read(k.rep(e.a), elem);
      return list(e.b);
    }
    case EOp::Concat:
    case EOp::Resolve: return list(e.a);
    case EOp::Call:
    case EOp::SysCall: call(e); return list(e.b);
    case EOp::Repl: return eachRead(k, e.b, read, call);
    case EOp::PartSel:
    case EOp::Neg:
    case EOp::BitNot:
    case EOp::LogNot:
    case EOp::RedAnd:
    case EOp::RedNand:
    case EOp::RedOr:
    case EOp::RedNor:
    case EOp::RedXor:
    case EOp::RedXnor:
    case EOp::Resize:
    case EOp::ToReal:
    case EOp::ToVec: return eachRead(k, e.a, read, call);
    case EOp::Cond: eachRead(k, e.c, read, call); [[fallthrough]];
    default: eachRead(k, e.a, read, call), eachRead(k, e.b, read, call);
  }
}

// The instances of a module are bound into codes and expressions of their own, identical up to
// the ids they use. Canon writes everything the generator reads of a body (or of an
// expression function) as a key, every id renamed by its first appearance (objects after
// their port aliases), and lists the actual ids in that order. Equal keys: one function
// serves them all, reading the ids it needs (storage slots, object, lvalue, expression and
// scope ids) from a table per body (vd_rel_data at vd_rel_code[code] / vd_rel_expr[expr]).
struct Canon {
  const Kernel& img;
  bool slots =
      true;  // the key says which objects have static storage (the code generator); the plan is made before storage
  const std::vector<uint8_t>* marks = nullptr;  // per object: what else the generator distinguishes
  std::string key;
  std::vector<uint32_t> objs, lvals, exprs, scopes, routines;
  // The place of each id in its list; emptied at once, for one key after the other.
  class Names {
   public:
    const uint32_t* find(uint32_t id) const {
      const uint32_t mask = static_cast<uint32_t>(cells_.size()) - 1;
      for (uint32_t at = hash(id) & mask; !cells_.empty() && cells_[at].round == round_; at = (at + 1) & mask)
        if (cells_[at].id == id) return &cells_[at].n;
      return nullptr;
    }
    uint32_t place(uint32_t id, uint32_t n, bool& isNew) {  // n if it had none
      if (2 * used_ >= cells_.size()) grow();
      const uint32_t mask = static_cast<uint32_t>(cells_.size()) - 1;
      uint32_t at = hash(id) & mask;
      while (cells_[at].round == round_ && cells_[at].id != id) at = (at + 1) & mask;
      isNew = cells_[at].round != round_;
      if (isNew) cells_[at] = {id, n, round_}, ++used_;
      return cells_[at].n;
    }
    void clear() { ++round_, used_ = 0; }

   private:
    struct Cell {
      uint32_t id = 0, n = 0, round = 0;
    };
    static uint32_t hash(uint32_t id) { return (id * 0x9E3779B1u) >> 8; }
    void grow() {
      std::vector<Cell> old(std::max<size_t>(32, 2 * cells_.size()));
      old.swap(cells_);
      const uint32_t mask = static_cast<uint32_t>(cells_.size()) - 1;
      for (const Cell& c : old) {
        if (c.round != round_) continue;
        uint32_t at = hash(c.id) & mask;
        while (cells_[at].round == round_) at = (at + 1) & mask;
        cells_[at] = c;
      }
    }
    std::vector<Cell> cells_;
    uint32_t round_ = 1, used_ = 0;
  };
  Names objN, lvalN, exprN, scopeN, routineN;
  explicit Canon(const Kernel& k, bool withSlots = true) : img(k), slots(withSlots) {}
  void clear() {
    key.clear();
    for (std::vector<uint32_t>* v : {&objs, &lvals, &exprs, &scopes, &routines}) v->clear();
    for (Names* n : {&objN, &lvalN, &exprN, &scopeN, &routineN}) n->clear();
  }

  void u32(uint32_t v) { key.append(reinterpret_cast<const char*>(&v), 4); }
  void u64(uint64_t v) { key.append(reinterpret_cast<const char*>(&v), 8); }
  // Several at once: a key is made for every process and assignment of the design.
  void put(std::initializer_list<uint32_t> v) { key.append(reinterpret_cast<const char*>(v.begin()), 4 * v.size()); }
  static bool fresh(Names& m, std::vector<uint32_t>& list, uint32_t id, uint32_t& n) {
    bool isNew;
    n = m.place(id, static_cast<uint32_t>(list.size()), isNew);
    if (isNew) list.push_back(id);
    return isNew;
  }
  void dim(uint32_t at) {
    for (uint32_t i = 0; i < 4; ++i) u32(img.extra[at + i]);
  }
  void obj(uint32_t o) {
    o = img.rep(o);
    uint32_t n;
    if (!fresh(objN, objs, o, n)) return u32(n);
    const elab::Decl& d = img.objects[o];
    put({0xFFFF0001u,
         static_cast<uint32_t>(d.kind) | uint32_t(d.isAuto) << 8 | uint32_t(d.isSigned) << 9 | uint32_t(d.net) << 16,
         d.width, d.count, static_cast<uint32_t>(d.dims.size())});
    for (const elab::Dim& x : d.dims) u64(static_cast<uint64_t>(x.left)), u64(static_cast<uint64_t>(x.right));
    const uint64_t left = static_cast<uint64_t>(d.range.left), right = static_cast<uint64_t>(d.range.right);
    put({static_cast<uint32_t>(left), static_cast<uint32_t>(left >> 32), static_cast<uint32_t>(right),
         static_cast<uint32_t>(right >> 32), (img.accessVarWatch.count(o) ? 1u : 0u) | (img.plan.quiet(o) ? 2u : 0u),
         slots && o < img.objRt.size() && img.objRt[o].slot != kNone32 ? 1u : 0u});
    if (marks && o < marks->size()) u32((*marks)[o]);
  }
  void scope(uint32_t sc) {
    uint32_t n;
    fresh(scopeN, scopes, sc, n);
    u32(n);
  }
  void list(uint32_t at) {  // [n, exprs...]
    uint32_t n = img.extra[at];
    u32(n);
    for (uint32_t i = 0; i < n; ++i) expr(img.extra[at + 1 + i]);
  }
  void expr(uint32_t id) {
    uint32_t n;
    if (!fresh(exprN, exprs, id, n)) return u32(n);
    const Expr& e = img.exprs[id];
    put({0xFFFF0002u, static_cast<uint32_t>(e.op) | uint32_t(e.flags) << 8, e.width});
    switch (e.op) {
      case EOp::Const: {
        const LogicVec& c = img.consts[e.a];
        u32(c.width());
        for (uint32_t i = 0; i < c.words(); ++i) u64(c.a()[i]), u64(c.b()[i]);
        break;
      }
      case EOp::RealConst: u64(std::bit_cast<uint64_t>(img.realConsts[e.a])); break;
      case EOp::Read: obj(e.a); break;
      case EOp::ReadElem: obj(e.a), list(e.b); break;
      case EOp::BitSel: expr(e.a), expr(e.b), dim(e.c); break;
      case EOp::PartSel: expr(e.a), u32(e.b); break;
      case EOp::IdxPartSel: expr(e.a), expr(e.b), dim(e.c), u32(img.extra[e.c + 4]); break;
      case EOp::Resolve: u32(e.c); [[fallthrough]];
      case EOp::Concat: list(e.a); break;
      case EOp::Repl: u32(e.a), expr(e.b); break;
      case EOp::Neg:
      case EOp::BitNot:
      case EOp::LogNot:
      case EOp::RedAnd:
      case EOp::RedNand:
      case EOp::RedOr:
      case EOp::RedNor:
      case EOp::RedXor:
      case EOp::RedXnor:
      case EOp::Resize:
      case EOp::ToReal:
      case EOp::ToVec: expr(e.a); break;
      case EOp::Cond: expr(e.a), expr(e.b), expr(e.c); break;
      case EOp::Call: {
        uint32_t r;
        fresh(routineN, routines, e.a, r);
        u32(r);
        list(e.b);
        break;
      }
      case EOp::SysCall: {
        u32(e.a);
        uint32_t k = img.extra[e.b];
        u32(k);
        for (uint32_t i = 0; i < k; ++i) expr(img.extra[e.b + 1 + i]);
        break;
      }
      case EOp::Scope: scope(e.a); break;
      case EOp::Empty: break;
      default: expr(e.a), expr(e.b), u32(e.c); break;  // the binary operators (c: signed, real, Pow's exponent)
    }
  }
  void lval(uint32_t id) {
    uint32_t n;
    if (!fresh(lvalN, lvals, id, n)) return u32(n);
    const LVal& l = img.lvals[id];
    put({0xFFFF0003u, static_cast<uint32_t>(l.op) | uint32_t(l.isReal) << 8, l.width});
    if (l.op == LOp::Concat) {
      uint32_t k = img.extra[l.a];
      u32(k);
      for (uint32_t i = 0; i < k; ++i) lval(img.extra[l.a + 1 + i]);
      return;
    }
    if (l.obj == kNone32)
      u32(0xFFFF0004u);
    else
      obj(l.obj);
    if (l.index == kNone32)
      u32(0xFFFF0005u);
    else
      list(l.index);
    switch (l.op) {
      case LOp::Bit: expr(l.a); break;
      case LOp::Part: u32(l.a); break;
      case LOp::IdxPart: expr(l.a), u32(l.b); break;
      default: break;
    }
  }
  void code(uint32_t k) {
    const Code& c = img.codes[k];
    put({0xFFFF0006u, static_cast<uint32_t>(c.ins.size())});
    for (const Instr& in : c.ins) {
      u32(static_cast<uint32_t>(in.op) | uint32_t(in.flags) << 8);
      scope(in.scope);
      switch (in.op) {
        case SOp::Assign:
        case SOp::Show: lval(in.a), expr(in.b); break;
        case SOp::AssignNB:
          if (in.c != kNone32 && img.extra[in.c + 1] != 1)
            u32(1);  // an event control: the kernel's
          else if (u32(0), lval(in.a), expr(in.b); in.c != kNone32)
            u32(2), expr(img.extra[in.c + 2]);
          break;
        case SOp::Jump:
        case SOp::RepeatTest: u32(in.a); break;
        case SOp::JumpIfNot: u32(in.a), expr(in.b); break;
        case SOp::Delay:
        case SOp::RepeatBegin: expr(in.b); break;
        case SOp::Case: {
          expr(in.a);
          uint32_t m = img.extra[in.b];
          u32(m);
          for (uint32_t i = 0; i < m; i += 2) expr(img.extra[in.b + 1 + i]), u32(img.extra[in.b + 2 + i]);
          u32(in.c);
          break;
        }
        default: break;  // the kernel takes it (vd_step reads the thread's own code)
      }
    }
  }
  // The ids a shared function reads, in table order: slots, objects, lvalues, expressions, scopes.
  void table(std::vector<uint32_t>& out) const {
    for (uint32_t o : objs) out.push_back(o < img.objRt.size() ? img.objRt[o].slot : kNone32);
    for (uint32_t o : objs) out.push_back(o);
    for (uint32_t l : lvals) out.push_back(l);
    for (uint32_t e : exprs) out.push_back(e);
    for (uint32_t sc : scopes) out.push_back(sc);
  }
};

}  // namespace vams::dig
