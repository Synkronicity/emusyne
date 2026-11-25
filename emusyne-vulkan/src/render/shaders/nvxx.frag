#version 450
#extension GL_EXT_multiview : enable
#ifdef NVXX_POLY_SMOOTH
#extension GL_EXT_fragment_shader_barycentric : require
#endif

// The values divided by w with 1/w, across the screen (nvxx.vert), each divided back where it is
// read: perspective-correct, as the card makes them.
layout(location=0) noperspective in vec4 q_diffuse;
layout(location=1) noperspective in vec4 q_specular;
layout(location=2) noperspective in vec4 q_fog;
layout(location=3) noperspective in vec4 q_tex0;
layout(location=4) noperspective in vec4 q_tex1;
layout(location=5) noperspective in vec4 q_tex2;
layout(location=6) noperspective in vec4 q_tex3;
layout(location=7) noperspective in float v_q;
float v_w;
#define v_diffuse (q_diffuse*v_w)
#define v_specular (q_specular*v_w)
#define v_fog (q_fog*v_w)
#define v_tex0 (q_tex0*v_w)
#define v_tex1 (q_tex1*v_w)
#define v_tex2 (q_tex2*v_w)
#define v_tex3 (q_tex3*v_w)
layout(location=8) flat in vec4 v_diffuse_flat;
layout(location=9) flat in vec4 v_specular_flat;
layout(location=10) noperspective in float v_line;
#ifdef NVXX_TARGET_BLEND
layout(location=0,index=0) out vec4 out_color;
layout(location=0,index=1) out vec4 out_factor;
#else
layout(location=0) out vec4 out_color;
#endif
#ifdef NVXX_READS_TARGET
// Dynamic rendering local read: Metal's framebuffer fetch.
layout(input_attachment_index=0,set=2,binding=0) uniform subpassInput target_pixel;
vec4 target_texel;
#endif

layout(set=0,binding=0) uniform sampler2DArray image0;
layout(set=0,binding=1) uniform sampler2DArray image1;
layout(set=0,binding=2) uniform sampler2DArray image2;
layout(set=0,binding=3) uniform sampler2DArray image3;
layout(set=0,binding=5) uniform sampler3D volume0;
layout(set=0,binding=6) uniform sampler3D volume1;
layout(set=0,binding=7) uniform sampler3D volume2;
layout(set=0,binding=8) uniform sampler3D volume3;
layout(set=0,binding=9) uniform sampler2DArray signed0;
layout(set=0,binding=10) uniform sampler2DArray signed1;
layout(set=0,binding=11) uniform sampler2DArray signed2;
layout(set=0,binding=12) uniform sampler2DArray signed3;

layout(std140,set=0,binding=4) uniform DrawStateBlock { uvec4 state_words[37]; };
uint sw(uint i){return state_words[i>>2u][i&3u];}
uvec4 tex_info(uint s){return state_words[16u+s];}
// MoltenVK's MSL passes a built-in a helper reads as a mutable argument, which its constant view
// index cannot bind to in a pipeline without multiview.
int view_index;
float eye_layer(uint s){return (tex_info(s).z&32u)!=0u?float(view_index):0.0;}
#if defined(NVXX_TARGET_BLEND)||defined(NVXX_READS_TARGET)
layout(std430,set=0,binding=13) buffer FarReads { uint far_reads[]; };
#endif
layout(push_constant) uniform Push {
    vec2 surface_size;
    uint state_index;
    uint depth_format;
    uint vertex_base, element_base;
    float depth_bias, clip_min, clip_max, depth_factor;
    uint flags;
    float point_size, line_width;
    uint target_key;
} pc;

