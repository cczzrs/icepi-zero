// 整机仿真的外部模型：ST7789、SPI 模式 SDHC 卡、W25Q128、EC11。
// 用法：Vsim <SD 镜像> <Flash 镜像> <脚本>，脚本格式同 hal_host.c 的 n p o h b i s:名字；
// 前面加 ! 用于监控板那页：数字一直在变，只等一次重画结束；按键按久一点，免得正好在重画时错过
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <string>
#include <vector>

#include "Vsim.h"
#include "verilated.h"

using std::string;
using std::vector;

static uint64_t cycle, activity; // activity：最近一次总线活动的时刻
static int      errors;

static void fail(const char *who, const string &what)
{
	printf("ERROR %s @%llu: %s\n", who, (unsigned long long)cycle, what.c_str());
	if (++errors > 20)
		exit(1);
}

// SPI 模式 0 从机：上升沿收，下降沿发。子类处理整字节
struct Spi {
	int     last = 0, n = 0;
	uint8_t in = 0, out = 0xFF;
	bool    sel = false;
	virtual uint8_t byte(uint8_t in) = 0; // 收到一字节，返回下一字节
	virtual void    select(bool on) = 0;
	int step(int cs_n, int clk, int mosi) // 返回 MISO
	{
		if (sel != !cs_n) {
			sel = !cs_n;
			n   = 0;
			out = 0xFF;
			select(sel);
		}
		if (sel && clk != last) {
			activity = cycle;
			if (clk) {
				in = in << 1 | mosi;
				if (++n == 8) {
					n   = 0;
					out = byte(in);
				}
			}
		}
		// 下降沿之后才换位：n 已在上升沿加一
		if (!clk)
			bit = sel ? out >> (7 - n) & 1 : 1;
		last = clk;
		return bit;
	}
	int bit = 1;
};

// ---------------------------------------------------------------- SD 卡
struct SdCard : Spi {
	FILE               *f;
	uint32_t            sectors;
	bool                idle = true, app = false, multi = false;
	int                 acmd41 = 0, writes = 0;
	uint64_t            last = 0, gap = ~0ull; // 上次写扇区的时刻，连着写两个扇区的最短间隔
	uint32_t            lba = 0;
	vector<uint8_t>     cmd, wdata;
	int                 wstate = 0; // 1 等令牌 2 收数据
	std::deque<uint8_t> q;

