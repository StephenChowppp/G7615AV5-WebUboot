/* SPDX-License-Identifier: GPL-2.0+ */
/*
 * Safe EL3 entry for ZTE ZXHN G7615AV5 (ZX279133) — Syzygy M6.19-OPEN.
 *
 * Calling convention from the stock Stage-2 U-Boot (2021.01, ZX279133):
 *   start.S branches here via `b save_boot_params` (NOT `bl`), so on entry:
 *     x0  = argc, x1 = argv (char **), x30 = stock U-Boot return address (lr)
 *     sp, x19..x29, MMU, caches, IRQs = untouched stock U-Boot state
 *
 * IMPORTANT: on this Stage-2, `bootm go wps` passes the FULL command line to
 * the standalone app: argv = { "bootm", "go", "wps" } (argc=3).  `bootm go`
 * alone gives argv = { "bootm", "go" } and plain `go 81000000 wps` gives
 * argv = { "go", "81000000", "wps" } (or { "81000000", "wps" }).  The mode
 * token is therefore always the LAST argument, never argv[1] (which is
 * "go" for bootm, "81000000" for go) -- verified on real hardware: the old
 * argv[1] check fell through to mode=0/manual shell and the board sat at
 * the U-Boot prompt after every reboot.
 *
 * Modes written to g_g7615_boot_mode (last argv[0] char):
 *   - (no arg)             : mode=0 (interactive U-Boot shell)
 *   - `... wps`            : mode=4 (DEFERRED key sampling:
 *       ZX279133 cannot sample the panel keys before our own pinctrl/GPIO
 *       setup runs — GPIO0 is shared with the LED shift-register output-enable
 *       and Stage-2 pinmux is not final yet.  board_late_init() muxes the
 *       three key pins to GPIO input, debounces and resolves mode 4 into
 *       mode=1 (any key held -> Web Recovery `httpd`) or mode=3 (auto boot)).
 *   - `... httpd`          : mode=2 (auto-start `httpd 90`, tests)
 *   - `... boot`           : mode=3 (auto-directboot)
 *
 * Note: the stock G7615AV5 Stage-2 is encrypted and has no `bootzpon`
 * string, so the boot hook lives in the stock env (`bootcmd=run o; ...`)
 * written by the installer — Stage-1/Stage-2 are never modified.
 */

#include <linux/linkage.h>
#include <asm/macro.h>

ENTRY(save_boot_params)
	mov	w10, #0				/* default mode=0 (interactive shell) */
	cbz	x0, .Lcontinue_boot		/* argc == 0: no args */
	cbz	x1, .Lcontinue_boot
	sub	x4, x0, #1			/* x4 = argc - 1 */
	ldr	x2, [x1, x4, lsl #3]		/* x2 = argv[argc-1] (see header) */
	cbz	x2, .Lcontinue_boot
	ldrb	w3, [x2]			/* w3 = last_arg[0] */

	cmp	w3, #'h'
	b.ne	.Lcheck_boot
	mov	w10, #2				/* forced auto-httpd test mode */
	b	.Lcontinue_boot

.Lcheck_boot:
	cmp	w3, #'b'
	b.ne	.Lcheck_wps
	mov	w10, #3				/* auto-directboot mode */
	b	.Lcontinue_boot

.Lcheck_wps:
	cmp	w3, #'w'
	b.ne	.Lcontinue_boot
	mov	w10, #4				/* deferred key sampling (see board_late_init) */
	b	.Lcontinue_boot

.Lcontinue_boot:
	msr	daifset, #0xf

	/* Persist boot mode in .data before flushing caches & relocating */
	adrp	x9, g_g7615_boot_mode
	add	x9, x9, :lo12:g_g7615_boot_mode
	str	w10, [x9]

	/* Raw early heartbeat "[M6]\r\n" on ZTE UART0 (0x10d0d000) */
	mov	x2, #0xd000
	movk	x2, #0x10d0, lsl #16
1:	ldr	w1, [x2, #0x14]
	tbnz	w1, #5, 1b
	mov	w0, #'['
	str	w0, [x2, #0x04]
2:	ldr	w1, [x2, #0x14]
	tbnz	w1, #5, 2b
	mov	w0, #'M'
	str	w0, [x2, #0x04]
3:	ldr	w1, [x2, #0x14]
	tbnz	w1, #5, 3b
	mov	w0, #'6'
	str	w0, [x2, #0x04]
4:	ldr	w1, [x2, #0x14]
	tbnz	w1, #5, 4b
	mov	w0, #']'
	str	w0, [x2, #0x04]
5:	ldr	w1, [x2, #0x14]
	tbnz	w1, #5, 5b
	mov	w0, #'\r'
	str	w0, [x2, #0x04]
6:	ldr	w1, [x2, #0x14]
	tbnz	w1, #5, 6b
	mov	w0, #'\n'
	str	w0, [x2, #0x04]

	mrs	x0, CurrentEL
	lsr	x0, x0, #2
	cmp	x0, #3
	b.ne	9f

	mrs	x0, sctlr_el3
	mov	x1, #0x5			/* M (bit 0) or C (bit 2) */
	tst	x0, x1
	b.eq	8f
	bl	__asm_flush_dcache_all
8:
	mrs	x0, sctlr_el3
	bic	x0, x0, #(1 << 0)		/* M = 0 */
	bic	x0, x0, #(1 << 2)		/* C = 0 */
	bic	x0, x0, #(1 << 12)		/* I = 0 */
	msr	sctlr_el3, x0
	dsb	sy
	isb
	tlbi	alle3
	ic	iallu
	dsb	sy
	isb
9:
	b	save_boot_params_ret
ENDPROC(save_boot_params)
