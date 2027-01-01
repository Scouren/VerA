//@ args: --run --std=1364-2005
// IEEE 1364-2005 Annex C.8: a state is saved, the run goes on, and is started again from that state: all it does from there is the same once
// more. (A file tells the two apart: nothing in the design can.)
module top;
  reg clk = 0, seen;
  reg [7:0] count = 0, late;
  reg [3:0] memory[0:3];
  wire [7:0] #3 slow = count;
  integer seed = 7, log, added, mark, n;
  reg [8*40:1] line;
  always #5 clk = ~clk;
  always @(posedge clk) begin
    count <= count + 1;
    memory[count % 4] = $random(seed);
    late <= #12 count;
  end
  initial $monitor("%0t count %0d slow %0d late %0d memory %h", $time, count, slow, late, memory[1]);
  always @(count) begin
    $fdisplay(log, "count %0d random %0d", count, $random % 100);
    $fdisplay(added, "added %0d", count);
  end
  initial begin
    added = $fopen("ieee1364_save_a.txt");  // what an append finds there
    $fdisplay(added, "before the run");
    $fclose(added);
    added = $fopen("ieee1364_save_a.txt", "a");
    log = $fopen("ieee1364_save_w.txt", "w");
    force top.seen = 1;
    #27 $save("ieee1364_save.state");
    $display("%0t behind the $save", $time);
    release top.seen;
    #6 $incsave("ieee1364_save.more");
    $display("%0t behind the $incsave", $time);
    mark = $fopen("ieee1364_save_1.mark", "r");
    n = mark ? $fgets(line, mark) : 0;
    if (n == 0) begin
      mark = $fopen("ieee1364_save_1.mark", "w");
      $fdisplay(mark, "has been here");
      $fclose(mark);
      #12 $display("%0t again from the $save", $time);
      $restart("ieee1364_save.state");
      $display("BAD: behind the $restart");
    end
    mark = $fopen("ieee1364_save_2.mark", "r");
    n = mark ? $fgets(line, mark) : 0;
    if (n == 0) begin
      mark = $fopen("ieee1364_save_2.mark", "w");
      $fdisplay(mark, "has been here");
      $fclose(mark);
      #12 $display("%0t again from the $incsave", $time);
      $restart("ieee1364_save.more");
    end
    #20 $fclose(log);
    $fclose(added);
    log = $fopen("ieee1364_save_w.txt", "r");
    while ($fgets(line, log)) $write("w: %0s", line);
    added = $fopen("ieee1364_save_a.txt", "r");
    while ($fgets(line, added)) $write("a: %0s", line);
    mark = $fopen("ieee1364_save_1.mark", "w");  // (for the next run)
    mark = $fopen("ieee1364_save_2.mark", "w");
    $finish(0);
  end
endmodule
