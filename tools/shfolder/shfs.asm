; SHFS.COM -- the shared-folder redirector as a loadable TSR.
;
; Build:  nasm -f bin shfs.asm -o SHFS.COM
;
; Prefer the adapter-ROM build (shfsrom.asm) where possible: it needs no guest-side step at all.
; This form exists for booting media whose startup you do not control, or for testing.
; The protocol, and every note about it, lives in shfs_core.inc.

	cpu 386
	org 0x100

start:
	jmp install

%include "shfs_core.inc"

install:
	call	do_install
	jc	.failed

	mov	ax, 0x352F		; hook INT 2Fh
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

	mov	dx, ((install - $$) + 0x100 + 15) >> 4
	mov	ax, 0x3100		; stay resident
	int	0x21

.failed:
	mov	si, msg_failed
	call	putstr
	mov	ax, 0x4C01
	int	0x21

msg_failed	db "SHFS: no share mounted, or DOS refused the drive letter", 13, 10, 0
