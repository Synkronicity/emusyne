int ata_test() {
    unsigned checks=0,failures=0;
    const auto check=[&](bool good,const char *label){++checks;if(!good){++failures;std::printf("ATA FAIL: %s\n",label);}};
    XBOX::IDE::channel channel;std::string error;
    std::vector<u8> disk(4*512);for(size_t n=0;n<disk.size();++n)disk[n]=u8(n*13+5);
    // The test mounts raw sectors directly; a machine's disk comes through its frontend's reader.
    check(channel.hdd.load_raw(disk,error),"raw resident fixture");
    auto &hd=channel.drives[0];hd.image_size=disk.size();hd.heads=1;hd.spt=4;hd.cyls=1;
    std::vector<u8> disc(4*2048,0x6a);check(channel.mount_disc(disc,error),"resident optical fixture");
    channel.reset();
    u32 v=0;
    const auto read=[&](u16 port,u8 width=1){u32 value=0;check(channel.read(port,width,value),"valid port read");return value;};
    const auto write=[&](u16 port,u32 value,u8 width=1){check(channel.write(port,width,value),"valid port write");};
    check(read(0x1f2)==1 && read(0x1f3)==1 && read(0x1f4)==0 && read(0x1f5)==0,"disk reset signature");
    write(0x1f6,0xb0);check(read(0x1f4)==0x14 && read(0x1f5)==0xeb,"DVD independent reset signature");
    write(0x1f6,0xa0);check(read(0x1f4)==0 && read(0x1f5)==0,"disk signature survives selection");
    write(0x1f2,2);write(0x1f3,1);write(0x1f4,0);write(0x1f5,0);write(0x1f6,0xe0);write(0x1f7,0x20);
    check(channel.irq() && read(0x3f6)==0x58 && channel.irq(),"alternate status preserves pending IRQ");
    check(read(0x1f7)==0x58 && !channel.irq(),"status acknowledges selected IRQ");
    for(size_t n=512;n<1536;n+=2) {
        u32 data;channel.read(0x1f0,2,data);
        check(data==(u16(disk[n])|(u16(disk[n+1])<<8)),"two-sector resident PIO data");
        if(n==1022)check(hd.status==0x58 && channel.irq() && !hd.pending_next,"next sector ready without scheduler polling");
    }
    check(!(hd.status&8) && !hd.xfer_left,"read ends after requested sectors");
    read(0x1f7);write(0x1f0,0xbeef,2);check(!channel.hdd.dirty_clusters(),"unsolicited write cannot modify image");
    write(0x1f2,2);write(0x1f3,3);write(0x1f7,0x20);
    check(hd.status==0x51 && hd.error==0x10 && !hd.xfer_left,"out-of-range command rejects whole transfer");
    write(0x1f2,1);write(0x1f3,2);write(0x1f7,0x30);
    check(hd.status==0x58 && !channel.irq(),"initial write DRQ has no interrupt");
    for(size_t n=0;n<128;++n)channel.write(0x1f0,4,0x89abcdef);
    std::array<u8,512> modified{};channel.hdd.read(1024,modified);
    check(modified[0]==0xef && modified[1]==0xcd && modified[510]==0xab && modified[511]==0x89 && channel.irq(),"write completion commits bytes then IRQ");
    write(0x3f6,2);check(!channel.irq() && hd.irq,"nIEN masks external IRQ");
    write(0x3f6,0);check(channel.irq(),"unmask pending IRQ");
    write(0x1f6,0xb0);check(!channel.irq(),"nonselected disk releases IRQ");
    write(0x1f7,0xa1);check(channel.drives[1].status==0x58 && hd.status==0x50,"packet identify has separate status/buffer");
    check(read(0x1f0,2)==0x8580,"identify packet word0");
    write(0x3f6,6);check(hd.status==0x80 && channel.drives[1].status==0x80 && !channel.irq(),"SRST cancels both endpoints");
    write(0x3f6,0);write(0x1f6,0xa0);check(read(0x1f4)==0 && read(0x1f5)==0,"disk soft reset");
    write(0x1f6,0xb0);check(read(0x1f4)==0x14 && read(0x1f5)==0xeb,"packet soft reset");
    check(!channel.read(0x1f1,2,v) && !channel.write(0x3f6,2,0),"invalid register widths rejected");
    std::vector<u8> packet_data,packet_out;
    u8 cdb[12]{0x28,0,0,0,0,1,0,0,1};
    channel.optical.media_changed=false;
    check(channel.optical.command(cdb,12,packet_data,packet_out)==0 && packet_data.size()==2048 && packet_data[0]==0x6a,"SCSI READ10 uses resident optical bytes");
    // Existing PC raw backing still writes through its mapped buffer.
    ATA::core pc;pc.image=disk.data();pc.image_size=disk.size();pc.heads=1;pc.spt=4;pc.cyls=1;pc.reset();
    pc.write_reg(6,0xe0);pc.write_reg(2,1);pc.write_reg(3,1);pc.write_reg(7,0x30);
    for(unsigned n=0;n<256;++n)pc.write_data16(0x1234);
    check(disk[512]==0x34 && disk[513]==0x12 && pc.irq,"PC raw backing preserved");
    pc.read_reg(7);pc.write_data16(0xffff);check(disk[512]==0x34,"PC unsolicited write ignored");
    // FLUSH CACHE reaches the disk's owner; a drive without the command aborts it.
    pc.write_reg(6,0xe0);pc.write_reg(7,0xe7);
    check(pc.status==0x51 && pc.error==0x04,"FLUSH CACHE aborts where the owner has no flush");
    static unsigned flushes;flushes=0;
    pc.flush_at=[](void *)->bool{++flushes;return true;};
    pc.read_reg(7);pc.write_reg(7,0xe7);
    check(pc.status==0x50 && !pc.error && pc.irq && flushes==1,"FLUSH CACHE reaches the owner");
    pc.flush_at=[](void *)->bool{return false;};
    pc.read_reg(7);pc.write_reg(7,0xe7);
    check(pc.status==0x51 && pc.error==0x04 && pc.irq,"a failed flush reports an error");
    pc.flush_at=nullptr;
    pc.srst_held=pc.post_reset=pc.irq_taken=true;pc.reset();
    check(!pc.srst_held && !pc.post_reset && !pc.irq_taken,"reset clears stale protocol flags");

    auto board=std::make_unique<XBOX::core>(system_config{});auto &b=*board;
    b.describe_io();
    auto &catalog=get_hardware_catalog();
    const auto *mode=catalog.find_core_mode({"xbox.lle"});
    const auto *slot=mode?catalog.find_launch_resource_for_file_extension(*mode,".iso"):nullptr;
    check(slot && slot->id==catalog_id{"disc"} && slot->resource_id==catalog_id{"optical_disc"},"catalogue accepts DVD ISO launch");
    auto &dvd=b.pios.optical_drive;
    multi_file_set media;
    media.add_from_buf("test.iso","",disc.data(),disc.size());
    dvd.disc_drive.insert_disc(&b,dvd,media);
    media.clear(); // A GUI load releases this storage before execution.
    check(dvd.disc_drive.media_present && b.ata.optical.present(),"DVD frontend insert mounts owned media");
    b.ata.optical.media_changed=false;
    packet_data.clear();
    check(b.ata.optical.command(cdb,12,packet_data,packet_out)==0 && packet_data.size()==2048 && packet_data[0]==0x6a,"catalogue-mounted DVD feeds ATAPI READ10 after loader releases bytes");
    media.add_from_buf("bad.iso","",disc.data(),2047);
    dvd.disc_drive.insert_disc(&b,dvd,media);
    check(b.ata.disc.size()==disc.size(),"malformed replacement preserves existing DVD");
    dvd.disc_drive.remove_disc(&b);
    check(!dvd.disc_drive.media_present && !b.ata.optical.present() && !b.ata.disc.size(),"DVD eject releases media");
    packet_data.clear();
    check(b.ata.optical.command(cdb,12,packet_data,packet_out)!=0,"ejected DVD cannot return stale sectors");
    std::vector<u8> dma_source(131072);for(size_t n=0;n<dma_source.size();++n)dma_source[n]=u8(n*11+(n>>9));
    const auto pci=[&](u32 reg,u32 value){b.write_io(0xcf8,0x80004800|reg,4);b.write_io(0xcfc,value,4);};
    const auto put=[&](u32 address,u32 value){std::memcpy(b.ram_data()+address,&value,4);};
    const auto prd=[&](u32 slot,u32 address,u32 count,bool end){put(0x8000+slot*8,address);put(0x8004+slot*8,count|(end?0x80000000u:0));};
    const auto setup=[&] {
        b.reset();b.ata.hdd.load_raw(dma_source,error);b.ata.drives[0].image_size=dma_source.size();
        b.ata.drives[0].soft_reset();pci(0x20,0xff61);pci(0x50,2);pci(4,5);
        std::memset(b.ram_data()+0x300000,0xa5,131072);
        b.write_io(0xff64,0x8000,4);
    };
    // A transfer's interrupt comes as an event after the store that started it (ide_done_ticks).
    const auto done=[&]{if(b.ide_done_at)b.advance_devices(b.ide_done_at);};
    const auto command=[&](u8 op,u8 count=2) {
        b.write_io(0x1f6,0xe0,1);b.write_io(0x1f2,count,1);b.write_io(0x1f3,0,1);
        b.write_io(0x1f4,0,1);b.write_io(0x1f5,0,1);b.write_io(0x1f7,op,1);
    };
    setup();prd(0,0x300f00,600,false);prd(1,0x301f00,424,true);command(0xc8);
    check(b.ata.drives[0].dma_pending && !b.ata.irq() && b.ram_data()[0x300f00]==0xa5,"DMA command waits for START");
    b.write_io(0xff60,9,1);
    check(b.read_io(0xff62,1)==0 && b.ide_done_at && !b.ata.drives[0].dma_pending,"completion interrupt waits past the store that started the transfer");
    done();
    check(!b.stopped.valid && b.read_io(0xff62,1)==4 && b.ata.irq() && !b.ata.drives[0].dma_pending,"exact PRD completion status and IRQ");
    check(!std::memcmp(b.ram_data()+0x300f00,dma_source.data(),600) &&
          !std::memcmp(b.ram_data()+0x301f00,dma_source.data()+600,424),"scatter read spans page boundaries");
    b.write_io(0xff62,4,1);check(b.read_io(0xff62,1)==0 && b.ata.irq(),"BM W1C does not acknowledge device");
    b.read_io(0x3f6,1);check(b.read_io(0xff62,1)==0,"high IRQ does not relatch without a new edge");
    b.read_io(0x1f7,1);check(!b.ata.irq(),"device status clears IRQ separately");
    setup();prd(0,0x300000,512,true);command(0xc8);b.write_io(0xff60,9,1);
    check(b.read_io(0xff62,1)==0 && b.ata.drives[0].dma_pending && b.ata.drives[0].dma_position==512 && !b.ata.irq(),"short PRD leaves device requesting remainder without invented IRQ/error");
    b.write_io(0xff60,0,1);prd(0,0x301000,512,true);b.write_io(0xff60,9,1);
    check(!b.ata.drives[0].dma_pending && !std::memcmp(b.ram_data()+0x301000,dma_source.data()+512,512),"new PRD completes remaining device data");
    setup();prd(0,0x300000,2048,true);command(0xc8,1);b.write_io(0xff60,9,1);done();
    check(b.read_io(0xff62,1)==5 && b.ram_data()[0x300200]==0xa5,"oversized PRD leaves active until driver stops");
    b.write_io(0xff60,0,1);check(b.read_io(0xff62,1)==4,"stop clears active only");
    setup();prd(0,0x300000,0,true);command(0xc8,128);b.write_io(0xff60,9,1);done();
    check(b.read_io(0xff62,1)==4 && !std::memcmp(b.ram_data()+0x300000,dma_source.data(),65536),"zero PRD count means 64KiB");
    setup();prd(0,0x300000,1024,true);command(0xca);b.write_io(0xff60,1,1);done();
    std::array<u8,1024> written{};b.ata.hdd.read(0,written);
    check(b.read_io(0xff62,1)==4 && std::all_of(written.begin(),written.end(),[](u8 v){return v==0xa5;}),"gather DMA commits session disk then completes");
    setup();prd(0,0x300000,1024,true);command(0xc8);b.write_io(0xff60,1,1);
    check(b.read_io(0xff62,1)==2 && !b.ata.irq() && b.ata.drives[0].dma_position==0,"direction mismatch has controller error without false device completion");
    check(b.ide_pci.dma_fault_status==0x2000,"controller bus error records PCI master abort");
    pci(4,0x20000005);check(!b.ide_pci.dma_fault_status,"PCI error status W1C");
    setup();prd(0,0x30ff00,1024,true);command(0xc8);b.write_io(0xff60,9,1);
    check(b.read_io(0xff62,1)==2 && b.ram_data()[0x30ff00]==0xa5,"64KiB region crossing rejected before data mutation");
    setup();prd(0,XBOX::core::ram_size-512,1024,true);command(0xc8);b.write_io(0xff60,9,1);
    check(b.read_io(0xff62,1)==2 && !b.stopped.valid,"unmapped DMA target becomes controller bus error");
    setup();prd(0,0x300000,1024,true);pci(4,1);command(0xc8);b.write_io(0xff60,9,1);
    check(b.read_io(0xff62,1)==1 && b.ram_data()[0x300000]==0xa5,"PCI bus-master enable gates transfers");
    pci(4,5);done();check(b.read_io(0xff62,1)==4,"enabling bus master releases waiting transfer");
    setup();b.ata.mount_disc(disc,error);b.ata.optical.media_changed=false;
    prd(0,0x300000,2048,true);b.write_io(0x1f6,0xb0,1);b.write_io(0x1f1,1,1);b.write_io(0x1f7,0xa0,1);
    b.write_io(0xff60,9,1);check(b.read_io(0xff62,1)==1,"START can precede packet data request");
    for(unsigned n=0;n<12;n+=2)b.write_io(0x1f0,cdb[n]|(u16(cdb[n+1])<<8),2);
    done();
    check(!b.stopped.valid && b.read_io(0xff62,1)==4 && b.ata.drives[1].sec_count==3 && b.ram_data()[0x300000]==0x6a && b.ram_data()[0x3007ff]==0x6a,"ATAPI READ10 packet DMA completes with data and reason");
    // Drive timing (option xbox_drive_timing): instant completes inside the store that started the
    // transfer; realistic waits as long as the drive would have (a first read seeks and turns).
    b.option_changed("xbox_drive_timing",0);
    setup();prd(0,0x300000,1024,true);command(0xc8);b.write_io(0xff60,9,1);
    check(b.read_io(0xff62,1)==4 && !b.ide_done_at,"instant drive timing completes inside the starting store");
    b.option_changed("xbox_drive_timing",2);
    setup();prd(0,0x300000,1024,true);command(0xc8);b.write_io(0xff60,9,1);
    check(b.read_io(0xff62,1)==0 && b.ide_done_at>b.now()+1'000'000,"realistic hard disk read waits out its seek and rotation");
    done();check(b.read_io(0xff62,1)==4,"realistic hard disk read completes when served");
    // After a reset (and a tray close) the realistic drive spins up first (optical_spin_up_ticks): until
    // then a read answers CHECK CONDITION, NOT READY / becoming ready (02/04/01), and the kernel retries.
    setup();b.ata.mount_disc(disc,error);b.ata.optical.media_changed=false;
    prd(0,0x300000,2048,true);b.write_io(0x1f6,0xb0,1);b.write_io(0x1f1,1,1);b.write_io(0x1f7,0xa0,1);
    b.write_io(0xff60,9,1);
    for(unsigned n=0;n<12;n+=2)b.write_io(0x1f0,cdb[n]|(u16(cdb[n+1])<<8),2);
    check((b.read_io(0x1f7,1)&1) && (b.read_io(0x1f1,1)>>4)==2 && b.ram_data()[0x300000]==0xa5,
          "realistic DVD read while the disc spins up is not ready");
    setup();b.optical_ready_at=0; // spun up
    b.ata.mount_disc(disc,error);b.ata.optical.media_changed=false;
    prd(0,0x300000,2048,true);b.write_io(0x1f6,0xb0,1);b.write_io(0x1f1,1,1);b.write_io(0x1f7,0xa0,1);
    b.write_io(0xff60,9,1);
    for(unsigned n=0;n<12;n+=2)b.write_io(0x1f0,cdb[n]|(u16(cdb[n+1])<<8),2);
    check(b.read_io(0xff62,1)==0 && b.ide_done_at>b.now()+20'000'000,"realistic DVD read waits out its seek");
    done();check(b.read_io(0xff62,1)==4 && b.ram_data()[0x300000]==0x6a,"realistic DVD read completes when served");
    b.option_changed("xbox_drive_timing",1);
#if XBOX_BOOT_DIAG
    XBOX::boot_capture trace;
    for(unsigned n=0;n<trace.capacity+17;++n)trace.append({.address=n,.kind=XBOX::event_kind::io_write});
    check(trace.size==trace.capacity && trace.dropped==17 && trace.at(0).address==17 && trace.at(trace.size-1).address==trace.capacity+16,"diagnostic ring retains newest events in order");
#endif
    std::printf("Xbox ATA checks=%u failures=%u\n",checks,failures);return failures?1:0;
}

