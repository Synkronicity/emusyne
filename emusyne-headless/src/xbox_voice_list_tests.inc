template<class Check> void voice_list_tests(XBOX::core &b,Check check) {
    b.reset();auto &voices=b.apu.front_end.voices;
    const auto pci=[&](u32 offset,u32 value){b.write_io(0xcf8,0x80002800|offset,4);b.write_io(0xcfc,value,4);if(b.apu.fe_deadline)b.service_front_end(b.apu.fe_deadline);};
    const auto command=[&](u32 method,u32 value){b.write_memory(0xfe820000+method,value,4);if(b.apu.fe_deadline)b.service_front_end(b.apu.fe_deadline);};
    const auto ram=[&](u32 voice,u32 offset){return 0x20000+voice*128+offset;};
    const auto get=[&](u32 voice,u32 offset){return b.read_memory(ram(voice,offset),4);};
    pci(0x10,0xfe800000);pci(4,6);b.write_memory(0xfe80202c,0x20000,4);b.write_memory(0xfe801100,0x100f,4);
    for(u32 offset:{0x2054u,0x2060u,0x206cu})b.write_memory(0xfe800000+offset,0xffff,4);
    for(u32 voice=0;voice<8;++voice)for(u32 offset=0;offset<128;offset+=4)b.write_memory(ram(voice,offset),0,4);
    b.write_memory(ram(2,8),0x123000,4);b.write_memory(ram(2,0x14),0x456000,4);
    b.write_memory(ram(2,0x34),0xaaaa5555,4);b.write_memory(ram(2,0x54),0x10001,4);
    b.write_memory(ram(2,0x58),0x5a123456,4);b.write_memory(ram(2,0x7c),0xabcdbeef,4);
    command(0x2f8,2);command(0x2fc,1);command(0x2f8,9);
    command(0x120,0x1ffff);command(0x124,0x13000002);
    check(!b.refusal.valid && voices.lists[0].top==2 && voices.activations==1 && voices.selected==9 && voices.locked[2],"VOICE_ON selects handle from command and preserves explicit lock");
    check(get(2,0x7c)==0xabcdffff && get(2,0x34)==0x45601230 && get(2,0x58)==0x5a000000 && get(2,0x54)==0x13210001,"voice start initializes link, counters, offset and active envelope state");
    command(0x124,3);command(0x120,3);command(0x124,0x22000004);
    check(!b.refusal.valid && voices.lists[0].top==3 && (get(3,0x7c)&0xffff)==4 && (get(4,0x7c)&0xffff)==2 && get(4,0x34)==0,"antecedent insertion preserves successor and ATTACK starts counters at zero");
    command(0x120,0x2ffff);command(0x124,5);command(0x120,0x3ffff);command(0x124,6);
    check(voices.lists[1].top==5 && voices.lists[2].top==6 && b.read_memory(0xfe801118,4)==0x3ffff,"all three list heads and FEAV have consistent ownership");
    const u64 activations=voices.activations;
    command(0x124,0x40000007);
    check(b.refusal.valid && !b.apu.front_end.count && voices.activations==activations,"unsupported envelope start rejects before queue mutation");b.stopped=b.refusal={};
    command(0x120,0x1ffff);command(0x124,2);
    check(b.refusal.valid && !b.apu.front_end.count && voices.lists[0].top==3 && voices.activations==activations,"duplicate activation cannot corrupt an existing list, and leaves the queue");
    b.stopped=b.refusal={};
    // Unsupported 3D voices must remain visible when they play.
    const auto pause=[&](u32 voice,bool paused) {
        const u32 state=get(voice,0x54);b.write_memory(ram(voice,0x54),paused?state|(1u<<18):state&~(1u<<18),4);
    };
    for(u32 voice:{2u,3u,4u,5u,6u})pause(voice,true);
    b.apu.voice_output.fill(0x123456);
    // CURRENT/NEXT are the idle-voice walk's (walk_idle_voices): the render walk names none.
    const u16 current=voices.lists[0].current,next=voices.lists[0].next;
    check(b.process_voice_frame() && b.apu.voice_output[0]==0 && voices.lists[0].current==current &&
          voices.lists[0].next==next,"paused voices leave an empty frame; the render walk leaves CURRENT/NEXT alone");
    pause(2,false);voices.locked.reset(2);
    check(b.process_voice_frame() && b.refusal.kind==XBOX::access_kind::voice_execution && b.refusal.address==ram(2,4) && b.apu.voice_output[0]==0,
          "a 3D voice renders like any other: one whose samples cannot be read is said and left out of the frame");
    b.stopped=b.refusal={};voices.locked.set(2);
    check(b.process_voice_frame() && b.refusal.kind==XBOX::access_kind::voice_execution && b.refusal.address==ram(2,4),
          "a locked voice still renders: the host's update in progress does not silence it");
    b.stopped=b.refusal={};b.write_memory(ram(2,0x7c),0xabcd0003,4);
    check(b.process_voice_frame() && b.refusal.kind==XBOX::access_kind::voice_execution && !b.stopped.valid,"voice-list cycle is said, and the frame plays the list as far as it goes");
    b.stopped=b.refusal={};
    b.apu.trap_force1=0x8000;
    b.apu.front_end.voices.lists[0].top=7;
    b.write_memory(ram(7,0x54),0,4);
    b.write_memory(ram(7,0x7c),0xffff,4);
    b.apu.front_end.control=0x100f;
    b.apu.interrupt_status=0;
    check(b.process_voice_frame() && (b.apu.interrupt_status&0x10) && (b.apu.front_end.control&0xe0),"idle voice traps the front end and latches the event");
    b.apu.front_end.control=0x100f;
    b.apu.interrupt_status=0;
    b.apu.trap_force1=0;
    b.write_memory(0xfe80115c,0x40000,4);
    b.write_memory(0x4016c,0x80000000,4); // voice 5's SSLA notifier, in progress
    command(0x128,5);
    check(!b.refusal.valid && !(get(5,0x54)&0x200000),"VOICE_OFF clears the active bit of a linked voice");
    check(!(b.apu.interrupt_status&0x60) && b.read_memory(0x4016c,4)==0x80000000,
          "VOICE_OFF writes no notifier and latches no front-end event: the idle-voice walk reports the voice");
    b.write_memory(ram(5,0x6c),2,4);b.write_memory(ram(5,0x18),3,4);
    command(0x12c,5);
    check(!b.refusal.valid && ((get(5,0x54)>>28)&0xf)==6 && ((get(5,0x54)>>24)&0xf)==6 &&
          (get(5,0x34)&0xffff)==32 && ((get(5,0x34)>>16)&0xffff)==48,"VOICE_RELEASE sets both envelopes to release with their counts");
    b.write_memory(0xfe801324,0x50000,4);
    b.write_memory(0xfe801334,0xdeadbeef,4);
    check(!b.refusal.valid && b.read_memory(0x50000,4)==0xdeadbeef,"FEMEMDATA commits through the FEMEMADDR window");
    b.reset();
}
