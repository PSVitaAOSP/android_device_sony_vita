	.cpu cortex-a9
	.fpu neon
	.align 4
	.code 32

	.text

	.global _start

# r0 = Sysroot buffer paddr (the loader). r1 and r2 = WARM_MAGIC and the reason when Linux
# returns here, RESUME_MAGIC after a restart (resume_entry, main.c); MMU and caches off
_start:
	# Disable interrupts and enter System mode
	cpsid aif, #0x1F

	# Get CPU ID
	mrc p15, 0, r4, c0, c0, 5
	ands r4, r4, #0xF

	# VFP and NEON on: the compiler vectorises (libbaremetal's DSI clock setup).
	# The Vita OS leaves them on; Linux leaves FPEXC.EN clear (lazy VFP
	# switching), and the first NEON instruction is an undefined one (tbk131).
	mrc p15, 0, r5, c1, c0, 2
	orr r5, r5, #(0xF << 20)
	mcr p15, 0, r5, c1, c0, 2
	isb
	mov r5, #0x40000000
	vmsr fpexc, r5

	# Exceptions to the vectors below, in ARM state: with SCTLR.V set, as
	# Linux leaves it, they go to the high vectors, nothing with the MMU off
	mrc p15, 0, r5, c1, c0, 0
	bic r5, r5, #(1 << 13)
	bic r5, r5, #(1 << 30)
	mcr p15, 0, r5, c1, c0, 0
	ldr r5, =vectors
	mcr p15, 0, r5, c12, c0, 0
	isb

	# Setup the SP below the secondary CPUs' wait slots at the end of
	# the scratchpad (0x7F00-0x7F0F, see cpu123_wait)
	mov sp, #0x00007F00
	sub sp, r4, lsl #13

	# Jump to the C code
	b main

# A restart comes back here on every core: Sony's resume trampoline, after the soft reset
# (main.c, restart_through_resume), calls the context's function with the MMU on through
# this boot loader's identity table. As the Vita-side loader's bootstrap does: every core's
# L1 written back and its MMU and caches off, the PL310 emptied, then _start with the
# restart's magic.
	.global resume_entry
	.type resume_entry, %function
resume_entry:
	cpsid aif, #0x1F
	mvn r5, #0
	mcr p15, 0, r5, c3, c0, 0	@ DACR: manager

	# all four cores are through the trampoline, whose table is where the stacks go
	ldr r0, =resume_sync
	bl cpus_sync

	bl dcache_clean_inv_all
	mrc p15, 0, r5, c1, c0, 0
	bic r5, r5, #(1 << 0)		@ MMU
	bic r5, r5, #(1 << 2)		@ D-cache
	bic r5, r5, #(1 << 12)		@ I-cache
	mcr p15, 0, r5, c1, c0, 0
	bl dcache_inv_all
	mov r5, #0
	mcr p15, 0, r5, c7, c5, 6	@ BPIALL
	isb
	mcr p15, 0, r5, c7, c5, 0	@ ICIALLU
	dsb
	mcr p15, 0, r5, c8, c7, 0	@ TLBIALL
	isb

	ldr r0, =resume_sync + 4
	bl cpus_sync
	mrc p15, 0, r5, c0, c0, 5
	ands r5, r5, #0xF
	bne 1f
	bl l2_clean_inv_all
1:
	ldr r0, =resume_sync + 8
	bl cpus_sync

	mov r0, #0
	ldr r1, =0x52455355		@ "RESU", main.c RESUME_MAGIC
	mov r2, #0
	b _start

# r0 = sync word: the cores pass in order, then wait for all four. Uses r0-r2.
cpus_sync:
	mrc p15, 0, r1, c0, c0, 5
	and r1, #0xF
	cmp r1, #0
	streq r1, [r0]
1:
	ldrb r2, [r0]
	cmp r1, r2
	wfene
	bne 1b
	ldrh r2, [r0]
	adds r2, #1
	adds r2, r2, #0x100
	strh r2, [r0]
	dsb
	sev
