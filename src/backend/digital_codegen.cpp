// Machine code for a compiled digital design (runtime/vams_dig.h describes the run time).
//
// Every body (a process, a task, a function) becomes `int32 vd_code_<k>(vd_hot*, Thread*)`:
// a state machine with one block per instruction of the reference simulator's code
// (src/run/digital_sim.h, SOp), entered through a switch on Thread::pc, so a suspended
// process resumes where it stopped with nothing else to restore (its live values are in
// storage and in the thread's own stacks, which the kernel keeps). Jumps, conditional
// jumps and blocking assignments are compiled; the other instructions (timing controls,
// task calls, system tasks, fork, disable, ...) call `vd_step`, the kernel's instruction
// interpreter, which keeps them one implementation with `vera --run`.
//
// Expressions of at most 64 bits are compiled on two 64-bit planes per value (base/logic.h:
// a = value, b = unknown), every operator exactly as lv:: computes it: a value with no x or
// z bit costs one test more than two-state code. What is not compiled (wider values, reals,
// function calls and system functions, memories, automatic variables) is evaluated by the
// kernel (`vd_eval`): the reference simulator's ExprEval over the same storage.
//
// This file: the module of a design (compileDigitalProgram): bodies and expressions of one shape share a function
// (vams/dig/canon.h), the kernels (digital_cycle.cpp), the image, the tables of vd_program, `main`. The code itself:
// digital_code.h.
#include <algorithm>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <format>

#include "digital_batch.h"
#include "digital_code.h"
#include "digital_fuse.h"
#include "vams_core.h"
#include "vams/base/stages.h"

