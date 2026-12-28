# PlayStation Vita bare-metal Android bootloader
#
# Needs VitaSDK (arm-vita-eabi-gcc) with xerpi's vita-libbaremetal installed
# into it (headers in $VITASDK/arm-vita-eabi/include/baremetal,
# libbaremetal.a), and libfdt from the LineageOS tree (external/dtc).

TARGET	= vita-android-bootloader
SRCDIR	= src
INCDIR	= include
LIBFDT	?= ../../../../external/dtc/libfdt
LIBFDT_OBJS = $(addprefix libfdt/,fdt.o fdt_ro.o fdt_rw.o fdt_wip.o fdt_strerror.o fdt_sw.o)
OBJS	= start.o main.o display_boot.o hdmi_mirror.o libc_extra.o exfat.o exfat_fsck.o msif_pio.o sd_pio.o $(LIBFDT_OBJS)

PREFIX	= arm-vita-eabi
CC	= $(PREFIX)-gcc
AS	= $(PREFIX)-as
OBJCOPY	= $(PREFIX)-objcopy
CFLAGS	= -I$(INCDIR) -I$(LIBFDT) -mcpu=cortex-a9 -mthumb-interwork \
	  -mno-unaligned-access -O2 -g3 -Wall -Wno-unused-const-variable \
	  -ffreestanding -fno-tree-loop-distribute-patterns
LDFLAGS	= -T linker.ld -nostartfiles -nostdlib -lbaremetal -lgcc
ASFLAGS	=
DEPS	= $(OBJS:.o=.d)

all: $(TARGET).bin

%.bin: %.elf
	$(OBJCOPY) -S -O binary $^ $@

$(TARGET).elf: $(OBJS)
	$(CC) $(CFLAGS) $^ -o $@ $(LDFLAGS)

%.o: $(SRCDIR)/%.c
	$(CC) $(CFLAGS) -MMD -MP -c $< -o $@

%.o: $(SRCDIR)/%.s
	$(CC) $(ASFLAGS) -MMD -MP -c $< -o $@

libfdt/%.o: $(LIBFDT)/%.c
	@mkdir -p libfdt
	$(CC) $(CFLAGS) -MMD -MP -c $< -o $@

.PHONY: clean send

clean:
	@rm -f $(TARGET).bin $(TARGET).elf $(OBJS) $(DEPS)
	@rm -rf libfdt

send: $(TARGET).bin
	curl -T $(TARGET).bin ftp://$(PSVITAIP):1337/ux0:/baremetal/payload.bin
	@echo "Sent."

-include $(DEPS)
