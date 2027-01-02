# LiteX 环境，见 README.md
LITEX ?= $(HOME)/litex
export PATH := $(LITEX)/venv/bin:$(PATH):$(HOME)/oss-cad-suite/bin
# 写明路径：macOS 自带的 make 3.81 直接执行命令时不用上面的 PATH
PY := $(LITEX)/venv/bin/python3

PORT ?= $(firstword $(wildcard /dev/cu.usbserial-* /dev/ttyUSB*))
BIT  := build/gateware/icepi_zero.bit
FBI  := build/firmware/firmware.fbi
SOC  := soc.py lcd.py encoder.py usbhost.py md5.py rom250.py $(wildcard rom250/*.v)

all: build

# 布局有随机性，时序不达标就换种子重试；其他错误直接停
$(BIT): $(SOC)
	mkdir -p build
	@rm -f $@; for seed in 1 2 3 4 5 6; do \
		echo "构建 SoC，布局种子 $$seed"; \
		$(PY) soc.py --build --nextpnr-seed $$seed > build/build.log 2>&1 && exit 0; \
		rm -f $@; \
		grep -q "ERROR: Max frequency" build/build.log || break; \
	done; tail -40 build/build.log; exit 1
	@grep -E "Total LUT4s|DP16KD:|Max frequency for clock" build/build.log | tail -4

firmware: $(BIT)
	$(MAKE) -C firmware

build: firmware

# 只载入 SRAM，再由串口载入固件；断电后恢复 Flash 里的原有内容
debug: build
	openFPGALoader -b icepi-zero $(BIT)
	@sleep 1
	$(PY) tools/load.py $(PORT) build/firmware/firmware.bin

# 写入 Flash：覆盖 0 地址的比特流
install: build
	openFPGALoader -b icepi-zero --write-flash --verify --offset 0x200000 --file-type raw $(FBI)
	openFPGALoader -b icepi-zero --write-flash --verify $(BIT)

# 把文件写进板上的 SD 卡，不用拔卡：make put FILES="a.bit b.txt"；加 FORCE=1 覆盖同名文件
put:
	$(PY) tools/put.py --port $(PORT) $(if $(FORCE),-f) $(FILES)

# ESP32-S3 的配套程序，合成一个从 0 地址写起的文件。需要 PlatformIO
PIO := $(HOME)/.platformio
agent:
	$(PIO)/penv/bin/pio run -d esp32
	mkdir -p build
	cd esp32/.pio/build/agent && $(PIO)/penv/bin/python $(PIO)/packages/tool-esptoolpy/esptool.py \
		--chip esp32s3 merge_bin -o $(CURDIR)/build/icepi-agent.bin --flash_mode dio --flash_freq 80m --flash_size 4MB \
		0x0 bootloader.bin 0x8000 partitions.bin 0x10000 firmware.bin \
		0xe000 $(PIO)/packages/framework-arduinoespressif32/tools/partitions/boot_app0.bin

# 发布用的系统镜像，放在 build/release；版本在 VERSION 文件里
export OS_VERSION := $(shell cat VERSION)
release: build agent
	$(PY) tools/mkrelease.py $(OS_VERSION) $(BIT) $(FBI) build/icepi-agent.bin build/release

# 模块仿真、固件在电脑端运行、USB 传文件、整机仿真；共约 5 分钟
test: build
	$(PY) test/test_hw.py
	$(PY) test/test_rommon.py
	$(PY) test/test_fw.py
	$(PY) test/test_usb.py
	$(PY) test/test_smb.py
	$(PY) test/test_sim.py

clean:
	rm -rf build

.PHONY: all firmware build debug install put agent release test clean
