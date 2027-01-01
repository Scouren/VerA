//@ args: --run
// `force` and `release` (IEEE 1364-2005 9.3.2) of a register, of what an `always @*` makes and of a net, at every phase of the
// clock, in a design that runs long without one. A forced variable takes no assignment; after its release a register keeps the
// value until it is assigned, a variable of logic until the logic is evaluated again, and a net has its driver's value at once.
module dut(input clk, input rst, output reg [7:0] n, output reg [7:0] next, output [7:0] twice);
  always @* next = n + 3;
  assign twice = n << 1;
  always @(posedge clk) if (rst) n <= 0; else n <= next ^ twice;
endmodule
module top;
  reg clk, rst; wire [7:0] n, next, twice; integer i, at;
  dut u(clk, rst, n, next, twice);
  task show(input [8*8:1] what); $display("%0t %0s %h %h %h", $time, what, n, next, twice); endtask
  task turn; begin #3 clk = 1; #1 ; #1 clk = 0; #5 ; end endtask
  task run(input integer turns); begin for (i = 0; i < turns; i = i + 1) begin #5 clk = 1; #5 clk = 0; end #1 show("run"); end endtask
  initial begin
    clk = 0; rst = 1; repeat (2) turn; rst = 0;
    run(50);
    force u.n = 8'h11; show("force n"); turn; show("held"); release u.n; show("free"); #1 show("later"); turn; show("clocked");
    run(50);
    #5 clk = 1; force u.n = 8'h22; show("at edge"); #1 show("after"); #4 clk = 0; release u.n; turn; show("clocked");
    run(50);
    force u.next = 8'h40; #1 show("next"); turn; show("held"); release u.next; #1 show("keeps"); show("keeps"); turn; show("clocked");
    run(50);
    force u.next = u.n; #1 show("follows"); turn; show("follows"); turn; show("follows"); release u.next; turn; show("free");
    run(50);
    force u.twice = 8'h0f; #1 show("net"); turn; show("held"); release u.twice; show("driven");
    force u.twice[3:1] = 3'b101; #1 show("bits"); turn; show("held");
    force u.twice[7] = 1'b0; #1 show("two"); release u.twice[3:1]; show("one"); turn; show("one"); release u.twice; show("driven");
    run(50);
    $finish;
  end
endmodule
