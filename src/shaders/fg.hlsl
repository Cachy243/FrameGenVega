// FrameGen Vega - shaders de generacion de frames (D3D11, cs_5_0)
// Estimacion de movimiento bilateral jerarquica + warp con manejo de oclusion.
// Pensado para GPUs integradas: todo el movimiento se calcula a 1/4 o 1/2 de resolucion.

cbuffer CB : register(b0)
{
    float2 gSize;        // tamano (px) de la textura que se escribe
    float2 gInvSize;
    float2 gPrevSize;    // tamano del nivel anterior (mas grueso) del campo de movimiento
    float  gLevelScale;  // px de resolucion completa por px de este nivel
    float  gT;           // posicion temporal del frame generado (0..1)
    float  gRadius;      // radio de busqueda (nivel grueso)
    float  gLambda;      // penalizacion de suavidad
    float  gZeroBias;    // < 1 favorece el vector cero (HUD estatico)
    float  gOcclThresh;  // umbral de diferencia de color para oclusion
    float2 gFullSize;
    float2 gInvFullSize;
};

SamplerState sLin : register(s0);

// ---------------------------------------------------------------------------
// Piramide de luminancia
// ---------------------------------------------------------------------------
Texture2D<float4> tColor : register(t0);
Texture2D<float>  tLumIn : register(t0);
RWTexture2D<float> uLum  : register(u0);

[numthreads(8, 8, 1)]
void CSLuma(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= (uint)gSize.x || id.y >= (uint)gSize.y) return;
    // muestra bilineal en el centro del bloque 2x2 = promedio de 4 texeles
    float2 uv = (float2(id.xy) * 2.0 + 1.0) * gInvFullSize;
    float3 c = tColor.SampleLevel(sLin, uv, 0).rgb;
    uLum[id.xy] = dot(c, float3(0.299, 0.587, 0.114));
}

[numthreads(8, 8, 1)]
void CSDown(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= (uint)gSize.x || id.y >= (uint)gSize.y) return;
    // gPrevSize = tamano del nivel de entrada (mas fino)
    float2 uv = (float2(id.xy) * 2.0 + 1.0) / gPrevSize;
    uLum[id.xy] = tLumIn.SampleLevel(sLin, uv, 0);
}

// ---------------------------------------------------------------------------
// Deteccion de frames duplicados (max |A-B| en un nivel de la piramide)
// ---------------------------------------------------------------------------
Texture2D<float> tLA : register(t0);
Texture2D<float> tLB : register(t1);
RWByteAddressBuffer uDiff : register(u0);

[numthreads(8, 8, 1)]
void CSDiff(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= (uint)gSize.x || id.y >= (uint)gSize.y) return;
    float d = abs(tLA[id.xy] - tLB[id.xy]);
    uint q = (uint)(saturate(d) * 65535.0);
    uint dummy;
    uDiff.InterlockedMax(0, q, dummy);
    uDiff.InterlockedAdd(4, q, dummy);
}

// ---------------------------------------------------------------------------
// Estimacion de movimiento bilateral (simetrica respecto al frame intermedio)
// v = desplazamiento A->B en px del nivel actual; A se lee en p - v/2, B en p + v/2
// ---------------------------------------------------------------------------
Texture2D<float4> tMPrev : register(t2);
RWTexture2D<float4> uMotion : register(u0);

float PatchCost(float2 p, float2 v)
{
    // diferencia de parches 3x3 sin la media (ZSAD): tolera cambios de brillo/iluminacion
    float2 pa = (p - 0.5 * v) * gInvSize;
    float2 pb = (p + 0.5 * v) * gInvSize;
    float a[9], b[9];
    float ma = 0, mb = 0;
    [unroll] for (int y = 0; y < 3; y++)
    {
        [unroll] for (int x = 0; x < 3; x++)
        {
            float2 o = float2(x - 1, y - 1) * gInvSize;
            a[y * 3 + x] = tLA.SampleLevel(sLin, pa + o, 0);
            b[y * 3 + x] = tLB.SampleLevel(sLin, pb + o, 0);
            ma += a[y * 3 + x];
            mb += b[y * 3 + x];
        }
    }
    ma *= (1.0 / 9.0);
    mb *= (1.0 / 9.0);
    float c = 0;
    [unroll] for (int i = 0; i < 9; i++) c += abs((a[i] - ma) - (b[i] - mb));
    return c * (1.0 / 9.0) + 0.25 * abs(ma - mb);
}

