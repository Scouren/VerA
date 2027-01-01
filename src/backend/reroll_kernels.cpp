// The kernels of a circuit of repeated components, over the tables of reroll_tables.h: see reroll.h.
#include <algorithm>
#include <array>

#include "../../runtime/vams_model.h"
#include "reroll_tables.h"
#include "reroll_writer.h"

namespace vams::be {
namespace {

// One function per kernel, each a loop over the tiles: the inputs of a tile, its classes, the sums of their results.
class RolledCircuit : public RollTables {
 public:
  using RollTables::RollTables;
  RolledKernels emit(LLVMValueRef ac, bool batch) {
    acSources = ac;
    for (int q = 0; q < 2; ++q)
      cardCells[q] = out.numCache ? out.numCache : numCache, out.numCache = cardCells[q] + (hasCards(q) ? E : 0);
    writeTables();
    setupKernel();
    scalarKernel(Pass::All);
    scalarKernel(Pass::Resist);
    if (out.numCache != numCache) scalarKernel(Pass::Card);
    if (batch) batchKernel();
    return std::move(out);
  }
  RolledKernels emitResist() {
    out.numCache = cardCells[0] = cardCells[1] = numCache;
    writeTables();
    setupKernel();
    scalarKernel(Pass::Resist);
    for (LLVMValueRef fn : {out.setup, out.resist}) LLVMSetLinkage(fn, LLVMInternalLinkage);
    return std::move(out);
  }

 private:
  enum class Pass : uint8_t { All, Resist, Card };  // Card: <m>_card(cache, temperature), which the set-up calls
  struct Frame {                                    // of a scalar kernel: its parameters and its arrays of a tile
    Pass pass;
    LLVMValueRef cache, temperature, abstime, in, results;
    LLVMValueRef accepted, coming, before, after;  // the variables: of the instance, of the tile
  };
  struct LongTables {
    LLVMValueRef range, row, begin, terms;
  };

  void writeTables();
  Writer function(const std::string& suffix, LLVMTypeRef result, std::vector<LLVMTypeRef> params);
  void setupKernel();
  void scalarKernel(Pass pass);
  void runClass(const Writer& w, const Frame& at, LLVMValueRef t, uint32_t c);
  void addGroups(const Writer& w, LLVMValueRef t2, LLVMValueRef t21, std::span<const LLVMValueRef> to,
                 LLVMValueRef results);
  LLVMValueRef plus(LLVMValueRef sum, LLVMValueRef v, bool negative) {  // `sum` null: nothing yet
    if (!sum) return negative ? x.fp(LLVMBuildFNeg(b, v, "")) : v;
    return x.fp((negative ? LLVMBuildFSub : LLVMBuildFAdd)(b, sum, v, ""));
  }
  // The sums of a tile that are made one by one, of numbers or of vectors `ty`: where a result stands, where a row of a
  // target.
  template <class Result, class Place>
  void addLongRows(const Writer& w, LLVMValueRef t2, LLVMValueRef t21, std::span<const LLVMValueRef> to, LLVMTypeRef ty,
                   Result&& result, Place&& place);
  void copyCardEntries(const Writer& w, int q, LLVMValueRef cache, LLVMValueRef into);
  void tellHost(const Writer& w, LLVMValueRef env, LLVMValueRef V, LLVMValueRef P, LLVMValueRef temperature,
                LLVMValueRef abstime, LLVMValueRef prev);

  struct Batch;  // of eval_nodes_batch
  void batchKernel();
  void fetchInputs(const Batch& at, LLVMValueRef t);
  void runClass(const Batch& at, LLVMValueRef t, uint32_t c);
  void addGroup(const Batch& at, LLVMValueRef t2, LLVMValueRef t21, size_t k);
  void copyCardEntries(const Batch& at);
  void tellHosts(const Writer& w);

