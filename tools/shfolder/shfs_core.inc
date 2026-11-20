
; ---- protocol constants (shared by both builds) -----------------------------
DRIVE		equ 18			; 0=A, so 18 = S:
SDA_DTA		equ 0x0C		; SDA: dword, caller's DTA
SDA_FN1		equ 0x9E		; SDA: fully-qualified name 1 (DOS 4.0+ layout)
SDA_FN2		equ 0x11E		; SDA: second qualified name (rename target)
SDA_ATTR	equ 0x24D		; SDA: attribute mask for the current search

; ---------------------------------------------------------------- resident ---
old2f		dd 0
sda_off		dw 0
sda_dta		dw SDA_DTA	; offset of the current-DTA field, discovered at install
sda_seg		dw 0
rec		times 32 db 0		; entry record from the host
pathbuf		times 80 db 0
sattr		db 0
opfn		db 0
pathbuf2	times 80 db 0
label_rec	db "EMUSYNE", 0, 0, 0, 0, 0, 0
		db 0x08
		times 18 db 0

puthex16:				; AX = value
	push	ax
	push	bx
	push	cx
	mov	bx, ax
	mov	cx, 4
.d:	rol	bx, 4
	mov	al, bl
	and	al, 0x0F
	add	al, '0'
	cmp	al, '9'
	jbe	.e
	add	al, 7
.e:	out	0xE9, al
	loop	.d
	pop	cx
	pop	bx
	pop	ax
	ret

putstr:					; SI = ASCIZ (CS-relative)
	push	ax
	push	si
.next:
	mov	al, [cs:si]
	inc	si
	or	al, al
	jz	.done
	out	0xE9, al
	jmp	.next
.done:
	pop	si
	pop	ax
	ret

; Copy the qualified name at DS:SI (e.g. "E:\SUB\*.*") into CS:pathbuf, dropping the drive prefix.
copy_path:
	push	ax
	push	di
	push	si
	mov	di, pathbuf
	cmp	byte [si + 1], ':'	; skip "X:"
	jne	.loop
	add	si, 2
.loop:
	lodsb
	mov	[cs:di], al
	inc	di
	or	al, al
	jnz	.loop
	pop	si
	pop	di
	pop	ax
	ret

; As copy_path, but into the second buffer (rename needs both names at once).
copy_path2:
	push	ax
	push	di
	push	si
	mov	di, pathbuf2
	cmp	byte [si + 1], ':'
	jne	.loop
	add	si, 2
.loop:
	lodsb
	mov	[cs:di], al
	inc	di
	or	al, al
	jnz	.loop
	pop	si
	pop	di
	pop	ax
	ret

; Fill the kernel's found-file directory entry. ES:DI = sda_tmp_dm (the DTA DOS handed us);
; SearchDir sits immediately after it, and pop_dmp() builds the caller's DTA from there --
; so the redirector reports a RAW FAT dirent, not the user-facing find record.
fill_searchdir:
	push	ax
	push	bx
	push	cx
	push	si
	mov	bx, di
	add	bx, 21			; -> SearchDir

	mov	cx, 11			; name field starts blank-padded
	xor	si, si
.blank:
	mov	byte [es:bx + si], ' '
	inc	si
	loop	.blank

	mov	si, rec			; stem, up to 8
	xor	cx, cx
.stem:
	mov	al, [cs:si]
	or	al, al
	jz	.fin
	cmp	al, '.'
	je	.doext
	cmp	cx, 8
	jae	.stemskip
	push	si
	mov	si, cx
	mov	[es:bx + si], al
	pop	si
	inc	cx
.stemskip:
	inc	si
	jmp	.stem

.doext:
	inc	si
	mov	cx, 8			; extension goes at +8
.ext:
	mov	al, [cs:si]
	or	al, al
	jz	.fin
	cmp	cx, 11
	jae	.fin
	push	si
	mov	si, cx
	mov	[es:bx + si], al
	pop	si
	inc	cx
	inc	si
	jmp	.ext

.fin:
	mov	al, [cs:rec + 13]	; attribute
	mov	si, 0x0B
	mov	[es:bx + si], al
	mov	ax, [cs:rec + 14]	; time
	mov	si, 0x16
	mov	[es:bx + si], ax
	mov	ax, [cs:rec + 16]	; date
	mov	si, 0x18
	mov	[es:bx + si], ax
	mov	ax, [cs:rec + 18]	; size, low then high
	mov	si, 0x1C
	mov	[es:bx + si], ax
	mov	ax, [cs:rec + 20]
	mov	si, 0x1E
	mov	[es:bx + si], ax

	pop	si
	pop	cx
	pop	bx
	pop	ax
	ret