vec4 ptex(uint s) {
    if(s==0u)return v_tex0;if(s==1u)return v_tex1;
    if(s==2u)return v_tex2;
    // A point sprite's coordinate 3 runs across the point.
    return (pc.flags&8u)!=0u?vec4(gl_PointCoord,1.0,1.0):v_tex3;
}
uint signed_channels(uint s){return (tex_info(s).z>>8)&15u;}
vec4 unpack_argb(uint c);
vec4 add_border(uint s,vec4 c,vec3 uvw,float lod){
    uint axes=sw(140u+(4u+s));
    uvec4 ti=tex_info(s);
    vec3 size=max(vec3(max(ti.x,1u),max(ti.y,1u),float(1u<<((ti.z>>16)&15u)))*exp2(-floor(lod+0.5)),vec3(1.0));
    vec3 x=uvw*size;
    vec3 inside=(axes&4u)!=0u?clamp(min(x+0.5,size)-max(x-0.5,vec3(0.0)),0.0,1.0)
                             :vec3(greaterThanEqual(x,vec3(0.0)))*vec3(lessThan(x,size));
    float w=((axes&1u)!=0u?inside.x:1.0)*((axes&2u)!=0u?inside.y:1.0)*((axes&8u)!=0u?inside.z:1.0);
    return c+unpack_argb(sw(140u+(s)))*(1.0-w);
}
bvec4 channel_mask(uint m){return bvec4((m&1u)!=0u,(m&2u)!=0u,(m&4u)!=0u,(m&8u)!=0u);}
// FILTER's LOD bias on a device whose samplers have none (get_sampler), in 1/256 level, two stages a word.
bool biased();
float lod_bias(uint s){return float(bitfieldExtract(int(sw(112u+(18u+(s>>1u)))),int((s&1u)*16u),16))/256.0;}
vec4 fetch_tex(uint s,vec3 uv) {
    vec4 c;
    uv.z+=eye_layer(s);
    if(biased()){
        float b=lod_bias(s);
        if(s==0u)c=texture(image0,uv,b);else if(s==1u)c=texture(image1,uv,b);
        else if(s==2u)c=texture(image2,uv,b);else c=texture(image3,uv,b);
    }
    else if(s==0u)c=texture(image0,uv);else if(s==1u)c=texture(image1,uv);
    else if(s==2u)c=texture(image2,uv);else c=texture(image3,uv);
    uint m=signed_channels(s);
    if(m!=0u){
        vec4 sc;
        if(biased()){
            float b=lod_bias(s);
            if(s==0u)sc=texture(signed0,uv,b);else if(s==1u)sc=texture(signed1,uv,b);
            else if(s==2u)sc=texture(signed2,uv,b);else sc=texture(signed3,uv,b);
        }
        else if(s==0u)sc=texture(signed0,uv);else if(s==1u)sc=texture(signed1,uv);
        else if(s==2u)sc=texture(signed2,uv);else sc=texture(signed3,uv);
        c=mix(c,sc,channel_mask(m));
    }
    if(sw(140u+(4u+s))!=0u){
        float lod;
        if(s==0u)lod=textureQueryLod(image0,uv.xy).x;else if(s==1u)lod=textureQueryLod(image1,uv.xy).x;
        else if(s==2u)lod=textureQueryLod(image2,uv.xy).x;else lod=textureQueryLod(image3,uv.xy).x;
        c=add_border(s,c,vec3(uv.xy,0.5),biased()?max(lod+lod_bias(s),0.0):lod);
    }
    return c;
}
vec4 fetch_volume(uint s,vec3 c) {
    vec4 v;
    if(biased()){
        float b=lod_bias(s);
        if(s==0u)v=texture(volume0,c,b);else if(s==1u)v=texture(volume1,c,b);
        else if(s==2u)v=texture(volume2,c,b);else v=texture(volume3,c,b);
    }
    else if(s==0u)v=texture(volume0,c);else if(s==1u)v=texture(volume1,c);
    else if(s==2u)v=texture(volume2,c);else v=texture(volume3,c);
    if(sw(140u+(4u+s))!=0u){
        float lod;
        if(s==0u)lod=textureQueryLod(volume0,c).x;else if(s==1u)lod=textureQueryLod(volume1,c).x;
        else if(s==2u)lod=textureQueryLod(volume2,c).x;else lod=textureQueryLod(volume3,c).x;
        v=add_border(s,v,c,biased()?max(lod+lod_bias(s),0.0):lod);
    }
    return v;
}
vec3 cube_coord(vec3 p) {
    vec3 a=abs(p);float sc,tc,ma;uint face;
    if(a.x>=a.y&&a.x>=a.z){ma=a.x;if(p.x>=0.0){face=0u;sc=-p.z;tc=-p.y;}else{face=1u;sc=p.z;tc=-p.y;}}
    else if(a.y>=a.x&&a.y>=a.z){ma=a.y;if(p.y>=0.0){face=2u;sc=p.x;tc=p.z;}else{face=3u;sc=p.x;tc=-p.z;}}
    else {ma=a.z;if(p.z>=0.0){face=4u;sc=p.x;tc=-p.y;}else{face=5u;sc=-p.x;tc=-p.y;}}
    if(ma<1e-30)return vec3(.5,.5,float(face));
    return vec3((vec2(sc,tc)/ma+1.0)*.5,float(face));
}
vec4 sample_stage(uint s,vec2 uv,float layer) { return fetch_tex(s,vec3(uv,layer)); }
vec4 fetch_tex_grad(uint s,vec3 uv,vec2 dx,vec2 dy) {
    vec4 c;
    uv.z+=eye_layer(s);
    if(biased()){float b=exp2(lod_bias(s));dx*=b;dy*=b;}
    if(s==0u)c=textureGrad(image0,uv,dx,dy);else if(s==1u)c=textureGrad(image1,uv,dx,dy);
    else if(s==2u)c=textureGrad(image2,uv,dx,dy);else c=textureGrad(image3,uv,dx,dy);
    uint m=signed_channels(s);
    if(m!=0u){
        vec4 sc;
        if(s==0u)sc=textureGrad(signed0,uv,dx,dy);else if(s==1u)sc=textureGrad(signed1,uv,dx,dy);
        else if(s==2u)sc=textureGrad(signed2,uv,dx,dy);else sc=textureGrad(signed3,uv,dx,dy);
        c=mix(c,sc,channel_mask(m));
    }
    return c;
}
vec4 fetch_cube(uint s,vec3 p) {
    vec3 a=abs(p),axis_s,axis_t,axis_m;
    if(a.x>=a.y&&a.x>=a.z){
        axis_m=vec3(p.x>=0.0?1.0:-1.0,0,0);axis_s=vec3(0,0,p.x>=0.0?-1.0:1.0);axis_t=vec3(0,-1,0);
    } else if(a.y>=a.x&&a.y>=a.z){
        axis_m=vec3(0,p.y>=0.0?1.0:-1.0,0);axis_s=vec3(1,0,0);axis_t=vec3(0,0,p.y>=0.0?1.0:-1.0);
    } else {
        axis_m=vec3(0,0,p.z>=0.0?1.0:-1.0);axis_s=vec3(p.z>=0.0?1.0:-1.0,0,0);axis_t=vec3(0,-1,0);
    }
    vec3 c=cube_coord(p);
    float ma=dot(axis_m,p);
    if(ma<1e-30)return fetch_tex(s,c);
    vec2 st=vec2(dot(axis_s,p),dot(axis_t,p));
    vec3 px=dFdx(p),py=dFdy(p);
    vec2 dx=0.5*(vec2(dot(axis_s,px),dot(axis_t,px))*ma-st*dot(axis_m,px))/(ma*ma);
    vec2 dy=0.5*(vec2(dot(axis_s,py),dot(axis_t,py))*ma-st*dot(axis_m,py))/(ma*ma);
    return fetch_tex_grad(s,c,dx,dy);
}
float sign3(float x){x*=255.0;return x>=128.0?(x-256.0)/127.0:x/127.0;}
// A dot-product stage's input texel, expanded per SET_DOT_RGBMAPPING: 0 as is, 1 Direct3D's
// (x-128)/127, 2 OpenGL's signed bytes as (2x+1)/255, 3 NVIDIA's signed bytes as x/127. The HILO
// mappings (4-7) read the texel's word as two 16-bit values, HI its upper half, alpha and red, and
// LO its lower, green and blue: 4 as unsigned fractions with a third component of 1; 5-7 as signed
// ones, Direct3D's, OpenGL's and NVIDIA's as 1-3 for bytes, on the unit hemisphere, the third
// sqrt(1 - HI^2 - LO^2).
float sign1(float x){x*=255.0;return (x-128.0)/127.0;}
float sign2(float x){x*=255.0;return x>=128.0?(x-255.5)/127.5:(x+0.5)/127.5;}
vec3 dot_input(vec4 c,uint mapping){
    if(mapping==1u)return vec3(sign1(c.r),sign1(c.g),sign1(c.b));
    if(mapping==2u)return vec3(sign2(c.r),sign2(c.g),sign2(c.b));
    if(mapping==3u)return vec3(sign3(c.r),sign3(c.g),sign3(c.b));
    if(mapping>=4u&&mapping<=7u){
        uvec4 b=uvec4(round(clamp(c,0.0,1.0)*255.0));
        vec2 hl=vec2(float(b.a<<8|b.r),float(b.g<<8|b.b));
        if(mapping==4u)return vec3(hl/65535.0,1.0);
        if(mapping==5u)hl=(hl-32768.0)/32767.0;
        else if(mapping==6u)hl=vec2(hl.x>=32768.0?(hl.x-65535.5)/32767.5:(hl.x+0.5)/32767.5,
                                    hl.y>=32768.0?(hl.y-65535.5)/32767.5:(hl.y+0.5)/32767.5);
        else hl=vec2(hl.x>=32768.0?hl.x-65536.0:hl.x,hl.y>=32768.0?hl.y-65536.0:hl.y)/32767.0;
        hl=clamp(hl,-1.0,1.0);
        return vec3(hl,sqrt(max(0.0,1.0-dot(hl,hl))));
    }
    return c.rgb;
}

