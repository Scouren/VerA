// The threads of a bench with the kernels in them, as one function (vd_fusion): for benches with
// several processes, where digital_codegen.cpp's Express has one loop of one thread.
//
// What waits between two statements is what the event queue holds in Kernel::run, in the same order:
// a ring for the active region, one for the non-blocking region, a time per thread that waits for
// one, and per thread that waits for an event the statement it waits at. Who waits for a change is
// known here, so a write puts them in the ring directly, in the order in which they began to wait
// (Kernel::notify). The variables the threads write are values of this function.
//
// Whatever it cannot do (a system task, an x on a clock or an input, an event of somebody else) it
// leaves to the kernel: what waits goes back to the queue (Kernel::fuse, src/dig/fuse.cpp), and the
// thread goes on in its ordinary body.
//
// (Included by digital_codegen.cpp, after Gen.)
#pragma once

struct Fuse {
  Gen& g;
  Unit& x;
  const dig::Kernel& img;
  Gen::Express e;
  using SOp = dig::SOp;
  static constexpr uint32_t kMember = dig::vd_fuse::kMember, kTasks = dig::vd_fuse::kTasks,
                            kLoops = dig::vd_fuse::kLoops, kRing = dig::vd_fuse::kRing;
  enum Code : uint32_t {
    kSweep = 32,
    kCycle = 33,
    kLook = 34,
    kNba = 64,
    kGroup = 128
  };  // of a ring's entries; below 32: a task

  struct Task {
    uint32_t process = 0, code = 0;
    // A process without a thread: of Plan::exact, its Sense target; of a group, but in no component:
    // kMember + the group, whose turn runs it.
    uint32_t target = kNone32;
    LLVMBasicBlockRef after = nullptr;  // (a member) when it is done
    uint32_t parent = kNone32;          // the branch of a `fork` in that task, statements [first, last)
    uint32_t first = 0, last = kNone32;
    std::vector<uint32_t> forks;  // its own
    std::vector<int> depth;       // per statement: the `repeat` loops around it; -1: not reached
    int most = 0;
    std::vector<uint32_t> points;  // the statements it can go on at; + kCond: a `wait` that it stands at
    std::vector<LLVMBasicBlockRef> bb, out;
    LLVMBasicBlockRef start = nullptr;
    LLVMValueRef pc = nullptr, waits = nullptr, time = nullptr, seq = nullptr, serial = nullptr, queued = nullptr,
                 join = nullptr;  // allocas
    std::vector<LLVMValueRef> loops;
    bool delays = false;
  };
  std::vector<Task> tasks;
  static constexpr uint32_t kCond = dig::vd_fuse::kCond;
  // Nets of the design that somebody waits for: each hangs on one register of a component. Their values are those of
  // the kernel's cells; an item of the ring, where the kernel would have an event for each, looks at them after a cycle
  // that changed such a register.
  struct Look {
    uint32_t obj, unit;
  };
  std::vector<Look> looks;
  LLVMValueRef f = nullptr;                                                                      // vd_fuse
  LLVMValueRef act = nullptr, nba = nullptr, head = nullptr, tail = nullptr, nbaTail = nullptr;  // allocas
  LLVMValueRef sweepQueued = nullptr, cycleQueued = nullptr, netLater = nullptr, runDirty = nullptr,
               groupQueued = nullptr;
  LLVMValueRef serial = nullptr, seq = nullptr, running = nullptr;
  std::map<uint32_t, LLVMValueRef> groupSerial;  // of the groups the variables wake
  LLVMBasicBlockRef next = nullptr, save = nullptr,
                    item = nullptr;  // item: leaves with the entry that was taken still to do
  uint32_t groupsUsed = 0;           // groups that can be in the ring

  Fuse(Gen& gen) : g(gen), x(gen.x), img(gen.img) {}

  LLVMBuilderRef B() const { return x.b; }
  LLVMValueRef get(LLVMTypeRef t, LLVMValueRef p) { return g.get(t, p); }
  void set(LLVMValueRef p, LLVMValueRef v) { g.set(p, v); }
  LLVMValueRef i32(uint32_t v) { return x.ci32(v); }
  LLVMValueRef c64(uint64_t v) { return x.ci64(v); }
  LLVMValueRef nz(LLVMValueRef v) { return LLVMBuildICmp(B(), LLVMIntNE, v, LLVMConstNull(LLVMTypeOf(v)), ""); }
  LLVMValueRef And(LLVMValueRef p, LLVMValueRef q) { return LLVMBuildAnd(B(), p, q, ""); }
  LLVMValueRef Or(LLVMValueRef p, LLVMValueRef q) { return LLVMBuildOr(B(), p, q, ""); }
  LLVMValueRef Not(LLVMValueRef p) { return LLVMBuildNot(B(), p, ""); }
  LLVMValueRef sel(LLVMValueRef c, LLVMValueRef t, LLVMValueRef o) { return LLVMBuildSelect(B(), c, t, o, ""); }
  LLVMValueRef add(LLVMValueRef p, LLVMValueRef q) { return LLVMBuildAdd(B(), p, q, ""); }
  LLVMValueRef eq(LLVMValueRef p, LLVMValueRef q) { return LLVMBuildICmp(B(), LLVMIntEQ, p, q, ""); }
  LLVMBasicBlockRef block(const char* n) { return g.block(n); }
  void to(LLVMBasicBlockRef b) { LLVMPositionBuilderAtEnd(B(), b); }
  void br(LLVMBasicBlockRef b) { LLVMBuildBr(B(), b); }
  template <class Fn>
  void when(LLVMValueRef c, Fn&& then) {
    LLVMBasicBlockRef yes = block("when"), after = block("after");
    LLVMBuildCondBr(B(), c, yes, after);
    to(yes);
    then();
    br(after);
    to(after);
  }
  void unless(LLVMValueRef good, LLVMBasicBlockRef leave) {  // goes on where `good`
    LLVMBasicBlockRef go = block("go");
    LLVMBuildCondBr(B(), good, go, leave);
    to(go);
  }

