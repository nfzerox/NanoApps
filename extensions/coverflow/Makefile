CC ?= cc
PYTHON ?= python3
SILVERUTIL_SRC := ../../tools/dependencies/silverutil
SILVERUTIL ?= $(SILVERUTIL_SRC)/target/release/silverutil
ARM_PREFIX ?= arm-none-eabi-
SDK := ../../sdk
BUILD := build
C_WARN := -std=c11 -Wall -Wextra -Werror
ARM_FLAGS := $(C_WARN) -Os -mcpu=cortex-a8 -mthumb -mfloat-abi=soft -ffreestanding \
             -fno-strict-aliasing -fno-builtin -ffunction-sections -fdata-sections \
             -fno-pic -fno-jump-tables -fno-common -mword-relocations
MODULES := flow_core pose track_window view music_host music_notice music_watch music_retry hb_silver_timer
OBJECTS := $(addprefix $(BUILD)/,$(addsuffix .o,$(MODULES)))
TESTS := core pose window catalog query card host text-pixels

.PHONY: all check screen verify
all: $(BUILD)/libcoverflow.a screen
# Finish generating shared inputs before the resident submake reads them.
verify: all check
	$(MAKE) -C ../../system/silver_resident COVERFLOW=1 check-coverflow-slot PYTHON="$(PYTHON)"

