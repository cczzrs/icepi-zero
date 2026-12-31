// 监控板的引脚输出：两线，时钟和数据。有字节才有时钟，时钟快慢随 FIFO 里等着的字节数换档，没有字节就停在低电平。
// 数据在时钟上升沿换，接收方在下降沿取；每字节高位在前。时钟是 clk ÷ 2^档，每个字节开头换一次档：
//   档 0—7 = 50、25、12.5、6.25、3.13、1.56、0.78、0.39 MHz（clk 是 50 MHz 时），限制在 fast 到 slow 之间。
// 打开后先静止 QUIET 个周期，让接收方重新对齐，再从一个完整的字符串开始；关上后把已收下的发完。
module rommon_pins #(parameter QUIET = 6000000) (
    input  wire clk, input wire en, input wire [2:0] fast, input wire [2:0] slow,
    input  wire sv, input wire sfirst, input wire [7:0] sd, // 文字，一个字符串的字节连着来
    output reg  hold = 0,                      // 快满了，请上游先别送新的字符串
    output reg  c0 = 0, output reg c1 = 0, output reg d = 0, // 时钟的前半拍、后半拍和数据，接引脚上的双沿输出
    output reg  [2:0] gear = 0, output reg [6:0] level = 0, output wire ready,
    output reg  one_bit = 0, output reg one_byte = 0  // 每发一位、一字节各一拍，用来统计
);
    reg        ok = 0, take_r = 0;
    reg [22:0] q = 0;
    reg        act = 0;
    assign ready = ok;
    wire take = sv & (sfirst ? ok : take_r);
    always @(posedge clk) begin
        if (sv) take_r <= take;
        if (~en) begin ok <= 0; q <= 0; end
        else if (~ok) begin
            if (act | (level != 0)) q <= 0; else q <= q + 23'd1;
            if (q == QUIET - 1) ok <= 1;
        end
    end

    // 64 字节。按住以后最多还来两个半字符串（15 字节），所以留 20
    reg  [7:0] mem [0:63];
    reg  [5:0] wp = 0, rp = 0;
    wire       pop;
    wire [7:0] head = mem[rp];
    always @(posedge clk) begin
        if (take) begin mem[wp] <= sd; wp <= wp + 6'd1; end
        if (pop) rp <= rp + 6'd1;
        level <= level + take - pop;
        hold  <= (level >= 7'd44);
    end

    // 按等着的字节数选档，再限制到设定的范围
    wire [2:0] raw = |level[6:5] ? 3'd0 : level[4] ? 3'd1 : level[3] ? 3'd2 : (level >= 6) ? 3'd3 : (level >= 4) ? 3'd4
                     : (level == 3) ? 3'd5 : (level == 2) ? 3'd6 : 3'd7;
    wire [2:0] lim = (raw > slow) ? slow : raw;
    wire [2:0] sel = (lim < fast) ? fast : lim;

    reg  [7:0] sh = 0;
    reg  [2:0] bn = 0;
    reg  [6:0] cnt = 0;
    wire [6:0] top  = (7'd1 << gear) - 7'd1;   // 一位占 top + 1 拍
    wire       last = (cnt == top);
    assign pop = (level != 0) & (~act | (last & (bn == 3'd7)));
    always @(posedge clk) begin
        one_bit <= act & last; one_byte <= pop;
        if (pop) begin act <= 1; sh <= head; gear <= sel; bn <= 0; cnt <= 0; end
        else if (act) begin
            cnt <= last ? 7'd0 : cnt + 7'd1;
            if (last) begin sh <= {sh[6:0], 1'b0}; bn <= bn + 3'd1; if (bn == 3'd7) act <= 0; end
        end
        // 前一半高、后一半低；一位只占一拍时，靠双沿输出分成两半
        c0 <= act & ((gear == 0) | (cnt <= (top >> 1)));
        c1 <= act & (gear != 0) & (cnt <= (top >> 1));
        d  <= act & sh[7];
    end
endmodule
