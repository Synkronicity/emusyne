template<class Check> void voice_pcm_tests(Check check) {
    struct source {
        std::array<u8,512> bytes{};
        u32 calls{};
        u32 fail_on{};
        static bool read(void *context,u64 address,u8 *out,u32 count) {
            auto &s=*static_cast<source *>(context);
            if(++s.calls==s.fail_on || address>s.bytes.size() || count>s.bytes.size()-address)return false;
            std::memcpy(out,s.bytes.data()+address,count);return true;
        }
    } data;
    const auto make_record=[](u32 format) {
        std::array<u32,32> record{};
        record[1]=format|0x02000000;record[0x5c/4]=31;record[0x7c/4]=0xffff;
        record[24]=0xffff000f;record[25]=record[26]=0xffffffff; // only route zero audible
        return record;
    };
    // A voice already playing, at its routes' gains: a new voice fades in across its first frame, as
    // a console's does. Gains in 16384ths from the attenuation table a console's follow.
    const auto route_gain=[](u32 att)->float {
        if(att==0)return 16384.0f;
        if(att>=63*64)return 0.0f;
        const auto node=[](u32 k)->u32 {
            const auto exact=[](u32 k){return u32(std::floor(4095.0*std::pow(10.0,-double(k)/20.0)+0.5));};
            return k<=48?exact(k):k<63?exact(48)*(63-k)/15:0;
        };
        const u32 k=att>>6,f=att&63;
        return float((256*node(k)-4*(node(k)-node(k+1))*f)>>6);
    };
    const auto playing=[&](const std::array<u32,32> &record) {
        XBOX::APU::VOICE::voice_state state{};state.gains=true;
        for(u32 route=0;route<8;++route) {
            u32 att=0;
            if(route<6)att=(record[24+route/2]>>(route%2?20:4))&0xfff;
            else for(u32 k=0;k<3;++k)att|=((record[24+k]>>((route-6)*16))&15)<<(k*4);
            state.route_gain[route]=att==0xfff?0.0f:route_gain(att);
        }
        return state;
    };
    std::array<u8,32> headroom{};
    std::array<i64,1024> mix{};
    XBOX::APU::VOICE::voice_state filter{};
    bool ended=false;
    for(u32 format:{0u,0x50000000u,0xe0000000u,0xf0000000u}) {
        auto record=make_record(format);mix.fill(0);data={};
        const u32 bytes=format==0?1:format==0x50000000?2:4;
        const std::array<u32,4> raw=format==0?std::array<u32,4>{0,128,255,129}:
            format==0x50000000?std::array<u32,4>{0x8000,0,0x7fff,1}:
            format==0xe0000000?std::array<u32,4>{0x80000000,0,0x7fffff00,0x100}: // 24 bits, top-aligned
            std::array<u32,4>{0x80000000,0,0x7fffffff,256};
        const std::array<i64,4> expected=format==0?std::array<i64,4>{-8388608,0,8323072,65536}:
            format==0x50000000?std::array<i64,4>{-8388608,0,8388352,256}:
            std::array<i64,4>{-8388608,0,8388607,1};
        for(u32 n=0;n<32;++n)for(u32 byte=0;byte<bytes;++byte)data.bytes[n*bytes+byte]=u8(raw[n%4]>>(byte*8));
        filter=playing(record);
        check(XBOX::APU::VOICE::render_pcm(record,mix,headroom,filter,ended,&data,source::read),"fixed-rate PCM sample format accepted");
        bool correct=true;for(u32 n=0;n<32;++n)correct&=mix[n]==expected[n%4];
        for(u32 n=32;n<mix.size();++n)correct&=mix[n]==0;
        check(correct,"PCM signed conversion and muted routes match known sample endpoints");
        // OFF envelopes: A at full (level byte FFh), F at zero (00h, as a console's record reads).
        check(record[0x58/4]==0xff000000 && record[0x5c/4]==0x0000001f && record[0x7c/4]==0xffff,"PCM inclusive loop and OFF envelope levels preserve link");
    }
    auto record=make_record(0x58010000);record[0]=1u<<5;record[24]=0x000f000f;
    record[0x5c/4]=2;record[0x24/4]=1;record[0x58/4]=2;
    data={};for(u32 n=0;n<3;++n){data.bytes[n*4]=u8(n+1);data.bytes[n*4+2]=u8(n+5);}
    mix.fill(0);headroom[1]=1;filter=playing(record); // a voice of its own: no gains carried from the renders above
    check(XBOX::APU::VOICE::render_pcm(record,mix,headroom,filter,ended,&data,source::read),"stereo nonzero loop accepted");
    bool correct=true;for(u32 n=0;n<32;++n)correct&=mix[n]==(n%2?512:768) && mix[32+n]==(n%2?768:896);
    check(correct && record[0x58/4]==0xff000002,"stereo routes and per-bin headroom survive repeated short loops");
    { // An empty one-shot sound, its last sample its length less one: ends at once, unheard, reading nothing.
        auto empty=make_record(0x50000000);empty[1]&=~0x02000000u;empty[0x5c/4]=0xffffff;empty[0x54/4]|=1u<<21;
        std::array<i64,1024> silent{};auto state=playing(empty);bool empty_ended=false;
        source sound{};for(auto &byte:sound.bytes)byte=0x40;
        check(XBOX::APU::VOICE::render_pcm(empty,silent,headroom,state,empty_ended,&sound,source::read) && empty_ended &&
              !(empty[0x54/4]&(1u<<21)) && !sound.calls && std::all_of(silent.begin(),silent.end(),[](i64 v){return v==0;}),
              "an empty one-shot sound ends at once");
    }
    // A failed sample read must not publish a partial frame.
    const auto original=record;const auto old_mix=mix;data.calls=0;data.fail_on=1;
    check(!XBOX::APU::VOICE::render_pcm(record,mix,headroom,filter,ended,&data,source::read) && record==original && mix==old_mix,"failed sample read preserves output and cursor");
    for(auto field:std::array<std::array<u32,2>,2>{{{1,0x5a000000},{1,0x56000000}}}) {
        record=make_record(0x50000000);record[field[0]]=field[1];const auto before=record;
        check(!XBOX::APU::VOICE::render_pcm(record,mix,headroom,filter,ended,&data,source::read) && record==before && mix==old_mix,"unsupported PCM processing remains explicit without mutation");
    }
    // An LFO with no delta stays at zero: a voice with only its LFO amounts and delays set plays as it
    // would without them.
    {
        auto plain=make_record(0x50000000),lfo=plain;lfo[0x50/4]=1;lfo[0x70/4]=0xf8000000;
        std::array<i64,1024> plain_mix{},lfo_mix{};
        XBOX::APU::VOICE::voice_state plain_state{},lfo_state{};
        bool plain_ended=false,lfo_ended=false;
        data={};for(u32 n=0;n<64;++n)data.bytes[n]=u8(n*7);
        const bool both=XBOX::APU::VOICE::render_pcm(plain,plain_mix,headroom,plain_state,plain_ended,&data,source::read) &&
                        XBOX::APU::VOICE::render_pcm(lfo,lfo_mix,headroom,lfo_state,lfo_ended,&data,source::read);
        lfo[0x50/4]=plain[0x50/4];lfo[0x70/4]=plain[0x70/4];
        check(both && lfo_mix==plain_mix && lfo==plain && lfo_ended==plain_ended,"an LFO without a delta leaves its voice alone");
    }
    // Envelope engine: the COUNT register steps once per 32-sample frame, so an attack rate of one
    // (sixteen counts) ramps for sixteen frames, a step before each frame plays: 1/16 on the first,
    // full on the sixteenth, then HOLD. The gain applied moves across each frame from the last frame's
    // level, sample n n/32 of the way (the first frame of a voice from silence), as a console's (the
    // APU probe: attack rate 2 read 0, 200h, 600h, ... at sample 0 of every other frame).
    {
        auto env=make_record(0x50000000);
        env[0x54/4]=(2u<<28)|(2u<<24);env[0x8/4]=1;env[0x10/4]=1;
        env[0xc/4]=10<<12;env[0x14/4]=10<<12;
        data={};for(u32 n=0;n<32;++n){data.bytes[n*2]=0;data.bytes[n*2+1]=0x40;}
        filter={};
        bool attacking=true,ramp=true;
        for(u32 frame=0;frame<16;++frame) {
            mix.fill(0);
            const bool rendered=XBOX::APU::VOICE::render_pcm(env,mix,headroom,filter,ended,&data,source::read);
            const u32 phase=frame<15?2:3;
            attacking&=rendered && ((env[0x54/4]>>28)&0xf)==phase && ((env[0x54/4]>>24)&0xf)==phase;
            const i64 level=i64(0x4000<<8)*(frame+1)/16,last=i64(0x4000<<8)*frame/16;
            for(u32 n=0;n<32;++n)ramp&=mix[n]==last+(level-last)*i64(n)/32;
        }
        check(attacking && ramp,"envelope ATTACK steps its level before each frame over sixteen frames per rate unit, the gain moving across each frame to it");
        mix.fill(0);
        check(XBOX::APU::VOICE::render_pcm(env,mix,headroom,filter,ended,&data,source::read) &&
              ((env[0x54/4]>>28)&0xf)==3 && ((env[0x54/4]>>24)&0xf)==3 && mix[0]==0x400000,
              "EA and EF envelopes hold at full after rate*16 frames of ATTACK");
    }
    // The rest of the amplitude envelope, as a console's (the APU probe), each frame's level read at
    // the next frame's sample 0: delay 1 is seventeen silent frames, hold 1 seventeen at full; decay
    // rate 2 falls e^-1/4 a frame from full and stops at the sustain level (40h: 514/2048); a release
    // at rate 2 holds the level byte in 256ths for a frame (FFh: 2040/2048), falls e^-1/4 a frame,
    // runs down a line from frame 22 (8/2048, 7 next) and ends at frame 30.
    {
        data={};for(u32 n=0;n<32;++n){data.bytes[n*2]=0;data.bytes[n*2+1]=0x40;}
        const auto levels=[&](std::array<u32,32> &voice,u32 frames,u32 release_at) {
            std::vector<i64> level;filter={};
            for(u32 frame=0;frame<=frames;++frame) {
                if(frame==release_at){voice[0x54/4]=(voice[0x54/4]&0x00ffffff)|(6u<<28);voice[0x34/4]=(voice[0x6c/4]&0xfff)*16;}
                mix.fill(0);
                if(!XBOX::APU::VOICE::render_pcm(voice,mix,headroom,filter,ended,&data,source::read))return std::vector<i64>{};
                if(frame)level.push_back(mix[0]/2048); // the last frame's level, in 2048ths
            }
            return level;
        };
        auto delayed=make_record(0x50000000);
        delayed[0x54/4]=1u<<28;delayed[0x8/4]=1|1u<<12;delayed[0x34/4]=16;delayed[0xc/4]=0xffu<<24;
        const auto d=levels(delayed,20,~0u);
        check(d.size()==20 && d[16]==0 && d[17]==128 && d[18]==256,"DELAY lasts sixteen frames a unit and one more");
        auto decaying=make_record(0x50000000);
        decaying[0x54/4]=2u<<28;decaying[0xc/4]=0x40u<<24|1u<<12|2;
        const auto e=levels(decaying,28,~0u);
        bool decay=e.size()==28;
        for(u32 f=0;decay && f<=17;++f)decay&=e[f]==2048;
        decay&=e[18]==1594 && e[19]==1242 && e[22]==586 && e[23]==514 && e[27]==514;
        check(decay,"HOLD lasts sixteen frames a unit and one more, then DECAY falls e^-1/4 a frame at rate 2 to the sustain level");
        auto released=make_record(0x50000000);
        released[0x54/4]=2u<<28;released[0xc/4]=0xffu<<24;released[0x6c/4]=2;
        const auto r=levels(released,40,2);
        check(r.size()==40 && r[1]==2048 && r[2]==2040 && r[3]==1588 && r[5]==963 && r[24]==8 && r[25]==7 &&
              r[31]==1 && r[32]==0 && ((released[0x54/4]>>28)&0xf)==7,
              "RELEASE holds the level byte a frame, falls e^-1/4 a frame at rate 2, then runs down a line and ends");
    }
    // Pitch in 4096ths of an octave: -4096 plays half speed (16 source samples a frame, midpoints
    // interpolated), +4096 double speed. The 8-point kernel reproduces a ramp exactly once its taps
    // are all on it; at the start, the three samples before the cursor are silence: at 0.5,
    // (1225*1 - 245*2 + 49*3 - 5*4)/2048 of 65536, at 1.5 (1225*1 + 1225*2 - 245*3 + 49*4 - 5*5)/2048.
    {
        data={};for(u32 n=0;n<64;++n){data.bytes[n*2]=0;data.bytes[n*2+1]=u8(n);}
        auto slow=make_record(0x50000000);slow[0x5c/4]=63;slow[0x7c/4]=0xf000ffff;
        mix.fill(0);filter=playing(slow); // VOICE_ON clears what a voice passed
        check(XBOX::APU::VOICE::render_pcm(slow,mix,headroom,filter,ended,&data,source::read) &&
              (slow[0x58/4]&0xffffff)==16 && mix[0]==0 && mix[1]==27584 && mix[2]==256*256 && mix[3]==99552 &&
              mix[31]==(15*256+128)*256,
              "pitch -4096 advances half a source sample per output sample, 8-point Lagrange interpolated");
        auto fast=make_record(0x50000000);fast[0x5c/4]=63;fast[0x7c/4]=0x1000ffff;
        mix.fill(0);filter=playing(fast);
        check(XBOX::APU::VOICE::render_pcm(fast,mix,headroom,filter,ended,&data,source::read) &&
              (fast[0x58/4]&0xffffff)==0 && mix[1]==2*256*256 && mix[31]==62*256*256,
              "pitch +4096 advances two source samples per output sample and wraps the loop");
    }
    // The cursor's fraction carries between frames: at 2^(-7502/4096) = 0.2811 two frames advance
    // 17.99 samples, where dropping the fraction each frame would advance 16.
    {
        auto phase=make_record(0x50000000);phase[0x5c/4]=63;phase[0x7c/4]=0xe2b2ffff;
        filter={};
        check(XBOX::APU::VOICE::render_pcm(phase,mix,headroom,filter,ended,&data,source::read) &&
              XBOX::APU::VOICE::render_pcm(phase,mix,headroom,filter,ended,&data,source::read) &&
              (phase[0x58/4]&0xffffff)==17 && !ended,"cursor fraction carries from frame to frame");
    }
    // A voice ends itself: at a one-shot buffer's end after the samples it has, or once its
    // amplitude envelope has released (state 7), and reports it.
    {
        data={};for(u32 n=0;n<32;++n){data.bytes[n*2]=0;data.bytes[n*2+1]=0x10;}
        auto shot=make_record(0x50000000);shot[1]&=~0x02000000u;shot[0x5c/4]=15;shot[0x54/4]=1u<<21;
        filter=playing(shot);mix.fill(0);
        check(XBOX::APU::VOICE::render_pcm(shot,mix,headroom,filter,ended,&data,source::read) && ended &&
              !(shot[0x54/4]&(1u<<21)) && mix[15]==0x100000 && mix[16]==0,"one-shot end plays its samples, retires and reports the voice");
        // Its last sample on the frame's last step ends it on that frame, not with a stale cursor.
        auto edge=make_record(0x50000000);edge[1]&=~0x02000000u;edge[0x5c/4]=31;edge[0x54/4]=1u<<21;
        mix.fill(0);
        check(XBOX::APU::VOICE::render_pcm(edge,mix,headroom,filter,ended,&data,source::read) && ended &&
              !(edge[0x54/4]&(1u<<21)) && mix[31]==0x100000,"one-shot ending on a frame boundary retires on that frame");
        auto past=make_record(0x50000000);past[1]&=~0x02000000u;past[0x5c/4]=15;past[0x58/4]=16;past[0x54/4]=1u<<21;
        mix.fill(0);
        check(XBOX::APU::VOICE::render_pcm(past,mix,headroom,filter,ended,&data,source::read) && ended &&
              !(past[0x54/4]&(1u<<21)) && mix[0]==0,"one-shot cursor past its end retires without output");
        auto released=make_record(0x50000000);released[0x54/4]=(7u<<28)|(1u<<21);
        mix.fill(0);
        check(XBOX::APU::VOICE::render_pcm(released,mix,headroom,filter,ended,&data,source::read) && ended &&
              !(released[0x54/4]&(1u<<21)) && mix[0]==0,"amplitude release done retires and reports the voice");
    }
    // Xbox ADPCM (container 2): the header sample, then IMA codes. From 1000 at step index 0, codes
    // 7, 0, 8 give 1011, 1013, 1012; a stereo block interleaves its channels' 4-byte chunks.
    {
        data={};
        data.bytes[0]=0xe8;data.bytes[1]=0x03;          // mono header: 1000, index 0
        data.bytes[4]=0x07;data.bytes[5]=0x08;           // codes 7,0 then 8,0
        auto mono=make_record(0x80000000);mono[0x5c/4]=63;
        filter=playing(mono);mix.fill(0);
        check(XBOX::APU::VOICE::render_pcm(mono,mix,headroom,filter,ended,&data,source::read) &&
              mix[0]==1000*256 && mix[1]==1011*256 && mix[2]==1013*256 && mix[3]==1012*256,"mono ADPCM decodes the header sample then IMA codes");
        data={};
        data.bytes[0]=0xe8;data.bytes[1]=0x03;          // left header: 1000
        data.bytes[4]=0x0c;data.bytes[5]=0xfe;           // right header: -500
        data.bytes[8]=0x07;                              // left chunk 0: code 7
        data.bytes[12]=0x0f;                             // right chunk 0: code 15
        auto stereo=make_record(0x88010000);stereo[0]=1u<<5;stereo[24]=0x000f000f;stereo[0x5c/4]=63;
        filter=playing(stereo);mix.fill(0);headroom.fill(0);
        check(XBOX::APU::VOICE::render_pcm(stereo,mix,headroom,filter,ended,&data,source::read) &&
              mix[0]==1000*256 && mix[1]==1011*256 && mix[32]==-500*256 && mix[33]==-511*256,"stereo ADPCM interleaves channel chunks");
    }
    // DLS2 low-pass (mode 1): f = 2^(FC0/4096), q = FC1/32768, high then band then low each step, no
    // input gain. A constant input passes at once through the open filter; known answers for f = 1/2,
    // q = 1/2 from the filter recurrence (a console's order and gain: the APU probe).
    {
        data={};for(u32 n=0;n<32;++n){data.bytes[n*2]=0xe8;data.bytes[n*2+1]=0x03;} // 1000
        auto open=make_record(0x50000000);open[0x18/4]=1u<<16;open[0x74/4]=0x80000000;
        filter=playing(open);mix.fill(0);
        check(XBOX::APU::VOICE::render_pcm(open,mix,headroom,filter,ended,&data,source::read) &&
              mix[0]==256000 && mix[1]==256000 && mix[31]==256000,"open DLS2 filter with unit damping passes a constant at once");
        auto half=make_record(0x50000000);half[0x18/4]=1u<<16;half[0x74/4]=0x4000f000;
        filter=playing(half);mix.fill(0);
        check(XBOX::APU::VOICE::render_pcm(half,mix,headroom,filter,ended,&data,source::read) &&
              mix[0]==64000 && mix[1]==160000 && mix[2]==256000 && mix[3]==328000 && mix[4]==364000 && mix[5]==364000,
              "DLS2 filter with f=1/2, q=1/2 follows the state-variable recurrence, high then band then low");
        // ENV1's FC scale moves the cutoff by a sixteenth of an octave a step at full F envelope:
        // a scale of -16 from FC0 = 0 is the same f = 1/2 filter.
        auto enveloped=make_record(0x50000000);enveloped[0x18/4]=1u<<16;enveloped[0x74/4]=0x40000000;
        enveloped[0x10/4]=0xf0000000;enveloped[0x14/4]=0xff000000;enveloped[0x54/4]=5u<<24;
        filter=playing(enveloped);mix.fill(0);
        check(XBOX::APU::VOICE::render_pcm(enveloped,mix,headroom,filter,ended,&data,source::read) &&
              mix[0]==64000 && mix[1]==160000 && mix[2]==256000 && mix[3]==328000 && mix[4]==364000 && mix[5]==364000,
              "the F envelope's FC scale lowers the DLS2 cutoff a sixteenth of an octave a step");
        auto bypass=make_record(0x50000000);bypass[0x74/4]=0x4000f000;
        filter=playing(bypass);mix.fill(0);
        check(XBOX::APU::VOICE::render_pcm(bypass,mix,headroom,filter,ended,&data,source::read) && mix[0]==256000,
              "filter mode zero bypasses the DLS2 coefficients");
        // ParaEQ (mode 2): y = x + G q band of the state-variable filter, f = 2^(FCB 15:0/4096) at
        // most FFFFh/10000h, G = FCB 31:16 in 8192ths, q = 2^-Q (MISC 20:18), each step and the output
        // in sixteenths. At f = 1 and q = 1 an impulse gives about (1 + G, -G, 0): with G = -9858/8192
        // (D97Eh) a console gave F2FC50h and 4D02D0h for 400000h (the APU probe), as here.
        data={};data.bytes[0]=0x00;data.bytes[1]=0x40; // S16 4000h, then silence
        auto peq=make_record(0x50000000);peq[0x18/4]=2u<<16;peq[0x78/4]=0xd97e0000;
        filter=playing(peq);mix.fill(0);
        check(XBOX::APU::VOICE::render_pcm(peq,mix,headroom,filter,ended,&data,source::read) &&
              mix[0]==0xf2fc50-0x1000000 && mix[1]==0x4d02d0 && mix[2]==304,"ParaEQ at f 1, q 1 adds G times the band to the voice");
        // Q 2: q = 1/4 damps the filter (its band is about -x/4 a step later) and scales its share,
        // about (1 + G/4, -G/16).
        peq[0x18/4]=2u<<16|2u<<18;filter=playing(peq);mix.fill(0);
        check(XBOX::APU::VOICE::render_pcm(peq,mix,headroom,filter,ended,&data,source::read) &&
              mix[0]==2932496 && mix[1]==315408,"ParaEQ's Q damps its filter and scales the band by 2^-Q");
        // A stereo voice's ParaEQ takes FCA for channel 0 and FCB for channel 1, as its DLS2 filter
        // (a console: the APU probe). An impulse in both channels, FCA's G = -9858/8192 at f = 1:
        // channel 0 gives (1 + G, -G), channel 1 passes.
        data={};data.bytes[1]=0x40;data.bytes[3]=0x40;
        auto peq2=make_record(0x58010000);peq2[0]=1u<<5;peq2[24]=0x000f000f;peq2[0x18/4]=2u<<16;peq2[0x74/4]=0xd97e0000;
        filter=playing(peq2);mix.fill(0);headroom.fill(0);
        check(XBOX::APU::VOICE::render_pcm(peq2,mix,headroom,filter,ended,&data,source::read) &&
              mix[0]==0xf2fc50-0x1000000 && mix[1]==0x4d02d0 && mix[32]==4194304 && mix[33]==0,
              "a stereo voice's ParaEQ takes FCA for channel 0 and FCB for channel 1");
    }
    // A console's own frames (the APU probe), an impulse of 400000h every 32 samples: the
    // filters round each step to a sixteenth and take 2^(FC/4096) to a 1024th of an octave,
    // rounded down, as their sixteen-bit coefficient (D97Eh gives 3043h).
    {
        data={};data.bytes[1]=0x40;
        const auto frame_after=[&](std::array<u32,32> voice,u32 frames,std::array<u32,32> &out) {
            filter={};bool ok=true;
            for(u32 f=0;f<frames;++f){mix.fill(0);ok&=XBOX::APU::VOICE::render_pcm(voice,mix,headroom,filter,ended,&data,source::read);}
            for(u32 n=0;n<32;++n)out[n]=u32(mix[n])&0xffffff;
            return ok;
        };
        // DLS2 at FC0 E000h, FC1 400h (q = 1/32, below the 0.075 a reference clamped it to): the
        // rounding settles into a four-frame cycle, the console's frame among them.
        const std::array<u32,32> ringing{0x08a950,0x0a14d0,0x0adc30,0x0af440,0x0a5cd0,0x0920d0,0x075530,0x0517e0,
            0x028d80,0xffdf60,0xfd38b0,0xfac3c0,0xf8a780,0xf70500,0xf5f570,0xf588b0,0xf5c440,0xf6a310,0xf815f0,0xfa0490,
            0xfc4f00,0xfecff0,0x015ee0,0x03d2c0,0x060490,0x07d1b0,0x091e20,0x09d610,0x09ef30,0x096930,0x084db0,0x06af80};
        auto dls2=make_record(0x50000000);dls2[0x18/4]=1u<<16;dls2[0x74/4]=0x0400e000;
        std::array<u32,32> got{};
        check(frame_after(dls2,100,got) && got==ringing,"DLS2 at FC1 400h rings as a console's, each step in sixteenths");
        // ParaEQ at D97Eh both halves, Q 0.
        const std::array<u32,32> peaking{0x30d9b0,0xf42600,0xf73ef0,0xfa1220,0xfc92e0,0xfeba10,0x0084d0,0x01f470,
            0x030d00,0x03d4d0,0x045420,0x049410,0x049e50,0x047ca0,0x043860,0x03dab0,0x036b80,0x02f230,0x027500,0x01f8f0,
            0x018270,0x011480,0x00b170,0x005ab0,0x001120,0xffd4d0,0xffa570,0xff8230,0xff6a00,0xff5bd0,0xff5620,0xff5770};
        auto peq=make_record(0x50000000);peq[0x18/4]=2u<<16;peq[0x78/4]=0xd97ed97e;
        check(frame_after(peq,8,got) && got==peaking,"ParaEQ at D97Eh matches a console's response to the bit (coefficient 3043h)");
        // FC0 0: the coefficient stops at FFFFh, so the open filter passes 1 - 2^-15 and leaves 3 2^-16.
        auto open=make_record(0x50000000);open[0x18/4]=1u<<16;open[0x74/4]=0x80000000;
        check(frame_after(open,2,got) && got[0]==0x3fff80 && got[1]==0x0000c0,"the open DLS2 filter's coefficient stops at FFFFh");
        // The F envelope bends the ParaEQ's frequency as it does the DLS2 filter's: FC scale -16 at
        // full (sustain FFh) from f = 1 is the ParaEQ at F000h (f = 1/2).
        std::array<u32,32> bent{},plain{};
        auto bend=make_record(0x50000000);bend[0x18/4]=2u<<16;bend[0x78/4]=0xd97e0000;
        bend[0x10/4]=0xf0000000;bend[0x14/4]=0xff000000;bend[0x54/4]=5u<<24;
        auto half=make_record(0x50000000);half[0x18/4]=2u<<16;half[0x78/4]=0xd97ef000;
        check(frame_after(bend,3,bent) && frame_after(half,3,plain) && bent==plain && bent!=got,
              "the F envelope moves the ParaEQ's frequency by its FC scale");
    }
    // The F envelope after its attack, as a console's cutoff showed: hold 0 holds a frame, decay rate 0
    // holds one more, then it sustains (here at 0).
    {
        data={};for(u32 n=0;n<32;++n){data.bytes[n*2]=0;data.bytes[n*2+1]=0x40;}
        auto env=make_record(0x50000000);env[0x54/4]=2u<<24;env[0x10/4]=1;
        filter={};
        std::array<u32,20> levels{},phases{};bool ok=true;
        for(u32 f=0;f<20;++f) {
            mix.fill(0);ok&=XBOX::APU::VOICE::render_pcm(env,mix,headroom,filter,ended,&data,source::read);
            levels[f]=env[0x5c/4]>>24;phases[f]=(env[0x54/4]>>24)&0xf;
        }
        check(ok && levels[15]==255 && phases[15]==3 && levels[16]==255 && phases[16]==4 && levels[17]==255 && phases[17]==5 &&
              levels[18]==0,"the F envelope holds a frame, passes a frame of decay rate 0, then sustains");
    }
    // Changes move across a frame (the APU probe). Pitch 0 to -1000h: the cursor advances 23 on
    // that frame (2^(-n/32) summed), then 16 a frame.
    {
        data={};
        auto voice=make_record(0x50000000);voice[0x5c/4]=255;
        filter={};
        bool ok=true;u32 cursor=0;std::array<u32,3> advance{};
        for(u32 f=0;f<4;++f) {
            if(f==1)voice[0x7c/4]=0xf000ffff;
            mix.fill(0);ok&=XBOX::APU::VOICE::render_pcm(voice,mix,headroom,filter,ended,&data,source::read);
            const u32 now=voice[0x58/4]&0xffffff;
            if(f)advance[f-1]=(now-cursor)&0x3ff;
            cursor=now;
        }
        check(ok && advance==std::array<u32,3>{23,16,16},"a pitch change moves across the frame in the log domain");
    }
    // The LFOs: A at delta 100h advances a sixteenth of a quarter turn a frame, so +64 amplitude
    // (8 attenuation units a step) cuts 8 units more each frame: a decibel on the eighth frame (a
    // console's 14600/16384), heard at the ninth frame's first sample. A negative amount can't raise
    // the route.
    {
        data={};for(u32 n=0;n<32;++n){data.bytes[n*2]=0;data.bytes[n*2+1]=0x40;}
        auto voice=make_record(0x50000000);voice[0x6c/4]=0x100u<<12;voice[0x70/4]=64;
        auto boost=voice;boost[0x70/4]=0x80;
        filter={};bool ok=true;
        for(u32 f=0;f<9;++f){mix.fill(0);ok&=XBOX::APU::VOICE::render_pcm(voice,mix,headroom,filter,ended,&data,source::read);}
        check(ok && mix[0]==0x390800,"the amplitude LFO deepens the cut by its amount times its value");
        filter={};
        for(u32 f=0;f<9;++f){mix.fill(0);ok&=XBOX::APU::VOICE::render_pcm(boost,mix,headroom,filter,ended,&data,source::read);}
        check(ok && mix[0]==0x400000,"a negative amplitude LFO amount can't raise a route above its level");
        // F at delta 3FFh, pitch +127: 32 units a step at full, the cursor moving ahead of 32 a frame.
        auto vibrato=make_record(0x50000000);vibrato[0x5c/4]=255;vibrato[0x6c/4]=0x3ffu<<22;vibrato[0x70/4]=0x7fu<<24;
        filter={};
        for(u32 f=0;f<10;++f){mix.fill(0);ok&=XBOX::APU::VOICE::render_pcm(vibrato,mix,headroom,filter,ended,&data,source::read);}
        // Ten frames at 32 would leave the cursor at 64 in its 256-sample loop; the bend takes it about
        // 80 samples further.
        const u32 ahead=((vibrato[0x58/4]&0xffffff)+256-64)%256;
        check(ok && ahead>70 && ahead<90,"the F LFO bends the pitch");
    }
    // Attenuations, as a console's (the APU probe, DC 400000h): straight lines between whole
    // decibels of a 4095-based table, rounded down, a line to silence from 48 to 63 dB.
    {
        data={};for(u32 n=0;n<32;++n){data.bytes[n*2]=0;data.bytes[n*2+1]=0x40;}
        const auto level=[&](u32 attenuation) {
            auto voice=make_record(0x50000000);voice[24]=0xffff0000|(attenuation<<4);
            filter=playing(voice);mix.fill(0);
            return XBOX::APU::VOICE::render_pcm(voice,mix,headroom,filter,ended,&data,source::read) ? mix[31] : i64(-1);
        };
        bool table=true;
        for(const auto &[att,want]:std::array<std::array<u32,2>,12>{{{0x001,0x3fe000},{0x010,0x3e3f00},{0x020,0x3c8200},
            {0x07f,0x32ec00},{0x0c0,0x2d4c00},{0x3ff,0x0a2800},{0x500,0x066800},{0x7ff,0x019c00},{0xc00,0x004000},
            {0xe00,0x001c00},{0xf00,0x000c00},{0xfb0,0x000100}}})table&=level(att)==i64(want);
        check(table && level(0xfbf)==0 && level(0xfc0)==0,"attenuation follows a console's table and is silent from FC0h");
        // An envelope's level times the attenuation, rounded down to 16384ths: sustain 80h at 100h.
        auto both=make_record(0x50000000);both[24]=0xffff0000|(0x100u<<4);both[0xc/4]=0x80u<<24;both[0x54/4]=5u<<28;
        filter=playing(both);filter.route_gain[0]=5188.0f;mix.fill(0);
        check(XBOX::APU::VOICE::render_pcm(both,mix,headroom,filter,ended,&data,source::read) && mix[0]==0x144400 && mix[31]==0x144400,
              "an envelope level times an attenuation rounds down to a 16384th");
        // A new voice fades in across its first frame (0, 1/4, 1/2, 3/4, 31/32 at
        // samples 0, 8, 16, 24, 31).
        auto fresh=make_record(0x50000000);
        filter={};mix.fill(0);
        check(XBOX::APU::VOICE::render_pcm(fresh,mix,headroom,filter,ended,&data,source::read) && mix[0]==0 && mix[8]==0x100000 &&
              mix[16]==0x200000 && mix[31]==0x3e0000,"a new voice fades in across its first frame");
    }
    // A multipass voice scales its bin up by its format headroom (13:15): from a DC of 008000h, 2^7
    // gives 400000h, as a console's (the APU probe).
    {
        data={};for(u32 n=0;n<32;++n){data.bytes[n*2]=0x80;data.bytes[n*2+1]=0;}
        auto source_voice=make_record(0x50000000);source_voice[0]=9;
        auto pass=make_record(0);pass[1]=(1u<<26)|(1u<<21)|(9u<<16)|(7u<<13);
        XBOX::APU::VOICE::voice_state source_state=playing(source_voice),pass_state=playing(pass);
        XBOX::APU::VOICE::voice_job source_job{source_voice,&source_state,false,0},pass_job{pass,&pass_state,false,0};
        size_t failed=0;mix.fill(0);headroom.fill(0);
        const bool rendered=XBOX::APU::VOICE::render_frame(std::span(&source_job,1),mix,headroom,&data,source::read,failed) &&
                            XBOX::APU::VOICE::render_frame(std::span(&pass_job,1),mix,headroom,&data,source::read,failed);
        check(rendered && mix[9*32]==0 && mix[0]==0x400000 && mix[31]==0x400000,"a multipass voice scales its bin up by its format headroom");
    }
    {
        // A mono S16 stream: SSL list A (pages 4, 5: 20 samples each) then list B (page 8: 30
        // samples), the table at 0x800. Samples are 1000+n, 2000+n and 3000+n by segment.
        struct physical_memory {
            std::array<u8,4096> bytes{};
            static bool read(void *context,u64 address,u8 *out,u32 count) {
                auto &m=*static_cast<physical_memory *>(context);
                if(address>m.bytes.size() || count>m.bytes.size()-address)return false;
                std::memcpy(out,m.bytes.data()+address,count);return true;
            }
        } memory;
        constexpr u32 table=0x800;
        const auto segment=[&](u32 page,u32 address,u32 samples,i16 first) {
            const u32 length=samples|(1u<<16); // 16-bit container, one sample a block, mono
            std::memcpy(&memory.bytes[table+page*8],&address,4);std::memcpy(&memory.bytes[table+page*8+4],&length,4);
            for(u32 n=0;n<samples;++n){const i16 value=i16(first+i16(n));std::memcpy(&memory.bytes[address+n*2],&value,2);}
        };
        segment(4,0x100,20,1000);segment(5,0x200,20,2000);segment(8,0x300,30,3000);
        auto stream=make_record(0x51000000);stream[1]&=~0x02000000u;
        stream[0x20/4]=(4u<<8)|2;stream[0x5c/4]=(8u<<8)|1;stream[0x24/4]=4u<<8;
        XBOX::APU::VOICE::voice_state state=playing(stream);
        XBOX::APU::VOICE::voice_job job{stream,&state,false,0};
        size_t failed=0;
        const auto frame=[&] {
            mix.fill(0);
            return XBOX::APU::VOICE::render_frame(std::span(&job,1),mix,headroom,&memory,nullptr,failed,
                                                  physical_memory::read,table);
        };
        bool correct=frame();
        for(u32 n=0;n<32;++n)correct&=mix[n]==i64(n<20?1000+n:2000+(n-20))*256;
        check(correct && !job.ssl_done && !job.ended && (job.record[0x24/4]&0xffffff)==((4u<<8)|1) &&
              (job.record[0x58/4]&0xffffff)==12,"a stream plays its SSL segments in turn, its cursor the list page, segment and sample");
        correct=frame();
        for(u32 n=0;n<32;++n)correct&=mix[n]==i64(n<8?2012+n:3000+(n-8))*256;
        check(correct && job.ssl_done==1 && (job.record[0x24/4]&0xffffff)==(8u<<8) && (job.record[0x58/4]&0xffffff)==24 &&
              state.ssl_list==1,"leaving list A for list B reports list A done");
        // The host has not refilled list A: the stream plays out list B and runs dry.
        job.record[0x20/4]=4u<<8;job.record[0x54/4]|=1u<<21;
        correct=frame();
        for(u32 n=0;n<32;++n)correct&=mix[n]==(n<6?i64(3024+n)*256:0);
        check(correct && job.ssl_done==2 && job.ended && !(job.record[0x54/4]&(1u<<21)),
              "a stream whose next list is empty reports its list done and turns off");
    }
    {
        // 3D voices (the board's handles 0-63): routes 0-3 go to the HRTF submixes, hearing the ears
        // of the HRTF entry a voice names. Samples are S16 64(n+1), the HRTF target table at 0x800.
        // Entry 1 passes both ears at 31/32 (tap 0 = 7Fh, the largest size).
        struct memory_t {
            std::array<u8,4096> bytes{};
            static bool read(void *context,u64 address,u8 *out,u32 count) {
                auto &m=*static_cast<memory_t *>(context);
                if(address>m.bytes.size() || count>m.bytes.size()-address)return false;
                std::memcpy(out,m.bytes.data()+address,count);return true;
            }
        } memory;
        for(u32 n=0;n<32;++n){const i16 value=i16(64*(n+1));std::memcpy(&memory.bytes[n*2],&value,2);}
        memory.bytes[0x800+64]=memory.bytes[0x800+64+1]=0x7f;
        auto voice=make_record(0x50000000);voice[24]=0x000f000f;voice[0x1c/4]=0xffff;
        // Mode 3 is I3DL2 alone on a 3D voice: the DLS2 coefficients stay out of it.
        voice[0x18/4]=3u<<16;voice[0x74/4]=0x40000000;
        XBOX::APU::VOICE::voice_state state{};
        XBOX::APU::VOICE::voice_job job{voice,&state,false,0,true};
        XBOX::APU::VOICE::three_d_setup setup{{3,4,5,6},1,0x800};
        size_t failed=0;
        const auto frame=[&](const XBOX::APU::VOICE::three_d_setup *three_d) {
            mix.fill(0);job.record=voice;
            return XBOX::APU::VOICE::render_frame(std::span(&job,1),mix,headroom,&memory,memory_t::read,failed,
                                                  memory_t::read,0,three_d);
        };
        bool correct=frame(&setup) && std::all_of(mix.begin(),mix.end(),[](i64 v){return v==0;});
        check(correct,"a 3D voice without an HRTF entry is silent on its submix routes");
        // Routes 0 and 1 hear the left ear, unaffected by the HRTF headroom (1 here, as a console).
        voice[0x1c/4]=1;state=playing(voice);
        correct=frame(&setup);
        for(u32 n=0;n<32;++n)correct&=mix[n]==0 && mix[3*32+n]==15872*i64(n+1) && mix[4*32+n]==15872*i64(n+1);
        check(correct,"a 3D voice's routes 0 and 1 reach the HRTF submixes, the HRTF headroom ignored, mode 3 without DLS2");
        // A bin's own headroom applies to a 3D route into it.
        headroom[3]=1;state=playing(voice);
        correct=frame(&setup);
        for(u32 n=0;n<32;++n)correct&=mix[3*32+n]==7936*i64(n+1) && mix[4*32+n]==15872*i64(n+1);
        headroom[3]=0;state=playing(voice);
        check(correct,"a 3D route into a bin takes the bin's headroom");
        // Entry 2: left tap 0 = 1/16 (40h: exponent 4, mantissa 0), right tap 1 = -1/16 (sign and
        // magnitude, C0h), the left ear 2.5 samples (s6.9 0500h, positive) later. Routes 0 and 1 hear
        // the left ear, 2 and 3 the right: route 0 (bin 3) and route 2 (bin 5) play, 1 and 3 are off.
        std::array<u8,64> entry{};entry[0]=0x40;entry[3]=0xc0;entry[63]=0x05;
        std::memcpy(&memory.bytes[0x800+2*64],entry.data(),entry.size());
        const std::array<u32,2> volumes{voice[24],voice[25]};
        voice[0x1c/4]=2;voice[24]=voice[25]=0xffff000f;state=playing(voice);
        correct=frame(&setup);
        voice[24]=volumes[0];voice[25]=volumes[1];
        for(u32 n=0;n<32;++n) {
            const i64 left=n<2?0:1024*i64(n)-1536,right=-1024*i64(n);
            correct&=mix[3*32+n]==left && mix[4*32+n]==0 && mix[5*32+n]==right;
        }
        check(correct,"an HRTF entry's taps are small floats shaping each ear, routes 0-1 the left and 2-3 the right, "
                      "and a positive interaural delay holds the left ear back");
        // The I3DL2 filter: one-pole low-passes y = (1 - a) x + a y', the direct path's a in FCB 15:0
        // (routes 0-4 and 6: the submixes, here through entry 1 at 31/32, and the I3DL2 send) and the
        // room path's in FCB 31:16 (routes 5 and 7), as a console splits them, each kept in sixteenths
        // (halves up). For the ramp x = k(n+1) and a = 1/2, y is about kn + k/2^(n+1). Routes 4 and 5
        // go to bins 8 and 9 at full level.
        {
            auto filtered=voice;filtered[0x1c/4]=1;
            filtered[0]=(filtered[0]&~(31u<<21)&~(31u<<26))|8u<<21|9u<<26;filtered[26]=0x0000000f;
            const auto run=[&](u32 fcb) {
                filtered[0x78/4]=fcb;state=playing(filtered);mix.fill(0);job.record=filtered;setup.headroom=1;
                return XBOX::APU::VOICE::render_frame(std::span(&job,1),mix,headroom,&memory,memory_t::read,failed,
                                                      memory_t::read,0,&setup);
            };
            const auto ramp=[](i64 k,u32 n){return k*i64(n+1);};
            const auto lowpassed=[](i64 k,u32 n) {
                double y=0;
                for(u32 m=0;m<=n;++m){const double x=double(k*i64(m+1));y=std::floor((x+(y-x)*0.5)/16.0+0.5)*16.0;}
                return i64(y);
            };
            const auto heard=[](i64 v){return std::llround(double(v)*31.0/32.0);};
            bool direct=run(0x00008000),room=true;
            for(u32 n=0;n<12;++n)direct&=mix[3*32+n]==heard(lowpassed(16384,n)) && mix[8*32+n]==lowpassed(16384,n) &&
                                          mix[9*32+n]==ramp(16384,n);
            room&=run(0x80000000);
            for(u32 n=0;n<12;++n)room&=mix[3*32+n]==heard(ramp(16384,n)) && mix[8*32+n]==ramp(16384,n) &&
                                        mix[9*32+n]==lowpassed(16384,n);
            check(direct && room,"a 3D voice's I3DL2 filter low-passes routes 0-4 by FCB 15:0 and route 5 by FCB 31:16");
            // Mode 2 adds the ParaEQ from FCA (FCB being the I3DL2's): at f = 1, q = 1, G = 6651/8192
            // (19FBh) the first sample is about x (1 + G), on every route.
            filtered[0x18/4]=2u<<16;filtered[0x74/4]=0x19fb0000;
            bool peq=run(0);
            const auto eq=[](i64 v) {
                const auto r16=[](double x){return std::floor(x/16.0+0.5)*16.0;};
                return i64(r16(double(v)+6651.0/8192.0*r16(double(v)*65535.0/65536.0)));
            };
            peq&=mix[8*32]==eq(16384) && mix[9*32]==eq(16384) && mix[3*32]==std::llround(double(eq(16384))*31.0/32.0);
            check(peq,"a 3D voice's mode 2 runs the ParaEQ from FCA");
            state=playing(voice);setup.headroom=1;
        }
        check(!frame(nullptr) && failed==0 && job.record==voice,"a 3D voice renders only with the 3D setup");
        // A stereo 3D voice plays its channel 0 alone, through its ears and its other routes (a
        // console, the APU probe: left 4000h, right 1000h, every route heard the left).
        voice[1]=0x58010000|0x02000000;voice[0x1c/4]=1;voice[0]|=7u<<21;voice[26]&=~0xfff0u;state=playing(voice);
        correct=frame(&setup);
        for(u32 n=0;n<32;++n)correct&=mix[3*32+n]==(n<16?15872*i64(2*n+1):0) && mix[4*32+n]==mix[3*32+n] &&
                                        mix[7*32+n]==(n<16?16384*i64(2*n+1):0);
        check(correct,"a stereo 3D voice plays its channel 0 alone");
        // A multipass voice among the first 64 is a 3D voice: DirectSound's 3D submix (Conker's)
        // names an HRTF entry, filter mode 3 with FCA 0 and the I3DL2's words in FCB. Its routes 0
        // and 1 hear its left ear, and its burst through I3DL2 alone dies away; filtered as a 2D voice,
        // mode 3's DLS2 from FCA 0 (f = 1, q = 0) rang on at fs/6 after its bin fell silent.
        {
            auto pass=make_record(0);pass[1]=(1u<<26)|(1u<<21)|(9u<<16);pass[24]=0x000f000f;pass[0x1c/4]=1;
            pass[0x18/4]=3u<<16;pass[0x74/4]=0;pass[0x78/4]=0x6b9b6b9b;
            XBOX::APU::VOICE::voice_state pass_state=playing(pass);
            XBOX::APU::VOICE::voice_job pass_job{pass,&pass_state,false,0,true};
            const auto pass_frame=[&](i64 burst) {
                mix.fill(0);for(u32 n=0;n<4;++n)mix[9*32+n]=burst;
                return XBOX::APU::VOICE::render_frame(std::span(&pass_job,1),mix,headroom,&memory,memory_t::read,failed,
                                                      memory_t::read,0,&setup);
            };
            bool placed=pass_frame(0x100000) && mix[3*32]!=0 && mix[3*32]==mix[4*32] && mix[0]==0;
            bool quiet=pass_frame(0);
            for(u32 n=0;n<32*32;++n)quiet&=mix[n]==0;
            check(placed && quiet,"a 3D multipass voice is heard through its HRTF entry and I3DL2 filter, without ringing");
        }
    }
    {
        // Interleaved sources: a PCM step is a block of samples-per-block samples, the voice's
        // channels at its start. A mono voice plays the first of each two-sample block.
        headroom.fill(0);
        auto voice=make_record(0x50010000);data={};
        for(u32 n=0;n<32;++n){const i16 a=i16(100*(n+1)),b=-1;std::memcpy(&data.bytes[n*4],&a,2);std::memcpy(&data.bytes[n*4+2],&b,2);}
        mix.fill(0);filter=playing(voice);
        bool correct=XBOX::APU::VOICE::render_pcm(voice,mix,headroom,filter,ended,&data,source::read);
        for(u32 n=0;n<32;++n)correct&=mix[n]==i64(100*(n+1))*256;
        check(correct,"a mono voice plays the first sample of each two-sample block");
        // A stereo stream on the third and fourth channels of six (Xbox DirectSound plays 5.1 as three
        // stereo voices over one source): its segment starts two samples into the block. Channel c of
        // block n is 1000c+n.
        struct physical_memory {
            std::array<u8,4096> bytes{};
            static bool read(void *context,u64 address,u8 *out,u32 count) {
                auto &m=*static_cast<physical_memory *>(context);
                if(address>m.bytes.size() || count>m.bytes.size()-address)return false;
                std::memcpy(out,m.bytes.data()+address,count);return true;
            }
        } memory;
        for(u32 n=0;n<32;++n)for(u32 c=0;c<6;++c){const i16 value=i16(1000*c+n);std::memcpy(&memory.bytes[0x100+(n*6+c)*2],&value,2);}
        const u32 address=0x104,length=32|(1u<<16)|(5u<<18)|(1u<<23);
        std::memcpy(&memory.bytes[0x800],&address,4);std::memcpy(&memory.bytes[0x804],&length,4);
        auto stream=make_record(0x59050000);stream[1]=0x59050000;stream[0]=1u<<5;stream[24]=0x000f000f;
        stream[0x20/4]=1;stream[0x5c/4]=0;stream[0x24/4]=0;
        XBOX::APU::VOICE::voice_state state=playing(stream);
        XBOX::APU::VOICE::voice_job job{stream,&state,false,0};
        size_t failed=0;mix.fill(0);
        correct=XBOX::APU::VOICE::render_frame(std::span(&job,1),mix,headroom,&memory,nullptr,failed,physical_memory::read,0x800);
        for(u32 n=0;n<32;++n)correct&=mix[n]==i64(2000+n)*256 && mix[32+n]==i64(3000+n)*256;
        check(correct,"a stereo stream reads its two channels from each six-sample block");
    }
}

