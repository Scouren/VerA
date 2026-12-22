//@ check: ui
//@ args: --run --std=1364-2005
//@ exit: 1
// IEEE 1364-2005 Annex C: what the tasks and functions may not be given.
module top;
  wire [3:0] v, y;
  wire a, b;
  reg r;
  reg [1:0] m [0:3];
  event e;
  integer i;
  assign {a, b} = $getpattern(m[0]);
  assign y = $getpattern(m[0]);               //~ ERROR VA0806
  assign {a, y} = $getpattern(m[0]);          //~ ERROR VA0806
  assign {a, b} = $getpattern(r);             //~ ERROR VA0806
  initial begin
    i = $countdrivers(v);                     //~ ERROR VA0806
    i = $countdrivers(r);                     //~ ERROR VA0806
    i = $countdrivers(v[0], a);               //~ ERROR VA0806
    r = $getpattern(m[0]);                    //~ ERROR VA0806
    $scope;                                   //~ ERROR VA0806
    $scope(r);                                //~ ERROR VA0806
    $list(m);                                 //~ ERROR VA0806
    $showvars(top);                           //~ ERROR VA0806
    $sreadmemb(r, 0, 1, "1");                 //~ ERROR VA0806
    $sreadmemb(m, 0, , "1");                  //~ ERROR VA0806
    $sreadmemh(m, 0, 1);                      //~ ERROR VA0806
    $reset(1, 2, 3, 4);                       //~ ERROR VA0806
    $key;                                     //~ WARN VA0815
    $input("commands");                       //~ WARN VA0815
    $save("state");                           //~ WARN VA0815
    $incsave("state");                        //~ WARN VA0815
    $restart("state");                        //~ WARN VA0815
  end
endmodule
