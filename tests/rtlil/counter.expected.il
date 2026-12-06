# recorded by vera c8a21a5d --emit-rtlil
autoidx 1
module \counter
  wire width 1 input 1 \clk
  wire width 1 input 2 \rst_n
  wire width 1 input 3 \load
  wire width 4 input 4 \d
  wire width 4 output 5 \q
  wire width 1 output 6 \tc
  wire width 1 $vera$w1
  wire width 4 $0\q
  wire width 1 $vera$w3
  wire width 4 $vera$w5
  cell $reduce_and $vera$c2
    parameter \A_SIGNED 0
    parameter \A_WIDTH 4
    parameter \Y_WIDTH 1
    connect \A \q
    connect \Y $vera$w1
  end
  connect \tc $vera$w1
  cell $logic_not $vera$c4
    parameter \A_SIGNED 0
    parameter \A_WIDTH 1
    parameter \Y_WIDTH 1
    connect \A \rst_n
    connect \Y $vera$w3
  end
  cell $add $vera$c6
    parameter \A_SIGNED 0
    parameter \A_WIDTH 4
    parameter \B_SIGNED 0
    parameter \B_WIDTH 4
    parameter \Y_WIDTH 4
    connect \A \q
    connect \B 4'0001
    connect \Y $vera$w5
  end
  process $proc$0
    assign $0\q \q
    switch $vera$w3
      case 1'1
        assign $0\q { 1'0 1'0 1'0 1'0 }
      case
        switch \load
          case 1'1
            assign $0\q \d
          case
            assign $0\q $vera$w5
        end
    end
    sync posedge \clk
      update \q $0\q
    sync negedge \rst_n
      update \q $0\q
  end
end
module \top
  wire width 1 input 1 \clk
  wire width 1 input 2 \rst_n
  wire width 1 input 3 \load
  wire width 4 input 4 \d
  wire width 4 output 5 \q
  wire width 1 output 6 \tc
  wire width 2 output 7 \sel
  wire width 4 output 8 \n
  wire width 2 \s
  wire width 1 $vera$w7
  wire width 1 $vera$w9
  wire width 1 $vera$w11
  wire width 1 $vera$w13
  wire width 1 $vera$w15
  wire width 2 $1\s
  connect \sel \s
  cell $reduce_and $vera$c8
    parameter \A_SIGNED 0
    parameter \A_WIDTH 2
    parameter \Y_WIDTH 1
    connect \A { \q [0] \q [1] }
    connect \Y $vera$w7
  end
  connect \n [0] $vera$w7
  cell $reduce_and $vera$c10
    parameter \A_SIGNED 0
    parameter \A_WIDTH 3
    parameter \Y_WIDTH 1
    connect \A { \q [2] \q [3] \tc }
    connect \Y $vera$w9
  end
  cell $not $vera$c12
    parameter \A_SIGNED 0
    parameter \A_WIDTH 1
    parameter \Y_WIDTH 1
    connect \A $vera$w9
    connect \Y $vera$w11
  end
  connect \n [1] $vera$w11
  cell $not $vera$c14
    parameter \A_SIGNED 0
    parameter \A_WIDTH 1
    parameter \Y_WIDTH 1
    connect \A \n [0]
    connect \Y $vera$w13
  end
  connect \n [2] $vera$w13
  cell $tribuf $vera$c16
    parameter \WIDTH 1
    connect \A \n [1]
    connect \EN \load
    connect \Y $vera$w15
  end
  connect \n [3] $vera$w15
  cell \counter \u
    connect \clk \clk
    connect \rst_n \rst_n
    connect \load \load
    connect \d \d
    connect \q \q
    connect \tc \tc
  end
  process $proc$1
    assign $1\s \s
    switch \q [1:0]
      case 2'00
        assign $1\s 2'11
      case 2'01
        assign $1\s 2'10
      case
        assign $1\s \q [3:2]
    end
    sync always
      update \s $1\s
  end
end
