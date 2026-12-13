#include <metal_stdlib>
using namespace metal;

vertex float4 vertexMain(uint id [[vertex_id]]) {
    return id==0 ? float4(-1,-1,0,1) : id==1 ? float4(3,-1,0,1) : float4(-1,3,0,1);
}

fragment float4 fragmentMain(float4 at [[position]],constant uint4 &params [[buffer(0)]]) {
    uint2 pixel=uint2(at.xy)+uint2(4,2)*params.z;
    uint detail=((pixel.x*17+pixel.y*83)^((pixel.x>>3)*71+(pixel.y>>3)*29)) & 127;
    float shade=float(32+detail+((pixel.x/72+pixel.y/64)&1)*64)/255.0;
    float accent=float(((pixel.x/48)^(pixel.y/32))&3)*0.07;
    return float4(shade+accent,shade*.82+.07,shade*.77+.15-accent*.5,1);
}
