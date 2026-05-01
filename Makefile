# SPDX-License-Identifier: Apache-2.0
#------------------------------------------------------------------------------
# 3DS dual-entry FIRM build (ARM9 + ARM11)
# - ARM9 : source/
# - ARM11: source11/
# - .c / .s / .S are all built via GCC driver
#------------------------------------------------------------------------------

ifeq ($(strip $(DEVKITARM)),)
$(error "Please set DEVKITARM in your environment.")
endif

include $(DEVKITARM)/base_tools

TARGET      := 3dsImageCreator
BUILD       := build

ARM9_SRC    := source
ARM11_SRC   := source11

FIRMTOOL    ?= C:/Users/$(shell whoami)/AppData/Local/Programs/Python/Python314/Scripts/firmtool.exe

# Load / entry addresses
ARM9_LOADADDR   := 0x08010000
ARM11_LOADADDR  := 0x1FF80000
ARM9_ENTRY      := $(ARM9_LOADADDR)
ARM11_ENTRY     := $(ARM11_LOADADDR)

INCLUDES    := -Iinclude -Ifatfs

# ARM architecture flags
ARM9_ARCH   := -marm -march=armv5te -mtune=arm946e-s
ARM11_ARCH  := -marm -march=armv6k -mtune=mpcore

COMMON_CFLAGS := \
	-O2 \
	-Wall -Wextra \
	-fno-builtin \
	-ffreestanding \
	-fdata-sections -ffunction-sections \
	$(INCLUDES)

DEBUG ?= 0
ifeq ($(strip $(DEBUG)),1)
COMMON_CFLAGS += -DDUMP3DS_ENABLE_DIAGNOSTIC_REPORT=1
endif

COMMON_LDFLAGS := \
	-nostdlib -nostartfiles -nodefaultlibs \
	-Wl,--gc-sections \
	-Wl,--no-warn-rwx-segments

ARM9_CFLAGS   := $(ARM9_ARCH)  $(COMMON_CFLAGS)
ARM11_CFLAGS  := $(ARM11_ARCH) $(COMMON_CFLAGS)

ARM9_LDFLAGS  := $(ARM9_ARCH)  $(COMMON_LDFLAGS) -T$(ARM9_SRC)/link.ld  -Wl,-Map,$(BUILD)/arm9.map
ARM11_LDFLAGS := $(ARM11_ARCH) $(COMMON_LDFLAGS) -T$(ARM11_SRC)/link.ld -Wl,-Map,$(BUILD)/arm11.map

