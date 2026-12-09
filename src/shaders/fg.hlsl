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
    float2 pa = (p - 0.5 * v) * gInvSize;
    float2 pb = (p + 0.5 * v) * gInvSize;
    float c = 0;
    [unroll] for (int y = -1; y <= 1; y++)
    {
        [unroll] for (int x = -1; x <= 1; x++)
        {
            float2 o = float2(x, y) * gInvSize;
            c += abs(tLA.SampleLevel(sLin, pa + o, 0) - tLB.SampleLevel(sLin, pb + o, 0));
        }
    }
    return c * (1.0 / 9.0);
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
    float2 preds[6];
    preds[0] = tMPrev.SampleLevel(sLin, uvPrev, 0).xy;
    preds[1] = tMPrev[clamp(ic + int2(-1, 0), int2(0, 0), maxc)].xy;
    preds[2] = tMPrev[clamp(ic + int2( 1, 0), int2(0, 0), maxc)].xy;
    preds[3] = tMPrev[clamp(ic + int2( 0,-1), int2(0, 0), maxc)].xy;
    preds[4] = tMPrev[clamp(ic + int2( 0, 1), int2(0, 0), maxc)].xy;
    preds[5] = tMPrev[clamp(ic, int2(0, 0), maxc)].xy;

    float2 base = preds[0] * invScale;
    float best = PatchCost(p, float2(0, 0)) * gZeroBias + gLambda * length(base) * 0.25;
    float2 bv = float2(0, 0);
    [unroll] for (int i = 0; i < 6; i++)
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