	void open(const char *path)
	{
		f = fopen(path, "r+b");
		fseeko(f, 0, SEEK_END);
		sectors = ftello(f) / 512;
	}
	void select(bool on) override
	{
		cmd.clear();
		q.clear();
	}
	void r1(uint8_t v)
	{
		q.push_back(0xFF);
		q.push_back(v);
	}
	void block(const uint8_t *p, int n)
	{
		q.push_back(0xFF);
		q.push_back(0xFE);
		q.insert(q.end(), p, p + n);
		q.push_back(0x12);
		q.push_back(0x34);
	}
	void sector()
	{
		uint8_t b[512];
		if (lba >= sectors)
			return fail("SD", "读越界");
		fseeko(f, (off_t)lba++ * 512, SEEK_SET);
		if (fread(b, 1, 512, f) != 512)
			fail("SD", "镜像读错");
		block(b, 512);
	}
	void exec()
	{
		int      c   = cmd[0] & 0x3F;
		uint32_t arg = cmd[1] << 24 | cmd[2] << 16 | cmd[3] << 8 | cmd[4];
		bool     a   = app;
		app = false;
		if ((c == 0 && cmd[5] != 0x95) || (c == 8 && cmd[5] != 0x87))
			fail("SD", "CRC 错");
		if (multi && c != 12)
			fail("SD", "连续读没有停止就发新命令");
		if (idle && c != 0 && c != 8 && c != 55 && c != 41 && c != 58)
			fail("SD", "初始化完成前的非法命令 " + std::to_string(c));
		switch (c) {
		case 0:  idle = true; acmd41 = 0; r1(1); break;
		case 8:  r1(1); for (int b : {0, 0, 1, 0xAA}) q.push_back(b); break;
		case 55: app = true; r1(idle); break;
		case 41:
			if (!a || !(arg >> 30 & 1)) fail("SD", "ACMD41 用法错");
			if (++acmd41 >= 3) idle = false;
			r1(idle);
			break;
		case 58: r1(idle); for (int b : {0xC0, 0xFF, 0x80, 0}) q.push_back(b); break;
		case 9: {
			uint32_t s = sectors / 1024 - 1;
			uint8_t  csd[16] = {0x40, 0x0E, 0, 0x32, 0x5B, 0x59, 0, uint8_t(s >> 16), uint8_t(s >> 8), uint8_t(s)};
			r1(0);
			block(csd, 16);
			break;
		}
		case 13: r1(0); q.push_back(0); break;
		case 16: r1(0); break;
		case 18: r1(0); lba = arg; multi = true; break;
		case 12:
			if (!multi) fail("SD", "多余的 CMD12");
			multi = false;
			q.clear();
			q.push_back(0x00); // 填充字节，内容不定
			r1(0);
			for (int i = 0; i < 5; i++) q.push_back(0); // 忙
			break;
		case 24: r1(0); lba = arg; wstate = 1; wdata.clear(); break;
		default: fail("SD", "没有实现的命令 " + std::to_string(c)); r1(4);
		}
	}
	uint8_t byte(uint8_t b) override
	{
		if (wstate == 2) {
			wdata.push_back(b);
			if (wdata.size() == 514) {
				if (lba >= sectors) fail("SD", "写越界");
				fseeko(f, (off_t)lba * 512, SEEK_SET);
				fwrite(wdata.data(), 1, 512, f);
				if (writes++ && cycle - last < gap) gap = cycle - last;
				last = cycle;
				wstate = 0;
				q.push_back(0xE5);
				for (int i = 0; i < 20; i++) q.push_back(0);
			}
		} else if (wstate == 1 && b == 0xFE) {
			wstate = 2;
		} else if (!cmd.empty() || (b & 0xC0) == 0x40) {
			if (cmd.empty() && !q.empty() && !multi)
				fail("SD", "卡还在应答时就发命令");
			cmd.push_back(b);
			if (cmd.size() == 6) {
				exec();
				cmd.clear();
			}
		}
		if (q.empty() && multi)
			sector();
		if (q.empty())
			return 0xFF;
		uint8_t r = q.front();
		q.pop_front();
		return r;
	}
};

// ---------------------------------------------------------------- Flash
struct Flash : Spi {
	vector<uint8_t> mem = vector<uint8_t>(16 << 20, 0xFF), cmd;
	bool            wel = false;
	uint64_t        busy_until = 0;
	int             programs = 0, erases = 0;

	bool busy() { return cycle < busy_until; }
	uint32_t addr() { return cmd[1] << 16 | cmd[2] << 8 | cmd[3]; }
	void select(bool on) override
	{
		if (on) {
			cmd.clear();
			return;
		}
		if (cmd.empty()) return;
		int c = cmd[0];
		if (busy() && c != 0x05) return fail("Flash", "忙时发命令");
		if (c == 0x06) wel = true;
		if (c == 0x02 || c == 0xD8) {
			if (!wel) fail("Flash", "没有写使能");
			if (addr() < 0x400000 || (addr() >= 0x600000 && addr() < 0xFF0000))
				fail("Flash", "写到分区之外");
			wel = false;
		}
		if (c == 0x02) {
			for (size_t i = 4; i < cmd.size(); i++)
				mem[(addr() & ~0xFF) | ((addr() + i - 4) & 0xFF)] &= cmd[i];
			busy_until = cycle + 700;
			programs++;
		} else if (c == 0xD8) {
			memset(&mem[addr() & ~0xFFFF], 0xFF, 65536);
			busy_until = cycle + 20000;
			erases++;
		}
	}
	uint8_t byte(uint8_t b) override
	{
		cmd.push_back(b);
		size_t n = cmd.size();
		switch (cmd[0]) {
		case 0x05: return busy() | wel << 1;
		case 0x03: return n >= 4 ? mem[(addr() + n - 4) & 0xFFFFFF] : 0xFF;
		case 0x0B: return n >= 5 ? mem[(addr() + n - 5) & 0xFFFFFF] : 0xFF;
		case 0x02: case 0x06: case 0xD8: return 0xFF;
		}
		if (n == 1) fail("Flash", "没有实现的命令 " + std::to_string(b));
		return 0xFF;
	}
};

