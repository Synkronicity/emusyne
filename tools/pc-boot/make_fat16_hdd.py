#!/usr/bin/env python3
# Build a bootable-less FAT16 hard-disk image (MBR + one partition) and pack files into its root.
# Usage: make_fat16_hdd.py <out.img> <cyls> <heads> <spt> <file1> [file2 ...]
import struct, sys, os
def build(out, CYLS, HEADS, SPT, files):
    SEC=512; TOTAL=CYLS*HEADS*SPT; img=bytearray(TOTAL*SEC)
    PSTART=SPT; PSECS=TOTAL-PSTART
    def chs(lba):
        c=lba//(HEADS*SPT); h=(lba//SPT)%HEADS; s=lba%SPT+1
        return bytes([h,((c>>2)&0xC0)|(s&0x3F),c&0xFF])
    mbr=bytearray(SEC); pe=bytearray(16)
    pe[0]=0x80; pe[1:4]=chs(PSTART); pe[4]=0x06; pe[5:8]=chs(TOTAL-1)
    struct.pack_into('<I',pe,8,PSTART); struct.pack_into('<I',pe,12,PSECS)
    mbr[0x1BE:0x1CE]=pe; mbr[510]=0x55; mbr[511]=0xAA; img[0:SEC]=mbr
    SPC=4; NFAT=2; NROOT=512; RESV=1
    rootsec=(NROOT*32+SEC-1)//SEC
    FATSZ=1
    for fsz in range(1,512):
        clusters=(PSECS-(RESV+NFAT*fsz+rootsec))//SPC
        if ((clusters+2)*2+SEC-1)//SEC<=fsz: FATSZ=fsz; break
    clusters=(PSECS-(RESV+NFAT*FATSZ+rootsec))//SPC
    vbr=bytearray(SEC); vbr[0:3]=bytes([0xEB,0x3C,0x90]); vbr[3:11]=b'MSDOS5.0'
    struct.pack_into('<H',vbr,11,SEC); vbr[13]=SPC; struct.pack_into('<H',vbr,14,RESV)
    vbr[16]=NFAT; struct.pack_into('<H',vbr,17,NROOT); struct.pack_into('<H',vbr,19,0)
    vbr[21]=0xF8; struct.pack_into('<H',vbr,22,FATSZ)
    struct.pack_into('<H',vbr,24,SPT); struct.pack_into('<H',vbr,26,HEADS)
    struct.pack_into('<I',vbr,28,PSTART); struct.pack_into('<I',vbr,32,PSECS)
    vbr[36]=0x80; vbr[38]=0x29; struct.pack_into('<I',vbr,39,0x1234ABCD)
    vbr[43:54]=b'DOOM_HD    '; vbr[54:62]=b'FAT16   '; vbr[510]=0x55; vbr[511]=0xAA
    img[PSTART*SEC:(PSTART+1)*SEC]=vbr
    fat=bytearray(FATSZ*SEC)
    struct.pack_into('<H',fat,0,0xFFF8); struct.pack_into('<H',fat,2,0xFFFF)
    root=bytearray(NROOT*32)
    databases=(PSTART+RESV+NFAT*FATSZ+rootsec)
    next_clu=2; ri=0
    def name83(fn):
        b=os.path.basename(fn).upper(); n,_,e=b.partition('.')
        return n[:8].ljust(8).encode('latin1')+e[:3].ljust(3).encode('latin1')
    for fn in files:
        data=open(fn,'rb').read(); nclu=max(1,(len(data)+SPC*SEC-1)//(SPC*SEC))
        start=next_clu
        for k in range(nclu):
            c=start+k
            struct.pack_into('<H',fat,c*2, 0xFFFF if k==nclu-1 else c+1)
        off=(databases+(start-2)*SPC)*SEC; img[off:off+len(data)]=data
        de=bytearray(32); de[0:11]=name83(fn); de[11]=0x20
        struct.pack_into('<H',de,26,start); struct.pack_into('<I',de,28,len(data))
        root[ri:ri+32]=de; ri+=32; next_clu+=nclu
    for n in range(NFAT):
        base=(PSTART+RESV+n*FATSZ)*SEC; img[base:base+len(fat)]=fat
    rb=(PSTART+RESV+NFAT*FATSZ)*SEC; img[rb:rb+len(root)]=root
    open(out,'wb').write(bytes(img)); print(f"{out}: {TOTAL}s ({TOTAL*SEC//1024}KB) FATsz={FATSZ} clusters={clusters} files={len(files)}")
if __name__=='__main__':
    build(sys.argv[1], int(sys.argv[2]), int(sys.argv[3]), int(sys.argv[4]), sys.argv[5:])
