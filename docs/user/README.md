# VerA

VerA is a compiler for Verilog, Verilog-A and Verilog-AMS. It reads a
Verilog-A device model, a digital IEEE 1364 design, or a mix of both, and
runs it, or compiles it: into a program, a library that a circuit simulator
loads, a device as LLVM IR text, or a netlist for synthesis. A compiled model
has an exact Jacobian, charges, noise and state, and prints the numbers that
`vera --run` prints.

This book has four parts.

1. **[Learn Verilog-AMS](learn/getting-started.md)** teaches the language from
   nothing, the way *The Rust Programming Language* teaches Rust: one
   construct per chapter, each with a model you can run, and exercises at the
   end. Every chapter also shows how the same thing looks in VerA.
2. **[Using VerA](using/install.md)** is the reference for the tool: installing
   it, every command-line option, the `//!` testbench directives, diagnostics,
   the attributes VerA reads, and the choices VerA makes where the standard
   leaves one open.
3. **[VerA devices in your own simulator](host/why.md)** is for simulator
   authors. It documents what a compiled device offers to the simulator that
   loads it, and walks through a small host that solves a circuit with one.
4. **[Conformance and performance](conformance.md)** gives the measured
   numbers: how much of the standards VerA covers, and how fast it is.

## The examples are checked

Every command and every output in this book is real. Each example is a file
under `docs/user/examples/`, and each transcript shown after it (the lines
starting with `$`, and what follows them) is a `.out` file that CI re-runs
with `tools/doctest.py` on every push. If VerA's output changes, the check
fails until the page is updated. So the output you read is the output the
current VerA prints.

## The standard

VerA implements the Verilog-AMS Language Reference Manual 2023 (the "LRM"),
and through it IEEE 1364-2005, which the LRM inherits for the digital half.
The book cites clauses as `LRM §5.6.1` and `IEEE 1364-2005 §9.2`. Where the
text is silent or vague, [Implementation-defined
choices](using/implementation.md) says what VerA does.
