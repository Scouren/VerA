# Batching operating points

A circuit has thousands of transistors and few models. `eval` computes one
instance per call. A batch computes many: one per lane of the processor's
vector registers, so that all of them share every instruction.

This page is for hosts that want that. Everything on it is optional: a host
that only ever calls `eval` can skip it.

## The functions below the contract

The functions of the table `contract` look after an instance: its card, its
state, its text. Below them lie the **kernels** of the model, which take and
give arrays and remember nothing:

| Kernel | Meaning |
|---|---|
| `setup(P, T, cache)` | everything that follows from the parameters and the temperature alone, into `num_cache` numbers. Null where nothing does |
| `eval_nodes(V, P, cache, T, time, RES, CHG, JR, JQ, prev, next, env)` | one evaluation |
| `eval_nodes_resist(...)` | the same without `CHG` and `JQ` |
| `eval_nodes_batch(n, stride, V, P, cache, T, time, ...)` | `n` of them |

`P` has the values that the model uses: `card_get` gives them after
`card_prepare`, so that ranges and dependent defaults are dealt with. `prev`
and `next` are the `num_state` cells of a model that remembers something, or
null. `$mfactor` scales nothing here: multiply the rows yourself.

## Which models

| Flag | Meaning |
|---|---|
| `VAMS_FLAG_BATCH_OK` in `flags` | a batch computes one instance per lane and needs no `env` |
| `VAMS_FLAG_NEEDS_ENV` in `flags` | the kernels ask the run-time library for something (text, `$simparam`, an event): give an array of `vams_env`, one per instance, or call `eval` |
| `VAMS_NODES_ONE_BY_ONE` in `node_form_flags` | the batch evaluates one instance after the other: the model has operators with a history, strings, files or random numbers |

## The arrays

Every array of a batch is a struct of arrays. Element `k` of instance `i` lies
at `X[k * stride + i]`: first the voltage of node 0 for all instances, then
that of node 1, and so on. Three rules:

- `stride` is at least `n`, rounded up to a multiple of `vector_width`.
  `vams_batch_stride(n, vector_width)` chooses a good one, which also avoids
  strides that make columns fight for the same lines of the cache.
- The lanes of the padding, from `n` up to the stride, are computed too. They
  must hold finite numbers.
- Inputs and outputs do not overlap.

The temperature and the time are the same for the whole call. Each instance
has its own parameters, so sort instances by model, not by card.

Here are 1000 diodes, each with its own saturation current and its own bias,
first in one call and then one by one:

```c
{{#include ../examples/host/batch.c}}
```

```console
{{#include ../examples/host/batch.out}}
```

The results are equal, not close: a lane computes what the same instance gives
alone. Where the instances of a batch take different ways through the source
(one transistor is off and its neighbour is on), both ways are computed and
each lane keeps its own.

## Threads

`contract->batch_parallel(m, threads, n, ...)` is the same call spread over
threads, in chunks of whole vectors, with the same results. 0 takes one thread
per core, or the number in `$VAMS_THREADS`. A batch of fewer than 64 instances
stays in the calling thread. Your own threads work as well: a kernel writes
nothing but the arrays of its call, so split the instances among them.

Stamping the results is the part to think about. Two instances on one node add
to the same element of the matrix, and only your simulator knows which do.

## The core

A device of `--emit=core` is made for this. Every evaluating entry takes a
`vams_core_chunk`: pointers to columns, one per input and one per output, a
card, and the range of elements `first` to `end`. So a chunk has one card, and
instances of one card lie side by side. Elements are computed four at a time,
with the same bits as one alone; an element among many of one card costs about
half of one alone.

`places` names for each output the column that it is added into, so that
several outputs can share one element of a matrix.

For a circuit with thousands of devices on a few cards there is a further
step. `vera --emit=core --shape=cards.shape` makes a **kernel** of a model for
cards that answer the model's questions alike (the same options, the same sign
of a parameter): the model as a straight line, without a branch or a loop, on
1, 2, 4 or 8 elements at a time. Its entry `admit` says whether a card fits,
and the model itself serves those that do not. A kernel's numbers are the
model's within a tolerance, not to the bit.
[`docs/core.md`](https://github.com/Scouren/VerA/blob/main/docs/core.md)
describes the file of a shape and what a kernel refuses.

## What it buys

It depends on the model, so measure yours. A program that VerA makes of a
model without a testbench times its kernels, one by one and as a batch:

```sh
vera --emit=exe -O3 -o model model.va
./model --bench 1000000 --instances 1000
./model --bench 1000000 --instances 1000 --threads 4
```
