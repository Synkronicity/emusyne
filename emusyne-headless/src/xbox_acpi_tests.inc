int acpi_test() {
    auto board = test_board(system_config{});
    auto &b = *board;
    u32 checks=0, failures=0;
    const auto check=[&](bool ok,const char *label) {
        ++checks; if(!ok) {++failures; std::printf("ACPI FAIL: %s\n",label);}
    };
    const auto config=[&](u16 base=0x8000) {
        b.reset();
        b.write_io(0xcf8,0x80000810,4); b.write_io(0xcfc,base|1,4);
        b.write_io(0xcf8,0x80000804,4); b.write_io(0xcfc,1,2);
        b.write_io(0xcf8,0x80000864,4); b.write_io(0xcfc,12,1);
        for(u16 p:{0x20,0xa0}) {
            b.write_io(p,0x11,1); b.write_io(p+1,p==0x20?0x30:0x38,1);
            b.write_io(p+1,p==0x20?4:2,1); b.write_io(p+1,1,1);
        }
        b.write_io(0x4d1,0x10,1); // SCI level, IRQ12
        b.write_io(base+4,1,1); // OS selects SCI
    };
    const auto sci=[&] { return bool(b.lpc.pic[1].level & 0x10); };
    {
        const auto on = std::make_unique<XBOX::core>(system_config{});
        const u8 *memory = on->ram_data();
        check(std::all_of(memory, memory + XBOX::core::ram_size, [](u8 byte) { return byte == XBOX::core::power_on_ram_byte; }),
              "memory at power-on");
        on->write_memory(0x2f8cec, 0x12345678, 4);
        on->reset();
        check(on->read_memory(0x2f8cec, 4) == 0x12345678, "a reset keeps memory");
    }
    config();
    check(b.read_io(0x8020,4)==0 && !sci(),"zero event reset profile");
    b.acpi.latch_event(0x0202);
    check(b.read_io(0x8020,2)==0x0202 && !sci(),"masked events latch");
    b.write_io(0x8022,2,1);
    check(b.cpu.pin_INTR && b.lpc.acknowledge_irq()==0x3c,"pending unmask asserts routed SCI");
    b.write_io(0xa0,0x20,1);b.write_io(0x20,0x20,1);
    check(b.cpu.pin_INTR,"SCI stays asserted across EOI until event ack");
    b.write_io(0x8020,0,1);
    check(b.read_io(0x8020,2)==0x0202 && b.cpu.pin_INTR,"writing zero preserves status");
    b.write_io(0x8020,2,1);
    check(b.read_io(0x8020,2)==0x0200 && !sci(),"W1C withdraws only acknowledged event");
    // The master may already have latched the slave's earlier edge. Clearing
    // the device must not erase that PIC request; INTA sees a spurious IRQ15.
    check(b.cpu.pin_INTR && b.lpc.acknowledge_irq()==0x3f,"acknowledged SCI does not erase a latched cascade edge");
    b.write_io(0x20,0x20,1);
    b.write_io(0x8023,2,1);
    check(b.read_io(0x8022,2)==0x0202 && b.cpu.pin_INTR,"high enable lane preserves low byte");
    b.write_io(0x8023,0,1);
    check(!sci() && b.read_io(0x8020,2)==0x0200,"masking keeps status latched");
    b.write_io(0x8021,2,1);
    check(!b.read_io(0x8020,2),"high W1C lane");
    // Independent event bits cannot erase one another. This tests the generic
    // register mechanism, not a claim about every MCPX producer's pin assignment.
    for(u32 bit=0;bit<16;++bit) {
        config();const u16 event=1u<<bit;
        b.write_io(0x8022,event,2); b.acpi.latch_event(event);
        check(b.cpu.pin_INTR && b.read_io(0x8020,2)==event,"enabled event reaches SCI");
        b.write_io(0x8020,~event,2);
        check(b.cpu.pin_INTR,"unrelated W1C cannot drop event");
        b.write_io(0x8020,event,2);
        check(!sci() && !b.read_io(0x8020,2),"event acknowledgement releases SCI");
    }
    config(); b.acpi.latch_event(0x0202);
    b.write_io(0x8020,0x02020202,4);
    check(b.read_io(0x8020,4)==0x02020000 && !sci(),"combined status/enable write has no transient IRQ");
    b.acpi.latch_event(0x0202);
    check(b.read_io(0x8021,2)==0x0202,"unaligned status/enable read lanes");
    b.write_io(0x8021,0x0102,2);
    check(b.read_io(0x8020,4)==0x02010002 && !sci(),"unaligned status/enable write lanes");
    // Moving the I/O BAR does not drop device state or live SCI.
    b.write_io(0xcf8,0x80000810,4);b.write_io(0xcfc,0x9201,4);
    b.write_io(0x9222,2,1);
    check(b.cpu.pin_INTR && b.read_io(0x9220,2)==2,"relocated PM decode retains event");
    b.write_io(0x8020,2,1);
    check(b.refusal.valid && b.read_io(0x9220,2)==2,"old BAR no longer acknowledges event");
    config(); b.write_io(0x8022,2,2);b.acpi.latch_event(2);
    b.write_io(0x8004,0,1);
    check(b.refusal.valid && b.refusal.kind==XBOX::access_kind::pm_event &&
          !sci() && b.read_io(0x8020,2)==2,"unimplemented SMI delivery stops with event retained");
    config(); b.write_io(0x8004,0,1);b.acpi.latch_event(2);
    check(!b.refusal.valid && !sci(),"masked legacy-mode event does not request SMI");
    b.write_io(0x8022,2,1);
    check(b.refusal.valid && b.refusal.kind==XBOX::access_kind::pm_event,"unmask in legacy mode requests explicit SMI stop");
    config();b.write_io(0x8023,0xffff,2);
    check(b.refusal.valid && b.read_io(0x8022,2)==0,"unsupported neighboring register stops before mutation");
    config();check(!b.read_io(0x8020,4) && !sci() && !b.refusal.valid,"reset clears event state/output");
    // The supplied kernel reports 3,375,000 Hz and extends bit31, not bit23.
    const auto now=[&](u64 ticks) {b.master_cycles=ticks;b.acpi.advance(ticks);};
    const auto counter_deadline=[](u64 count) {
        return u64((static_cast<unsigned __int128>(count)*XBOX::core::timing_hz+
                    XBOX::ACPI::pm_timer_hz-1)/XBOX::ACPI::pm_timer_hz);
    };
    constexpr u64 never=0x7fffffffffffffffull;
    config();
    check(!b.read_io(0x8008,4) && b.acpi.deadline()==never,"free-running timer reset, no disabled callback");
    now(XBOX::core::timing_hz);
    check(b.read_io(0x8008,4)==3375000,"consumer Xbox frequency at exactly one second");
    for(u8 width:{1,2,4}) for(u8 offset=0;offset+width<=4;++offset) {
        const u32 mask=width==4?0xffffffffu:(1u<<(width*8))-1;
        check(b.read_io(0x8008+offset,width)==((3375000u>>(offset*8))&mask),"timer byte/word/dword lanes");
    }
    b.write_io(0x8008,0,4);
    check(b.read_io(0x8008,4)==3375000,"read-only timer ignores software reset write");
    const u64 half=1ull<<31;
    now(counter_deadline(1ull<<24));
    check(b.read_io(0x8008,4)==(1u<<24) && !(b.read_io(0x8000,2)&1),"counter exceeds 24 bits without timer event");
    now(counter_deadline(half)-1);
    check(b.read_io(0x8008,4)==0x7fffffff && !(b.read_io(0x8000,2)&1),"no early MSB event");
    now(counter_deadline(half));
    check(b.read_io(0x8008,4)==0x80000000 && b.read_io(0x8000,2)==1 &&
          !sci() && b.acpi.deadline()==never,"masked MSB rising edge latches without waking scheduler");
    b.write_io(0x8004,0,1); // Timer always uses SCI even when legacy mode is selected.
    b.write_io(0x8002,1,2);
    check(sci() && !b.refusal.valid && b.acpi.deadline()==never,"unmask pending timer delivers SCI in either mode");
    b.write_io(0x8000,1,2);
    check(!sci() && b.acpi.deadline()==counter_deadline(half*2),"ack schedules only next MSB toggle");
    now(counter_deadline(half*2)-1);
    check(b.read_io(0x8008,4)==0xffffffff && !(b.read_io(0x8000,2)&1),"last count before 32-bit wrap");
    now(counter_deadline(half*2));
    check(!b.read_io(0x8008,4) && sci() && b.read_io(0x8000,2)==1 &&
          b.acpi.deadline()==never,"MSB falling edge and 32-bit wrap");
    b.write_io(0x8002,0,2); b.write_io(0x8000,1,2);
    now(counter_deadline(half*6));
    check(b.read_io(0x8000,2)==1 && !sci() && b.acpi.deadline()==never,"multi-period skip catches even toggle count");
    config();b.write_io(0x8002,1,2);
    check(b.acpi.deadline()==counter_deadline(half),"enabled clean timer publishes exact first deadline");
    b.write_io(0x8002,0,2);
    check(b.acpi.deadline()==never,"disabling clean timer removes future callback");
    config(); b.write_io(0x8002,0x0401,2);b.lpc.set_irq(8,true);
    check(b.read_io(0x8000,2)==0x0400 && sci(),"RTC source independently latches fixed event");
    b.acpi.latch_event(2);b.write_io(0x8022,2,2);
    b.write_io(0x8000,0x0400,2);
    check(!b.read_io(0x8000,2) && sci(),"GP source survives fixed-event acknowledgement");
    b.write_io(0x8020,2,2);
    check(!sci(),"last event clears shared SCI");
    b.lpc.set_irq(8,true);
    check(!b.read_io(0x8000,2),"held RTC request is not a new interrupt edge");
    b.lpc.set_irq(8,false);b.lpc.set_irq(8,true);
    check(b.read_io(0x8000,2)==0x0400 && sci(),"fresh RTC edge rearms fixed latch");
    b.write_io(0x8002,0xffff,2);
    check(b.refusal.valid && b.read_io(0x8002,2)==0x0401,"reserved fixed enable write stops before mutation");
    config();check(!b.read_io(0x8008,4) && !b.read_io(0x8000,4),"board reset resets timer profile and fixed events");
    config();check(!b.read_io(0x8028,2),"global status reset profile");
    b.acpi.latch_fixed_event(0x0400);
    check(!b.read_io(0x8028,2),"global fixed summary excludes masked events");
    b.write_io(0x8002,0x0400,2);
    check(b.read_io(0x8028,2)==4 && sci(),"global fixed summary follows unmask");
    b.write_io(0x8028,5,2);
    check(b.read_io(0x8028,2)==4 && b.read_io(0x8000,2)==0x400 && sci(),
          "writing trap/fixed read-only summary cannot set or clear event");
    b.write_io(0x8002,0,2);
    check(!b.read_io(0x8028,2) && b.read_io(0x8000,2)==0x400,"mask withdraws live summary, retains child latch");
    b.write_io(0x8000,0x400,2);b.acpi.latch_event(0x4722);
    check(b.read_io(0x8028,2)==0x4720 && !sci(),"global aliases include masked status, exclude consumer SMC bit");
    b.write_io(0x8022,0x4722,2);b.write_io(0x8028,0,2);
    check(b.read_io(0x8028,1)==0x20 && b.read_io(0x8029,1)==0x47 && sci(),"global byte lanes and zero W1C");
    b.write_io(0x8029,5,1);
    check(b.read_io(0x8028,2)==0x4220 && b.read_io(0x8020,2)==0x4222,"global high W1C changes shared latch only");
    b.write_io(0x8020,0x200,2);
    check(b.read_io(0x8028,2)==0x4020,"child acknowledgement updates global alias");
    b.write_io(0x8028,0xffff,2);
    check(!b.read_io(0x8028,2) && b.read_io(0x8020,2)==2 && sci(),"global alias clear preserves separate SMC event");
    b.write_io(0x8020,2,2);check(!sci(),"final child acknowledgement releases SCI");
    b.acpi.latch_fixed_event(1);b.write_io(0x8002,1,2);
    b.write_io(0xcf8,0x80000810,4);b.write_io(0xcfc,0x9201,4);
    check(b.read_io(0x9228,2)==4,"global summary follows relocated BAR");
    config();b.acpi.latch_event(0x4720);b.write_io(0x8028,0xffffffff,4);
    check(b.refusal.valid && b.read_io(0x8028,2)==0x4720,"unsupported spanning write is atomic");
    config();check(!b.read_io(0x8028,2),"reset clears underlying global sources");
    std::printf("Xbox ACPI checks=%u failures=%u\n",checks,failures);
    return failures?1:0;
}
