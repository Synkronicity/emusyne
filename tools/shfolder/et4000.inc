; ---- INT 10h: Tseng ET4000 extended modes -----------------------------------
;
; Windows' in-box SVGA driver (framebuf.drv) has no generic VBE path -- it drives only chipsets
; it recognises, and falls back to 640x480 monochrome otherwise. Ours answers its ET4000 probe
; (segment select at 3CDh, extended CRTC index 33h), so it drives us the ET4000 way: INT 10h
; AH=00h with a Tseng mode number, then AH=0Fh to confirm the mode took. The stock video BIOS
; knows nothing of those numbers, so the three 256-colour ones are implemented here on top of the
; DISPI framebuffer, and the mode is recorded in the BIOS data area where AH=0Fh reads it back.
;
; The driver's own mode table asks for a 1024-byte scanline pitch in every one of these modes,
; whatever the visible width, so the virtual width is set to match rather than to XRes.

DISPI_INDEX	equ 0x01CE
DISPI_DATA	equ 0x01CF
DISPI_XRES	equ 1
DISPI_YRES	equ 2
DISPI_BPP	equ 3
DISPI_ENABLE	equ 4
DISPI_VIRT_W	equ 6
DISPI_EN_ON	equ 0x0001
DISPI_EN_KEEP	equ 0x0080		; leave video memory alone (AL bit 7 on the way in)

ET4000_PITCH	equ 1024

int10_handler:
	cmp	ah, 0x10		; Tseng hi-colour mode set (AX=10F0h)?
	jne	.try_mode
	cmp	al, 0xF0
	je	.hicolor
.try_mode:
	cmp	ah, 0			; only mode-set calls are ours
	jne	.chain
	push	ax
	and	al, 0x7F
	cmp	al, 0x2E		; 640x480x256
	je	.ours
	cmp	al, 0x30		; 800x600x256
	je	.ours
	cmp	al, 0x38		; 1024x768x256
	je	.ours
	; A standard mode: hand it to the video BIOS, but first put the segment register back to 0
	; the way a mode set does on real hardware. Left pointing elsewhere it keeps the A0000
	; aperture on the framebuffer, and the VGA driver that takes over draws into the wrong memory.
	push	dx
	mov	dx, 0x3CD
	xor	al, al
	out	dx, al
	pop	dx
	pop	ax
.chain:
	jmp	far [cs:old10]
.ours:
	pop	ax
	push	bx
	push	cx
	push	dx
	push	ds
	push	ax
	call	et4000_set_mode
	pop	ax
	pop	ds
	pop	dx
	pop	cx
	pop	bx
	iret

; AX=10F0h -- the Tseng BIOS's own hi-colour mode set, which is how the driver asks for anything
; deeper than 8bpp: the mode number does not change, the pixel format does. BL carries mode|80h
; at 16bpp; at 24bpp the mode moves to BH and BL reads FFh. Answering AX=0010h means "done".
.hicolor:
	push	bx
	push	cx
	push	dx
	push	ds
	mov	byte [cs:req_depth], 15	; "High Color" here is 5-5-5, not 5-6-5
	mov	al, bl
	cmp	bl, 0xFF
	jne	.hc_go
	mov	byte [cs:req_depth], 24
	mov	al, bh
.hc_go:
	call	et4000_set_mode
	mov	byte [cs:req_depth], 8	; back to the default for ordinary mode sets
	pop	ds
	pop	dx
	pop	cx
	pop	bx
	mov	ax, 0x0010		; the value the caller tests for
	iret

; al = mode number, bit 7 set means "do not clear video memory". Clobbers ax/bx/cx/dx/ds.
et4000_set_mode:
	mov	ah, al			; keep the caller's flags in ah
	and	al, 0x7F
	mov	cx, 320			; cx = XRes, bx = YRes
	mov	bx, 200
	cmp	al, 0x13
	je	.geom
	mov	cx, 640
	mov	bx, 480
	cmp	al, 0x2E
	je	.geom
	mov	cx, 800
	mov	bx, 600
	cmp	al, 0x30
	je	.geom
	mov	cx, 1024
	mov	bx, 768
.geom:
	push	ax			; mode + flags, wanted again at the end

	; A pending mode only takes while the framebuffer is disabled, so drop it first.
	mov	dx, DISPI_INDEX
	mov	ax, DISPI_ENABLE
	out	dx, ax
	mov	dx, DISPI_DATA
	xor	ax, ax
	out	dx, ax

	mov	dx, DISPI_INDEX
	mov	ax, DISPI_XRES
	out	dx, ax
	mov	dx, DISPI_DATA
	mov	ax, cx
	out	dx, ax

	mov	dx, DISPI_INDEX
	mov	ax, DISPI_YRES
	out	dx, ax
	mov	dx, DISPI_DATA
	mov	ax, bx
	out	dx, ax

	mov	dx, DISPI_INDEX
	mov	ax, DISPI_BPP
	out	dx, ax
	mov	dx, DISPI_DATA
	xor	ah, ah
	mov	al, [cs:req_depth]
	out	dx, ax

	pop	ax			; mode + flags
	push	ax
	mov	bx, DISPI_EN_ON
	test	ah, 0x80
	jz	.enable
	or	bx, DISPI_EN_KEEP
.enable:
	mov	dx, DISPI_INDEX
	mov	ax, DISPI_ENABLE
	out	dx, ax
	mov	dx, DISPI_DATA
	mov	ax, bx
	out	dx, ax

	; At 8bpp the driver's mode table asks for a fixed 1024-byte scanline whatever the width.
	; The hi-colour modes want width*bytes instead, which is what enabling already commits.
	cmp	byte [cs:req_depth], 8
	jne	.no_pitch
	mov	dx, DISPI_INDEX
	mov	ax, DISPI_VIRT_W
	out	dx, ax
	mov	dx, DISPI_DATA
	mov	ax, ET4000_PITCH
	out	dx, ax
.no_pitch:

	; Graphics mode with the 64K CPU window at A0000. A real ET4000 mode set programs this,
	; and it is also what un-gates the segment register: banking is inhibited while GC6 bit 3
	; is set, which it is in every text mode. Without it the window never leaves segment 0 and
	; a driver sizing video memory finds the same 64K aliased everywhere.
	mov	dx, 0x3CE
	mov	ax, 0x0506		; GC index 6 = graphics, map select 01 (A0000, 64K)
	out	dx, ax

	; The window starts at the first segment, whatever the last mode left selected.
	mov	dx, 0x3CD
	xor	al, al
	out	dx, al

	pop	ax			; mode + flags -> BIOS data area, for AH=0Fh
	and	al, 0x7F
	mov	bx, 0x0040
	mov	ds, bx
	mov	[0x0049], al
	ret

old10		dd 0
req_depth	db 8
