#include "shaders.h"
#include "gui_shaders.h"
#include <d3dcommon.h>
#include <atomic>
#include <format>
#include <stdexcept>

namespace xbox_native {
namespace {
class ShaderBlob final : public ID3DBlob {
    Bytes bytes_;std::atomic<ULONG> references_=1;
public:
    explicit ShaderBlob(Bytes bytes):bytes_(bytes){}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid,void** result) override {
        if(!result) return E_POINTER;
        *result=nullptr;
        if(iid!=__uuidof(IUnknown) && iid!=__uuidof(ID3DBlob)) return E_NOINTERFACE;
        *result=this;AddRef();return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override {return references_.fetch_add(1,std::memory_order_relaxed)+1;}
    ULONG STDMETHODCALLTYPE Release() override {
        const auto count=references_.fetch_sub(1,std::memory_order_acq_rel)-1;if(!count) delete this;return count;
    }
    void* STDMETHODCALLTYPE GetBufferPointer() override {return const_cast<std::byte*>(bytes_.data());}
    SIZE_T STDMETHODCALLTYPE GetBufferSize() override {return bytes_.size();}
};
// Shared by the HUD upscaler's compute passes; mirrored by JobConstants in
// interface_upscaler.cpp.
constexpr std::string_view interface_job_source=R"(
cbuffer Job:register(b0) {
 int2 image;int2 origin;int2 extent;int2 halo;int2 interior;uint tile_slot;uint factor;int2 target;
};
)";
constexpr std::string_view interface_resample_source=R"(
float4 texel(int2 p) {float4 v=source.Load(int3(clamp(p,int2(0,0),image-1),0));return float4(v.rgb*v.a,v.a);}
float catmull_rom(float x) {x=abs(x);return x<1?(1.5*x-2.5)*x*x+1:x<2?((-0.5*x+2.5)*x-4)*x+2:0;}
// Clamp premultiplied Catmull-Rom to the four nearest texels to prevent ringing.
float4 authored(int2 o) {
 float2 u=(float2(o)+0.5)/factor-0.5,cell=floor(u),f=u-cell;int2 b=int2(cell);
 float4 sum=0;float total=0;
 [unroll] for(int y=-1;y<=2;++y) [unroll] for(int x=-1;x<=2;++x) {
  float w=catmull_rom(f.x-x)*catmull_rom(f.y-y);sum+=texel(b+int2(x,y))*w;total+=w;
 }
 float4 n0=texel(b),n1=texel(b+int2(1,0)),n2=texel(b+int2(0,1)),n3=texel(b+int2(1,1));
 float4 result=clamp(sum/total,min(min(n0,n1),min(n2,n3)),max(max(n0,n1),max(n2,n3)));
 if(result.a>1.0/1024) result.rgb/=result.a;
 else {float4 v=source.Load(int3(clamp(int2(round(u)),int2(0,0),image-1),0));result=float4(v.rgb,0);}
 return saturate(result);
}
)";
// One layer and group of 16 output channels: weights[(tap*inputs+input)*4+k]
// holds outputs k*4..k*4+3; the final linear layer stores unit slopes. Each
// batch slot holds the 16 consecutive slices for one colour tile.
constexpr std::string_view interface_layer_source=R"(
cbuffer Layer:register(b1) {float4 weights[2304];float4 bias[4];float4 slope[4];uint4 layer;};
RWTexture2DArray<float4> features_out:register(u0);
float4 prelu(float4 a,float4 s) {return max(a,0)+min(a,0)*s;}
void store(int2 q,uint slot,float4 a0,float4 a1,float4 a2,float4 a3) {
 uint s=slot*16+layer.x;
 features_out[uint3(q,s)]=prelu(a0,slope[0]);features_out[uint3(q,s+1)]=prelu(a1,slope[1]);
 features_out[uint3(q,s+2)]=prelu(a2,slope[2]);features_out[uint3(q,s+3)]=prelu(a3,slope[3]);
}
)";
constexpr std::string_view combiner_source=R"(
struct P {float4 p:SV_Position;float4 c:COLOR0;float4 s:COLOR1;
 float4 t0:TEXCOORD0;float4 t1:TEXCOORD1;float4 t2:TEXCOORD2;float4 t3:TEXCOORD3;float fog:TEXCOORD4;};
cbuffer Factors:register(b0) {
 float4 factor0[8];float4 factor1[8];float4 final0;float4 final1;float4 fog;float4 alpha;
 uint4 combiners[8];uint4 stages[4];uint4 controls;
};
SamplerState sm0:register(s0);SamplerState sm1:register(s1);SamplerState sm2:register(s2);SamplerState sm3:register(s3);
Texture2D tx0:register(t0);Texture2D tx1:register(t1);Texture2D tx2:register(t2);Texture2D tx3:register(t3);
TextureCube cube0:register(t4);TextureCube cube1:register(t5);TextureCube cube2:register(t6);TextureCube cube3:register(t7);
Texture3D vol0:register(t8);Texture3D vol1:register(t9);Texture3D vol2:register(t10);Texture3D vol3:register(t11);
#ifdef HUD_PREVIEW
Texture2D hud0:register(t12);Texture2D hud1:register(t13);Texture2D hud2:register(t14);Texture2D hud3:register(t15);
float4 premultiply(float4 v) {return float4(v.rgb*v.a,v.a);}
float4 sample2d(Texture2D src,Texture2D refined,SamplerState sm,float2 uv,uint flags) {
 [branch] if(!(flags&4)) return src.Sample(sm,uv);
 uint width,height;src.GetDimensions(width,height);
 float2 size=float2(width,height),dx=ddx(uv),dy=ddy(uv);
 float footprint=max(length(dx*size),length(dy*size));
 float4 base;
 if(footprint>=1) base=src.SampleGrad(sm,uv,dx,dy);
 else {
  float2 p=uv*size-0.5,f=frac(p),step=1/size,corner=(floor(p)+0.5)*step;
  f=lerp(f,smoothstep(0,1,f),0.65*(1-footprint));
  float4 a=premultiply(src.SampleLevel(sm,corner,0)),b=premultiply(src.SampleLevel(sm,corner+float2(step.x,0),0));
  float4 c=premultiply(src.SampleLevel(sm,corner+float2(0,step.y),0)),d=premultiply(src.SampleLevel(sm,corner+step,0));
  base=lerp(lerp(a,b,f.x),lerp(c,d,f.x),f.y);
  if(base.a>0) base.rgb/=base.a;
  else base.rgb=src.SampleLevel(sm,uv,0).rgb;
 }
 uint phase=flags>>8;
 [branch] if(phase) base=lerp(base,refined.SampleGrad(sm,uv,dx,dy),float(phase)/255);
 return base;
}
#define SAMPLE2D(N,uv) sample2d(tx##N,hud##N,sm##N,uv,stages[N].w)
#else
#define SAMPLE2D(N,uv) tx##N.Sample(sm##N,uv)
#endif
float4 apply_sample_flags(float4 value,uint flags) {
 if(flags&2) value.a=1;
 if((flags&1) && value.a==0) discard;
 return value;
}
float4 finish(float4 result) {
 float a=round(saturate(result.a)*255);uint func=controls.w;
 bool accepted=func==0x207 || (func==0x201 && a<alpha.x) || (func==0x202 && a==alpha.x) ||
  (func==0x203 && a<=alpha.x) || (func==0x204 && a>alpha.x) || (func==0x205 && a!=alpha.x) || (func==0x206 && a>=alpha.x);
 if(!accepted) discard;return result;
}
struct R {float4 fog,c,s,t0,t1,t2,t3,r0,r1,sum,ef;};
float4 mapped(float4 v,uint word) {
 uint m=word>>5;
 if(m==0) return max(v,0);if(m==1) return 1-saturate(v);
 if(m==2) return 2*max(v,0)-1;if(m==3) return 1-2*max(v,0);
 if(m==4) return max(v,0)-0.5;if(m==5) return 0.5-max(v,0);
 return m==6?v:-v;
}
float4 source(R r,uint word,uint stage,bool final) {
 uint reg=word&15;
 if(reg==1) return final?final0:factor0[(controls.x&0x1000)?stage:0];
 if(reg==2) return final?final1:factor1[(controls.x&0x10000)?stage:0];
 if(reg==3) return r.fog;if(reg==4) return r.c;if(reg==5) return r.s;
 if(reg==8) return r.t0;if(reg==9) return r.t1;if(reg==10) return r.t2;if(reg==11) return r.t3;
 if(reg==12) return r.r0;if(reg==13) return r.r1;if(reg==14) return r.sum;if(reg==15) return r.ef;
 return 0;
}
float3 rgb(R r,uint word,uint stage,bool final) {
 float4 v=source(r,word,stage,final);return mapped((word&16)?v.aaaa:v,word).rgb;
}
float alp(R r,uint word,uint stage,bool final) {
 float4 v=source(r,word,stage,final);return mapped((word&16)?v.aaaa:v.bbbb,word).x;
}
float4 outmap(float4 v,uint flags) {
 uint m=flags&0x38;if(m==8) return v-0.5;if(m==16) return v*2;
 if(m==24) return (v-0.5)*2;if(m==32) return v*4;if(m==48) return v*0.5;return v;
}
void write_rgb(inout R r,uint destination,float3 v) {
 v=clamp(v,-1,1);if(destination==4) r.c.rgb=v;if(destination==5) r.s.rgb=v;
 if(destination==8) r.t0.rgb=v;if(destination==9) r.t1.rgb=v;if(destination==10) r.t2.rgb=v;if(destination==11) r.t3.rgb=v;
 if(destination==12) r.r0.rgb=v;if(destination==13) r.r1.rgb=v;
}
void write_alpha(inout R r,uint destination,float v) {
 v=clamp(v,-1,1);if(destination==4) r.c.a=v;if(destination==5) r.s.a=v;
 if(destination==8) r.t0.a=v;if(destination==9) r.t1.a=v;if(destination==10) r.t2.a=v;if(destination==11) r.t3.a=v;
 if(destination==12) r.r0.a=v;if(destination==13) r.r1.a=v;
}
// Texture inputs are signature registers and cannot be indexed dynamically in
// shader model 5. Expand the four fixed slots before the compiler sees them.
#define TEXTURE(N) { \
 uint mode=stages[N].x;float4 coord=p.t##N; \
 if(mode!=0) { \
  float4 sampled=0;bool enabled=true; \
  if(mode==4) sampled=coord; \
  else if(mode==5) { \
   uint clip=stages[N].z; \
   if((clip&1)?coord.x>=0:coord.x<0) discard;if((clip&2)?coord.y>=0:coord.y<0) discard; \
   if((clip&4)?coord.z>=0:coord.z<0) discard;if((clip&8)?coord.w>=0:coord.w<0) discard; \
  } else if(mode==3) sampled=cube##N.Sample(sm##N,coord.xyz); \
  else if(mode==2) sampled=vol##N.Sample(sm##N,coord.xyz/coord.w); \
  else { \
   float2 uv=coord.xy/coord.w; \
   if(mode==15 || mode==16) { \
    uint previous=stages[N].y;enabled=stages[previous].x!=0 && stages[previous].x!=5; \
    float4 value=source(r,8+previous,0,false);uv=mode==15?value.ar:value.gb; \
   } \
   if(enabled) sampled=SAMPLE2D(N,uv); \
  } \
  if(enabled && mode!=4 && mode!=5) sampled=apply_sample_flags(sampled,stages[N].w); \
  r.t##N=sampled; \
 } \
}
float4 main(P p):SV_Target {
 R r=(R)0;r.fog=float4(fog.rgb,saturate(p.fog));r.c=p.c;r.s=p.s;
 r.t0=r.t1=r.t2=r.t3=float4(0,0,0,1);
 TEXTURE(0) TEXTURE(1) TEXTURE(2) TEXTURE(3)
 r.r0.a=stages[0].x?r.t0.a:1;
#ifdef HUD_PREVIEW
 // One shader handles all guest combiner counts while new artwork is being enlarged.
 [loop] for(uint stage=0;stage<(controls.x&255);++stage) {
#else
 [unroll] for(uint stage=0;stage<COMBINER_COUNT;++stage) {
#endif
  uint4 words=combiners[stage];uint cf=words.z>>12,af=words.w>>12;
  float3 c0=rgb(r,(words.x>>24)&255,stage,false),c1=rgb(r,(words.x>>16)&255,stage,false);
  float3 c2=rgb(r,(words.x>>8)&255,stage,false),c3=rgb(r,words.x&255,stage,false);
  float a0=alp(r,(words.y>>24)&255,stage,false),a1=alp(r,(words.y>>16)&255,stage,false);
  float a2=alp(r,(words.y>>8)&255,stage,false),a3=alp(r,words.y&255,stage,false);
  float3 cab=(cf&2)?dot(c0,c1).xxx:c0*c1,ccd=(cf&1)?dot(c2,c3).xxx:c2*c3;
  float aab=a0*a1,acd=a2*a3;
  bool mux=(controls.x&0x100)?r.r0.a>=0.5:(uint(r.r0.a*255)&1)!=0;
  float3 cs=(cf&4)?(mux?ccd:cab):cab+ccd;float asum=(af&4)?(mux?acd:aab):aab+acd;
  write_rgb(r,(words.z>>4)&15,outmap(float4(cab,0),cf).rgb);
  if(cf&0x80) write_alpha(r,(words.z>>4)&15,outmap(float4(cab,0),cf).b);
  write_rgb(r,words.z&15,outmap(float4(ccd,0),cf).rgb);
  if(cf&0x40) write_alpha(r,words.z&15,outmap(float4(ccd,0),cf).b);
  write_rgb(r,(words.z>>8)&15,outmap(float4(cs,0),cf).rgb);
  write_alpha(r,(words.w>>4)&15,outmap(aab.xxxx,af).x);
  write_alpha(r,words.w&15,outmap(acd.xxxx,af).x);
  write_alpha(r,(words.w>>8)&15,outmap(asum.xxxx,af).x);
 }
 float4 result=r.r0;
 if(controls.y || controls.z) {
  uint flags=controls.z;
  float3 sum=((flags&0x40)?1-r.s.rgb:r.s.rgb)+((flags&0x20)?1-r.r0.rgb:r.r0.rgb);
  r.sum=float4((flags&0x80)?saturate(sum):sum,0);
  r.ef=float4(rgb(r,(controls.z>>24)&255,0,true)*rgb(r,(controls.z>>16)&255,0,true),0);
  result=float4(rgb(r,controls.y&255,0,true)+lerp(rgb(r,(controls.y>>8)&255,0,true),
   rgb(r,(controls.y>>16)&255,0,true),rgb(r,(controls.y>>24)&255,0,true)),alp(r,(controls.z>>8)&255,0,true));
 }
 return finish(result);
})";
}
ID3DBlob* shader_blob(ShaderKind kind) {return new ShaderBlob(shader_binary(kind).bytes);}
const char* shader_profile(ShaderKind kind) {
    if(kind==ShaderKind::gui_vertex) return "vs_4_0";
    if(kind==ShaderKind::gui_pixel) return "ps_4_0";
    if(kind==ShaderKind::launch || (kind>=ShaderKind::interface_classify && kind<=ShaderKind::interface_filter)) return "cs_5_0";
    if(kind==ShaderKind::line_geometry) return "gs_5_0";
    if(kind==ShaderKind::clear_pixel || kind==ShaderKind::display_pixel || kind==ShaderKind::video_overlay ||
       kind==ShaderKind::blit_pixel || kind==ShaderKind::fxaa_pixel || kind==ShaderKind::movie_display ||
       kind==ShaderKind::movie_deblock || kind==ShaderKind::hud_preview ||
       (kind>=ShaderKind::combiner0 && kind<=ShaderKind::combiner8) ||
       (kind>=ShaderKind::color && kind<=ShaderKind::modulate3d)) return "ps_5_0";
    return "vs_5_0";
}
std::string shader_source(ShaderKind kind) {
    if(kind>=ShaderKind::color && kind<=ShaderKind::modulate3d) {
        // Exact reductions of pass-through and single-stage multiplication.
        // Keep the shared bindings/alpha comparison, with no register decoding.
        std::string source(combiner_source.substr(0,combiner_source.find("struct R")));
        if(kind==ShaderKind::color)
            return source+"float4 main(P p):SV_Target {return finish((controls.x&255)?saturate(p.c):max(p.c,0));}";
        const auto sample=kind==ShaderKind::modulate2d?"tx0.Sample(sm0,p.t0.xy/p.t0.w)":
            kind==ShaderKind::modulate_cube?"cube0.Sample(sm0,p.t0.xyz)":"vol0.Sample(sm0,p.t0.xyz/p.t0.w)";
        return source+std::format("float4 main(P p):SV_Target {{float4 t=apply_sample_flags({},stages[0].w);return finish(saturate(max(p.c,0)*t));}}",sample);
    }
    if(kind>=ShaderKind::combiner0 && kind<=ShaderKind::combiner8)
        return std::format("#define COMBINER_COUNT {}\n",unsigned(kind)-unsigned(ShaderKind::combiner0))+std::string(combiner_source);
    if(kind==ShaderKind::hud_preview) return "#define HUD_PREVIEW\n"+std::string(combiner_source);
    if(kind>=ShaderKind::fixed0 && kind<=ShaderKind::fixed6) return fixed_transform_source(unsigned(kind)-unsigned(ShaderKind::fixed0));
    switch(kind) {
    case ShaderKind::gui_vertex: return std::string(gui_vertex_source);
    case ShaderKind::gui_pixel: return std::string(gui_pixel_source);
    case ShaderKind::vertex: return token_transform_source(false);
    case ShaderKind::launch: return token_transform_source(true);
    case ShaderKind::passthrough:return R"(
struct V {float4 p:POSITION;float4 c:COLOR0;float4 s:COLOR1;
 float4 t0:TEXCOORD0;float4 t1:TEXCOORD1;float4 t2:TEXCOORD2;float4 t3:TEXCOORD3;float fog:TEXCOORD4;};
struct P {float4 p:SV_Position;float4 c:COLOR0;float4 s:COLOR1;
 float4 t0:TEXCOORD0;float4 t1:TEXCOORD1;float4 t2:TEXCOORD2;float4 t3:TEXCOORD3;float fog:TEXCOORD4;};
P main(V v) {P p;p.p=v.p;p.c=v.c;p.s=v.s;p.t0=v.t0;p.t1=v.t1;p.t2=v.t2;p.t3=v.t3;p.fog=v.fog;return p;})";
    case ShaderKind::clear_vertex:return R"(
cbuffer C:register(b0){float4 rgba;float4 parameters;}
float4 main(uint id:SV_VertexID):SV_Position {float2 p=float2((id<<1)&2,id&2);return float4(p*float2(2,-2)+float2(-1,1),parameters.x,1);})";
    case ShaderKind::clear_pixel:return "cbuffer C:register(b0){float4 rgba;float4 parameters;}\nfloat4 main():SV_Target{return rgba;}";
    case ShaderKind::display_vertex:return R"(
struct P {float4 p:SV_Position;float2 uv:TEXCOORD0;};
P main(uint id:SV_VertexID) {P o;o.uv=float2((id<<1)&2,id&2);o.p=float4(o.uv*float2(2,-2)+float2(-1,1),0,1);return o;})";
    case ShaderKind::video_overlay:
    case ShaderKind::movie_deblock:return std::string(kind==ShaderKind::movie_deblock ? "#define DEBLOCK\n" : "")+R"(
Texture2D base:register(t0);
Texture2D<uint4> pairs:register(t1);
cbuffer Overlay:register(b0) {uint4 source;uint4 destination;uint2 stepXY;uint colorKey;uint keyed;};
int3 yuv(int2 pixel) {
    int4 pair=int4(pairs.Load(int3(pixel.x>>1,pixel.y,0)));
    return int3((pixel.x&1) ? pair.z : pair.x,pair.y,pair.w);
}
#ifdef DEBLOCK
float largest(float3 v) { return max(v.x,max(v.y,v.z)); }
float3 suppressRinging(int2 pixel,float3 center) {
    int2 last=int2(source.xy)-1;
    float3 left=yuv(max(pixel-int2(1,0),0)), right=yuv(min(pixel+int2(1,0),last));
    float3 up=yuv(max(pixel-int2(0,1),0)), down=yuv(min(pixel+int2(0,1),last));
    // Pull a weak isolated peak back toward the range of its neighbors.
    // A continuous line, a smooth ramp, or a strong edge retains its value.
    float3 low=min(min(left,right),min(up,down)), high=max(max(left,right),max(up,down));
    float3 residual=clamp(center,low,high)-center;
    float strength=(1-smoothstep(3,9,largest(abs(residual))))*(1-smoothstep(6,15,largest(high-low)));
    return clamp(residual,-2,2)*strength;
}
float3 seamCorrection(int2 pixel,int2 axis,int coordinate,int length) {
    // Only the two nearest pixels on each side of an 8-pixel block edge.
    int distance=((coordinate+4)&7)-4;
    int boundary=coordinate-distance;
    if(distance < -2 || distance > 1 || boundary<2 || boundary+1>=length) return 0;
    int2 edge=pixel-distance*axis;
    float3 p1=yuv(edge-2*axis), p0=yuv(edge-axis), q0=yuv(edge), q1=yuv(edge+axis);
    float3 jump=q0-p0;
    float contrast=largest(abs(jump));
    float detail=largest(max(abs(p0-p1),abs(q1-q0)));
    // Follow existing ramps, and fade out near line art or textured detail.
    float strength=(1-smoothstep(8,24,contrast))*(1-smoothstep(3,9,detail));
    float3 slope=((p0-p1)+(q1-q0))*0.5;
    float3 excess=clamp(jump-slope,min(jump,0),max(jump,0));
    // The chroma blocks in the subsampled movie span 16 picture pixels.
    if((boundary&15)!=0) excess.yz=0;
    float weight=(distance==-1 || distance==0) ? 0.30 : 0.10;
    return (distance<0 ? weight : -weight)*strength*excess;
}
#endif
float4 main(float4 position:SV_Position):SV_Target {
    uint2 pixel=uint2(position.xy);
    float4 original=base.Load(int3(pixel,0));
    if(any(pixel<destination.xy) || any(pixel-destination.xy>=destination.zw)) return original;
    uint3 rgb=uint3(round(saturate(original.rgb)*255));
    if(keyed && ((rgb.r<<16)|(rgb.g<<8)|rgb.b)!=colorKey) return original;
    // Each destination extent is 12 bits. Split 12.20 sampling steps so both products fit uint.
    uint2 delta=pixel-destination.xy;
    uint2 offset=delta*(stepXY>>20)+((delta*(stepXY&0xfffff))>>20);
    uint2 texel=min(source.xy-1,source.zw+offset);
    int3 sampleYuv=yuv(texel);
#ifdef DEBLOCK
    float3 correction=seamCorrection(texel,int2(1,0),texel.x,source.x)
                     +seamCorrection(texel,int2(0,1),texel.y,source.y)+suppressRinging(texel,sampleYuv);
    // Retain fractional corrections until the RGB render target quantizes them.
    float3 filtered=sampleYuv+correction-float3(16,128,128);
    float y=298*filtered.x,cb=filtered.y,cr=filtered.z;
    return float4(saturate(float3(y+409*cr,y-100*cb-208*cr,y+516*cb)/(256*255)),1);
#else
    int y=298*(sampleYuv.x-16), cb=sampleYuv.y-128, cr=sampleYuv.z-128;
    int3 color=(int3(y+409*cr,y-100*cb-208*cr,y+516*cb)+128)>>8;
    return float4(clamp(color,0,255)/255.0,1);
#endif
})";
    case ShaderKind::display_pixel:return R"(