  LLVMBuilderRef b = x.b;
  LLVMValueRef zero = x.ci64(0), perTile = x.ci64(size_t(C) * kFields);
  LLVMValueRef acSources = nullptr;
  RolledKernels out;
  uint32_t cardCells[2] =
      {};  // where the entries of JR and of JQ stand that the card decides, behind the cells of the classes
  LLVMValueRef setupEnd = nullptr;
  // The tables as constants of the module.
  LLVMValueRef fields = nullptr, inputTable = nullptr, inputStart = nullptr, sliceTable = nullptr, sliceStart = nullptr;
  LLVMValueRef memoryTable = nullptr, modeTable = nullptr, cacheStart = nullptr;
  std::vector<LLVMValueRef> groupRange, groupColumns;
  std::vector<LongTables> longTables = std::vector<LongTables>(kTargets);
  LLVMValueRef copyTable[2][3] = {};
};

void RolledCircuit::writeTables() {
  fields = x.table(layout, ".tiles"), inputTable = x.table(inputIndex, ".inputs");
  inputStart = x.table(inputsFrom, ".inputs.tile"), sliceTable = x.table(inputSlices, ".inputs.slices");
  sliceStart = x.table(slicesFrom, ".inputs.slices.tile");
  memoryTable = memoryIndex.empty() ? nullptr : x.table(memoryIndex, ".variables");

  modeTable = modes.empty() ? nullptr : x.table(modes, ".flows.mode");
  for (const Group& g : groups) {
    groupRange.push_back(x.table(g.range, ".sums.tile"));
    groupColumns.push_back(x.table(g.index, ".sums"));
  }
  for (uint32_t t = 0; t < kTargets; ++t)
    if (!longRows[t].row.empty()) {
      longRows[t].terms.push_back(0);  // read, not used, when the last row has no term
      longTables[t] = {x.table(longRows[t].range, ".rows.tile"), x.table(longRows[t].row, ".rows"),
                       x.table(longRows[t].begin, ".rows.begin"), x.table(longRows[t].terms, ".rows.terms")};
    }
  for (int q = 0; q < 2; ++q)
    for (int k = 0; k < 3; ++k)
      if (!copies[q][k].empty()) copyTable[q][k] = x.table(copies[q][k], ".card.entries");
}

Writer RolledCircuit::function(const std::string& suffix, LLVMTypeRef result, std::vector<LLVMTypeRef> params) {
  LLVMValueRef fn = LLVMAddFunction(x.mod, (name + suffix).c_str(),
                                    LLVMFunctionType(result, params.data(), static_cast<unsigned>(params.size()), 0));
  x.exported(fn);
  x.attr(fn, LLVMAttributeFunctionIndex, "nounwind");
  for (unsigned i = 0; i < params.size(); ++i)
    if (params[i] == x.ptr) x.attr(fn, i + 1, "noalias");
  if (W == 8) {
    x.attr(fn, "min-legal-vector-width", "512");
    x.attr(fn, "prefer-vector-width", "512");
  }
  LLVMPositionBuilderAtEnd(x.b, LLVMAppendBasicBlockInContext(x.c, fn, "entry"));
  return Writer{x, x.b, fn, W};
}

// setup(P, temperature, cache)
void RolledCircuit::setupKernel() {
  Writer w = function("_setup", x.voidTy, {x.ptr, x.f64, x.ptr});
  LLVMValueRef P = LLVMGetParam(w.fn, 0), temperature = LLVMGetParam(w.fn, 1), cache = LLVMGetParam(w.fn, 2);
  LLVMValueRef cards = cardIndex.empty() ? nullptr : x.table(cardIndex, ".cards"),
               consts = constants.empty() ? nullptr : x.table(constants, ".constants");
  for (uint32_t c = 0; c < C; ++c) {
    const RollClass& r = plan.classes[c];
    if (r.cards + r.tables == 0 && kernels[c].numCache == 0) continue;
    w.loop(zero, x.ci64(tiles), 1, "tile", [&](LLVMValueRef t) {
      LLVMValueRef base = w.add(LLVMBuildMul(b, t, perTile, ""), x.ci64(size_t(c) * kFields));
      auto get = [&](Field k) {
        return w.word(fields, w.add(base, x.ci64(k)));
      };
      LLVMValueRef count = get(Count), card = w.at(x.f64, cache, get(Card));
      if (r.cards) {
        LLVMValueRef from = w.at(x.i32, cards, get(CardFrom));
        w.loop(zero, LLVMBuildMul(b, count, x.ci64(r.cards), ""), W, "cards",
               [&](LLVMValueRef i) { w.store(w.gather(P, w.at(x.i32, from, i)), w.at(x.f64, card, i), 8); });
      }
      if (r.tables) {
        LLVMValueRef from = w.at(x.f64, consts, get(TableFrom)),
                     to = w.at(x.f64, card, LLVMBuildMul(b, count, x.ci64(r.cards), ""));
        w.loop(zero, LLVMBuildMul(b, count, x.ci64(r.tables), ""), W, "constants",
               [&](LLVMValueRef i) { w.store(w.load(x.vec(W), w.at(x.f64, from, i), 8), w.at(x.f64, to, i), 8); });
      }
      if (kernels[c].numCache) {
        LLVMValueRef own = w.at(x.f64, cache, get(Cache));
        w.loop(zero, count, 1, "component", [&](LLVMValueRef i) {
          LLVMValueRef args[] = {card, temperature, own, LLVMConstNull(x.ptr), i, count};
          LLVMBuildCall2(b, LLVMGlobalGetValueType(kernels[c].setup), kernels[c].setup, args, 6, "");
        });
      }
    });
  }
  setupEnd = LLVMBuildRetVoid(b);
  out.setup = w.fn;
}

template <class Result, class Place>
void RolledCircuit::addLongRows(const Writer& w, LLVMValueRef t2, LLVMValueRef t21, std::span<const LLVMValueRef> to,
                                LLVMTypeRef ty, Result&& result, Place&& place) {
  for (uint32_t k = 0; k < kTargets; ++k) {
    if (!to[k] || longRows[k].row.empty()) continue;
    const LongTables& l = longTables[k];
    LLVMValueRef mask = x.ci64(kFromZero - 1);
    auto term = [&](LLVMValueRef at) {
      LLVMValueRef p = w.word(l.terms, at), v = w.load(ty, result(LLVMBuildAnd(b, p, mask, "")), 8);
      return LLVMBuildSelect(b, LLVMBuildICmp(b, LLVMIntSLT, p, zero, ""), x.fp(LLVMBuildFNeg(b, v, "")), v, "");
    };
    w.loop(w.word(l.range, t2), w.word(l.range, t21), 1, "row", [&](LLVMValueRef i) {
      LLVMValueRef r = w.word(l.row, i), where = place(to[k], LLVMBuildAnd(b, r, mask, "")), begin = w.word(l.begin, i),
                   end = w.word(l.begin, w.add(i, x.ci64(1)));
      LLVMValueRef goesOn = LLVMBuildICmp(b, LLVMIntSLT, r, zero, "");
      LLVMValueRef empty = LLVMBuildOr(b, LLVMBuildICmp(b, LLVMIntEQ, begin, end, ""),
                                       LLVMBuildICmp(b, LLVMIntNE, LLVMBuildAnd(b, r, x.ci64(kFromZero), ""), zero, ""),
                                       "");  // starts from 0
      LLVMValueRef first = LLVMBuildSelect(b, goesOn, w.load(ty, where, 8),
                                           LLVMBuildSelect(b, empty, LLVMConstNull(ty), term(begin), ""), "");
      LLVMValueRef from = LLVMBuildSelect(b, LLVMBuildOr(b, goesOn, empty, ""), begin, w.add(begin, x.ci64(1)), "");
      LLVMBasicBlockRef before = LLVMGetInsertBlock(b), run = w.block("term"), done = w.block("row.done");
      LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntULT, from, end, ""), run, done);
      LLVMPositionBuilderAtEnd(b, run);
      LLVMValueRef q = LLVMBuildPhi(b, x.i64, "k"), sum = LLVMBuildPhi(b, ty, "sum");
      LLVMValueRef sum1 = x.fp(LLVMBuildFAdd(b, sum, term(q), "")), q1 = w.add(q, x.ci64(1));
      LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntULT, q1, end, ""), run, done);
      LLVMAddIncoming(q, &from, &before, 1);
      LLVMAddIncoming(q, &q1, &run, 1);
      LLVMAddIncoming(sum, &first, &before, 1);
      LLVMAddIncoming(sum, &sum1, &run, 1);
      LLVMPositionBuilderAtEnd(b, done);
      LLVMValueRef total = LLVMBuildPhi(b, ty, "total");
      LLVMAddIncoming(total, &first, &before, 1);
      LLVMAddIncoming(total, &sum1, &run, 1);
      w.store(total, where, 8);
    });
  }
}

