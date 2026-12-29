# An order of our own for compact kernels (branch osdi-order)

`src/backend/order.cpp`, called by `llvm_compile.cpp` (`compileFresh`) after LLVM's passes and before its code generation,
at -O2 and above, for functions marked `vamsc-whole` (cfg_kernel.cpp). `--no-order` turns it off. Its options are in the
object cache's module key. Results are the same bits.

**Why.** Compact models wait for results (swarm report r2-quality): instructions, fetch and branches are a few percent. LLVM keeps the
order of the source across calls and blocks, so work that could run in parallel stands outside the processor's window.

**LLVM versions.** Only the C API (18 to 23: walk, unlink, insert, attributes, metadata). Dominators, postdominators, cycles, the
memory rules and the check are our own. The rules of what may move are at the top of order.cpp.

**What was learnt while building it**

* The research prototype followed the branches *recorded* at one bias and moved work up from the arms it knew would run. The compiler
  does not know them: only branches the card decides have weights (`defaultCard`). Guessing "the arm with more work" covers 91 to 100 %
  of the instructions really executed, but work moved up from arms that do not run costs more than the rest gains (MEXTRAM 1.10, PSP103 1.10).
  So nothing moves up over a branch without weights, unless it is needed on both sides.
* Filling the time an operand takes with whatever is ready puts unimportant work in front of later arms. A block now ends as soon as what
  is left is less urgent than what stands behind it (`beyond`). With this rule the limit of live numbers hardly matters (24, 32, 48: within
  1 %), and it is simply the number of registers.
* The gain comes mostly from *delaying* (r2-quality found the same).
* One schedule over the dominator tree does all arms; a trace (first version) left the others as they were.
* A simulation of the processor inside the pass, to choose among several orders, did not predict the measurements: removed.
* Timings of one process vary by up to 10 % (MEXTRAM; where stack and instance lie): compare medians over processes, at several biases.
* Work computed from the phis of a merge with one usual way in, moved into the blocks before the merge (at most 1,000 a merge): BSIM4
  1.5 % slower, four other models the same. Not kept. What would remove the phis is a second body for the usual card.
* A long compact kernel (`kCompactKernel`) that calls the run-time library used to leave as bitcode for the LTO link and so without this
  pass (BSIM3, BSIM4). The link's inlining was worth less than 1 % there: such a kernel is now machine code before the link.

* A batch keeps the source's order where ours moves over a quarter more numbers to the stack, counted with the machine's registers (`stackMoves`): mosp60.va with AVX2
  260 ns per instance, 390 in our order. For one instance the count says nothing: there our order wins in spite of more moves.
* A function with a block of more than 3,000 instructions is left alone: that is set-up code. In a new order LLVM's instruction selection
  took 7 s instead of 1 for BSIM-BULK's parameters (loads between stores, square in the block's length).

**Results** (Dec 24, on main 7ca1ae0, LLVM 23, `native` = Emerald Rapids with AVX-512, load 3 to 4; core cycles of an iterate in turns, best tenth, mean over 16
random biases, median of 3 processes; with / without the pass). The first eight models were used while building it, the others were not.

| | dc | tran | | dc | tran |
|---|---|---|---|---|---|
| HICUM L2 | 1.00 | 1.01 | *JUNCAP200* | 0.98 | 0.98 |
| EKV | 0.95 | 0.94 | *MVSG* | 0.94 | 0.94 |
| MEXTRAM | 0.98 | 0.98 | *ASM-HEMT* | 0.99 | 0.99 |
| CMC diode | 1.00 | 1.00 | *PSP102* | 0.94 | 0.94 |
| PSP103 | 0.93 | 0.94 | *BSIM3* | 0.95 | 0.95 |
| BSIM-CMG | 0.93 | 0.93 | *BSIM-SOI* | 0.93 | 0.95 |
| BSIM-BULK | 0.96 | 0.98 | *HiSIM-SOTB* | 0.98 | 0.98 |
| BSIM4 | 0.95 | 0.95 | *BSIM6* | 0.98 | 0.98 |
|  |  |  | *BSIM-IMG* | 0.99 | 0.99 |
|  |  |  | *HiSIM2* | 0.97 | 0.97 |
|  |  |  | *HiSIM-HV* | 0.97 | 0.97 |

With 64 and 1,024 instances, alike or each with its own card, twelve models: the ratios are the same within 4 %, but MVSG at 1,024 in tran 1.01. Time of the pass: 0.1 to 1.0 % of LLVM's;
LLVM's code generation takes about as long as before. LLVM 18 (Dev build): HICUM 0.99, EKV 0.92, PSP103 0.94, BSIM4 0.95, BSIM-CMG 0.97, MVSG 0.95.
`tools/measure/ab_osdi.c check`: every callback of all 19 libraries, no bit differs.

**Not reached: HICUM.** With the bias-dependent branches known (recorded at one bias, measured at 16) and no limit of live numbers it takes
0.80 to 0.88 of the time, MEXTRAM 0.95; the others gain nothing more. The branches in question are mostly decided by the card at the
temperature of the device (`vpt < 100`, `cjci > 0`): `defaultCard` could give them weights by evaluating the body with the unknowns at 0.
Then the limit of live numbers has to be looked at again (32 to 100: HICUM 1.0; 150 and more: 0.89).

**Loading again.** A number from memory nobody writes is loaded again for a use more than 40 instructions after its last one, and in every
other block: 0 to 1.5 % (HICUM, EKV, PSP103), nowhere a loss. 20, 40 and 100 are alike. Kernels of digital designs are not touched yet:
their arrays are written, which takes a proof about the writes in between.
A prototype with such a proof (byte ranges, back from the use to the load; swarm/work/order/order_d.cpp, `loadAgain`): rv32 0.96 to 0.98 of the cycles;
the researcher's, with LLVM's MemorySSA, 0.94 to 0.96.
