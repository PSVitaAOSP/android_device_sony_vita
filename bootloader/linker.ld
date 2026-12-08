OUTPUT_FORMAT("elf32-littlearm", "elf32-littlearm", "elf32-littlearm")
OUTPUT_ARCH(arm)

ENTRY(_start)

SECTIONS
{
	. = 0x40300000;
	.text : {
		*(.text)
		*(.text*)
	}

	.data ALIGN(4) : {
		_data_start = .;
		*(.data)
		. = ALIGN(4);
		_data_end = .;
	}

	.bss ALIGN(4) (NOLOAD) : {
		_bss_start = .;
		*(.bss)
		. = ALIGN(4);
		_bss_end = .;
	}
}

/* The loader's handoff follows the payload at +0x100000 (handoff.h VITA_HANDOFF_OFFSET),
 * what a restart keeps (main.c WARM_SAVE) at +0xF0000 */
ASSERT(_bss_end <= 0x403F0000, "the boot loader's .bss reaches WARM_SAVE at 0x403F0000")
/* .data after struct warm_save's 0x12C-byte header */
ASSERT(_data_end - _data_start <= 0xF000 - 0x200, "the boot loader's .data does not fit WARM_SAVE")