template<class Check> void voice_pcm_board_tests(XBOX::core &b,Check check) {
    b.reset();
    const auto pci=[&](u32 offset,u32 value){b.write_io(0xcf8,0x80002800|offset,4);b.write_io(0xcfc,value,4);if(b.apu.fe_deadline)b.service_front_end(b.apu.fe_deadline);};
    const auto command=[&](u32 method,u32 value){b.write_memory(0xfe820000+method,value,4);if(b.apu.fe_deadline)b.service_front_end(b.apu.fe_deadline);};
    constexpr u32 record=0x20000+64*128;
    pci(0x10,0xfe800000);pci(4,6);
    b.write_memory(0xfe80202c,0x20000,4);b.write_memory(0xfe802030,0x30000,4);b.write_memory(0xfe801100,0x100f,4);
    for(auto &list:b.apu.front_end.voices.lists)list.top=0xffff;
    for(u32 n=0;n<128;n+=4)b.write_memory(record+n,0,4);
    b.write_memory(record+4,0x52000000,4);b.write_memory(record+0x20,4094,4);b.write_memory(record+0x5c,31,4);
    b.write_memory(record+0x60,0xffff000f,4);b.write_memory(record+0x64,0xffffffff,4);b.write_memory(record+0x68,0xffffffff,4);
    b.write_memory(0x30000,0x40000,4);b.write_memory(0x30008,0x60000,4);
    b.write_memory(0x40ffe,1,2);for(u32 n=1;n<32;++n)b.write_memory(0x60000+(n-1)*2,n+1,2);
    command(0x120,0x1ffff);command(0x124,64);
    check(!b.stopped.valid && b.process_voice_frame(),"2D voice frame reads discontiguous sample SGE pages");
    // The voice's first frame fades in from silence (sample n at n/32), as a console's.
    bool correct=true;for(u32 n=0;n<32;++n)correct&=b.apu.voice_output[n]==8*n*(n+1);
    check(correct,"a new voice fades in across its first frame");
    correct=b.process_voice_frame();for(u32 n=0;n<32;++n)correct&=b.apu.voice_output[n]==(n+1)*256;
    check(correct && b.apu.front_end.voices.rendered_frames==2 && b.read_memory(record+0x58,4)==0xff000000,"board publishes actual PCM samples and context cursor");
    check(!(b.apu.interrupt_status&0x0c),"ordinary voice frames do not fabricate unidentified APU interrupt sources");
    // The GP's MIXBUF takes a frame at the next frame's start (publish_voice_frame): the GP mixes a
    // frame behind the voices, as a console's.
    check(b.apu.mix()[0]==0 && b.apu.mix()[1]==0,"the voices' frame waits for the next frame's start");
    b.publish_voice_frame();
    check(b.apu.mix()[1]==2*256 && !b.apu.voice_output_ready,"the next frame's start puts it in MIXBUF");
    u32 value=0;
    check(b.read_memory(0xfe835000,4)==256 && b.apu.gp.read_data(false,0x1400,value) && value==256 && b.apu.gp.dma_word(0x1400,value,false) && value==256,"voice output shares host, DSP and DMA MIXBUF backing");
    check(b.apu.gp.write_data(false,0x17ff,0xffabcdef) && b.read_memory(0xfe835ffc,4)==0xabcdef,"DSP MIXBUF write visible through host endpoint");
    command(0x2f8,9);command(0x140,0x40040);
    check(!b.stopped.valid && b.read_memory(record+0x54,4)==0x240000 && b.apu.front_end.voices.selected==9,"pause targets parameter handle and preserves active state and selection");
    check(b.process_voice_frame() && b.apu.front_end.voices.rendered_frames==2 && b.apu.voice_output[0]==0,"paused voice does not fetch or advance PCM");
    command(0x140,64);check(b.process_voice_frame() && b.apu.front_end.voices.rendered_frames==3 && b.apu.voice_output[0]==256,"unpause resumes the same PCM context");
    // Both routes to the same bin add before saturation at frame publication.
    b.write_memory(record+0x60,0x000f000f,4);b.write_memory(0x40ffe,0x7fff,2);
    check(b.process_voice_frame() && b.process_voice_frame() && b.apu.voice_output[0]==0x7fffff,"voice frame saturates additive bin output to signed 24-bit");
    // Stream setup: SET_CURRENT_SSL picks the SSL table page the segment pairs fill (VPSSLADDR, eight
    // bytes a page); SSL_A and SSL_B go to the current voice's CUR_PSL_START and PAR_NEXT.
    b.write_memory(0xfe802034,0x38000,4);
    command(0x190,0x880);command(0x600,0x7d9308);command(0x604,0x0085033e);command(0x608,0x7fa000);command(0x60c,0x00850400);
    check(!b.stopped.valid && b.read_memory(0x38000+0x880*8,4)==0x7d9308 && b.read_memory(0x38000+0x880*8+4,4)==0x0085033e &&
          b.read_memory(0x38000+0x881*8,4)==0x7fa000 && b.read_memory(0x38000+0x881*8+4,4)==0x00850400,
          "SSL segment pairs fill the SSL table from the current page");
    command(0x2f8,64);command(0x320,0x0008800d);command(0x35c,0x0008900f);
    check(!b.stopped.valid && (b.read_memory(record+0x20,4)&0xffffff)==0x08800d && (b.read_memory(record+0x5c,4)&0xffffff)==0x08900f,
          "a stream voice's SSL A and B land in CUR_PSL_START and PAR_NEXT");
    // SET_CURRENT_HRTF_ENTRY picks the HRTF target entry (VPHTADDR, sixty-four bytes each) that the
    // sixteen SET_HRIR / SET_HRIR_X words fill in method order.
    b.write_memory(0xfe802038,0x50000,4);
    command(0x160,3);command(0x400,0x04030201);command(0x438,0x0807f9fa);command(0x43c,0x0100fffe);
    check(!b.stopped.valid && b.apu.front_end.hrtf_entry==3 && b.read_memory(0x50000+3*64,4)==0x04030201 &&
          b.read_memory(0x50000+3*64+0x38,4)==0x0807f9fa && b.read_memory(0x50000+3*64+0x3c,4)==0x0100fffe,
          "HRIR words fill the current entry of the HRTF target table");
    check(!XBOX::APU::FE::core{}.enqueue(0x160,0x10000),"an HRTF entry handle is sixteen bits");
    command(0x190,0x881);
    check(b.stopped.valid,"an SSL page that is not a multiple of 64 (BASE_PAGE, bits 21:6) is not accepted");
    b.reset();
    // The voices play in list order: a multipass voice hears its bin as the voices before it left
    // it. Doom 3 shares bin 31 among its submixes, each source voice followed by the multipass voice
    // that takes it on to its own bins and empties bin 31 (CLEAR_MIX).
    pci(0x10,0xfe800000);pci(4,6);
    b.write_memory(0xfe80202c,0x20000,4);b.write_memory(0xfe802030,0x30000,4);b.write_memory(0xfe801100,0x100f,4);
    for(auto &list:b.apu.front_end.voices.lists)list.top=0xffff;
    b.write_memory(0x30000,0x40000,4);b.write_memory(0x30008,0x60000,4);
    b.write_memory(0x40ffe,1,2);for(u32 n=1;n<32;++n)b.write_memory(0x60000+(n-1)*2,n+1,2);
    const auto voice=[&](u32 handle,u32 fmt,u32 bin) {
        const u32 at=0x20000+handle*128;
        for(u32 n=0;n<128;n+=4)b.write_memory(at+n,0,4);
        b.write_memory(at,bin,4);b.write_memory(at+4,fmt,4);
        b.write_memory(at+0x60,0xffff000f,4);b.write_memory(at+0x64,0xffffffff,4);b.write_memory(at+0x68,0xffffffff,4);
        if(!(fmt&(1u<<21))){b.write_memory(at+0x20,4094,4);b.write_memory(at+0x5c,31,4);}
    };
    constexpr u32 submix=(1u<<26)|(1u<<21)|(31u<<16);
    voice(64,0x52000000,31);voice(65,submix,5);voice(66,0x52000000,31);voice(67,submix,6);
    for(u32 handle:{67u,66u,65u,64u}){command(0x120,0x3ffff);command(0x124,handle);}
    check(!b.stopped.valid && b.process_voice_frame() && b.process_voice_frame(),"source and multipass voices interleaved in one list render");
    bool own=true;
    for(u32 n=0;n<32;++n)own&=b.apu.voice_output[5*32+n]==(n+1)*256 && b.apu.voice_output[6*32+n]==(n+1)*256 && b.apu.voice_output[31*32+n]==0;
    check(own,"each multipass voice sharing a bin takes only the voice before it");
    b.reset();
}
