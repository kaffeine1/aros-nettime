# Copyright (c) 2026 Michele Dipace <michele.dipace@kaffeine.net>
# SPDX-License-Identifier: GPL-3.0-or-later
#
# NetTime for the three AROS lanes, and for the host to run the tests.
#
#   make                 the host build, which only says what it would set
#   make test            the host build's self-test
#   make aarch64 AARCH64_SYSROOT=<AROS raspi-aarch64 tree>/Developer
#   make x86_64 X86_64_TOOLCHAIN=<dir> X86_64_SDK=<AROS>/Development
#   make i386 I386_TOOLCHAIN=<dir> I386_SDK=<AROS One>/Development
#
# An AROS binary must match the system that runs it: build x86_64 against
# the SDK of that line of AROS, and i386 against the AROS One SDK.

BUILD ?= build
CFLAGS ?= -Wall -Wextra -O2
SRC := nettime.c

# AROS aarch64 (Raspberry Pi): the compiler's own specs and the sysroot of an
# AROS raspi-aarch64 build. x18 belongs to the system; the loader refuses
# COMMON symbols.
AARCH64_CC ?= aarch64-aros-gcc
AARCH64_SYSROOT ?=
AARCH64_CFLAGS := -ffixed-x18 -fno-common

# AROS x86_64 (ABIv11). The loader refuses a .got section, and byte 8 of the
# ELF header carries the ABI version. aros_autoinit.c replaces the startup
# loop that opens the libraries, which GCC 10 miscompiles on this ABI.
X86_64_TOOLCHAIN ?=
X86_64_SDK ?=
X86_64_GCC ?= $(X86_64_TOOLCHAIN)/lib/gcc/x86_64-aros/10.5.0
X86_64_CFLAGS := -mcmodel=large -fno-asynchronous-unwind-tables \
	-fno-unwind-tables -fno-reorder-blocks-and-partition

# AROS i386 (ABIv0). The debug sections of the SDK's libraries go.
I386_TOOLCHAIN ?=
I386_SDK ?=
I386_GCC ?= $(I386_SDK)/lib/gcc/i386-aros/6.5.0

# Libraries and headers of an SDK used without the compiler's specs.
sdk_cppflags = -D__AROS__ -nostdinc -isystem "$(2)/include" \
	-isystem "$(2)/include-fixed" -I"$(1)/include/aros/posixc" \
	-I"$(1)/include/aros/stdc" -I"$(1)/include"
sdk_ldflags = -nostdlib -L"$(1)/lib" -L"$(2)" "$(1)/lib/startup.o"
SDK_LIBS := -lautoinit -lcrtprog -lcrt -lstdlib -lstdc.static -lamiga -laros \
	-ldos -lexec -lutility -lgcc -lautoinit -lamiga

# Every AROS binary carries its version string and opens no posixc.library
# (a program that opens it loses about 160 KB of memory when it ends).
define check_aros
	@strings "$(1)" | grep -q '^\$$VER: NetTime ' || \
		{ echo "$(1): no version string" >&2; rm -f "$(1)"; exit 1; }
	@! strings "$(1)" | grep -q 'posixc\.library' || \
		{ echo "$(1): opens posixc.library" >&2; rm -f "$(1)"; exit 1; }
endef

.PHONY: all test aarch64 x86_64 i386 clean

all: $(BUILD)/host/NetTime

test: $(BUILD)/host/NetTime
	$(BUILD)/host/NetTime SELFTEST

$(BUILD)/host/NetTime: $(SRC)
	mkdir -p "$(dir $@)"
	$(CC) $(CFLAGS) -o "$@" $(SRC)

aarch64: $(BUILD)/aarch64/NetTime
$(BUILD)/aarch64/NetTime: $(SRC)
	@test -n "$(AARCH64_SYSROOT)" || { echo "set AARCH64_SYSROOT" >&2; exit 1; }
	mkdir -p "$(dir $@)"
	$(AARCH64_CC) --sysroot="$(AARCH64_SYSROOT)" $(CFLAGS) $(AARCH64_CFLAGS) \
		-o "$@" $(SRC)
	$(call check_aros,$@)

x86_64: $(BUILD)/x86_64/NetTime
$(BUILD)/x86_64/NetTime: $(SRC) aros_autoinit.c
	@test -n "$(X86_64_TOOLCHAIN)" -a -n "$(X86_64_SDK)" || \
		{ echo "set X86_64_TOOLCHAIN and X86_64_SDK" >&2; exit 1; }
	mkdir -p "$(dir $@)"
	$(X86_64_TOOLCHAIN)/x86_64-aros-gcc \
		$(call sdk_cppflags,$(X86_64_SDK),$(X86_64_GCC)) \
		$(CFLAGS) $(X86_64_CFLAGS) \
		$(call sdk_ldflags,$(X86_64_SDK),$(X86_64_GCC)) \
		-o "$@" $(SRC) aros_autoinit.c $(SDK_LIBS)
	$(X86_64_TOOLCHAIN)/x86_64-aros-objcopy -R .got --strip-debug "$@"
	printf '\013' | dd of="$@" bs=1 seek=8 conv=notrunc 2>/dev/null
	$(call check_aros,$@)

i386: $(BUILD)/i386/NetTime
$(BUILD)/i386/NetTime: $(SRC)
	@test -n "$(I386_TOOLCHAIN)" -a -n "$(I386_SDK)" || \
		{ echo "set I386_TOOLCHAIN and I386_SDK" >&2; exit 1; }
	mkdir -p "$(dir $@)"
	$(I386_TOOLCHAIN)/i386-aros-gcc \
		$(call sdk_cppflags,$(I386_SDK),$(I386_GCC)) $(CFLAGS) \
		$(call sdk_ldflags,$(I386_SDK),$(I386_GCC)) \
		-o "$@" $(SRC) $(SDK_LIBS)
	$(I386_TOOLCHAIN)/i386-aros-objcopy --strip-debug "$@"
	$(call check_aros,$@)

clean:
	rm -rf "$(BUILD)"
