//@ check: vpi
//@ run: trireg_delays.c
//@ args: --std=1364-2005
// vpi_get_delays and the delay expressions of a trireg net that has a charge decay time and no other delay (IEEE
// 1364-2005 Annex D.1, 27.8): the decay time is the third delay, the first two are none.
`timescale 1ns/1ns
`default_decay_time 50
module top;
  trireg kept;
  trireg #(3, 4, 60) own;
  initial #1 $finish;
endmodule
