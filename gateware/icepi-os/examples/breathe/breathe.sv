// 5 个灯一起渐亮渐暗，约 2.7 秒一个来回
module top #(
	parameter N = 26
) (
	input  wire       clk,
	output wire [4:0] led
);
	logic [N:0] t = 0;
	always_ff @(posedge clk) t <= t + 1'b1;

	// 三角波，平方后亮度变化看起来更均匀
	wire [7:0]  level = t[N] ? ~t[N-1 -: 8] : t[N-1 -: 8];
	wire [15:0] duty  = level * level;

	// 约 763 Hz 的 PWM
	assign led = {5{t[15:0] < duty}};
endmodule
