//@ args: --run --std=1364-2005
// IEEE 1364-2005 Annex C.6: the log file holds what the standard output shows while $log is on.
module top;
  integer fd, n;
  reg [8*40:1] line;
  initial begin
    $display("before");
    $log("ieee1364_a.log");
    $display("one");
    $nolog;
    $display("off");
    $log;
    $write("two\n");
    $log("ieee1364_b.log");
    $display("three");
    #1 $nolog;
    $fflush;
    fd = $fopen("ieee1364_a.log", "r");
    while ($fgets(line, fd)) $write("a: %0s", line);
    $fclose(fd);
    fd = $fopen("ieee1364_b.log", "r");
    while ($fgets(line, fd)) $write("b: %0s", line);
  end
endmodule