void prepare_ata_cpu(XBOX::core &b) {
    const u8 loop[]{0xb8,0x11,0x11,0x11,0x11,0xa3,0,0,0x31,0,0xeb,0xf4};
    const u8 start[]{0x66,0xba,0x60,0xff,0xb0,9,0xee,0xe9,0xf4,0xef,0xff,0xff};
    std::memcpy(b.ram_data()+0x18000,loop,sizeof loop);
    std::memcpy(b.ram_data()+0x19000,start,sizeof start);
    const u8 translated[]{0xa1,0,0,0,0x40,0xa3,0,0,0x31,0,0xeb,0xf4};
    const u8 reload[]{0x0f,0x20,0xd8,0x0f,0x22,0xd8,0xe9,0xf5,0xef,0xff,0xff};
    std::memcpy(b.ram_data()+0x1a000,translated,sizeof translated);
    std::memcpy(b.ram_data()+0x1b000,reload,sizeof reload);
    const u32 pde=0x3007,pte=0x200007,old_data=0x33333333,new_data=0x44444444;
    std::memcpy(b.ram_data()+0x1400,&pde,4);std::memcpy(b.ram_data()+0x3000,&pte,4);
    std::memcpy(b.ram_data()+0x200000,&old_data,4);std::memcpy(b.ram_data()+0x201000,&new_data,4);
    std::vector<u8> image(512,0x90);std::memcpy(image.data(),loop,sizeof loop);
    for(unsigned n=1;n<=4;++n)image[n]=0x22;
    std::string error;b.ata.hdd.load_raw(std::move(image),error);b.ata.drives[0].image_size=512;b.ata.drives[0].soft_reset();
}

