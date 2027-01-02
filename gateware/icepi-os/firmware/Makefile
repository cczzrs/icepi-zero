# 由上级 Makefile 调用；BUILD 是 LiteX 的输出目录
BUILD   ?= $(abspath ../build)
RES_CSR ?= $(BUILD)/csr.json
include $(BUILD)/software/include/generated/variables.mak
include $(SOC_DIRECTORY)/software/common.mak

OUT     := $(BUILD)/firmware
OBJECTS := $(addprefix $(OUT)/, crt0.o main.o hal_icepi.o sd.o gfx.o ui.o fs.o file.o drive.o clock.o image.o png.o jpeg.o usb.o font.o \
             app_settings.o app_files.o app_edit.o app_hardware.o app_programs.o app_monitor.o app_record.o store.o app_system.o app_esp32.o sha256.o esp32.o usbhost.o lang.o strings.o ff.o ffunicode.o)
FATFS   := $(addprefix $(OUT)/fatfs/, ff.c ff.h ffunicode.c diskio.h ffconf.h)

CFLAGS += -O2 -I$(OUT) -I$(OUT)/fatfs -I.

all: $(OUT)/firmware.fbi

# ff.h 引用同目录的 ffconf.h，所以把 FatFs 源码和本目录的 ffconf.h 放到一起
$(OUT)/fatfs/ffconf.h: ffconf.h
	mkdir -p $(@D) && cp $< $@
$(OUT)/fatfs/%: $(LIBFATFS_DIRECTORY)/%
	mkdir -p $(@D) && cp $< $@

$(OUT)/resources.h: $(BUILD)/build.log ../tools/mkresources.py ../VERSION | $(OUT)/fatfs/ffconf.h
	$(PYTHON) ../tools/mkresources.py $(BUILD)/build.log $(RES_CSR) ../VERSION > $@

$(OBJECTS): | $(FATFS) $(OUT)/resources.h
$(OUT)/font.o: font.bin small.bin icons.bin

$(OUT)/%.o: %.c
	$(compile)
$(OUT)/%.o: $(OUT)/fatfs/%.c
	$(compile)
$(OUT)/%.o: %.S
	$(assemble)
$(OUT)/crt0.o: $(CPU_DIRECTORY)/crt0.S
	$(assemble)

$(OUT)/firmware.elf: $(OBJECTS) linker.ld
	$(CC) $(LDFLAGS) -T linker.ld -N -o $@ $(OBJECTS) \
		$(addprefix -L$(BUILD)/software/, libc libcompiler_rt libbase liblitespi) \
		-Wl,--start-group -lc -lcompiler_rt -lbase -llitespi -Wl,--end-group \
		-Wl,--gc-sections -Wl,-Map,$@.map

$(OUT)/firmware.bin: $(OUT)/firmware.elf
	$(OBJCOPY) -O binary $< $@

# 长度 + CRC32 + 内容，BIOS 从 Flash 启动时校验
$(OUT)/firmware.fbi: $(OUT)/firmware.bin
	$(PYTHON) $(SOC_DIRECTORY)/software/crcfbigen.py $< -o $@ --fbi --little

-include $(OBJECTS:.o=.d)

.PHONY: all
