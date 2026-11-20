; ---------------------------------------------------------------------------
; INT 33h mouse driver for the COM1 Microsoft mouse.
;
; Ordinary guest code driving the real UART, exactly as CTMOUSE or MOUSE.COM would -- the
; hardware is emulated, this is just the software a DOS machine needs on top of it. Riding in
; the adapter ROM only means the user does not have to find a driver to install.
;
; Implements the calls DOS games actually make. No cursor is drawn: games in graphics modes
; draw their own and use functions 3 and 0Bh, which is the case we care about.
; ---------------------------------------------------------------------------

COM1		equ 0x3F8

; ---- state (lives in the relocated RAM copy) -------------------------------
m_x		dw 320			; position, in the driver's virtual coordinates
m_y		dw 100
m_buttons	db 0
m_dx		dw 0			; motion counters, drained by function 0Bh
m_dy		dw 0
m_minx		dw 0
m_maxx		dw 639
m_miny		dw 0
m_maxy		dw 199
m_shown		db 0
m_pktidx	db 0
m_pkt		times 3 db 0
m_ready		db 0			; hardware initialised

; ---- IRQ4: a byte arrived from the mouse -----------------------------------
irq4_handler:
	push	ax
	push	bx
	push	dx
	push	ds
	push	cs
	pop	ds

.drain:
	mov	dx, COM1 + 5		; LSR
	in	al, dx
	test	al, 0x01
	jz	.done
	mov	dx, COM1 + 0
	in	al, dx

	test	al, 0x40		; bit 6 marks the first byte of a packet
	jz	.continued
	xor	bx, bx
	mov	[cs:m_pktidx], bl
.continued:
	movzx	bx, byte [cs:m_pktidx]
	cmp	bx, 3
	jae	.drain
	mov	[cs:m_pkt + bx], al
	inc	bx
	mov	[cs:m_pktidx], bl
	cmp	bx, 3
	jb	.drain
	call	apply_packet
	mov	byte [cs:m_pktidx], 0
	jmp	.drain

.done:
	mov	al, 0x20		; EOI
	out	0x20, al
	pop	ds
	pop	dx
	pop	bx
	pop	ax
	iret

; Decode the three bytes into position, buttons and motion counters.
apply_packet:
	push	ax
	push	bx
	push	cx
	push	dx

	mov	al, [cs:m_pkt]		; buttons: bit 5 = left, bit 4 = right
	mov	bl, 0
	test	al, 0x20
	jz	.no_l
	or	bl, 1
.no_l:
	test	al, 0x10
	jz	.no_r
	or	bl, 2
.no_r:
	mov	[cs:m_buttons], bl

	mov	ah, [cs:m_pkt]		; dx = (b0 & 3) << 6 | b1
	and	ah, 0x03
	shl	ah, 6			; immediate shift: CL is about to hold dx
	mov	al, [cs:m_pkt + 1]
	and	al, 0x3F
	or	al, ah
	cbw				; sign-extend the 8-bit delta
	mov	cx, ax

	mov	ah, [cs:m_pkt]		; dy = (b0 >> 2 & 3) << 6 | b2
	mov	al, ah
	shr	al, 2
	and	al, 0x03
	mov	ah, al
	shl	ah, 6
	mov	al, [cs:m_pkt + 2]
	and	al, 0x3F
	or	al, ah
	cbw
	mov	dx, ax

	add	[cs:m_dx], cx		; motion counters for function 0Bh
	add	[cs:m_dy], dx

	mov	ax, [cs:m_x]		; position, clamped to the current range
	add	ax, cx
	cmp	ax, [cs:m_minx]
	jge	.xlo_ok
	mov	ax, [cs:m_minx]
.xlo_ok:
	cmp	ax, [cs:m_maxx]
	jle	.xhi_ok
	mov	ax, [cs:m_maxx]
.xhi_ok:
	mov	[cs:m_x], ax

	mov	ax, [cs:m_y]
	add	ax, dx
	cmp	ax, [cs:m_miny]
	jge	.ylo_ok
	mov	ax, [cs:m_miny]
.ylo_ok:
	cmp	ax, [cs:m_maxy]
	jle	.yhi_ok
	mov	ax, [cs:m_maxy]
.yhi_ok:
	mov	[cs:m_y], ax

	pop	dx
	pop	cx
	pop	bx
	pop	ax
	ret

; ---- bring the port up (done on the first reset call, not at POST) ---------
mouse_hw_init:
	push	ax
	push	dx
	mov	dx, COM1 + 3		; DLAB, then 1200 baud
	mov	al, 0x80
	out	dx, al
	mov	dx, COM1 + 0
	mov	al, 96
	out	dx, al
	mov	dx, COM1 + 1
	xor	al, al
	out	dx, al
	mov	dx, COM1 + 3		; 7 data bits, no parity, 1 stop
	mov	al, 0x02
	out	dx, al

	mov	dx, COM1 + 4		; drop the control lines, then raise them: the mouse answers 'M'
	xor	al, al
	out	dx, al
	mov	dx, COM1 + 4
	mov	al, 0x0B		; DTR | RTS | OUT2 -- OUT2 gates the IRQ through to the PIC
	out	dx, al

	mov	dx, COM1 + 1		; interrupt on received data
	mov	al, 0x01
	out	dx, al

	in	al, 0x21		; unmask IRQ4
	and	al, 0xEF
	out	0x21, al

	mov	byte [cs:m_ready], 1
	pop	dx
	pop	ax
	ret

; ---- INT 33h ---------------------------------------------------------------
mouse33_handler:
	cmp	ax, 0x0000
	je	.reset
	cmp	ax, 0x0001
	je	.show
	cmp	ax, 0x0002
	je	.hide
	cmp	ax, 0x0003
	je	.getpos
	cmp	ax, 0x0004
	je	.setpos
	cmp	ax, 0x0007
	je	.setxrange
	cmp	ax, 0x0008
	je	.setyrange
	cmp	ax, 0x000B
	je	.readmotion
	cmp	ax, 0x0021
	je	.reset
	iret				; anything else: leave the registers alone

.reset:
	cmp	byte [cs:m_ready], 0
	jne	.reset_state
	call	mouse_hw_init
.reset_state:
	mov	word [cs:m_x], 320
	mov	word [cs:m_y], 100
	mov	word [cs:m_dx], 0
	mov	word [cs:m_dy], 0
	mov	byte [cs:m_buttons], 0
	mov	byte [cs:m_shown], 0
	mov	word [cs:m_minx], 0
	mov	word [cs:m_maxx], 639
	mov	word [cs:m_miny], 0
	mov	word [cs:m_maxy], 199
	mov	ax, 0xFFFF		; installed
	mov	bx, 2			; two buttons
	iret

.show:
	inc	byte [cs:m_shown]
	iret
.hide:
	dec	byte [cs:m_shown]
	iret

.getpos:
	mov	cx, [cs:m_x]
	mov	dx, [cs:m_y]
	movzx	bx, byte [cs:m_buttons]
	iret

.setpos:
	mov	[cs:m_x], cx
	mov	[cs:m_y], dx
	iret

.setxrange:
	mov	[cs:m_minx], cx
	mov	[cs:m_maxx], dx
	iret
.setyrange:
	mov	[cs:m_miny], cx
	mov	[cs:m_maxy], dx
	iret

.readmotion:
	mov	cx, [cs:m_dx]
	mov	dx, [cs:m_dy]
	mov	word [cs:m_dx], 0
	mov	word [cs:m_dy], 0
	iret