Texture2D image:register(t0);Texture1D gammaRamp:register(t1);SamplerState filter:register(s0);
float4 main(float4 p:SV_Position,float2 uv:TEXCOORD0):SV_Target {
    // A window pixel that covers several image texels averages a grid of
    // bilinear taps across its footprint. Magnified images take one tap.
    float2 size;image.GetDimensions(size.x,size.y);
    float2 footprint=float2(abs(ddx(uv.x)),abs(ddy(uv.y)))*size;
    uint2 taps=uint2(clamp(ceil(footprint-1e-3),1,8));
    float4 color=0;
    for(uint y=0;y<taps.y;++y) for(uint x=0;x<taps.x;++x)
        color+=image.SampleLevel(filter,uv+((float2(x,y)+0.5)/taps-0.5)*footprint/size,0);
    color/=taps.x*taps.y;
    int3 level=int3(round(saturate(color.rgb)*255));
    return float4(gammaRamp.Load(int2(level.r,0)).r,gammaRamp.Load(int2(level.g,0)).g,
                  gammaRamp.Load(int2(level.b,0)).b,color.a);
})";
    case ShaderKind::movie_display:return R"(
Texture2D image:register(t0);
Texture1D gammaRamp:register(t1);
SamplerState filter:register(s0);
cbuffer Framing:register(b0) {float2 extent;float2 size;}

