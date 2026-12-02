#==============================================================================
# PS3 CD Info Plugin - Makefile
#==============================================================================

#------------------------------------------------------------------------------
# 工具链配置
#
# 支持两套工具链：
#   * PS3DK（默认，PS3DK_ROOT 已设置）：官方格式 PRX（e_type=0xffa4），
#     可被 Cobra/官方 VSH 插件加载器加载。用 prx-gen 做后处理。
#   * 经典 PSL1GHT（PS3DK_ROOT 未设置）：旧格式，仅本地兼容用，真机不可加载。
#------------------------------------------------------------------------------
ifdef PS3DK_SDK
  # PS3DK：CI 直接用绝对路径（不做软链），配 Linux gcc16 工具链
  # PS3DEV 由 CI 通过环境变量提供
  PREFIX      := $(PS3DEV)/ppu
  PORTLIBS    := $(PS3DEV)/portlibs/ppu
  SDKINC      := $(PS3DK_SDK)/ppu/include
  SDKLIB      := $(PS3DK_SDK)/ppu/lib
  PRX_CRT     := $(SDKLIB)/lv2-prx-crt.o
  PRX_LD      := $(SDKLIB)/lv2-prx.ld
  PRXGEN      := $(PS3DK_TOOLBIN)/prx-gen
  MAKE_SPRX   := $(PS3DK_TOOLBIN)/make_sprx
  FSELF       := $(PS3DK_TOOLBIN)/fself
  USE_PS3DK   := 1
else
  PREFIX      := /usr/local/ps3dev/ppu
  PORTLIBS    := /usr/local/ps3dev/portlibs/ppu
  PRX_CRT     := $(PREFIX)/powerpc64-ps3-elf/lib/lv2-sprx.o
  FSELF       := fself
  SPRXLINKER  := sprxlinker
  USE_PS3DK   := 0
endif

CC          := $(PREFIX)/bin/ppu-gcc
STRIP       := $(PREFIX)/bin/ppu-strip

#------------------------------------------------------------------------------
# 编译选项
#------------------------------------------------------------------------------
# -fno-asynchronous-unwind-tables: C 代码不需要 .eh_frame 异常展开表，
#   省约 60KB（含其重定位段）；PS3 SPRX 不做 C++ 异常，零风险。
CFLAGS  := -std=c99 -O2 -Wall -Wextra -fno-builtin -ffunction-sections -fdata-sections \
           -fno-exceptions -fno-unwind-tables -fno-asynchronous-unwind-tables
CFLAGS  += -I./include
CFLAGS  += -I$(PREFIX)/include
CFLAGS  += -I$(PORTLIBS)/include
ifeq ($(USE_PS3DK),1)
  CFLAGS  += -I$(SDKINC)
  # sys_net 导入桩符号在 PS3DK 用裸名（netRecv 而非 netRecv_stub）
  CFLAGS  += -DPS3DK_BUILD
  # 安全模式（只解析地址、不写 VSH 内存）：默认关闭，插件才能正常工作。
  # 需要排查 hook 导致的 XMB 崩溃时，用 make ENABLE_SAFE_MODE=1 打开。
  ifeq ($(ENABLE_SAFE_MODE),1)
    CFLAGS += -DPS3DK_SAFE_MODE
  endif
  # 最小存在性探针：1=仅 module_start 日志，2=仅 worker 线程。
  # 用于二分"插件存在/worker/网络初始化"哪一步会让 XMB 卡在开机动画。
  ifneq ($(ENABLE_PROBE_LEVEL),)
    CFLAGS += -DPS3_PROBE_LEVEL=$(ENABLE_PROBE_LEVEL)
    # 4 级探针要跑 hook 只读自检，但绝不能写内存
    ifeq ($(ENABLE_PROBE_LEVEL),4)
      CFLAGS += -DPS3DK_SAFE_MODE
    endif
  endif
  ifeq ($(ENABLE_PROBE_ONLY),1)
    CFLAGS += -DPS3_PROBE_LEVEL=1
  endif
endif

LDFLAGS := -L$(PREFIX)/lib
LDFLAGS += -L$(PORTLIBS)/lib
ifeq ($(USE_PS3DK),1)
  LDFLAGS += -L$(SDKLIB)
endif
LDFLAGS += -nostartfiles
LDFLAGS += -Wl,--gc-sections
# 裸 PolarSSL TLS1.2 客户端（curl 已移除）
LDFLAGS += -lnet -lsysfs -lsysmodule -lpolarssl
ifeq ($(USE_PS3DK),1)
  # PS3DK：用 lv2-prx.specs 去掉默认的 -T lv2.ld，保留重定位(-q)，
  # 用官方 PRX 链接脚本；prx-gen 后处理生成 module_info。
  # specs 会把 lib_lv2 规则换成 -llv2prx %(lib_lv2_executable)，
  # 因此这里不能再显式 -llv2/-llv2prx/-lrt：显式 -llv2 会绕过 specs
  # 拉进 librt.a(pthread.o)，其 __lv2_ppu_thread_create 与 liblv2prx 重复定义。
  # libnet.a 依赖 pthread_*，会拉进 librt.a(pthread.o)，其
  # __lv2_ppu_thread_create/__lv2_thread_exit 与 liblv2prx.a 重复定义。
  # liblv2prx 先出现→链接器采用它（无 TLS 的正确 PRX 版本）。
  LDFLAGS += -B$(SDKLIB)/ -specs=$(SDKLIB)/lv2-prx.specs -Wl,-q -Wl,-T,$(PRX_LD)
  LDFLAGS += -Wl,--allow-multiple-definition
