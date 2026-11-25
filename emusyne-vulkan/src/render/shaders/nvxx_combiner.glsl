void COMBINER(COMBINER_PARAMETERS){
    COMBINER_DECLARE
    FRAG_CONST uint flags=control>>8;
    vec4 sum=((flags&0x40u)!=0u?vec4(1)-reg_v1:reg_v1)+((flags&0x20u)!=0u?vec4(1)-reg_r0:reg_r0);
    reg_sum=(flags&0x80u)!=0u?clamp(sum,0.0,1.0):sum;
    reg_c0=unpack_argb(sw(32u+((flags&0x10u)!=0u?stage:0u)));
    reg_c1=unpack_argb(sw(40u+((flags&0x100u)!=0u?stage:0u)));
    reg_ef=vec4(0);
    vec4 ca,cb,cc,cd,x;
    LOAD_REG(ca,(ci>>24)&15u) ca=colour_input(ca,ci>>24);
    LOAD_REG(cb,(ci>>16)&15u) cb=colour_input(cb,(ci>>16)&255u);
    LOAD_REG(cc,(ci>>8)&15u) cc=colour_input(cc,(ci>>8)&255u);
    LOAD_REG(cd,ci&15u) cd=colour_input(cd,ci&255u);
    float aa,ab,ac,ad;
    LOAD_REG(x,(ai>>24)&15u) aa=alpha_input(x,ai>>24);
    LOAD_REG(x,(ai>>16)&15u) ab=alpha_input(x,(ai>>16)&255u);
    LOAD_REG(x,(ai>>8)&15u) ac=alpha_input(x,(ai>>8)&255u);
    LOAD_REG(x,ai&15u) ad=alpha_input(x,ai&255u);
    FRAG_CONST uint cof=co>>12,aof=ao>>12;
    vec4 abraw=(cof&2u)!=0u?vec4(dot(ca.xyz,cb.xyz)):ca*cb,cdraw=(cof&1u)!=0u?vec4(dot(cc.xyz,cd.xyz)):cc*cd;
    bool mux_cd=(flags&1u)!=0u?reg_r0.a>=.5:(uint(reg_r0.a*255.0)&1u)!=0u;
    vec2 cm=output_mapping((co>>15)&7u),am=output_mapping((ao>>15)&7u);
    vec4 abo=clamp(abraw*cm.x+cm.y,-1.0,1.0),cdo=clamp(cdraw*cm.x+cm.y,-1.0,1.0);
    vec3 sumo=clamp(((cof&4u)!=0u?(mux_cd?cdraw:abraw):abraw+cdraw).rgb*cm.x+cm.y,-1.0,1.0);
    float aar=aa*ab,adr=ac*ad;
    float aab=clamp(aar*am.x+am.y,-1.0,1.0),aad=clamp(adr*am.x+am.y,-1.0,1.0);
    float asum=clamp(((aof&4u)!=0u?(mux_cd?adr:aar):aar+adr)*am.x+am.y,-1.0,1.0);
    // Written after every input has been read, in the order AB, CD, then the sum; the AB and CD colours
    // may write their blue into the register's alpha as well.
    FRAG_CONST uint dab=(co>>4)&15u,dcd=co&15u,dsum=(co>>8)&15u,aab_to=(ao>>4)&15u,aad_to=ao&15u,asum_to=(ao>>8)&15u;
    WRITE_RGB(dab,abo.rgb) if((cof&0x80u)!=0u){WRITE_ALPHA(dab,abo.b)}
    WRITE_RGB(dcd,cdo.rgb) if((cof&0x40u)!=0u){WRITE_ALPHA(dcd,cdo.b)}
    WRITE_RGB(dsum,sumo)
    WRITE_ALPHA(aab_to,aab)
    WRITE_ALPHA(aad_to,aad)
    WRITE_ALPHA(asum_to,asum)
}
