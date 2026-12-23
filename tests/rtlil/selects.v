//@ args: --emit=rtlil
// cosim: clean
// Constant and variable selects of vectors that do not start at 0 or count upwards. A select
// outside the vector is x: any value ($shiftx).
module selects(input [11:4] d, input [0:7] u, input signed [3:-4] n, input [3:0] i, input signed [2:0] s,
               output bit_d, bit_u, bit_n, output [2:0] part_d, output [0:2] part_u, output [3:0] up_d, down_d, up_u, down_u, output const_d, output [1:0] const_u);
  assign bit_d = d[i], bit_u = u[i], bit_n = n[s];
  assign part_d = d[7:5];
  assign part_u = u[2:4];
  assign up_d = d[i +: 4], down_d = d[i -: 4];
  assign up_u = u[i +: 4], down_u = u[i -: 4];
  assign const_d = d[4], const_u = u[6:7];
endmodule