vec4 unpack_argb(uint c){return vec4(float((c>>16)&255u),float((c>>8)&255u),float(c&255u),float((c>>24)&255u))/255.0;}
layout(constant_id=0) const uint SPECIALIZED=0u;
layout(constant_id=1) const uint SPEC_CONTROL=0u;layout(constant_id=2) const uint SPEC_FINAL0=0u;
layout(constant_id=3) const uint SPEC_FINAL1=0u;
layout(constant_id=4) const uint SPEC_CI0=0u;layout(constant_id=5) const uint SPEC_CI1=0u;
layout(constant_id=6) const uint SPEC_CI2=0u;layout(constant_id=7) const uint SPEC_CI3=0u;
layout(constant_id=8) const uint SPEC_CI4=0u;layout(constant_id=9) const uint SPEC_CI5=0u;
layout(constant_id=10) const uint SPEC_CI6=0u;layout(constant_id=11) const uint SPEC_CI7=0u;
layout(constant_id=12) const uint SPEC_CO0=0u;layout(constant_id=13) const uint SPEC_CO1=0u;
layout(constant_id=14) const uint SPEC_CO2=0u;layout(constant_id=15) const uint SPEC_CO3=0u;
layout(constant_id=16) const uint SPEC_CO4=0u;layout(constant_id=17) const uint SPEC_CO5=0u;
layout(constant_id=18) const uint SPEC_CO6=0u;layout(constant_id=19) const uint SPEC_CO7=0u;
layout(constant_id=20) const uint SPEC_AI0=0u;layout(constant_id=21) const uint SPEC_AI1=0u;
layout(constant_id=22) const uint SPEC_AI2=0u;layout(constant_id=23) const uint SPEC_AI3=0u;
layout(constant_id=24) const uint SPEC_AI4=0u;layout(constant_id=25) const uint SPEC_AI5=0u;
layout(constant_id=26) const uint SPEC_AI6=0u;layout(constant_id=27) const uint SPEC_AI7=0u;
layout(constant_id=28) const uint SPEC_AO0=0u;layout(constant_id=29) const uint SPEC_AO1=0u;
layout(constant_id=30) const uint SPEC_AO2=0u;layout(constant_id=31) const uint SPEC_AO3=0u;
layout(constant_id=32) const uint SPEC_AO4=0u;layout(constant_id=33) const uint SPEC_AO5=0u;
layout(constant_id=34) const uint SPEC_AO6=0u;layout(constant_id=35) const uint SPEC_AO7=0u;
// The registers as Kelvin numbers them 0-15: zero, the two constants, fog, the two vertex colours,
// two unused, the four texels, spare 0 and 1, then the spare-plus-secondary sum and the E*F product.
vec4 reg_c0,reg_c1,reg_v0,reg_v1,reg_t0,reg_t1,reg_t2,reg_t3,reg_r0,reg_r1,reg_sum,reg_ef;
vec4 reg(uint i){
    switch(i){
        case 1u:return reg_c0;case 2u:return reg_c1;case 3u:return v_fog;case 4u:return reg_v0;case 5u:return reg_v1;
        case 8u:return reg_t0;case 9u:return reg_t1;case 10u:return reg_t2;case 11u:return reg_t3;
        case 12u:return reg_r0;case 13u:return reg_r1;case 14u:return reg_sum;case 15u:return reg_ef;
        default:return vec4(0);
    }
}
void reg_write_rgb(uint d,vec3 q){
    switch(d){
        case 4u:reg_v0.rgb=q;break;case 5u:reg_v1.rgb=q;break;case 8u:reg_t0.rgb=q;break;case 9u:reg_t1.rgb=q;break;
        case 10u:reg_t2.rgb=q;break;case 11u:reg_t3.rgb=q;break;case 12u:reg_r0.rgb=q;break;case 13u:reg_r1.rgb=q;break;
    }
}
void reg_write_alpha(uint d,float q){
    switch(d){
        case 4u:reg_v0.a=q;break;case 5u:reg_v1.a=q;break;case 8u:reg_t0.a=q;break;case 9u:reg_t1.a=q;break;
        case 10u:reg_t2.a=q;break;case 11u:reg_t3.a=q;break;case 12u:reg_r0.a=q;break;case 13u:reg_r1.a=q;break;
    }
}
layout(constant_id=36) const uint SPEC_STAGE_PROGRAM=0u;layout(constant_id=37) const uint SPEC_STAGE_INPUT=0u;
layout(constant_id=38) const uint SPEC_DOT_MAPPING=0u;layout(constant_id=39) const uint SPEC_SHADOW_FUNC=0u;
layout(constant_id=40) const uint SPEC_CLIP_PLANES=0u;layout(constant_id=41) const uint SPEC_KEY_MODES=0u;
layout(constant_id=42) const uint SPEC_ALPHA_TEST=0u;layout(constant_id=43) const uint SPEC_WINDOW_MODE=0u;
uint stage_program(){return SPECIALIZED!=0u?SPEC_STAGE_PROGRAM:sw(48u+(5));}
uint stage_inputs(){return SPECIALIZED!=0u?SPEC_STAGE_INPUT:sw(48u+(6));}
uint dot_mappings(){return SPECIALIZED!=0u?SPEC_DOT_MAPPING:sw(80u+(0));}
uint shadow_function(){return SPECIALIZED!=0u?SPEC_SHADOW_FUNC:sw(48u+(7))&7u;}
uint clip_plane_modes(){return SPECIALIZED!=0u?SPEC_CLIP_PLANES:sw(80u+(4));}
// Adreno's compiler, folding the color keys' modes, fails some pipelines and builds others wrong.
uint key_modes(){return SPECIALIZED==1u?SPEC_KEY_MODES:sw(112u+(17));}
// ALPHA_TEST_ENABLE and ALPHA_FUNC
uint alpha_test(){
    return SPECIALIZED!=0u?SPEC_ALPHA_TEST&0x1ffu
                          :sw(48u+(8))!=0u?0x100u|(sw(48u+(9))&7u):0u;
}
// Constants of every pipeline.
bool biased(){return (SPEC_ALPHA_TEST&0x200u)!=0u;}
bool signed_blend(){return (SPEC_ALPHA_TEST&0x400u)!=0u;}
uint window_mode(){return SPECIALIZED!=0u?SPEC_WINDOW_MODE:sw(112u+(0));}
float shader_float(uint i){return uintBitsToFloat(sw(80u+(i)));}
// Each stage's input stage: stage 1 reads stage 0, stages 2 and 3 the stage
// SHADER_OTHER_STAGE_INPUT names.
vec4 t[4];
float dots[4];
vec4 texel(uint i){return i==0u?t[0]:i==1u?t[1]:i==2u?t[2]:t[3];}
void set_texel(uint i,vec4 v){if(i==0u)t[0]=v;else if(i==1u)t[1]=v;else if(i==2u)t[2]=v;else t[3]=v;}
void texture_stage(uint st){
    vec4 p=ptex(st);uint mode=(stage_program()>>(st*5u))&31u;
    uvec4 ti=tex_info(st);bool linear=(ti.z&1u)!=0u;bool cube=(ti.z&2u)!=0u;
    bool volume=(ti.z&16u)!=0u;
    vec2 size=vec2(max(ti.x,1u),max(ti.y,1u));
    vec2 uv=p.xy/(abs(p.w)>1e-30?p.w:1.0);
    if(linear)uv/=size;
    uint in_stage=st<2u?0u:((stage_inputs()>>(16u+(st-2u)*4u))&15u);
    vec4 in_texel=(st>0u&&in_stage<st)?texel(in_stage):vec4(0);
    vec3 dot_in=st>0u?dot_input(in_texel,(dot_mappings()>>((st-1u)*4u))&15u):vec3(0);
    if(mode==0u)t[st]=vec4(0,0,0,1);
    else if((ti.z&4u)!=0u&&(mode==1u||mode==2u)) {
        // A shadow map's depth and R/Q compare in the format's units: 24 or 16 bits.
        float depth_max=(ti.z&8u)!=0u?16777215.0:65535.0;
        float sampled=fetch_tex(st,vec3(uv,0.0)).r*depth_max;
        float reference=mode==2u?clamp(p.z/(abs(p.w)>1e-30?p.w:1.0),0.0,depth_max):0.0;
        uint fn=shadow_function();
        bool pass=fn==0u?false:fn==1u?sampled<reference:fn==2u?sampled==reference:
                  fn==3u?sampled<=reference:fn==4u?sampled>reference:
                  fn==5u?sampled!=reference:fn==6u?sampled>=reference:true;
        t[st]=vec4(pass?1.0:0.0);
    }
    // A volume read as PROJECT2D or PROJECT3D: (s, t, r) / q.
    else if(volume&&(mode==1u||mode==2u))t[st]=fetch_volume(st,p.xyz/(abs(p.w)>1e-30?p.w:1.0));
    else if(mode==3u&&cube)t[st]=fetch_cube(st,p.xyz);
    else if(mode==3u){
        vec3 cc=cube_coord(p.xyz);t[st]=sample_stage(st,cc.xy,0.0);
    } else if(mode==4u)t[st]=clamp(p,0.0,1.0); // PASS_THROUGH
    else if(mode==5u){
        // CLIP_PLANE: each coordinate culls the fragment when negative (mode bit clear) or when not
        // (set); the stage's own result is zero.
        uint planes=(clip_plane_modes()>>(st*4u))&15u;
        for(uint c=0u;c<4u;++c){bool culls=((planes>>c)&1u)!=0u?p[c]>=0.0:p[c]<0.0;if(culls)discard;}
        t[st]=vec4(0);
    } else if(mode==6u||mode==7u){
        // BUMPENVMAP: the input texel's (du,dv) through the stage's bump matrix offsets (s,t); the
        // LUMINANCE form then scales the colour by its luminance times SCALE plus OFFSET.
        uint b=8u+st*6u;
        mat2 bump=mat2(shader_float(b),shader_float(b+1u),shader_float(b+2u),shader_float(b+3u));
        // (du, dv) from the input's blue and green: as signed bytes, unless its filter already read
        // them signed. A volume is offset in s and t, at its r.
        uint in_signed=signed_channels(in_stage);
        float du=(in_signed&4u)!=0u?in_texel.b:sign3(in_texel.b),dv=(in_signed&2u)!=0u?in_texel.g:sign3(in_texel.g);
        vec2 buv=p.xy+bump*vec2(du,dv);
        if(linear)buv/=size;
        t[st]=volume?fetch_volume(st,vec3(buv,p.z)):sample_stage(st,buv,0.0);
        if(mode==7u)t[st].rgb*=in_texel.r*shader_float(b+4u)+shader_float(b+5u);
    } else if(mode==8u)t[st]=vec4(0); // BRDF
    else if(mode==9u&&st>0u){
        // DOT_ST: the previous stage's dot product and this stage's address a 2D texture.
        dots[st]=dot(p.xyz,dot_in);vec2 c=vec2(dots[st-1u],dots[st]);if(linear)c/=size;
        t[st]=sample_stage(st,c,0.0);
    } else if(mode==10u){dots[st]=dot(p.xyz,dot_in);t[st]=vec4(0);} // DOT_ZW: the depth
    else if(mode==11u&&st==2u){
        // DOT_RFLCT_DIFF: stage 3's dot product is taken here as well, for the diffuse normal
        // (dot1, dot2, dot3) into a cube map.
        dots[2]=dot(p.xyz,dot_in);
        uint in3=(stage_inputs()>>20u)&15u;
        float dot3=dot(v_tex3.xyz,in3<2u?dot_input(texel(in3),(dot_mappings()>>8u)&15u):vec3(0));
        vec3 n=vec3(dots[1],dots[2],dot3);
        t[st]=cube?fetch_cube(st,n):sample_stage(st,cube_coord(n).xy,0.0);
    } else if((mode==12u||mode==18u)&&st==3u){
        // DOT_RFLCT_SPEC: the normal (dot1, dot2, dot3) reflects the eye vector, taken from the q
        // coordinates of stages 1-3 or, for the CONST form, SET_EYE_VECTOR; the reflection
        // addresses a cube map.
        dots[3]=dot(p.xyz,dot_in);
        vec3 n=vec3(dots[1],dots[2],dots[3]);
        vec3 e=mode==12u?vec3(v_tex1.w,v_tex2.w,v_tex3.w):vec3(shader_float(1u),shader_float(2u),shader_float(3u));
        float nn=dot(n,n);
        vec3 r=nn>1e-30?2.0*n*dot(n,e)/nn-e:-e;
        t[st]=cube?fetch_cube(st,r):sample_stage(st,cube_coord(r).xy,0.0);
    } else if((mode==13u||mode==14u)&&st==3u){
        // DOT_STR_3D / DOT_STR_CUBE: (dot1, dot2, dot3) addresses the texture (a volume, or a 2D
        // texture's first two).
        dots[3]=dot(p.xyz,dot_in);
        vec3 c=vec3(dots[1],dots[2],dots[3]);
        if(mode==14u)t[st]=cube?fetch_cube(st,c):sample_stage(st,cube_coord(c).xy,0.0);
        else if(volume)t[st]=fetch_volume(st,c);
        else {vec2 c2=c.xy;if(linear)c2/=size;t[st]=sample_stage(st,c2,0.0);}
    } else if((mode==15u||mode==16u)&&st>0u){
        // DEPENDENT_AR / DEPENDENT_GB: the input texel's alpha-red or green-blue as coordinates.
        vec2 c=mode==15u?in_texel.ar:in_texel.gb;
        t[st]=sample_stage(st,c,0.0);
    } else if(mode==17u){dots[st]=dot(p.xyz,dot_in);t[st]=vec4(0);} // DOT_PRODUCT
    else t[st]=sample_stage(st,uv,0.0);
#ifdef NVXX_READS_TARGET
    if((pc.flags&8192u)!=0u&&st==((pc.flags>>11)&3u)){
        vec2 off=(uv-gl_FragCoord.xy/pc.surface_size)*size;
        if(any(greaterThan(abs(off),vec2(0.25))))atomicOr(far_reads[pc.target_key>>5u],1u<<(pc.target_key&31u));
        t[st]=target_texel;
    }
#endif
}

