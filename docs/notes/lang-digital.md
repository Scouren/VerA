# Digital language track (IEEE 1364-2005 Verilog)

Notes of the `lang-digital` branch, written to be merged into README.md. They say what
was added, where to change what, the limits, and what the other tracks need to know.

## M1a: the shared syntax of IEEE 1364-2005 (lexer, parser, syntax tree)

One parser and one syntax tree serve Verilog, Verilog-A and Verilog-AMS. This milestone
makes that parser accept all of IEEE 1364-2005 Annex A. Verilog-A gets the shared part
(vectors and ranges, based literals, the full operator set, concatenation, selects,
`case`, loops, functions, generate, named connections, ANSI ports, arrays, attributes,
hierarchical names); the digital-only constructs carry `lang::Digital` in
`ast_nodes.def` and are refused in a `.va` file with `VA0207`
(`tests/parser/digital_in_verilog_a.va`).

Of the 786 legal Verilog fixtures of the conformance suite, 759 now parse; the 27 that do
not all fail in the preprocessor (`` `pragma ``, `` `unconnected_drive ``,
`` `begin_keywords `` versions, protected envelopes), which is M4 work.

### What changed

| Area | Change | File |
|---|---|---|
| tokens | 92 keywords (the rest of 1364-2005 Annex B, reserved in all three languages), 20 operators and punctuators, `BasedLiteral`, `UdpSymbol` | `defs/tokens.def` |
| operators | Table 5-4 precedence; shifts, case equality, xnor, reduction operators; `**` is now left-associative (5.1.2 and LRM 4.2.2: only `?:` associates right to left; the old table had it right-associative) | `defs/operators.def` |
| lexer | based literals (`'b1x0z`, `'sd 12`; a size is the `IntLiteral` before it, joined by the parser), escaped identifiers, per-character tokens inside `table ... endtable` and `edge [...]` | `src/lex/lexer.cpp`, `lex/lexer.h` |
| preprocessor | in Verilog `<+` is `<` then `+` (the token exists only where the language has contributions) | `src/pp/preprocessor.cpp` |
| keyword hash | 4096 slots instead of 512: a one-level perfect hash needs a sparse table (150 keywords) | `lex/token.h` |
| syntax tree | 74 new node kinds; `ParamDecl` is now always inside a `ParamGroup`; blocks carry a `Label` | `defs/ast_nodes.def` |
| parser | split by area; every production of Annex A | `src/parser/*.cpp`, `src/parser/parser_impl.h` |
| sema (compiled path) | reads the new shapes for exactly what it supported before; everything else is reported as `VA0902` at the construct, never dropped | `src/sema/sema.cpp`, `src/items/item_tree.cpp` |

### Where to change what (replaces the parser lines of README "Where to change what")

`src/parser/` is one class, `Parser` (`parser_impl.h`: cursor, tree building, error
recovery), with its productions split over five files:

| File | Productions |
|---|---|
| `parser.cpp` | compilation unit, natures, disciplines, module header, the module-item dispatch (`parseModuleItemNoAttrs`), branch and discipline net declarations |
| `parser_decl.cpp` | attributes, ranges, declarators, strengths, delays, ports, nets and `reg`, variables, events, genvars, parameters, functions, tasks |
| `parser_inst.cpp` | module/UDP instances, gates, continuous assignments, `defparam`, generate, UDP definitions, specify blocks and timing checks, configurations |
| `parser_stmt.cpp` | statements (`parseStatementNoAttrs`), blocks, `case`, loops, event and delay controls, assignments, task enables |
| `parser_expr.cpp` | expressions, numbers, concatenations, selects, hierarchical names, calls, min:typ:max |

* A statement: a `case` in `parseStatementNoAttrs`. A module item: a `case` in
  `parseModuleItemNoAttrs`. An expression form: `parsePrimary` / `parsePostfix`.
* A construct only some languages have: set its mask in `ast_nodes.def` and call
  `requireLang(NodeKind::X, token, "what it is")` where it starts.
* Loops over statements stop at every block closer (`parser_sets::kBlockClosers`), and
  `parseStatement` never consumes one; `parseModuleItem` always consumes at least one
  token. Keep both properties: they are what makes error recovery terminate (the fuzzer
  checks it).
* Shapes worth knowing:
  * a declaration is a list: qualifiers first (`Modifier` = one keyword, `Range`,
    `Strength`, `Delay`), then one `Ident` (plain name) or `Declarator` (name with
    dimensions and/or an initial value) per declared name;
  * `ParamGroup` (`parameter` | `localparam` | `specparam`, type qualifiers, then
    `ParamDecl`s); the analog `from` range stays on `ParamDecl.rhs`;
  * `Instance.lhs` is a `ParamAssigns` list (named `ParamAssign`s, or ordered
    expressions; for a UDP: a `Strength` and the delay values), `Instance.rhs` an
    `InstanceBody` or, for several instances, an `InstanceBodies` list; connections are
    expressions, `PortConn` (named) or `EmptyArg`;
  * a plain `assign a = b;` is a `ContinuousAssign`; with a strength, a delay or several
    targets it is an `AssignGroup` of them;
  * `always @(...) s` keeps the event control on the `AlwaysBlock` (as before);
    anywhere else `@(...) s` is an `EventStmt`, `#d s` a `DelayStmt`;
  * a task enable, user or system, is `TaskEnable(Call | HierCall)`;
  * `8'hFF` is `SizedLit` (main token = the based literal, lhs = the size token), `'hFF`
    a `BasedLit`;
  * attribute instances wrap what they precede: `Attributed(Attributes, node)`. Consumers
    unwrap (`Analyzer::unwrap` in sema).
  * a UDP table row (`UdpEntry`) and an edge descriptor list (`EdgeList`) are token
    ranges: the lexer delivers one `UdpSymbol` token per character there.

### For the other tracks

* **Analog track.** The parser accepts the shared syntax in `.va` files, and sema
  reports each construct it has no meaning for as `VA0902` ("parsed, but not supported by
  semantic analysis yet"): `Analyzer::unimplemented` in `sema.cpp`, in the `default:` of
  `expr`, `stmt` and `runModule`. Implementing one is a `case` there.
  `parseFunction(analogTok)` records the `analog` keyword of an analog function as the
  first `Modifier` child. `parseParamAssignment` holds the `from` range code.
* **Operators without an HIR operation** (`<<`, `>>`, `<<<`, `>>>`, `===`, `!==`, `~^`,
  `^~`, the reduction operators) have `Error` in the HIR column of `operators.def`;
  `binaryExpr` and the `Unary` case report them. Give them an `HOP` row to implement.
* **Keyword budget.** `TokenKind` is one byte (a SoA column, `TokenSet` has 256 bits) and
  the perfect hash stores a key index in a byte (`N < 255`). There are 150 keywords and
  212 token kinds now, so 44 kinds are left. The LRM's remaining analog keywords fit only
  if the math functions stay built-ins (`builtins.def`) rather than keywords; otherwise
  `TokenKind` has to grow to 16 bits (tokens become 6 bytes) and `TokenSet` with it.
* Two identifiers in existing tests became reserved words and were renamed:
  `tests/backend/kernel_plan.va` (`tri` to `tri3`), `tests/consteval/errors.va` (`edge`
  to `edge_len`). `tests/parser/unsupported.va` and `recovery.va` used `genvar`,
  `function`, `while` and a block-local `real` as examples of unimplemented syntax; they
  now use `ground`, `connectrules`, `paramset`.

## M2: the digital reference simulator, on two language-neutral layers

`vamsc --run design.v` elaborates and simulates a Verilog design: event-driven, four-state,
on the stratified queue of 1364-2005 clause 11. The transcript ($display and friends) goes
to standard output, diagnostics to standard error. Exit status: 0 normal end, 1 compile-time
errors, 3 a run-time error. `--stop-after=elab` runs every compile-time check and nothing
else (this is how `tools/conformance/run.py` "compiles" a Verilog fixture). `+name[=value]`
arguments are plusargs. `--top` picks the top module.

The simulator (`src/run/digital_*.cpp`, class `dig::Sim`) is one client of two layers that
know nothing about it:

| Layer | Header | Source | What |
|---|---|---|---|
| elaborated design | `include/vams/elab/design.h` | `src/elab/design.cpp` | the data: scopes, declarations, parameters, routines, items, port bindings, UDPs, bound expressions; name lookup |
| elaborator | `include/vams/elab/elaborator.h` | `src/elab/elaborate.cpp` (hierarchy), `ports.cpp` (port bindings, implicit nets, strengths), `udp.cpp` (UDP definitions), `bind.cpp` (expressions: 5.4/5.5 sizing) | builds the design from the syntax tree |
| evaluation | `include/vams/elab/eval.h` | `src/elab/eval.cpp` (operators, pure system functions), `const_func.cpp` (constant functions on the syntax tree) | `ExprEval` (every clause-5 operator once; reads and calls are hooks), `ConstEval` (elaboration's client) |
| system task table | `include/vams/elab/systf.h` | `src/elab/systf.cpp`, `defs/digital_systf.def` | names, function result sizes |
| run-time pieces (AST-free, `vamssim`) | `include/vams/sim/scheduler.h` | header only | the four regions of a time slot; a client gives `beginSlot`, `execute`, `endOfSlot` |
| | `include/vams/sim/net.h` | `src/sim/net.cpp` | strength ranges, wired logic, tri0/tri1/supply/trireg (4.6, 7.9-7.13) |
| | `include/vams/sim/udp.h` | `src/sim/udp.cpp` | UDP tables: checking (8.1.6) and evaluation (8.6) |
| | `include/vams/sim/fileio.h` | `src/sim/fileio.cpp` | descriptors and mcds, $fgetc/$fgets/$fread/$fseek..., the $fscanf/$sscanf engine (17.2) |
| | `include/vams/sim/readmem.h` | `src/sim/readmem.cpp` | $readmemb/$readmemh data files (17.2.8) |
| | `include/vams/sim/logic_format.h` | `src/sim/logic_format.cpp` | $display formatting of four-state values (17.1.1) |
| | `include/vams/sim/dist.h` | `src/sim/dist.cpp` | $random and the 17.9 distributions |

The simulator itself:

| File | What |
|---|---|
| `digital_sim.h` | `Sim : elab::Elaborator, elab::ExprEval`; its own arrays are parallel to the design's (`objRt` per declaration: storage slot, inout alias; `routineRt` per routine: compiled code, frame size) |
| `digital_elab.cpp` | `Sim::elaborate`: the design, then `bindBehaviour` walks `Design::items` |
| `digital_expr.cpp` | lvalues |
| `digital_stmt.cpp` | statements to instructions; continuous assignments, gates, UDP instances, port connections as drivers |
| `digital_eval.cpp` | storage, writes, function calls (the `ExprEval` hooks) |
| `digital_kernel.cpp` | threads, waits, net resolution, the run loop on `sim::Scheduler` |
| `digital_systf.cpp`, `digital_files.cpp` | system tasks and functions |
| `digital_run.cpp` | the driver: `runDigital` |

Where to change what:

* A declaration rule, a parameter rule, generate, instance arrays, port binding: `src/elab/`.
  Report with the `VA08xx` codes (`defs/diagnostics.def`, `docs/diag/VA08xx.md`).
* A new expression form or operator: `bindSelf` / `fixWidth` in `src/elab/bind.cpp`, its
  evaluation in `ExprEval::evalVec` / `evalReal` (`src/elab/eval.cpp`).
* A system function: a row in `defs/digital_systf.def`; a pure one (a function of its
  arguments) in `ExprEval::pureSysCall`, so constants can use it; others in
  `Sim::evalSysCall`. A system task: `Sim::execSysTask`.
* A statement: `Sim::compileStmt` (an instruction) and `Sim::step` (what it does).

### Elaborated design: for other tracks

Building one: `elab::Elaborator el(ast, tokens, sm, strings, tokenValues, opts, diags);
el.elaborate();` then read `el.design` (tokens must have been through `resolveTokens`). The
elaborator reports only what is wrong with the hierarchy and the declarations; behaviour
is left to the client.

* **Scopes.** `design.scopes[0]` is the root; `design.topScopes` the top modules. A scope
  is a module instance, a generate block (`name[3]` for a loop iteration, `genblk<n>`
  for an unnamed one, 12.4.3), a named block, a task or a function. `Scope::names` maps a
  symbol to an `Entity` (declaration, parameter, scope, routine, genvar, genvar value of
  the loop iteration, branch). Lookup: `Design::lookupLexical` (upward to the module,
  routines and scopes beyond it, 12.7), `Design::upwardScope` (12.5),
  `Elaborator::resolvePath` (a hierarchical name, constant indices evaluated).
* **Instances.** A module instance's scope has `moduleName`, `instNode` (the
  `InstanceBody`), `instanceOf` (the `Instance`), for an element of an instance array
  `arrayIndex`, `arrayPos` and `arrayCount`, and `bindings`: one `PortBinding` per port of
  `design.modulePorts[scope]` with the actual expression node (evaluated in the parent
  scope; 0 = unconnected).
* **Parameters** have their final value (`Param::value` as a `LogicVec` with
  `isSigned`/`range`, or `real`), with `source` saying whether it came from the default, an
  ordered or named override, or a defparam, and `valueNode`/`valueScope` where. Typing
  follows 4.10.1 (a range or type wins; otherwise the final value's). A Verilog-AMS `from`
  range stays on the `ParamDecl` (`Param::node`, its rhs): the elaborator does not check it.
* **Declarations** (`design.objects`, type `elab::Decl`): kind, net or variable type,
  direction, range, array dimensions, signedness, implicit, the declaring node; a
  Verilog-AMS net declared with a discipline has `discipline` set.
* **Items** (`design.items`, also `Scope::items`): `Process` (initial/always), `Assign`,
  `NetInit` / `VarInit` (declaration assignments), `Gate`, `UdpInstance`,
  `ModuleInstance`, `Specify`, `Analog` (an `analog` block: the analog track compiles it),
  `Other` (anything else, for the client to accept or report). Analog functions are
  routines with `analog` set; `branch` declarations are `design.branches`.
* **Expressions** bound with `bindExpr` / `bindAssignRhs` / `bindCondition` land in
  `design.exprs`: every node has its width and sign by 5.4/5.5; `EOp::Resize` marks
  where a context extends an operand; reals are `EF_Real`. `ConstEval` evaluates
  constants; a simulator derives from `ExprEval` and supplies reads and calls.

### For the compiled digital back end

What a compiled process needs, and where the reference simulator has it:

* **Sizes and signs (5.4, 5.5).** Take them from the bound expression tree, not from the
  syntax: `Expr::width` is the size the operation is carried out in, `isSigned()` the
  sign; context-determined operands have already been widened (`fixWidth`), so an
  operator node's operands have its width, except: shift amounts, `**` exponents,
  comparison results (1 bit; `c` = 1 signed, 2 real), reduction and logical results (1
  bit), concatenation parts (self-determined), the condition of `?:`. `Resize` extends
  with the sign only when its own node is signed. A real operand anywhere makes the node
  real (`ToReal` / `ToVec` are explicit).
* **Value set.** Four states per bit: two planes `a`/`b` (`base/logic.h`: 0=00, 1=10,
  z=01, x=11). Every operator's x/z rules are in `lv::` (arithmetic with any x/z bit is
  all x; `==` gives x, `===` never does; `?:` with an x condition merges bit by bit,
  Table 5-21; shifts by an x amount are x). Nets start at z and variables at x; a real
  at 0.0; an event is a 32-bit counter whose change wakes its waiters.
* **What a suspended process saves.** The interpreter's thread (`Thread` in
  `digital_sim.h`) is the list: the code position, the stack of entered named blocks
  (for `disable`), loop counters of `repeat`, temporaries of intra-assignment delays (the
  value is computed before the delay, 9.2.1), the frames of automatic tasks and
  functions (static ones are ordinary storage), and the event-control registration it
  waits on (each registered expression with its last value, to detect edges; `@*` is
  the read set of the statement). A function never suspends (10.4.4).
* **Scheduling.** Use `sim::Scheduler` with a resume event per process and a generation
  counter: a stale wake-up (the process was disabled or woken by something else) is
  dropped. Blocking assignments write at once and wake waiters into Active; `#0` goes to
  Inactive; non-blocking updates to Nba; `$strobe` and `$monitor` to Postponed.
  Continuous assignments and primitives re-evaluate in Active when an input changes; an
  inertial delay cancels the update it supersedes (generation again).
* **Nets.** Each driver keeps its value (and strengths); `sim::resolveBit` gives a bit's
  value and strength range from its drivers and the net type.

### Limits after M2

Not done yet (M3): value change dumps (clause 18), specify-block path delays and timing
checks (clauses 14, 15; the AST-free timing-check state machines are to go to
`sim/`), `$fscanf` `%v`, configurations (clause 13), `` `default_nettype ``,
`` `celldefine ``, `` `unconnected_drive `` and `` `pragma `` in the preprocessor.
