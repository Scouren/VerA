// The emit stage: AMIR -> LLVM -> object code, one task per codegen unit; or a dump of the kernels or
// of the LLVM IR; or GPU images. Start with emitMachineCode, at the end.
#include <algorithm>
#include <cmath>

#include "../backend/object_cache.h"
#include "stage_timer.h"
#include "steps.h"
#include "vams/mixed/mixed.h"
#include "vams/run/amir_device.h"

namespace vams {
namespace {

// ---- codegen units ----------------------------------------------------------------------------
// The emit stage of one compilation, alive until the last of its tasks has run.
struct EmitJob {
  CodegenOptions codegen;
  std::vector<ModelInput> models;
  std::vector<size_t> begin;  // unit u: models [begin[u], begin[u + 1])
  struct Unit {
    ObjectCode code;
    std::vector<std::string> errors;  // per object
  };
  std::vector<Unit> results;
};

// Consecutive models as codegen units. `count` (--codegen-units) asks for so many of about
// equal size. By default the units are local: a large model is a unit, smaller ones form
// groups of about kUnitSize that end where a model's own name and size say so
// (be::boundaryAfter), so that growing, adding or removing a model changes its own unit
// and no other. Never derived from -j: the objects are the same whatever the threads.
constexpr size_t kUnitSize = 1200;  // AMIR instructions
std::vector<size_t> codegenUnits(std::span<const ModelInput> models, const StringInterner& strings, size_t count) {
  auto size = [](const ModelInput& in) {
    return in.analog->body.insts.size();
  };
  std::vector<size_t> begin{0};
  if (count != 0) {
    count = std::min(count, models.size());
    size_t total = 0, seen = 0;
    for (const ModelInput& in : models) total += size(in);
    for (size_t i = 0; i + 1 < models.size(); ++i) {
      seen += size(models[i]);
      if (begin.size() < count && seen * count >= total * begin.size()) begin.push_back(i + 1);
    }
  } else {
    size_t filled = 0;
    for (size_t i = 0; i + 1 < models.size(); ++i) {
      filled += size(models[i]);
      if (size(models[i + 1]) < kUnitSize && filled < 3 * kUnitSize &&
          !be::boundaryAfter(strings.str(models[i].name()), size(models[i]), kUnitSize))
        continue;
      begin.push_back(i + 1);
      filled = 0;
    }
  }
  begin.push_back(models.size());
  return begin;
}

// ---- the models -------------------------------------------------------------------------------
// Whether the source's testbench has a small-signal analysis: its device then needs eval_small_signal.
bool wantsSmallSignal(const Compilation& c) {
  if (!c.root.valid()) return false;
  const std::string_view text = c.sm.text(c.root);
  for (size_t at = 0; at < text.size();) {
    const size_t end = std::min(text.find('\n', at), text.size());
    const std::string_view line = text.substr(at, end - at);
    at = end + 1;
    if (!line.starts_with("//!")) continue;
    for (std::string_view word : {"analysis ac", "analysis noise", "frequencies", "acdyn", "acstim", "acsol"})
      if (line.contains(word)) return true;
  }
  return false;
}

// The natures of the unknowns and of the residuals, which an OSDI descriptor names.
void addNatures(const Compilation& c, size_t module, ModelInput& in) {
  const HModule& hm = c.hir.modules[module];
  const AmirModule& am = c.amir.modules[module];
  auto text = [&](Symbol s) {
    return s.valid() ? std::string(c.strings.str(s)) : std::string();
  };
  auto natureOf = [&](uint32_t net, bool potential) -> ModelInput::Nature {
    const InternId d = net < hm.nets.size() ? hm.nets[net].discipline : InternId();
    if (!d.valid()) return {};
    const InternId nature = potential ? c.pool.discipline(d).potential : c.pool.discipline(d).flow;
    if (!nature.valid()) return {};
    const InternPool::NatureKey k = c.pool.nature(nature);
    return {text(k.name), text(k.access), text(k.units), k.abstol.valid() ? c.pool.value(k.abstol).asReal() : 0.0};
  };
  for (uint32_t net = 0; net < am.nets.size(); ++net) {
    in.unknownNature.push_back(natureOf(net, true));
    in.residualNature.push_back(natureOf(net, false));
  }
  for (const AmirModule::FlowBranch& f : am.flows) {
    const uint32_t net = f.pos != kNone32 ? f.pos : f.neg;
    in.unknownNature.push_back(natureOf(net, false));
    in.residualNature.push_back(natureOf(net, true));
  }
}

// What the back end needs to know of a module; the tables per unknown as the interpreter's device has them.
ModelInput modelInput(Compilation& c, size_t module, bool library) {
  const Options& o = c.options;
  ModelInput in;
  in.analog = &c.amir.modules[module];
  in.hir = &c.hir.modules[module];
  // (a testbench runs the whole digital half, not a model's own)
  in.digital =
      library && !o.codegen.testbenchDevice && mixed::ownDigitalModel(c, std::string(c.strings.str(in.name())));
  AmirDevice device(c, module);
  for (const DeviceUnknown& u : device.unknowns()) {
    in.abstol.push_back(std::isinf(u.abstol) ? 1e-6 : u.abstol);  // (a net without a potential)
    in.nodeset.push_back(u.hasNodeset ? u.nodeset : std::nan(""));
  }
  if (o.emit == EmitKind::Osdi) addNatures(c, module, in);
  in.ddtAbstol = device.ddtAbstols(), in.ddtNode = device.ddtNodes();
  std::vector<DeclMeta> rows;
  if (std::string why; device.declMeta(rows, why))
    for (const DeclMeta& r : rows)
      in.meta.push_back(ModelInput::Meta{r.kind, r.name, r.desc, r.units, r.hasDesc, r.hasUnits});
  return in;
}

// The modules to compile: those with contributions, and for a testbench every analog module, which it
// runs whatever the module does. (The digital models of a library: addDigitalModels.)
std::vector<ModelInput> modelsToCompile(Compilation& c, bool library) {
  const Options& o = c.options;
  std::vector<ModelInput> models;
  for (size_t i = 0; i < c.amir.modules.size(); ++i) {
    AmirModule& m = c.amir.modules[i];
    if (library && (o.codegen.domainErrors || o.codegen.testbenchDevice)) m.domainErrors = true;
    if (hasContributions(m) || o.emit == EmitKind::Executable || o.codegen.testbenchDevice)
      models.push_back(modelInput(c, i, library));
  }
  return models;
}

// ---- GPU images -------------------------------------------------------------------------------
// The models that can be GPU kernels. The others are named, each construct at its first use: an error if
// the image is all that was asked for (`required`), else a warning.
std::vector<size_t> modelsForGpu(Compilation& c, std::span<const ModelInput> models, const CodegenOptions& codegen,
                                 bool required) {
  std::vector<size_t> out;
  auto at = [&](const GpuGap& g) {
    return g.origin ? tokenSpan(c.ast, NodeId(g.origin)) : DiagSpan{};
  };
  for (size_t i = 0; i < models.size(); ++i) {
    const std::vector<GpuGap> gaps = gpuGaps(*models[i].analog, codegen, c.strings);
    if (gaps.empty()) {
      out.push_back(i);
      continue;
    }
    auto d = c.diags.report(required ? DiagId::GpuRefused : DiagId::GpuMissing, at(gaps[0]));
    d.arg(c.strings.str(models[i].name()))
        .arg(gpuGapText(gaps))
        .label("needs the run-time library, which a GPU does not have");
    for (size_t g = 1; g < gaps.size(); ++g)
      if (gaps[g].origin) d.secondary(at(gaps[g]), "and " + gaps[g].what);
  }
  return out;
}

// --gpu without --emit: the image, or its LLVM IR, is the output.
void emitGpuImage(Compilation& c, std::span<const ModelInput> models, std::span<const size_t> chosen,
                  const CodegenOptions& codegen, bool irDump) {
  std::vector<ModelInput> kernels;
  for (size_t i : chosen) kernels.push_back(models[i]);
  std::string error, ir;
  const std::string image =
      compileGpuImage(kernels, c.strings, codegen, codegen.gpu[0], c.target, irDump ? &ir : nullptr, error);
  if (!error.empty()) c.diags.report(DiagId::BackendFailed).arg(error);
  c.output += irDump ? ir : image;
}

// --emit=core: the text of the one device, or of the one that --top names; with --shared a library of it, and of what --values and
// --messages ask for beside it: an object each, compiled next to each other.
void emitCore(Compilation& c, std::span<const ModelInput> models, const CodegenOptions& codegen, ThreadPool* threads) {
  if (models.size() > 1)
    if (const auto top =
            std::ranges::find(models, c.options.top, [&](const ModelInput& m) { return c.strings.str(m.name()); });
        top != models.end())
      models = models.subspan(static_cast<size_t>(top - models.begin()), 1);
  ModelInput device = models[0];
  const std::string module(c.strings.str(device.name())),
      name = c.options.coreName.empty() ? module : c.options.coreName;
  auto refuse = [&](DiagSpan at, const std::string& why) {
    c.diags.report(DiagId::CoreRefused, at).arg(module).arg(why);
  };
  if (models.size() > 1) return refuse({}, "the source has more than one device (`--top` chooses one)");
  if (name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_") != std::string::npos)
    return refuse({}, "`" + name + "` is no name of a symbol (`--name` gives one)");
  const std::unique_ptr<AmirModule> withoutEvents =
      coreModule(*device.analog, [&](std::string_view s) { return c.strings.intern(s); });
  if (withoutEvents) device.analog = withoutEvents.get();
  if (const std::vector<GpuGap> gaps = coreGaps(device, codegen, c.strings); !gaps.empty()) {
    for (const GpuGap& g : gaps)
      refuse(g.origin ? tokenSpan(c.ast, NodeId(g.origin)) : DiagSpan{}, "it uses " + g.what);
    return;
  }
  const ir::Body& body = device.analog->body;
  for (size_t i = 0; i < body.insts.size(); ++i)
    if (static_cast<AOp>(body.insts[i].op) == AOp::CallN &&
        static_cast<Builtin>(body.insts[i].a) == Builtin::PortConnected) {
      c.diags.report(DiagId::CoreFixed, body.origin[i] ? tokenSpan(c.ast, NodeId(body.origin[i])) : DiagSpan{})
          .arg("$port_connected")
          .arg("every port counts as connected");
      break;
    }
  CodegenOptions options = codegen;
  options.coreSource = kFnvOffset;
  for (uint32_t f = 0; f < c.sm.fileCount(); ++f)
    if (!c.sm.path(FileId{f}).starts_with('<'))  // (<command line>: -D)
      options.coreSource = fnv1a(c.sm.text(FileId{f}), options.coreSource);
  if (!c.options.coreShape.empty()) {
    const size_t number = static_cast<size_t>(models[0].analog - c.amir.modules.data());
    const auto shape = shapeOf(c, number, c.options.coreShape);
    if (!shape) return refuse({}, shape.error());
    if (const auto kernel = compileCoreKernel(device, c.strings, options, c.target, *shape))
      c.output += kernel->ir;
    else
      refuse(kernel.error().origin ? tokenSpan(c.ast, NodeId(kernel.error().origin)) : DiagSpan{}, "no kernel for the shape: " + kernel.error().what);
    return;
  }
  const bool shared = c.options.coreShared;
  struct Part {
    CodegenOptions options;
    std::expected<CoreText, std::string> text{};
    std::string object{}, error{};
  };
  std::vector<Part> parts{{options}};
  if (shared) {
    parts[0].options.coreValues = parts[0].options.coreMessages = false;
    for (const auto wanted : {&CodegenOptions::coreValues, &CodegenOptions::coreMessages})
      if (options.*wanted) parts.push_back({parts[0].options}), parts.back().options.*wanted = true;
  }
  WorkQueue work;
  for (Part& part : parts)
    work.add(WorkQueue::kFirst, [&] {
      part.text = compileCore(device, c.strings, part.options, c.target, name);
      if (shared && part.text) part.object = coreObject(part.text->ir, c.target, options.optLevel, part.error);
    });
  work.run(threads);
  for (const Part& part : parts)
    if (!part.text) return refuse({}, part.text.error());
  if (options.coreDigital) {  // (never together with --shared)
    if (!device.analog->core.mixed) return refuse({}, "it has no digital half");
    coreDigitalHalf(c, &models[0], name, parts[0].text->across, c.output);
    return;
  }
  for (const GpuGap& g : parts[0].text->unlimited)
    c.diags.report(DiagId::CoreUnlimited, g.origin ? tokenSpan(c.ast, NodeId(g.origin)) : DiagSpan{}).arg(g.what);
  if (!shared) {
    c.output += parts[0].text->ir;
    return;
  }
  std::vector<std::string> objects;
  for (Part& part : parts) {
    if (!part.error.empty()) return void(c.diags.report(DiagId::BackendFailed).arg(part.error));
    objects.push_back(std::move(part.object));
  }
  if (auto library = coreLibrary(std::move(objects), c.target))
    c.output += *library;
  else
    c.diags.report(DiagId::BackendFailed).arg(library.error());
}

// ---- the tasks --------------------------------------------------------------------------------
// One codegen unit is one task: it builds its LLVM IR and adds a task per LLVM module
// (src/backend/llvm_compile.cpp) to the same queue. After the units: one object per GPU image.
void addTasks(WorkQueue& work, Compilation& c, const std::shared_ptr<EmitJob>& job, std::vector<size_t> onGpu,
              IrDump dump) {
  const bool wantObject = c.options.emit != EmitKind::None;
  const size_t units = job->begin.size() - 1, targets = job->codegen.gpu.size();
  job->results.resize(units + (wantObject ? onGpu.size() * targets : 0));
  for (size_t k = units; k < job->results.size(); ++k) {
    const size_t image = k - units;
    work.add(WorkQueue::kFirst - 2, [&c, job, k, model = onGpu[image / targets], target = image % targets] {
      job->results[k].code =
          compileGpuBlob(job->models[model], target, c.strings, job->codegen, job->codegen.gpu[target], c.target);
    });
  }
  for (size_t u = 0; u < units; ++u)
    work.add(WorkQueue::kFirst - 1, [&c, &work, job, u, dump, wantObject] {
      EmitJob::Unit& r = job->results[u];
      const auto models =
          std::span<const ModelInput>(job->models).subspan(job->begin[u], job->begin[u + 1] - job->begin[u]);
      r.code = compileModels(models, c.strings, job->codegen, c.target, dump, wantObject);
      r.errors.resize(r.code.deferred.size());
      for (size_t k = 0; k < r.code.deferred.size(); ++k)
        work.add(r.code.deferred[k].weight, [job, &r, k] {
          r.code.objects[k] = r.code.deferred[k].compile(r.errors[k]);
          r.code.deferred[k].compile = nullptr;
        });
    });
}

// Once the queue is empty: the results in unit order, whatever thread made them.
void collectResults(Compilation& c, EmitJob& job) {
  for (EmitJob::Unit& r : job.results) {
    if (!r.code.error.empty()) c.diags.report(DiagId::BackendFailed).arg(r.code.error);
    if (!r.code.unimplemented.empty()) c.diags.report(DiagId::Unimplemented).arg(r.code.unimplemented);
    for (const std::string& e : r.errors)
      if (!e.empty()) c.diags.report(DiagId::BackendFailed).arg(e);
    c.output += r.code.ir;
    std::ranges::move(r.code.objects, std::back_inserter(c.objects));
    std::ranges::move(r.code.osdi, std::back_inserter(c.osdiModels));
  }
  for (const ModelInput& in : job.models) c.modelNames.emplace_back(c.strings.str(in.name()));
}
}  // namespace

void emitMachineCode(Compilation& c, ThreadPool* threads, WorkQueue* queue) {
  const Options& o = c.options;
  const StageTimer t(c, Stage::Emit);
  auto target = resolveTarget(o.codegen);
  if (!target) {
    c.diags.report(DiagId::BackendFailed).arg(target.error());
    return;
  }
  c.target = *target;
  const bool library = o.emit == EmitKind::SharedLib || o.emit == EmitKind::StaticLib;
  CodegenOptions codegen = o.codegen;
  codegen.emit = o.emit;
  if (o.emit == EmitKind::Executable || codegen.testbenchDevice)
    codegen.smallSignal = codegen.smallSignal || wantsSmallSignal(c);

  std::vector<ModelInput> models = modelsToCompile(c, library);
  if (dumping(c, "kernel")) {
    for (const ModelInput& in : models)
      if (const std::string gap = printKernelDump(*in.analog, codegen, c.strings, c.output); !gap.empty())
        c.diags.report(DiagId::Unimplemented).arg(gap + " (module `" + std::string(c.strings.str(in.name())) + "`)");
    return;
  }
  if (models.empty()) {
    const bool digitalOnly = library && c.mixed;
    if ((o.emit != EmitKind::None && !digitalOnly) || !codegen.gpu.empty()) c.diags.report(DiagId::EmitNothing);
    return;
  }

  if (o.emit == EmitKind::Core) return emitCore(c, models, codegen, threads);
  const IrDump dump = dumping(c, "llvm") ? IrDump::Emitted : dumping(c, "llvm-opt") ? IrDump::Optimized : IrDump::None;
  std::vector<size_t> onGpu;
  if (!codegen.gpu.empty()) {
    for (const GpuTarget& gpu : codegen.gpu)
      if (const std::string why = gpuTargetError(gpu); !why.empty()) {
        c.diags.report(DiagId::BackendFailed).arg("--gpu=" + gpu.name() + ": " + why);
        return;
      }
    const bool imageOnly = o.emit == EmitKind::None;
    onGpu = modelsForGpu(c, models, codegen, imageOnly);
    if (imageOnly) {
      if (onGpu.size() == models.size()) emitGpuImage(c, models, onGpu, codegen, dump != IrDump::None);
      return;
    }
  }

  auto job = std::make_shared<EmitJob>();
  job->codegen = codegen;
  job->begin = dump != IrDump::None ? std::vector<size_t>{0, models.size()}  // a dump is of one unit
                                    : codegenUnits(models, c.strings, codegen.units);
  job->models = std::move(models);
  WorkQueue own;
  addTasks(queue ? *queue : own, c, job, std::move(onGpu), dump);
  if (queue) {
    c.finishEmit = [&c, job] {
      collectResults(c, *job);
    };
  } else {
    own.run(threads);
    collectResults(c, *job);
  }
}

}  // namespace vams