// What a host asks for by vams_env: flow_mode, and the AC sources at the point.
void RolledCircuit::tellHost(const Writer& w, LLVMValueRef env, LLVMValueRef V, LLVMValueRef P,
                             LLVMValueRef temperature, LLVMValueRef abstime, LLVMValueRef prev) {
  if (modes.empty() && !acSources) return;
  auto when = [&](LLVMValueRef ptr, auto&& body) {
    LLVMBasicBlockRef yes = w.block("asked"), done = w.block("done");
    LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntNE, ptr, LLVMConstNull(x.ptr), ""), yes, done);
    LLVMPositionBuilderAtEnd(b, yes);
    body();
    LLVMBuildBr(b, done);
    LLVMPositionBuilderAtEnd(b, done);
  };
  when(env, [&] {
    auto field = [&](size_t at) {
      return w.load(x.ptr, w.at(x.i8, env, x.ci64(at)), 8);
    };
    if (!modes.empty()) {
      LLVMValueRef mode = field(offsetof(vams_env, flow_mode));
      when(mode, [&] { LLVMBuildMemCpy(b, mode, 1, modeTable, 1, x.ci64(modes.size())); });
    }
    if (acSources) {
      LLVMValueRef args[] = {V, P, LLVMConstNull(x.ptr), temperature, abstime, prev, env};
      when(field(offsetof(vams_env, ac)),
           [&] { LLVMBuildCall2(b, LLVMGlobalGetValueType(acSources), acSources, args, 7, ""); });
    }
  });
}

