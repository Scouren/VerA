// The digital simulator: programmable logic arrays (IEEE 1364-2005 17.5, sim/pla.h) and
// stochastic analysis queues (17.6, sim/queue.h).
#include "vams/dig/kernel.h"

namespace vams::dig {

void Kernel::plaTask(const Instr& in) {
  uint32_t idx = in.a - static_cast<uint32_t>(Sys::PlaSyncAndArray);
  uint32_t n = extra[in.b];
  auto arg = [&](uint32_t i) {
    return extra[in.b + 1 + i];
  };
  std::string name(kSysTable[in.a].name);
  if (n != 3 || exprs[arg(0)].op != EOp::Read || objects[exprs[arg(0)].a].dims.size() != 1) {
    runTimeError(in.node,
                 "`" + name + "` takes a memory, the input terms and the output terms (IEEE 1364-2005 17.5.1)");
    return;
  }
  PlaRt p;
  p.mem = rep(exprs[arg(0)].a);
  p.inputs = arg(1);
  p.outputs = arg(2);
  p.gate = static_cast<sim::PlaGate>((idx % 8) / 2);
  p.plane = idx % 2 == 1;
  p.scope = in.scope;
  bool async = idx >= 8;
  if (!async) {
    plaEvaluate(p);
    return;
  }
  // Asynchronous: evaluated now and whenever the inputs or the memory change (17.5.1).
  uint32_t id = static_cast<uint32_t>(plas.size());
  plas.push_back(p);
  std::vector<uint32_t> objs{p.mem};
  collectReads(p.inputs, objs);
  for (uint32_t o : objs) watch(o, Watch{Watch::Pla, id});
  plaEvaluate(plas[id]);
}

void Kernel::plaEvaluate(PlaRt& p) {
  p.pending = false;
  uint32_t savedScope = curScope;
  curScope = p.scope;
  const Object& m = objects[p.mem];
  std::vector<LogicVec> rows;
  for (uint32_t e = 0; e < m.count; ++e) rows.push_back(objVal(p.mem, e));
  LogicVec r = sim::evaluatePla(rows, evalVec(p.inputs), p.gate, p.plane);
  Value v;
  v.v = lv::resize(r, exprs[p.outputs].width, false);
  if (r.width() > exprs[p.outputs].width)
    v.v = lv::select(r, r.width() - exprs[p.outputs].width, exprs[p.outputs].width);  // the first rows
  else if (r.width() < exprs[p.outputs].width)
    v.v = lv::concat(std::vector<LogicVec>{r, LogicVec::filled(exprs[p.outputs].width - r.width(), Bit::X)});
  assignToArg(p.outputs, v);
  curScope = savedScope;
}

void Kernel::queueTask(const Instr& in) {
  Sys id = static_cast<Sys>(in.a);
  uint32_t n = extra[in.b];
  auto arg = [&](uint32_t i) {
    return extra[in.b + 1 + i];
  };
  auto intArg = [&](uint32_t i) -> int32_t {
    int64_t v = 0;
    if (i >= n || !evalInt(arg(i), v)) return 0;
    return static_cast<int32_t>(v);
  };
  auto out = [&](uint32_t i, int64_t v) {
    if (i >= n) return;
    Value val;
    val.v = LogicVec::fromInt(32, v);
    assignToArg(arg(i), val);
  };
  double t = scaledTime(in.scope);
  switch (id) {
    case Sys::QInitialize: out(3, queues.initialize(intArg(0), intArg(1), intArg(2))); return;
    case Sys::QAdd: out(3, queues.add(intArg(0), intArg(1), intArg(2), t)); return;
    case Sys::QRemove: {
      int32_t job = 0, inform = 0;
      sim::QueueSet::Status s = queues.remove(intArg(0), job, inform, t);
      if (s == sim::QueueSet::Ok) out(1, job), out(2, inform);
      out(3, s);
      return;
    }
    case Sys::QExam: {
      double v = 0;
      sim::QueueSet::Status s = queues.exam(intArg(0), intArg(1), t, v);
      if (s == sim::QueueSet::Ok) out(2, static_cast<int64_t>(std::llround(v)));
      out(3, s);
      return;
    }
    default: return;
  }
}

}  // namespace vams::dig