; CS:rec (ASCIZ 8.3) -> ES:DI+0x20 in FCB form
fill_sft_name:
	push	ax
	push	bx
	push	cx
	push	si
	mov	bx, di
	add	bx, 0x20
	mov	cx, 11
	xor	si, si
.blank:
	mov	byte [es:bx + si], ' '
	inc	si
	loop	.blank
	mov	si, rec
	xor	cx, cx
.stem:
	mov	al, [cs:si]
	or	al, al
	jz	.fin
	cmp	al, '.'
	je	.doext
	cmp	cx, 8
	jae	.skip
	push	si
	mov	si, cx
	mov	[es:bx + si], al
	pop	si
	inc	cx
.skip:
	inc	si
	jmp	.stem
.doext:
	inc	si
	mov	cx, 8
.ext:
	mov	al, [cs:si]
	or	al, al
	jz	.fin
	cmp	cx, 11
	jae	.fin
	push	si
	mov	si, cx
	mov	[es:bx + si], al
	pop	si
	inc	cx
	inc	si
	jmp	.ext
.fin:
	pop	si
	pop	cx
	pop	bx
	pop	ax
	ret

handler:
	cmp	ah, 0x11
	jne	.chain

	; Private "are you reachable?" probe, answered only by us. hook_chain asks through the chain
	; before touching the vector: if the answer comes back we are already in it, however many
	; handlers DOS has stacked in front, and re-hooking would set the handler that currently
	; chains to US as our own chain target -- an INT 2Fh then ping-pongs forever. Windows 98
	; hangs on its splash screen when that happens.
	cmp	al, 0xFE
	jne	.notprobe
	cmp	bx, 0x5346
	jne	.notprobe
	mov	ax, 0x5346
	iret
.notprobe:

	cmp	al, 0x00
	je	.installed
	cmp	al, 0x1B
	je	.findfirst
	cmp	al, 0x1C
	je	.findnext
	cmp	al, 0x0C
	je	.diskspace
	cmp	al, 0x16
	je	.openfile
	cmp	al, 0x08
	je	.readfile
	cmp	al, 0x06
	je	.closefile
	cmp	al, 0x17
	je	.createfile
	cmp	al, 0x09
	je	.writefile
	cmp	al, 0x13
	je	.deletefile
	cmp	al, 0x11
	je	.renamefile
	cmp	al, 0x03
	je	.mkdir
	cmp	al, 0x01
	je	.rmdir
	cmp	al, 0x07
	je	.commit
	cmp	al, 0x05
	je	.chdir
	cmp	al, 0x21
	je	.lseek
	jmp	.chain

.installed:
	mov	al, 0xFF
	iret

; ---- 2F/111B: find first --------------------------------------------------
.findfirst:
	push	ds
	push	es
	push	si
	push	di
	push	bx
	push	cx

	mov	ds, [cs:sda_seg]	; search attribute, and the qualified name
	mov	si, [cs:sda_off]
	add	si, SDA_ATTR
	mov	al, [si]
	mov	[cs:sattr], al

	mov	si, [cs:sda_off]
	add	si, SDA_FN1
	call	copy_path

	cmp	byte [cs:sattr], 0x08	; a volume-label search: answer it ourselves
	je	.ff_label

	push	cs			; ask the host
	pop	ds
	mov	si, pathbuf
	push	cs
	pop	es
	mov	di, rec
	db	0x0F, 0xFF, 0x01	; find first -> BX = search handle
	or	ax, ax
	jnz	.ff_fail
	jmp	.ff_store

.ff_label:
	mov	si, label_rec		; a synthetic entry so DIR has a volume name to print
	mov	di, rec
	mov	cx, 32
.lbl:	mov	al, [cs:si]
	mov	[cs:di], al
	inc	si
	inc	di
	loop	.lbl
	xor	bx, bx

.ff_store:
	mov	ds, [cs:sda_seg]	; DOS points the DTA at its own sda_tmp_dm for this call
	mov	si, [cs:sda_off]
	add	si, [cs:sda_dta]
	les	di, [ds:si]

	push	ax
	mov	al, [cs:cur_drive]
	or	al, 0x80		            ; bit 7 = network, or findnext refuses us
	mov	[es:di + 0x00], al
	pop	ax
	mov	al, [cs:sattr]
	mov	[es:di + 0x0C], al	            ; dm_attr_srch -- DOS ends volume searches on this
	mov	word [es:di + 0x0D], 0	            ; entry index
	mov	[es:di + 0x11], bx	            ; our handle rides in the reserved field
	call	fill_searchdir

	pop	cx
	pop	bx
	pop	di
	pop	si
	pop	es
	pop	ds
	clc
	retf	2