// Class c in tile t: its variables, its kernel on all its components there, its variables back.
void RolledCircuit::runClass(const Writer& w, const Frame& at, LLVMValueRef t, uint32_t c) {
  const bool resistOnly = at.pass == Pass::Resist, card = at.pass == Pass::Card;
  LLVMValueRef base = w.add(LLVMBuildMul(b, t, perTile, ""), x.ci64(size_t(c) * kFields));
  auto get = [&](Field k) {
    return w.word(fields, w.add(base, x.ci64(k)));
  };
  LLVMValueRef count = get(Count);
  LLVMBasicBlockRef run = w.block("class"), skip = w.block("next");
  LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntNE, count, zero, ""), run, skip);
  LLVMPositionBuilderAtEnd(b, run);
  LLVMValueRef null = LLVMConstNull(x.ptr);
  std::vector<LLVMValueRef> args{count,
                                 count,
                                 w.at(x.f64, at.in, get(Inputs)),
                                 w.at(x.f64, at.cache, get(Card)),
                                 w.at(x.f64, at.cache, get(Cache)),
                                 at.temperature,
                                 at.abstime,
                                 w.at(x.f64, at.results, get(Res))};
  if (!resistOnly) args.push_back(w.at(x.f64, at.results, get(Chg)));
  args.push_back(w.at(x.f64, at.results, get(Jr)));
  if (!resistOnly) args.push_back(w.at(x.f64, at.results, get(Jq)));
  const RollClass& r = plan.classes[c];
  LLVMValueRef cells = nullptr, own[2] = {null, null};
  // Each variable of the class in `which`, a vector at a time: whole(place in the tile's arrays, the first cell) where
  // the cells are neighbours, each(place, the cells) for the rest.
  auto variables = [&](const std::vector<uint8_t>& which, auto&& whole, auto&& each) {
    for (size_t k = 0; k < which.size(); ++k) {
      if (!which[k]) continue;
      LLVMValueRef first = LLVMBuildMul(b, count, x.ci64(k), ""), split = adjacent[c][k] ? get(Whole) : zero;
      if (adjacent[c][k])
        w.loop(zero, split, W, "variables",
               [&](LLVMValueRef i) { whole(w.add(first, i), w.word(cells, w.add(first, i))); });
      w.loop(split, count, W, "variable",
             [&](LLVMValueRef i) { each(w.add(first, i), w.at(x.i32, cells, w.add(first, i))); });
    }
  };
  if (!r.loads.empty()) {
    cells = w.at(x.i32, memoryTable, get(MemoryFrom));
    own[0] = w.at(x.f64, at.before, get(Memory)), own[1] = w.at(x.f64, at.after, get(Memory));
    if (!card)
      variables(
          r.loads,
          [&](LLVMValueRef place, LLVMValueRef cell) {
            w.store(w.load(x.vec(W), w.at(x.f64, at.accepted, cell), 8), w.at(x.f64, own[0], place), 8);
          },
          [&](LLVMValueRef place, LLVMValueRef index) {
            w.store(w.gather(at.accepted, index), w.at(x.f64, own[0], place), 8);
          });
  }
  args.insert(args.end(), {own[0], own[1], null});
  std::vector<LLVMTypeRef> types;
  for (LLVMValueRef a : args) types.push_back(LLVMTypeOf(a));
  LLVMBuildCall2(b, LLVMFunctionType(x.i32, types.data(), static_cast<unsigned>(types.size()), 0),
                 card         ? kernels[c].nodes
                 : resistOnly ? evaluated[c].resist
                              : evaluated[c].nodes,
                 args.data(), static_cast<unsigned>(args.size()), "");
  if (!card)
    variables(
        r.stores,
        [&](LLVMValueRef place, LLVMValueRef cell) {
          w.store(w.load(x.vec(W), w.at(x.f64, own[1], place), 8), w.at(x.f64, at.coming, cell), 8);
        },
        [&](LLVMValueRef place, LLVMValueRef index) {
          w.scatter(w.load(x.vec(W), w.at(x.f64, own[1], place), 8), at.coming, index);
        });
  LLVMBuildBr(b, skip);
  LLVMPositionBuilderAtEnd(b, skip);
}

// The sums of a tile that are made in vectors.
void RolledCircuit::addGroups(const Writer& w, LLVMValueRef t2, LLVMValueRef t21, std::span<const LLVMValueRef> to,
                              LLVMValueRef results) {
  for (size_t k = 0; k < groups.size(); ++k) {
    const Group& g = groups[k];
    if (!to[g.target]) continue;
    w.loop(w.word(groupRange[k], t2), w.word(groupRange[k], t21), 1, "sum", [&](LLVMValueRef i) {
      LLVMValueRef line = w.at(x.i32, groupColumns[k], LLVMBuildMul(b, i, x.ci64(g.words), ""));
      uint32_t word = 0;
      auto slice = [&](uint32_t c) {
        return (g.slices >> c & 1) != 0;
      };
      auto column = [&](uint32_t c) {  // in turn: an index, or where W of them stand
        LLVMValueRef p = w.at(x.i32, line, x.ci64(word));
        word += slice(c) ? 1 : W;
        return slice(c) ? w.word(p, zero) : p;
      };
      auto read = [&](LLVMValueRef base, uint32_t c, LLVMValueRef index) {
        return slice(c) ? w.load(x.vec(W), w.at(x.f64, base, index), 8) : w.gather(base, index);
      };
      LLVMValueRef row = column(0), sum = g.goesOn     ? read(to[g.target], 0, row)
                                          : g.fromZero ? x.constF(0.0, W)
                                                       : nullptr;
      for (uint32_t c = 0; c < g.terms; ++c) sum = plus(sum, read(results, c + 1, column(c + 1)), g.signs >> c & 1);
      if (!sum) sum = x.constF(0.0, W);
      if (slice(0))
        w.store(sum, w.at(x.f64, to[g.target], row), 8);
      else
        w.scatter(sum, to[g.target], row);
    });
  }
}