vec4 signed_bytes(vec4 s){vec4 n=floor(s*255.0+0.5);return n-256.0*step(128.0,n);}

#ifdef NVXX_READS_TARGET
// SET_BLEND_FUNC_SFACTOR and _DFACTOR with GL's values; a factor for alpha takes a colour
// factor's alpha. k is SET_BLEND_COLOR.
vec4 blend_factor(uint f,vec4 s,vec4 d,vec4 k){
    switch(f){
        case 0x0000u:return vec4(0);
        case 0x0300u:return s;case 0x0301u:return vec4(1)-s;
        case 0x0302u:return s.aaaa;case 0x0303u:return vec4(1.0-s.a);
        case 0x0304u:return d.aaaa;case 0x0305u:return vec4(1.0-d.a);
        case 0x0306u:return d;case 0x0307u:return vec4(1)-d;
        case 0x0308u:{float f=min(s.a,1.0-d.a);return vec4(f,f,f,1);}
        case 0x8001u:return k;case 0x8002u:return vec4(1)-k;
        case 0x8003u:return k.aaaa;case 0x8004u:return vec4(1.0-k.a);
        default:return vec4(1);
    }
}
// SET_BLEND_EQUATION: GL's add, subtracts, min and max, and FUNC_ADD_SIGNED (F005h) and
// FUNC_REVERSE_SUBTRACT_SIGNED (F006h), which take the source's bytes as two's complement and no factors.
// SET_COLOR_MASK: blue bit 0, green 8,
// red 16, alpha 24.
vec4 blend_pixel(vec4 s,vec4 d){
    uint control=sw(48u+(12)),mask=sw(48u+(13));
    vec4 b=s;
    if((control>>31)!=0u){
        uint equation=control&0xffffu,factors=sw(48u+(11));
        vec4 k=unpack_argb(sw(48u+(14)));
        if(equation==0x8007u)b=min(s,d);
        else if(equation==0x8008u)b=max(s,d);
        else if(signed_blend()&&equation>=0xf005u)b=clamp(d+(equation==0xf005u?1.0:-1.0)*signed_bytes(s)/255.0,0.0,1.0);
        else {
            vec4 x=s*blend_factor(factors&0xffffu,s,d,k),y=d*blend_factor(factors>>16,s,d,k);
            b=clamp(equation==0x800au?x-y:equation==0x800bu?y-x:x+y,0.0,1.0);
        }
    }
    return mix(b,d,bvec4((mask&0x10000u)==0u,(mask&0x100u)==0u,(mask&1u)==0u,(mask&0x1000000u)==0u));
}
#endif

