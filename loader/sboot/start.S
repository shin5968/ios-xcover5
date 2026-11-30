/*
 * The S-Boot loader's entry. Samsung's S-Boot starts the BOOT image's kernel as a Linux arm64 Image
 * (gzip'd: tools/sboot/mkboot.py), at EL1 with the MMU off and x0 = its device tree. Linked at 0 and
 * built without absolute relocations (build.sh checks), so it runs wherever S-Boot puts it.
 */
	.section .text.boot, "ax"
	.global _start
_start:
	b	entry			/* code0 */
	.word	0			/* code1 */
	.quad	0x80000			/* text_offset, as the stock kernel's */
	.quad	_end			/* image_size: the image, its bss and its stack */
	.quad	0x0a			/* flags: little-endian, 4K pages, anywhere */
	.quad	0
	.quad	0
	.quad	0
	.ascii	"ARM\x64"
	.word	0

entry:
	msr	daifset, #0xf
	mov	x19, x0			/* S-Boot's device tree */
	mrs	x20, CurrentEL
	lsr	x20, x20, #2
	mov	x21, #0
	cmp	x20, #1
	b.ne	1f
	mrs	x21, sctlr_el1
	adr	x1, vectors
	msr	vbar_el1, x1
	msr	spsel, #1
1:	adr	x1, _stack_top
	mov	sp, x1
	adr	x1, __bss_start
	adr	x2, __bss_end
2:	cmp	x1, x2
	b.hs	3f
	str	xzr, [x1], #8
	b	2b
3:	isb
	mov	x0, x19
	mov	x1, x20
	mov	x2, x21
	bl	sboot_main		/* the kernel's entry (physical), or 0 */
	cbz	x0, 9f
	mov	x16, x0
	adr	x1, sboot_boot_args
	ldr	x0, [x1]		/* boot_args, physical: start_first_cpu's x0 */
	/* XNU starts with the MMU and the caches off; everything written so far went straight to memory */
	mrs	x14, sctlr_el1
	bic	x14, x14, #1		/* M */
	bic	x14, x14, #4		/* C */
	bic	x14, x14, #0x1000	/* I */
	msr	sctlr_el1, x14
	ic	iallu
	dsb	sy
	isb
	br	x16
9:	wfe
	b	9b

/*
 * The watcher's way in (sboot.c): a core the kernel does not use, started by PSCI CPU_ON with the MMU
 * off; its own stack, then sboot_watcher(), which never returns.
 */
	.global watcher_entry
watcher_entry:
	msr	daifset, #0xf
	adr	x1, _watcher_stack_top
	mov	sp, x1
	bl	sboot_watcher
7:	wfe
	b	7b

/* PSCI through the secure monitor: x0 function, x1-x3 arguments; x0 back */
	.global sboot_smc
sboot_smc:
	smc	#0
	ret

	.macro vent slot
	.balign	0x80
	mov	x0, #\slot
	b	trap
	.endm

	.balign	0x800
vectors:
	vent 0
	vent 1
	vent 2
	vent 3
	vent 4
	vent 5
	vent 6
	vent 7
	vent 8
	vent 9
	vent 10
	vent 11
	vent 12
	vent 13
	vent 14
	vent 15

trap:
	bl	sboot_exception		/* never returns */
8:	wfe
	b	8b
