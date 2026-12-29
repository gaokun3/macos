# SPDX-License-Identifier: BSD-3-Clause
# Build Gaokun3SlBounce.efi directly on macOS or Linux using LLVM clang + lld-link.
# Zero EDK2 or gnu-efi dependency.

LLVM_BIN := $(shell if [ -x /opt/homebrew/opt/llvm/bin/clang ]; then echo /opt/homebrew/opt/llvm/bin; else echo /usr/bin; fi)
CLANG    ?= $(LLVM_BIN)/clang
LLD_LINK ?= $(shell command -v lld-link || echo /opt/homebrew/bin/lld-link)

TARGET   := Gaokun3SlBounce.efi
BUILD    ?= ../../.build/efi/slbounce
OBJS     := $(BUILD)/driver.o $(BUILD)/sl.o $(BUILD)/sl_trampoline.o

CFLAGS   := --target=aarch64-unknown-windows \
            -ffreestanding -fno-stack-protector -fno-stack-check -mno-stack-arg-probe \
            -fshort-wchar -fno-builtin -O2 -Wall -Wextra -Werror \
            -std=c11 -I.
ASFLAGS  := --target=aarch64-unknown-windows -c
LDFLAGS  := /subsystem:efi_runtime_driver /entry:EfiDriverEntry \
            /nodefaultlib /dll /driver /base:0 /align:4096 /filealign:512 /nxcompat:no

.PHONY: all clean

all: $(BUILD)/$(TARGET)

$(BUILD):
	mkdir -p $(BUILD)

$(BUILD)/%.o: %.c efi_min.h sl.h sl_bypass.h sl_image.h sl_map.h | $(BUILD)
	$(CLANG) $(CFLAGS) -c $< -o $@

$(BUILD)/sl_trampoline.o: sl_trampoline.S | $(BUILD)
	$(CLANG) $(ASFLAGS) $< -o $@

$(BUILD)/$(TARGET): $(OBJS)
	$(LLD_LINK) $(LDFLAGS) /out:$@ $(OBJS)

clean:
	rm -rf $(BUILD)
