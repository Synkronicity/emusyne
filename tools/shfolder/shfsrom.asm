; SHFS as an adapter ROM -- the shared folder appears with no guest-side setup at all.
;
; Build:  nasm -f bin shfsrom.asm -o shfs.rom     (then fix the checksum byte, see mkrom.py)
; Use:    emusyne-headless pc386 <disk> --bios <dir> --optrom shfs.rom --share /path/on/host
;
; POST scans C800h for adapter ROMs and far-calls our init entry, which is long before DOS exists.
; So init only does what is possible that early: reserve a block at the top of conventional memory
; the way any option ROM does (decrement the BIOS size word at 0040:0013), copy this ROM image into
; it, and hook INT 2Fh + INT 28h there. Running from RAM means the [cs:...] data in the shared core
; keeps working unchanged.
;
; INT 2Fh is a chained multiplex interrupt, so DOS installs its own handler over ours and passes the
; redirector calls it issues straight down the chain to us. Claiming the drive letter needs DOS up,
; which it is not at POST -- that is deferred to the first INT 28h, the idle interrupt, which is the
; conventional safe moment for a TSR to do work of this kind.

	cpu 386
	org 0

ROM_PARAS	equ 12			; 12 * 512 = 6KB image
ROM_KB		equ 6			; conventional memory reserved for the RAM copy

	db 0x55, 0xAA
	db ROM_PARAS
	jmp rom_init

%include "shfs_core.inc"
%include "mouse33.inc"
%include "et4000.inc"

; ---- INT 21h: install at the first DOS call --------------------------------
; Entered before DOS is, so we are in the caller's context with DOS idle -- the one moment early
; enough to beat AUTOEXEC.BAT where issuing our own INT 21h calls is safe. do_install re-enters
; this hook, hence the guard.
int21_handler:
	cmp	byte [cs:installing], 0
	jne	.chain
	; Re-assert the claim periodically, not once: DOS rebuilds the CDS array while processing
	; CONFIG.SYS (LASTDRIVE), which throws away an entry marked before that point.
	inc	byte [cs:ticks]
	cmp	byte [cs:installed], 0
	je	.go
	test	byte [cs:ticks], 0x3F
	jnz	.chain
.go:
	mov	byte [cs:installing], 1
	pushad
	push	ds
	push	es
	cmp	byte [cs:hooked_2f], 0
	jne	.hooked
	call	hook_chain		; take INT 2Fh/28h ourselves, once, with DOS fully up
	mov	byte [cs:hooked_2f], 1
	db	0x0F, 0xFF, 0x13	; and tell the machine to stop re-chaining INT 21h
.hooked:
	pop	es
	pop	ds
	push	ds
	push	es
	call	do_install
	pop	es
	pop	ds
	popad
	mov	byte [cs:installing], 0
.chain:
	jmp	far [cs:old21]

old21		dd 0
installing	db 0
hooked_2f	db 0
ticks		db 0

; Hook INT 2Fh and INT 28h from guest code, using DOS's own get/set-vector calls. Doing this here
; rather than from outside matters: we run at the ENTRY of INT 21h, so DOS is up but not yet
; re-entered, and whatever vector we find is the true head of the chain. The machine cannot do it
; safely -- it cannot see the chain, so re-hooking after another TSR has hooked in front saves that
; TSR as our chain target while it holds ours, and an INT 2Fh ping-pongs between the two forever.
hook_chain:
	mov	ax, 0x352F
	int	0x21
	mov	[cs:old2f], bx
	mov	[cs:old2f + 2], es
	push	ds
	push	cs
	pop	ds
	mov	dx, handler
	mov	ax, 0x252F
	int	0x21
	pop	ds

	mov	ax, 0x3528
	int	0x21
	mov	[cs:old28], bx
	mov	[cs:old28 + 2], es
	push	ds
	push	cs
	pop	ds
	mov	dx, idle_handler
	mov	ax, 0x2528
	int	0x21
	pop	ds
	ret

; ---- INT 28h: deferred install, then idle ------------------------------------
idle_handler:
	cmp	byte [cs:installed], 0
	jne	.idle
	pushad
	push	ds
	push	es
	call	do_install
	pop	es
	pop	ds
	popad
.idle:
	; DOS calls INT 28h only while it waits for input. Halt until the next interrupt, as DOS's own
	; POWER.EXE does, rather than spin through DOS again at once: a keypress or the timer tick
	; ends the halt, so a program polling for input or waiting out a timeout sees the same clock.
	; Real mode only -- a V86 HLT under Windows is the VMM's business.
	push	ax
	smsw	ax
	test	al, 1
	pop	ax
	jnz	.chain
	sti
	hlt
.chain:
	jmp	far [cs:old28]

old28		dd 0
old33		dd 0
old0c		dd 0

; ---- POST entry -------------------------------------------------------------
rom_init:
	pusha
	push	ds
	push	es

	mov	ax, 0x0040		; reserve a block at the top of conventional memory
	mov	ds, ax
	mov	ax, [0x0013]
	sub	ax, ROM_KB
	mov	[0x0013], ax
	mov	cl, 6
	shl	ax, cl			; KB -> segment
	mov	es, ax

	push	cs			; copy ourselves there so the data can be written
	pop	ds
	xor	si, si
	xor	di, di
	mov	cx, ROM_PARAS * 512
	cld
	rep	movsb

	; DOS overwrites INT 2Fh/INT 28h when it initialises, so hooking them now would be undone --
	; and a redirector has to sit AHEAD of DOS in the chain anyway. Report where we landed and let
	; the machine chain us in once DOS is up.
	mov	bx, handler
	mov	dx, idle_handler
	mov	si, old2f
	mov	di, old28
	mov	cx, int21_handler
	mov	bp, old21
	db	0x0F, 0xFF, 0x11

	; Report the mouse vectors too. Installing them here would not last: POST refills the vector
	; table after scanning adapter ROMs, so INT 33h placed now is gone by the time DOS starts.
	mov	bx, mouse33_handler
	mov	dx, irq4_handler
	mov	si, old33
	mov	di, old0c
	db	0x0F, 0xFF, 0x12

	; And the ET4000 mode hook. INT 10h belongs to the video BIOS at this point in POST, so the
	; machine chains us in front of it once the vector table has settled -- same as the mouse.
	mov	bx, int10_handler
	mov	si, old10
	db	0x0F, 0xFF, 0x14

	push	cs
	pop	ds
	mov	si, msg_rom
	call	putstr

	pop	es
	pop	ds
	popa
	retf

msg_rom		db "SHFS: adapter ROM resident (redirector + INT 33h mouse)", 13, 10, 0

	times ROM_PARAS * 512 - 1 - ($ - $$) db 0
	db 0				; checksum, fixed up by mkrom.py
