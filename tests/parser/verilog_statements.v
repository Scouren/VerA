//@ dump: ast
// IEEE 1364-2005 A.6: procedural statements and timing controls.
module stmts;
  reg [7:0] a, b, c;
  reg clk, en;
  integer i;
  event ev;
  initial begin : named
    integer local_i;
    reg [3:0] tmp;
    a = 1;
    b <= a;
    a = #5 b;
    b <= @(posedge clk) a;
    c = repeat (3) @(negedge clk) a;
    {a, b[3:0]} = 12'h123;
    #10 a = 2;
    #(1:2:3) b = 3;
    @(posedge clk or negedge en) c = 4;
    @(a, b) ;
    @* c = a;
    @(*) c = b;
    @ev c = 5;
    wait (en) a = 6;
    -> ev;
    disable named;
    assign a = b;
    deassign a;
    force b = c;
    release b;
    $display("a=%d", a, , b);
    $finish;
    do_it;
    do_it2(a, b);
    stmts.do_it;
    top.u.t(1);
  end
  always #5 clk = ~clk;
  always @(posedge clk) begin
    if (en) a <= a + 1;
    else if (!en) a <= 0;
    else ;
    case (a)
      8'd0, 8'd1: b = 1;
      8'd2: begin b = 2; end
      default: b = 0;
    endcase
    casex (a) 8'b1xxx_xxxx: c = 1; default c = 0; endcase
    casez (a) 8'b0???_????: c = 2; endcase
    for (i = 0; i < 8; i = i + 1) a[i] = b[7 - i];
    while (i > 0) i = i - 1;
    repeat (4) @(posedge clk);
    forever #1 clk = ~clk;
  end
  initial fork : par
    #1 a = 1;
    begin #2 b = 2; end
  join
  (* full_case *) (* parallel_case = 1 *) initial (* stmt_attr *) a = 0;
endmodule
