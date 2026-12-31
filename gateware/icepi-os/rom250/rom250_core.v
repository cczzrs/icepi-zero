// rom-250：ASCII 与拼音查表（模型 rom-x8r16.jkm.json），各部分在 rom250.v。这里只负责连线，不含倍频器和引脚。
// 请求、检查、查表、写队列用 clk_fast，读队列和输出用 clk。按钮、状态和串行输出都交给监控板 rommon.v。
module rom250_core #(
    parameter RATIO = 4,                       // clk_fast 是 clk 的几倍，暂停的周期数同乘
    parameter [31:0] SEC = 32'd50000000,       // 1 秒有几个 clk 周期（测试时改小）
    parameter BP = 1                           // 0 只用于测试缓冲区溢出
) (
    input  wire clk, input wire clk_fast, input wire locked, // locked：clk_fast 已稳定
    input  wire rst,                           // 重新开始，clk 域，至少保持 32 个周期
    input  wire stop,                          // 不再发请求，已发的照常发完
    input  wire hold,                          // 不开始下一帧，clk 域
    input  wire btn_mode_n, input wire btn_speed_n, // 按下一次换一档，低有效
    output wire req_v, output wire [9:0] req_i, // 发出的请求和入口编号，clk_fast 域
    output wire [1:0] mode, output wire [1:0] speed, // clk_fast 域
    output wire sdo, output wire frame,        // 串行输出，clk 域，每周期一位
    output wire err, output wire cause,        // 报错和原因（0 溢出，1 多根线）
    output wire [10:0] level,                  // 缓冲区已用项数，clk 域
    output wire full_wait                      // 缓冲区快满，前置调用在等，clk_fast 域
);
    localparam N = 595, NV = 30;
    wire [N-1:0]  lines;
    wire [NV-1:0] q, rdata;
    wire          rst_in, rst_out, v, multi, ok, full, afull, empty, pop, fend, fdone;

    reg [1:0] stop_s = 2'b11, rst_s = 2'b11;   // 同步到 clk_fast
    always @(posedge clk_fast) begin stop_s <= {stop_s[0], stop}; rst_s <= {rst_s[0], rst}; end

    // 按钮来自监控板，没有抖动，消抖只留最短的 16 个周期
    rom250_front_call #(.N(N), .W(10), .DEB(4), .P1(SEC * RATIO), .P5(SEC * RATIO * 5), .P10(SEC * RATIO * 10), .NSPD(4), .LEDSPD(1), .BP(BP)) u_front (
        .clk(clk_fast), .rst_i(rst_in), .btn_mode_n(btn_mode_n), .btn_speed_n(btn_speed_n), .afull(afull | stop_s[1]), .fdone(fdone),
        .lines(lines), .led(), .mode(mode), .speed(speed), .hi(), .lo(), .req_v(req_v), .req_i(req_i));
    rom250_input_trigger #(.N(N)) u_input (.clk(clk_fast), .lines(lines), .v(v), .multi(multi));
    rom250_rom_src u_src (.clk(clk_fast), .lines(lines), .q(q));
    rom250_sched u_sched (.clk_in(clk_fast), .clk(clk), .locked(locked & ~rst_s[1]), .rst(rst), .v(v), .multi(multi), .full_w(full), .pop(fend),
        .rst_in(rst_in), .rst_out(rst_out), .ok(ok), .err_r(err), .cause_r(cause), .fdone(fdone));
    rom250_jiang_pinyin_fifo #(.AW(10), .DW(NV)) u_fifo (.wclk(clk_fast), .wrst_i(rst_in), .we(ok), .wdata(q), .full(full), .afull(afull),
        .rclk(clk), .rrst(rst_out), .re(pop), .rdata(rdata), .empty(empty), .level(level));
    assign full_wait = afull;
    rom250_out_ext u_out (.clk(clk), .rst(rst_out), .hold(hold), .empty(empty), .rdata(rdata), .pop(pop), .fend(fend),
        .err(err), .cause(cause), .sdo(sdo), .frame(frame));
endmodule