void RolledCircuit::copyCardEntries(const Writer& w, int q, LLVMValueRef cache, LLVMValueRef into) {
  LLVMValueRef cells = w.at(x.f64, cache, x.ci64(cardCells[q]));
  const auto [runs, some, single] = copyTable[q];
  auto each = [&](int k, unsigned step, auto&& body) {
    if (copyTable[q][k]) w.loop(zero, x.ci64(copies[q][k].size()), step, "card", body);
  };
  each(0, 2, [&, runs](LLVMValueRef i) {
    w.loop(w.word(runs, i), w.word(runs, w.add(i, x.ci64(1))), W, "card.run",
           [&](LLVMValueRef e) { w.store(w.load(x.vec(W), w.at(x.f64, cells, e), 8), w.at(x.f64, into, e), 8); });
  });
  each(1, 2, [&, some](LLVMValueRef i) {
    LLVMValueRef e = w.word(some, i), at = w.at(x.f64, into, e),
                 which = LLVMBuildTrunc(b, w.load(x.i32, w.at(x.i32, some, w.add(i, x.ci64(1))), 4),
                                        LLVMIntTypeInContext(x.c, W), "");
    w.store(LLVMBuildSelect(b, LLVMBuildBitCast(b, which, LLVMVectorType(x.i1, W), ""),
                            w.load(x.vec(W), w.at(x.f64, cells, e), 8), w.load(x.vec(W), at, 8), ""),
            at, 8);
  });
  each(2, 1, [&, single](LLVMValueRef i) {
    LLVMValueRef e = w.word(single, i);
    w.store(w.load(x.f64, w.at(x.f64, cells, e), 8), w.at(x.f64, into, e), 8);
  });
}

void RolledCircuit::scalarKernel(Pass pass) {
  const bool resistOnly = pass == Pass::Resist, card = pass == Pass::Card;
  // (V, P, cache, temperature, abstime, RES, [CHG,] JR, [JQ,] prev, next, env)
  std::vector<LLVMTypeRef> params{x.ptr, x.ptr, x.ptr, x.f64, x.f64, x.ptr, x.ptr, x.ptr, x.ptr, x.ptr, x.ptr, x.ptr};
  if (resistOnly) params.resize(10);
  if (card) params = {x.ptr, x.f64};
  Writer w = function(card         ? "_card"
                      : resistOnly ? "_eval_nodes_resist"
                                   : "_eval_nodes",
                      card ? x.voidTy : x.i32, params);
  LLVMValueRef V = card ? nullptr : LLVMGetParam(w.fn, 0), cache = LLVMGetParam(w.fn, card ? 0 : 2),
               temperature = LLVMGetParam(w.fn, card ? 1 : 3),
               abstime = card ? LLVMConstReal(x.f64, 0.0) : LLVMGetParam(w.fn, 4);
  LLVMValueRef to[kTargets] = {};
  if (card) {
    for (int q = 0; q < 2; ++q)
      if (hasCards(q)) to[ToCardR + q] = w.at(x.f64, cache, x.ci64(cardCells[q]));
  } else {
    to[ToRes] = LLVMGetParam(w.fn, 5), to[ToJr] = LLVMGetParam(w.fn, resistOnly ? 6 : 7);
    if (!resistOnly) to[ToChg] = LLVMGetParam(w.fn, 6), to[ToJq] = LLVMGetParam(w.fn, 8);
  }
  LLVMValueRef in = LLVMBuildAlloca(b, LLVMArrayType2(x.f64, std::max(mostInputs, 1u)), "inputs"),
               results = LLVMBuildAlloca(b, LLVMArrayType2(x.f64, std::max(mostOut, 1u)), "results");
  LLVMSetAlignment(in, 64);
  LLVMSetAlignment(results, 64);
  // The variables a tile has, before and after: every other keeps its value.
  LLVMValueRef accepted = card ? nullptr : LLVMGetParam(w.fn, resistOnly ? 7 : 9),
               coming = card ? nullptr : LLVMGetParam(w.fn, resistOnly ? 8 : 10), before = nullptr, after = nullptr;
  if (!card) {
    size_t kept = written.size();
    while (kept > 0 && written[kept - 1]) --kept;
    if (kept > 0) LLVMBuildMemCpy(b, coming, 8, accepted, 8, x.ci64(8ull * kept));
  }
  if (mostMemory)
    before = LLVMBuildAlloca(b, LLVMArrayType2(x.f64, mostMemory), "before"),
    after = LLVMBuildAlloca(b, LLVMArrayType2(x.f64, mostMemory), "after");
  if (F) {
    LLVMValueRef own = w.at(x.f64, results, x.ci64(flowsAt));
    if (!card) LLVMBuildMemCpy(b, own, 8, w.at(x.f64, V, x.ci64(target.nets)), 8, x.ci64(8ull * F));
    w.store(LLVMConstReal(x.f64, 1.0), w.at(x.f64, own, x.ci64(F)), 8);
  }
  if (card) {  // (what the card decides is the same whatever is read here)
    LLVMBuildMemSet(b, in, LLVMConstNull(x.i8), x.ci64(8ull * std::max(mostInputs, 1u)), 8);
    if (before) LLVMBuildMemSet(b, before, LLVMConstNull(x.i8), x.ci64(8ull * mostMemory), 8);
  }
  const Frame frame{pass, cache, temperature, abstime, in, results, accepted, coming, before, after};
  w.loop(zero, x.ci64(tiles), 1, "tile", [&](LLVMValueRef t) {
    LLVMValueRef next = w.add(t, x.ci64(1));
    if (!card)
      w.loop(w.word(sliceStart, t), w.word(sliceStart, next), 2, "slices", [&](LLVMValueRef i) {
        LLVMValueRef into = w.at(x.f64, in, w.word(sliceTable, i)),
                     from = w.at(x.f64, V, w.word(sliceTable, w.add(i, x.ci64(1))));
        w.store(w.load(x.vec(W), from, 8), into, 8);
      });
    if (!card)
      w.loop(w.word(inputStart, t), w.word(inputStart, next), W + 1, "inputs", [&](LLVMValueRef i) {
        LLVMValueRef into = w.at(x.f64, in, w.word(inputTable, i));
        w.store(w.gather(V, w.at(x.i32, inputTable, w.add(i, x.ci64(1)))), into, 8);
      });
    for (uint32_t c = 0; c < C; ++c) runClass(w, frame, t, c);
    LLVMValueRef t2 = LLVMBuildMul(b, t, x.ci64(2), ""), t21 = w.add(t2, x.ci64(1));
    addGroups(w, t2, t21, to, results);
    addLongRows(
        w, t2, t21, to, x.f64, [&](LLVMValueRef p) { return w.at(x.f64, results, p); },
        [&](LLVMValueRef base, LLVMValueRef row) { return w.at(x.f64, base, row); });
  });
  if (card) {
    LLVMBuildRetVoid(b);
    LLVMSetLinkage(w.fn, LLVMInternalLinkage);
    LLVMPositionBuilderBefore(b, setupEnd);
    LLVMValueRef args[] = {LLVMGetParam(out.setup, 2), LLVMGetParam(out.setup, 1)};
    LLVMBuildCall2(b, LLVMGlobalGetValueType(w.fn), w.fn, args, 2, "");
    return;
  }
  for (int q = 0; q < 2; ++q)
    if (to[ToJr + q]) copyCardEntries(w, q, cache, to[ToJr + q]);
  tellHost(w, LLVMGetParam(w.fn, resistOnly ? 9 : 11), V, LLVMGetParam(w.fn, 1), temperature, abstime, accepted);
  LLVMBuildRet(b, x.ci32(0));
  (resistOnly ? out.resist : out.nodes) = w.fn;
}