// Interpolate each axis through the source pixels. Keep each result
// between its two neighbors so high-contrast outlines do not acquire halos.
float4 weights(float t) {
    float t2=t*t, t3=t2*t;
    return float4(-t+2*t2-t3, 2-5*t2+3*t3, t+4*t2-3*t3, -t2+t3)*0.5;
}
float3 upscale(float2 uv) {
    float2 pixel=uv*size-0.5;
    int2 origin=int2(floor(pixel)), last=int2(size)-1;
    float4 wx=weights(frac(pixel.x)), wy=weights(frac(pixel.y));
    float3 rows[4];
    [unroll] for(int y=0;y<4;++y) {
        float3 c[4];
        [unroll] for(int x=0;x<4;++x)
            c[x]=image.Load(int3(clamp(origin+int2(x-1,y-1),0,last),0)).rgb;
        rows[y]=clamp(c[0]*wx.x+c[1]*wx.y+c[2]*wx.z+c[3]*wx.w,min(c[1],c[2]),max(c[1],c[2]));
    }
    return clamp(rows[0]*wy.x+rows[1]*wy.y+rows[2]*wy.z+rows[3]*wy.w,
                 min(rows[1],rows[2]),max(rows[1],rows[2]));
}
float4 main(float4 p:SV_Position,float2 uv:TEXCOORD0):SV_Target {
    float2 source=(uv-0.5)*extent+0.5;
    float footprint=max(abs(ddx(source.x))*size.x,abs(ddy(source.y))*size.y);
    float3 rgb;
    if(any(source<0) || any(source>1)) {
        // Broad, subdued colors from the same shot fill the unused sides.
        float2 backdrop=(uv-0.5)*extent/max(extent.x,extent.y)+0.5;
        rgb=0.35*image.SampleLevel(filter,backdrop,5.5).rgb;
    } else if(footprint>1.001) {
        rgb=image.SampleLevel(filter,source,log2(footprint)).rgb;
    } else {
        rgb=upscale(source);
    }
    int3 level=int3(round(saturate(rgb)*255));
    return float4(gammaRamp.Load(int2(level.r,0)).r,gammaRamp.Load(int2(level.g,0)).g,
                  gammaRamp.Load(int2(level.b,0)).b,1);
})";
    case ShaderKind::blit_pixel:return R"(