namespace vams::be {
using namespace digital;

static constexpr size_t kMostBody =
    12000;  // instructions of a function with many branches that is compiled as well as LLVM can

// vams_core_digital (runtime/vams_core.h) and the entries that hand it to libvamscore.a.
static void emitTurns(Unit& x, const DigitalTurnSpec& turn, LLVMValueRef program, size_t imageBytes) {
  const LLVMValueRef null = LLVMConstNull(x.ptr);
  const auto table = [&](LLVMTypeRef type, std::vector<LLVMValueRef> values, const char* name) {
    return values.empty() ? null : x.privateConstant(LLVMConstArray2(type, values.data(), values.size()), name);
  };
  const auto of = [&](const std::vector<DigitalTurnSpec::Value>& all, LLVMTypeRef type, const char* name, auto&& one) {
    std::vector<LLVMValueRef> values;
    for (const DigitalTurnSpec::Value& v : all) values.push_back(one(v));
    return table(type, std::move(values), name);
  };
  const auto name = [&](const DigitalTurnSpec::Value& v) {
    return x.cstring(v.name);
  };
  const auto kind = [&](const DigitalTurnSpec::Value& v) {
    return LLVMConstInt(x.i8, v.kind, 0);
  };
  const auto place = [&](const DigitalTurnSpec::Value& v) {
    return x.ci32(v.place);
  };
  const auto numbers = [&](const std::vector<uint32_t>& all, const char* label) {
    std::vector<LLVMValueRef> values;
    for (uint32_t v : all) values.push_back(x.ci32(v));
    return table(x.i32, std::move(values), label);
  };
  std::vector<uint32_t> places;
  for (const auto* all : {&turn.in, &turn.out})
    for (const DigitalTurnSpec::Value& v : *all)
      if (!turn.device) places.insert(places.end(), {v.decl, v.bit});
  // ponytail: a kernel and three times the image; measured at 47 KB for a flip-flop and 620 KB for an RV32 system.
  const uint32_t roughly = static_cast<uint32_t>(std::min<size_t>(sizeof(dig::Kernel) + 3 * imageBytes, UINT32_MAX));
  LLVMValueRef fields[] = {x.ci32(VAMS_CORE_DIGITAL_VERSION),
                           x.ci32(sizeof(vams_core_digital)),
                           LLVMConstReal(x.f64, turn.tick),
                           x.ci32(static_cast<uint32_t>(turn.in.size())),
                           x.ci32(static_cast<uint32_t>(turn.out.size())),
                           of(turn.in, x.ptr, "in_names", name),
                           of(turn.out, x.ptr, "out_names", name),
                           of(turn.in, x.i8, "in_kinds", kind),
                           of(turn.out, x.i8, "out_kinds", kind),
                           turn.device ? of(turn.in, x.i32, "in_states", place) : null,
                           turn.device ? of(turn.out, x.i32, "out_fields", place) : null,
                           x.ci32(static_cast<uint32_t>(turn.kept.size())),
                           x.ci32(static_cast<uint32_t>(turn.carried.size())),
                           numbers(turn.kept, "kept"),
                           numbers(turn.carried, "carried"),
                           x.ci32(turn.noValue),
                           x.ci32(roughly),
                           program,
                           numbers(places, "places")};
  const LLVMValueRef init = LLVMConstStructInContext(x.c, fields, static_cast<unsigned>(std::size(fields)), 0);
  const LLVMValueRef record = LLVMAddGlobal(x.mod, LLVMTypeOf(init), (turn.symbol + "digital").c_str());
  LLVMSetInitializer(record, init), LLVMSetGlobalConstant(record, 1);
  const auto entry = [&](const char* own, const char* library, LLVMTypeRef result, std::vector<LLVMTypeRef> params,
                         bool first) {
    const LLVMValueRef f =
        LLVMAddFunction(x.mod, (turn.symbol + own).c_str(),
                        LLVMFunctionType(result, params.data(), static_cast<unsigned>(params.size()), 0));
    std::vector<LLVMValueRef> args;
    if (first) args.push_back(record);
    for (unsigned i = 0; i < params.size(); ++i) args.push_back(LLVMGetParam(f, i));
    if (first) params.insert(params.begin(), x.ptr);
    const LLVMTypeRef type = LLVMFunctionType(result, params.data(), static_cast<unsigned>(params.size()), 0);
    LLVMPositionBuilderAtEnd(x.b, LLVMAppendBasicBlockInContext(x.c, f, "entry"));
    const LLVMValueRef r = LLVMBuildCall2(x.b, type, LLVMAddFunction(x.mod, library, type), args.data(),
                                          static_cast<unsigned>(args.size()), "");
    result == x.voidTy ? LLVMBuildRetVoid(x.b) : LLVMBuildRet(x.b, r);
  };
  entry("open", "vams_turn_open", x.ptr, {x.ptr}, true);
  entry("turn", "vams_turn", x.voidTy, {x.ptr, x.ptr}, false);
  entry("close", "vams_turn_close", x.voidTy, {x.ptr}, false);
}

ObjectCode compileDigitalProgram(const dig::Kernel& image, const std::string& bytes, const CodegenOptions& options,
                                 const TargetInfo& target, IrDump dump, const char* programName,
                                 const DigitalModelSpec* model, const DigitalTurnSpec* turn) {
  initLlvm();
  Unit x(options, target);
  x.digital = true;
  x.tag = model ? model->name : programName ? programName : "program";
  Gen g(x, image);
  g.findDraws();
  CycleTables cycles;
  const bool whole = !model && !turn && (!programName || programName == std::string_view(kOrdinaryProgram));
  if (whole) cycles = emitCycles(x, image);
  g.clocks = cycles.numComponents != 0;
  g.derived = &cycles.derived;
  g.cycles = cycles.numComponents ? &cycles : nullptr;
  if (std::getenv("VERA_DIG_STATS") && whole) std::fprintf(stderr, "vera digital components:%s\n", cycles.note.c_str());
  // Bodies and expression functions grouped by Canon key: a group of several is one function
  // reading its ids from per-member tables. VERA_DIG_SHARE=0: one function each.
  const bool share = testSwitch("VERA_DIG_SHARE") != '0';
  struct Member {
    uint32_t id;
    std::vector<uint32_t> table;  // its ids (Canon::table)
  };
  struct Group {
    std::vector<Member> members;
    std::unique_ptr<Canon> canon;  // the first member's
  };
  std::vector<Group> groups;
  std::unordered_map<std::string, uint32_t> byKey;
  auto classify = [&](uint32_t id, bool isCode) {
    auto c = std::make_unique<Canon>(image);
    if (isCode) c->marks = &cycles.derived;
    bool clock = false;  // a clock's thread is not shared: its code calls the kernel at the loop's head
    for (const dig::Plan::Clock& x : image.plan.clocks) clock = clock || (isCode && x.code == id);
    c->key.push_back(!isCode ? 'X' : g.staticCode[id] ? 'S' : clock ? 'K' : 'C');
    if (isCode)
      c->code(id);
    else
      c->expr(id);
    std::vector<uint32_t> table;
    c->table(table);
    auto [it, isNew] = byKey.try_emplace(c->key, static_cast<uint32_t>(groups.size()));
    if (isNew) groups.push_back(Group{{}, std::move(c)});
    groups[it->second].members.push_back({id, std::move(table)});
    return it->second;
  };
  auto idle = [](const std::vector<uint8_t>& of, size_t i) {
    return i < of.size() && of[i];
  };  // no code: the interpreter does what there is to do outside the kernels
  std::vector<uint32_t> codeGroup(image.codes.size(), kNone32);
  if (share)
    for (uint32_t k = 0; k < image.codes.size(); ++k)
      if (!idle(cycles.idleCode, k)) codeGroup[k] = classify(k, true);
  std::vector<uint8_t> wanted(image.exprs.size(), 0);
  auto want = [&](uint32_t id) {
    if (id < wanted.size() && g.narrow(id) && g.compiled(id)) wanted[id] = 1;
  };
  for (size_t a = 0; a < image.assigns.size(); ++a)
    if (!idle(cycles.idleAssign, a)) want(image.assigns[a].expr);
  for (const dig::EventControl& ec : image.eventControls)
    for (const dig::EventItem& it : ec.items)
      if (it.edge != 4) want(it.expr);
  std::vector<uint32_t> exprGroup(image.exprs.size(), kNone32);
  if (share)
    for (uint32_t id = 0; id < image.exprs.size(); ++id)
      if (wanted[id]) exprGroup[id] = classify(id, false);
  // The tables: per member of a group of several, its ids.
  std::vector<uint32_t> data{0}, codeOff(image.codes.size(), 0), exprOff;
  bool anyShared = false, anySharedExpr = false;
  for (const Group& gr : groups) {
    if (gr.members.size() < 2) continue;
    bool isCode = gr.canon->key[0] != 'X';
    if (!isCode && exprOff.empty()) exprOff.assign(image.exprs.size(), 0);
    for (const Member& m : gr.members) {
      (isCode ? codeOff : exprOff)[m.id] = static_cast<uint32_t>(data.size());
      data.insert(data.end(), m.table.begin(), m.table.end());
    }
    anyShared = true;
    anySharedExpr = anySharedExpr || !isCode;
  }
  if (anyShared) {
    g.relData = x.table(data, "vd_rel_data", 4);
    g.relCode = x.table(codeOff, "vd_rel_code", 4);
    if (anySharedExpr) g.relExpr = x.table(exprOff, "vd_rel_expr", 4);
  }
  std::vector<LLVMValueRef> groupFn(groups.size(), nullptr);
  uint32_t sharedCodes = 0, sharedExprs = 0;
  endStage("sharing of bodies");
  LLVMValueRef fusion = Fuse(g).make();
  endStage("fusion");
  g.fused = fusion;
  std::vector<LLVMValueRef> codes;
  for (uint32_t k = 0; k < image.codes.size(); ++k) {
    uint32_t gi = codeGroup[k];
    if (idle(cycles.idleCode, k)) {
      codes.push_back(LLVMConstNull(x.ptr));
      continue;
    }
    if (gi == kNone32 || groups[gi].members.size() < 2) {
      codes.push_back(g.body(k));
      continue;
    }
    if (!groupFn[gi])
      groupFn[gi] = g.body(k, groups[gi].canon.get());
    else
      ++sharedCodes;
    codes.push_back(groupFn[gi]);
  }
  // Continuous assignments and event controls: their expressions as functions of their own.
  std::vector<LLVMValueRef> exprs(image.exprs.size(), LLVMConstNull(x.ptr));
  for (uint32_t id = 0; id < image.exprs.size(); ++id) {
    if (!wanted[id]) continue;
    uint32_t gi = exprGroup[id];
    if (gi == kNone32 || groups[gi].members.size() < 2) {
      exprs[id] = g.exprFn(id);
      continue;
    }
    if (!groupFn[gi])
      groupFn[gi] = g.exprFn(id, groups[gi].canon.get());
    else
      ++sharedExprs;
    exprs[id] = groupFn[gi];
  }

  // LLVM's work on a function grows with its instructions times its blocks (the ranges in which values live): one with
  // the text of many calls, branches and all, is compiled quickly rather than well. (Long runs without branches are
  // cut: llvm_split.cpp.)
  for (LLVMValueRef f = LLVMGetFirstFunction(x.mod); f; f = LLVMGetNextFunction(f)) {
    const bool hot = LLVMGetStringAttributeAtIndex(f, LLVMAttributeFunctionIndex, kCycleFunction.data(),
                                                   static_cast<unsigned>(kCycleFunction.size()));
    const size_t size = instructionCount(f);
    if (!coldFunction(f) && size > kMostBody && size * LLVMCountBasicBlocks(f) > (hot ? 300'000'000 : 40'000'000))
      x.attr(f, kColdFunction, "");
    // The nets of a value change dump are as many as the design has. They are computed in every cycle in which they may change (vcd-idle:64: 40 %
    // of all instructions, a tenth of them saved by compiling the large ones well, too), so only what would take long is compiled quickly:
    // without this, vcd-crypto takes 16 % more instructions to compile, vcd-noc:2 23 %, vcd-chain:1000 95 %.
    size_t length;
    if (!image.plan.dumped.empty() && !coldFunction(f) &&
        std::string_view(LLVMGetValueName2(f, &length)).find("_view_") != std::string_view::npos && size > kMostBody)
      x.attr(f, kColdFunction, "");
  }

  endStage("bodies and expressions");
  LLVMValueRef blob = x.privateConstant(
      LLVMConstStringInContext(x.c, bytes.data(), static_cast<unsigned>(bytes.size()), 1), "vd_image");
  LLVMValueRef codeTable = x.privateConstant(LLVMConstArray2(x.ptr, codes.data(), codes.size()), "vd_codes");
  LLVMValueRef exprTable = x.privateConstant(LLVMConstArray2(x.ptr, exprs.data(), exprs.size()), "vd_exprs");
  auto or0 = [&](LLVMValueRef v) {
    return v ? v : LLVMConstNull(x.ptr);
  };
  // The library's tag for this layout, by its mangled name (vams::dig::ProgramAbi<layout>::tag).
  LLVMValueRef tag =
      LLVMAddGlobal(x.mod, x.i8, std::format("_ZN4vams3dig10ProgramAbiILm{}EE3tagE", dig::programLayout()).c_str());
  LLVMValueRef progVals[] = {x.ci64(dig::programLayout()),
                             tag,
                             blob,
                             x.ci64(bytes.size()),
                             x.ci32(static_cast<uint32_t>(codes.size())),
                             codeTable,
                             x.ci32(static_cast<uint32_t>(exprs.size())),
                             exprTable,
                             x.ci32(cycles.numComponents),
                             x.ci32(cycles.numUniforms),
                             x.ci32(cycles.numCaptured),
                             x.ci32(cycles.numLeads),
                             x.ci32(cycles.numMembers),
                             or0(cycles.components),
                             or0(cycles.uniforms),
                             or0(cycles.captured),
                             or0(cycles.leads),
                             or0(cycles.members),
                             x.ci32(cycles.numEvaluated),
                             x.ci32(cycles.numSays),
                             or0(cycles.evaluated),
                             or0(cycles.says),
                             or0(fusion)};
  LLVMValueRef progInit = LLVMConstStructInContext(x.c, progVals, static_cast<unsigned>(std::size(progVals)), 0);
  if (model) {  // a library model: vams_digital and the descriptor vams_model_<name> (ABI 6)
    LLVMValueRef prog = x.privateConstant(progInit, "vd_program");
    std::vector<LLVMValueRef> names, widths, dirs, decls;
    for (size_t i = 0; i < model->portNames.size(); ++i) {
      names.push_back(x.cstring(model->portNames[i]));
      widths.push_back(x.ci32(model->portWidth[i]));
      dirs.push_back(LLVMConstInt(x.i8, model->portDir[i], 0));
      decls.push_back(x.ci32(model->portDecl[i]));
    }
    LLVMValueRef null = LLVMConstNull(x.ptr);
    auto table = [&](LLVMTypeRef ty, std::vector<LLVMValueRef>& e, const char* label) {
      return e.empty() ? null : x.privateConstant(LLVMConstArray2(ty, e.data(), e.size()), label);
    };
    auto fn = [&](const char* name) {  // libvamsdig.a (runtime/vams_dig_lib.cpp); the types do not matter to a pointer
      LLVMValueRef f = LLVMGetNamedFunction(x.mod, name);
      return f ? f : LLVMAddFunction(x.mod, name, LLVMFunctionType(x.voidTy, nullptr, 0, 0));
    };
    std::vector<LLVMValueRef> fields{prog,
                                     LLVMConstReal(x.f64, model->tick),
                                     x.ci32(static_cast<uint32_t>(names.size())),
                                     x.ci32(0),
                                     table(x.ptr, names, ".port_names"),
                                     table(x.i32, widths, ".port_width"),
                                     table(x.i8, dirs, ".port_dir"),
                                     table(x.i32, decls, ".port_decl"),
                                     fn("vd_lib_create"),
                                     fn("vd_lib_destroy"),
                                     fn("vd_lib_set"),
                                     fn("vd_lib_get"),
                                     fn("vd_lib_next_time"),
                                     fn("vd_lib_run_until"),
                                     fn("vd_lib_now"),
                                     fn("vd_lib_finished"),
                                     fn("vd_lib_transcript"),
                                     fn("vd_lib_diagnostics")};
    // ABI 12: the two-state batch, when the design allows it (BatchGen).
    {
      BatchGen bg(x, image);
      bool ok = testSwitch("VERA_DIG_BATCH") != '0' && bg.analyse(*model);
      if (!ok && bg.why.empty()) bg.why = "turned off";
      std::vector<LLVMValueRef> portWord;
      if (ok)
        for (uint32_t d : model->portDecl) portWord.push_back(x.ci32(bg.word[image.rep(d)]));
      fields.push_back(x.ci32(ok ? bg.W : 0));
      fields.push_back(x.ci32(ok ? bg.words : 0));
      fields.push_back(ok ? table(x.i32, portWord, ".batch_port_word") : null);
      fields.push_back(ok ? bg.function("vd_batch_init_" + model->name, false) : null);
      fields.push_back(ok ? bg.function("vd_batch_eval_" + model->name, true) : null);
      fields.push_back(ok ? null : x.cstring(bg.why));
      if (std::getenv("VERA_DIG_STATS"))
        std::fprintf(stderr, "vera digital batch of `%s`: %s\n", model->name.c_str(),
                     ok ? std::format("{} lanes, {} words", bg.W, bg.words).c_str() : bg.why.c_str());
    }
    LLVMValueRef digital = x.privateConstant(
        LLVMConstStructInContext(x.c, fields.data(), static_cast<unsigned>(fields.size()), 0), ".digital");
    if (!model->part) {
      emitDigitalDescriptor(x, model->name, *model->strings, digital);
    } else {
      LLVMSetValueName2(digital, digitalPartSymbol(model->name).c_str(), digitalPartSymbol(model->name).size());
      LLVMSetLinkage(digital, LLVMExternalLinkage);
      LLVMSetVisibility(digital, LLVMHiddenVisibility);
    }
    return finish(x, dump, true);
  }
  if (turn) {
    emitTurns(x, *turn, x.privateConstant(progInit, "vd_program"), bytes.size());
    return finish(x, dump, true);
  }
  if (programName) {  // the digital half of a mixed design: the testbench's vams_mixed refers to it; or vams_vpi_main's
    LLVMValueRef g = LLVMAddGlobal(x.mod, LLVMTypeOf(progInit), programName);
    LLVMSetInitializer(g, progInit);
    LLVMSetGlobalConstant(g, 1);
    return finish(x, dump, true);
  }
  LLVMValueRef prog = x.privateConstant(progInit, "vd_program");

#if !defined(__SANITIZE_ADDRESS__) && !defined(__SANITIZE_THREAD__)  // a sanitizer has them itself
  // The program's operator new and delete (runtime/vams_dig_program.cpp says what they do).
  auto forward = [&](const char* name, const char* to, LLVMTypeRef result, std::vector<LLVMTypeRef> params,
                     unsigned passed) {
    LLVMValueRef f =
        LLVMAddFunction(x.mod, name, LLVMFunctionType(result, params.data(), static_cast<unsigned>(params.size()), 0));
    LLVMTypeRef ty = LLVMFunctionType(result, params.data(), passed, 0);
    LLVMValueRef callee = LLVMGetNamedFunction(x.mod, to);
    if (!callee) callee = LLVMAddFunction(x.mod, to, ty);
    LLVMPositionBuilderAtEnd(x.b, LLVMAppendBasicBlockInContext(x.c, f, "entry"));
    LLVMValueRef arg = LLVMGetParam(f, 0), r = LLVMBuildCall2(x.b, ty, callee, &arg, 1, "");
    result == x.voidTy ? LLVMBuildRetVoid(x.b) : LLVMBuildRet(x.b, r);
  };
  forward("_Znwm", "vams_dig_new", x.ptr, {x.i64}, 1);
  forward("_ZdlPv", "vams_dig_delete", x.voidTy, {x.ptr}, 1);
  forward("_ZdlPvm", "vams_dig_delete", x.voidTy, {x.ptr, x.i64}, 1);
#endif

  LLVMTypeRef mainParams[] = {x.i32, x.ptr};
  LLVMValueRef mainFn = LLVMAddFunction(x.mod, "main", LLVMFunctionType(x.i32, mainParams, 2, 0));
  LLVMTypeRef runParams[] = {x.ptr, x.i32, x.ptr};
  LLVMTypeRef runTy = LLVMFunctionType(x.i32, runParams, 3, 0);
  LLVMValueRef runFn = LLVMAddFunction(x.mod, "vams_dig_main", runTy);
  LLVMPositionBuilderAtEnd(x.b, LLVMAppendBasicBlockInContext(x.c, mainFn, "entry"));
  LLVMValueRef args[] = {prog, LLVMGetParam(mainFn, 0), LLVMGetParam(mainFn, 1)};
  LLVMBuildRet(x.b, LLVMBuildCall2(x.b, runTy, runFn, args, 3, ""));
  if (std::getenv("VERA_DIG_STATS"))
    std::fprintf(stderr,
                 "vera digital: %u bodies, %u instructions compiled, %u taken by the kernel; %u expression functions; "
                 "%u expressions left to the kernel; %u bodies and %u expressions served by a shared function\n",
                 g.compiledCodes, g.compiledInstrs, g.steppedInstrs, g.compiledExprs, g.evaluatedExprs, sharedCodes,
                 sharedExprs);
  if (std::getenv("VERA_DIG_STATS"))
    for (int op = 0; op < 32; ++op)
      if (g.steppedOps[op]) std::fprintf(stderr, "vera digital op %d: %u\n", op, g.steppedOps[op]);
  return finish(x, dump, true);
}

}  // namespace vams::be