// ---------------------------------------------------------------- 屏
struct Lcd {
	int              last = 0, sh = 0, n = 0, cmd = -1, k = 0, x = 0, y = 0;
	int              win[4] = {0, 319, 0, 239}; // x0 x1 y0 y1
	uint8_t          arg[4], madctl = 0, hi = 0;
	bool             on = false, awake = false, inv = false, was_reset = false;
	uint16_t         gram[240][320] = {};
	uint64_t         last_pixel = 0;

	void step(int res, int cs, int scl, int sda, int dc)
	{
		if (!res) was_reset = true;
		if (cs) {
			if (n) fail("LCD", "字节没发完就放开片选");
		} else if (scl && !last) {
			activity = cycle;
			sh = (sh << 1 | sda) & 0xFF;
			if (++n == 8) {
				n = 0;
				if (!was_reset || !res) fail("LCD", "复位前发数据");
				dc ? data(sh) : command(sh);
			}
		}
		last = scl;
	}
	void command(int c)
	{
		cmd = c;
		k   = 0;
		if (c == 0x11) awake = true;
		if (c == 0x29) on = true;
		if (c == 0x20 || c == 0x21) inv = c & 1;
		if (c == 0x2C) x = win[0], y = win[2];
	}
	void data(uint8_t b)
	{
		if (cmd == 0x2A || cmd == 0x2B) {
			int *w = win + (cmd == 0x2B ? 2 : 0);
			arg[k++ & 3] = b;
			if (k == 4) w[0] = arg[0] << 8 | arg[1], w[1] = arg[2] << 8 | arg[3];
		} else if (cmd == 0x36) {
			madctl = b;
		} else if (cmd == 0x3A) {
			if (b != 0x55) fail("LCD", "不是 RGB565");
		} else if (cmd == 0x2C) {
			if (!(k++ & 1)) {
				hi = b;
				return;
			}
			if (y > win[3] || y > 239 || x > 319) return fail("LCD", "像素超出窗口");
			gram[y][x] = hi << 8 | b;
			last_pixel = cycle;
			if (++x > win[1]) x = win[0], y++;
		}
	}
	void save(const string &name)
	{
		FILE *f = fopen((name + ".ppm").c_str(), "wb");
		fprintf(f, "P6 320 240 255\n");
		for (auto &row : gram)
			for (uint16_t c : row) {
				fputc((c >> 11) * 255 / 31, f);
				fputc((c >> 5 & 63) * 255 / 63, f);
				fputc((c & 31) * 255 / 31, f);
			}
		fclose(f);
		printf("SCREEN %s on=%d awake=%d inv=%d madctl=%02x\n", name.c_str(), on, awake, inv, madctl);
	}
};