.ff_fail:
	pop	cx
	pop	bx
	pop	di
	pop	si
	pop	es
	pop	ds
	mov	ax, 0x12		; no more files
	stc
	retf	2

; ---- 2F/111C: find next ---------------------------------------------------
.findnext:
	push	ds
	push	es
	push	si
	push	di
	push	bx
	push	cx

	mov	ds, [cs:sda_seg]
	mov	si, [cs:sda_off]
	add	si, [cs:sda_dta]
	les	di, [ds:si]
	mov	bx, [es:di + 0x11]	; the handle we stashed, copied back by the kernel

	push	es
	push	di
	push	cs
	pop	es
	mov	di, rec
	db	0x0F, 0xFF, 0x02	; find next
	pop	di
	pop	es
	or	ax, ax
	jnz	.fn_fail

	call	fill_searchdir
	pop	cx
	pop	bx
	pop	di
	pop	si
	pop	es
	pop	ds
	clc
	retf	2

.fn_fail:
	pop	cx
	pop	bx
	pop	di
	pop	si
	pop	es
	pop	ds
	mov	ax, 0x12
	stc
	retf	2

; ---- 2F/1116: open ---------------------------------------------------------
; ES:DI = the SFT to fill. The name comes from the SDA, and our host handle rides in the
; starting-cluster field, which means nothing on a redirected drive.
.openfile:
	push	ds
	push	si
	push	bx
	push	cx
	push	dx

	mov	ds, [cs:sda_seg]
	mov	si, [cs:sda_off]
	add	si, SDA_FN1
	call	copy_path

	push	cs
	pop	ds
	mov	si, pathbuf
	push	es			; stat first, for the attribute/time/date
	push	di
	push	cs
	pop	es
	mov	di, rec
	db	0x0F, 0xFF, 0x07
	pop	di
	pop	es
	or	ax, ax
	jnz	.open_fail

	mov	si, pathbuf
	mov	al, [es:di + 0x02]	; access mode: DOS fills sft_mode before calling us
	and	al, 7			; 0 = read, 1 = write, 2 = read/write
	db	0x0F, 0xFF, 0x04	; open -> BX = handle, ECX = size
	or	ax, ax
	jnz	.open_fail

	mov	[es:di + 0x0B], bx	; host handle
	mov	[es:di + 0x11], cx	; size low
	shr	ecx, 16
	mov	[es:di + 0x13], cx	; size high
	xor	ax, ax
	mov	[es:di + 0x15], ax	; position = 0
	mov	[es:di + 0x17], ax
	mov	al, [cs:rec + 13]
	mov	[es:di + 0x04], al	; attribute
	mov	ax, [cs:rec + 14]
	mov	[es:di + 0x0D], ax	; time
	mov	ax, [cs:rec + 16]
	mov	[es:di + 0x0F], ax	; date
	mov	al, [cs:cur_drive]
	mov	ah, 0x80
	mov	[es:di + 0x05], ax	; network drive, or DOS handles it locally
	call	fill_sft_name

	pop	dx
	pop	cx
	pop	bx
	pop	si
	pop	ds
	clc
	retf	2

.open_fail:
	pop	dx
	pop	cx
	pop	bx
	pop	si
	pop	ds
	mov	ax, 0x02		; file not found
	stc
	retf	2

; ---- 2F/1108: read ---------------------------------------------------------
; ES:DI = SFT, CX = bytes wanted, destination is the DTA. Returns CX = bytes actually read.
.readfile:
	push	ds
	push	es
	push	si
	push	di
	push	bx
	push	edx

	mov	bx, [es:di + 0x0B]	; host handle
	movzx	edx, word [es:di + 0x15] ; position
	movzx	eax, word [es:di + 0x17]
	shl	eax, 16
	or	edx, eax

	push	es			; remember the SFT
	push	di
	mov	ds, [cs:sda_seg]
	mov	si, [cs:sda_off]
	add	si, [cs:sda_dta]
	les	di, [ds:si]		; ES:DI = caller's buffer
	db	0x0F, 0xFF, 0x05	; read -> AX = bytes transferred
	pop	di
	pop	es

	movzx	ecx, ax			; advance the file position by what we moved
	add	edx, ecx
	mov	[es:di + 0x15], dx
	shr	edx, 16
	mov	[es:di + 0x17], dx
	mov	cx, ax

	pop	edx
	pop	bx
	pop	di
	pop	si
	pop	es
	pop	ds
	clc
	retf	2

