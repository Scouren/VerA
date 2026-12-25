// SPI master (mode 0) and a slave clocked by SCK, with the chip select as asynchronous reset
module spi_master #(parameter W = 16, DIV = 2) (input clk, input rst_n, input start, input [W-1:0] din, output reg [W-1:0] dout, output reg busy, output reg done, output reg sck, output reg cs_n, output mosi, input miso);
  reg [W-1:0] sh; reg [4:0] n; reg [3:0] c;
  assign mosi = sh[W-1];
  always @(posedge clk or negedge rst_n)
    if (!rst_n) begin sh <= 0; n <= 0; c <= 0; busy <= 0; done <= 0; sck <= 0; cs_n <= 1; dout <= 0; end
    else begin
      done <= 0;
      if (!busy) begin if (start) begin busy <= 1; cs_n <= 0; sh <= din; n <= 0; c <= 0; end end
      else if (c == DIV-1) begin
        c <= 0;
        if (n == W && !sck) begin busy <= 0; cs_n <= 1; done <= 1; end
        else begin sck <= ~sck; if (!sck) dout <= {dout[W-2:0], miso}; else begin sh <= sh << 1; n <= n + 1; end if (sck && n == W-1) n <= W; end
      end else c <= c + 1;
    end
endmodule
module spi_slave #(parameter W = 16) (input sck, input cs_n, input mosi, output miso, input [W-1:0] tx, output reg [W-1:0] rx);
  reg [W-1:0] sh; reg [4:0] n; reg mo;
  always @(posedge sck or posedge cs_n) if (cs_n) n <= 0; else n <= n + 1;
  always @(posedge sck) begin sh <= {sh[W-2:0], mosi}; if (n == W-1) rx <= {sh[W-2:0], mosi}; end
  always @(negedge sck or posedge cs_n) if (cs_n) mo <= 0; else mo <= tx[W-1-n[3:0]];
  assign miso = cs_n ? 1'bz : mo;
endmodule
module bench(input clk, input rst, input [31:0] sel, output [31:0] q);
  reg [15:0] w; reg [31:0] sum; wire [15:0] got, srx; wire busy, done, sck, cs_n, mosi, miso; wire rst_n = !rst;
  spi_master m (.clk(clk), .rst_n(rst_n), .start(!busy), .din(w), .dout(got), .busy(busy), .done(done), .sck(sck), .cs_n(cs_n), .mosi(mosi), .miso(miso));
  spi_slave s (.sck(sck), .cs_n(cs_n), .mosi(mosi), .miso(miso), .tx(w ^ 16'h55aa), .rx(srx));
  always @(posedge clk or negedge rst_n) if (!rst_n) begin w <= 16'hbeef; sum <= 0; end else if (done) begin w <= {w[14:0], w[15]^w[13]^w[12]^w[10]}; sum <= {sum[30:0], sum[31]} ^ {srx, got}; end
  assign q = sum;
endmodule
