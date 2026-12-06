# recorded by vera c8a21a5d --emit-rtlil
autoidx 1
module \top
  wire width 4 output 1 \w_o
  wire width 16 output 2 \u_o
  wire width 7 output 3 \s_o
  wire width 8 output 4 \asc_o
  wire width 8 output 5 \desc_o
  wire width 64 output 6 \big_o
  wire width 4 \w
  wire width 16 \u
  wire width 7 offset 1 \s
  wire width 8 offset -2 upto \asc
  wire width 8 offset -3 \desc
  connect \w 4'1010
  connect \u 16'1011111011101111
  connect \s 7'1010101
  connect \asc 8'10000001
  connect \desc 8'00011000
  connect \w_o \w
  connect \u_o \u
  connect \s_o \s
  connect \asc_o \asc
  connect \desc_o \desc
  connect \big_o 64'0000000000000000000000000000000100000000000000000000000000000100
end
