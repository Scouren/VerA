//@ dump: ast
// IEEE 1364-2005 A.3, A.4, A.2.6, A.2.7: gate and switch primitives, module and UDP
// instances, generate constructs, defparam, functions and tasks.
module hier(input clk, input [3:0] d, output [3:0] q);
  wire a, b, c, y;
  and g1 (y, a, b), g2 (y, a, c);
  nand #(1, 2) (y, a, b);
  bufif1 (strong1, pull0) #(1, 2, 3) b1 (y, a, c);
  pullup (weak1) p1 (y);
  tranif0 t1 (a, b, c);
  not n1 [3:0] (q, d);
  leaf u1 (a, b, y);
  leaf #(.W(4), .D()) u2 (.x(a), .y(), .z(y));
  leaf #(4, 2) u3 (a, , y), u4 [1:0] (.x(a), .y(b), .z(y));
  udp (y, a, b);
  udp (strong0, weak1) #3 u5 (y, a, b);
  udp #(1, 2) u6 (y, a, b);
  defparam u1.W = 8, hier.u2.D = 1:2:3;
  assign y = a;
  assign (pull1, strong0) #2 y = a & b, c = ~a;
  genvar i;
  generate
    for (i = 0; i < 4; i = i + 1) begin : bit
      leaf u (d[i], clk, q[i]);
    end
    if (1) begin : yes wire t; end else begin : no wire t; end
    case (2)
      1: wire one;
      2, 3: begin : two wire w; end
      default: ;
    endcase
  endgenerate
  if (0) leaf lone (a, b, c);
  else if (1) ;
  function automatic signed [7:0] add (input [7:0] x, y);
    add = x + y;
  endfunction
  function integer old_style;
    input integer n;
    (* in_attr *) input reg [3:0] m;
    reg [3:0] t;
    begin
      t = m;
      old_style = n + t;
    end
  endfunction
  function real rf; input real r; rf = r * 2.0; endfunction
  task automatic t1 (input [7:0] x, output reg y, inout integer z);
    y = ^x;
  endtask
  task t2;
    input a;
    output b;
    integer k;
    begin b = a; end
  endtask
  task t3; endtask
endmodule