// Refinamiento subpixel Lucas-Kanade (1 iteracion) a 1/2 de resolucion.
// Corrige el error de +-1..2 px que deja la busqueda por bloques en niveles gruesos.
[numthreads(8, 8, 1)]
void CSMotionLK(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= (uint)gSize.x || id.y >= (uint)gSize.y) return;
    float2 p = float2(id.xy) + 0.5;
    float4 m = tMPrev.SampleLevel(sLin, p / gSize, 0);
    float2 vl = m.xy / gLevelScale;
    float2 pa = (p - 0.5 * vl) * gInvSize;
    float2 pb = (p + 0.5 * vl) * gInvSize;
    float a[25], b[25];
    [unroll] for (int yy = 0; yy < 5; yy++)
    {
        [unroll] for (int xx = 0; xx < 5; xx++)
        {
            float2 o = float2(xx - 2, yy - 2) * gInvSize;
            a[yy * 5 + xx] = tLA.SampleLevel(sLin, pa + o, 0);
            b[yy * 5 + xx] = tLB.SampleLevel(sLin, pb + o, 0);
        }
    }
    float hxx = 0, hxy = 0, hyy = 0, bx = 0, by = 0;
    float c0 = 0;
    [unroll] for (int y2 = 1; y2 < 4; y2++)
    {
        [unroll] for (int x2 = 1; x2 < 4; x2++)
        {
            int c = y2 * 5 + x2;
            float gx = 0.25 * ((a[c + 1] - a[c - 1]) + (b[c + 1] - b[c - 1]));
            float gy = 0.25 * ((a[c + 5] - a[c - 5]) + (b[c + 5] - b[c - 5]));
            float r = b[c] - a[c];
            hxx += gx * gx; hxy += gx * gy; hyy += gy * gy;
            bx += gx * r; by += gy * r;
            c0 += abs(r);
        }
    }
    float det = hxx * hyy - hxy * hxy;
    float2 dv = float2(0, 0);
    if (det > 1e-7 && (hxx + hyy) > 1e-4)
    {
        dv.x = -(hyy * bx - hxy * by) / det;
        dv.y = -(hxx * by - hxy * bx) / det;
        if (dot(dv, dv) > 2.25) dv = float2(0, 0); // fuera de rango: no confiar
    }
    // no mover el vector cero de zonas estaticas (HUD)
    if (dot(vl, vl) < 1e-6 && dot(dv, dv) < 0.0625) dv = float2(0, 0);
    // aceptar la correccion solo si de verdad mejora la coincidencia
    if (dv.x != 0 || dv.y != 0)
    {
        float2 v2 = vl + dv;
        float2 pa2 = (p - 0.5 * v2) * gInvSize;
        float2 pb2 = (p + 0.5 * v2) * gInvSize;
        float c1 = 0;
        [unroll] for (int y3 = -1; y3 <= 1; y3++)
        {
            [unroll] for (int x3 = -1; x3 <= 1; x3++)
            {
                float2 o3 = float2(x3, y3) * gInvSize;
                c1 += abs(tLB.SampleLevel(sLin, pb2 + o3, 0) - tLA.SampleLevel(sLin, pa2 + o3, 0));
            }
        }
        if (c1 >= c0) dv = float2(0, 0);
    }
    uMotion[id.xy] = float4((vl + dv) * gLevelScale, m.z, 1);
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

    float2 cands[5];
    float  costs[5];
    float4 mb = tM.SampleLevel(sLin, uvM, 0);
    cands[0] = mb.xy; costs[0] = mb.z;
    [unroll] for (int k = 0; k < 4; k++)
    {
        int2 o = int2(k & 1, k >> 1);
        float4 m = tM[clamp(i0 + o, int2(0, 0), maxm)];
        cands[k + 1] = m.xy; costs[k + 1] = m.z;
    }

    // elige el candidato cuyo warp es mas consistente entre A y B
    float bestD = 1e9;
    float3 bestA = 0, bestB = 0;
    float bestCost = 0;
    float2 bestV = 0;
    [unroll] for (int j = 0; j < 5; j++)
    {
        float2 v = cands[j];
        float3 ca = tA.SampleLevel(sLin, (pix - t * v) * gInvFullSize, 0).rgb;
        float3 cb = tB.SampleLevel(sLin, (pix + (1.0 - t) * v) * gInvFullSize, 0).rgb;
        float d = dot(abs(ca - cb), float3(0.333, 0.334, 0.333));
        if (j == 0) d *= 0.9; // pequena preferencia por el vector suavizado
        if (d < bestD) { bestD = d; bestA = ca; bestB = cb; bestCost = costs[j]; bestV = v; }
    }

    // oclusion / mala coincidencia
    float k1 = saturate((bestD - gOcclThresh) / gOcclThresh);
    float k2 = saturate((bestCost - 0.06) / 0.06);
    float occK = max(k1, k2);
    float wNear = t < 0.5 ? 0.0 : 1.0;
    if (occK > 0.0)
    {
        // busca el vector de la "otra capa" (objeto que tapa / fondo) alrededor
        float2 vo = bestV;
        float far = 0;
        [unroll] for (int q = 0; q < 8; q++)
        {
            int2 off = int2(q == 0 ? -4 : q == 1 ? 4 : q == 4 ? -3 : q == 5 ? 3 : q == 6 ? -3 : q == 7 ? 3 : 0,
                            q == 2 ? -4 : q == 3 ? 4 : q == 4 ? -3 : q == 5 ? -3 : q == 6 ? 3 : q == 7 ? 3 : 0);
            float2 vv = tM[clamp(i0 + off, int2(0, 0), maxm)].xy;
            float dd = dot(vv - bestV, vv - bestV);
            if (dd > far) { far = dd; vo = vv; }
        }
        [unroll] for (int kk = 0; kk < 5; kk++)
        {
            float dd2 = dot(cands[kk] - bestV, cands[kk] - bestV);
            if (dd2 > far) { far = dd2; vo = cands[kk]; }
        }
        if (far > 1.0)
        {
            float2 pa = pix - t * bestV;
            float2 pb = pix + (1.0 - t) * bestV;
            // si la muestra de B pertenece a la otra capa, existe en A desplazada por vo
            float3 aOfB = tA.SampleLevel(sLin, (pb - vo) * gInvFullSize, 0).rgb;
            float3 bOfA = tB.SampleLevel(sLin, (pa + vo) * gInvFullSize, 0).rgb;
            float eB = dot(abs(bestB - aOfB), float3(0.333, 0.334, 0.333)); // pequeno: B esta tapado -> usar A
            float eA = dot(abs(bestA - bOfA), float3(0.333, 0.334, 0.333)); // pequeno: A esta tapado -> usar B
            wNear = saturate(0.5 + (eB - eA) * 8.0);
        }
    }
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
