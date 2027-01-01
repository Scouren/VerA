#!/usr/bin/env python3
"""Instances of one module that differ in one constant (tools/digital_fuzz.py --kind instances).

    tools/digital_instances.py SEED

A compiled program lets such instances share a function, or makes them lanes of one kernel, if
their text is the same but for what a table can hold. So here one module has a constant in every place
where the language takes one, and each instance changes a single one of them: counts of `repeat`
and `for`, delays, labels of case, casez and casex, widths, the range a vector or an array is declared
with, constant indices and parts, replications, shifts, signedness, reals, strings, names of files.
"""
import random
import sys

# name, declaration, value of most instances, others
PLACES = [
    ("REP", "", "2", ["0", "1", "3", "7"]),
    ("FOR", "", "4", ["1", "2", "6", "8"]),
    ("DLY", "", "2", ["1", "3", "4"]),
    ("DL2", "real ", "1.0", ["2.0", "2.4", "0.6"]),
    ("CAS", "[2:0] ", "3'd2", ["3'd0", "3'd5", "3'd7"]),
    ("CAZ", "[2:0] ", "3'b1?0", ["3'b??1", "3'b01?", "3'b110"]),
    ("CAX", "[2:0] ", "3'bx01", ["3'b1xx", "3'b0x1", "3'b111"]),
    ("WID", "", "8", ["5", "7", "9", "12"]),
    ("LOW", "", "0", ["1", "3", "-2"]),
    ("ALO", "", "0", ["1", "2", "5"]),
    ("IDX", "", "3", ["0", "1", "6"]),
    ("IDW", "", "2", ["0", "1", "5"]),
    ("PRT", "", "1", ["0", "2", "4"]),
    ("RPL", "", "2", ["1", "3", "4"]),
    ("SHF", "", "1", ["0", "2", "5"]),
    ("ADD", "[15:0] ", "16'd3", ["16'd0", "16'hffff", "16'd9"]),
    ("SGN", "signed [3:0] ", "4'sd5", ["-4'sd3", "-4'sd8", "4'sd1"]),
    ("USG", "[3:0] ", "4'd5", ["4'd13", "4'd8", "4'd0"]),
    ("RSV", "[15:0] ", "16'h1234", ["16'h0", "16'hbeef"]),
    ("XZC", "[3:0] ", "4'b0101", ["4'bx101", "4'b01z1", "4'b0100"]),
    ("RLC", "real ", "1.5", ["0.25", "3.0", "-2.5"]),
    ("STR", "[8*6:1] ", '"alpha"', ['"beta"', '"gamma"', '"x"']),
    ("FMT", "", "0", ["1", "2"]),
    ("CND", "", "1", ["0"]),
    ("RNG", "", "0", ["1", "2", "-1", "5"]),
    ("DIR", "", "0", ["1"]),
    ("RNA", "", "0", ["1", "2", "-1"]),
]

