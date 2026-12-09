// FrameGen Vega - AMD FidelityFX FSR 1 (EASU + RCAS). Licencia MIT (ver third_party/ffx).
#define A_GPU 1
#define A_HLSL 1
#include "ffx_a.h"

cbuffer CBP : register(b1)
{
    uint4  con0;
    uint4  con1;
    uint4  con2;
    uint4  con3;
    uint4  rcasCon;
    float4 dstRect;   // xy = offset en el backbuffer, zw = tamano
};

SamplerState sLin : register(s0);
Texture2D<float4> tIn : register(t0);

#ifdef EASU
RWTexture2D<float4> uOut : register(u0);
#define FSR_EASU_F 1
AF4 FsrEasuRF(AF2 p) { return tIn.GatherRed(sLin, p, int2(0, 0)); }
AF4 FsrEasuGF(AF2 p) { return tIn.GatherGreen(sLin, p, int2(0, 0)); }
AF4 FsrEasuBF(AF2 p) { return tIn.GatherBlue(sLin, p, int2(0, 0)); }
#include "ffx_fsr1.h"

[numthreads(8, 8, 1)]
void CSEasu(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= (uint)dstRect.z || id.y >= (uint)dstRect.w) return;
    AF3 c;
    FsrEasuF(c, id.xy, con0, con1, con2, con3);
    uOut[id.xy] = float4(c, 1);
}
#endif

#ifdef RCAS
#define FSR_RCAS_F 1
AF4 FsrRcasLoadF(ASU2 p) { return tIn.Load(int3(ASU2(p), 0)); }
void FsrRcasInputF(inout AF1 r, inout AF1 g, inout AF1 b) {}
#include "ffx_fsr1.h"

float4 PSRcas(float4 pos : SV_Position) : SV_Target
{
    AU2 ip = AU2(pos.xy - dstRect.xy);
    AF3 c;
    FsrRcasF(c.r, c.g, c.b, ip, rcasCon);
    return float4(c, 1);
}
#endif