  // ---- what there is ----
  bool isTaskVar(uint32_t o) const { return g.canWrite(o); }
  uint32_t widthOf(uint32_t o) const {
    return img.objects[o].kind == elab::ObjKind::Event ? 32 : img.objects[o].width;
  }                                          // (an event counts how often it was triggered)
  bool controlled(uint32_t control) const {  // an event control on variables that only the tasks write
    const dig::EventControl& ec = img.eventControls[control];
    if (ec.items.empty() || ec.items.size() > 8) return false;
    for (const dig::EventItem& i : ec.items) {
      const Expr& r = img.exprs[i.expr];
      if (i.edge > 2 || r.op != EOp::Read || r.isReal() || !(isTaskVar(g.rep(r.a)) || lookedAt(g.rep(r.a))) ||
          r.width != widthOf(g.rep(r.a)))
        return false;
    }
    return true;
  }
  bool lookedAt(uint32_t o) const {
    return std::ranges::any_of(looks, [&](const Look& l) { return l.obj == o; });
  }
  std::vector<uint32_t> readsOf(uint32_t expr) const {
    std::vector<uint32_t> objs;
    img.collectReads(expr, objs);
    for (uint32_t& o : objs) o = g.rep(o);
    return objs;
  }
  bool condition(uint32_t expr) {  // of a `wait`: over such variables and nets
    bool draws = false;
    g.eachSeed(expr, [&](uint32_t) { draws = true; });
    const std::vector<uint32_t> objs = readsOf(expr);
    return !draws && !objs.empty() && g.canExpress(expr) &&
           std::ranges::all_of(objs, [&](uint32_t o) { return isTaskVar(o) || lookedAt(o); });
  }
  bool findLooks() {  // false: something else waits for what the components compute
    const std::vector<std::pair<uint32_t, uint32_t>>& leads = g.cycles->leadList;
    std::vector<std::pair<size_t, Look>> found;
    std::vector<uint8_t> constant(img.plan.queuedUnits, 0);
    for (const dig::Plan::Batch& b : img.plan.batches)
      for (uint32_t u = b.first; u < b.first + b.count && u < constant.size(); ++u) constant[u] = b.constant;
    for (uint32_t u = 0; u < img.plan.queuedUnits && u < img.plan.units.size(); ++u) {
      const dig::Plan::Unit& un = img.plan.units[u];
      if (un.id == kNone32 || constant[u]) continue;
      if (un.proc) return false;
      const dig::ContAssign& a = img.assigns[un.id];
      if (a.drivers.size() != 1 || a.collapsed) return false;
      const dig::Driver& r = img.drivers[a.drivers[0]];
      const uint32_t o = g.rep(r.obj);
      const elab::Decl& d = img.objects[o];
      const std::vector<uint32_t> objs = readsOf(a.expr);
      if (d.count != 1 || d.width > 64 || r.lo != 0 || r.width != d.width || img.exprs[a.expr].width != d.width ||
          img.objRt[o].slot == kNone32 || objs.size() != 1 || !g.canExpress(a.expr) ||
          img.plan.objFan.begin(o) != img.plan.objFan.end(o) || img.plan.cellBase[o] != kNone32 ||
          img.plan.senses.begin(o) != img.plan.senses.end(o))
        return false;
      const auto lead = std::ranges::find(leads, std::pair<uint32_t, uint32_t>{objs[0], 0});
      if (lead == leads.end()) return false;
      found.push_back({static_cast<size_t>(lead - leads.begin()), Look{o, u}});
    }
    std::ranges::stable_sort(found, {}, [](const auto& x1) { return x1.first; });
    for (auto& [at, l] : found) looks.push_back(l);
    return true;
  }
  bool can(const Task& t, uint32_t pc) {
    const dig::Instr& in = img.codes[t.code].ins[pc];
    switch (in.op) {
      case SOp::WaitEvent: return t.target == kNone32 && controlled(in.a);
      case SOp::WaitCond: return t.target == kNone32 && condition(in.b);
      case SOp::AssignNB:
        return in.c == kNone32 && g.canWrite(img.lvals[in.a]) && !img.exprs[in.b].isReal() && g.canExpress(in.b) &&
               nbaIndex(g.rep(img.lvals[in.a].obj)) < 64;
      case SOp::RepeatTest: return true;
      case SOp::Trigger:
        return img.lvals[in.a].op == dig::LOp::Whole && img.lvals[in.a].obj != kNone32 &&
               isTaskVar(g.rep(img.lvals[in.a].obj));
      case SOp::Fork: return true;
      case SOp::EndThread: return t.parent != kNone32;
      case SOp::ScopeEnter:
      case SOp::ScopeLeave: return t.target == kNone32;
      case SOp::Disable: return t.target == kNone32 && !blocksOf(in.a).empty();
      case SOp::Delay: return t.target == kNone32 && g.canDo(t.code, pc);
      case SOp::Assign: return g.canDo(t.code, pc) || ((stores(img.lvals[in.a]) || isParts(in)) && g.canExpress(in.b));
      default: return g.canDo(t.code, pc);
    }
  }
  // The places of an assignment to parts of variables, or to several, from the left; none: it has one that is not
  // written here.
  std::vector<dig::LVal> leaves(uint32_t lval) {
    std::vector<dig::LVal> all;
    std::set<uint32_t> objs;
    bool good = true;
    auto look = [&](uint32_t id, auto&& self) -> void {
      const dig::LVal& l = img.lvals[id];
      if (l.op == dig::LOp::Concat) {
        for (uint32_t i = 0; i < img.extra[l.a]; ++i) self(img.extra[l.a + 1 + i], self);
        return;
      }
      if (l.obj == kNone32 || l.index != kNone32 || l.isReal || !isTaskVar(g.rep(l.obj))) return void(good = false);
      const elab::Decl& d = img.objects[g.rep(l.obj)];
      const bool varies = l.op == dig::LOp::Bit || l.op == dig::LOp::IdxPart;
      if (varies) g.eachSeed(l.a, [&](uint32_t) { good = false; });
      good = good && objs.insert(g.rep(l.obj)).second && l.width <= d.width &&
             (l.op != dig::LOp::IdxPart || d.range.left >= d.range.right) && (!varies || g.canExpress(l.a)) &&
             (l.op != dig::LOp::Part || (static_cast<int32_t>(l.a) >= 0 && uint64_t(l.a) + l.width <= d.width)) &&
             (l.op != dig::LOp::Whole || l.width == d.width);
      all.push_back(l);
    };
    look(lval, look);
    return good && img.lvals[lval].width <= 64 ? all : std::vector<dig::LVal>();
  }
  bool isParts(const dig::Instr& in) {
    const std::vector<dig::LVal> to = leaves(in.a);
    bool draws = false;  // a number is drawn once: only where nothing can go back to the body then
    dig::eachRead(
        img, in.b, [](uint32_t, uint32_t) {},
        [&](const Expr& x1) {
          draws = draws || (x1.op == EOp::SysCall && static_cast<dig::Sys>(x1.a) == dig::Sys::Random);
        });
    return !to.empty() && !(draws && std::ranges::any_of(to, [&](const dig::LVal& l) {
                              return l.op == dig::LOp::Bit || l.op == dig::LOp::IdxPart || sensed(g.rep(l.obj));
                            }));
  }
  // ... and the assignment; what it does not do here (an index that is x or outside) it leaves before anything has
  // changed.
  void assignParts(const std::vector<dig::LVal>& to, Val v, LLVMBasicBlockRef leave) {
    struct One {
      uint32_t obj;
      Val v;
    };
    std::vector<One> all;
    uint32_t pos = 0;
    for (size_t i = to.size(); i-- > 0;) {  // the rightmost takes the low bits
      const dig::LVal& l = to[i];
      const uint32_t o = g.rep(l.obj);
      const elab::Decl& d = img.objects[o];
      LLVMValueRef lo = c64(l.op == dig::LOp::Part ? l.a : 0);
      if (l.op == dig::LOp::Bit || l.op == dig::LOp::IdxPart) {
        LLVMValueRef known1, at = g.index(l.a, known1);
        unless(known1, leave);
        const uint64_t right = static_cast<uint64_t>(d.range.right);
        if (l.op == dig::LOp::IdxPart) at = LLVMBuildSub(B(), at, c64(l.b ? l.width - 1 : 0), "");
        lo = d.range.left >= d.range.right ? LLVMBuildSub(B(), at, c64(right), "")
                                           : LLVMBuildSub(B(), c64(right), at, "");
        unless(LLVMBuildICmp(B(), LLVMIntULE, lo, c64(d.width - l.width), ""), leave);
      }
      const LLVMValueRef mask = c64(Gen::maskOf(l.width)), keep = Not(LLVMBuildShl(B(), mask, lo, ""));
      auto part = [&](LLVMValueRef old, LLVMValueRef from) {
        return Or(And(old, keep), LLVMBuildShl(B(), And(LLVMBuildLShr(B(), from, c64(pos), ""), mask), lo, ""));
      };
      const Gen::Express::Var& var = e.vars.at(o);
      LLVMValueRef b = get(x.i64, var.b);
      all.push_back({o, Val{part(get(x.i64, var.a), v.a), part(b, v.b)}});
      if (sensed(o)) unless(eq(And(Or(b, all.back().v.b), c64(1)), c64(0)), leave);
      pos += l.width;
    }
    for (const One& one : all) write(one.obj, one.v, 64, leave);
  }
  // An element of a memory that only these processes know: written where it is.
  bool stores(const dig::LVal& l) {
    if (l.op != dig::LOp::Elem || l.isReal || l.obj == kNone32 || l.index == kNone32) return false;
    const uint32_t o = g.rep(l.obj);
    const elab::Decl& d = img.objects[o];
    if (d.isAuto || d.kind != elab::ObjKind::Var || d.width > 64 || l.width != d.width ||
        img.extra[l.index] != d.dims.size() || img.objRt[o].slot == kNone32 || g.isDerived(o) || g.cycles->perLane[o] ||
        img.plan.observed[o] || shared().contains(o))
      return false;
    for (uint32_t i = 0; i < img.extra[l.index]; ++i) {
      bool draws = false;
      g.eachSeed(img.extra[l.index + 1 + i], [&](uint32_t) { draws = true; });
      if (draws || !g.canExpress(img.extra[l.index + 1 + i])) return false;
    }
    return true;
  }
  std::set<uint32_t> named;  // what assignments and the processes that are not in this function read
  const std::set<uint32_t>& shared() {
    if (!named.empty()) return named;
    named.insert(kNone32);
    std::vector<uint32_t> objs;
    for (const dig::ContAssign& a : img.assigns) img.collectReads(a.expr, objs);
    for (uint32_t i = 0; i < img.processes.size(); ++i) {
      if (img.plan.mode[i] == dig::Plan::Mode::Thread ||
          std::ranges::any_of(tasks, [&](const Task& t) { return t.process == i; }))
        continue;
      for (const dig::Instr& in : img.codes[img.processes[i].first].ins) {
        const dig::Args kinds = dig::argsOf(in.op);
        const uint32_t ids[] = {in.a, in.b, in.c};
        for (int j = 0; j < 3; ++j) {
          if (kinds[j] == dig::Arg::Expr) img.collectReads(ids[j], objs);
          if (kinds[j] == dig::Arg::Exprs || kinds[j] == dig::Arg::Items)
            for (uint32_t n = 0; n < img.extra[ids[j]]; n += kinds[j] == dig::Arg::Items ? 2 : 1)
              img.collectReads(img.extra[ids[j] + 1 + n], objs);
          if (kinds[j] == dig::Arg::LVal) places(ids[j], objs);
        }
      }
    }
    for (uint32_t o : objs) named.insert(g.rep(o));
    return named;
  }
  void places(uint32_t lval, std::vector<uint32_t>& objs) const {
    const dig::LVal& l = img.lvals[lval];
    for (uint32_t i = 0; l.op == dig::LOp::Concat && i < img.extra[l.a]; ++i) places(img.extra[l.a + 1 + i], objs);
    if (l.op == dig::LOp::Concat || l.obj == kNone32) return;
    objs.push_back(l.obj);
    for (uint32_t i = 0; l.index != kNone32 && i < img.extra[l.index]; ++i)
      img.collectReads(img.extra[l.index + 1 + i], objs);
    if (l.op == dig::LOp::Bit || l.op == dig::LOp::IdxPart) img.collectReads(l.a, objs);
  }
  std::vector<uint32_t> nbaVars;
  uint32_t nbaIndex(uint32_t o) {
    for (uint32_t i = 0; i < nbaVars.size(); ++i)
      if (nbaVars[i] == o) return i;
    nbaVars.push_back(o);
    return static_cast<uint32_t>(nbaVars.size() - 1);
  }
  // The depth of the loops at each statement; false: two ways reach one with different depths.
  bool walk(Task& t) {
    const std::vector<dig::Instr>& ins = img.codes[t.code].ins;
    t.depth.assign(ins.size(), -1);
    std::vector<std::pair<uint32_t, int>> todo{{t.target == kNone32 ? t.first : 1u, 0}};
    while (!todo.empty()) {
      auto [pc, d] = todo.back();
      todo.pop_back();
      if (pc >= ins.size()) continue;
      if (t.depth[pc] >= 0) {
        if (t.depth[pc] != d) return false;
        continue;
      }
      if (d > static_cast<int>(kLoops)) return false;
      t.depth[pc] = d, t.most = std::max(t.most, d);
      const dig::Instr& in = ins[pc];
      switch (in.op) {
        case SOp::Jump:
          if (t.target == kNone32 || in.a) todo.push_back({in.a, d});  // (0: such a process is over)
          break;
        case SOp::JumpIfNot: todo.push_back({in.a, d}), todo.push_back({pc + 1, d}); break;
        case SOp::Case:
          todo.push_back({in.c, d});
          for (uint32_t i = 0; i < img.extra[in.b]; i += 2) todo.push_back({img.extra[in.b + 2 + i], d});
          break;
        case SOp::RepeatBegin: todo.push_back({pc + 1, d + 1}); break;
        case SOp::RepeatTest:
          if (d == 0) return false;
          todo.push_back({pc + 1, d}), todo.push_back({in.a, d - 1});
          break;
        case SOp::EndThread:
        case SOp::Return: break;
        case SOp::Fork:
          if (t.target != kNone32) return false;
          t.forks.push_back(pc);
          todo.push_back({in.b, d});
          break;
        default: todo.push_back({pc + 1, d});
      }
    }
    return true;
  }
  // A thread and the branches of its forks, each a task: behind the one it is a branch of.
  bool addThread(Task t) {
    if (!walk(t)) return false;
    std::ranges::sort(t.forks);
    const uint32_t me = static_cast<uint32_t>(tasks.size());
    tasks.push_back(t);
    for (uint32_t pc : t.forks) {
      const dig::Instr& in = img.codes[t.code].ins[pc];
      for (uint32_t i = 0, n = img.extra[in.a]; i < n; ++i) {
        Task b;
        b.process = t.process, b.code = t.code, b.parent = me;
        b.first = img.extra[in.a + 1 + i], b.last = i + 1 < n ? img.extra[in.a + 2 + i] : in.b;
        if (tasks.size() > kTasks || b.first >= b.last || !addThread(std::move(b))) return false;
      }
    }
    return true;
  }
  // Where a block that is disabled stands: statements (enter, exit) of a task's text, and the branches of forks in it.
  struct Block {
    uint32_t task, enter, exit;
    std::vector<uint32_t> branches;
  };
  std::vector<Block> blocksOf(uint32_t scope) const {  // none: it is not all in these tasks
    std::vector<Block> all;
    for (uint32_t c = 0; c < img.codes.size(); ++c)
      for (uint32_t pc = 0; pc < img.codes[c].ins.size(); ++pc) {
        const dig::Instr& in = img.codes[c].ins[pc];
        if (in.op != SOp::ScopeEnter || in.a != scope) continue;
        Block b{kNone32, pc, in.b, {}};
        for (uint32_t t = 0; t < tasks.size(); ++t) {
          if (tasks[t].code != c || tasks[t].target != kNone32) continue;
          if (tasks[t].depth[pc] >= 0) b.task = t;
          if (tasks[t].parent != kNone32 && tasks[t].first > pc && tasks[t].first < in.b) b.branches.push_back(t);
        }
        if (b.task == kNone32) return {};
        all.push_back(std::move(b));
      }
    for (const elab::Routine& r : img.routines)
      if (r.scope == scope && !r.analog && std::ranges::any_of(img.codes, [&](const dig::Code& c) {
            return std::ranges::any_of(c.ins, [&](const dig::Instr& in) {
              return in.op == SOp::CallTask && img.routines[in.a].scope == scope;
            });
          }))
        return {};
    return all;
  }
  bool plan() {
    const CycleTables* c = g.cycles;
    if (!c || !c->nearly || img.plan.wide()) return false;
    const bool tell = std::getenv("VAMSC_DIG_STATS");
    auto no = [&](const char* why) {
      if (tell) std::fprintf(stderr, "vamsc digital: the bench's threads are not one function: %s\n", why);
      return false;
    };
    if (img.plan.reach(false)) return no("updates that wait (`<= #d`)");
    if (img.plan.late) return no("logic that writes with <=");
    if (c->numLeads && !findLooks()) return no("somebody waits for more of the design than a register behind a port");
    uint32_t waits = 0, exact = 0;
    for (uint32_t i = 0; i < img.processes.size(); ++i) {
      const dig::Plan::Mode m = img.plan.mode[i];
      if (m != dig::Plan::Mode::Thread && m != dig::Plan::Mode::Exact) continue;
      Task t;
      t.process = i, t.code = img.processes[i].first;
      if (m == dig::Plan::Mode::Exact)
        t.target = static_cast<uint32_t>(img.plan.groups.size()) + img.plan.placeOf[i], ++exact;
      bool waiting = m == dig::Plan::Mode::Exact;
      for (const dig::Instr& in : img.codes[t.code].ins)
        waiting = waiting || in.op == SOp::Delay || in.op == SOp::WaitEvent || in.op == SOp::WaitCond ||
                  in.op == SOp::CallTask;
      if (!waiting) continue;  // over at time 0
      waits += t.target == kNone32;
      if (!addThread(std::move(t)) || (tasks.back().target != kNone32 && tasks.back().most))
        return no("a loop counter, or a fork of many branches");
    }
    for (auto [m, group] : c->others) {
      if (tasks.size() > kTasks) break;
      Task t;
      t.process = img.plan.members[m], t.code = img.processes[t.process].first, t.target = kMember + group;
      if (!walk(t) || t.most) return no("a loop counter");
      tasks.push_back(std::move(t));
    }
    if (tasks.size() < 2) return false;  // (Express)
    if (tasks.size() > kTasks) return no("too many");
    g.fusing = true;
    std::set<uint32_t> written;
    uint32_t done = 0, left = 0;
    for (Task& t : tasks)
      if (t.parent != kNone32) t.points.push_back(t.first);
    for (Task& t : tasks)
      for (uint32_t pc = 0; pc < t.depth.size(); ++pc) {
        const dig::Instr& in = img.codes[t.code].ins[pc];
        if (t.depth[pc] < 0 || (t.target != kNone32 && in.op == SOp::Jump && in.a == 0)) continue;
        if (!can(t, pc)) {
          ++left;
          if (tell)
            std::fprintf(stderr, "vamsc digital: process %u, statement %u (op %d) is left to the body\n", t.process, pc,
                         static_cast<int>(in.op));
          continue;
        }
        ++done;
        if (in.op == SOp::Delay || in.op == SOp::WaitEvent) t.points.push_back(pc + 1);
        if (in.op == SOp::WaitCond) t.points.push_back(pc | kCond);
        if (in.op == SOp::Fork) t.points.push_back(in.b);
        if (in.op == SOp::Disable)
          for (const Block& b : blocksOf(in.a)) tasks[b.task].points.push_back(b.exit);
        if (in.op == SOp::Trigger) written.insert(g.rep(img.lvals[in.a].obj));
        t.delays = t.delays || in.op == SOp::Delay;
        if (in.op == SOp::Assign || in.op == SOp::AssignNB)
          g.eachTarget(in.a, [&](uint32_t o) {
            if (img.lvals[in.a].index == kNone32) written.insert(o);
          });
        if (in.op == SOp::Assign || in.op == SOp::AssignNB) g.eachSeed(in.b, [&](uint32_t o) { written.insert(o); });
      }
    std::set<uint32_t> read, runs;
    for (const auto& u : c->uniformList) read.insert(u[1]), (u[3] ? void() : void(runs.insert(u[1])));
    auto fan = [&](uint32_t o) {
      return img.plan.toLogic(o);
    };
    for (uint32_t o : written)
      if (fan(o) || read.count(o)) e.vars[o].input = e.inputs++, e.objs.push_back(o);
    for (uint32_t o : written)
      if (!e.vars.count(o)) e.vars[o], e.objs.push_back(o);
    runInputs = std::move(runs);
    for (uint32_t o : written)
      for (const dig::Plan::Sense* s = img.plan.senses.begin(o); s != img.plan.senses.end(o); ++s)
        if (s->target < img.plan.groups.size()) e.fires |= 1u << s->target;
    for (const CycleComponent& k : c->comps) {
      if (k.edges) groupsUsed |= ownGroups();
      netClocks = netClocks || k.clockNets;
      for (uint32_t o : k.clockInputs)
        if (auto v = e.vars.find(o); v != e.vars.end() && v->second.input < 32) e.clockInputs |= 1u << v->second.input;
    }
    groupsUsed |= e.fires;
    if (e.inputs > 32) return no("too many inputs");
    if (!(e.fires || e.clockInputs)) return no("they drive no clock");
    if (tell)
      std::fprintf(stderr,
                   "vamsc digital: %zu threads and processes of the bench as one function: %u statements, %u left to "
                   "the bodies, %u inputs, wakes %x\n",
                   tasks.size(), done, left, e.inputs, e.fires);
    return true;
  }
  uint32_t ownGroups() const {  // what the design's own clocks can wake: processes in no kernel, too
    const size_t n = img.plan.groups.size();
    return n >= 32 ? ~0u : (1u << n) - 1;
  }
  bool netClocks = false;        // some clocks of the design's own are nets
  std::set<uint32_t> runInputs;  // what the clocked processes read themselves

