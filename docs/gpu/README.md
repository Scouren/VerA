# A model's kernels on a GPU

    vamsc model.va --emit=shared --gpu=nvptx64 -o libmodel.so                 # PTX inside the library
    vamsc model.va --emit=shared --gpu=nvptx64:sm_90,amdgcn:gfx90a -o libmodel.so
    vamsc model.va --gpu=nvptx64 -o model.ptx                                 # the image alone
    vamsc model.va --gpu=amdgcn:gfx1100 -o model.hsaco                        # needs `ld.lld`

**No GPU has run this yet.** What was and was not checked: `docs/notes/gpu.md`.

| Target | Image | Processor after the colon |
|---|---|---|
| `nvptx64` | PTX text; the driver compiles it at load | the oldest one supported, default `sm_75` |
| `amdgcn` | an HSA code object | the only one it runs on, default `gfx906`: name one target per card |

A library keeps its CPU kernels. Each module's descriptor (`vams_model`, `runtime/vams_model.h`, ABI 14) has its images
in `gpu_images`, or says in `gpu_missing` what keeps the module off a GPU; the compiler warns then (VA0906, `-Wno-gpu`).
`vams_gpu_image` names the kernels and describes their arguments: the arrays of `eval_nodes_batch` (a struct of arrays), a
map from instances to shared model cards, and one thread per instance in blocks of at most 256.

`launch_cuda.c` and `launch_hip.c` load a library, set up four cards on the device, evaluate a batch and compare
every double with the CPU's `eval_nodes`. Expected: 0 differ. They are the first thing to run on a machine with a card.

**What a GPU kernel can hold:** contributions of flow and potential, `ddt`, conditionals, loops, integers, every
mathematical function, retained variables. **What it cannot** (VA0905 names the construct and its place): what the
run-time library does. That is `idt` with an initial condition, `absdelay`, `transition`, `slew`, `cross`, `timer`, `laplace_*`,
`zi_*`, `initial_step`, `$limit`, noise and `ac_stim`, `$table_model`, `$simparam`, `$param_given`, `$port_connected`,
`$mfactor`, `analysis()`, strings, files and messages. `--skip-systasks` leaves system tasks out.

Stamping into a simulator's matrix is the host's: instances that share an entry would race.
