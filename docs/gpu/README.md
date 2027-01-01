# A model's kernels on a GPU

    vera model.va --emit=shared --gpu=nvptx64 -o libmodel.so                 # PTX inside the library
    vera model.va --emit=shared --gpu=nvptx64:sm_90,amdgcn:gfx90a -o libmodel.so
    vera model.va --gpu=nvptx64 -o model.ptx                                 # the image alone
    vera model.va --gpu=amdgcn:gfx1100 -o model.hsaco                        # needs `ld.lld`

**Run on an NVIDIA RTX 3070** (driver 620.73, January 1, 2027) by `launch_cuda.c`: 17 device models, BSIM3, BSIM1, BSIM2, two SOI models, HFETs and a JFET among them, 4,000 instances
each, 3.3 million numbers, and none differs from the processor's. That program takes models that keep nothing between evaluations; the kernels of those with `$limit` or a memory have run on
a processor only (`unittests/test_gpu.cpp`). **No AMD card has run its image yet.**

| Target | Image | Processor after the colon |
|---|---|---|
| `nvptx64` | PTX text; the driver compiles it at load | the oldest one supported, default `sm_75` |
| `amdgcn` | an HSA code object | the only one it runs on, default `gfx906`: name one target per card |

A library keeps its CPU kernels. Each module's descriptor (`vams_model`, `runtime/vams_model.h`, ABI 15) has its images
in `gpu_images`, or says in `gpu_missing` what keeps the module off a GPU; the compiler warns then (VA0906, `-Wno-gpu`).
`vams_gpu_image` names the kernels and describes their arguments: the arrays of `eval_nodes_batch` (a struct of arrays), a
map from instances to shared model cards, and one thread per instance in blocks of at most 256. What a CPU kernel finds in
`vams_env` is in `vams_lane_env` here: a structure of arrays per instance, and the point's analysis.

`launch_cuda.c` and `launch_hip.c` load a library, set up four cards on the device, evaluate a batch and compare
every double with the CPU's `eval_nodes`. Expected: 0 differ. They are the first thing to run on a machine with a card.

**What a GPU kernel can hold:** contributions of flow and potential, `ddt`, `idt` without an initial condition, conditionals,
loops, integers, every mathematical function, retained variables, and through `vams_lane_env`:

| Construct | Where |
|---|---|
| `$limit` (pnjlim, fetlim, limvds, limitlog; the built-in functions) | `lim_prev`, `lim_next`, `lim_flags`, `lim_rhs`, `lim_rhs_q`; `VAMS_STATUS_LIMITED` |
| noise and `ac_stim` | `noise`, `ac`: the coefficients, as in `vams_env` |
| `$temperature`, `$vt` per instance | `temperature`; a module with a cache needs one per instance then (`setup` with `card` and `temperatures`, `VAMS_LANE_OWN_CACHE`) |
| `$mfactor`, `$param_given`, `$port_connected` | arrays per instance, card, instance |
| `$simparam("name")` | `simparam`, in the order of `vams_model.simparams`; NaN: not published (the default, or `VAMS_STATUS_FATAL`) |
| `analysis`, `initial_step`, `final_step`, `analog initial` | the launch's fields |
| `$bound_step` | `bound_step` |
| `$finish`, `$stop`, `$fatal`, `$error`, `$discontinuity` | bits in `status`, as `vams_contract.eval` returns them |
| `$strobe`, `$display`, `$monitor`, `$warning`, ... | **no text**: `VAMS_STATUS_TEXT` says that there is some. Evaluate that instance on the CPU at the accepted point to have it |

**What it cannot** (VA0905 names the construct and its place): operators with a history and events (`idt` with an initial condition,
`absdelay`, `transition`, `slew`, `cross`, `above`, `timer`, `last_crossing`, `laplace_*`, `zi_*`), `$table_model`, files, random
numbers, `$simparam$str`, string parameters and strings that are computed, names that are not constants. Domain errors
(`VAMS_HOST_DOMAIN_ERRORS`) are not looked for: a logarithm of -1 is a NaN, as on a CPU by default.

Stamping into a simulator's matrix is the host's: instances that share an entry would race.