  // ---- the rings ----
  LLVMValueRef entryAt(LLVMValueRef ring, LLVMValueRef n) {
    LLVMValueRef off = LLVMBuildMul(B(), LLVMBuildZExt(B(), n, x.i64, ""), c64(sizeof(dig::vd_fuse::Item)), "");
    return LLVMBuildInBoundsGEP2(B(), x.i8, get(x.ptr, ring), &off, 1, "");
  }
  void push(LLVMValueRef code) {
    LLVMValueRef n = get(x.i32, tail);
    set(entryAt(act, n), code);
    set(tail, add(n, i32(1)));
  }
  void pushNba(uint32_t code, Val v) {
    LLVMValueRef n = get(x.i32, nbaTail), p = entryAt(nba, n);
    set(p, i32(code));
    if (v.a) set(g.at(p, offsetof(dig::vd_fuse::Item, a)), v.a), set(g.at(p, offsetof(dig::vd_fuse::Item, b)), v.b);
    set(nbaTail, add(n, i32(1)));
  }
  void fireGroup(uint32_t group) {
    LLVMValueRef q = get(x.i32, groupQueued), bit = i32(1u << group);
    when(eq(And(q, bit), i32(0)), [&] { set(groupQueued, Or(q, bit)), push(i32(kGroup + group)); });
  }
  void fireGroups(LLVMValueRef woken, uint32_t which) {  // in the order of their numbers
    when(nz(woken), [&] {
      for (uint32_t k = 0; k < 32; ++k)
        if (which >> k & 1) when(nz(And(woken, i32(1u << k))), [&] { fireGroup(k); });
    });
  }

