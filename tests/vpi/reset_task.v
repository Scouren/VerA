//@ check: vpi
//@ run: reset_task.c
// IEEE 1364-2005 Annex C.6, C.7, C.10 with an application loaded: $reset fires cbStartOfReset and
// cbEndOfReset, vpi_control(vpiReset) gives $reset_count and $reset_value too, vpi_printf writes
// to the log, and $scope and vpiSetInteractiveScope set the same scope.
module reset_task;
  integer fd;
  reg [8*40:1] line;
  sub s();
  initial case ($reset_count)
    0: begin
      $log("reset_task.log");
      $display("run 0");
      $tell("app");
      $nolog;
      #5 $reset(1, 11);
    end
    1: begin $display("run 1, value %0d at %0t", $reset_value, $time); #7 $again(22); end
    2: begin
      $display("run 2, value %0d at %0t", $reset_value, $time);
      fd = $fopen("reset_task.log", "r");
      while ($fgets(line, fd)) $write("log: %0s", line);
      $showscopes;
      $setscope(reset_task.s);
      $showscopes;
    end
  endcase
endmodule
module sub; initial begin : inner end endmodule