Texture2D image:register(t0);SamplerState filter:register(s0);
// xy: source minus destination pixel; z: 0 resamples the whole image,
// otherwise each output pixel averages a z-by-z block of source texels.
cbuffer Blit:register(b0) {int4 parameters;};
float4 main(float4 p:SV_Position,float2 uv:TEXCOORD0):SV_Target {
    int factor=parameters.z;
    if(factor==0) return image.SampleLevel(filter,uv,0);
    int2 origin=int2(p.xy)*factor+parameters.xy;
    float4 sum=0;
    for(int y=0;y<factor;++y) for(int x=0;x<factor;++x) sum+=image.Load(int3(origin+int2(x,y),0));
    return sum/(factor*factor);
})";
    case ShaderKind::fxaa_pixel:return R"(
Texture2D image:register(t0);SamplerState filter:register(s0);
float luma(float2 uv) {return dot(image.SampleLevel(filter,uv,0).rgb,float3(0.299,0.587,0.114));}
static const float search[12]={1,1,1,1,1,1.5,2,2,2,2,4,8};
// Fast approximate anti-aliasing: find the local edge, measure its extent
// along the edge, then sample across it in proportion to the pixel's position.
float4 main(float4 p:SV_Position):SV_Target {
    float2 size;image.GetDimensions(size.x,size.y);
    float2 texel=1/size,uv=p.xy*texel;
    float4 center=image.SampleLevel(filter,uv,0);
    float m=dot(center.rgb,float3(0.299,0.587,0.114));
    float n=luma(uv-float2(0,texel.y)),s=luma(uv+float2(0,texel.y));
    float w=luma(uv-float2(texel.x,0)),e=luma(uv+float2(texel.x,0));
    float high=max(m,max(max(n,s),max(w,e))),low=min(m,min(min(n,s),min(w,e))),range=high-low;
    if(range<max(0.0625,high*0.125)) return center;
    float nw=luma(uv-texel),se=luma(uv+texel);
    float ne=luma(uv+float2(texel.x,-texel.y)),sw=luma(uv+float2(-texel.x,texel.y));
    bool horizontal=abs(nw+ne-2*n)+2*abs(w+e-2*m)+abs(sw+se-2*s)>=
                    abs(nw+sw-2*w)+2*abs(n+s-2*m)+abs(ne+se-2*e);
    float negative=horizontal?n:w,positive=horizontal?s:e;
    float step_length=horizontal?texel.y:texel.x,edge,gradient;
    if(abs(positive-m)>=abs(negative-m)) {edge=(positive+m)*0.5;gradient=abs(positive-m);}
    else {step_length=-step_length;edge=(negative+m)*0.5;gradient=abs(negative-m);}
    float2 along=horizontal?float2(texel.x,0):float2(0,texel.y),edge_uv=uv;
    if(horizontal) edge_uv.y+=step_length*0.5; else edge_uv.x+=step_length*0.5;
    float threshold=gradient*0.25;
    float2 first=edge_uv-along,second=edge_uv+along;
    float end1=luma(first)-edge,end2=luma(second)-edge;
    bool done1=abs(end1)>=threshold,done2=abs(end2)>=threshold;
    [loop] for(uint i=1;i<12 && !(done1 && done2);++i) {
        if(!done1) {first-=along*search[i];end1=luma(first)-edge;done1=abs(end1)>=threshold;}
        if(!done2) {second+=along*search[i];end2=luma(second)-edge;done2=abs(end2)>=threshold;}
    }
    float distance1=horizontal?uv.x-first.x:uv.y-first.y,distance2=horizontal?second.x-uv.x:second.y-uv.y;
    bool nearer=distance1<distance2;
    float offset=((nearer?end1:end2)<0)!=(m<edge)?0.5-min(distance1,distance2)/(distance1+distance2):0;
    float average=(2*(n+s+w+e)+nw+ne+sw+se)/12,blend=saturate(abs(average-m)/range);
    blend=(-2*blend+3)*blend*blend;
    offset=max(offset,blend*blend*0.75);
    if(horizontal) uv.y+=offset*step_length; else uv.x+=offset*step_length;
    return float4(image.SampleLevel(filter,uv,0).rgb,center.a);
})";
    case ShaderKind::line_geometry:return R"(
