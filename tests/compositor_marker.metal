#include <metal_stdlib>
using namespace metal;

vertex float4 vertexMain(uint id [[vertex_id]]) {
    return id==0 ? float4(-1,-1,0,1) : id==1 ? float4(3,-1,0,1) : float4(-1,3,0,1);
}

fragment float4 fragmentMain(float4 at [[position]],constant uint4 &params [[buffer(0)]]) {
    float2 position=at.xy/float2(params.xy)*float2(8,6);
    uint2 cell=uint2(position);
    float2 within=fract(position);
    uint index=cell.y*8+cell.x;
    uint mixed=params.z^(params.w*0x9e3779b9u);
    mixed=(mixed^(mixed>>16))*0x7feb352du;
    uint word=index<16 ? params.w : index<32 ? params.z : (mixed^(mixed>>15))&65535u;
    if (all(abs(within-.5)<.2)) {
        float bit=float((word>>(index%16))&1);
        return float4(bit,bit,bit,1);
    }
    float shade=.42+.32*sin(float(params.z)*.2+float(cell.x)*.54+float(cell.y)*.45);
    return float4(shade,.7-shade*.3,.8-shade*.6,1);
}
