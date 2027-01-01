//@ args: --emit=rtlil
// cosim: clean
// if, case, casez, casex: priority, items that share a statement, full cases without a
// default, and what the attributes full_case and parallel_case promise.
module branches(input [2:0] s, input [7:0] a, b, output reg [7:0] y, z, x, full, prio, given, output reg [1:0] hot);
  always @* begin
    if (s[0]) y = a; else if (s[1]) y = b; else y = 8'h55;
    case (s)
      3'd0, 3'd7: z = a;
      3'd1: z = b;
      3'd0: z = 8'hff;               // never: an earlier item has it
      default: z = a ^ b;
    endcase
    casez (s)                        // overlapping items: the first one wins
      3'b1??: x = a;
      3'b?1?: x = b;
      default: x = 0;
    endcase
    casex (s)
      3'b0x0: hot = 1;
      3'b0x1: hot = 2;
      3'b1xx: hot = 3;
    endcase
    case (s[1:0])                    // every value has an item: no latch
      0: full = a; 1: full = b; 2: full = ~a; 3: full = ~b;
    endcase
    case (1'b1)                      // variable items: priority
      s[0]: prio = a;
      s[1]: prio = b;
      default: prio = 1;
    endcase
    (* full_case, parallel_case *) case (s)   // no latch, no default: other values do not matter
      3'd0: given = a;
      3'd1: given = b;
      3'd2, 3'd3, 3'd4, 3'd5, 3'd6, 3'd7: given = 0;
    endcase
  end
endmodule
