// 监控板写内存：把文字按顺序写进 SDRAM 里 2^LG 字节的环形区，系统从里面取走。
// start 时从头开始；只收完整的字符串，总数不超过 limit；到量或 stop 以后把最后不满 4 字节的补 0 写完，fin 变 1。
// got 是已经写进内存的字节数，rd 是系统取走的字节数。快要追上没取走的内容时 hold，请上游先别送，不丢字。
module rommon_ring #(parameter [31:0] BASE = 0, parameter LG = 23) (
    input  wire clk, input wire start, input wire stop, input wire [31:0] limit, input wire [31:0] rd,
    input  wire sv, input wire sfirst, input wire slast, input wire [2:0] slen, input wire [7:0] sd,
    output reg  hold = 0, output reg act = 0, output reg fin = 0, output reg [31:0] got = 0, output wire one_byte,
    output reg  stb = 0, output reg [29:0] adr = 0, output reg [31:0] dat = 0, input wire ack   // 总线，写整字
);
    reg         ending = 0, take_r = 0;
    reg  [31:0] wr = 0, room = 0;              // 已收下的字节数，离 limit 还差多少
    wire        fits = act & ~ending & ((|room[31:3]) | (room[2:0] >= slen));
    wire        take = sv & (sfirst ? fits : take_r);
    assign one_byte = take;

    reg  [31:0] part = 0;
    reg  [1:0]  pn = 0;
    reg         put = 0;
    reg  [31:0] word = 0;
    reg         tail = 0;                      // 最后一个字已送出
    reg  [31:0] mem [0:15];
    reg  [3:0]  wp = 0, rp = 0;
    reg  [4:0]  n = 0;
    reg  [LG-3:0] wa = 0;
    wire        go   = start & ~act;
    wire        load = (n != 0) & ~stb;
    wire        flush = ending & ~sv & ~tail & ~put;
    always @(posedge clk) begin
        put <= 0;
        if (go) begin
            act <= 1; fin <= 0; ending <= 0; wr <= 0; room <= limit; got <= 0; pn <= 0; part <= 0; tail <= 0; wa <= 0; take_r <= 0;
        end else if (act) begin
            if (sv) take_r <= take & ~slast;
            if (stop | (sv & sfirst & ~fits) | (room == 0)) ending <= 1;
            if (take) begin
                wr <= wr + 32'd1; room <= room - 32'd1; pn <= pn + 2'd1;
                part[8*pn +: 8] <= sd;
                if (pn == 2'd3) begin put <= 1; word <= {sd, part[23:0]}; part <= 0; end
            end else if (flush & ~take_r) begin
                tail <= 1;
                if (pn != 0) begin put <= 1; word <= part; end
            end
            if (tail & ~put & (n == 0) & ~stb) begin act <= 0; fin <= 1; got <= wr; end
            else if (stb & ack & ~tail) got <= got + 32'd4;
        end
        // 16 个字的小队列，再到总线
        if (put) begin mem[wp] <= word; wp <= wp + 4'd1; end
        if (load) begin adr <= BASE[31:2] + wa; dat <= mem[rp]; rp <= rp + 4'd1; stb <= 1; end
        if (stb & ack) begin stb <= 0; wa <= wa + 1'b1; end
        n <= n + put - load;
        hold <= act & ~ending & ((n >= 5'd8) | (wr - rd >= (32'd1 << LG) - 32'd64));
    end
endmodule
