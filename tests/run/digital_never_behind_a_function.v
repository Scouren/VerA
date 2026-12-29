//@ args: --run
// Nobody drives `d`: the function of it is evaluated at time 0 and never again, and the block behind it does not run. The plan writes the
// function out as logic of its own; its check (an internal error, --verify-each) took that logic for something that runs again.
module enc(input [63:0] d, output [7:0] c);
  function [7:0] check(input [63:0] x);
    integer i;
    begin check = 0; for (i = 0; i < 64; i = i + 1) check[i % 8] = check[i % 8] ^ x[i]; end
  endfunction
  assign c = check(d);
endmodule
module dec(input [63:0] d, input [7:0] c, output reg double);
  wire [7:0] again; wire [6:0] syn = again[6:0] ^ c[6:0]; wire odd = ^d ^ ^c;
  enc u(.d(d), .c(again));
  integer i;
  always @* begin double = !odd && syn != 0; for (i = 0; i < 64; i = i + 1) begin end end
endmodule
module ram(input clk, input rst, input we, input [63:0] wd);
  wire [7:0] ec; wire [63:0] dq; reg v;
  enc u_e(.d(we ? wd : dq), .c(ec));
  always @(posedge clk) if (rst) v <= 0;
  initial #1 $display("%b", ec);
endmodule