1:
	ldrb r2, [r0, #1]
	cmp r2, #4
	wfene
	bne 1b
	bx lr

# Uses r0, r1
dcache_clean_inv_all:
	mov r0, #0
1:
	mcr p15, 0, r0, c7, c14, 2	@ DCCISW
	adds r0, r0, #0x40000000
	bcc 1b
	adds r0, #0x20
	lsrs r1, r0, #0xD
	beq 1b
	dsb
	bx lr

# Uses r0, r1
dcache_inv_all:
	mov r0, #0
1:
	mcr p15, 0, r0, c7, c6, 2	@ DCISW
	adds r0, r0, #0x40000000
	bcc 1b
	adds r0, #0x20
	lsrs r1, r0, #0xD
	beq 1b
	dsb
	bx lr

# The PL310: clean and invalidate all 16 ways, then a cache sync. Uses r0, r1
	.set L2C_BASE, 0x1A002000
l2_clean_inv_all:
	ldr r0, =L2C_BASE
	ldr r1, =0xFFFF
	str r1, [r0, #0x7FC]
1:
	ldr r1, [r0, #0x7FC]
	lsls r1, r1, #16
	bne 1b
	mov r1, #0
	str r1, [r0, #0x730]
1:
	ldr r1, [r0, #0x730]
	tst r1, #1
	bne 1b
	dsb
	bx lr

# U-Boot, the boot menu (main.c, run_uboot). uboot_call(entry, info) enters it with r2 =
# the boot information and returns what U-Boot hands back through uboot_return: the choice
# in r0 and UBOOT_LINUX's struct in r1, from its SVC mode, with its caches off
# (cleanup_before_linux). This boot loader's registers, stack (in the scratchpad) and
# image stay as they were.
	.global uboot_call
	.type uboot_call, %function
uboot_call:
	push {r4-r11, lr}
	ldr r4, =uboot_saved
	str sp, [r4]
	mrc p15, 0, r5, c1, c0, 0
	str r5, [r4, #4]		@ SCTLR
	mrc p15, 0, r5, c12, c0, 0
	str r5, [r4, #8]		@ VBAR
	mrc p15, 0, r5, c1, c0, 2
	str r5, [r4, #12]		@ CPACR
	vmrs r5, fpexc
	str r5, [r4, #16]
	mov r3, r0
	mov r2, r1
	mov r0, #0
	mov r1, #0
	bx r3

	.global uboot_return
	.type uboot_return, %function
uboot_return:
	cpsid aif, #0x1F
	mov r5, #0
	mcr p15, 0, r5, c7, c5, 6	@ BPIALL
	mcr p15, 0, r5, c7, c5, 0	@ ICIALLU
	dsb
	ldr r4, =uboot_saved
	ldr r5, [r4, #4]
	mcr p15, 0, r5, c1, c0, 0	@ SCTLR
	ldr r5, [r4, #8]
	mcr p15, 0, r5, c12, c0, 0	@ VBAR
	ldr r5, [r4, #12]
	mcr p15, 0, r5, c1, c0, 2	@ CPACR
	isb
	ldr r5, [r4, #16]
	vmsr fpexc, r5
	ldr sp, [r4]
	pop {r4-r11, pc}

# Every exception is reported (main.c, exception_report) and stops there
	.global vectors
	.align 5
vectors:
	b vec_reset
	b vec_undef
	b vec_svc
	b vec_pabt
	b vec_dabt
	b vec_hyp
	b vec_irq
	b vec_fiq
vec_reset:
	mov r0, #0
	b exception
vec_undef:
	mov r0, #1
	b exception
vec_svc:
	mov r0, #2
	b exception
vec_pabt:
	mov r0, #3
	b exception
vec_dabt:
	mov r0, #4
	b exception
vec_hyp:
	mov r0, #5
	b exception
vec_irq:
	mov r0, #6
	b exception
vec_fiq:
	mov r0, #7
exception:
	mov r1, lr
	mrs r2, spsr
	ldr sp, =exception_stack_top
	ldr r3, =exception_report
	bx r3

	.data
	.align 2
	.global resume_sync
resume_sync:
	.word 0, 0, 0

uboot_saved:
	.word 0, 0, 0, 0, 0		@ sp, SCTLR, VBAR, CPACR, FPEXC

	.bss
	.align 3
exception_stack:
	.space 2048
exception_stack_top:
