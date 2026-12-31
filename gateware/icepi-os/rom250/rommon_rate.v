// 监控板的一路统计：总数，和上一秒的数。
module rommon_rate #(parameter W = 1) (
    input  wire clk, input wire clr, input wire tick, // tick：每秒一拍
    input  wire [W-1:0] add,
    output reg  [47:0] total = 0, output reg [31:0] rate = 0
);
    reg [31:0] acc = 0;
    always @(posedge clk)
        if (clr) begin total <= 0; acc <= 0; rate <= 0; end
        else begin
            total <= total + add;
            acc   <= tick ? 32'd0 : acc + add;
            if (tick) rate <= acc + add;
        end
endmodule