MODULE = """
module m #(%(params)s)(input clk, input rst, input [15:0] d, output [15:0] q);
  reg [WID-1:0] w; reg [LOW+7:LOW] v; reg [7:0] a [ALO:ALO+3]; reg [15:0] s, t, u; reg [7:0] c; integer i, n, k; real r;
  reg [7:0] bits; reg [15:0] mem [0:7];
  reg [RNG+7:RNG] g; reg [(DIR ? 0 : 7):(DIR ? 7 : 0)] h; reg [7:0] b [RNA:RNA+3];   // written by indices that say nothing of the range
  always @(posedge clk) if (rst) begin g <= 0; h <= 8'h81; for (k2 = 0; k2 < 4; k2 = k2 + 1) b[RNA + k2] <= 0; end else begin
    g[d[2:0]] <= d[3]; if (d[4]) g[c[1:0] +: 2] <= d[6:5]; if (d[5]) h[d[2:0]] <= ^d; b[d[2:0]] <= d[9:2]; end
  wire [15:0] n5 = {g, h} ^ {b[RNA], b[RNA + 3]} ^ (g[d[2:0]] === 1'b1) ^ {h[d[2:0]] === 1'b1, 3'd0};
  wire [15:0] n1 = (s << SHF) + ADD;
  wire signed [15:0] n2 = $signed(s) >>> SHF;
  wire [15:0] n3 = {RPL{c[PRT +: 3]}};
  reg [15:0] y; integer k1, k2;
  always @* begin y = n1; case (c[2:0]) CAS: y = n2; CAS + 3'd1: y = ~n1; default: y = n3; endcase end
  always @(posedge clk) if (rst) begin w <= 0; s <= RSV; t <= 0; u <= 0; c <= 0; v <= 0; bits <= 0; end else begin
    w <= w + d + 1; c <= c + 1; s <= y ^ d; t <= {t[14:0], t[15]} + n2 + w;
    v[d[1:0] + %(low)s] <= d[4]; v[LOW + IDX] <= ^d; bits[IDX] <= d[2]; bits[IDW +: 2] <= d[1:0];
    casez (d[2:0]) CAZ: u <= u + 1; 3'b000: u <= u ^ 16'h11; default: u <= u + ADD; endcase
    casex (c[2:0]) CAX: u[3:0] <= u[3:0] + 4'd3; default: ; endcase
    if ($signed(d[3:0]) < SGN) t[1] <= ~t[1]; if (d[3:0] < USG) t[2] <= ~t[2];
    if (d[3:0] === XZC) t[3] <= 1'b1;
    for (i = 0; i < FOR; i = i + 1) if (d[i]) t[i + 4] <= s[i];
  end
  always @(posedge clk) if (rst) begin for (k1 = 0; k1 < 4; k1 = k1 + 1) a[ALO + k1] <= k1; for (k1 = 0; k1 < 8; k1 = k1 + 1) mem[k1] <= k1; end else begin a[ALO + d[1:0]] <= d[9:2]; mem[d[2:0]] <= {8'd0, a[ALO + 1]}; end
  assign q = t ^ u ^ {v, bits} ^ w ^ y ^ n5;
  // (without kernels: threads)
  initial begin n = 0; k = 0; r = RLC;
    repeat (REP) begin #DLY n = n + 1; r = r * RLC + ADD; end
    #(DL2) for (k = 0; k < FOR; k = k + 1) n = n + (k ^ SGN);
    $display("%%m %%0t %%0d %%g %%0s", $time, n, r, STR);
    if (CND) $display("%%m yes %%b", XZC); else $display("%%m no");
    case (FMT) 0: $display("%%h", ADD); 1: $display("%%0d", ADD); default: $display("%%b", ADD); endcase
    wait (c == 8'd9) #1 $display("%%m at %%0t %%h %%h", $time, q, a[ALO + 2]);
  end
  task show(input integer x); begin repeat (REP) @(negedge clk); $display("%%m show %%0t %%0d %%h", $time, x + IDX, t); end endtask
  initial begin #30 show(ADD); #DLY show(PRT); end
  function [15:0] f(input [15:0] x); integer j; begin f = x + ADD; for (j = 0; j < FOR; j = j + 1) f = {f[14:0], f[15]} ^ (x >> SHF); case (x[2:0]) CAS: f = ~f; default: ; endcase end endfunction
  wire [15:0] n4 = f(t);
  always @(negedge clk) if (c == 8'd12) $display("%%m f %%h %%h", n4, f(s));
%(extra)s
endmodule
"""


def source(seed):
    r = random.Random(seed)
    place = r.choice(PLACES)
    if r.random() < 0.7:          # one constant is different, in some of the instances
        places = [place]
    else:
        places = r.sample(PLACES, r.randrange(2, 5))
    n = r.choice([2, 3, 4, 5, 8, 9, 16])
    params = ", ".join(f"parameter {t}{name} = {v}" for name, t, v, _ in PLACES)
    insts = []
    for i in range(n):
        name, _, usual, others = places[i % len(places)]
        v = usual if i == 0 or r.random() < 0.3 else r.choice(others)
        insts.append(f"  wire [15:0] q{i}; m #(.{name}({v})) u{i}(.clk(clk), .rst(rst), .d(d{f' + 16{chr(39)}d{i}' if r.random() < 0.3 else ''}), .q(q{i}));")
    extra = ""
    if r.random() < 0.25:         # a file by name
        extra = "  reg [8*12:1] file; integer fd; initial begin file = {STR, \".txt\"}; #90 fd = $fopen(file, \"w\"); $fdisplay(fd, \"%m %0d\", ADD); $fclose(fd); fd = $fopen(file, \"r\"); $display(\"%m file %0s %0d\", file, fd != 0); $fclose(fd); end"
    cycles = r.randrange(16, 60)
    text = MODULE % {"params": params, "extra": extra, "low": "LOW"}
    show = "$display(\"%0t" + " %h" * n + "\", $time, " + ", ".join(f"q{i}" for i in range(n)) + ");"
    return text + "module top; reg clk, rst; reg [15:0] d; integer i;\n" + "\n".join(insts) + f"""
  initial begin clk = 0; rst = 1; d = 1; repeat (2) begin #5 clk = 1; #5 clk = 0; end rst = 0;
    for (i = 0; i < {cycles}; i = i + 1) begin d = {{d[14:0], d[15] ^ d[13] ^ d[12] ^ d[10]}}; #5 clk = 1; #5 clk = 0; {'if (i % 5 == 0) ' if r.random() < 0.6 else ''}{show} end
    #100 {show} $finish; end
endmodule
"""


if __name__ == "__main__":
    if len(sys.argv) != 2:
        raise SystemExit(__doc__)
    sys.stdout.write(source(int(sys.argv[1])))
