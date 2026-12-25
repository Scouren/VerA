//@ dump: pp
// The text of a macro may include a file (IEEE 1364-2005 19.3.1: the expansion takes the place of
// the call), and that file may undefine the macro whose text is being read, or define it anew: the
// text goes on to its end, and the next use sees the new definition.
`define M first `include "inputs/undef.vh" last
`M
`ifdef M
still_defined
`endif
`define M(x) x = 1; `include "inputs/redefine.vh" x = 11;
`M(a)
`M(b)