// The words choose registers through reg() and reg_write_*() (uniform branches: every fragment of a draw
// takes the same way), and mappings arithmetically, with no table (a constant array indexed at run time
// is copied into each invocation): an input's (bits 7:5, m) is clamp(x, lo, hi) * scale + bias, with
// lo 0 but for the signed mappings (6, 7), hi 1 for unsigned invert (1) alone, scale -1 for odd m and 2
// for the expansions (2, 3), and bias -scale times 1 for invert and the expansions or 1/2 for the half
// biases; an output's (bits 5:3 of its word's top half) is a scale of 2 (2, 3), 4 (4) or 1/2 (6) and a
// bias of -1/2 (1) or -1 (3).
vec4 input_mapping(uint m){
    float sign=(m&1u)!=0u?-1.0:1.0,k=m==1u||m==2u||m==3u?1.0:m==4u||m==5u?0.5:0.0;
    return vec4(m>=6u?-3.0e38:0.0,m==1u?1.0:3.0e38,sign*((m>>1)==1u?2.0:1.0),-sign*k);
}
vec2 output_mapping(uint m){
    return vec2(m==2u||m==3u?2.0:m==4u?4.0:m==6u?0.5:1.0,m==1u?-0.5:m==3u?-1.0:0.0);
}
// An input byte, bit 4: the colour portion reads the register's alpha in every channel, the alpha
// portion its alpha, or else its blue.
vec4 colour_input(uint code){
    vec4 x=reg(code&15u);
    x=(code&0x10u)!=0u?x.aaaa:x;
    vec4 m=input_mapping((code>>5)&7u);
    return clamp(x,m.x,m.y)*m.z+m.w;
}
float alpha_input(uint code){
    vec4 x=reg(code&15u);
    vec4 m=input_mapping((code>>5)&7u);
    return clamp((code&0x10u)!=0u?x.a:x.b,m.x,m.y)*m.z+m.w;
}
void combiner_stage(uint stage,uint control,uint ci,uint co,uint ai,uint ao){
    uint flags=control>>8;
    vec4 sum=((flags&0x40u)!=0u?vec4(1)-reg_v1:reg_v1)+((flags&0x20u)!=0u?vec4(1)-reg_r0:reg_r0);
    reg_sum=(flags&0x80u)!=0u?clamp(sum,0.0,1.0):sum;
    reg_c0=unpack_argb(sw(32u+((flags&0x10u)!=0u?stage:0u)));
    reg_c1=unpack_argb(sw(40u+((flags&0x100u)!=0u?stage:0u)));
    reg_ef=vec4(0);
    vec4 ca=colour_input(ci>>24),cb=colour_input((ci>>16)&255u),cc=colour_input((ci>>8)&255u),cd=colour_input(ci&255u);
    float aa=alpha_input(ai>>24),ab=alpha_input((ai>>16)&255u),ac=alpha_input((ai>>8)&255u),ad=alpha_input(ai&255u);
    uint cof=co>>12,aof=ao>>12;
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
    uint dab=(co>>4)&15u,dcd=co&15u;
    reg_write_rgb(dab,abo.rgb);if((cof&0x80u)!=0u)reg_write_alpha(dab,abo.b);
    reg_write_rgb(dcd,cdo.rgb);if((cof&0x40u)!=0u)reg_write_alpha(dcd,cdo.b);
    reg_write_rgb((co>>8)&15u,sumo);
    reg_write_alpha((ao>>4)&15u,aab);
    reg_write_alpha(ao&15u,aad);
    reg_write_alpha((ao>>8)&15u,asum);
}
vec4 combine(){
    // SET_SHADE_MODE flat: the colours of the face's provoking vertex.
    bool flat_shaded=(pc.flags&16u)!=0u;
    reg_v0=flat_shaded?v_diffuse_flat:v_diffuse;reg_v1=flat_shaded?v_specular_flat:v_specular;
    reg_t0=t[0];reg_t1=t[1];reg_t2=t[2];reg_t3=t[3];
    reg_r0=vec4(0,0,0,((stage_program()&31u)!=0u)?t[0].a:1.0);reg_r1=vec4(0);
    uint control=SPECIALIZED!=0u?SPEC_CONTROL:sw(48u),nstage=min(control&255u,8u);
    if(SPECIALIZED!=0u){
        if(nstage>0u)combiner_stage(0u,control,SPEC_CI0,SPEC_CO0,SPEC_AI0,SPEC_AO0);
        if(nstage>1u)combiner_stage(1u,control,SPEC_CI1,SPEC_CO1,SPEC_AI1,SPEC_AO1);
        if(nstage>2u)combiner_stage(2u,control,SPEC_CI2,SPEC_CO2,SPEC_AI2,SPEC_AO2);
        if(nstage>3u)combiner_stage(3u,control,SPEC_CI3,SPEC_CO3,SPEC_AI3,SPEC_AO3);
        if(nstage>4u)combiner_stage(4u,control,SPEC_CI4,SPEC_CO4,SPEC_AI4,SPEC_AO4);
        if(nstage>5u)combiner_stage(5u,control,SPEC_CI5,SPEC_CO5,SPEC_AI5,SPEC_AO5);
        if(nstage>6u)combiner_stage(6u,control,SPEC_CI6,SPEC_CO6,SPEC_AI6,SPEC_AO6);
        if(nstage>7u)combiner_stage(7u,control,SPEC_CI7,SPEC_CO7,SPEC_AI7,SPEC_AO7);
    } else {
        for(uint stage=0u;stage<nstage;++stage)
            combiner_stage(stage,control,sw(stage),sw(8u+stage),sw(16u+stage),sw(24u+stage));
    }
    vec4 color=nstage>0u?reg_r0:reg_t0;
    uint f0=SPECIALIZED!=0u?SPEC_FINAL0:sw(49u),f1=SPECIALIZED!=0u?SPEC_FINAL1:sw(50u);
    if(f0!=0u||f1!=0u){
        vec4 sum=((f1&0x40u)!=0u?vec4(1)-reg_v1:reg_v1)+((f1&0x20u)!=0u?vec4(1)-reg_r0:reg_r0);
        reg_sum=(f1&0x80u)!=0u?clamp(sum,0.0,1.0):sum;
        reg_c0=unpack_argb(sw(51u));reg_c1=unpack_argb(sw(52u));reg_ef=vec4(0);
        // E and F (bits 31:16 of the second word), whose product A-D read as register 15.
        reg_ef=colour_input(f1>>24)*colour_input((f1>>16)&255u);
        vec4 a=colour_input(f0>>24),b=colour_input((f0>>16)&255u),c=colour_input((f0>>8)&255u),d=colour_input(f0&255u);
        color.rgb=d.rgb+c.rgb*(1.0-a.rgb)+b.rgb*a.rgb;
        color.a=alpha_input((f1>>8)&255u);
    }
    return color;
}