struct ata_cpu_context {XBOX::core *board;bool native;u32 checks{},failures{};};
int ata_cpu_payload(void *pointer) {
    auto &t=*static_cast<ata_cpu_context *>(pointer);auto &b=*t.board;auto &cpu=b.cpu;
    const auto check=[&](bool good){++t.checks;t.failures+=!good;return good;};
    const auto get=[&](u32 a){u32 value;std::memcpy(&value,b.ram_data()+a,4);return value;};
    const auto put=[&](u32 a,u32 value){std::memcpy(b.ram_data()+a,&value,4);};
    cpu.set_native_enabled(t.native);cpu.regs.CS=8;cpu.regs.SS=cpu.regs.DS=cpu.regs.ES=0x10;
    for(auto &d:cpu.segd)d.pl=0;
    cpu.regs.F.unpack(2);cpu.regs.CR0|=0x10000;cpu.regs.EIP=0x18000;cpu.native_mask_refresh();
    const auto before=cpu.native_debug().entries_native;
    b.run_cycles(2'000'000);
    if(!check(get(0x310000)==0x11111111 && !b.stopped.valid))return 1;
    if(!check(!t.native || cpu.native_debug().entries_native>before))return 1;
    const auto pci=[&](u32 reg,u32 value){b.write_io(0xcf8,0x80004800|reg,4);b.write_io(0xcfc,value,4);};
    pci(0x20,0xff61);pci(0x50,2);pci(4,5);
    put(0x8000,0x18000);put(0x8004,0x80000200);b.write_io(0xff64,0x8000,4);
    b.write_io(0x1f6,0xe0,1);b.write_io(0x1f2,1,1);b.write_io(0x1f3,0,1);
    b.write_io(0x1f4,0,1);b.write_io(0x1f5,0,1);b.write_io(0x1f7,0xc8,1);
    check(b.ata.drives[0].dma_pending && get(0x18001)==0x11111111);
    cpu.regs.EIP=0x19000;cpu.native_mask_refresh();b.run_cycles(2'000'000);
    check(!b.stopped.valid && !cpu.shutdown && get(0x18001)==0x22222222 && get(0x310000)==0x22222222);
    check(b.read_io(0xff62,1)==4 && !b.ata.drives[0].dma_pending && b.ata.irq());
    b.read_io(0x1f7,1);b.write_io(0xff62,4,1);b.write_io(0xff60,0,1);
    // Read the modified code back into the resident disk, allocating its first
    // private cluster inside EL1. No host file call is available here.
    b.write_io(0x1f2,1,1);b.write_io(0x1f3,0,1);b.write_io(0x1f7,0xca,1);b.write_io(0xff60,1,1);
    std::array<u8,512> data{};b.ata.hdd.read(0,data);
    check(!b.stopped.valid && b.ata.hdd.dirty_clusters()==1 && !std::memcmp(data.data(),b.ram_data()+0x18000,512));
    b.read_io(0x1f7,1);b.write_io(0xff62,4,1);b.write_io(0xff60,0,1);
    cpu.regs.EIP=0x1a000;cpu.native_mask_refresh();b.run_cycles(2'000'000);
    check(get(0x310000)==0x33333333);
    data.fill(0);const u32 replacement_pte=0x201007;std::memcpy(data.data(),&replacement_pte,4);b.ata.hdd.write(0,data);
    put(0x8000,0x3000);b.write_io(0x1f2,1,1);b.write_io(0x1f3,0,1);b.write_io(0x1f7,0xc8,1);b.write_io(0xff60,9,1);
    cpu.regs.EIP=0x1b000;cpu.native_mask_refresh();b.run_cycles(2'000'000);
    check(!b.stopped.valid && !cpu.shutdown && get(0x310000)==0x44444444);
    return t.failures?1:0;
}