  // ---- a write ----
  // Who waits for variable `o`: the plan's targets in their order, and the tasks at an event control.
  struct Listener {
    LLVMValueRef when = nullptr;   // it is woken
    LLVMValueRef there = nullptr;  // (task) it waits for something of `o`
    LLVMValueRef serial = nullptr;
    uint32_t target = kNone32, task = kNone32;
  };
  bool sensed(uint32_t o) const {
    if (img.plan.senses.begin(o) != img.plan.senses.end(o)) return true;
    for (const Task& t : tasks)
      for (uint32_t pc : t.points)
        if (pc & kCond) {
          if (std::ranges::contains(readsOf(img.codes[t.code].ins[pc & ~kCond].b), o)) return true;
        } else if (const dig::Instr& in = img.codes[t.code].ins[pc - 1]; in.op == SOp::WaitEvent)
          for (const dig::EventItem& i : img.eventControls[in.a].items)
            if (g.rep(img.exprs[i.expr].a) == o) return true;
    return false;
  }
  std::vector<Listener> listeners(uint32_t o, LLVMValueRef any, LLVMValueRef up, LLVMValueRef down) {
    LLVMValueRef edge[] = {any, up, down};
    std::vector<Listener> all;
    for (const dig::Plan::Sense* s = img.plan.senses.begin(o); s != img.plan.senses.end(o); ++s) {
      Listener l;
      l.target = s->target, l.when = edge[s->edge];
      auto same = std::find_if(all.begin(), all.end(), [&](const Listener& k) { return k.target == s->target; });
      if (same != all.end()) {
        same->when = Or(same->when, l.when);
        continue;
      }
      for (uint32_t t = 0; t < tasks.size(); ++t)
        if (tasks[t].target == s->target) l.serial = get(x.i64, tasks[t].serial);
      if (!l.serial) l.serial = get(x.i64, groupSerial.at(s->target));
      all.push_back(l);
    }
    for (uint32_t t = 0; t < tasks.size(); ++t) {
      Listener l;
      LLVMValueRef at = nullptr;
      for (uint32_t pc : tasks[t].points) {
        const dig::Instr& in = img.codes[tasks[t].code].ins[pc & kCond ? pc & ~kCond : pc - 1];
        if (in.op != SOp::WaitEvent && !(pc & kCond)) continue;
        LLVMValueRef mine = nullptr;
        if (pc & kCond) {  // (Kernel::notify: when it holds)
          if (std::ranges::contains(readsOf(in.b), o)) mine = And(any, g.cond(in.b));
        } else {
          for (const dig::EventItem& i : img.eventControls[in.a].items)
            if (g.rep(img.exprs[i.expr].a) == o) mine = mine ? Or(mine, edge[i.edge]) : edge[i.edge];
        }
        if (!mine) continue;
        if (!at) at = get(x.i32, tasks[t].waits);
        LLVMValueRef here = eq(at, i32(pc));
        l.there = l.there ? Or(l.there, here) : here;
        l.when = l.when ? Or(l.when, And(here, mine)) : And(here, mine);
      }
      if (!l.when) continue;
      l.task = t, l.serial = get(x.i64, tasks[t].serial);
      all.push_back(l);
    }
    return all;
  }
  void wake(const Listener& l) {
    if (l.task != kNone32) {
      set(tasks[l.task].waits, i32(0));
      push(i32(l.task));
      return;
    }
    for (uint32_t t = 0; t < tasks.size(); ++t)
      if (tasks[t].target == l.target) {
        when(eq(get(x.i32, tasks[t].queued), i32(0)), [&] { set(tasks[t].queued, i32(1)), push(i32(t)); });
        return;
      }
    fireGroup(l.target);
  }
  // Those that wake, in the order in which they began to wait: a task by its number; a target of the
  // plan before the first task that began after it, else last (Kernel::notify's fireBefore).
  void wakeAll(std::vector<Listener>& all) {
    if (all.empty()) return;
    LLVMValueRef some = nullptr;
    bool mixed = false;
    size_t waiting = 0;
    for (const Listener& l : all) some = some ? Or(some, l.when) : l.when, waiting += l.task != kNone32;
    mixed = waiting && all.size() > 1;
    when(some, [&] {
      if (!mixed) {
        for (const Listener& l : all) when(l.when, [&] { wake(l); });
        return;
      }
      std::vector<LLVMValueRef> key;
      for (uint32_t i = 0; i < all.size(); ++i) {
        const Listener& l = all[i];
        LLVMValueRef s = l.serial;
        if (l.task == kNone32) {
          s = c64((uint64_t(1) << 48) - 1);
          for (const Listener& w : all)
            if (w.task != kNone32)
              s = sel(And(And(w.there, LLVMBuildICmp(B(), LLVMIntUGT, w.serial, l.serial, "")),
                          LLVMBuildICmp(B(), LLVMIntULT, w.serial, s, "")),
                      w.serial, s);
        }
        const uint32_t low = (l.task != kNone32 ? 0x80u : 0u) | i;  // at one serial the targets come first
        key.push_back(sel(l.when, Or(LLVMBuildShl(B(), s, c64(8), ""), c64(low)), c64(UINT64_MAX)));
      }
      const size_t n = key.size();
      for (size_t round = 0; round < n; ++round)  // odd-even transposition: few of them
        for (size_t i = round % 2; i + 1 < n; i += 2) {
          LLVMValueRef less = LLVMBuildICmp(B(), LLVMIntULE, key[i], key[i + 1], ""), a = key[i], b = key[i + 1];
          key[i] = sel(less, a, b), key[i + 1] = sel(less, b, a);
        }
      LLVMBasicBlockRef done = block("woken");
      for (size_t i = 0; i < n; ++i) {
        LLVMBasicBlockRef go = block("wake"), after = block("next");
        LLVMBuildCondBr(B(), eq(key[i], c64(UINT64_MAX)), done, go);
        to(go);
        LLVMValueRef sw = LLVMBuildSwitch(B(), And(key[i], c64(0x7F)), after, static_cast<unsigned>(n));
        for (uint32_t k = 0; k < n; ++k) {
          LLVMBasicBlockRef one = block("one");
          LLVMAddCase(sw, c64(k), one);
          to(one);
          wake(all[k]);
          br(after);
        }
        to(after);
      }
      br(done);
      to(done);
    });
  }
  // `leave`: where to go when the kernel has to do it; nothing has changed then.
  void write(uint32_t o, Val v, uint32_t vw, LLVMBasicBlockRef leave) {
    const Gen::Express::Var& var = e.vars.at(o);
    const uint32_t w = widthOf(o);
    if (vw > w) v = Val{And(v.a, c64(Gen::maskOf(w))), And(v.b, c64(Gen::maskOf(w)))};
    LLVMValueRef oa = get(x.i64, var.a), ob = get(x.i64, var.b);
    const bool heard = sensed(o), fan = img.plan.toLogic(o);
    if (heard) unless(eq(And(Or(v.b, ob), c64(1)), c64(0)), leave);
    LLVMValueRef changed = nz(Or(LLVMBuildXor(B(), oa, v.a, ""), LLVMBuildXor(B(), ob, v.b, "")));
    if (var.input != kNone32 && img.plan.names(o))
      unless(Not(And(changed, nz(And(get(x.i32, e.unsettled), i32(1u << var.input))))), leave);
    set(var.a, v.a), set(var.b, v.b);
    if (!heard && var.input == kNone32) return;
    when(changed, [&] {
      if (var.input != kNone32) {
        set(e.unsettled, Or(get(x.i32, e.unsettled), i32(1u << var.input)));
        if (runInputs.count(o)) set(runDirty, i32(1));
      }
      if (fan) when(eq(get(x.i32, sweepQueued), i32(0)), [&] { set(sweepQueued, i32(1)), push(i32(kSweep)); });
      if (!heard) return;
      LLVMValueRef from = nz(And(oa, c64(1))), now = nz(And(v.a, c64(1)));
      std::vector<Listener> all = listeners(o, LLVMConstInt(x.i1, 1, 0), And(Not(from), now), And(from, Not(now)));
      wakeAll(all);
    });
  }

