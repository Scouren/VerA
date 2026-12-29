/* A model's GPU kernels through the CUDA driver API, compared with the CPU's bit for bit.
 *
 *   vamsc model.va --emit=shared --gpu=nvptx64 -o libmodel.so
 *   cc launch_cuda.c -I <vamsc>/runtime -I $CUDA_HOME/include -L $CUDA_HOME/lib64 -lcuda -ldl -lm -o launch_cuda
 *   ./launch_cuda ./libmodel.so [instances]
 *
 * NOT RUN BY ITS AUTHORS: no NVIDIA GPU and no CUDA toolkit were available (docs/gpu/README.md). */
#include <cuda.h>

#include "launch_common.h"

static void ok(CUresult r, const char* what) {
  const char* text = NULL;
  if (r == CUDA_SUCCESS) return;
  cuGetErrorString(r, &text);
  fprintf(stderr, "%s: %s\n", what, text ? text : "?");
  exit(1);
}
static CUdeviceptr upload(const void* p, size_t bytes) {
  CUdeviceptr d = 0;
  ok(cuMemAlloc(&d, bytes ? bytes : 8), "cuMemAlloc");
  if (bytes) ok(cuMemcpyHtoD(d, p, bytes), "cuMemcpyHtoD");
  return d;
}

int main(int argc, char** argv) {
  if (argc < 2) return fprintf(stderr, "usage: launch_cuda LIB.so [instances]\n"), 2;
  batch b = make_batch(argv[1], argc > 2 ? strtoull(argv[2], NULL, 10) : 100000);
  const vams_model* m = b.m;
  const vams_gpu_image* image = find_image(m, VAMS_GPU_NVPTX64);
  CUdevice device;
  CUcontext context;
  CUmodule module;
  CUfunction eval, setup;
  ok(cuInit(0), "cuInit");
  ok(cuDeviceGet(&device, 0), "cuDeviceGet");
  ok(cuCtxCreate(&context, 0, device), "cuCtxCreate");
  ok(cuModuleLoadData(&module, image->image), "cuModuleLoadData (the driver compiles the PTX)");
  ok(cuModuleGetFunction(&eval, module, image->eval_nodes), image->eval_nodes);

  const size_t column = b.stride * sizeof(double);
  CUdeviceptr V = upload(b.V, m->num_nodes * column), P = upload(b.P, m->num_params * column), cache = upload(b.cache, m->num_cache * column), card = upload(b.card, b.n * sizeof(uint32_t));
  CUdeviceptr RES = upload(b.RES, m->num_nodes * column), CHG = upload(b.CHG, m->num_nodes * column), JR = upload(b.JR, m->num_jac_entries * column), JQ = upload(b.JQ, m->num_jac_entries * column);
  CUdeviceptr status = upload(b.status, b.n * sizeof(uint32_t)), none = 0, env = upload(&b.env, sizeof b.env);
  uint64_t cards = CARDS;
  double abstime = 0.0;
  const unsigned block = 256;   /* at most 256; threads from n on do nothing */
  if (image->setup) {
    ok(cuModuleGetFunction(&setup, module, image->setup), image->setup);
    void* args[] = {&cards, &b.stride, &P, &none, &b.T, &none, &cache};   /* lane j of the cache from card j, one temperature */
    ok(cuLaunchKernel(setup, 1, 1, 1, CARDS, 1, 1, 0, NULL, args, NULL), "setup");
  }
  void* args[] = {&b.n, &b.stride, &V, &P, &cache, &card, &b.T, &abstime, &RES, &CHG, &JR, &JQ, &none, &none, &status, &env};
  ok(cuLaunchKernel(eval, (unsigned)((b.n + block - 1) / block), 1, 1, block, 1, 1, 0, NULL, args, NULL), "eval_nodes");
  ok(cuCtxSynchronize(), "the kernel");
  ok(cuMemcpyDtoH(b.RES, RES, m->num_nodes * column), "copy");
  ok(cuMemcpyDtoH(b.CHG, CHG, m->num_nodes * column), "copy");
  ok(cuMemcpyDtoH(b.JR, JR, m->num_jac_entries * column), "copy");
  ok(cuMemcpyDtoH(b.JQ, JQ, m->num_jac_entries * column), "copy");
  return compare(&b);
}