; ---- 2F/1106: close --------------------------------------------------------
.closefile:
	push	bx
	mov	bx, [es:di + 0x0B]
	db	0x0F, 0xFF, 0x06
	pop	bx
	clc
	retf	2

; ---- 2F/1117: create -------------------------------------------------------
.createfile:
	push	ds
	push	si
	push	bx
	push	cx

	mov	ds, [cs:sda_seg]
	mov	si, [cs:sda_off]
	add	si, SDA_FN1
	call	copy_path

	push	cs
	pop	ds
	mov	si, pathbuf
	db	0x0F, 0xFF, 0x09	; create/truncate -> BX = handle
	or	ax, ax
	jnz	.create_fail

	mov	[es:di + 0x0B], bx	; host handle
	xor	ax, ax
	mov	[es:di + 0x11], ax	; size 0
	mov	[es:di + 0x13], ax
	mov	[es:di + 0x15], ax	; position 0
	mov	[es:di + 0x17], ax
	mov	byte [es:di + 0x04], 0x20	; archive
	mov	al, [cs:cur_drive]
	mov	ah, 0x80
	mov	[es:di + 0x05], ax
	call	fill_sft_name

	pop	cx
	pop	bx
	pop	si
	pop	ds
	clc
	retf	2

.create_fail:
	pop	cx
	pop	bx
	pop	si
	pop	ds
	mov	ax, 0x05		; access denied
	stc
	retf	2

; ---- 2F/1109: write --------------------------------------------------------
; ES:DI = SFT, CX = bytes, source is the DTA. Grows the recorded size as it goes.
.writefile:
	push	ds
	push	es
	push	si
	push	di
	push	bx
	push	edx

	mov	bx, [es:di + 0x0B]
	movzx	edx, word [es:di + 0x15]
	movzx	eax, word [es:di + 0x17]
	shl	eax, 16
	or	edx, eax

	push	es			; remember the SFT, point DS:SI at the caller's data
	push	di
	mov	ds, [cs:sda_seg]
	mov	si, [cs:sda_off]
	add	si, [cs:sda_dta]
	lds	si, [si]
	db	0x0F, 0xFF, 0x0A	; write -> AX = bytes written
	pop	di
	pop	es

	movzx	ecx, ax
	add	edx, ecx		; new position
	mov	[es:di + 0x15], dx
	push	edx
	shr	edx, 16
	mov	[es:di + 0x17], dx
	pop	edx

	movzx	eax, word [es:di + 0x13]	; grow the size if we wrote past the end
	shl	eax, 16
	mov	ax, [es:di + 0x11]
	cmp	edx, eax
	jbe	.wr_done
	mov	[es:di + 0x11], dx
	push	edx
	shr	edx, 16
	mov	[es:di + 0x13], dx
	pop	edx
.wr_done:
	mov	cx, cx

	pop	edx
	pop	bx
	pop	di
	pop	si
	pop	es
	pop	ds
	clc
	retf	2

; ---- 2F/1113 delete, 2F/1111 rename, 2F/1103 mkdir, 2F/1101 rmdir ----------
.deletefile:
	mov	al, 0x0B
	jmp	.name_op
.mkdir:
	mov	al, 0x0D
	jmp	.name_op
.rmdir:
	mov	al, 0x0E
.name_op:
	push	ds
	push	si
	mov	[cs:opfn], al
	mov	ds, [cs:sda_seg]
	mov	si, [cs:sda_off]
	add	si, SDA_FN1
	call	copy_path
	push	cs
	pop	ds
	mov	si, pathbuf
	mov	al, [cs:opfn]
	cmp	al, 0x0B
	je	.op_del
	cmp	al, 0x0D
	je	.op_mkd
	db	0x0F, 0xFF, 0x0E
	jmp	.op_ret
.op_del:
	db	0x0F, 0xFF, 0x0B
	jmp	.op_ret
.op_mkd:
	db	0x0F, 0xFF, 0x0D
.op_ret:
	pop	si
	pop	ds
	or	ax, ax
	jnz	.op_fail
	clc
	retf	2
.op_fail:
	mov	ax, 0x05
	stc
	retf	2