#------------------------------------------------------------------------------
# Recursive wildcard helper
#------------------------------------------------------------------------------
rwildcard = $(foreach d,$(wildcard $(1)/*),$(call rwildcard,$(d),$(2)) $(filter $(subst *,%,$(2)),$(d)))

#------------------------------------------------------------------------------
# Source files
#------------------------------------------------------------------------------
ARM9_C_FILES  := \
	$(call rwildcard,$(ARM9_SRC),*.c) \
	$(call rwildcard,fatfs,*.c)
ARM9_S_FILES  := $(call rwildcard,$(ARM9_SRC),*.s)
ARM9_SS_FILES := $(call rwildcard,$(ARM9_SRC),*.S)

ARM11_C_FILES  := $(call rwildcard,$(ARM11_SRC),*.c)
ARM11_S_FILES  := $(call rwildcard,$(ARM11_SRC),*.s)
ARM11_SS_FILES := $(call rwildcard,$(ARM11_SRC),*.S)

ARM9_OBJS := \
	$(patsubst %.c,$(BUILD)/%.o,$(ARM9_C_FILES)) \
	$(patsubst %.s,$(BUILD)/%.o,$(ARM9_S_FILES)) \
	$(patsubst %.S,$(BUILD)/%.o,$(ARM9_SS_FILES))

ARM11_OBJS := \
	$(patsubst %.c,$(BUILD)/%.o,$(ARM11_C_FILES)) \
	$(patsubst %.s,$(BUILD)/%.o,$(ARM11_S_FILES)) \
	$(patsubst %.S,$(BUILD)/%.o,$(ARM11_SS_FILES))

DEPS := $(ARM9_OBJS:.o=.d) $(ARM11_OBJS:.o=.d)

#------------------------------------------------------------------------------
# Phony
#------------------------------------------------------------------------------
.PHONY: all clean print-vars

all: $(TARGET).firm

print-vars:
	@echo DEVKITARM=$(DEVKITARM)
	@echo FIRMTOOL=$(FIRMTOOL)
	@echo ARM9_C_FILES=$(ARM9_C_FILES)
	@echo ARM9_S_FILES=$(ARM9_S_FILES)
	@echo ARM11_C_FILES=$(ARM11_C_FILES)
	@echo ARM11_S_FILES=$(ARM11_S_FILES)
	@echo DEBUG=$(DEBUG)

#------------------------------------------------------------------------------
# Final FIRM
#------------------------------------------------------------------------------
$(TARGET).firm: $(BUILD)/arm9.bin $(BUILD)/arm11.bin
	$(FIRMTOOL) build $@ \
		-D $(BUILD)/arm9.bin $(BUILD)/arm11.bin \
		-A $(ARM9_LOADADDR) $(ARM11_LOADADDR) \
		-n $(ARM9_ENTRY) \
		-e $(ARM11_ENTRY) \
		-C NDMA XDMA

#------------------------------------------------------------------------------
# Link
#------------------------------------------------------------------------------
$(BUILD)/arm9.elf: $(ARM9_OBJS)
	@mkdir -p $(dir $@)
	$(CC) $(ARM9_OBJS) $(ARM9_LDFLAGS) -Wl,--start-group -lc -lgcc -Wl,--end-group -o $@

$(BUILD)/arm11.elf: $(ARM11_OBJS)
	@mkdir -p $(dir $@)
	$(CC) $(ARM11_OBJS) $(ARM11_LDFLAGS) -Wl,--start-group -lc -lgcc -Wl,--end-group -o $@

#------------------------------------------------------------------------------
# Binary conversion
#------------------------------------------------------------------------------
$(BUILD)/arm9.bin: $(BUILD)/arm9.elf
	$(OBJCOPY) -O binary $< $@

$(BUILD)/arm11.bin: $(BUILD)/arm11.elf
	$(OBJCOPY) -O binary $< $@

#------------------------------------------------------------------------------
# ARM9 compile rules
# IMPORTANT: .s/.S are compiled with GCC driver, not $(AS)
#------------------------------------------------------------------------------
$(BUILD)/$(ARM9_SRC)/%.o: $(ARM9_SRC)/%.c
	@mkdir -p $(dir $@)
	$(CC) $(ARM9_CFLAGS) -MMD -MP -c $< -o $@

$(BUILD)/$(ARM9_SRC)/%.o: $(ARM9_SRC)/%.s
	@mkdir -p $(dir $@)
	$(CC) $(ARM9_CFLAGS) -MMD -MP -c $< -o $@

$(BUILD)/$(ARM9_SRC)/%.o: $(ARM9_SRC)/%.S
	@mkdir -p $(dir $@)
	$(CC) $(ARM9_CFLAGS) -MMD -MP -c $< -o $@

#------------------------------------------------------------------------------
# FatFs compile rules (ARM9)
#------------------------------------------------------------------------------
$(BUILD)/fatfs/%.o: fatfs/%.c
	@mkdir -p $(dir $@)
	$(CC) $(ARM9_CFLAGS) -MMD -MP -c $< -o $@

#------------------------------------------------------------------------------
# ARM11 compile rules
#------------------------------------------------------------------------------
$(BUILD)/$(ARM11_SRC)/%.o: $(ARM11_SRC)/%.c
	@mkdir -p $(dir $@)
	$(CC) $(ARM11_CFLAGS) -MMD -MP -c $< -o $@

$(BUILD)/$(ARM11_SRC)/%.o: $(ARM11_SRC)/%.s
	@mkdir -p $(dir $@)
	$(CC) $(ARM11_CFLAGS) -MMD -MP -c $< -o $@

$(BUILD)/$(ARM11_SRC)/%.o: $(ARM11_SRC)/%.S
	@mkdir -p $(dir $@)
	$(CC) $(ARM11_CFLAGS) -MMD -MP -c $< -o $@

#------------------------------------------------------------------------------
# Clean
#------------------------------------------------------------------------------
clean:
	rm -rf $(BUILD) $(TARGET).firm

-include $(DEPS)