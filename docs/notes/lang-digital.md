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