  // ---- the kernels ----
  LLVMValueRef comp(const CycleComponent& c, LLVMValueRef fn, std::vector<LLVMValueRef> more) {
    std::vector<LLVMValueRef> args{g.at(get(x.ptr, e.state), c.at), get(x.ptr, e.uniforms)};
    args.insert(args.end(), more.begin(), more.end());
    return LLVMBuildCall2(B(), LLVMGlobalGetValueType(fn), fn, args.data(), static_cast<unsigned>(args.size()), "");
  }
  LLVMValueRef edges(const CycleComponent& c, uint32_t which) {
    return LLVMBuildTrunc(B(), comp(c, c.edges, {c64(1), c64(which), i32(0)}), x.i32, "");
  }
  void known(LLVMBasicBlockRef leave) {  // no input has an x or z bit
    LLVMValueRef b = nullptr;
    for (auto& [o, v] : e.vars)
      if (v.input != kNone32) b = b ? Or(b, get(x.i64, v.b)) : get(x.i64, v.b);
    if (b) unless(eq(b, c64(0)), leave);
  }
  void inputs(bool net, bool settled) {  // into the uniforms: as they are, or as the logic has seen them last
    LLVMValueRef us = get(x.ptr, e.uniforms);
    for (uint32_t u = 0; u < g.cycles->uniformList.size(); ++u) {
      auto it = e.vars.find(g.cycles->uniformList[u][1]);
      if (it != e.vars.end() && (g.cycles->uniformList[u][3] != 0) == net)
        set(g.at(us, 8 * size_t(u)), get(x.i64, settled ? it->second.sa : it->second.a));
    }
    set(e.looked, i32(1));
  }
  // ---- the steps of step_order.h, as code. What cannot be done here goes back to the kernel with the entry of the
  // ring (`item`). ----
  using Bool = LLVMValueRef;
  template <class Then, class Else>
  void either(Bool c, Then&& then, Else&& other) {
    LLVMBasicBlockRef yes = block("yes"), no = block("no"), after = block("after");
    LLVMBuildCondBr(B(), c, yes, no);
    to(yes);
    then();
    br(after);
    to(no);
    other();
    br(after);
    to(after);
  }
  Bool no(Bool c) { return Not(c); }
  Bool cycleIsToCome() { return nz(get(x.i32, cycleQueued)); }
  void keepOlderNets() {
    if (netClocks)
      unless(eq(get(x.i32, e.unsettled), i32(0)), item);  // a clock could move between the two halves of a cycle
    set(netLater, i32(1));
  }
  void takeNets() { inputs(true, false); }
  void settle() {
    for (auto& [o, v] : e.vars)
      if (v.sa) set(v.sa, get(x.i64, v.a)), set(v.sb, get(x.i64, v.b));
    set(e.unsettled, i32(0)), set(sweepQueued, i32(0));
    g.forgetViews(e);
  }
  void fireOwnClocks(dig::OwnClocks which) {
    for (const CycleComponent& c : g.cycles->comps)
      if (which == dig::kNets ? c.clockNets : c.edges != nullptr) fireGroups(edges(c, which), ownGroups());
  }
  // The event of the logic: it goes by the inputs as they are now.
  void sweep() {
    known(item);
    dig::logicSettles(*this);
  }
  struct Moved {
    Val was, is;
    LLVMValueRef changed;
  };
  Moved moved(const Look& l) {
    LLVMValueRef cell = g.cellOf(l.obj);
    g.xp = &e;
    Moved m{Val{get(x.i64, cell), get(x.i64, g.at(cell, 8))}, g.ex(img.assigns[img.plan.units[l.unit].id].expr),
            nullptr};
    m.changed = nz(Or(LLVMBuildXor(B(), m.was.a, m.is.a, ""), LLVMBuildXor(B(), m.was.b, m.is.b, "")));
    return m;
  }
  void look() {
    for (const Look& l : looks) {
      const Moved m = moved(l);
      when(m.changed, [&] {
        LLVMValueRef cell = g.cellOf(l.obj);
        set(cell, m.is.a), set(g.at(cell, 8), m.is.b);
        auto known1 = [&](const Val& v, bool one) {
          return And(eq(And(v.b, c64(1)), c64(0)), eq(And(v.a, c64(1)), c64(one)));
        };  // (Table 9-2: from or to x is half an edge)
        LLVMValueRef up =
            Or(And(known1(m.was, false), Not(known1(m.is, false))), And(Not(known1(m.was, true)), known1(m.is, true)));
        LLVMValueRef down =
            Or(And(known1(m.was, true), Not(known1(m.is, true))), And(Not(known1(m.was, false)), known1(m.is, false)));
        std::vector<Listener> all = listeners(l.obj, LLVMConstInt(x.i1, 1, 0), up, down);
        wakeAll(all);
      });
    }
  }
  void settleIfAsked() {  // a thread finds the logic settled, too (Kernel::execute)
    if (e.inputs || netClocks) when(nz(get(x.i32, sweepQueued)), [&] { sweep(); });
  }
  bool clockIsMade(uint32_t k) const { return img.plan.groups[k].derived; }
  bool kernelsWakeSomebody() const { return !looks.empty(); }
  bool cycleAsked = false;  // while the code of one group is made: it has asked for the cycle
  void takeInputs(uint32_t k) {
    cycleAsked = false;
    unless(eq(get(x.i32, netLater), i32(0)), item);
    when(nz(get(x.i32, runDirty)), [&] {
      unless(eq(get(x.i32, e.pending), i32(0)), item);  // others have run with the older values
      known(item);
      inputs(false, false);
      set(runDirty, i32(0));
    });
    LLVMValueRef p = Or(get(x.i32, e.pending), i32(1u << k));
    for (const CycleComponent& c : g.cycles->comps)
      if (c.check && (c.groups >> k & 1))
        unless(eq(comp(c, c.check, {c64(c.tiles), c64(1), c.step ? i32(1u << k) : And(p, i32(c.groups))}), c64(1)),
               item);
    uint32_t not1 = 0;
    for (const CycleComponent& c : g.cycles->comps) not1 |= dig::clashes(k, c.ordered, img.plan.apart);
    if (not1) unless(eq(And(p, i32(not1)), i32(0)), item);
    set(e.pending, p);
  }
  void queueCycle() {
    if (std::exchange(cycleAsked, true)) return;
    when(eq(get(x.i32, cycleQueued), i32(0)), [&] { set(cycleQueued, i32(1)), pushNba(kCycle, Val{}); });
  }
  template <class Fn>
  void eachMember(uint32_t k, Fn&& fn) {  // those that no component has, one after the other
    for (uint32_t t = 0; t < tasks.size(); ++t) {
      if (tasks[t].target != kMember + k) continue;
      const uint32_t place = img.plan.placeOf[tasks[t].process];
      fn(t, std::ranges::any_of(img.plan.groups[k].batches, [&](const dig::Plan::Batch& b) {
           return b.alone && place >= b.first && place < b.first + b.count;
         }));
    }
  }
  void runMember(uint32_t, uint32_t t) {
    br(tasks[t].start);
    to(tasks[t].after = block("member"));
  }
  void waitAgain(uint32_t k) {
    set(groupQueued, And(get(x.i32, groupQueued), i32(~(1u << k))));
    if (auto it = groupSerial.find(k); it != groupSerial.end()) set(it->second, bump(serial, 1));
  }
  LLVMValueRef bump(LLVMValueRef counter, uint32_t by) {
    LLVMValueRef n = add(get(x.i64, counter), c64(by));
    set(counter, n);
    return n;
  }
  Bool nothingElse() {
    if (!g.cycles->closed) return LLVMConstNull(x.i1);
    LLVMValueRef idle = And(eq(get(x.i32, head), get(x.i32, tail)), eq(get(x.i32, nbaTail), i32(0)));
    // The groups that the design's own clocks wake are later: they see what was written since these were woken.
    return e.inputs ? And(idle, eq(Or(get(x.i32, runDirty), get(x.i32, netLater)), i32(0))) : idle;
  }
  void runKernels(Bool alone) {
    set(cycleQueued, i32(0));
    LLVMValueRef p = get(x.i32, e.pending);
    if (std::ranges::any_of(g.cycles->comps, [](const CycleComponent& c) { return c.wake != nullptr; }))
      when(nz(get(x.i32, e.looked)), [&] {
        for (const CycleComponent& c : g.cycles->comps)
          if (c.wake) comp(c, c.wake, {});
      });
    set(e.looked, i32(0));
    for (const CycleComponent& c : g.cycles->comps) {
      if (!(c.groups & groupsUsed)) continue;
      LLVMValueRef fired = And(p, i32(c.groups));
      when(nz(fired), [&] {
        if (!c.step)
          comp(c, c.run, {c64(c.tiles), c64(1), fired});
        else if (!c.edges)
          comp(c, c.step, {fired});
        else
          either(
              alone,
              [&] {
                comp(c, c.step, {fired}); /* ... and the groups that its own clocks wake */
              },
              [&] { comp(c, c.tick, {fired}); });
      });
    }
    set(e.pending, i32(0));
    set(e.count, add(get(x.i64, e.count), c64(1)));
    g.forgetViews(e);
  }
  void tellWaiters() {
    LLVMValueRef some = nullptr;
    for (const Look& l : looks) some = some ? Or(some, moved(l).changed) : moved(l).changed;
    if (some) when(some, [&] { push(i32(kLook)); });
  }
  Bool keptOlderNets() { return e.inputs ? nz(get(x.i32, netLater)) : LLVMConstNull(x.i1); }
  void takeSettledNets() { set(netLater, i32(0)), inputs(true, true); }
  void queueLogicForNets() {
    if (netClocks) when(eq(get(x.i32, sweepQueued), i32(0)), [&] { set(sweepQueued, i32(1)), push(i32(kSweep)); });
  }

