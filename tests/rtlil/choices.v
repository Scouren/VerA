//@ args: --emit=rtlil
// cosim: clean
// What the netlist has to choose once: one comparison per element or position, however the index is written; a table for a
// `case` of constants; one $pmux for a chain of comparisons with one signal; enables, synchronous resets and the plain $dff
// of a state.
module choices(input clk, input rst, input we, input [2:0] i, input [4:0] s, input [11:0] d, output [11:0] whole, part, last,
               output [7:0] rom, output reg [11:0] pick, output reg [3:0] count, output [1:0] at, output [3:0] ripple);
  reg [11:0] words[0:7];  // registers: they have a reset
  reg [95:0] flat;
  reg [0:95] back;
  integer k;
  always @(posedge clk or posedge rst)
    if (rst) for (k = 0; k < 8; k = k + 1) words[k] <= 0;
    else if (we) words[i] <= d;
  assign whole = words[i];

  always @(posedge clk)
    if (rst) begin
      flat <= 0;
      back <= 0;
    end else if (we) begin
      flat[(i + 1) * 12 - 1 -: 12] <= d;  // a stride of 12, no multiplier
      back[i * 12 +: 12] <= d;
    end
  assign part = flat[i * 12 + 11 -: 12], last = back[(7 - i) * 12 +: 12];

  function [7:0] table8(input [4:0] a);
    case (a)
      0: table8 = 8'h63;
      1: table8 = 8'h7c;
      2: table8 = 8'h77;
      3: table8 = 8'h7b;
      4, 5: table8 = 8'hf2;
      6: table8 = 8'h6b;
      7: table8 = 8'h6f;
      9: table8 = 8'hc5;
      default: table8 = 8'h30;
    endcase
  endfunction
  assign rom = table8(s);

  always @*
    if (s == 0) pick = d;
    else if (s == 3) pick = whole;
    else if (s == 4 || s == 7) pick = ~d;
    else if (s == 9) pick = d + 1;
    else if (s == 17) pick = d;
    else pick = 0;

  always @(posedge clk)  // $sdffe
    if (rst) count <= 5;
    else if (we) count <= count + 1;

  reg [1:0] state;  // a machine's: $dff
  always @(posedge clk)
    if (rst) state <= 0;
    else case (state)
      0: if (we) state <= 1;
      1: state <= i[0] ? 2 : 3;
      2: if (!we) state <= 3;
      3: state <= 0;
    endcase
  assign at = {state == 3, state == 1};

  reg [3:0] toggles;  // each bit is the next one's clock
  genvar g;
  always @(posedge clk or posedge rst) if (rst) toggles[0] <= 0; else toggles[0] <= ~toggles[0];
  generate for (g = 1; g < 4; g = g + 1) begin : stage
    always @(negedge toggles[g - 1] or posedge rst) if (rst) toggles[g] <= 0; else toggles[g] <= ~toggles[g];
  end endgenerate
  assign ripple = toggles;
endmodule