[numthreads(8, 8, 1)]
void CSMotionCoarse(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= (uint)gSize.x || id.y >= (uint)gSize.y) return;
    float2 p = float2(id.xy) + 0.5;
    float best = PatchCost(p, float2(0, 0)) * gZeroBias;
    float2 bv = float2(0, 0);
    int R = (int)gRadius;
    for (int dy = -R; dy <= R; dy++)
    {
        for (int dx = -R; dx <= R; dx++)
        {
            float2 v = float2(dx, dy);
            float c = PatchCost(p, v) + gLambda * length(v) * 0.25;
            if (c < best) { best = c; bv = v; }
        }
    }
    uMotion[id.xy] = float4(bv * gLevelScale, best, 1);
}

// Refinamiento: predictores del nivel grueso + busqueda local en 2 pasos (1 px y 0.5 px)
[numthreads(8, 8, 1)]
void CSMotionRefine(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= (uint)gSize.x || id.y >= (uint)gSize.y) return;
    float2 p = float2(id.xy) + 0.5;
    float invScale = 1.0 / gLevelScale;

    // predictor central (bilineal) y los 4 vecinos del nivel grueso
    float2 uvPrev = p / gSize;
    float2 pc = uvPrev * gPrevSize;
    int2 ic = int2(floor(pc));
    int2 maxc = int2(gPrevSize) - 1;
    float2 preds[5];
    preds[0] = tMPrev.SampleLevel(sLin, uvPrev, 0).xy;
    preds[1] = tMPrev[clamp(ic + int2(-1, 0), int2(0, 0), maxc)].xy;
    preds[2] = tMPrev[clamp(ic + int2( 1, 0), int2(0, 0), maxc)].xy;
    preds[3] = tMPrev[clamp(ic + int2( 0,-1), int2(0, 0), maxc)].xy;
    preds[4] = tMPrev[clamp(ic + int2( 0, 1), int2(0, 0), maxc)].xy;

    float2 base = preds[0] * invScale;
    float best = PatchCost(p, float2(0, 0)) * gZeroBias + gLambda * length(base) * 0.25;
    float2 bv = float2(0, 0);
    [unroll] for (int i = 0; i < 5; i++)
    {
        float2 v = preds[i] * invScale;
        float c = PatchCost(p, v) + gLambda * length(v - base) * 0.25;
        if (c < best) { best = c; bv = v; }
    }

    // busqueda local paso 1, 0.5 y (en el nivel final) 0.25 px del nivel actual
    float step = 1.0;
    int rings = (int)gRadius;
    [loop] for (int s = 0; s < rings; s++)
    {
        float2 center = bv;
        [unroll] for (int y = -1; y <= 1; y++)
        {
            [unroll] for (int x = -1; x <= 1; x++)
            {
                if (x == 0 && y == 0) continue;
                float2 v = center + float2(x, y) * step;
                float c = PatchCost(p, v) + gLambda * length(v - base) * 0.25;
                if (c < best) { best = c; bv = v; }
            }
        }
        step *= 0.5;
    }
    uMotion[id.xy] = float4(bv * gLevelScale, best, 1);
}

// Filtro de mediana 3x3 del campo de movimiento grueso: elimina vectores sueltos erroneos
float Med9(float v0, float v1, float v2, float v3, float v4, float v5, float v6, float v7, float v8)
{
    // red de ordenamiento clasica de 19 comparaciones (opt_med9)
#define SRT(a, b) { float lo = min(a, b); b = max(a, b); a = lo; }
    SRT(v1, v2); SRT(v4, v5); SRT(v7, v8); SRT(v0, v1); SRT(v3, v4); SRT(v6, v7);
    SRT(v1, v2); SRT(v4, v5); SRT(v7, v8); SRT(v0, v3); SRT(v5, v8); SRT(v4, v7);
    SRT(v3, v6); SRT(v1, v4); SRT(v2, v5); SRT(v4, v7); SRT(v4, v2); SRT(v6, v4);
    SRT(v4, v2);
#undef SRT
    return v4;
}

