/* A model's GPU kernels through HIP on an AMD GPU, compared with the CPU's bit for bit.
 *
 *   vamsc model.va --emit=shared --gpu=amdgcn:gfx90a -o libmodel.so      (the card's own processor: rocminfo)
 *   hipcc launch_hip.c -I <vamsc>/runtime -ldl -lm -o launch_hip
 *   ./launch_hip ./libmodel.so [instances]
 *
 * NOT RUN BY ITS AUTHORS: no AMD GPU and no ROCm were available (docs/gpu/README.md). */
#include <hip/hip_runtime_api.h>

#include "launch_common.h"

static void ok(hipError_t r, const char* what) {
  if (r == hipSuccess) return;
  fprintf(stderr, "%s: %s\n", what, hipGetErrorString(r));
  exit(1);
}
static void* upload(const void* p, size_t bytes) {
  void* d = NULL;
  ok(hipMalloc(&d, bytes ? bytes : 8), "hipMalloc");
  if (bytes) ok(hipMemcpy(d, p, bytes, hipMemcpyHostToDevice), "hipMemcpy");
  return d;
}

int main(int argc, char** argv) {
  if (argc < 2) return fprintf(stderr, "usage: launch_hip LIB.so [instances]\n"), 2;
  batch b = make_batch(argv[1], argc > 2 ? strtoull(argv[2], NULL, 10) : 100000);
  const vams_model* m = b.m;
  const vams_gpu_image* image = find_image(m, VAMS_GPU_AMDGCN);
  hipModule_t module;
  hipFunction_t eval, setup;
  ok(hipModuleLoadData(&module, image->image), "hipModuleLoadData (is the image for this processor?)");
  ok(hipModuleGetFunction(&eval, module, image->eval_nodes), image->eval_nodes);

  const size_t column = b.stride * sizeof(double);
  void *V = upload(b.V, m->num_nodes * column), *P = upload(b.P, m->num_params * column), *cache = upload(b.cache, m->num_cache * column), *card = upload(b.card, b.n * sizeof(uint32_t));
  void *RES = upload(b.RES, m->num_nodes * column), *CHG = upload(b.CHG, m->num_nodes * column), *JR = upload(b.JR, m->num_jac_entries * column), *JQ = upload(b.JQ, m->num_jac_entries * column);
  void *status = upload(b.status, b.n * sizeof(uint32_t)), *none = NULL, *env = upload(&b.env, sizeof b.env);
  uint64_t cards = CARDS;
  double abstime = 0.0;
  const unsigned block = 256;   /* at most 256; threads from n on do nothing */
  if (image->setup) {
    ok(hipModuleGetFunction(&setup, module, image->setup), image->setup);
    void* args[] = {&cards, &b.stride, &P, &none, &b.T, &none, &cache};   /* lane j of the cache from card j, one temperature */
    ok(hipModuleLaunchKernel(setup, 1, 1, 1, CARDS, 1, 1, 0, NULL, args, NULL), "setup");
  }
  void* args[] = {&b.n, &b.stride, &V, &P, &cache, &card, &b.T, &abstime, &RES, &CHG, &JR, &JQ, &none, &none, &status, &env};
  ok(hipModuleLaunchKernel(eval, (unsigned)((b.n + block - 1) / block), 1, 1, block, 1, 1, 0, NULL, args, NULL), "eval_nodes");
  ok(hipDeviceSynchronize(), "the kernel");
  ok(hipMemcpy(b.RES, RES, m->num_nodes * column, hipMemcpyDeviceToHost), "copy");
  ok(hipMemcpy(b.CHG, CHG, m->num_nodes * column, hipMemcpyDeviceToHost), "copy");
  ok(hipMemcpy(b.JR, JR, m->num_jac_entries * column, hipMemcpyDeviceToHost), "copy");
  ok(hipMemcpy(b.JQ, JQ, m->num_jac_entries * column, hipMemcpyDeviceToHost), "copy");
  return compare(&b);
}
