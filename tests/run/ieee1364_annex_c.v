//@ args: --run --std=1364-2005
// IEEE 1364-2005 Annex C (informative): the tasks and functions of a batch run.
`timescale 1us/1ns
module slow;
  real t;
  time n;
  initial begin t = 2.5; n = 7; end
endmodule
`timescale 1ns/1ns
module leaf(input a, output y);
  assign y = ~a;
  function f(input x); f = x; endfunction
  task tick; begin : body end endtask
endmodule
module top;
  integer good, bad;
  task check(input [8*24:1] what, input ok);
    if (ok === 1'b1) good = good + 1;
    else begin bad = bad + 1; $display("BAD %0s", what); end
  endtask

  // C.1
  reg [2:0] en, d;
  wire [3:0] bus;
  wire one;
  assign bus[1] = en[0] ? d[0] : 1'bz;
  assign bus[1] = en[1] ? d[1] : 1'bz;
  assign bus[1] = en[2] ? d[2] : 1'bz;
  assign one = d[0];
  integer f, n, n0, n1, nx;
  // C.2
  reg [1:4] pat [0:2];
  integer index;
  wire i1, i2, i3, i4;
  assign {i1, i2, i3, i4} = $getpattern(pat[index]);
  // C.9
  slow s();
  leaf u(one, );
  // C.13
  reg [7:0] mem [0:7];

  initial begin
    good = 0; bad = 0;
    en = 3'b000; d = 3'b010;
    #1 check("no driver", $countdrivers(bus[1], f, n, n0, n1, nx) == 0);
    check("counts 0", f == 0 && n == 0 && n0 == 0 && n1 == 0 && nx == 0);
    en = 3'b001;
    #1 check("one driver", $countdrivers(bus[1], f, n, n0, n1, nx) == 0 && n == 1 && n0 == 1);
    en = 3'b111; d = 3'b01x;
    #1 check("three drivers", $countdrivers(bus[1], f, n, n0, n1, nx) == 1);
    check("counts 3", f == 0 && n == 3 && n0 == 1 && n1 == 1 && nx == 1);
    force bus[1] = 1'b0;
    #1 check("forced", $countdrivers(bus[1], f, n) == 1 && f == 1 && n == 3);
    release bus[1];
    #1 check("released", $countdrivers(bus[1], f) == 1 && f == 0);
    check("scalar", $countdrivers(one) == 0);

    $sreadmemb(pat, 0, 2, "1010 0011", "// comment", "@2 1x0z");
    index = 0; #1 check("pattern 0", {i1, i2, i3, i4} === 4'b1010);
    index = 1; #1 check("pattern 1", {i1, i2, i3, i4} === 4'b0011);
    index = 2; #1 check("pattern 2", {i1, i2, i3, i4} === 4'b1x0z);

    $sreadmemh(mem, 2, 4, "a1", "b2 /* two */ c3");
    check("mem 2 to 4", mem[2] === 8'ha1 && mem[3] === 8'hb2 && mem[4] === 8'hc3);
    check("mem others", mem[1] === 8'hxx && mem[5] === 8'hxx);
    $sreadmemh(mem, 7, 6, "11 22");
    check("mem downwards", mem[7] === 8'h11 && mem[6] === 8'h22);

    check("scale real", $scale(s.t) == 2500.0);
    check("scale time", $scale(s.n) == 7000.0);
    check("scale own", $scale(index) == 2.0);

    $display("%0d good %0d bad", good, bad);
    $showscopes;
    $showscopes(1);
    $scope(top.u);
    $showscopes;
    $showvars;
    $list;
    $list(top.u.f);
    d = 3'b110;
    $showvars(bus[1], d, s.t);
  end
endmodule