[numthreads(8, 8, 1)]
void CSMedian(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= (uint)gSize.x || id.y >= (uint)gSize.y) return;
    int2 mx = int2(gSize) - 1;
    float4 m[9];
    [unroll] for (int i = 0; i < 9; i++)
        m[i] = tMPrev[clamp(int2(id.xy) + int2(i % 3 - 1, i / 3 - 1), int2(0, 0), mx)];
    float vx = Med9(m[0].x, m[1].x, m[2].x, m[3].x, m[4].x, m[5].x, m[6].x, m[7].x, m[8].x);
    float vy = Med9(m[0].y, m[1].y, m[2].y, m[3].y, m[4].y, m[5].y, m[6].y, m[7].y, m[8].y);
    uMotion[id.xy] = float4(vx, vy, m[4].z, 1);
}

// ---------------------------------------------------------------------------
// Warp: genera el frame intermedio en t a resolucion completa
// ---------------------------------------------------------------------------
Texture2D<float4> tA : register(t0);
Texture2D<float4> tB : register(t1);
Texture2D<float4> tM : register(t2);
RWTexture2D<float4> uOut : register(u0);

[numthreads(8, 8, 1)]
void CSWarp(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= (uint)gSize.x || id.y >= (uint)gSize.y) return;
    float2 pix = float2(id.xy) + 0.5;
    float t = gT;

    // gPrevSize = tamano del campo de movimiento
    float2 uvM = pix * gInvFullSize;
    float2 pm = uvM * gPrevSize - 0.5;
    int2 i0 = int2(floor(pm));
    int2 maxm = int2(gPrevSize) - 1;

    // candidatos: bilineal, los 4 texeles vecinos y 4 lejanos (+-4 texeles) para tener vectores
    // de las dos capas (objeto y fondo) cerca de los bordes
    float2 cands[9];
    float  costs[9];
    float4 mb = tM.SampleLevel(sLin, uvM, 0);
    cands[0] = mb.xy; costs[0] = mb.z;
    [unroll] for (int k = 0; k < 8; k++)
    {
        int2 o = k < 4 ? int2(k & 1, k >> 1) : (k == 4 ? int2(-4, 0) : k == 5 ? int2(5, 0) : k == 6 ? int2(0, -4) : int2(0, 5));
        float4 m = tM[clamp(i0 + o, int2(0, 0), maxm)];
        cands[k + 1] = m.xy; costs[k + 1] = m.z;
    }

    // elige el candidato cuyo warp es mas consistente entre A y B
    float bestD = 1e9;
    float3 bestA = 0, bestB = 0;
    float bestCost = 0;
    [unroll] for (int j = 0; j < 9; j++)
    {
        float2 v = cands[j];
        float3 ca = tA.SampleLevel(sLin, (pix - t * v) * gInvFullSize, 0).rgb;
        float3 cb = tB.SampleLevel(sLin, (pix + (1.0 - t) * v) * gInvFullSize, 0).rgb;
        float d = dot(abs(ca - cb), float3(0.333, 0.334, 0.333));
        if (j == 0) d *= 0.9; // pequena preferencia por el vector suavizado
        if (d < bestD) { bestD = d; bestA = ca; bestB = cb; bestCost = costs[j]; }
    }

    // oclusion / mala coincidencia: usa el frame mas cercano en el tiempo en vez de mezclar (evita fantasmas)
    float k1 = saturate((bestD - gOcclThresh) / gOcclThresh);
    float k2 = saturate((bestCost - 0.06) / 0.06);
    float occK = max(k1, k2);
    float wNear = t < 0.5 ? 0.0 : 1.0;
    float w = lerp(t, wNear, occK);
    float3 c = lerp(bestA, bestB, w);
    uOut[id.xy] = float4(c, 1);
}

// ---------------------------------------------------------------------------
// Presentacion: triangulo de pantalla completa + copia bilineal
// ---------------------------------------------------------------------------
cbuffer CBP : register(b1)
{
    uint4  con0;
    uint4  con1;
    uint4  con2;
    uint4  con3;
    uint4  rcasCon;
    float4 dstRect;   // xy = offset en el backbuffer, zw = tamano
};

struct VSOut { float4 pos : SV_Position; };

VSOut VSFull(uint vid : SV_VertexID)
{
    VSOut o;
    float2 uv = float2((vid << 1) & 2, vid & 2);
    o.pos = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}

Texture2D<float4> tSrc : register(t0);

float4 PSCopy(VSOut i) : SV_Target
{
    float2 uv = (i.pos.xy - dstRect.xy) / dstRect.zw;
    return float4(tSrc.SampleLevel(sLin, uv, 0).rgb, 1);
}