screen: $(BUILD)/coverflow-screen.bin $(BUILD)/host-screens.bin
$(SILVERUTIL_SRC)/target/release/silverutil: $(SILVERUTIL_SRC)/Cargo.lock $(SILVERUTIL_SRC)/Cargo.toml $(SILVERUTIL_SRC)/src/cli/Cargo.toml $(wildcard $(SILVERUTIL_SRC)/src/*.rs $(SILVERUTIL_SRC)/src/cli/src/*.rs)
	cargo build --release --locked --manifest-path $(SILVERUTIL_SRC)/Cargo.toml --target-dir $(SILVERUTIL_SRC)/target -p silverutil
$(BUILD)/coverflow-screen.bin: $(wildcard screen/*.yaml) $(SILVERUTIL) | $(BUILD)
	$(SILVERUTIL) create screen $@
$(BUILD)/host-screens.bin: tools/build_host_screens.py $(wildcard screen/*.yaml ../../tools/screens/*.yaml) $(SILVERUTIL) | $(BUILD)
	$(PYTHON) $< $(SILVERUTIL) $@ ../../tools/screens screen
$(BUILD)/host-screen-bytes.inc: $(BUILD)/host-screens.bin
	$(PYTHON) -c 'from pathlib import Path; import sys; data = Path(sys.argv[1]).read_bytes(); Path(sys.argv[2]).write_text("".join(", ".join(map(str, data[i:i+16])) + ",\n" for i in range(0, len(data), 16)))' $< $@
$(BUILD)/standard-screen.bin: $(wildcard ../../tools/screens/*.yaml) $(SILVERUTIL) | $(BUILD)
	$(SILVERUTIL) create ../../tools/screens $@

check: $(addprefix $(BUILD)/test-,$(TESTS)) screen $(BUILD)/standard-screen.bin $(BUILD)/test-screen-registration $(BUILD)/old-screen.pack
	$(PYTHON) tests/check_screen.py $(BUILD)/coverflow-screen.bin $(BUILD)/standard-screen.bin $(BUILD)/host-screens.bin
	@set -e; for name in $(TESTS); do $(BUILD)/test-$$name; done
	$(BUILD)/test-screen-registration $(BUILD)/old-screen.pack $(BUILD)/host-screens.bin old-first
	$(BUILD)/test-screen-registration $(BUILD)/old-screen.pack $(BUILD)/host-screens.bin empty-first

$(BUILD)/test-screen-registration: tests/test_screen_registration.c $(SDK)/hb_app_bundle.c $(wildcard $(SDK)/*.h) $(BUILD)/host-screen-bytes.inc Makefile
	$(CC) $(CFLAGS) $(C_WARN) -Wno-unused-parameter -UNDEBUG -I$(SDK) -DHB_HOST_SCREEN_BYTES='"$(abspath $(BUILD)/host-screen-bytes.inc)"' $(filter %.c,$^) $(LDFLAGS) -o $@
$(BUILD)/old-screen.pack: $(BUILD)/standard-screen.bin ../../tools/mkapp.py Makefile
	$(PYTHON) ../../tools/mkapp.py bundle $(BUILD)/old-screen.app --id 0x10000001 --kind 1 --sbid hb.old --label-id 0x10000001 --label-tag 0x48426170 --label-text Old --screen-id 0x0dad8002 --layout-id 0x0dad8001 --screen-tag 0x48425344 --screen $<
	$(PYTHON) ../../tools/mkapp.py pack $@ $(BUILD)/old-screen.app

$(BUILD):
	mkdir -p $@
$(BUILD)/ui_assets.h: tools/gen_ui_assets.py | $(BUILD)
	$(PYTHON) $< $@
$(BUILD)/view.o: $(BUILD)/ui_assets.h
$(BUILD)/%.o: src/%.c Makefile | $(BUILD)
	$(ARM_PREFIX)gcc $(ARM_FLAGS) -I$(SDK) -I$(SDK)/freestanding -I$(BUILD) -include src/memchr_shim.h -DHB_LV_RELOC -MMD -MP -c $< -o $@
$(BUILD)/libcoverflow.a: $(OBJECTS)
	# An update in place preserves old member order and removed modules.
	$(RM) $@.tmp
	$(ARM_PREFIX)ar rcsD $@.tmp $^
	mv $@.tmp $@
-include $(OBJECTS:.o=.d)

$(BUILD)/test-text-pixels: tests/test_text_pixels.c
$(BUILD)/test-host: src/music_watch.c src/music_retry.c tests/test_music_host.c src/music_host.c src/music_notice.c src/pose.c $(SDK)/hb_silver_history_state.h
$(BUILD)/test-core: tests/test_coverflow_core.c src/flow_core.c
$(BUILD)/test-pose: tests/test_coverflow_pose_v7.c src/pose.c
$(BUILD)/test-window: tests/test_coverflow_track_window.c src/track_window.c
$(BUILD)/test-catalog: tests/test_coverflow_catalog.c src/track_window.c
$(BUILD)/test-query: tests/test_music_query.c
$(BUILD)/test-card: tests/test_album_card.c src/album_card.c src/flow_core.c
$(BUILD)/test-catalog: CPPFLAGS += -DCF_HOST_TEST
$(addprefix $(BUILD)/test-,$(TESTS)): $(wildcard src/*.h) Makefile | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(C_WARN) -UNDEBUG -I$(SDK) -Isrc $(filter %.c,$^) $(LDFLAGS) -lm -o $@

# Link every page callback against the actual SDK. The ELF is a link check.
SDK_MODULES := hb_time hb_touch_mb hb_touch hb_shared hb_accel hb_heap hb_blob_mem hb_silver_gfx hb_silver_app hb_fs gl
SDK_OBJECTS := $(addprefix $(BUILD)/sdk/,$(addsuffix .o,$(SDK_MODULES)))
comma := ,
PAGE_ROOTS := cf_music_retry_bind cf_music_retry_fired cf_music_retry_unbind cf_music_read_posture cf_music_navigation_retry cf_music_navigation_changed cf_music_motion cf_music_view_attach cf_music_view_tick cf_music_view_frame cf_music_view_lost cf_music_removed
all: $(BUILD)/page-link.elf
$(BUILD)/sdk/%.o: $(SDK)/%.c Makefile
	@mkdir -p $(dir $@)
	$(ARM_PREFIX)gcc $(filter-out -Werror,$(ARM_FLAGS)) -I$(SDK) -I$(SDK)/freestanding -MMD -MP -c $< -o $@
-include $(SDK_OBJECTS:.o=.d)
$(BUILD)/page-link.elf: $(BUILD)/libcoverflow.a $(SDK_OBJECTS)
	$(ARM_PREFIX)gcc -mcpu=cortex-a8 -mthumb -mfloat-abi=soft -nostdlib -Wl,--gc-sections,--no-undefined,--build-id=none,-e,cf_page_begin $(addprefix -Wl$(comma)-u$(comma),$(PAGE_ROOTS)) $^ -lgcc -o $@
	$(PYTHON) ../../tools/check_no_thumb_fp.py $@
