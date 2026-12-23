// Software prefetch for a batch of more instances than the caches hold.
//
// A batch reads and writes one stream per column (an unknown, a parameter, a cached value, a
// Jacobian entry): 50 streams for a small transistor, hundreds for a large one, and a CPU's own
// prefetcher follows some 32. Beyond the L2 cache every group of lanes then waits for memory
// column by column. So the loop over the groups asks for the lines of a later group, if the
// batch is large; a small one pays a compare. Which columns: those the kernel loads and stores in every
// evaluation. What only one arm of a branch reads (the parameters of a model's other modes, most of a
// diode's card) would push out what is needed: the CMC diode took 1.5 times as long with them.
#include <cstdlib>
#include <cstring>
#include <map>

#include "llvm_unit.h"

namespace vams::be {
namespace {

struct Settings {   // VAMSC_PREFETCH=<groups ahead>[,<locality 0..3>[,<batch size in KiB from which>[,<1: only what every evaluation touches>]]] (measurement switch; 0: none)
  uint64_t ahead = 1, locality = 2, fromKiB = 2048, always = 1;
  Settings() {
    const char* v = std::getenv("VAMSC_PREFETCH");
    if (!v) return;
    char* end = nullptr;
    ahead = std::strtoull(v, &end, 10);
    if (*end == ',') locality = std::strtoull(end + 1, &end, 10);
    if (*end == ',') fromKiB = std::strtoull(end + 1, &end, 10);
    if (*end == ',') always = std::strtoull(end + 1, &end, 10);
  }
};

// &base[k * stride + lane] with a constant k: k, else nothing.
bool column(LLVMValueRef index, LLVMValueRef lane, LLVMValueRef stride, uint64_t& k) {
  if (!LLVMIsAInstruction(index) || LLVMGetInstructionOpcode(index) != LLVMAdd) return false;
  LLVMValueRef a = LLVMGetOperand(index, 0), c = LLVMGetOperand(index, 1);
  if (a == lane) std::swap(a, c);
  if (c != lane) return false;
  if (LLVMIsAConstantInt(a)) return LLVMConstIntGetZExtValue(a) == 0 ? (k = 0, true) : false;
  if (!LLVMIsAInstruction(a) || LLVMGetInstructionOpcode(a) != LLVMMul) return false;
  LLVMValueRef f = LLVMGetOperand(a, 0), g = LLVMGetOperand(a, 1);
  if (f == stride) std::swap(f, g);
  if (g != stride || !LLVMIsAConstantInt(f)) return false;
  k = LLVMConstIntGetZExtValue(f);
  return true;
}

// The blocks on every way from a function's entry to its end: the entry's postdominators (Cooper, Harvey, Kennedy
// on the reversed graph).
std::unordered_map<LLVMBasicBlockRef, bool> alwaysRun(LLVMValueRef fn) {
  std::vector<LLVMBasicBlockRef> blocks;
  std::unordered_map<LLVMBasicBlockRef, uint32_t> index;
  for (LLVMBasicBlockRef bb = LLVMGetFirstBasicBlock(fn); bb; bb = LLVMGetNextBasicBlock(bb)) index[bb] = static_cast<uint32_t>(blocks.size()), blocks.push_back(bb);
  const uint32_t end = static_cast<uint32_t>(blocks.size());   // a virtual end after every return
  std::vector<std::vector<uint32_t>> to(end + 1), from(end + 1);
  for (uint32_t k = 0; k < end; ++k) {
    LLVMValueRef t = LLVMGetBasicBlockTerminator(blocks[k]);
    const unsigned n = t ? LLVMGetNumSuccessors(t) : 0;
    for (unsigned s = 0; s < n; ++s) to[k].push_back(index[LLVMGetSuccessor(t, s)]);
    if (n == 0) to[k].push_back(end);
    for (uint32_t s : to[k]) from[s].push_back(k);
  }
  constexpr uint32_t kNone = ~0u;
  std::vector<uint32_t> order(end + 1, kNone), post, up(end + 1, kNone);   // `order`: the number in postorder from the end
  std::vector<std::pair<uint32_t, size_t>> stack{{end, 0}};
  std::vector<uint8_t> seen(end + 1, 0);
  seen[end] = 1;
  while (!stack.empty()) {
    auto& [k, i] = stack.back();
    if (i < from[k].size()) {
      const uint32_t p = from[k][i++];
      if (!seen[p]) seen[p] = 1, stack.emplace_back(p, 0);
    } else {
      order[k] = static_cast<uint32_t>(post.size()), post.push_back(k), stack.pop_back();
    }
  }
  up[end] = end;
  for (bool changed = true; changed;) {
    changed = false;
    for (size_t r = post.size() - 1; r-- > 0;) {
      uint32_t k = post[r], into = kNone;
      for (uint32_t s : to[k]) {
        if (up[s] == kNone) continue;
        if (into == kNone) into = s;
        for (uint32_t t = s; into != t;) {
          while (order[into] < order[t]) into = up[into];
          while (order[t] < order[into]) t = up[t];
        }
      }
      if (up[k] != into) up[k] = into, changed = true;
    }
  }
  std::unordered_map<LLVMBasicBlockRef, bool> result;
  for (uint32_t k = 0; k != end && k != kNone; k = up[k]) result[blocks[k]] = true;
  return result;
}

}  // namespace

void prefetchColumns(Unit& x, LLVMValueRef kernel, LLVMValueRef lane, LLVMValueRef laneStride, const PrefetchLoop& at) {
  static const Settings set;
  LLVMBuilderRef b = x.b;
  LLVMBasicBlockRef back = LLVMGetInsertBlock(b);
  std::map<std::pair<unsigned, uint64_t>, bool> columns;   // (parameter of the kernel, k) -> written
  if (set.ahead != 0) {
    std::unordered_map<LLVMValueRef, unsigned> parameter;
    for (unsigned i = 0; i < LLVMCountParams(kernel); ++i) parameter[LLVMGetParam(kernel, i)] = i;
    // (a loop over the groups inside the kernel: its body is one block)
    const std::unordered_map<LLVMBasicBlockRef, bool> always = LLVMIsAArgument(lane) && set.always ? alwaysRun(kernel) : std::unordered_map<LLVMBasicBlockRef, bool>();
    for (LLVMBasicBlockRef bb = LLVMGetFirstBasicBlock(kernel); bb; bb = LLVMGetNextBasicBlock(bb)) {
      if (!always.empty() && !always.contains(bb)) continue;
      for (LLVMValueRef in = LLVMGetFirstInstruction(bb); in; in = LLVMGetNextInstruction(in)) {
        const LLVMOpcode op = LLVMGetInstructionOpcode(in);
        if (op != LLVMLoad && op != LLVMStore) continue;
        LLVMValueRef p = LLVMGetOperand(in, op == LLVMStore ? 1 : 0);
        if (!LLVMIsAInstruction(p) || LLVMGetInstructionOpcode(p) != LLVMGetElementPtr || LLVMGetNumOperands(p) != 2) continue;
        auto base = parameter.find(LLVMGetOperand(p, 0));
        uint64_t k = 0;
        if (base == parameter.end() || !column(LLVMGetOperand(p, 1), lane, laneStride, k)) continue;
        bool& written = columns[{base->second, k}];
        written = written || op == LLVMStore;
      }
    }
  }
  LLVMPositionBuilderAtEnd(b, at.check);
  if (columns.empty()) {
    LLVMBuildBr(b, at.body);
    LLVMPositionBuilderAtEnd(b, back);
    return;
  }
  LLVMBasicBlockRef fetch = LLVMInsertBasicBlockInContext(x.c, at.body, "prefetch");
  const uint64_t from = set.fromKiB * 1024 / (8 * columns.size());
  LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntUGT, at.instances, x.ci64(from), ""), fetch, at.body);
  LLVMPositionBuilderAtEnd(b, fetch);
  LLVMValueRef f = LLVMGetIntrinsicDeclaration(x.mod, LLVMLookupIntrinsicID("llvm.prefetch", 13), &x.ptr, 1);
  LLVMValueRef later = LLVMBuildAdd(b, at.index, x.ci64(set.ahead * std::max(8u, x.target.vectorWidth)), "");
  for (const auto& [where, written] : columns) {
    LLVMValueRef base = at.argument(where.first);
    if (!base) continue;
    LLVMValueRef i = LLVMBuildAdd(b, LLVMBuildMul(b, x.ci64(where.second), at.stride, ""), later, "");
    std::array<LLVMValueRef, 4> args{LLVMBuildGEP2(b, x.f64, base, &i, 1, ""), x.ci32(written ? 1 : 0), x.ci32(static_cast<uint32_t>(set.locality)), x.ci32(1)};
    LLVMBuildCall2(b, LLVMGlobalGetValueType(f), f, args.data(), 4, "");
  }
  LLVMBuildBr(b, at.body);
  LLVMPositionBuilderAtEnd(b, back);
}

}  // namespace vams::be
