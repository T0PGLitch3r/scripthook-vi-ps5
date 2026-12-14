# ScriptHook VI PS5 loader payload (also built by CMake: shvi_add_ps5_loader).
# Builds build/shvi_loader.elf with the ps5-payload-sdk toolchain.

PS5_HOST ?= ps5
PS5_PORT ?= 9021

ifndef PS5_PAYLOAD_SDK
    $(error PS5_PAYLOAD_SDK is undefined)
endif
include $(PS5_PAYLOAD_SDK)/toolchain/prospero.mk

BUILD := build
ELF   := $(BUILD)/shvi_loader.elf
JIT   := $(BUILD)/shvi_jit_selftest.elf
PRE   := $(BUILD)/shvi_preflight.elf
MAP   := $(BUILD)/shvi_mapstart.elf
RUN   := $(BUILD)/ScriptHookVI.elf
PROBE := $(BUILD)/shvi_probetramp.elf

CFLAGS := -Wall -Wextra -g -O2 -include klogfile.h

SRCS := main.c proc.c proc_select.c inject.c elfmap.c dynsym.c imgmap.c profile.c hooks.c notify.c target.c \
        scan.c resolve.c targets_ps5.c kcall.c klogfile.c state.c
HDRS := proc.h inject.h elfmap.h dynsym.h imgmap.h profile.h hooks.h detour.h notify.h target.h \
        scan.h resolve.h targets_ps5.h kcall.h klogfile.h state.h ../runtime/game_profile.h

all: $(ELF) $(JIT) $(PRE) $(MAP) $(RUN) $(PROBE)

# detour.c is only referenced by hooks.c (the call-site builders); compile it in for the run payload.
SRCS += detour.c
# The native handler-id check: hooks.c verifies the runtime's native table before it activates the hooks.
SRCS += ../runtime/native_call.c
HDRS += ../runtime/native_call.h

$(ELF): $(SRCS) $(HDRS)
	mkdir -p $(BUILD)
	$(CC) $(CFLAGS) -o $@ $(SRCS)

# Same code, forced into the W^X self-test (the ELF loader passes no argv). Reports by notification.
$(JIT): $(SRCS) $(HDRS)
	mkdir -p $(BUILD)
	$(CC) $(CFLAGS) -DSHVI_FORCE_JIT_SELFTEST -o $@ $(SRCS)

# Same code, forced into the read-only import preflight (no argv from the ELF loader).
$(PRE): $(SRCS) $(HDRS)
	mkdir -p $(BUILD)
	$(CC) $(CFLAGS) -DSHVI_FORCE_PREFLIGHT -o $@ $(SRCS)

# Same code, forced into map-image: map the mod + run shvi_ps5_runtime_start in-game (no hooks).
$(MAP): $(SRCS) $(HDRS)
	mkdir -p $(BUILD)
	$(CC) $(CFLAGS) -DSHVI_FORCE_MAP_IMAGE -o $@ $(SRCS)

# Same code, forced into run: map + start the runtime AND install the in-game hooks + control page.
$(RUN): $(SRCS) $(HDRS)
	mkdir -p $(BUILD)
	$(CC) $(CFLAGS) -DSHVI_FORCE_RUN -o $@ $(SRCS)

# Same code, forced into the read-only tick-trampoline reconnaissance (no argv, leaves no state in-game).
$(PROBE): $(SRCS) $(HDRS)
	mkdir -p $(BUILD)
	$(CC) $(CFLAGS) -DSHVI_FORCE_PROBETRAMP -o $@ $(SRCS)

clean:
	rm -rf $(BUILD)

# Send to the console's ELF loader. Ask the user before every run.
test: $(ELF)
	$(PS5_DEPLOY) -h $(PS5_HOST) -p $(PS5_PORT) $(ELF)

.PHONY: all clean test
