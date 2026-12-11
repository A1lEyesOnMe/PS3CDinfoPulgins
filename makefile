# Official SDK 4.75 only. Requires Windows PowerShell and the local SDK.
POWERSHELL ?= powershell.exe
AMG_LOOKUP_MODE ?= 0
ENABLE_PROBE_LEVEL ?= 0
BUILD_ARGS = -LookupMode $(AMG_LOOKUP_MODE) -ProbeLevel $(ENABLE_PROBE_LEVEL)
ifeq ($(ENABLE_SAFE_MODE),1)
BUILD_ARGS += -SafeMode
endif
ifeq ($(AMG_ENABLE_COVER),1)
BUILD_ARGS += -EnableCover
endif
ifeq ($(AMG_ENABLE_EXTRA_SLOTS),1)
BUILD_ARGS += -EnableExtraSlots
endif
ifeq ($(ENABLE_COBRA_THREAD),1)
BUILD_ARGS += -CobraThread
endif
ifeq ($(ENABLE_PROBE_ONLY),1)
BUILD_ARGS = -ProbeLevel 1
endif
.PHONY: all help info clean distclean
all:
	$(POWERSHELL) -NoProfile -ExecutionPolicy Bypass -File tools/build_plugin_official.ps1 $(BUILD_ARGS)
info help:
	@echo Official SDK 4.75; maintained sources: src/ and include/
	@echo Build: powershell.exe -File tools/build_plugin_official.ps1 -LookupMode 3
	@echo Output: build_official/ps3_cd_info_plugin_official.sprx
clean distclean:
	@echo No automatic deletion. Review build_official/ and _ab/ before manual cleanup.
