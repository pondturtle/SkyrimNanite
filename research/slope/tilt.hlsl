// Independent SM5 test for a 16-byte instance layout. Never load these records as SGRS v0.4.2.
StructuredBuffer<uint4> records : register(t0);
RWStructuredBuffer<float4> axes : register(u0);
[numthreads(64,1,1)]
void main(uint idx : SV_DispatchThreadID)
{
    uint4 r=records[idx];
    int2 xy=asint(r.xy << 8) >> 8;
    float2 pos=float2(xy)*(1.0/16.0);
    float2 oct=(float2(r.xy>>24)-128.0)*(1.0/127.0);
    float3 z=normalize(float3(oct,max(0.0,1.0-abs(oct.x)-abs(oct.y))));
    float2 k=z.xy/(1.0+z.z);
    float3 u=float3(1-z.x*k.x,-z.x*k.y,-z.x);
    float3 v=float3(-z.y*k.x,1-z.y*k.y,-z.y);
    float sn,cs;
    sincos(((r.w>>8)&255u)*(6.28318530718/255.0),sn,cs);
    axes[idx*3]=float4(cs*u+sn*v,pos.x);
    axes[idx*3+1]=float4(cs*v-sn*u,pos.y);
    axes[idx*3+2]=float4(z,asfloat(r.z));
}