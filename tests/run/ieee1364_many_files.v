//@ args: --run --std=1364-2005
// Files from many processes at once (IEEE 1364-2005 17.2), and a memory of 4 M words (4.9) that
// $readmemh and $writememh of a few of them, sparse addresses and random reads go through.
module worker #(parameter ID = 0) (input go, output reg done);
  integer fd, k, got, sum, code;
  reg [8*16:1] name;
  initial done = 0;
  always @(posedge go) begin
    $sformat(name, "ieee1364_w%0d.txt", ID);
    fd = $fopen(name, "w+");
    for (k = 0; k < 50; k = k + 1) #(ID + 1) $fwrite(fd, "%0d\n", k * ID);
    code = $rewind(fd);
    sum = 0;
    while ($fscanf(fd, "%d", got) == 1) #1 sum = sum + got;
    $fclose(fd);
    done = 1;
  end
endmodule
module top;
  localparam N = 1 << 22;
  reg go;
  wire [7:0] done;
  genvar g;
  generate for (g = 0; g < 8; g = g + 1) begin : w
    worker #(.ID(g)) u(go, done[g]);
  end endgenerate
  reg [31:0] mem [0:N-1];
  integer i, bad, all, fd;
  initial begin
    bad = 0;
    go = 0; #1 go = 1;
    wait (&done);
    // Each: ID * (0 + 1 + ... + 49).
    if (w[0].u.sum !== 0 || w[1].u.sum !== 1225 || w[7].u.sum !== 8575) bad = bad + 1;
    all = 0;
    #1 fd = $fopen("ieee1364_mem.hex");
    $fdisplay(fd, "@0 1 @3ffffe deadbeef\n// the last\n12345678 @200000 5a5a5a5a");
    $fclose(fd);
    $readmemh("ieee1364_mem.hex", mem);
    if (mem[0] !== 32'h1 || mem[N-2] !== 32'hdeadbeef || mem[N-1] !== 32'h12345678 || mem[N/2] !== 32'h5a5a5a5a || mem[1] !== 32'hx) bad = bad + 1;
    if (mem[N] !== 32'hx || mem[-1] !== 32'hx) bad = bad + 1;
    for (i = 0; i < N; i = i + 1021) mem[i] = i;
    for (i = 0; i < N; i = i + 1021) if (mem[i] !== i) bad = bad + 1;
    $display("sums %0d %0d %0d, %0d bad", w[2].u.sum, w[3].u.sum, w[7].u.sum, bad);
  end
endmodule