// A group of W circuits, one per lane: so every table names whole vectors.
struct RolledCircuit::Batch {
  const Writer& w;
  LLVMValueRef i = nullptr;                          // the group's first circuit
  LLVMValueRef next = nullptr, firstCell = nullptr;  // of the tile: the one after it; its first cell of the cache
  LLVMValueRef V, cache, accepted, coming;
  std::array<LLVMValueRef, kTargets> to;
  LLVMValueRef in, results, cells, before, after, held;  // vectors
  LLVMTypeRef vec;

  LLVMValueRef wide(LLVMValueRef k) const { return LLVMBuildMul(w.b, k, w.x.ci64(w.W), ""); }
  LLVMValueRef own(LLVMValueRef buffer, LLVMValueRef k) const { return w.at(w.x.f64, buffer, wide(k)); }
  LLVMValueRef column(LLVMValueRef base, LLVMValueRef k) const {  // &X[k * stride + i]
    return w.at(w.x.f64, base, w.add(LLVMBuildMul(w.b, k, LLVMGetParam(w.fn, 1), ""), i));
  }
  void copy(LLVMValueRef from, LLVMValueRef into) const { w.store(w.load(vec, from, 8), into, 8); }
  template <class Body>
  void lanes(Body&& body) const {
    w.loop(w.x.ci64(0), w.x.ci64(w.W), 1, "lane", body);
  }
};

// (n, stride, V, P, cache, temperature, abstime, RES, CHG, JR, JQ, prev, next, envs)
void RolledCircuit::batchKernel() {
  Writer w =
      function("_eval_nodes_batch", x.i32,
               {x.i64, x.i64, x.ptr, x.ptr, x.ptr, x.f64, x.f64, x.ptr, x.ptr, x.ptr, x.ptr, x.ptr, x.ptr, x.ptr});
  auto buffer = [&](uint64_t n, const char* label) {
    LLVMValueRef a = LLVMBuildAlloca(b, LLVMArrayType2(x.f64, std::max<uint64_t>(n, 1) * W), label);
    LLVMSetAlignment(a, 64);
    return a;
  };
  auto param = [&](unsigned k) {
    return LLVMGetParam(w.fn, k);
  };
  Batch at{.w = w,
           .V = param(2),
           .cache = param(4),
           .accepted = param(11),
           .coming = param(12),
           .to = {param(7), param(8), param(9), param(10)},
           .in = buffer(mostInputs, "inputs"),
           .results = buffer(mostOut, "results"),
           .cells = buffer(mostCache, "cells"),
           .before = buffer(mostMemory, "before"),
           .after = buffer(mostMemory, "after"),
           .held = buffer(W, "held"),
           .vec = x.vec(W)};
  cacheStart = x.table(cacheFrom, ".cache.tile");
  w.loop(zero, param(0), W, "circuits", [&](LLVMValueRef i) {
    at.i = i;
    if (std::ranges::contains(written, 0))
      w.loop(zero, x.ci64(target.state), 1, "state",
             [&](LLVMValueRef k) { at.copy(at.column(at.accepted, k), at.column(at.coming, k)); });
    if (F) {
      w.loop(zero, x.ci64(F), 1, "flow", [&](LLVMValueRef f) {
        at.copy(at.column(at.V, w.add(f, x.ci64(target.nets))), at.own(at.results, w.add(f, x.ci64(flowsAt))));
      });
      w.store(x.constF(1.0, W), at.own(at.results, x.ci64(flowsAt + F)), 8);
    }
    w.loop(zero, x.ci64(tiles), 1, "tile", [&](LLVMValueRef t) {
      at.next = w.add(t, x.ci64(1)), at.firstCell = w.word(cacheStart, t);
      fetchInputs(at, t);
      for (uint32_t c = 0; c < C; ++c) runClass(at, t, c);
      LLVMValueRef t2 = LLVMBuildMul(b, t, x.ci64(2), ""), t21 = w.add(t2, x.ci64(1));
      for (size_t k = 0; k < groups.size(); ++k)
        if (at.to[groups[k].target]) addGroup(at, t2, t21, k);
      addLongRows(
          w, t2, t21, at.to, at.vec, [&](LLVMValueRef p) { return at.own(at.results, p); },
          [&](LLVMValueRef base, LLVMValueRef row) { return at.column(base, row); });
    });
    copyCardEntries(at);
  });
  if (!modes.empty() || acSources) tellHosts(w);
  LLVMBuildRet(b, x.ci32(0));
  out.batch = w.fn;
}