else
  # 经典 PSL1GHT：显式链 liblv2
  LDFLAGS += -llv2
endif

#------------------------------------------------------------------------------
# 源文件和目标
#------------------------------------------------------------------------------
SRC_DIR     := src
INC_DIR     := include
BUILD_DIR   := build

SOURCES     := $(SRC_DIR)/main.c \
               $(SRC_DIR)/amg_server.c \
               $(SRC_DIR)/amg_patch.c \
               $(SRC_DIR)/hook_net.c \
               $(SRC_DIR)/toc_reader.c \
               $(SRC_DIR)/musicbrainz.c \
               $(SRC_DIR)/formatter.c \
               $(SRC_DIR)/amg_response.c \
               $(SRC_DIR)/debug.c \

OBJECTS     := $(patsubst $(SRC_DIR)/%.c,$(BUILD_DIR)/%.o,$(SOURCES))
DEPENDS     := $(OBJECTS:.o=.d)

TARGET_ELF  := ps3_cd_info_plugin.elf
TARGET_SPRX := ps3_cd_info_plugin.sprx

#------------------------------------------------------------------------------
# 默认目标
#------------------------------------------------------------------------------
.PHONY: all
all: $(TARGET_SPRX)

#------------------------------------------------------------------------------
# 编译规则
#------------------------------------------------------------------------------

# 创建build目录
$(BUILD_DIR):
	@mkdir -p $(BUILD_DIR)

# 编译.c -> .o (生成依赖文件)
$(BUILD_DIR)/%.o: $(SRC_DIR)/%.c | $(BUILD_DIR)
	@echo "  CC      $<"
	@$(CC) $(CFLAGS) -MMD -MP -c $< -o $@

# 链接.o -> .elf
ifeq ($(USE_PS3DK),1)
$(TARGET_ELF): $(OBJECTS)
	@echo "  LD      $@ (PS3DK, unstripped with relocations)"
	@$(CC) $(CFLAGS) $(PRX_CRT) $(OBJECTS) $(LDFLAGS) -o $@
	@echo "  SIZE    $@"
	@ls -lh $@
else
$(TARGET_ELF): $(OBJECTS)
	@echo "  LD      $@"
	@$(CC) $(CFLAGS) $(PRX_CRT) $(OBJECTS) -Wl,-e,_ps3_cd_info_start $(LDFLAGS) -o $@
	@echo "  STRIP   $@"
	@$(STRIP) --strip-debug $@
	@echo "  PRX     $@"
	@$(SPRXLINKER) $@
	@echo "  SIZE    $@"
	@ls -lh $@
endif

# 转换.elf -> .sprx
ifeq ($(USE_PS3DK),1)
$(TARGET_SPRX): $(TARGET_ELF)
	# 调试符号约 800KB，对 prx-gen/fSELF 无用。在副本上 strip，
	# 保留原始 $(TARGET_ELF) 供 CI 上传（带符号便于真机崩溃分析）。
	@echo "  STRIP   module.elf (debug symbols only)"
	@cp $< module.elf
	@$(STRIP) --strip-debug module.elf
	@echo "  PRXGEN  module.elf -> module.prx"
	@$(PRXGEN) build module.elf -o module.prx --name ps3_cd_info --version 0.13
	@echo "  CHECK   module.prx"
	@$(PRXGEN) check module.prx
	@echo "  SPRX    $@ (fSELF, attr=0x8000, Cobra-loadable)"
	@$(FSELF) module.prx $@
	@echo "  DONE    $@"
	@ls -lh $@
else
$(TARGET_SPRX): $(TARGET_ELF)
	@echo "  FSELF   $@"
	@$(FSELF) $(TARGET_ELF) $@
	@echo "  DONE    $@"
	@ls -lh $@
endif

#------------------------------------------------------------------------------
# 清理
#------------------------------------------------------------------------------
.PHONY: clean
clean:
	@echo "  CLEAN"
	@rm -rf $(BUILD_DIR) $(TARGET_ELF) $(TARGET_SPRX) module.elf module.prx

.PHONY: distclean
distclean: clean
	@rm -f *~ $(SRC_DIR)/*~ $(INC_DIR)/*~

#------------------------------------------------------------------------------
# 调试信息
#------------------------------------------------------------------------------
.PHONY: info
info:
	@echo "Project: PS3 CD Info Plugin"
	@echo "Sources: $(SOURCES)"
	@echo "Objects: $(OBJECTS)"
	@echo "Target:  $(TARGET_SPRX)"

#------------------------------------------------------------------------------
# 包含依赖文件
#------------------------------------------------------------------------------
-include $(DEPENDS)

#------------------------------------------------------------------------------
# 帮助信息
#------------------------------------------------------------------------------
.PHONY: help
help:
	@echo "PS3 CD Info Plugin Makefile"
	@echo ""
	@echo "Targets:"
	@echo "  all        - Build .sprx (default)"
	@echo "  clean      - Remove build files"
	@echo "  distclean  - Remove all generated files"
	@echo "  info       - Show build configuration"
	@echo "  help       - Show this help"