.renamefile:
	push	ds
	push	es
	push	si
	push	di
	mov	ds, [cs:sda_seg]
	mov	si, [cs:sda_off]
	add	si, SDA_FN1
	call	copy_path		; source -> pathbuf
	mov	ds, [cs:sda_seg]
	mov	si, [cs:sda_off]
	add	si, SDA_FN2
	call	copy_path2		; target -> pathbuf2
	push	cs
	pop	ds
	push	cs
	pop	es
	mov	si, pathbuf
	mov	di, pathbuf2
	db	0x0F, 0xFF, 0x0C
	pop	di
	pop	si
	pop	es
	pop	ds
	or	ax, ax
	jnz	.ren_fail
	clc
	retf	2
.ren_fail:
	mov	ax, 0x05
	stc
	retf	2

; ---- 2F/1105: chdir --------------------------------------------------------
; Only validation is wanted: DOS copies the path into the CDS itself once we succeed
; (dosfns.c, "Some redirectors do not write back to the CDS").
.chdir:
	push	ds
	push	es
	push	si
	push	di

	mov	ds, [cs:sda_seg]
	mov	si, [cs:sda_off]
	add	si, SDA_FN1
	call	copy_path

	push	cs
	pop	ds
	push	cs
	pop	es
	mov	si, pathbuf
	mov	di, rec
	cmp	byte [cs:pathbuf], 0	; the root of the share always exists
	je	.cd_ok
	db	0x0F, 0xFF, 0x07	; stat
	or	ax, ax
	jnz	.cd_fail
	test	byte [cs:rec + 13], 0x10   ; must actually be a directory
	jz	.cd_fail

.cd_ok:
	pop	di
	pop	si
	pop	es
	pop	ds
	clc
	retf	2

.cd_fail:
	pop	di
	pop	si
	pop	es
	pop	ds
	mov	ax, 0x03		; path not found
	stc
	retf	2

; ---- 2F/1121: seek from end ------------------------------------------------
; DOS only asks for this on shared files it cannot resolve itself; everything else it
; computes from the SFT size we maintain. ES:DI = SFT, CX:DX = offset, returns DX:AX.
.lseek:
	push	bx
	movzx	eax, word [es:di + 0x13]	; file size
	shl	eax, 16
	mov	ax, [es:di + 0x11]
	movzx	ebx, cx				; signed 32-bit offset in CX:DX
	shl	ebx, 16
	mov	bx, dx
	add	eax, ebx
	mov	[es:di + 0x15], ax		; the new position is also the SFT's
	mov	edx, eax
	shr	edx, 16
	mov	[es:di + 0x17], dx
	pop	bx
	clc
	retf	2

; ---- 2F/1107: commit -------------------------------------------------------
; Nothing is buffered on our side, so this is always satisfied.
.commit:
	clc
	retf	2

; ---- 2F/110C: free space --------------------------------------------------
; Reported with 32KB clusters (64 sectors of 512) so the cluster counts still fit in the 16-bit
; registers DOS expects, even for a large share.
.diskspace:
	db	0x0F, 0xFF, 0x08	; EAX = free bytes, EDX = total bytes
	shr	eax, 15
	shr	edx, 15
	mov	bx, dx			; total clusters
	mov	dx, ax			; available clusters
	xor	ah, ah			; AH still holds 11h from the dispatch
	mov	al, 64			; sectors per cluster
	mov	cx, 512			; bytes per sector
	iret

.chain:
	jmp	far [cs:old2f]


; Claim the drive letter. Must run with DOS up, so the ROM build defers it to the idle
; interrupt; the .COM build calls it directly. Returns CF set if it could not.
do_install:
	mov	ax, 0x5D06		; SDA -> DS:SI
	int	0x21
	jc	.fail
	mov	[cs:sda_off], si
	mov	ax, ds
	mov	[cs:sda_seg], ax
	push	cs
	pop	ds

	; The SDA layout is not identical across DOS implementations, so find the current-DTA field
	; rather than trusting an offset: ask DOS for our own DTA, then look for it in the SDA.
	push	es
	mov	ah, 0x2F		; get DTA -> ES:BX
	int	0x21
	mov	dx, es
	pop	es
	push	ds
	mov	ds, [cs:sda_seg]
	mov	si, [cs:sda_off]
	xor	cx, cx
.scan:
	cmp	[si], bx
	jne	.scan_next
	cmp	[si + 2], dx
	je	.scan_hit
.scan_next:
	inc	si
	inc	cx
	cmp	cx, 0x80
	jb	.scan
	pop	ds
	jmp	.have_dta		; fall back to the documented offset
