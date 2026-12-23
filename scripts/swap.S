/*
 * x0-swap stub for Motorola UEFI ABL (SM4350 "holi" / pnangn).
 *
 * The ABL expects a valid ARM64 Image header at BASE|0x80000 and ignores
 * text_offset. Mainline Linux (>= 5.8) requires 2 MiB alignment, so we prepend
 * a 1.5 MiB (0x180000) pad containing this stub and our mainline DTB at
 * offset 0x1000 (with its magic zeroed so ABL's appended-DTB scan skips it).
 * At runtime we restore the DTB magic, set x0 to the embedded DTB, and jump
 * to the 2 MiB-aligned mainline Image at offset 0x180000.
 */
	.section .text
	.global _start
_start:
	b	code
	.long	0
	.quad	0x80000			/* text_offset (ABL ignores it) */
	.quad	IMAGE_SIZE		/* pad + mainline Image runtime footprint */
	.quad	0xa
	.quad	0, 0, 0
	.ascii	"ARM\x64"
	.long	0
code:
	adr	x0, _start + 0x1000	/* embedded mainline kernel DTB */
	movz	w1, #0x0dd0
	movk	w1, #0xedfe, lsl #16	/* bytes d0 0d fe ed */
	str	w1, [x0]
	dsb	sy
	mov	x1, xzr
	mov	x2, xzr
	mov	x3, xzr
	b	_start + 0x180000	/* mainline Image (2 MiB aligned) */
