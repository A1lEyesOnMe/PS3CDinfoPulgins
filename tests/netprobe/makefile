#==============================================================================
# netprobe - 最小出站网络探针（独立 SPRX）
#
# 从项目根目录的 makefile 复用工具链配置。所有环境变量由父构建提供：
#   PS3DEV / PS3DK_SDK / PS3DK_TOOLBIN
#
# 用法（容器里）：
#   make LEVEL=0   # 只加载+日志
#   make LEVEL=1   # +worker 线程
#   make LEVEL=2   # +sys_net_if_ctl
#   make LEVEL=3   # +socket()
#   make LEVEL=4   # +connect()
#   make LEVEL=5   # +send/recv（明文 HTTP）
#   make clean
#==============================================================================

PREFIX      := $(PS3DEV)/ppu
PORTLIBS    := $(PS3DEV)/portlibs/ppu
SDKINC      := $(PS3DK_SDK)/ppu/include
SDKLIB      := $(PS3DK_SDK)/ppu/lib
PRX_CRT     := $(SDKLIB)/lv2-prx-crt.o
PRX_LD      := $(SDKLIB)/lv2-prx.ld
PRXGEN      := $(PS3DK_TOOLBIN)/prx-gen
FSELF       := $(PS3DK_TOOLBIN)/fself

CC          := $(PREFIX)/bin/ppu-gcc
STRIP       := $(PREFIX)/bin/ppu-strip

CFLAGS  := -std=c99 -O2 -Wall -Wextra -fno-builtin -ffunction-sections -fdata-sections \
           -fno-exceptions -fno-unwind-tables -fno-asynchronous-unwind-tables
CFLAGS  += -I$(PREFIX)/include
CFLAGS  += -I$(PORTLIBS)/include
CFLAGS  += -I$(SDKINC)
ifneq ($(LEVEL),)
  CFLAGS += -DNETPROBE_LEVEL=$(LEVEL)
endif
ifneq ($(IP),)
  CFLAGS += -DTARGET_IP=\"$(IP)\"
endif
ifneq ($(PORT),)
  CFLAGS += -DTARGET_PORT=$(PORT)
endif
ifneq ($(URL),)
  CFLAGS += -DTARGET_URL=\"$(URL)\"
endif

# 与主项目一致的链接配方：net/sysfs + LV2 PRX specs。
# 不链 polarssl（L5 用明文 HTTP，不碰 TLS）；不链 http_stub（不碰 cellHttp）。
LDFLAGS := -L$(PREFIX)/lib
LDFLAGS += -L$(PORTLIBS)/lib
LDFLAGS += -L$(SDKLIB)
LDFLAGS += -nostartfiles
LDFLAGS += -Wl,--gc-sections
LDFLAGS += -lnet -lsysfs
# L6：复用 VSH 已初始化的 HTTP 栈，照抄 simple-cd-info 的 cellHttp 路线
LDFLAGS += -lhttp_stub
LDFLAGS += -B$(SDKLIB)/ -specs=$(SDKLIB)/lv2-prx.specs -Wl,-q -Wl,-T,$(PRX_LD)
LDFLAGS += -Wl,--allow-multiple-definition

LEVEL_TAG   := $(if $(LEVEL),$(LEVEL),0)
TARGET_ELF  := netprobe_L$(LEVEL_TAG).elf
TARGET_SPRX := netprobe_L$(LEVEL_TAG).sprx

.PHONY: all
all: $(TARGET_SPRX)

$(TARGET_ELF): netprobe.c
	@echo "  CC/LD  $@ (LEVEL=$(if $(LEVEL),$(LEVEL),0))"
	@$(CC) $(CFLAGS) $(PRX_CRT) netprobe.c $(LDFLAGS) -o $@

$(TARGET_SPRX): $(TARGET_ELF)
	@cp $< module.elf
	@$(STRIP) --strip-debug module.elf
	@$(PRXGEN) build module.elf -o module.prx --name netprobe --version 0.1
	@$(PRXGEN) check module.prx
	@$(FSELF) module.prx $@
	@echo "  DONE   $@"
	@ls -lh $@

.PHONY: clean
clean:
	@rm -f netprobe_L*.elf netprobe_L*.sprx module.elf module.prx

.PHONY: help
help:
	@echo "netprobe: make LEVEL=0..5 (0=load only, 5=send/recv HTTP)"
