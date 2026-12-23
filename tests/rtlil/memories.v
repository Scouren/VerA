//@ args: --emit=rtlil
// cosim: clean
// Arrays that are addressed by a signal are memories ($memrd, $memwr, $meminit); those that
// are reset asynchronously, read after `=`, or only ever indexed by constants are registers.
module memories(input clk, rst, we, input [3:0] ra, wa, input [7:0] d, output [7:0] r0, rom, output reg [7:0] r1 = 0, output [3:0] off, two, output [7:0] rs, pipe, output reg [7:0] bl);
  reg [7:0] ram [0:15];
  reg [7:0] text [0:7];
  reg [3:0] from4 [4:11];
  reg [3:0] grid [0:3][3:0];
  reg [7:0] bank [0:3];
  reg [7:0] stage [0:2];
  reg [7:0] after [0:3];
  integer i, j;
  initial begin
    for (i = 0; i < 16; i = i + 1) ram[i] = i * i;
    for (i = 4; i < 12; i = i + 1) from4[i] = i;
    for (i = 0; i < 4; i = i + 1) for (j = 0; j < 4; j = j + 1) grid[i][j] = i + 2 * j;
    for (i = 0; i < 4; i = i + 1) begin bank[i] = 0; after[i] = i; end
    for (i = 0; i < 3; i = i + 1) stage[i] = 0;
    $readmemh("tests/rtlil/memory.hex", text);
    bl = 0;
  end
  assign r0 = ram[ra], rom = text[ra[2:0]], off = from4[{1'b0, ra[2:0]} + 4], two = grid[ra[1:0]][ra[3:2]], rs = bank[ra[1:0]], pipe = stage[2];
  always @(posedge clk) begin
    if (we) ram[wa] <= d;
    if (d[0]) ram[wa][7:4] <= ra;     // the later write wins where both hit
    r1 <= ram[ra];
    if (we) from4[wa] <= d[3:0];      // outside [4:11]: not written
    grid[wa[1:0]][wa[3:2]][0] <= d[0];
    stage[0] <= d;
    stage[1] <= stage[0];
    stage[2] <= stage[1];
  end
  always @(posedge clk or posedge rst)
    if (rst) for (i = 0; i < 4; i = i + 1) bank[i] <= i;
    else if (we) bank[wa[1:0]] <= d;
  always @(posedge clk) begin
    after[wa[1:0]] = d;
    bl <= after[ra[1:0]];             // the new word when the addresses are equal
  end
endmodule