int main(int argc, char **argv)
{
	static SdCard sd;
	static Flash  flash;
	static Lcd    lcd;
	Vsim          top;
	string        script = argv[3];
	size_t        pos = 0;
	bool          reboot = false;
	uint64_t      next = 0, pressed_at = 0;
	const uint64_t QUIET = 2500000; // 这么久没有总线活动，说明在等输入

	sd.open(argv[1]);
	if (FILE *f = fopen(argv[2], "rb")) {
		(void)!fread(flash.mem.data(), 1, flash.mem.size(), f);
		fclose(f);
	}
	top.encoder_a = top.encoder_b = top.encoder_push = top.encoder_k0 = 1;
	top.spisdcard_miso = top.spiflash_miso = 1;

	FILE *pins = fopen("pins.bin", "wb"); // 引脚 8、12 上收到的字节：时钟下降沿取数据
	int   pin_c = 0, pin_d = 0, pin_n = 0, pin_byte = 0;
	auto  pin_fall = [&](int d) {
		pin_byte = (pin_byte << 1 | d) & 0xFF;
		if (++pin_n % 8 == 0) fputc(pin_byte, pins);
	};

	std::deque<std::pair<uint64_t, int>> ev; // 时刻，动作：0-3 翻转引脚
	for (;; cycle++) {
		top.sys_rst = cycle < 10;
		top.sys_clk = 0;
		top.eval();
		top.sys_clk = 1;
		top.eval();

		if (pin_c && !top.romout_c0) pin_fall(pin_d);        // 上一拍后半是高，这一拍变低
		if (top.romout_c0 && !top.romout_c1) pin_fall(top.romout_d); // 一拍里前半高、后半低
		pin_c = top.romout_c1, pin_d = top.romout_d;

		lcd.step(top.lcd_res, top.lcd_cs, top.lcd_scl, top.lcd_sda, top.lcd_dc);
		top.spisdcard_miso = sd.step(top.spisdcard_cs_n, top.spisdcard_clk, top.spisdcard_mosi);
		top.spiflash_miso  = flash.step(top.spiflash_cs_n, top.spiflash_clk, top.spiflash_mosi);

		bool low = cycle > 10 && !top.programn;
		if (low && !reboot) printf("REBOOT @%llu\n", (unsigned long long)cycle);
		reboot = low;

		while (!ev.empty() && ev.front().first <= cycle) {
			switch (ev.front().second) {
			case 0: top.encoder_a = !top.encoder_a; break;
			case 1: top.encoder_b = !top.encoder_b; break;
			case 2: top.encoder_push = !top.encoder_push; break;
			case 3: top.encoder_k0 = !top.encoder_k0; break;
			}
			ev.pop_front();
		}
		if (lcd.on && ev.empty() && !reboot && cycle > next && cycle > activity + (pos < script.size() && script[pos] == '!' ? 300000 : QUIET)) {
			if (pressed_at)
				printf("LATENCY %llu\n", (unsigned long long)(lcd.last_pixel > pressed_at ? lcd.last_pixel - pressed_at : 0));
			pressed_at = 0;
			if (pos >= script.size()) break;
			size_t e   = script.find(' ', pos);
			string t   = script.substr(pos, e == string::npos ? e : e - pos);
			bool live = t[0] == '!';
			if (live) t = t.substr(1);
			pos        = e == string::npos ? script.size() : e + 1;
			switch (t[0]) {
			case 'n': for (int i = 0; i < 4; i++) ev.push_back({cycle + 1000 * i, i & 1}); break;
			case 'p': for (int i = 0; i < 4; i++) ev.push_back({cycle + 1000 * i, !(i & 1)}); break;
			case 'o': case 'b':
				ev.push_back({cycle, t[0] == 'o' ? 2 : 3});
				ev.push_back({cycle + (live ? 10000000 : 20000), t[0] == 'o' ? 2 : 3});
				break;
			case 'h': // 长按 0.7 秒
				ev.push_back({cycle, 2});
				ev.push_back({cycle + 35000000, 2});
				break;
			case 'i': next = cycle + (live ? 8000000 : 25000000); break; // 解码图像时没有总线活动
			case 's': lcd.save(t.substr(2)); break;
			}
			if (t[0] != 's' && t[0] != 'i') {
				pressed_at = ev.back().first;
				if (t[0] == 'o' || t[0] == 'b') pressed_at = cycle;
				next = ev.back().first + QUIET;
			}
		}
	}
	FILE *f = fopen(argv[2], "wb");
	fwrite(flash.mem.data(), 1, flash.mem.size(), f);
	fclose(f);
	fclose(sd.f);
	fclose(pins);
	printf("SDWRITE one sector every %llu cycles\n", (unsigned long long)sd.gap);
	printf("LEDS %02x\nSTAT cycles=%llu sd_writes=%d flash_programs=%d flash_erases=%d errors=%d\nEND\n",
	       top.user_led, (unsigned long long)cycle, sd.writes, flash.programs, flash.erases, errors);
	return errors != 0;
}