void RolledCircuit::fetchInputs(const Batch& at, LLVMValueRef t) {
  const Writer& w = at.w;
  w.loop(w.word(sliceStart, t), w.word(sliceStart, at.next), 2, "slices", [&](LLVMValueRef k) {
    LLVMValueRef into = w.word(sliceTable, k), from = w.word(sliceTable, w.add(k, x.ci64(1)));
    at.lanes([&](LLVMValueRef l) { at.copy(at.column(at.V, w.add(from, l)), at.own(at.in, w.add(into, l))); });
  });
  w.loop(w.word(inputStart, t), w.word(inputStart, at.next), W + 1, "inputs", [&](LLVMValueRef k) {
    LLVMValueRef into = w.word(inputTable, k);
    at.lanes([&](LLVMValueRef l) {
      at.copy(at.column(at.V, w.word(inputTable, w.add(w.add(k, l), x.ci64(1)))), at.own(at.in, w.add(into, l)));
    });
  });
}

void RolledCircuit::runClass(const Batch& at, LLVMValueRef t, uint32_t c) {
  const Writer& w = at.w;
  const RollClass& r = plan.classes[c];
  LLVMValueRef base = w.add(LLVMBuildMul(b, t, perTile, ""), x.ci64(size_t(c) * kFields));
  auto get = [&](Field k) {
    return w.word(fields, w.add(base, x.ci64(k)));
  };
  LLVMValueRef count = get(Count);
  LLVMBasicBlockRef run = w.block("class"), skip = w.block("next");
  LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntNE, count, zero, ""), run, skip);
  LLVMPositionBuilderAtEnd(b, run);
  // What the class reads of the cache: what its set-up computed, seldom the card itself.
  const bool readsCard = LLVMGetFirstUse(LLVMGetParam(evaluated[c].nodes, 3)) != nullptr;
  w.loop(get(readsCard ? Card : Cache), w.add(get(Cache), LLVMBuildMul(b, count, x.ci64(evaluated[c].numCache), "")), 1,
         "cell", [&](LLVMValueRef k) {
           at.copy(at.column(at.cache, k), at.own(at.cells, LLVMBuildSub(b, k, at.firstCell, "")));
         });
  LLVMValueRef variables[2] = {at.own(at.before, get(Memory)), at.own(at.after, get(Memory))};
  auto memory = [&](const std::vector<uint8_t>& which, auto&& body) {  // (place in the tile's arrays, cell)
    for (size_t k = 0; k < which.size(); ++k)
      if (which[k])
        w.loop(zero, get(Own), 1, "variable", [&](LLVMValueRef j) {
          j = w.add(LLVMBuildMul(b, count, x.ci64(k), ""), j);
          body(j, w.word(memoryTable, w.add(get(MemoryFrom), j)));
        });
  };
  auto cellsAt = [&](Field k) {
    return at.own(at.cells, LLVMBuildSub(b, get(k), at.firstCell, ""));
  };
  memory(r.loads,
         [&](LLVMValueRef j, LLVMValueRef cell) { at.copy(at.column(at.accepted, cell), at.own(variables[0], j)); });
  LLVMValueRef args[] = {at.wide(get(Own)),
                         at.wide(count),
                         at.own(at.in, get(Inputs)),
                         cellsAt(Card),
                         cellsAt(Cache),
                         LLVMGetParam(w.fn, 5),
                         LLVMGetParam(w.fn, 6),
                         at.own(at.results, get(Res)),
                         at.own(at.results, get(Chg)),
                         at.own(at.results, get(Jr)),
                         at.own(at.results, get(Jq)),
                         variables[0],
                         variables[1],
                         LLVMConstNull(x.ptr)};
  LLVMBuildCall2(b, LLVMGlobalGetValueType(evaluated[c].nodes), evaluated[c].nodes, args, 14, "");
  memory(r.stores,
         [&](LLVMValueRef j, LLVMValueRef cell) { at.copy(at.own(variables[1], j), at.column(at.coming, cell)); });
  LLVMBuildBr(b, skip);
  LLVMPositionBuilderAtEnd(b, skip);
}

