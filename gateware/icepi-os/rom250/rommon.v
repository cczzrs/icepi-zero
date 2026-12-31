// 监控板：夹在 rom-250 和 ICEPi OS 之间的独立电路。
//   对下：像接收板一样收 rom-250 的串行输出，读它的状态线，替人按它的两个按钮。
//   对上：一组 32 位寄存器，系统只和监控板打交道，不直接接触 rom-250。
//   对外：把收到的文字送到引脚（rommon_pins.v）和内存（rommon_ring.v）；其余路径由系统从内存取走再送。
//
// 自检：rom-250 每发一个请求，监控板记下入口编号；每收到一帧，取出最早的编号，查出应有的文字，
// 和收到的逐字节比较，再看帧长和结尾的 done 位。对照表由字符串直接编码（rommon_ref.v），不经过模型和查表。
//
// 跟不上时：引脚或内存快满了，就按住 rom-250 的输出（rom_hold），它的缓冲区随后变满，请求自然停下，不丢字。
//
// 读（addr 选寄存器；0—15 在 snap 时一起存下，是同一时刻的值，其余是当前值）：
//   0 "MON1"
//   1 状态：0 时钟稳定，1 允许发请求，2 rom-250 报错，3 原因是多根线，4 编号队列溢出过（自检结果不可信），
//           5 正在重新开始，9:8 调用方式，13:12 暂停档位，26:16 缓冲区已用项数
//   2 clk_fast 的实测频率，kHz
//   3、4 已发请求   5、6 已收帧   7 上一秒收到的帧数   8 对不上的帧数（到顶不再加）
//   9 最近一帧：字节数；10、11 它的文字，第 1 个字节在 10 的低 8 位
//   12 第一次对不上：31 有没有，30 没有对应的请求，25:16 应该是哪个入口，5:0 收到几位；13、14 收到的文字；
//      15 应有的文字：入口小于 128 时是 ASCII 码，否则每个字母 5 位（见 rommon_ref.v）
//   16、17 已收文字的字节数   18 上一秒的字节数   19 上一秒写进缓冲区的字符串数（即请求数）
//   上一秒里各种等待占的 clk 周期数：20 停着，21 按设定暂停，22 被按住（发送路径跟不上），23 缓冲区快满
//   24 引脚：0 打开，1 已静止够、开始送，6:4 现在的档，10:8 最快档，14:12 最慢档，22:16 等着的字节数
//   25 上一秒发出的位数（就是平均频率，Hz）   26、27 引脚已发字节数
//   28 内存：0 正在写，1 写完；29 已写进内存的字节数；30 上一秒的字节数；31、32 累计字节数
//   系统经手的三条路径（0 TF 卡，1 USB 盘，2 Wi-Fi）：33 + 3k 上一秒的字节数，34 + 3k、35 + 3k 累计
//   42 系统报来的路径状态，每条 2 位：0 关，1 在送，2 在等，3 出错
// 写（we 时把 wdata 写进 addr）：
//   0 控制：0 允许发请求，2:1 要哪种调用方式，4:3 要哪档暂停，7 重新开始（统计也清零）
//   1 引脚：0 打开，6:4 最快档，10:8 最慢档
//   2 内存最多写多少字节   3 系统已从内存取走多少字节   4 内存：0 开始，1 停
//   5 系统又送出一批：31:30 哪条路径，29:0 字节数   6 三条路径的状态，格式同读 42
module rommon #(
    parameter SEC = 50000000,                  // 1 秒有几个 clk 周期（测试时改小）
    parameter MS = 50000,                      // 1 毫秒有几个
    parameter QUIET = 6000000,                 // 打开引脚输出后先静止几个
    parameter [31:0] RING = 0, parameter LG = 23 // 内存环形区的地址和大小（2^LG 字节）
) (
    input  wire clk, input wire clk_fast, input wire locked,
    // 对上：ICEPi OS
    input  wire [5:0] addr, output reg [31:0] data = 0, input wire snap,
    input  wire we, input wire [31:0] wdata,
    output wire bus_stb, output wire [29:0] bus_adr, output wire [31:0] bus_dat, input wire bus_ack,
    // 对外：引脚，时钟的前后半拍和数据
    output wire pin_c0, output wire pin_c1, output wire pin_d,
    // 对下：rom-250
    output reg  rom_rst = 1'b1, output wire rom_stop, output wire rom_hold,
    output reg  rom_btn_mode_n = 1'b1, output reg rom_btn_speed_n = 1'b1,
    input  wire req_v, input wire [9:0] req_i, input wire [1:0] mode, input wire [1:0] speed,
    input  wire sdo, input wire frame, input wire err, input wire cause, input wire [10:0] level, input wire full_wait
);
    // ---------- 控制 ----------
    reg       run = 1'b1;                      // 上电就运行，同 rom-250
    reg [1:0] want_mode = 0, want_speed = 0;
    reg [5:0] rst_n = 0;                       // 复位还要保持几拍
    reg [1:0] lk = 0;
    reg       pin_en = 0;                      // 引脚默认不输出
    reg [2:0] pin_fast = 3'd0, pin_slow = 3'd3; // 50 到 6.25 MHz
    reg [31:0] limit = 0, taken = 0;
    reg       ring_start = 0, ring_stop = 0;
    reg [2:0] sw_v = 0;
    reg [29:0] sw_n = 0;
    reg [5:0] sw_state = 0;
    integer   k;
    always @(posedge clk) begin
        lk <= {lk[0], locked};
        ring_start <= 0; ring_stop <= 0; sw_v <= 0;
        if (we) case (addr)
            6'd0: begin run <= wdata[0]; want_mode <= wdata[2:1]; want_speed <= wdata[4:3]; end
            6'd1: begin pin_en <= wdata[0]; pin_fast <= wdata[6:4]; pin_slow <= wdata[10:8]; end
            6'd2: limit <= wdata;
            6'd3: taken <= wdata;
            6'd4: begin ring_start <= wdata[0]; ring_stop <= wdata[1]; end
            6'd5: begin sw_n <= wdata[29:0]; for (k = 0; k < 3; k = k + 1) sw_v[k] <= (wdata[31:30] == k); end
            6'd6: sw_state <= wdata[5:0];
            default: ;
        endcase
        if (~lk[1] | (we & (addr == 0) & wdata[7])) rst_n <= 6'd63; else if (rst_n != 0) rst_n <= rst_n - 6'd1;
        rom_rst <= ~lk[1] | (rst_n != 0);
    end

    // ---------- 状态线同步到 clk ----------
    reg [1:0] m1 = 0, m2 = 0, s1 = 0, s2 = 0;
    always @(posedge clk) begin m1 <= mode; m2 <= m1; s1 <= speed; s2 <= s1; end

    // 调用方式和暂停档位还没换到位时也先停住，不发多余的请求
    reg stop_r = 1'b1;
    always @(posedge clk) stop_r <= ~run | (m2 != want_mode) | (s2 != want_speed);
    assign rom_stop = stop_r;

    // ---------- 按按钮：和想要的不同就按一下（按住 64 拍，松开 64 拍），再看 ----------
    reg [6:0] bt = 0;
    always @(posedge clk)
        if (rom_rst) begin bt <= 0; rom_btn_mode_n <= 1'b1; rom_btn_speed_n <= 1'b1; end
        else begin
            bt <= bt + 7'd1;
            if (bt == 7'd0) begin rom_btn_mode_n <= (m2 == want_mode); rom_btn_speed_n <= (s2 == want_speed); end
            if (bt == 7'd64) begin rom_btn_mode_n <= 1'b1; rom_btn_speed_n <= 1'b1; end
        end

    // ---------- 从 clk_fast 数过来：4 位格雷码计数，在 clk 里累加差值（倍数不超过 15） ----------
    reg [3:0] cb = 0, cg = 0, rb = 0, rg = 0;
    always @(posedge clk_fast) begin
        cb <= cb + 4'd1; cg <= cb ^ (cb >> 1);
        if (req_v) rb <= rb + 4'd1;
        rg <= rb ^ (rb >> 1);
    end
    reg [3:0] cg1 = 0, cg2 = 0, cn = 0, cp = 0, rg1 = 0, rg2 = 0, rn = 0, rp = 0;
    function [3:0] bin(input [3:0] g); bin = {g[3], g[3] ^ g[2], g[3] ^ g[2] ^ g[1], ^g}; endfunction
    always @(posedge clk) begin
        cg1 <= cg; cg2 <= cg1; cn <= bin(cg2); cp <= cn;
        rg1 <= rg; rg2 <= rg1; rn <= bin(rg2); rp <= rn;
    end
    wire [3:0] cd = cn - cp, rd = rn - rp;

    reg [15:0] msc = 0;
    reg [19:0] fa = 0, khz = 0;
    always @(posedge clk)
        if (msc == MS - 1) begin msc <= 0; khz <= fa + cd; fa <= 0; end
        else begin msc <= msc + 16'd1; fa <= fa + cd; end

    // ---------- 编号队列：rom-250 发出的入口编号，按顺序等它的帧 ----------
    reg  [1:0] rf = 2'b11;
    reg        lost_f = 0, iv = 0;
    reg  [9:0] ii = 0;
    wire       q_full, q_empty;
    wire [9:0] want;
    wire       q_pop;
    always @(posedge clk_fast) begin
        rf <= {rf[0], rom_rst}; iv <= req_v; ii <= req_i;
        if (rf[1]) lost_f <= 0; else if (iv & q_full) lost_f <= 1;
    end
    rom250_jiang_pinyin_fifo #(.AW(10), .DW(10)) u_want (.wclk(clk_fast), .wrst_i(rf[1]), .we(iv & ~q_full), .wdata(ii), .full(q_full), .afull(),
        .rclk(clk), .rrst(rom_rst), .re(q_pop), .rdata(want), .empty(q_empty), .level());

    // 应有的文字：前 128 个入口是单字符，编号就是 ASCII 码，0x00 是空的；其余查对照表
    wire [29:0] ref5;
    reg         one = 0;
    reg  [6:0]  ch = 0;
    rommon_ref u_ref (.clk(clk), .a(want[8:0] - 9'd128), .q(ref5));
    always @(posedge clk) begin one <= (want < 10'd128); ch <= want[6:0]; end
    function [7:0] letter(input [4:0] c); letter = (c == 0) ? 8'd0 : 8'd96 + c; endfunction
    reg  [2:0]  bi = 0;                        // 正在收第几个字节
    reg  [4:0]  c5;
    always @(*) case (bi)
        3'd0: c5 = ref5[29:25]; 3'd1: c5 = ref5[24:20]; 3'd2: c5 = ref5[19:15];
        3'd3: c5 = ref5[14:10]; 3'd4: c5 = ref5[9:5]; 3'd5: c5 = ref5[4:0]; default: c5 = 5'd0;
    endcase
    wire [7:0] should = one ? (bi == 0 ? {1'b0, ch} : 8'd0) : letter(c5);      // 0：到这里应该结束

    // ---------- 收帧 ----------
    // 最后一位之后第 2 拍（fin）统一判定，这时下面的寄存器都已稳定；帧间至少空 2 拍，不会撞上下一帧。
    reg        rx = 0, rxd = 0, rx_d = 0;
    reg        fin = 0, bdone = 0, bad = 0;    // bdone：刚收满一个字节
    reg [5:0]  nb = 0;                         // 已收位数，到 63 不再加
    reg [7:0]  sh = 0, exp = 0;
    reg [47:0] txt = 0;
    always @(posedge clk) begin
        rx <= frame & ~rom_rst; rxd <= sdo; rx_d <= rx; exp <= should;
        fin <= rx_d & ~rx & ~rom_rst;
        bdone <= rx & (nb[2:0] == 3'd7);
        if (rom_rst | fin) begin nb <= 0; bi <= 0; bad <= 0; txt <= 0; end
        else begin
            if (rx) begin sh <= {sh[6:0], rxd}; if (~&nb) nb <= nb + 6'd1; end
            if (bdone) begin
                if (sh != exp || exp == 0) bad <= 1'b1;
                if (bi < 3'd6) begin txt[8*bi +: 8] <= sh; bi <= bi + 3'd1; end
            end
        end
    end
    // 对得上：每个字节都对，应有的文字正好到头，位数是 8×字节数＋1，最后一位 done 是 1，而且有对应的请求
    wire f_err = err & (nb == 6'd50);          // rom-250 的报错帧，不算文字
    wire f_end = fin & ~f_err;
    wire f_bad = bad | (exp != 0) | (nb[2:0] != 3'd1) | ~sh[0] | q_empty;
    assign q_pop = f_end;

    // ---------- 文字流：一帧收完后，把它的字节一拍一个送出去 ----------
    // 下一个有字节的帧至少 11 拍以后才收完，来得及；0x00 的帧没有字节，3 拍就收完，不能动正在送的。报错帧只在引脚上发 0xFF 和原因（0x80 溢出，0x81 多根线），不写进内存
    reg  [47:0] pt = 0;
    reg  [2:0]  pn = 0, plen = 0;
    reg         pe = 0;
    wire        sv = (pn != 0), sfirst = (pn == plen), slast = (pn == 3'd1);
    always @(posedge clk)
        if (fin & f_err) begin pt <= {32'd0, 7'h40, cause, 8'hFF}; pn <= 3'd2; plen <= 3'd2; pe <= 1; end
        else if (fin & (bi != 0)) begin pt <= txt; pn <= bi; plen <= bi; pe <= 0; end
        else if (sv) begin pt <= pt >> 8; pn <= pn - 3'd1; end

    wire       p_hold, p_ready, p_bit, p_byte, r_hold, r_act, r_fin, r_byte;
    wire [2:0] p_gear;
    wire [6:0] p_level;
    wire [31:0] r_got;
    rommon_pins #(.QUIET(QUIET)) u_pins (.clk(clk), .en(pin_en), .fast(pin_fast), .slow(pin_slow), .sv(sv), .sfirst(sfirst), .sd(pt[7:0]),
        .hold(p_hold), .c0(pin_c0), .c1(pin_c1), .d(pin_d), .gear(p_gear), .level(p_level), .ready(p_ready), .one_bit(p_bit), .one_byte(p_byte));
    rommon_ring #(.BASE(RING), .LG(LG)) u_ring (.clk(clk), .start(ring_start), .stop(ring_stop), .limit(limit), .rd(taken),
        .sv(sv & ~pe), .sfirst(sfirst), .slast(slast), .slen(plen), .sd(pt[7:0]), .hold(r_hold), .act(r_act), .fin(r_fin), .got(r_got), .one_byte(r_byte),
        .stb(bus_stb), .adr(bus_adr), .dat(bus_dat), .ack(bus_ack));
    reg hold_r = 0;
    always @(posedge clk) hold_r <= p_hold | r_hold;
    assign rom_hold = hold_r;

    // ---------- 统计 ----------
    reg         tick = 0;
    reg  [25:0] sec = 0;
    always @(posedge clk) begin tick <= (sec == SEC - 1); sec <= (sec == SEC - 1) ? 26'd0 : sec + 26'd1; end
    wire [47:0] reqs, frames, bytes, p_total, r_total;
    wire [31:0] req_s, fps, byte_s, p_bits, r_rate;
    rommon_rate #(4) n_req  (.clk(clk), .clr(rom_rst), .tick(tick), .add(rd), .total(reqs), .rate(req_s));
    rommon_rate #(1) n_frame (.clk(clk), .clr(rom_rst), .tick(tick), .add(f_end), .total(frames), .rate(fps));
    rommon_rate #(3) n_byte  (.clk(clk), .clr(rom_rst), .tick(tick), .add(f_end ? bi : 3'd0), .total(bytes), .rate(byte_s));
    rommon_rate #(1) n_pin   (.clk(clk), .clr(rom_rst), .tick(tick), .add(p_byte), .total(p_total), .rate());
    rommon_rate #(1) n_bit   (.clk(clk), .clr(rom_rst), .tick(tick), .add(p_bit), .total(), .rate(p_bits));
    rommon_rate #(1) n_ring  (.clk(clk), .clr(rom_rst), .tick(tick), .add(r_byte), .total(r_total), .rate(r_rate));
    wire [47:0] w_total [0:2];
    wire [31:0] w_rate [0:2];
    genvar g;
    generate for (g = 0; g < 3; g = g + 1) begin : sw
        rommon_rate #(30) n (.clk(clk), .clr(rom_rst), .tick(tick), .add(sw_v[g] ? sw_n : 30'd0), .total(w_total[g]), .rate(w_rate[g]));
    end endgenerate

    // 每个 clk 周期归到一种等待；正常发请求时一种都不算
    reg  [1:0]  fw = 0;
    reg  [3:0]  why = 0;
    wire [31:0] why_s [0:3];
    always @(posedge clk) begin
        fw  <= {fw[0], full_wait};
        why <= ~run ? 4'b0001 : (s2 != 0) ? 4'b0010 : hold_r ? 4'b0100 : fw[1] ? 4'b1000 : 4'b0000;
    end
    generate for (g = 0; g < 4; g = g + 1) begin : wy
        rommon_rate #(1) n (.clk(clk), .clr(rom_rst), .tick(tick), .add(why[g]), .total(), .rate(why_s[g]));
    end endgenerate

    reg [31:0] bads = 0;
    reg [2:0]  l_len = 0;
    reg [47:0] l_txt = 0, b_txt = 0;
    reg        b_has = 0, b_none = 0;
    reg [9:0]  b_want = 0;
    reg [5:0]  b_nb = 0;
    reg [29:0] b_ref = 0;
    reg [1:0]  lo = 0;
    always @(posedge clk) begin
        lo <= {lo[0], lost_f};
        if (rom_rst) begin bads <= 0; l_len <= 0; l_txt <= 0; b_has <= 0; b_none <= 0; b_want <= 0; b_nb <= 0; b_txt <= 0; end
        else if (f_end) begin
            l_len <= bi; l_txt <= txt;
            if (f_bad & ~lo[1] & ~&bads) bads <= bads + 32'd1;      // 编号丢过之后不再比，结果不可信
            if (f_bad & ~lo[1] & ~b_has) begin b_has <= 1; b_none <= q_empty; b_want <= want; b_nb <= nb; b_txt <= txt; b_ref <= one ? {23'd0, ch} : ref5; end
        end
    end

    // ---------- 寄存器 ----------
    reg [31:0]  r1 = 0;
    reg [47:0]  r_req = 0, r_frm = 0, r_txt = 0, r_btx = 0;
    reg [31:0]  r_bad = 0, r_b = 0;
    reg [2:0]   r_len = 0;
    always @(posedge clk) begin
        if (snap) begin
            r1    <= {5'd0, (level > 11'd1024) ? 11'd0 : level, 2'd0, s2, 2'd0, m2, 2'd0, rom_rst, lo[1], cause, err, run, lk[1]};
            r_req <= reqs; r_frm <= frames; r_bad <= bads; r_len <= l_len; r_txt <= l_txt;
            r_b   <= {b_has, b_none, 4'd0, b_want, 10'd0, b_nb}; r_btx <= b_txt;
        end
        case (addr)
            6'd0: data <= "MON1";
            6'd1: data <= r1;
            6'd2: data <= {12'd0, khz};
            6'd3: data <= r_req[31:0];
            6'd4: data <= {16'd0, r_req[47:32]};
            6'd5: data <= r_frm[31:0];
            6'd6: data <= {16'd0, r_frm[47:32]};
            6'd7: data <= fps;
            6'd8: data <= r_bad;
            6'd9: data <= {29'd0, r_len};
            6'd10: data <= r_txt[31:0];
            6'd11: data <= {16'd0, r_txt[47:32]};
            6'd12: data <= r_b;
            6'd13: data <= r_btx[31:0];
            6'd14: data <= {16'd0, r_btx[47:32]};
            6'd15: data <= {2'd0, b_ref};
            6'd16: data <= bytes[31:0];
            6'd17: data <= {16'd0, bytes[47:32]};
            6'd18: data <= byte_s;
            6'd19: data <= req_s;
            6'd20, 6'd21, 6'd22, 6'd23: data <= why_s[addr[1:0]];
            6'd24: data <= {9'd0, p_level, 1'b0, pin_slow, 1'b0, pin_fast, 1'b0, p_gear, 2'd0, p_ready, pin_en};
            6'd25: data <= p_bits;
            6'd26: data <= p_total[31:0];
            6'd27: data <= {16'd0, p_total[47:32]};
            6'd28: data <= {30'd0, r_fin, r_act};
            6'd29: data <= r_got;
            6'd30: data <= r_rate;
            6'd31: data <= r_total[31:0];
            6'd32: data <= {16'd0, r_total[47:32]};
            6'd33: data <= w_rate[0];
            6'd34: data <= w_total[0][31:0];
            6'd35: data <= {16'd0, w_total[0][47:32]};
            6'd36: data <= w_rate[1];
            6'd37: data <= w_total[1][31:0];
            6'd38: data <= {16'd0, w_total[1][47:32]};
            6'd39: data <= w_rate[2];
            6'd40: data <= w_total[2][31:0];
            6'd41: data <= {16'd0, w_total[2][47:32]};
            6'd42: data <= {26'd0, sw_state};
            default: data <= 32'd0;
        endcase
    end
endmodule
