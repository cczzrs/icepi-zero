// 电脑端代替 Arduino 的最小一层，只够编译 esp32/src/serve.cpp 和 drive.cpp
#pragma once
#include <cstdint>
#include <cstring>
#include <string>
#include <time.h>
#include <unistd.h>

struct String : std::string {
	String() {}
	String(const char *s) : std::string(s) {}
	String(const std::string &s) : std::string(s) {}
	int    indexOf(const char *s, int from = 0) const { return find(s, from); }
	int    indexOf(char c, int from = 0) const { return find(c, from); }
	String substring(int a, int b) const { return substr(a, b < a ? npos : b - a); }
	bool   startsWith(const char *s) const { return rfind(s, 0) == 0; }
};
inline uint32_t millis() { timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000 + t.tv_nsec / 1000000; }
inline uint32_t esp_random() { return arc4random(); }
inline void delay(int ms) { usleep(ms * 1000); }
