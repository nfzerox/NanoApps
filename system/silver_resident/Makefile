# Resident Silver hook module — a relocatable .hbapp. The boot stub
# (system/disk_bootstrap) loads it into its own OS-heap block once per boot, so
# it owns no fixed DRAM (0x0910xxxx-0x094xxxxx is all live OS heap). Its .bss
# (trampolines, vtable copies, trace ring, shared app state) is part of that
# block; the stub zeroes it before calling payload_entry.
APP_NAME := silver_resident
SRCS     := silver_resident.c bluetooth_fix.c dock_fix.c earpods.c ../../sdk/hb_app_catalog.c \
            bt_serial.c bt_link.c bt_rfcomm.c bt_sdp.c
RELOC    := 1
EXTRA_CFLAGS += -DHB_RAWMSG_TRACE
ifeq ($(COVERFLOW),1)
# Match hb_app.mk's default root even if the environment exports BUILD.
# Keep the opt-in image separate under an explicit command-line root too.
ifeq ($(origin BUILD),command line)
override BUILD := $(BUILD)/coverflow
else
override BUILD := build/coverflow
endif
CF_DIR := ../../extensions/coverflow
CHECK_NO_THUMB_FP ?= 1
CF_LIB := $(abspath $(CF_DIR)/build/libcoverflow.a)
EXTRA_CFLAGS += -DHB_COVERFLOW -I$(CF_DIR)/src
CF_BYTES := $(abspath $(CF_DIR)/build/host-screen-bytes.inc)
EXTRA_CFLAGS += -DHB_HOST_SCREEN_BYTES='"$(CF_BYTES)"'
endif
include ../../sdk/hb_app.mk
ifeq ($(COVERFLOW),1)
LDLIBS := $(CF_LIB) $(LDLIBS)
.PHONY: coverflow-slot check-coverflow-slot
check-coverflow-slot: coverflow-slot
	$(PYTHON) $(CF_DIR)/tests/check_packed_query.py "$(BUILD)"
	$(PYTHON) $(CF_DIR)/tests/check_covered_app.py "$(BUILD)"
coverflow-slot: $(BUILD)/$(APP_NAME).hbapp
	$(PYTHON) ../../tools/check_no_thumb_fp.py $(BUILD)/$(APP_NAME).reloc.elf
	$(PYTHON) ../../tools/wrap_resident_slot.py $< $(BUILD)/resident.hbapp
# Headers included only by the resident (e.g. music_history.h) do not
# change the page archive. They must still invalidate both resident links.
CF_HEADERS := $(wildcard $(CF_DIR)/src/*.h)
$(BUILD)/$(APP_NAME).reloc.elf $(BUILD)/$(APP_NAME).elf: $(CF_BYTES) $(CF_LIB) $(CF_HEADERS) Makefile
.PHONY: cf-library-dependencies
$(CF_LIB): cf-library-dependencies
	$(MAKE) -C $(CF_DIR) BUILD=build build/libcoverflow.a PYTHON="$(PYTHON)"
.PHONY: cf-screen-dependencies
$(CF_BYTES): cf-screen-dependencies
	$(MAKE) -C $(CF_DIR) BUILD=build build/host-screen-bytes.inc PYTHON="$(PYTHON)"
endif
