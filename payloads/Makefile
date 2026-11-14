# PS5 payloads built with the PS5 payload SDK (GPL-3.0-or-later toolchain, used from its install
# location; see docs/DEPENDENCIES.md). Output goes to build/ps5/, which is gitignored.
#   make -C payloads            build every payload
include ../config/local.env
export PATH := $(PS5_LLVM_BIN):/opt/homebrew/bin:$(PATH)
CC := $(PS5_PAYLOAD_SDK)/bin/prospero-clang
OUT := ../build/ps5
CFLAGS := -O2 -g -Wall -Wextra -Werror -std=c11
LIFT_TESTS := ../build/lifter-tests

all: $(OUT)/hello.elf $(OUT)/ps.elf $(OUT)/kstuffctl.elf

# Process list, built from the SDK's own sample (used by tools/ps5/up.sh to see what is running).
$(OUT)/ps.elf: $(PS5_PAYLOAD_SDK)/samples/ps/main.c
	@mkdir -p $(OUT)
	$(CC) -O2 -o $@ $< -lkernel_sys

$(OUT)/hello.elf: hello/main.c
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) -o $@ $< -lkernel_sys

# kstuffctl: kstuff paused while our title runs, resumed when it is gone (D-112); port 9112.
$(OUT)/kstuffctl.elf: kstuffctl/main.c
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) -o $@ $< -lkernel_sys -lSceSystemService

# pkginst: one package installed from a payload (D-138); the path in /data/pkg/pkginst.txt; answers in the klog.
$(OUT)/pkginst.elf: pkginst/main.c
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) -o $@ $< -lkernel_sys -lSceSystemService -lSceUserService -lSceIpmi -lSceAppInstUtil   # SceIpmi first

$(OUT)/df.elf: df/main.c
	@mkdir -p $(OUT)
	$(CC) $(CFLAGS) -o $@ $< -lkernel_sys

# liftcheck: the lifted test code and golden results from the Mac run, re-run on the console.
$(OUT)/liftcheck.elf: liftcheck/main.c $(LIFT_TESTS)/lifted.c $(LIFT_TESTS)/cases.h $(LIFT_TESTS)/golden.bin
	@mkdir -p $(OUT)
	$(CC) -O2 -g -std=c11 -ffp-contract=off -mfma -mcx16 -Wall -Wno-unused-function -I ../recomp/rt -I ../tests/lifter -I $(LIFT_TESTS) \
		-DGOLDEN_PATH='"$(abspath $(LIFT_TESTS))/golden.bin"' -o $@ liftcheck/main.c $(LIFT_TESTS)/lifted.c

liftcheck: $(OUT)/liftcheck.elf
.PHONY: all liftcheck
