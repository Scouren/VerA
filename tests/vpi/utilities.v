//@ check: vpi
//@ run: utilities.c
//@ args: +mode=fast
// Files, printing and run control (IEEE 1364-2005 27.5, 27.17, 27.22-27.28; Verilog-AMS
// 12.24: mcd 1 is stdout, 2 stderr, 4 the log file), vpi_get_vlog_info, user data.
`timescale 1ns/1ns
module utilities;
  integer hm, hf;
  initial begin
    hm = $fopen("hdl.log");
    hf = $fopen("fd.log", "w");
    $display("hdl line");
    #100 $display("not reached: vpi_control(vpiFinish) at 5");
  end
endmodule
