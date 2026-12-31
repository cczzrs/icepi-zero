`timescale 1ns/1ps
// 监控板的仿真：rom250_core＋rommon，像系统一样只读寄存器。FAULT 在两者之间的线上制造故障，监控板必须查出来。
//   1 翻转第 300 帧的一位  2 丢掉第 300 帧  3 多出一帧（在第 300 帧之后）  4 第 300 帧少一位  5 第 300 帧的 done 是 0
module tb_rommon;
    parameter BP = 1;
    integer MODE = 0, SPD = 0, FAULT = 0, RUN = 20000, STOP = 0;   // 其余都在运行时用 +名字=值 设置
    // 引脚：PINS = 1 打开，档位 FAST—SLOW。内存：LIMIT 不为 0 时录这么多，系统每 TAKE 个周期取走一次（最多 512 字节）；
    // CUT 不为 0 时在第 CUT 个周期按停；AGAIN = 1 时录到一半重新开始
    integer PINS = 0, FAST = 0, SLOW = 3, LIMIT = 0, TAKE = 200, CUT = 0, AGAIN = 0;
    localparam LG = 10;                        // 环形区 1 KB
    localparam SEC = 5000, MS = 500;           // 1 秒缩为 5000 个周期
    reg clk = 0, fast = 0, locked = 0;
    always #10 clk = ~clk;
    initial #3 forever #2.5 fast = ~fast;      // 200 MHz，与 clk 不对齐
    initial #500 locked = 1;

    wire rst, stop, bm, bs, req_v, sdo0, frame0, err, cause;
    wire [9:0] req_i; wire [1:0] mode, speed; wire [10:0] level; wire hold, full_wait;
    rom250_core #(.RATIO(4), .SEC(SEC), .BP(BP)) core (.clk(clk), .clk_fast(fast), .locked(locked), .rst(rst), .stop(stop), .hold(hold), .btn_mode_n(bm), .btn_speed_n(bs),
        .req_v(req_v), .req_i(req_i), .mode(mode), .speed(speed), .sdo(sdo0), .frame(frame0), .err(err), .cause(cause), .level(level), .full_wait(full_wait));

    // 故障
    integer fn = 0, bit_n = 0, g = 0;
    reg f_d = 0;
    always @(posedge clk) begin
        f_d <= frame0; bit_n <= frame0 ? bit_n + 1 : 0;
        if (rst) begin fn <= 0; g <= 0; end
        else if (f_d & ~frame0) begin fn <= fn + 1; g <= 0; end else g <= g + 1;
    end
    wire hit = (fn == 300);
    reg  extra = 0;                            // 暂停档位下帧间很长，在里面插一帧“a”
    always @(posedge clk) extra <= (FAULT == 3) & (fn == 3) & (g >= 100) & (g < 109);
    wire [8:0] ea = {8'h61, 1'b1};
    wire sdo   = extra ? ea[108 + 1 - g] : (FAULT == 1 && hit && bit_n == 3) ? ~sdo0 : (FAULT == 5 && hit && frame0) ? 1'b0 : sdo0;
    wire frame = extra | (frame0 & ~(FAULT == 2 && hit) & ~(FAULT == 4 && hit && bit_n == 0));

    reg [5:0] addr = 0; wire [31:0] data; reg snap = 0, we = 0; reg [31:0] wdata = 0;
    wire bus_stb; wire [29:0] bus_adr; wire [31:0] bus_dat; reg bus_ack = 0;
    wire c0, c1, pd;
    rommon #(.SEC(SEC), .MS(MS), .QUIET(300), .RING(32'h41700000), .LG(LG)) mon (.clk(clk), .clk_fast(fast), .locked(locked), .addr(addr), .data(data), .snap(snap),
        .we(we), .wdata(wdata), .bus_stb(bus_stb), .bus_adr(bus_adr), .bus_dat(bus_dat), .bus_ack(bus_ack), .pin_c0(c0), .pin_c1(c1), .pin_d(pd),
        .rom_rst(rst), .rom_stop(stop), .rom_hold(hold), .rom_btn_mode_n(bm), .rom_btn_speed_n(bs), .req_v(req_v), .req_i(req_i), .mode(mode), .speed(speed),
        .sdo(sdo), .frame(frame), .err(err), .cause(cause), .level(level), .full_wait(full_wait));

    // 内存：应答延迟随机，偶尔很长（刷屏时总线会被占住）
    reg [31:0] mem [0:(1<<(LG-2))-1];
    integer wait_n = 0;
    always @(posedge clk) begin
        bus_ack <= 0;
        if (bus_stb & ~bus_ack) begin
            if (wait_n == 0) begin
                bus_ack <= 1; mem[bus_adr[LG-3:0]] <= bus_dat; wait_n <= ($random & 63) == 0 ? 60 : $random & 7;
                if (bus_adr[29:LG-2] != 32'h41700000 >> LG) $display("BADADR %h", bus_adr);
            end else wait_n <= wait_n - 1;
        end
    end

    // 引脚单元的双沿输出，和在下降沿取数据的接收方。CLK 打印每次高、低电平的长度（纳秒）
    reg pc = 0, c1r = 0, pq = 0;
    always @(posedge clk) begin pc <= c0; c1r <= c1; pq <= pd; end
    always @(negedge clk) pc <= c1r;
    integer pb = 0; reg [7:0] ps = 0; realtime up = 0, down = 0, moved = 0;
    always @(pq) moved = $realtime;
    always @(posedge pc) if ($time > 100) begin if (down != 0 && $realtime - down < 9.9) $display("SHORT"); up = $realtime; end
    always @(negedge pc) if ($time > 100) begin
        if ($realtime - up < 9.9 || $realtime - moved < 9.9) $display("SHORT");       // 时钟太窄，或数据还没稳
        down = $realtime; ps = {ps[6:0], pq}; pb = pb + 1;
        if (pb == 8) begin $display("PIN %h", ps); pb = 0; end
    end

    // 系统：从内存取走
    integer rp = 0, t = 0, m;
    task put(input [5:0] a, input [31:0] v); begin @(negedge clk) addr = a; wdata = v; we = 1; @(negedge clk) we = 0; end endtask
    reg taking = 0, busy = 0;                  // busy：主流程正在用寄存器口
    always begin
        repeat (TAKE) @(posedge clk);
        if (taking && !busy) begin
            busy = 1; m = 0;
            while (rp < mon.r_got && m < 256) begin $display("MEM %h", mem[rp[LG-1:2]][8*rp[1:0] +: 8]); rp = rp + 1; m = m + 1; end
            put(3, rp);
            busy = 0;
        end
    end

    // 实际发出的请求和帧，按时间打印，供脚本独立核对；重新开始时从头算
    always @(negedge rst) $display("RESTART");
    always @(posedge fast) if (req_v) $display("REQ %0d", req_i);
    reg [49:0] b = 0; integer n = 0;
    always @(posedge clk) if (rst) begin n = 0; b = 0; end else if (frame0) begin b = {b[48:0], sdo0}; n = n + 1; end else if (n) begin $display("FRAME %0d %b", n, b); n = 0; b = 0; end

    reg [31:0] r [0:42];
    task regs(input [8*8-1:0] name);
        integer i;
        begin
            wait (!busy); busy = 1;
            @(negedge clk) snap = 1; $display("SNAP"); @(negedge clk) snap = 0;
            for (i = 0; i < 43; i = i + 1) begin addr = i; @(negedge clk); @(negedge clk); r[i] = data; end
            $write("REGS %0s", name);
            for (i = 0; i < 43; i = i + 1) $write(" %h", r[i]);
            $write("\n"); busy = 0;
        end
    endtask
    task command(input [7:0] c); begin wait (!busy); busy = 1; put(0, c); busy = 0; end endtask
    initial begin
        if ($value$plusargs("MODE=%d", MODE)); if ($value$plusargs("SPD=%d", SPD)); if ($value$plusargs("FAULT=%d", FAULT));
        if ($value$plusargs("RUN=%d", RUN)); if ($value$plusargs("STOP=%d", STOP)); if ($value$plusargs("PINS=%d", PINS));
        if ($value$plusargs("FAST=%d", FAST)); if ($value$plusargs("SLOW=%d", SLOW)); if ($value$plusargs("LIMIT=%d", LIMIT));
        if ($value$plusargs("TAKE=%d", TAKE)); if ($value$plusargs("CUT=%d", CUT)); if ($value$plusargs("AGAIN=%d", AGAIN));
        repeat (200) @(posedge clk);
        if (MODE != 0 || SPD != 0) begin command({1'b1, 2'd0, SPD[1:0], MODE[1:0], 1'b1}); end
        if (PINS) begin busy = 1; put(1, PINS | FAST << 4 | SLOW << 8); busy = 0; end
        if (LIMIT) begin busy = 1; put(2, LIMIT); put(3, 0); put(4, 1); taking = 1; busy = 0; end
        if (CUT) begin repeat (CUT) @(posedge clk); wait (!busy); busy = 1; put(4, 2); busy = 0; end
        if (AGAIN) begin repeat (3000) @(posedge clk); command({1'b1, 2'd0, SPD[1:0], MODE[1:0], 1'b1}); end
        repeat (RUN) @(posedge clk);
        regs("run");
        if (STOP) begin
            command({3'd0, SPD[1:0], MODE[1:0], 1'b0});
            repeat (45000) @(posedge clk);
            regs("stop");
            command({3'd0, SPD[1:0], MODE[1:0], 1'b1});
            repeat (6000) @(posedge clk);
            regs("again");
            command({1'b1, 2'd0, SPD[1:0], MODE[1:0], 1'b1});
            repeat (3000) @(posedge clk);
            regs("restart");
        end
        $finish;
    end
endmodule