void main(){
    view_index=gl_ViewIndex;
    v_w=1.0/v_q;
#ifdef NVXX_READS_TARGET
    target_texel=subpassLoad(target_pixel);
#endif
#ifdef NVXX_POLY_SMOOTH
    vec3 bary=gl_BaryCoordEXT,bary_dx=dFdx(bary),bary_dy=dFdy(bary);
    vec3 edge=bary/max(sqrt(bary_dx*bary_dx+bary_dy*bary_dy),vec3(1e-6));
    float coverage=clamp(min(edge.x,min(edge.y,edge.z))+0.5,0.0,1.0);
#endif
    // The depth against the clip range, SET_CLIP_MIN/MAX: culled outside it or clamped into it. A
    // w-buffer's depth, CONTROL0 Z_PERSPECTIVE: w interpolated with perspective, with the polygon
    // offset, which the rasteriser applies only to the depth it makes.
#ifdef NVXX_WRITES_DEPTH
    float depth=(pc.flags&4u)!=0u?v_w/(pc.depth_format==1u?65535.0:16777215.0)+pc.depth_bias
                                       :gl_FragCoord.z;
    depth+=pc.depth_factor*max(abs(dFdx(depth)),abs(dFdy(depth)));
    if((pc.flags&2u)!=0u)depth=clamp(depth,pc.clip_min,pc.clip_max);
    gl_FragDepth=depth;
#else
    float depth=gl_FragCoord.z;
#endif
    if((pc.flags&1u)!=0u&&(depth<pc.clip_min||depth>pc.clip_max))discard;
    // Window clipping (SET_WINDOW_CLIP_*): the pixel must lie in one of the eight rectangles (mode
    // 1) or in none of them (2).
    uint window=window_mode();
    if(window!=0u){
        uvec2 at=uvec2(gl_FragCoord.xy);bool inside=false;
        for(uint r=0u;r<8u;++r){
            uint h=sw(112u+(1u+r*2u)),v=sw(112u+(2u+r*2u));
            if(at.x>=(h&0xffffu)&&at.x<(h>>16)&&at.y>=(v&0xffffu)&&at.y<(v>>16)){inside=true;break;}
        }
        if(inside==(window==2u))discard;
    }
    t=vec4[4](vec4(0),vec4(0),vec4(0),vec4(0));
    dots=float[4](0.0,0.0,0.0,0.0);
    texture_stage(0u);texture_stage(1u);texture_stage(2u);texture_stage(3u);
#ifdef NVXX_WRITES_DEPTH
    // DOT_ZW (mode 10, after a DOT_PRODUCT stage) replaces the depth: the stage before's dot product
    // over this one's, z/w, 1 where w is 0, clamped into the buffer's range (Direct3D's texm3x2depth,
    // as documentation: outside it the result is undefined).
    for(uint st=1u;st<4u;++st)if(((stage_program()>>(st*5u))&31u)==10u){
        float w=dots[st];gl_FragDepth=w==0.0?1.0:clamp(dots[st-1u]/w,0.0,1.0);
    }
#endif
    // Alpha kill (TEX_CONTROL0 bit 2) culls the fragment where a stage's texel has no alpha; a colour
    // key (bits 1:0, SET_COLOR_KEY_COLOR) matched under the stage's channels clears the texel's alpha
    // (1), the whole texel (2) or culls the fragment (3).
    for(uint st=0u;st<4u;++st){
        uint ctl=(key_modes()>>(st*4u))&7u;
        if((ctl&4u)!=0u&&t[st].a==0.0)discard;
        if((ctl&3u)==0u)continue;
        uvec4 c=uvec4(clamp(t[st],0.0,1.0)*255.0+0.5);
        uint argb=(c.a<<24)|(c.r<<16)|(c.g<<8)|c.b,mask=sw(132u+(4u+st));
        if((argb&mask)!=(sw(132u+(st))&mask))continue;
        if((ctl&3u)==3u)discard;
        if((ctl&3u)==1u)t[st].a=0.0;else t[st]=vec4(0);
    }
#ifdef NVXX_TARGET_BLEND
    uint ds=(pc.flags>>11)&3u;
    {
        vec4 p=ptex(ds);uvec4 ti=tex_info(ds);vec2 size=vec2(max(ti.x,1u),max(ti.y,1u));
        vec2 uv=p.xy/(abs(p.w)>1e-30?p.w:1.0);if((ti.z&1u)!=0u)uv/=size;
        vec2 off=(uv-gl_FragCoord.xy/pc.surface_size)*size;
        if(any(greaterThan(abs(off),vec2(0.25))))atomicOr(far_reads[pc.target_key>>5u],1u<<(pc.target_key&31u));
    }
    set_texel(ds,vec4(0));vec4 k=combine();
    set_texel(ds,vec4(0,0,0,1));vec4 na=combine()-k;
    set_texel(ds,vec4(1,1,1,0));vec4 m=combine()-k;
    vec4 color=vec4((pc.flags&1024u)!=0u?na.rgb:k.rgb,k.a);
    out_factor=clamp(vec4(m.rgb,na.a),0.0,1.0);
#else
    vec4 color=combine();
#endif
#ifdef NVXX_POLY_SMOOTH
    color.a*=coverage;
#endif
    if((pc.flags&256u)!=0u)color.a*=clamp(0.5*pc.line_width+0.5-abs(v_line),0.0,1.0);
    uint alpha_func=alpha_test();
    if(alpha_func!=0u){uint a=uint(clamp(color.a,0.0,1.0)*255.0+.5),r=sw(48u+(10))&255u,f=alpha_func&7u;bool pass=f==0u?false:f==1u?a<r:f==2u?a==r:f==3u?a<=r:f==4u?a>r:f==5u?a!=r:f==6u?a>=r:true;if(!pass)discard;}
#ifdef NVXX_READS_TARGET
    out_color=blend_pixel(clamp(color,0.0,1.0),target_texel);
#else
    out_color=clamp(color,0.0,1.0);
    // The signed blend equations through a blender: the positive bytes, then the negative ones' magnitudes.
    if(signed_blend()&&(pc.flags&0x18000u)!=0u)
        out_color=max((pc.flags&0x8000u)!=0u?signed_bytes(out_color):-signed_bytes(out_color),0.0)/255.0;
#endif
}
