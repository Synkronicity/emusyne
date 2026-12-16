int eeprom_test() {
    u32 checks=0,failures=0;
    const auto check=[&](bool good,const char *label) {
        ++checks;if(!good){++failures;std::printf("EEPROM FAIL: %s\n",label);}
    };
    std::array<u8,256> image{};
    for(u32 n=0;n<256;++n)image[n]=n*73+19;
    XBOX::eeprom_device device;
    using outcome=XBOX::eeprom_device::result;
    u16 data=0;
    check(device.transfer(true,3,0,data,0,0)==outcome::unavailable,"missing image is not an absent slave or zeros");
    check(!device.load(std::span(image).first(255)) && !device.loaded,"short image rejected");
    check(device.load(image),"exact image loads");
    check(!device.load(std::span<const u8>()) && device.bytes==image,"failed reload preserves image");
    for(u32 offset=0;offset<256;++offset) {
        data=0xab00;
        check(device.transfer(true,2,offset,data,0,0)==outcome::ack && data==(0xab00|image[offset]),"byte read preserves host high lane");
        check(device.transfer(true,3,offset,data,0,0)==outcome::ack &&
              data==(image[offset]|(u16(image[(offset+1)%256])<<8)),"word read is sequential including full-device wrap");
    }
    data=255;check(device.transfer(false,1,0,data,0,0)==outcome::ack,"send-byte sets current address");
    data=0;device.transfer(true,1,0,data,0,0);check(data==image[255],"receive-byte uses current address");
    device.transfer(true,1,0,data,0,0);check(data==image[0],"receive-byte increments and wraps");
    // Every page-end word write wraps within its page, not into the next page.
    for(u32 offset=7;offset<256;offset+=8) {
        device.load(image);data=0x5aa5;
        check(device.transfer(false,3,offset,data,10,100)==outcome::ack && device.bytes==image && !device.dirty,"write waits for internal program cycle");
        const u64 due=100+device.write_ticks;
        device.advance(due-1);check(device.bytes==image && device.program.count==2,"no early EEPROM program");
        data=0x1234;
        check(device.transfer(true,3,offset,data,due-1,due+100)==outcome::nack && data==0x1234,
              "busy at address ACK remains NACK even if STOP is after ready");
        device.advance(due);
        auto expected=image;expected[offset]=0xa5;expected[offset&0xf8]=0x5a;
        check(device.bytes==expected && device.dirty && !device.program.count,"page-wrap commits exactly two bytes");
        check(device.transfer(true,0,0,data,due,due)==outcome::ack,"ready ACK polling");
    }
    device.load(image);data=0x69;device.transfer(false,2,4,data,0,100);
    device.rebase_clock(1000);
    check(device.program.due==device.write_ticks-900 && device.bytes==image,"board clock reset preserves remaining program time");
    device.advance(device.write_ticks-900);
    check(device.bytes[4]==0x69 && device.dirty,"program completes after clock reset");
    device.rebase_clock(device.write_ticks);
    check(device.bytes[4]==0x69 && device.loaded,"reset retains nonvolatile contents");

    auto board=std::make_unique<XBOX::core>(system_config{});auto &b=*board;
    const auto pci=[&](u32 reg,u32 value){b.write_io(0xcf8,0x80000900|reg,4);b.write_io(0xcfc,value,4);};
    const auto setup=[&]{b.reset();b.smbus.eeprom.load(image);pci(0x14,0xc001);pci(4,1);};
    const auto transfer=[&](bool read,u8 type,u8 offset,u16 value) {
        b.write_io(0xc000,0x37,1);b.write_io(0xc004,read?0xa9:0xa8,1);
        b.write_io(0xc008,offset,1);b.write_io(0xc006,value,2);b.write_io(0xc002,0x18|type,1);
    };
    setup();transfer(true,3,255,0x1234);
    const u64 read_due=b.smbus.io.due;
    b.advance_devices(read_due-1);check(b.smbus.io.pending && b.smbus.io.data==0x1234,"host cannot read before bus completion");
    b.advance_devices(read_due);
    check(!b.stopped.valid && !b.smbus.io.pending && b.smbus.io.status==0x10 &&
          b.smbus.io.data==(image[255]|(u16(image[0])<<8)) &&
          (b.lpc.device_irqs.IF&(1u<<unsigned(XBOX::irq_source::smbus))),"EEPROM word completion drives host IRQ");
    setup();transfer(false,3,7,0x1234);const u64 abort_due=b.smbus.io.due;
    b.write_io(0xc002,0x33,1);b.advance_devices(abort_due);
    check(b.smbus.eeprom.bytes==image && !b.smbus.eeprom.program.count && !b.smbus.io.transactions,"host abort never issues device write");
    setup();transfer(false,3,7,0x1234);b.master_cycles=b.smbus.io.due;b.advance_devices(b.master_cycles);
    const u64 write_due=b.smbus.eeprom.program.due;
    check(b.smbus.io.status==0x10 && b.smbus.eeprom.program.count==2 && b.smbus.eeprom.bytes==image,"host completes before EEPROM finishes programming");
    transfer(true,3,7,0x4321);b.master_cycles=b.smbus.io.due;b.advance_devices(b.master_cycles);
    check(b.smbus.io.status==4 && b.smbus.io.data==0x4321 && !b.stopped.valid,"busy EEPROM NACK becomes host protocol error");
    b.master_cycles=write_due;transfer(true,3,7,0);b.master_cycles=b.smbus.io.due;b.advance_devices(b.master_cycles);
    check(b.smbus.io.status==0x10 && b.smbus.io.data==(0x34|(u16(image[8])<<8)) && b.smbus.eeprom.bytes[0]==0x12,
          "ready read increments across page despite write page wrap");
    b.reset();check(b.smbus.eeprom.loaded && b.smbus.eeprom.bytes[7]==0x34 && b.smbus.eeprom.bytes[0]==0x12,"board reset preserves programmed contents");
    setup();b.smbus.eeprom={};transfer(true,3,0,0);b.advance_devices(b.smbus.io.due);
    check(b.stopped.valid && b.stopped.kind==XBOX::access_kind::device_transfer && !(b.smbus.io.status&0x10),"missing image stops without false completion");

    // The dashboard's console settings (XBOX::apply_console_settings), where the 4034 dashboard
    // writes them, the user section's checksum kept.
    {
        auto e=XBOX::default_eeprom();
        const auto get32=[&](unsigned at){return u32{e[at]}|(u32{e[at+1]}<<8)|(u32{e[at+2]}<<16)|(u32{e[at+3]}<<24);};
        const auto checksum_holds=[&] {
            u32 high=0,low=0;
            for(unsigned at=0x64;at<0xc0;at+=4){const u64 sum=((u64{high}<<32)|low)+get32(at);high=u32(sum>>32);low+=get32(at);}
            return get32(0x60)==~(high+low);
        };
        XBOX::console_settings settings{};
        check(!XBOX::apply_console_settings(e,settings,nullptr) && e==XBOX::default_eeprom(),"dashboard settings leave the EEPROM as it is");
        settings.video_mode=3;settings.hd_modes=3;settings.audio_mode=3;settings.digital_audio=2;
        check(XBOX::apply_console_settings(e,settings,nullptr) && get32(0x94)==0x000b0000 && get32(0x98)==0x00010002 &&
              checksum_holds(),"widescreen, 480p and 720p, Dolby Surround and Dolby Digital");
        settings.video_mode=2;settings.hd_modes=1;settings.audio_mode=2;settings.digital_audio=3;
        check(XBOX::apply_console_settings(e,settings,nullptr) && get32(0x94)==0x00100000 && get32(0x98)==0x00030001 &&
              checksum_holds(),"letterbox replaces widescreen, no HD modes, mono, Dolby Digital and DTS");
        check(!XBOX::apply_console_settings(e,settings,nullptr),"settings already in place change nothing");
        settings={};settings.language=4;
        check(get32(0x90)==1 && XBOX::apply_console_settings(e,settings,nullptr) && get32(0x90)==4 && checksum_holds(),
              "English made French");
        settings.language=0;
        check(!XBOX::apply_console_settings(e,settings,nullptr) && get32(0x90)==4,"the dashboard's language is kept");
        settings={};settings.time_zone=1;
        check(!XBOX::apply_console_settings(e,settings,nullptr),"a host that does not say leaves the zone as it is");
#if !defined(_WIN32)
        const char *saved=std::getenv("TZ");const std::string restore=saved?saved:"";
        setenv("TZ","EST5EDT,M3.2.0,M11.1.0",1);tzset();
        settings={};settings.time_zone=1;host_time_zone zone;
        check(query_host_time_zone(2026,zone) && XBOX::apply_console_settings(e,settings,&zone) && get32(0x64)==300 && !std::memcmp(&e[0x68],"EST\0EDT\0",8) &&
              get32(0x78)==0x0200010b && get32(0x7c)==0x02000203 && get32(0x88)==0 && get32(0x8c)==u32(-60) &&
              !(get32(0xb8)&2) && checksum_holds(),"the host's zone: bias, names, daylight rules and biases");
        setenv("TZ","MST7",1);tzset();
        check(query_host_time_zone(2026,zone) && XBOX::apply_console_settings(e,settings,&zone) && get32(0x64)==420 && get32(0x78)==0 && get32(0x7c)==0 &&
              get32(0x8c)==0 && (get32(0xb8)&2) && checksum_holds(),"a zone without daylight time turns it off");
        if(saved)setenv("TZ",restore.c_str(),1);else unsetenv("TZ");
        tzset();
#endif
    }
    // The console's region (console_settings::region): the protected section resealed under the
    // version 1.0 key, the factory section's video standard, both checksums kept.
    {
        auto e=XBOX::default_eeprom();
        const auto get32=[&](unsigned at){return u32{e[at]}|(u32{e[at+1]}<<8)|(u32{e[at+2]}<<16)|(u32{e[at+3]}<<24);};
        const auto sum_holds=[&](unsigned stored,unsigned from,unsigned to) {
            u32 high=0,low=0;
            for(unsigned at=from;at<to;at+=4){const u64 sum=((u64{high}<<32)|low)+get32(at);high=u32(sum>>32);low+=get32(at);}
            return get32(stored)==~(high+low);
        };
        const auto sums_hold=[&]{return sum_holds(0x30,0x34,0x60) && sum_holds(0x60,0x64,0xc0);};
        u32 region=0;
        check(XBOX::eeprom_region(e,region) && region==1,"the default console is North American");
        XBOX::console_settings settings{};settings.region=3;
        check(XBOX::apply_console_settings(e,settings,nullptr) && XBOX::eeprom_region(e,region) && region==4 &&
              get32(0x58)==0x00800300 && (get32(0x94)&0x00400000) && sums_hold(),"Europe: region 4, PAL-I, 60 Hz allowed");
        check(!XBOX::apply_console_settings(e,settings,nullptr),"a region already in place changes nothing");
        settings.region=2;
        check(XBOX::apply_console_settings(e,settings,nullptr) && XBOX::eeprom_region(e,region) && region==2 &&
              get32(0x58)==0x00400200 && sums_hold(),"Japan: region 2, NTSC-J");
        settings.region=1;
        const auto made=XBOX::default_eeprom();
        check(XBOX::apply_console_settings(e,settings,nullptr) && XBOX::eeprom_region(e,region) && region==1 &&
              get32(0x58)==0x00400100 && sums_hold() && std::equal(e.begin(),e.begin()+0x60,made.begin()),
              "North America again: the protected and factory sections as made");
        auto foreign=XBOX::default_eeprom();foreign[0]^=1;
        const auto kept=foreign;settings.region=3;
        check(!XBOX::apply_console_settings(foreign,settings,nullptr) && foreign==kept && !XBOX::eeprom_region(foreign,region),
              "a section the key does not open keeps its region and video standard");
    }
    // Another console's EEPROM: a new HDD key, sealed again, the region kept; one the key does not open is left.
    {
        auto e=XBOX::default_eeprom();
        std::array<u8,16> key{},read{};
        for(u32 n=0;n<16;++n)key[n]=u8(0xc0+n);
        u32 region=0;
        check(XBOX::set_eeprom_hdd_key(e,key) && XBOX::eeprom_hdd_key(e,read) && read==key &&
              XBOX::eeprom_region(e,region) && region==1 && std::equal(e.begin()+0x30,e.end(),XBOX::default_eeprom().begin()+0x30),
              "a new HDD key: opens, region kept, the rest as made");
        auto foreign=XBOX::default_eeprom();foreign[0]^=1;
        const auto kept=foreign;
        check(!XBOX::set_eeprom_hdd_key(foreign,key) && foreign==kept,"a section the key does not open keeps its HDD key");
    }
    // Each retail revision's key: sections sealed outside Emusyne from the published key and HMAC states
    // (00h-2Fh: confounder 31h-38h, HDD key, region), each read, resealed under its own key, and refused damaged.
    {
        static constexpr std::array<u8, 0x30> section_1_0{
            0xda, 0x45, 0xc9, 0x2b, 0xf1, 0xe4, 0x8c, 0x68, 0x63, 0x4e, 0xc0, 0x32, 0x29, 0xc1, 0x99, 0x6f,
            0xb1, 0x30, 0x96, 0xa6, 0x69, 0xfe, 0xb3, 0x4c, 0x9b, 0xa6, 0x7e, 0xd1, 0xd2, 0xd5, 0xa5, 0x2a,
            0xc6, 0x4d, 0x4f, 0x28, 0xf9, 0xbb, 0x20, 0xbf, 0xac, 0x48, 0xcd, 0x40, 0x56, 0x6e, 0x26, 0xde};
        static constexpr std::array<u8, 0x30> section_1_0_c0_key{
            0x99, 0x06, 0x4c, 0x7c, 0x60, 0xc5, 0x37, 0x62, 0x7e, 0x26, 0x4e, 0x43, 0x4a, 0xf9, 0x0a, 0x37,
            0x01, 0x17, 0xbb, 0xc7, 0x92, 0xf2, 0x25, 0x8e, 0xf3, 0xe3, 0xa0, 0xd1, 0xae, 0x3f, 0xf3, 0x0c,
            0xbb, 0x79, 0x3f, 0x6d, 0x38, 0xa9, 0xf9, 0x1d, 0x84, 0xa3, 0x05, 0x34, 0xbd, 0x65, 0xdc, 0x9a};
        static constexpr std::array<u8, 0x30> section_1_1_to_1_5{
            0xc3, 0x89, 0xf9, 0xca, 0x62, 0x87, 0x09, 0x71, 0x67, 0x7d, 0xf4, 0xf6, 0x88, 0x4d, 0xac, 0xbb,
            0xdd, 0xe0, 0x6c, 0xe1, 0x2d, 0xdb, 0x6a, 0xcb, 0x14, 0xe2, 0x39, 0xf7, 0xe2, 0xb7, 0x56, 0x19,
            0x1a, 0x42, 0x53, 0x5d, 0x28, 0xce, 0xde, 0x23, 0x14, 0xd6, 0xae, 0xd9, 0xbc, 0x30, 0xa2, 0x46};
        static constexpr std::array<u8, 0x30> section_1_1_to_1_5_c0_key{
            0x2d, 0xf7, 0x45, 0xde, 0x2f, 0x17, 0xba, 0x11, 0x5e, 0x7a, 0x68, 0x75, 0x80, 0x53, 0x0c, 0x09,
            0x55, 0x94, 0x1e, 0x47, 0x31, 0x29, 0x55, 0xf9, 0x45, 0x3b, 0x99, 0x9a, 0x5b, 0x7c, 0x7f, 0x24,
            0x5c, 0xfd, 0x65, 0xcb, 0x8e, 0x7a, 0x7e, 0xe5, 0x5d, 0x64, 0xb9, 0x51, 0x05, 0x06, 0x74, 0x2d};
        static constexpr std::array<u8, 0x30> section_1_6{
            0x4e, 0x30, 0xb0, 0x52, 0xda, 0x57, 0x1b, 0x40, 0x74, 0xd7, 0x86, 0x28, 0xf2, 0x7e, 0x89, 0x9b,
            0x90, 0x12, 0xe8, 0x7b, 0x1f, 0x35, 0x0b, 0xd0, 0x6f, 0xb6, 0x86, 0x70, 0x9a, 0x92, 0xda, 0x52,
            0x8b, 0x54, 0x2e, 0x19, 0xb1, 0x7c, 0xf8, 0xd3, 0xdd, 0xb8, 0x48, 0xe4, 0x4d, 0x34, 0x84, 0xd3};
        static constexpr std::array<u8, 0x30> section_1_6_c0_key{
            0x3c, 0x10, 0x24, 0x46, 0x26, 0x9c, 0x58, 0x8f, 0x90, 0xf1, 0x83, 0x62, 0xce, 0x3c, 0x72, 0xbf,
            0xbc, 0xb1, 0x2d, 0x34, 0x1e, 0x96, 0x1d, 0x62, 0xc2, 0x22, 0x23, 0xfd, 0x1b, 0x27, 0x17, 0x4b,
            0x39, 0xfa, 0x6a, 0xae, 0xce, 0x7e, 0xb9, 0x19, 0x6a, 0xf9, 0x16, 0x3a, 0xeb, 0x9f, 0x7c, 0x7b};
        struct SEALED {
            const char *revision;
            u8 hdd_key_from;
            u32 region;
            std::array<u8, 0x30> section, with_c0_key;
        };
        static constexpr SEALED sealed[3]{
            {"1.0", 0x90, 1, section_1_0, section_1_0_c0_key},
            {"1.1 to 1.5", 0xa0, 4, section_1_1_to_1_5, section_1_1_to_1_5_c0_key},
            {"1.6", 0xb0, 2, section_1_6, section_1_6_c0_key},
        };
        std::array<u8, 16> new_key{};
        for (u32 n = 0; n < 16; ++n) new_key[n] = static_cast<u8>(0xc0 + n);
        for (const SEALED &s : sealed) {
            const std::string revision = std::string("revision ") + s.revision + ": ";
            auto e = XBOX::default_eeprom();
            std::copy(s.section.begin(), s.section.end(), e.begin());
            std::array<u8, 16> expected{}, read{};
            for (u32 n = 0; n < 16; ++n) expected[n] = static_cast<u8>(s.hdd_key_from + n);
            u32 region = 0;
            check(XBOX::eeprom_hdd_key(e, read) && read == expected && XBOX::eeprom_region(e, region) &&
                  region == s.region, (revision + "the HDD key and region read").c_str());
            auto resealed = e;
            check(XBOX::set_eeprom_hdd_key(resealed, new_key) &&
                  std::equal(s.with_c0_key.begin(), s.with_c0_key.end(), resealed.begin()) &&
                  std::equal(resealed.begin() + 0x30, resealed.end(), e.begin() + 0x30),
                  (revision + "a new HDD key sealed under the same key").c_str());
            auto moved = e;
            XBOX::console_settings away{}, back{};
            away.region = s.region == 1 ? 2 : 1;
            back.region = s.region == 4 ? 3 : static_cast<i32>(s.region);
            const bool moved_away = XBOX::apply_console_settings(moved, away, nullptr);
            check(moved_away && XBOX::apply_console_settings(moved, back, nullptr) && XBOX::eeprom_region(moved, region) &&
                  region == s.region &&
                  std::equal(s.section.begin(), s.section.end(), moved.begin()),
                  (revision + "a region changed and back, under the same key").c_str());
            for (const u32 at : {0x00u, 0x13u, 0x14u, 0x1cu, 0x2bu, 0x2cu, 0x2fu}) {
                auto damaged = e;
                damaged[at] ^= 0x01;
                const auto kept = damaged;
                check(!XBOX::eeprom_hdd_key(damaged, read) && !XBOX::eeprom_region(damaged, region) &&
                      !XBOX::set_eeprom_hdd_key(damaged, new_key) && damaged == kept,
                      (revision + "a damaged section is refused and left as it is").c_str());
            }
        }
    }
    // The machine's NVRAM beside its disk (machine_nvram's record, as the frontend maps a .qcow2's
    // sidecar): a new record takes the loaded EEPROM and the board's CMOS, the CMOS is the record's
    // bytes, the EEPROM's writes reach it, and a kept record's EEPROM wins over the firmware folder's.
    {
        std::array<u8,machine_nvram::file_bytes> record{};
        auto first=std::make_unique<XBOX::core>(system_config{});
        first->smbus.eeprom.load(image);
        std::array<u8,256> cmos{};
        std::copy(first->rtc.chip.ram,first->rtc.chip.ram+256,cmos.begin());
        first->nvram_record=record.data();first->bind_machine_nvram();
        check(machine_nvram::stored(record.data())==512 &&
              std::equal(image.begin(),image.end(),machine_nvram::bytes(record.data())) &&
              std::equal(cmos.begin(),cmos.end(),machine_nvram::bytes(record.data())+256),
              "a new NVRAM record takes the loaded EEPROM and the board's CMOS");
        check(first->rtc.chip.ram==machine_nvram::bytes(record.data())+256,"the CMOS is the record's own bytes");
        first->rtc.chip.ram[0x20]=0x5a;
        first->smbus.eeprom.bytes[0x70]^=0xff;first->smbus.eeprom.dirty=true;first->publish_eeprom();
        check(machine_nvram::bytes(record.data())[0x70]==u8(image[0x70]^0xff) &&
              machine_nvram::bytes(record.data())[256+0x20]==0x5a,"EEPROM and CMOS writes reach the record");
        first->release_machine_nvram();
        check(!first->nvram_record && first->rtc.chip.ram==first->rtc.chip.ram_internal && first->rtc.chip.ram_internal[0x20]==0x5a,
              "released, the board keeps the CMOS it had");
        first.reset();
        auto second=std::make_unique<XBOX::core>(system_config{});
        second->smbus.eeprom.load(XBOX::default_eeprom());
        second->nvram_record=record.data();second->bind_machine_nvram();
        check(second->smbus.eeprom.bytes[0x70]==u8(image[0x70]^0xff) && std::equal(image.begin()+0x71,image.end(),second->smbus.eeprom.bytes.begin()+0x71) &&
              second->rtc.chip.ram[0x20]==0x5a,"a kept record's EEPROM and CMOS win over the firmware folder's");
        second->release_machine_nvram();
        std::array<u8,machine_nvram::file_bytes> unloaded{};
        auto none=std::make_unique<XBOX::core>(system_config{});
        none->nvram_record=unloaded.data();none->bind_machine_nvram();
        check(!machine_nvram::stored(unloaded.data()) && none->rtc.chip.ram==none->rtc.chip.ram_internal,
              "with no EEPROM loaded, a new record stays empty");
        none->release_machine_nvram();
    }
    // Console settings given for one launch alone stay out of the record. The guest's own writes are kept as the 4034
    // dashboard makes them, the changed word and its section's checksum.
    {
        using record_t=std::array<u8,machine_nvram::file_bytes>;
        const auto get32=[](const u8 *e,unsigned at){return u32{e[at]}|(u32{e[at+1]}<<8)|(u32{e[at+2]}<<16)|(u32{e[at+3]}<<24);};
        const auto sealed=[&](const u8 *e){
            return get32(e,0x30)==XBOX::eeprom_section_checksum(e+0x34,0x2c) && get32(e,0x60)==XBOX::eeprom_section_checksum(e+0x64,0x5c);
        };
        const auto dashboard_write=[](XBOX::core &c,u8 at,u16 value){
            auto &device=c.smbus.eeprom;
            const auto write_word=[&](u8 to,u16 v){u16 d=v;device.transfer(false,3,to,d,0,0);device.advance(device.write_ticks);};
            std::array<u8,256> after=device.bytes;after[at]=u8(value);after[at+1]=u8(value>>8);
            const u32 sum=XBOX::eeprom_section_checksum(&after[0x64],0x5c);
            write_word(at,value);write_word(0x60,u16(sum));write_word(0x62,u16(sum>>16));
            c.publish_eeprom();
        };
        // A disk's record holding what its user chose.
        const auto record_with=[](record_t &record,const std::array<u8,256> &eeprom){
            std::array<u8,512> both{};std::copy(eeprom.begin(),eeprom.end(),both.begin());
            machine_nvram::store(record.data(),both);
        };
        const auto reboot=[](XBOX::core &c){c.publish_eeprom();c.apply_console_options();}; // as core::reset
        // As a launch starts: the firmware folder's EEPROM (the generated one), the options before the first frame,
        // then the disk's record, then the reset.
        const auto start=[&](record_t &record,const char *key,int value){
            auto c=std::make_unique<XBOX::core>(system_config{});
            c->smbus.eeprom.load(XBOX::default_eeprom());
            if(key){c->option_for_launch(key,value);c->option_changed(key,value);}
            c->nvram_record=record.data();c->bind_machine_nvram();
            reboot(*c);
            return c;
        };
        std::array<u8,256> french=XBOX::default_eeprom();
        {XBOX::console_settings chosen{};chosen.language=4;XBOX::apply_console_settings(french,chosen,nullptr);}
        // Another setting (Auto Off at B8h) changed beside the launch's language, which goes back with the checksum
        // recomputed; or the language itself, chosen in the dashboard. The disk is new: its record starts without them.
        for (const bool language_chosen : {false, true}) {
            record_t record{};
            auto launch=start(record,"xbox_language",4);
            const u8 *kept=machine_nvram::bytes(record.data());
            check(launch->smbus.eeprom.bytes[0x90]==4 && kept[0x90]==1 && sealed(kept),"a launch's language is the console's, not a new record's");
            dashboard_write(*launch,language_chosen?0x90:0xb8,language_chosen?3:1);
            if (language_chosen)
                check(kept[0x90]==3 && sealed(kept),"a language chosen in the dashboard during the launch is kept");
            else
                check(kept[0x90]==1 && kept[0xb8]==1 && sealed(kept),"another setting changed during the launch is kept, its language goes back");
            launch->release_machine_nvram();launch.reset();
            auto next=start(record,nullptr,0);
            check(next->smbus.eeprom.bytes[0x90]==(language_chosen?3:1) && next->smbus.eeprom.bytes[0xb8]==(language_chosen?0:1),
                  "the next launch starts from what was kept");
            next->release_machine_nvram();
        }
        // A record that already holds the launch's language, its user's choice: it stays, though the options were
        // first applied over the generated EEPROM's English.
        {
            record_t record{};record_with(record,french);
            auto launch=start(record,"xbox_language",4);
            dashboard_write(*launch,0xb8,1);
            const u8 *kept=machine_nvram::bytes(record.data());
            check(kept[0x90]==4 && kept[0xb8]==1 && sealed(kept),"a record's own language equal to the launch's is kept");
            launch->release_machine_nvram();
        }
        // A launch-only region over the generated EEPROM, then a record from another console (its own serial and HDD
        // key) whose protected section shares bytes with the launch's: that section is the record's, untouched.
        {
            auto launch=std::make_unique<XBOX::core>(system_config{});
            launch->smbus.eeprom.load(XBOX::default_eeprom());
            launch->option_for_launch("xbox_region",3);launch->option_changed("xbox_region",3);
            const auto &device=launch->smbus.eeprom;
            std::array<u8,256> other{};std::array<u8,16> key{};
            int shared=0;
            for (u32 n=1;n<4096 && !shared;++n) {
                other=XBOX::default_eeprom();
                for(u32 b=0;b<16;++b)key[b]=u8(n*31+b*7);
                XBOX::set_eeprom_hdd_key(other,key);
                for(u32 at=0;at<0x30;++at)shared+=other[at]==device.launched[at] && device.kept[at]!=device.launched[at];
            }
            other[0x34]='9';
            const u32 sum=XBOX::eeprom_section_checksum(&other[0x34],0x2c);
            for(u32 n=0;n<4;++n)other[0x30+n]=u8(sum>>(8*n));
            record_t record{};record_with(record,other);
            launch->nvram_record=record.data();launch->bind_machine_nvram();
            reboot(*launch);
            dashboard_write(*launch,0xb8,1);
            std::array<u8,256> kept{};std::copy_n(machine_nvram::bytes(record.data()),256,kept.begin());
            std::array<u8,16> read{};u32 region=0,live_region=0;
            check(shared>0 && std::equal(kept.begin(),kept.begin()+0x30,other.begin()) && XBOX::eeprom_hdd_key(kept,read) && read==key &&
                  kept[0x34]=='9' && XBOX::eeprom_region(kept,region) && region==1 && sealed(kept.data()) && kept[0xb8]==1,
                  "another console's protected section, serial and HDD key are kept through a launch-only region");
            check(XBOX::eeprom_region(launch->smbus.eeprom.bytes,live_region) && live_region==4 &&
                  XBOX::eeprom_hdd_key(launch->smbus.eeprom.bytes,read) && read==key,"the launch's region is the console's, with the record's key");
            launch->release_machine_nvram();
        }
        // A disk swapped during the launch: the second record is judged on its own, not by the first one's launch.
        {
            record_t first{},second{};record_with(second,french);
            auto launch=start(first,"xbox_language",4);
            dashboard_write(*launch,0xb8,1);
            const std::array<u8,512> first_kept=[&]{std::array<u8,512> b{};std::copy_n(machine_nvram::bytes(first.data()),512,b.begin());return b;}();
            launch->release_machine_nvram();
            launch->nvram_record=second.data();launch->bind_machine_nvram();
            reboot(*launch);
            dashboard_write(*launch,0x98,1);
            const u8 *kept=machine_nvram::bytes(second.data());
            check(kept[0x90]==4 && kept[0xb8]==0 && kept[0x98]==1 && sealed(kept) &&
                  std::equal(first_kept.begin(),first_kept.end(),machine_nvram::bytes(first.data())),
                  "a disk swapped in keeps its own language and none of the first disk's settings");
            launch->release_machine_nvram();
        }
        // A reboot during the launch, after a dashboard change, then another change.
        {
            record_t record{};
            auto launch=start(record,"xbox_language",4);
            dashboard_write(*launch,0xb8,1);
            reboot(*launch);
            const u8 *kept=machine_nvram::bytes(record.data());
            const auto &live=launch->smbus.eeprom.bytes;
            check(live[0x90]==4 && live[0xb8]==1 && sealed(live.data()) && kept[0x90]==1 && kept[0xb8]==1 && sealed(kept),
                  "rebooted, the launch's language is live again and the record keeps its own");
            dashboard_write(*launch,0x98,1);
            check(kept[0x90]==1 && kept[0xb8]==1 && kept[0x98]==1 && sealed(kept),"a change after the reboot is kept with the first");
            launch->release_machine_nvram();launch.reset();
            auto next=start(record,nullptr,0);
            const auto &bytes=next->smbus.eeprom.bytes;
            check(bytes[0x90]==1 && bytes[0xb8]==1 && bytes[0x98]==1 && sealed(bytes.data()),"the next launch starts from both changes");
            next->release_machine_nvram();
        }
    }
    std::printf("Xbox EEPROM checks=%u failures=%u\n",checks,failures);
    return failures?1:0;
}
