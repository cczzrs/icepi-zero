// 1、3、5 号灯和 2、4 号灯交替亮，约 0.67 秒换一次
module top #(
	parameter N = 25
) (
	input  wire       clk,
	output wire [4:0] led
);
	logic [N:0] t = 0;
	always_ff @(posedge clk) t <= t + 1'b1;

	assign led = t[N] ? 5'b01010 : 5'b10101;
endmodule