.scan_hit:
	pop	ds
	mov	[cs:sda_dta], cx
.have_dta:

	db	0x0F, 0xFF, 0x00	; is a share actually mounted on the host side?
	cmp	ax, 0x5346
	jne	.fail

	mov	ah, 0x52		; List of Lists -> ES:BX
	int	0x21
	mov	ax, [es:bx + 0x16]
	mov	dx, [es:bx + 0x18]
	mov	cl, [es:bx + 0x21]	; LASTDRIVE: how many CDS entries DOS actually built
	or	cl, cl
	jz	.fail
	cmp	cl, 26			; a byte read from a half-built List of Lists can be anything,
	ja	.fail			; and DOS never has more than Z:

	mov	[cs:cds_off], ax
	mov	[cs:cds_seg], dx
	mov	es, dx

	; Already holding a slot: refresh that one wherever the array has moved to. DOS reallocates
	; and rebuilds the CDS while processing CONFIG.SYS, which is what the periodic re-assert is
	; for; picking again here would strand the letter the guest has already been shown.
	cmp	byte [cs:installed], 0
	je	.pick
	mov	ch, [cs:cur_drive]
	cmp	ch, cl
	jb	.slot_ok
	jmp	.fail

	; Prefer S:, but never insist on it. LASTDRIVE is 5 until CONFIG.SYS raises it, and our first
	; -- in practice only -- chance to claim comes long before CONFIG.SYS is read: DOS replaces
	; INT 21h during its own startup and the machine stops re-chaining us once we report in. So
	; demanding entry 18 failed on every attempt and the share simply never appeared, silently.
	; Walk down from there for the highest FREE entry: the tail of a short array is C:, and
	; claiming that took the boot drive out from under DOS -- HIMEM.SYS "missing" one line later.
.pick:
	mov	ch, DRIVE
	cmp	cl, DRIVE
	ja	.try
	mov	ch, cl
	dec	ch
.try:
	call	cds_ptr			; ES:DI = &CDS[ch]
	; Nothing above proves the array is really there: at our first chance DOS may not have built
	; it yet, and every field we used came out of the same half-initialised structure. DOS lays
	; every entry down as "X:\" for its own letter, so require that before believing any of it.
	cmp	byte [es:di + 1], ':'
	jne	.next
	mov	al, [es:di]
	sub	al, 'A'
	cmp	al, ch
	jne	.next
	cmp	word [es:di + 0x43], 0	; flags: 0 = no drive here. Anything else is someone's.
	je	.slot_ok
.next:
	or	ch, ch
	jz	.fail			; no free letter at all -- try again next time
	dec	ch
	jmp	.try

.slot_ok:
	mov	[cs:cur_drive], ch
	call	cds_ptr
	mov	al, 'A'
	add	al, ch
	mov	[es:di + 0], al
	mov	byte [es:di + 1], ':'
	mov	byte [es:di + 2], '\'
	mov	byte [es:di + 3], 0
	mov	word [es:di + 0x43], 0x8000	; network drive
	mov	word [es:di + 0x45], 0xFFFF
	mov	word [es:di + 0x47], 0xFFFF
	mov	word [es:di + 0x4F], 2

	cmp	byte [cs:installed], 0	; announce the claim once, not on every refresh
	jne	.quiet
	mov	al, 'A'
	add	al, [cs:cur_drive]
	mov	[cs:msg_ok + 6], al
	mov	si, msg_ok
	call	putstr
.quiet:
	mov	byte [cs:installed], 1
	mov	bl, [cs:cur_drive]	; report the letter with it, so the machine's idea matches ours
	xor	bh, bh
	db	0x0F, 0xFF, 0x13	; tell the machine to stop re-chaining our vectors
	clc
	ret
.fail:
	stc
	ret

; ES:DI = &CDS[CH], from the array base do_install just read out of the List of Lists.
cds_ptr:
	push	ax
	push	bx
	push	dx
	mov	ax, 0x58		; DOS 4.0+ CDS entry size
	mov	bl, ch
	xor	bh, bh
	mul	bx
	add	ax, [cs:cds_off]
	mov	di, ax
	mov	es, [cs:cds_seg]
	pop	dx
	pop	bx
	pop	ax
	ret

installed	db 0
cur_drive	db DRIVE		; CDS entry actually claimed; see do_install
cds_off		dw 0
cds_seg		dw 0
msg_ok		db "SHFS: S: is the host share", 13, 10, 0
