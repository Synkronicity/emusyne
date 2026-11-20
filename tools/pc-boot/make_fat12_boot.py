#!/usr/bin/env python3
# Build a bootable FAT12 1.44M floppy image for the Emusyne PC/386 core.
# The boot sector carries a real BPB and INT-13 chain-loads KERNEL.BIN (data cluster 2) to
# 0800:0000, then jumps to it. KERNEL.BIN prints a banner (INT 10) and echoes keys (INT 16).
# Proves the full DOS-style boot + runtime path end to end. Usage: python3 make_fat12_boot.py out.img
import struct, sys
SECSZ, SPT, HEADS, CYLS = 512, 18, 2, 80
def build():
    img = bytearray(b'\xF6' * (CYLS*HEADS*SPT*SECSZ))
    boot = bytearray(SECSZ)
    boot[0:3] = bytes([0xEB,0x3C,0x90]); boot[3:11] = b'EMUSYNE '
    struct.pack_into('<H',boot,11,512); boot[13]=1; struct.pack_into('<H',boot,14,1)
    boot[16]=2; struct.pack_into('<H',boot,17,224); struct.pack_into('<H',boot,19,2880)
    boot[21]=0xF0; struct.pack_into('<H',boot,22,9); struct.pack_into('<H',boot,24,18)
    struct.pack_into('<H',boot,26,2); boot[38]=0x29; struct.pack_into('<I',boot,39,0x12345678)
    boot[43:54]=b'EMUSYNE OS '; boot[54:62]=b'FAT12   '
    code=bytearray()
    def e(*b): code.extend(b)
    e(0xFA,0x31,0xC0,0x8E,0xD8,0x8E,0xC0,0x8E,0xD0,0xBC,0x00,0x7C,0xFB)   # segs+stack
    e(0xB4,0x00,0x32,0xD2,0xCD,0x13)                                      # disk reset
    e(0xB8,0x00,0x08,0x8E,0xC0,0xBB,0x00,0x00,0xB8,0x04,0x02,0xB9,0x10,0x00,0xB6,0x01,0xB2,0x00,0xCD,0x13)  # read LBA33 x4 -> 0800:0
    e(0x72,0x02,0xEA,0x00,0x00,0x00,0x08,0xF4,0xEB,0xFD)                  # jc err; jmp 0800:0; err hlt
    boot[0x3E:0x3E+len(code)]=code; boot[510]=0x55; boot[511]=0xAA
    img[0:512]=boot
    def set_fat(fat,cl,val):
        o=(cl*3)//2
        if cl&1: fat[o]=(fat[o]&0x0F)|((val<<4)&0xF0); fat[o+1]=(val>>4)&0xFF
        else: fat[o]=val&0xFF; fat[o+1]=(fat[o+1]&0xF0)|((val>>8)&0x0F)
    fat=bytearray(9*512); fat[0]=0xF0; fat[1]=0xFF; fat[2]=0xFF
    for c in range(2,5): set_fat(fat,c,c+1)
    set_fat(fat,5,0xFFF)
    img[512:512+len(fat)]=fat; img[10*512:10*512+len(fat)]=fat
    root=bytearray(224*32)
    d=bytearray(32); d[0:8]=b'KERNEL  '; d[8:11]=b'BIN'; d[11]=0x20
    struct.pack_into('<H',d,26,2); struct.pack_into('<I',d,28,4*512); root[0:32]=d
    vl=bytearray(32); vl[0:11]=b'EMUSYNE OS '; vl[11]=0x08; root[32:64]=vl
    img[19*512:19*512+len(root)]=root
    k=bytearray()
    def ke(*b): k.extend(b)
    ke(0x0E,0x1F,0xBE,0,0); si=len(k)-2
    ke(0xAC,0x08,0xC0,0x74,0x06,0xB4,0x0E,0xCD,0x10,0xEB,0xF5)   # print loop
    ke(0xB4,0x00,0xCD,0x16,0xB4,0x0E,0xCD,0x10,0xEB,0xF6)        # int16 read / int10 echo
    msg=len(k); k.extend(b"\r\nEMUSYNE OS 1.0 booted from FAT12 floppy via INT13 chain-load.\r\nInteractive (INT16 read / INT10 echo):\r\n\0")
    struct.pack_into('<H',k,si,msg); k.extend(b'\0'*(4*512-len(k)))
    img[33*512:33*512+len(k)]=k
    return img
if __name__=='__main__':
    out=sys.argv[1] if len(sys.argv)>1 else 'emusyneos.img'
    open(out,'wb').write(bytes(build())); print(f"wrote {out} (FAT12 1.44M bootable)")