  // ---- the function ----
  LLVMValueRef at(size_t off) { return g.at(f, off); }
  LLVMValueRef taskAt(uint32_t t, size_t off) {
    return at(offsetof(dig::vd_fuse, tasks) + t * sizeof(dig::vd_fuse::Task) + off);
  }
  // Each value between vd_fuse and its variable here.
  template <class Fn>
  void eachPlace(Fn&& fn) {
    using F = dig::vd_fuse;
    using L = dig::vd_loop;
    const size_t l = offsetof(F, loop);
    fn(x.i64, e.now, at(l + offsetof(L, now))), fn(x.i64, e.count, at(l + offsetof(L, cycles))),
        fn(x.i64, e.steps, at(l + offsetof(L, steps)));
    fn(x.i32, e.pending, at(l + offsetof(L, pending))), fn(x.i32, e.unsettled, at(l + offsetof(L, unsettled)));
    fn(x.i32, sweepQueued, at(offsetof(F, sweepQueued))), fn(x.i32, cycleQueued, at(offsetof(F, cycleQueued))),
        fn(x.i32, netLater, at(offsetof(F, netLater)));
    fn(x.i32, groupQueued, at(offsetof(F, groupQueued))), fn(x.i64, serial, at(offsetof(F, serial))),
        fn(x.i64, seq, at(offsetof(F, seq)));
    fn(x.i32, running, at(offsetof(F, running)));
    fn(x.ptr, act, at(offsetof(F, active))), fn(x.ptr, nba, at(offsetof(F, nba)));
    fn(x.i32, head, at(offsetof(F, head))), fn(x.i32, tail, at(offsetof(F, tail))),
        fn(x.i32, nbaTail, at(offsetof(F, nbaTail)));
    for (auto& [k, p] : groupSerial) fn(x.i64, p, at(offsetof(F, groupSerial) + 8 * size_t(k)));
    for (uint32_t t = 0; t < tasks.size(); ++t) {
      using T = F::Task;
      Task& k = tasks[t];
      fn(x.i32, k.pc, taskAt(t, offsetof(T, pc))), fn(x.i32, k.waits, taskAt(t, offsetof(T, waits))),
          fn(x.i32, k.queued, taskAt(t, offsetof(T, queued)));
      if (k.join) fn(x.i32, k.join, taskAt(t, offsetof(T, join)));
      fn(x.i64, k.time, taskAt(t, offsetof(T, time))), fn(x.i64, k.seq, taskAt(t, offsetof(T, seq))),
          fn(x.i64, k.serial, taskAt(t, offsetof(T, serial)));
      for (size_t i = 0; i < k.loops.size(); ++i) fn(x.i64, k.loops[i], taskAt(t, offsetof(T, loops) + 8 * i));
    }
  }
  LLVMBasicBlockRef leaveAt(Task& t, uint32_t pc) {
    if (t.out[pc]) return t.out[pc];
    g.comesBack[t.code].insert(pc);
    LLVMBasicBlockRef here = LLVMGetInsertBlock(B()), b = t.out[pc] = block("leave");
    to(b);
    set(t.pc, i32(pc)), set(running, i32(static_cast<uint32_t>(&t - tasks.data())));
    if (t.target == kNone32)
      set(t.queued, i32(static_cast<uint32_t>(std::max(t.depth[pc], 0))));  // how many loops it is in
    br(save);
    to(here);
    return b;
  }
  LLVMBasicBlockRef target(Task& t, uint32_t pc) {
    if (pc >= t.bb.size())
      return leaveAt(t, static_cast<uint32_t>(t.bb.size() - 1));  // (not reached: a body ends with a jump or EndThread)
    return t.bb[pc];
  }