struct P {float4 p:SV_Position;float4 c:COLOR0;float4 s:COLOR1;
 float4 t0:TEXCOORD0;float4 t1:TEXCOORD1;float4 t2:TEXCOORD2;float4 t3:TEXCOORD3;float fog:TEXCOORD4;};
cbuffer Surface:register(b0) {float4 pixel;}; // xy: clip-space size of one guest pixel, y down.
P moved(P v,float2 guest) {v.p.xy+=guest*pixel.xy*v.p.w;return v;}
// Above 1x a guest line covers whole guest pixels, as the 1x rasterizer
// draws it: one pixel across its minor axis, from its first pixel up to but
// excluding its last. Centered geometry gives guest pixel c the host samples
// [c+0.5, c+1.5), so the covered band starts on the line itself.
[maxvertexcount(4)]
void main(line P v[2],inout TriangleStream<P> output) {
    if(v[0].p.w<=0 || v[1].p.w<=0) return;
    float2 d=(v[1].p.xy/v[1].p.w-v[0].p.xy/v[0].p.w)/pixel.xy;
    bool major_x=abs(d.x)>=abs(d.y);
    float2 across=major_x?float2(0,1):float2(1,0);
    float2 along=major_x?float2(d.x<0?1:0,0):float2(0,d.y<0?1:0);
    output.Append(moved(v[0],along));
    output.Append(moved(v[1],along));
    output.Append(moved(v[0],along+across));
    output.Append(moved(v[1],along+across));
})";
    // HUD/menu texture enlargement (Real-ESRGAN realesr-animevideov3, see
    // upscaler_model.h). Each texture runs once, in bounded steps between
    // frames. Convolutions cover a tile plus a 12-texel halo; positions outside
    // the halo read zero like PyTorch's padding, and halo texels beyond the
    // texture repeat its edge. Halo 12 changes tile interiors by at most 2/255.
    case ShaderKind::interface_classify:return std::string(interface_job_source)+R"(
Texture2D<float4> source:register(t0);
RWBuffer<uint> statistics:register(u0);
groupshared uint group_edge,group_alpha;
float4 premultiplied(int2 p) {float4 v=source.Load(int3(p,0));return float4(v.rgb*v.a,v.a);}
[numthreads(8,8,1)] void main(uint3 id:SV_DispatchThreadID,uint index:SV_GroupIndex) {
 if(!index) {group_edge=0;group_alpha=0;}
 GroupMemoryBarrierWithGroupSync();
 int2 p=int2(id.xy);
 if(all(p<image)) {
  // The largest premultiplied step between neighbours separates outlined
  // artwork from glows and gradients, which keep the filter's softness.
  float4 v=premultiplied(p);float step=0;
  if(p.x+1<image.x) {float4 e=abs(premultiplied(p+int2(1,0))-v);step=max(step,max(max(e.r,e.g),max(e.b,e.a)));}
  if(p.y+1<image.y) {float4 e=abs(premultiplied(p+int2(0,1))-v);step=max(step,max(max(e.r,e.g),max(e.b,e.a)));}
  uint ignored;
  InterlockedMax(group_edge,uint(round(saturate(step)*65535)),ignored);
  if(v.a<254.5/255) InterlockedMax(group_alpha,1u,ignored);
 }
 GroupMemoryBarrierWithGroupSync();
 if(!index) {InterlockedMax(statistics[0],group_edge);InterlockedMax(statistics[1],group_alpha);}
})";
    case ShaderKind::interface_bleed:return std::string(interface_job_source)+R"(
Texture2D<float4> previous:register(t0);
RWTexture2D<float4> next:register(u0);
// Spread visible colours into fully transparent texels, so the network sees
// the artwork's own colour at alpha edges instead of arbitrary hidden RGB.
[numthreads(8,8,1)] void main(uint3 id:SV_DispatchThreadID) {
 int2 p=int2(id.xy);if(any(p>=image)) return;
 float4 v=previous.Load(int3(p,0));
 if(v.a>0) {next[p]=float4(v.rgb,1);return;}
 float3 sum=0;float count=0;
 [unroll] for(int y=-1;y<=1;++y) [unroll] for(int x=-1;x<=1;++x) {
  int2 q=p+int2(x,y);
  if(all(q>=0) && all(q<image)) {float4 n=previous.Load(int3(q,0));if(n.a>0) {sum+=n.rgb;count+=1;}}
 }
 next[p]=count>0?float4(sum/count,1):float4(0,0,0,0);
})";
    case ShaderKind::interface_conv_first:return std::string(interface_job_source)+std::string(interface_layer_source)+R"(
Texture2D<float4> image_in:register(t0);
float3 input_texel(int2 p) {
 if(any(p<0) || any(p>=extent)) return 0;
 float4 v=image_in.Load(int3(clamp(origin+p,int2(0,0),image-1),0));
 return v.rgb;
}
[numthreads(8,8,1)] void main(uint3 id:SV_DispatchThreadID) {
 int2 q=int2(id.xy);if(any(q>=extent)) return;
 float4 a0=bias[0],a1=bias[1],a2=bias[2],a3=bias[3];
 [unroll] for(int t=0;t<9;++t) {
  float3 x=input_texel(q+int2(t%3-1,t/3-1));
  [unroll] for(int c=0;c<3;++c) {
   a0+=x[c]*weights[(t*3+c)*4];a1+=x[c]*weights[(t*3+c)*4+1];a2+=x[c]*weights[(t*3+c)*4+2];a3+=x[c]*weights[(t*3+c)*4+3];
  }
 }
 store(q,tile_slot,a0,a1,a2,a3);
})";
    case ShaderKind::interface_conv:return std::string(interface_job_source)+std::string(interface_layer_source)+R"(
Texture2DArray<float4> features:register(t0);
cbuffer Batch:register(b2) {int4 extents[8];};
// Z selects the batch slot; every slot shares this layer's weights.
[numthreads(8,8,1)] void main(uint3 id:SV_DispatchThreadID) {
 uint slot=id.z;int2 bound=extents[slot].xy;
 int2 q=int2(id.xy);if(any(q>=bound)) return;
 float4 a0=bias[0],a1=bias[1],a2=bias[2],a3=bias[3];
 [unroll] for(int t=0;t<9;++t) {
  int2 p=q+int2(t%3-1,t/3-1);
  float inside=all(p>=0) && all(p<bound)?1:0;
  [unroll] for(int s=0;s<16;++s) {
   float4 x=features.Load(int4(p,slot*16+s,0))*inside;
   [unroll] for(int k=0;k<4;++k) {
    const int w=(t*64+s*4+k)*4;
    a0+=x[k]*weights[w];a1+=x[k]*weights[w+1];a2+=x[k]*weights[w+2];a3+=x[k]*weights[w+3];
   }
  }
 }
 store(q,slot,a0,a1,a2,a3);
})";
    case ShaderKind::interface_compose:return std::string(interface_job_source)+R"(
Texture2D<float4> colour_in:register(t0);
Texture2D<float4> source:register(t1);
Texture2DArray<float4> net:register(t2);
RWTexture2D<unorm float4> output:register(u0);
)"+std::string(interface_resample_source)+R"(
// One x4 network sample: pixel shuffle channel c*16+i*4+j is slice c*4+i of
// the colour pass, component j, added to the
// nearest-upsampled input and clamped to [0,1].
float4 network(int2 s) {
 int2 e=(s>>2)+halo;int i=s.y&3,j=s.x&3;
 int2 texel=clamp(origin+e,int2(0,0),image-1);
 float3 base=colour_in.Load(int3(texel,0)).rgb;float alpha=source.Load(int3(texel,0)).a;
 float4 result;
 [unroll] for(int c=0;c<3;++c) result[c]=saturate(net.Load(int4(e,tile_slot*16+c*4+i,0))[j]+base[c]);
 result.a=alpha;
 return result;
}
[numthreads(8,8,1)] void main(uint3 id:SV_DispatchThreadID) {
 int2 o=int2(id.xy);if(any(o>=interior*int(factor))) return;
 float4 result;
 if(factor==4) result=network(o);
 else {
  // Average the x4 samples covering this output texel's area, weighting
  // colour by coverage so transparent texels cannot darken visible edges.
  float2 low=float2(o)*4/factor,high=float2(o+1)*4/factor;
  float4 sum=0;float3 plain=0;float total=0;
  for(int y=int(floor(low.y));y<int(ceil(high.y));++y) {
   float wy=min(high.y,y+1)-max(low.y,y);
   for(int x=int(floor(low.x));x<int(ceil(high.x));++x) {
    float w=wy*(min(high.x,x+1)-max(low.x,x));float4 v=network(int2(x,y));
    sum+=float4(v.rgb*v.a,v.a)*w;plain+=v.rgb*w;total+=w;
   }
  }
  result=sum/total;result.rgb=result.a>1.0/1024?result.rgb/result.a:plain/total;
 }
 float4 base=authored(target+o);
 if(base.a>1.0/1024) base.rgb=lerp(base.rgb,result.rgb,0.45);
 output[target+o]=base;
})";
    case ShaderKind::interface_filter:return std::string(interface_job_source)+R"(
Texture2D<float4> source:register(t0);
RWTexture2D<unorm float4> output:register(u0);
)"+std::string(interface_resample_source)+R"(
[numthreads(8,8,1)] void main(uint3 id:SV_DispatchThreadID) {
 int2 o=int2(id.xy);if(all(o<image*int(factor))) output[o]=authored(o);
})";
    default:throw std::runtime_error("Shader source requires a vertex program or the pinned GUI backend");
    }
}
}
