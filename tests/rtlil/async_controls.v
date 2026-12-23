//@ args: --emit=rtlil
// cosim: exclusive
// Two asynchronous controls ($dffsr), one that loads a signal ($aldff). While `load` is
// active the netlist follows `v`; the simulation took it at the edge. When `clr_n` goes away
// before `set`, the netlist sets; the simulation waits for the next edge. Both are warned of.
module async_controls(input clk, set, clr_n, load, input [3:0] d, v, output reg [3:0] sr = 0, al = 0, same = 0);
  always @(posedge clk or posedge set or negedge clr_n)
    if (!clr_n) sr <= 4'b0010;
    else if (set) sr <= 4'b1011;
    else sr <= d;
  always @(posedge clk or posedge load)
    if (load) al <= {v[2:0], 1'b1};
    else al <= d;
  always @(posedge clk or posedge set or negedge clr_n)
    if (!clr_n) same <= 0;
    else if (set) same <= 0;
    else same <= same + d;
endmodule
