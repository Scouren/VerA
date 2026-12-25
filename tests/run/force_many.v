//@ args: --run --std=1364-2005 -w
// force, release, assign and deassign many times over and on parts of a net (IEEE 1364-2005 9.3):
// a hold that has ended leaves nothing behind, and among those that last the newest wins.
`define T(n, e, w) if ((e) !== (w)) $display("BAD %0s got %b want %b", n, e, w); else good = good + 1;
module t;
  integer i, good;
  reg [7:0] r, x, y;
  wire [7:0] w;
  assign w = 8'h11;
  initial begin
    good = 0; r = 0; x = 0; y = 8'hf0;
    // Every round ends what it starts; what they read never changes.
    for (i = 0; i < 20000; i = i + 1) begin
      force r = x + i[7:0]; force w = y ^ i[7:0];
      #1 if (r !== i[7:0] || w !== (8'hf0 ^ i[7:0])) $display("BAD round %0d %h %h", i, r, w);
      release r; release w;
    end
    `T("kept", r, 8'h1f) `T("drivers", w, 8'h11)
    r = 1; `T("written", r, 8'h01)
    // The expressions still follow what they read, once each, in slots used before.
    force r = x; force w = {x[3:0], y[3:0]};
    #1 x = 8'ha5; y = 8'h0c; #1 `T("follows", r, 8'ha5) `T("part", w, 8'h5c)
    release r; release w;
    x = 8'h33; #1 `T("ended", r, 8'ha5) `T("ended net", w, 8'h11)
    // A released select leaves the bits beside it forced, under a newer force on some of them.
    force w = 8'h00; force w[5:4] = 2'b11; `T("newer", w, 8'b0011_0000)
    release w[2]; `T("newer stays", w, 8'b0011_0000)
    release w[0]; `T("bit 0", w, 8'b0011_0001)
    release w[5:4]; `T("both end", w, 8'b0001_0001)
    release w; `T("all", w, 8'h11)
    force w = x; release w[4]; x = 8'hff; #1 `T("rest follows", w, 8'hff) x = 0; #1 `T("rest", w, 8'h10)
    // Released in the time step of the change: the bits left still follow it.
    x = 8'hee; release w[1]; #1 `T("same step", w, 8'hfc) release w;
    // assign under force: the assign takes over; a new one replaces the old one.
    assign r = y; force r = 8'h77; `T("force", r, 8'h77) y = 8'h01; #1 `T("force holds", r, 8'h77)
    release r; `T("assign", r, 8'h01) assign r = 8'h55; y = 8'h02; #1 `T("replaced", r, 8'h55)
    deassign r; r = 3; `T("deassigned", r, 8'h03)
    $display("%0d good", good);
  end
endmodule
