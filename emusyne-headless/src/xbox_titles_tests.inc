// A disc's title (XBOX::read_disc_title) from a synthetic XDVDFS game partition: the descriptor at
// sector 32, directories as trees of entries, default.xbe's certificate; whether the title draws
// widescreen, Dead or Alive Ultimate's by the second disc's DOA2/ data.
int titles_test() {
    u32 checks=0,failures=0;
    const auto check=[&](bool good,const char *label) {
        ++checks;if(!good){++failures;std::printf("TITLES FAIL: %s\n",label);}
    };
    constexpr u32 sector=2048;
    struct entry { const char *name; u32 sector, bytes; u8 attributes; };
    // A partition: root directory at sector 33, a subdirectory at 34, default.xbe at 35, another
    // file at 36. A directory's entries chain through their right subtrees, but for the last two
    // of the root's, which hang to the left of the first, as a tree may.
    const auto build=[&](u32 title,const char *subdirectory,const char *subdirectory_file,bool subdirectory_is_dir) {
        std::vector<u8> disc(40*sector);
        const auto put32=[&](u32 at,u32 value){for(u32 n=0;n<4;++n)disc[at+n]=u8(value>>(8*n));};
        const auto put16=[&](u32 at,u16 value){disc[at]=u8(value);disc[at+1]=u8(value>>8);};
        const auto directory=[&](u32 at_sector,const std::vector<entry> &entries,bool left) {
            u32 at=at_sector*sector,offset=0;
            std::vector<u32> offsets;
            for(const auto &e:entries){offsets.push_back(offset);offset+=(14+u32(std::strlen(e.name))+3)&~3u;}
            for(size_t n=0;n<entries.size();++n) {
                const u32 here=at+offsets[n];
                const u16 next=n+1<entries.size()?u16(offsets[n+1]/4):0;
                put16(here,left && n==0?next:0);put16(here+2,left && n==0?0:next);
                put32(here+4,entries[n].sector);put32(here+8,entries[n].bytes);
                disc[here+12]=entries[n].attributes;disc[here+13]=u8(std::strlen(entries[n].name));
                std::memcpy(&disc[here+14],entries[n].name,std::strlen(entries[n].name));
            }
            return offset;
        };
        std::memcpy(&disc[32*sector],"MICROSOFT*XBOX*MEDIA",20);
        std::vector<entry> root{{"media",37,sector,0x10},{"default.xbe",35,sector,0x80}};
        if(subdirectory)root.push_back({subdirectory,subdirectory_is_dir?34u:36u,sector,u8(subdirectory_is_dir?0x10:0x80)});
        put32(32*sector+0x14,33);put32(32*sector+0x18,directory(33,root,true));
        if(subdirectory && subdirectory_is_dir)directory(34,{{subdirectory_file,36,sector,0x80}},false);
        // default.xbe: base 10000h, the certificate at 10200h (title ID at +8, its name from +0Ch).
        const u32 xbe=35*sector;
        std::memcpy(&disc[xbe],"XBEH",4);put32(xbe+0x104,0x10000);put32(xbe+0x118,0x10200);
        put32(xbe+0x200+8,title);
        const char *name="TEST TITLE";
        for(u32 n=0;name[n];++n)disc[xbe+0x200+0x0c+n*2]=u8(name[n]);
        return disc;
    };
    {
        const auto disc=build(0x4d530064,nullptr,nullptr,false);
        const auto title=XBOX::read_disc_title(disc.data(),disc.size());
        check(title.id==0x4d530064 && title.name=="TEST TITLE","default.xbe's certificate: title ID and name");
        check(title.widescreen,"a listed title draws widescreen (Halo 2)");
    }
    {
        const auto disc=build(0x4d530051,nullptr,nullptr,false);
        const auto title=XBOX::read_disc_title(disc.data(),disc.size());
        check(title.id==0x4d530051 && !title.widescreen,"an unlisted title draws 4:3 (Conker)");
    }
    {
        auto disc=build(0x4d530064,nullptr,nullptr,false);
        disc[32*sector]='X';
        const auto title=XBOX::read_disc_title(disc.data(),disc.size());
        check(!title.id && title.name.empty() && !title.widescreen,"no descriptor: no title");
        check(!XBOX::read_disc_title(disc.data(),31*sector).id,"a partition too short for its descriptor: no title");
    }
    // The certificate's game region (+A0h), which the region Automatic picks from.
    {
        auto disc=build(0x4d530051,nullptr,nullptr,false);
        check(!XBOX::read_disc_title(disc.data(),disc.size()).regions,"a certificate that names no region: none");
        for(u32 n=0;n<4;++n)disc[35*sector+0x200+0xa0+n]=u8(0x80000006u>>(8*n));
        check(XBOX::read_disc_title(disc.data(),disc.size()).regions==6,"the game region: Japan and the rest of the world, without the manufacturing bit");
    }
    // The certificate's signature key (+C0h) and its alternate titles (+5Ch) with their keys (+D0h).
    {
        auto disc=build(0x4d530051,nullptr,nullptr,false);
        const u32 cert=35*sector+0x200;
        for(u32 n=0;n<16;++n)disc[cert+0xc0+n]=u8(0x40+n);
        for(u32 n=0;n<4;++n)disc[cert+0x5c+4+n]=u8(0x4d530052u>>(8*n));
        for(u32 n=0;n<16;++n)disc[cert+0xd0+16+n]=u8(0x80+n);
        const auto title=XBOX::read_disc_title(disc.data(),disc.size());
        bool keys=title.alternate_ids[0]==0 && title.alternate_ids[1]==0x4d530052;
        for(u32 n=0;n<16;++n)keys&=title.signature_key[n]==u8(0x40+n) && title.alternate_signature_keys[1][n]==u8(0x80+n);
        check(keys,"the certificate's signature key and an alternate title's");
    }
    // Dead or Alive Ultimate's discs share 54430006: widescreen only with DOA2/datadvd.afs, the
    // directory's name in any case, and only as a directory.
    check(!XBOX::read_disc_title(build(0x54430006,nullptr,nullptr,false).data(),40*sector).widescreen,
          "DOA Ultimate without DOA2/: the first disc");
    {
        const auto disc=build(0x54430006,"DOA2","datadvd.afs",true);
        const auto title=XBOX::read_disc_title(disc.data(),disc.size());
        check(title.id==0x54430006 && title.widescreen,"DOA Ultimate with DOA2/datadvd.afs: Dead or Alive 2 Ultimate");
    }
    check(XBOX::read_disc_title(build(0x54430006,"doa2","DATADVD.AFS",true).data(),40*sector).widescreen,
          "file names match in any case");
    check(!XBOX::read_disc_title(build(0x54430006,"DOA2","other.afs",true).data(),40*sector).widescreen,
          "DOA2/ without datadvd.afs");
    check(!XBOX::read_disc_title(build(0x54430006,"DOA2",nullptr,false).data(),40*sector).widescreen,
          "a file named DOA2 is no directory");
    check(!XBOX::read_disc_title(build(0x4d530051,"DOA2","datadvd.afs",true).data(),40*sector).widescreen,
          "the DOA2/ data counts only for DOA Ultimate's title ID");
    std::printf("Xbox titles: %u checks, %u failures\n",checks,failures);
    return failures?1:0;
}