void RolledCircuit::addGroup(const Batch& at, LLVMValueRef t2, LLVMValueRef t21, size_t k) {
  const Writer& w = at.w;
  const Group& g = groups[k];
  LLVMValueRef to = at.to[g.target];
  w.loop(w.word(groupRange[k], t2), w.word(groupRange[k], t21), 1, "sum", [&](LLVMValueRef v) {
    LLVMValueRef line = w.at(x.i32, groupColumns[k], LLVMBuildMul(b, v, x.ci64(g.words), ""));
    // A row can stand in several lanes, and is added to once: what it held first.
    if (g.goesOn)
      at.lanes([&](LLVMValueRef l) {
        at.copy(at.column(to, g.slices & 1 ? w.add(w.word(line, zero), l) : w.word(line, l)), at.own(at.held, l));
      });
    at.lanes([&](LLVMValueRef l) {
      uint32_t word = 0;
      auto number = [&](uint32_t c) {
        const bool slice = g.slices >> c & 1;
        LLVMValueRef p = w.word(line, slice ? x.ci64(word) : w.add(l, x.ci64(word)));
        word += slice ? 1 : W;
        return slice ? w.add(p, l) : p;
      };
      LLVMValueRef row = number(0);
      LLVMValueRef sum = g.goesOn ? w.load(at.vec, at.own(at.held, l), 8) : g.fromZero ? x.constF(0.0, W) : nullptr;
      for (uint32_t c = 0; c < g.terms; ++c)
        sum = plus(sum, w.load(at.vec, at.own(at.results, number(c + 1)), 8), g.signs >> c & 1);
      w.store(sum ? sum : x.constF(0.0, W), at.column(to, row), 8);
    });
  });
}

void RolledCircuit::copyCardEntries(const Batch& at) {
  const Writer& w = at.w;
  for (int q = 0; q < 2; ++q) {
    std::vector<uint32_t> cards;
    for (uint32_t e = 0; e < E; ++e)
      if (carded[q][e]) cards.push_back(e);
    if (cards.empty()) continue;
    LLVMValueRef which = x.table(cards, ".card.batch");
    w.loop(zero, x.ci64(cards.size()), 1, "card", [&](LLVMValueRef k) {
      LLVMValueRef e = w.word(which, k);
      at.copy(at.column(at.cache, w.add(e, x.ci64(cardCells[q]))), at.column(at.to[ToJr + q], e));
    });
  }
}

// Each circuit's own environment, if there are any.
void RolledCircuit::tellHosts(const Writer& w) {
  LLVMValueRef envs = LLVMGetParam(w.fn, 13), some = LLVMBuildICmp(b, LLVMIntNE, envs, LLVMConstNull(x.ptr), "");
  auto one = [&](size_t n, const char* label) {
    return LLVMBuildAlloca(b, LLVMArrayType2(x.f64, std::max<size_t>(n, 1)), label);
  };
  LLVMValueRef v = one(target.nets + target.flows, "v"), P = one(m.params.size(), "P"),
               state = one(target.state, "state");
  w.loop(zero, LLVMBuildSelect(b, some, LLVMGetParam(w.fn, 0), zero, ""), 1, "environment", [&](LLVMValueRef i) {
    auto fetch = [&](size_t n, unsigned from, LLVMValueRef into) {
      w.loop(zero, x.ci64(acSources ? n : 0), 1, "fetch", [&](LLVMValueRef k) {
        LLVMValueRef column = w.add(LLVMBuildMul(b, k, LLVMGetParam(w.fn, 1), ""), i);
        w.store(w.load(x.f64, w.at(x.f64, LLVMGetParam(w.fn, from), column), 8), w.at(x.f64, into, k), 8);
      });
    };
    fetch(target.nets + target.flows, 2, v);
    fetch(input.params == kNone32 ? m.params.size() : input.params, 3, P);
    fetch(target.state, 11, state);
    tellHost(w, w.at(x.i8, envs, LLVMBuildMul(b, i, x.ci64(sizeof(vams_env)), "")), v, P, LLVMGetParam(w.fn, 5),
             LLVMGetParam(w.fn, 6), state);
  });
}

}  // namespace

std::optional<RolledKernels> emitRolled(Unit& x, const RollInput& input, const RollTarget& target, const RollPlan& plan,
                                        const StringInterner& strings, const std::string& name, LLVMValueRef acSources,
                                        bool batch) {
  RolledCircuit circuit(x, input, target, plan, strings, name);
  if (!circuit.make()) return std::nullopt;
  return circuit.emit(acSources, batch);
}

std::optional<RolledKernels> emitRolledResist(Unit& x, const RollInput& input, const RollTarget& target,
                                              const RollPlan& plan, const StringInterner& strings,
                                              const std::string& name) {
  RolledCircuit circuit(x, input, target, plan, strings, name);
  if (!circuit.make()) return std::nullopt;
  return circuit.emitResist();
}

}  // namespace vams::be
