// --emit-zig: a pass switch cannot be part of a contract device.
//! inherited IEEE 1364-2005 7.6
//! reject E1103
module t(inout a, inout b);
  tran sw(a, b);
endmodule