  LLVMValueRef make() {
    if (!plan()) {
      g.fusing = false;
      return nullptr;
    }
    LLVMTypeRef params[] = {x.ptr, x.ptr};
    LLVMValueRef fn = LLVMAddFunction(x.mod, "vd_fused", LLVMFunctionType(x.voidTy, params, 2, 0));
    LLVMSetLinkage(fn, LLVMInternalLinkage);
    x.attr(fn, LLVMAttributeFunctionIndex, "nounwind"), x.attr(fn, LLVMAttributeFunctionIndex, "noinline");
    g.fn = fn, g.h = LLVMGetParam(fn, 0), g.th = nullptr, g.rel = nullptr;
    f = LLVMGetParam(fn, 1);
    LLVMBasicBlockRef entry = block("entry");
    to(entry);
    next = block("next"), save = block("save"), item = block("item");
    g.openExpress(e);  // (its blocks: none)
    act = g.slotOf(x.ptr, "act"), nba = g.slotOf(x.ptr, "nba"), head = g.slotOf(x.i32, "head"),
    tail = g.slotOf(x.i32, "tail"), nbaTail = g.slotOf(x.i32, "nbatail");
    sweepQueued = g.slotOf(x.i32, "sweep"), cycleQueued = g.slotOf(x.i32, "cycle"),
    netLater = g.slotOf(x.i32, "netlater"), runDirty = g.slotOf(x.i32, "rundirty"),
    groupQueued = g.slotOf(x.i32, "gqueued");
    serial = g.slotOf(x.i64, "serial"), seq = g.slotOf(x.i64, "seq"), running = g.slotOf(x.i32, "running");
    for (uint32_t k = 0; k < 32; ++k)
      if (e.fires >> k & 1) groupSerial[k] = g.slotOf(x.i64, "gserial");
    for (Task& t : tasks) {
      t.pc = g.slotOf(x.i32, "pc"), t.waits = g.slotOf(x.i32, "waits"), t.queued = g.slotOf(x.i32, "queued");
      if (!t.forks.empty()) t.join = g.slotOf(x.i32, "join");
      t.time = g.slotOf(x.i64, "time"), t.seq = g.slotOf(x.i64, "seq"), t.serial = g.slotOf(x.i64, "serial");
      for (int i = 0; i < t.most; ++i) t.loops.push_back(g.slotOf(x.i64, "loop"));
      t.start = block("task");
      const size_t n = img.codes[t.code].ins.size();
      t.out.assign(n, nullptr);
      for (size_t i = 0; i < n; ++i) t.bb.push_back(t.depth[i] < 0 ? nullptr : block("s"));
    }
    to(entry);
    set(e.e, f);  // vd_fuse begins with its vd_loop
    set(e.state, get(x.ptr, at(offsetof(dig::vd_loop, state)))),
        set(e.uniforms, get(x.ptr, at(offsetof(dig::vd_loop, uniforms))));
    set(e.netFirst, i32(0)), set(e.looked, i32(1)), set(runDirty, i32(0));
    eachPlace([&](LLVMTypeRef ty, LLVMValueRef p, LLVMValueRef from) { set(p, get(ty, from)); });
    for (auto& [o, v] : e.vars) {
      LLVMValueRef cell = g.cellOf(o), a = get(x.i64, cell), b = get(x.i64, g.at(cell, 8));
      set(v.a, a), set(v.b, b);
      if (v.sa) set(v.sa, a), set(v.sb, b);
    }
    g.forgetViews(e);
    // The task that the kernel was about to run.
    LLVMBasicBlockRef none = block("none");
    LLVMValueRef first = LLVMBuildSwitch(B(), get(x.i32, running), none, static_cast<unsigned>(tasks.size()));
    for (uint32_t t = 0; t < tasks.size(); ++t) LLVMAddCase(first, i32(t), tasks[t].start);
    to(none);
    LLVMBuildUnreachable(B());

    to(next);
    LLVMBasicBlockRef take = block("take"), dry = block("dry"), flip = block("flip"), later = block("time"),
                      unknown = block("unknown");
    LLVMValueRef h = get(x.i32, head);
    LLVMBuildCondBr(B(), LLVMBuildICmp(B(), LLVMIntULT, h, get(x.i32, tail), ""), take, dry);
    to(take);
    LLVMBasicBlockRef many =
        block("many");  // processes that wake one another without a delay: the kernel counts on, and says so
    set(e.steps, add(get(x.i64, e.steps), c64(1)));
    unless(LLVMBuildICmp(B(), LLVMIntULT, get(x.i64, e.steps), c64(kMostSteps), ""), many);
    LLVMValueRef p = entryAt(act, h);
    set(head, add(h, i32(1)));
    LLVMValueRef sw = LLVMBuildSwitch(B(), get(x.i32, p), unknown, 16);
    to(unknown);
    LLVMBuildUnreachable(B());
    auto on = [&](uint32_t code, const char* name) {
      LLVMBasicBlockRef b = block(name);
      LLVMAddCase(sw, i32(code), b);
      to(b);
    };
    for (uint32_t t = 0; t < tasks.size(); ++t) LLVMAddCase(sw, i32(t), tasks[t].start);
    if (e.inputs || netClocks) {
      on(kSweep, "sweep");
      sweep();
      br(next);
    }
    on(kCycle, "cycle");
    dig::cycleRuns(*this);
    br(next);
    if (!looks.empty()) {
      on(kLook, "look");
      look();
      br(next);
    }
    for (uint32_t i = 0; i < nbaVars.size(); ++i) {
      if (!e.vars.count(nbaVars[i])) continue;
      on(kNba + i, "nba");
      LLVMValueRef q = entryAt(act, LLVMBuildSub(B(), get(x.i32, head), i32(1), ""));
      write(nbaVars[i],
            Val{get(x.i64, g.at(q, offsetof(dig::vd_fuse::Item, a))),
                get(x.i64, g.at(q, offsetof(dig::vd_fuse::Item, b)))},
            img.objects[nbaVars[i]].width, item);
      br(next);
    }
    for (uint32_t k = 0; k < 32; ++k)
      if (groupsUsed >> k & 1) {
        on(kGroup + k, "group");
        dig::groupRuns(*this, k);
        br(next);
      }
    to(dry);
    set(head, i32(0)), set(tail, i32(0));
    LLVMBuildCondBr(B(), nz(get(x.i32, nbaTail)), flip, later);
    to(flip);
    LLVMValueRef a0 = get(x.ptr, act);
    set(act, get(x.ptr, nba)), set(nba, a0), set(tail, get(x.i32, nbaTail)), set(nbaTail, i32(0));
    br(next);
    to(later);
    advance();

    to(many);
    set(running, i32(kNone32));
    br(save);
    to(item);  // the entry that was taken is still to do
    set(head, LLVMBuildSub(B(), get(x.i32, head), i32(1), "")), set(running, i32(kNone32));
    br(save);

    for (Task& t : tasks) {
      if (t.target >= kMember && t.target != kNone32 && !t.after) {  // of a group that nothing here wakes
        to(t.after = block("never"));
        LLVMBuildUnreachable(B());
      }
      body(t);
    }

    to(save);
    eachPlace([&](LLVMTypeRef ty, LLVMValueRef p1, LLVMValueRef dest) { set(dest, get(ty, p1)); });
    for (auto& [o, v] : e.vars) {
      LLVMValueRef cell = g.cellOf(o);
      set(cell, get(x.i64, v.a)), set(g.at(cell, 8), get(x.i64, v.b));
      if (!v.sa) continue;
      const size_t was = offsetof(dig::vd_loop, before) + 16 * size_t(v.input);
      set(at(was), get(x.i64, v.sa)), set(at(was + 8), get(x.i64, v.sb));
    }
    LLVMBuildRetVoid(B());
    g.xp = nullptr, g.xpBack = nullptr, g.fusing = false;
    return table(fn);
  }
  static constexpr uint64_t kMostSteps = 100000;  // of one time step
  // Nothing is left at this time: on to the next at which a task goes on.
  void advance() {
    std::vector<uint32_t> ds;
    for (uint32_t t = 0; t < tasks.size(); ++t)
      if (tasks[t].delays) ds.push_back(t);
    LLVMValueRef first = c64(UINT64_MAX);
    std::vector<LLVMValueRef> times;
    for (uint32_t t : ds) {
      times.push_back(get(x.i64, tasks[t].time));
      first = sel(LLVMBuildICmp(B(), LLVMIntULT, times.back(), first, ""), times.back(), first);
    }
    LLVMBasicBlockRef over = block("over");
    unless(LLVMBuildICmp(B(), LLVMIntULT, first, c64(UINT64_MAX), ""), over);
    set(e.now, first), set(e.steps, c64(0));
    if (ds.size() == 1) {
      set(tasks[ds[0]].time, c64(UINT64_MAX));
      push(i32(ds[0]));  // (the ring is empty: an entry to come back to)
      set(head, i32(1));
      br(tasks[ds[0]].start);
    } else {
      std::vector<LLVMValueRef> key;
      for (size_t i = 0; i < ds.size(); ++i)
        key.push_back(sel(eq(times[i], first),
                          Or(LLVMBuildShl(B(), get(x.i64, tasks[ds[i]].seq), c64(8), ""), c64(ds[i])),
                          c64(UINT64_MAX)));
      for (size_t i = 0; i < ds.size(); ++i)
        set(tasks[ds[i]].time, sel(eq(times[i], first), c64(UINT64_MAX), times[i]));
      const size_t n = key.size();
      for (size_t round = 0; round < n; ++round)
        for (size_t i = round % 2; i + 1 < n; i += 2) {
          LLVMValueRef less = LLVMBuildICmp(B(), LLVMIntULE, key[i], key[i + 1], ""), a = key[i], b = key[i + 1];
          key[i] = sel(less, a, b), key[i + 1] = sel(less, b, a);
        }
      for (size_t i = 0; i < n; ++i) {
        LLVMBasicBlockRef one = block("due");
        LLVMBuildCondBr(B(), eq(key[i], c64(UINT64_MAX)), next, one);
        to(one);
        push(And(LLVMBuildTrunc(B(), key[i], x.i32, ""), i32(0xFF)));
      }
      br(next);
    }
    to(over);
    set(running, i32(kNone32));
    br(save);
  }
  void body(Task& t) {
    const std::vector<dig::Instr>& ins = img.codes[t.code].ins;
    g.xp = &e;
    to(t.start);
    const bool member = t.target != kNone32 && t.target >= kMember;
    if (!member) settleIfAsked();
    LLVMBasicBlockRef end = nullptr;
    if (member) {
      end = t.after;
      br(t.bb[1]);
    } else if (t.target != kNone32) {
      end = block("done");
      LLVMBasicBlockRef here = LLVMGetInsertBlock(B());
      to(end);
      set(t.queued, i32(0)), set(t.serial, bump(serial, 1));
      br(next);
      to(here);
      br(t.bb[1]);
    } else {
      LLVMBasicBlockRef lost = block("lost");
      LLVMValueRef sw = LLVMBuildSwitch(B(), get(x.i32, t.pc), lost, static_cast<unsigned>(t.points.size()));
      std::set<uint32_t> at;
      for (uint32_t pc : t.points) at.insert(pc & ~kCond);
      for (uint32_t pc : at) LLVMAddCase(sw, i32(pc), target(t, pc));
      to(lost);
      LLVMBuildUnreachable(B());
    }
    auto go = [&](uint32_t from, uint32_t pc) {  // a jump back is counted: a loop without a delay
      LLVMBasicBlockRef b = end && pc == 0 ? end : target(t, pc);
      if (pc <= from && b != end) {
        LLVMValueRef s = add(get(x.i64, e.steps), c64(1));
        set(e.steps, s);
        unless(LLVMBuildICmp(B(), LLVMIntULT, s, c64(kMostSteps), ""), leaveAt(t, pc));
      }
      br(b);
    };
    for (uint32_t i = 0; i < ins.size(); ++i) {
      if (t.depth[i] < 0) continue;
      const dig::Instr& in = ins[i];
      to(t.bb[i]);
      e.at = i;
      if (t.target != kNone32 && in.op == SOp::Jump && in.a == 0) {
        br(end);
        continue;
      }
      if (!can(t, i)) {
        br(leaveAt(t, i));
        continue;
      }
      LLVMBasicBlockRef leave = leaveAt(t, i);
      e.leave = [&](uint32_t) {
        return leave;
      };
      e.write = [&](uint32_t o, Val v, uint32_t vw) {
        write(o, v, vw, leave);
      };
      auto look =
          [&](uint32_t expr) {  // it reads what the components compute, but they have older inputs than the logic
            bool state = false;
            dig::eachRead(
                img, expr, [&](uint32_t o, uint32_t) { state = state || g.isDerived(o); }, [](const Expr&) {});
            if (state && e.inputs) unless(eq(get(x.i32, netLater), i32(0)), leave);
          };
      switch (in.op) {
        case SOp::Delay:
          set(t.time, add(get(x.i64, e.now), c64(const_cast<dig::Kernel&>(img).delayOf(in.b, in.scope))));
          set(t.seq, bump(seq, 1)), set(t.pc, i32(i + 1));
          br(next);
          break;
        case SOp::WaitEvent:
          set(t.waits, i32(i + 1)), set(t.pc, i32(i + 1));
          set(t.serial, bump(serial, 1));
          br(next);
          break;
        case SOp::WaitCond: {
          LLVMBasicBlockRef wait = block("wait");
          LLVMBuildCondBr(B(), g.cond(in.b), target(t, i + 1), wait);
          to(wait);
          set(t.waits, i32(i | kCond)), set(t.pc, i32(i));
          set(t.serial, bump(serial, 1));
          br(next);
          break;
        }
        case SOp::Assign: {
          unless(LLVMBuildICmp(B(), LLVMIntULT, get(x.i32, tail), i32(kRing / 2), ""), leave);
          look(in.b);
          if (!g.canDo(t.code, i) && !stores(img.lvals[in.a])) {
            const std::vector<dig::LVal> parts = leaves(in.a);
            for (const dig::LVal& l : parts)
              if (l.op == dig::LOp::Bit || l.op == dig::LOp::IdxPart) look(l.a);
            g.eachSeed(in.b, [&](uint32_t s) { unless(eq(get(x.i64, e.vars.at(s).b), c64(0)), leave); });
            assignParts(parts, g.ex(in.b), leave);
            br(target(t, i + 1));
            break;
          }
          const uint32_t o = g.rep(img.lvals[in.a].obj);
          if (const uint32_t list = img.lvals[in.a].index; list != kNone32) {
            for (uint32_t k = 0; k < img.extra[list]; ++k) look(img.extra[list + 1 + k]);
            auto [elem, good] = g.element(o, list);
            unless(good, leave);  // (nothing is written then: the body does nothing, too)
            g.eachSeed(in.b, [&](uint32_t s) { unless(eq(get(x.i64, e.vars.at(s).b), c64(0)), leave); });
            Val v = g.ex(in.b);
            LLVMValueRef cell = g.elementCell(o, elem), m = c64(Gen::maskOf(img.objects[o].width));
            set(cell, And(v.a, m)), set(g.at(cell, 8), And(v.b, m));
            br(target(t, i + 1));
            break;
          }
          if (sensed(o))
            unless(eq(And(get(x.i64, e.vars.at(o).b), c64(1)), c64(0)), leave);  // before a number is drawn
          g.eachSeed(in.b, [&](uint32_t s) { unless(eq(get(x.i64, e.vars.at(s).b), c64(0)), leave); });
          write(o, g.ex(in.b), img.exprs[in.b].width, leave);
          br(target(t, i + 1));
          break;
        }
        case SOp::AssignNB: {
          const uint32_t o = g.rep(img.lvals[in.a].obj), w = img.objects[o].width;
          unless(LLVMBuildICmp(B(), LLVMIntULT, get(x.i32, nbaTail), i32(kRing / 2), ""), leave);
          look(in.b);
          Val v = g.ex(in.b);
          pushNba(kNba + nbaIndex(o), Val{And(v.a, c64(Gen::maskOf(w))), And(v.b, c64(Gen::maskOf(w)))});
          br(target(t, i + 1));
          break;
        }
        case SOp::Trigger: {
          const uint32_t o = g.rep(img.lvals[in.a].obj);
          unless(LLVMBuildICmp(B(), LLVMIntULT, get(x.i32, tail), i32(kRing / 2), ""), leave);
          write(o, Val{add(get(x.i64, e.vars.at(o).a), c64(1)), c64(0)}, 64, leave);
          br(target(t, i + 1));
          break;
        }
        case SOp::Fork: {
          unless(LLVMBuildICmp(B(), LLVMIntULT, get(x.i32, tail), i32(kRing / 2), ""), leave);
          uint32_t n = 0;
          for (uint32_t k = 0; k < tasks.size(); ++k)
            if (tasks[k].parent == static_cast<uint32_t>(&t - tasks.data()) && tasks[k].first > i &&
                tasks[k].first < in.b)
              set(tasks[k].pc, i32(tasks[k].first)), push(i32(k)), ++n;
          set(t.join, i32(n)), set(t.pc, i32(i));
          br(next);
          break;
        }
        case SOp::EndThread: endBranch(t); break;
        case SOp::Disable: disable(t, i, leave); break;
        case SOp::ScopeEnter:
        case SOp::ScopeLeave:
        case SOp::Show: go(i, i + 1); break;
        case SOp::Jump: go(i, in.a); break;
        case SOp::JumpIfNot: {
          look(in.b);
          LLVMBasicBlockRef then = block("then"), other = block("else");
          LLVMBuildCondBr(B(), g.cond(in.b), then, other);
          to(then);
          br(target(t, i + 1));
          to(other);
          go(i, in.a);
          break;
        }
        case SOp::RepeatBegin: {
          look(in.b);
          Val v = g.ex(in.b);
          LLVMValueRef n = v.a;
          if (img.exprs[in.b].isSigned())
            n = g.sext(v.a, img.exprs[in.b].width);
          else if (img.exprs[in.b].width == 64)
            n = sel(LLVMBuildICmp(B(), LLVMIntSLT, n, c64(0), ""), c64(INT64_MAX), n);
          n = sel(Or(nz(v.b), LLVMBuildICmp(B(), LLVMIntSLT, n, c64(0), "")), c64(0), n);
          set(t.loops[static_cast<size_t>(t.depth[i])], n);
          br(target(t, i + 1));
          break;
        }
        case SOp::RepeatTest: {
          LLVMValueRef p = t.loops[static_cast<size_t>(t.depth[i] - 1)], n = get(x.i64, p);
          LLVMBasicBlockRef turn = block("turn"), over = block("over");
          LLVMBuildCondBr(B(), LLVMBuildICmp(B(), LLVMIntSGT, n, c64(0), ""), turn, over);
          to(turn);
          set(p, LLVMBuildSub(B(), n, c64(1), ""));
          br(target(t, i + 1));
          to(over);
          go(i, in.a);
          break;
        }
        case SOp::Case: {
          look(in.a);
          for (uint32_t k = 0; k < img.extra[in.b]; k += 2) look(img.extra[in.b + 1 + k]);
          Val sv = g.ex(in.a);
          for (uint32_t k = 0; k < img.extra[in.b]; k += 2) {
            Val iv = g.ex(img.extra[in.b + 1 + k]);
            LLVMBasicBlockRef hit = block("hit"), no = block("no");
            LLVMBuildCondBr(B(), g.caseHit(in.flags, sv, iv), hit, no);
            to(hit);
            go(i, img.extra[in.b + 2 + k]);
            to(no);
          }
          go(i, in.c);
          break;
        }
        default: br(leave);
      }
      e.leave = nullptr, e.write = nullptr;
    }
  }
  void stop(Task& t) {  // whatever it waits for
    set(t.waits, i32(0)), set(t.time, c64(UINT64_MAX));
    if (t.join) set(t.join, i32(0));
  }
  // A branch is over: the last one lets the thread with the `fork` go on (Kernel::endThread).
  void endBranch(Task& t) {
    Task& up = tasks[t.parent];
    set(t.pc, i32(kNone32));
    LLVMValueRef n = LLVMBuildSub(B(), get(x.i32, up.join), i32(1), "");
    set(up.join, n);
    when(eq(n, i32(0)), [&] {
      LLVMBasicBlockRef on = block("joined");
      const size_t many = up.forks.size();
      if (many > 1) {
        LLVMValueRef sw = LLVMBuildSwitch(B(), get(x.i32, up.pc), on, static_cast<unsigned>(many));
        for (uint32_t pc : up.forks) {
          LLVMBasicBlockRef one = block("join");
          LLVMAddCase(sw, i32(pc), one);
          to(one);
          set(up.pc, i32(img.codes[up.code].ins[pc].b));
          br(on);
        }
      } else {
        set(up.pc, i32(img.codes[up.code].ins[up.forks[0]].b));
        br(on);
      }
      to(on);
      push(i32(t.parent));
    });
    br(next);
  }
  // Kernel::disableScope: the branches of the block's forks are over, the thread in it goes on behind it. Left to the
  // body if one of them is about to run, or several threads are in the block.
  void disable(Task& t, uint32_t pc, LLVMBasicBlockRef leave) {
    const uint32_t me = static_cast<uint32_t>(&t - tasks.data());
    const std::vector<Block> all = blocksOf(img.codes[t.code].ins[pc].a);
    auto ready = [&](const Task& u) {  // in the ring
      LLVMValueRef some = eq(get(x.i32, u.waits), i32(0));
      if (u.delays) some = And(some, eq(get(x.i64, u.time), c64(UINT64_MAX)));
      if (u.join) some = And(some, eq(get(x.i32, u.join), i32(0)));
      return some;
    };
    std::vector<LLVMValueRef> in(all.size(), nullptr);
    LLVMValueRef count = i32(0);
    uint32_t exit = kNone32;  // it is in the block itself
    bool over = false;        // ... or a branch in it
    for (size_t k = 0; k < all.size(); ++k) {
      const Block& b = all[k];
      for (uint32_t u : b.branches)
        if (u == me)
          over = true;
        else
          unless(Not(And(LLVMBuildICmp(B(), LLVMIntNE, get(x.i32, tasks[u].pc), i32(kNone32), ""), ready(tasks[u]))),
                 leave);
      if (b.task == me) {
        if (pc > b.enter && pc < b.exit) exit = b.exit;
        continue;
      }
      const Task& u = tasks[b.task];
      LLVMValueRef at = get(x.i32, u.pc);
      in[k] = And(LLVMBuildICmp(B(), LLVMIntUGT, at, i32(b.enter), ""),
                  LLVMBuildICmp(B(), LLVMIntULT, at, i32(b.exit), ""));
      unless(Not(And(in[k], ready(u))), leave);
      count = add(count, LLVMBuildZExt(B(), in[k], x.i32, ""));
    }
    unless(LLVMBuildICmp(B(), LLVMIntULT, count, i32(2), ""), leave);
    unless(LLVMBuildICmp(B(), LLVMIntULT, get(x.i32, tail), i32(kRing / 2), ""), leave);
    for (size_t k = 0; k < all.size(); ++k) {
      for (uint32_t u : all[k].branches) stop(tasks[u]), set(tasks[u].pc, i32(kNone32));
      if (in[k])
        when(in[k], [&] {
          Task& u = tasks[all[k].task];
          stop(u);
          set(u.pc, i32(all[k].exit));
          push(i32(all[k].task));
        });
    }
    br(over ? next : target(t, exit == kNone32 ? pc + 1 : exit));
  }
  // vd_fusion.
  LLVMValueRef table(LLVMValueRef fn) {
    auto u32s = [&](const std::vector<uint32_t>& v, const char* name) {
      std::vector<LLVMValueRef> c;
      for (uint32_t i : v) c.push_back(i32(i));
      return v.empty() ? LLVMConstNull(x.ptr) : x.privateConstant(LLVMConstArray2(x.i32, c.data(), c.size()), name);
    };
    std::vector<uint32_t> ts, points, units;
    for (const Look& l : looks) units.push_back(l.unit);
    for (const Task& t : tasks) {
      const uint32_t from = static_cast<uint32_t>(points.size() / 3);
      for (uint32_t pc : t.points) {
        const std::vector<dig::Instr>& ins = img.codes[t.code].ins;
        points.push_back(pc & ~kCond), points.push_back(static_cast<uint32_t>(t.depth[pc & ~kCond])),
            points.push_back(pc & kCond                         ? ins[pc & ~kCond].b | kCond
                             : ins[pc - 1].op == SOp::WaitEvent ? ins[pc - 1].a
                                                                : kNone32);
      }
      for (uint32_t pc : t.forks)
        points.insert(points.end(), {pc, static_cast<uint32_t>(t.depth[pc]), dig::vd_fuse::kJoin});
      ts.insert(ts.end(),
                {t.process, t.target, from, static_cast<uint32_t>(points.size() / 3), t.parent, t.first, t.last});
    }
    LLVMValueRef v[] = {fn,
                        i32(static_cast<uint32_t>(tasks.size())),
                        i32(static_cast<uint32_t>(e.objs.size())),
                        i32(e.inputs),
                        i32(static_cast<uint32_t>(nbaVars.size())),
                        u32s(ts, ".tasks"),
                        u32s(points, ".points"),
                        u32s(e.objs, ".written"),
                        u32s(nbaVars, ".nba"),
                        u32s(units, ".looks"),
                        i32(static_cast<uint32_t>(units.size())),
                        i32(0)};
    return x.privateConstant(LLVMConstStructInContext(x.c, v, 12, 0), "vd_fusion");
  }
};
