; IDE setup adapter ROM for the compatible (430FX/PIIX3) board: what a period BIOS does after drive
; detection and SeaBIOS does not. It programs the PIIX3 primary channel's IDETIM for PIO mode 4 and
; multiword DMA mode 2 (fast timing bank: IORDY sample 3 clocks + recovery 1 clock = 120 ns at the
; 33 MHz PCI clock) and tells drive 0 to use those modes (SET FEATURES 03h). Without it the channel
; runs compatible timing (600 ns PIO cycles) and the drive's DMA mode is never selected, which is all
; an OS such as Windows 98 inherits: its PIIX driver programs neither.
;
; Build:  nasm -f bin idesetup.asm -o idesetup.rom && python3 mkheader.py idesetup.rom
; Mapped at 0xC9800, after the shared-folder ROM, where POST's adapter-ROM scan finds it.

	cpu 386
	org 0

	db 0x55, 0xAA
	db 1			; 1 * 512 bytes
	jmp init

PIIX3_IDE	equ 0x80000900	; PCI bus 0, device 1, function 1
IDETIM_A307	equ 0xA307	; IDE decode, ISP 3 clocks, RTC 1 clock, TIME0|IE0|PPE0

init:
	pushf
	pushad
	; 386 or later: FLAGS bits 12-15 behave as on a 386 (pre-386 parts force them).
	pushf
	pop	ax
	or	ax, 0x7000
	push	ax
	popf
	pushf
	pop	ax
	test	ax, 0x7000
	jz	.done

	mov	dx, 0xCF8		; the PIIX3 IDE function, or nothing to do
	mov	eax, PIIX3_IDE
	out	dx, eax
	mov	dx, 0xCFC
	in	eax, dx
	cmp	eax, 0x70108086
	jne	.done

	mov	dx, 0xCF8		; primary channel timing (IDETIM, 40h-41h)
	mov	eax, PIIX3_IDE | 0x40
	out	dx, eax
	mov	dx, 0xCFC
	mov	ax, IDETIM_A307
	out	dx, ax

	mov	dx, 0x3F6		; polled commands: interrupts off, as SeaBIOS leaves them
	mov	al, 0x0A
	out	dx, al
	mov	dx, 0x1F6		; drive 0
	mov	al, 0xA0
	out	dx, al
	call	wait_ready
	jc	.done
	mov	dx, 0x1F7		; a drive is there (status not floating high)?
	in	al, dx
	cmp	al, 0xFF
	je	.done

	mov	bl, 0x0C		; PIO mode 4
	call	set_transfer_mode
	jc	.done
	mov	bl, 0x22		; multiword DMA mode 2
	call	set_transfer_mode
.done:
	popad
	popf
	retf

; SET FEATURES 03h (set transfer mode) with the mode in BL; CF set on timeout.
set_transfer_mode:
	mov	dx, 0x1F1
	mov	al, 0x03
	out	dx, al
	mov	dx, 0x1F2
	mov	al, bl
	out	dx, al
	mov	dx, 0x1F7
	mov	al, 0xEF
	out	dx, al
	; fall through

; Wait for BSY clear (bounded); CF set on timeout.
wait_ready:
	mov	ecx, 0x100000
	mov	dx, 0x1F7
.poll:
	in	al, dx
	test	al, 0x80
	jz	.ok
	loop	.poll, ecx
	stc
	ret
.ok:
	clc
	ret

	times 511 - ($ - $$) db 0
	db 0			; checksum, set by mkheader.py
