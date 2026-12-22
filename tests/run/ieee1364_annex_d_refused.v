//@ check: ui
//@ args: --run --std=1364-2005
//@ exit: 1
// IEEE 1364-2005 Annex D: what the directives may not be given.
`delay_mode_unit
`default_decay_time //~ ERROR VA1100
`default_decay_time 1.5
`default_decay_time soon //~ ERROR VA1100
`default_decay_time -3 //~ ERROR VA1100
`default_trireg_strength 250
`default_trireg_strength 251 //~ ERROR VA1100
`default_trireg_strength 1.5 //~ ERROR VA1100
module top;
`delay_mode_zero //~ ERROR VA1100
endmodule
