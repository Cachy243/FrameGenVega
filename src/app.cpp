// FrameGen Vega - generacion de frames estilo Lossless Scaling para GPUs integradas (AMD Vega 8, Ryzen 7 5875U)
// Captura: DXGI Desktop Duplication. Generacion: flujo optico bilateral jerarquico en compute shaders D3D11.
// Escalado: AMD FidelityFX FSR 1 (EASU + RCAS). Licencia del codigo propio: MIT.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#include <windows.h>
#include <commctrl.h>
#include <d3d11.h>
#include <dxgi1_5.h>
#include <d2d1.h>
#include <dwrite.h>
#include <dwmapi.h>
#include <wincodec.h>
#include <shlobj.h>
#include <shellapi.h>
#include <wrl/client.h>
#include <cstdio>
#include <cstdarg>
#include <cstring>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>
#include <thread>
#include <atomic>
#include <mutex>
#include <memory>
#include <algorithm>

#include "shaders_gen.h"

#define A_CPU 1
#include "ffx_a.h"
#include "ffx_fsr1.h"

using Microsoft::WRL::ComPtr;

#ifdef _MSC_VER
#pragma comment(linker, "\"/manifestdependency:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")
#endif

#ifndef WDA_EXCLUDEFROMCAPTURE
#define WDA_EXCLUDEFROMCAPTURE 0x00000011
#endif
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

static const char* kVersion = "1.0";

// ============================================================================
// Utilidades: log, tiempo, rutas
// ============================================================================
static std::mutex g_logMx;
static FILE* g_logFile = nullptr;

static std::wstring AppDataDir()
{
    wchar_t buf[MAX_PATH] = {};
    std::wstring dir;
    if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_APPDATA, nullptr, 0, buf))) dir = std::wstring(buf) + L"\\FrameGenVega";
    else dir = L".";
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir;
}

static void LogOpen(const std::wstring& path)
{
    std::lock_guard<std::mutex> lk(g_logMx);
    if (g_logFile) fclose(g_logFile);
    g_logFile = _wfopen(path.c_str(), L"w");
}

static void Log(const char* fmt, ...)
{
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    SYSTEMTIME st;
    GetLocalTime(&st);
    std::lock_guard<std::mutex> lk(g_logMx);
    if (g_logFile)
    {
        fprintf(g_logFile, "[%02d:%02d:%02d.%03d] %s\n", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, buf);
        fflush(g_logFile);
    }
    OutputDebugStringA(buf);
    OutputDebugStringA("\n");
}

static int64_t QpcNow() { LARGE_INTEGER v; QueryPerformanceCounter(&v); return v.QuadPart; }
static int64_t QpcFreq() { static int64_t f = [] { LARGE_INTEGER v; QueryPerformanceFrequency(&v); return v.QuadPart; }(); return f; }
static double QpcToMs(int64_t d) { return (double)d * 1000.0 / (double)QpcFreq(); }
static int64_t MsToQpc(double ms) { return (int64_t)(ms * (double)QpcFreq() / 1000.0); }

static std::wstring Widen(const std::string& s)
{
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring w(n, 0);
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &w[0], n);
    return w;
}

static float HalfToFloat(uint16_t h)
{
    uint32_t s = (h >> 15) & 1, e = (h >> 10) & 0x1f, m = h & 0x3ff, f;
    if (e == 0)
    {
        if (m == 0) f = s << 31;
        else
        {
            int ee = 127 - 15 + 1;
            while (!(m & 0x400)) { m <<= 1; ee--; }
            m &= 0x3ff;
            f = (s << 31) | ((uint32_t)ee << 23) | (m << 13);
        }
    }
    else if (e == 31) f = (s << 31) | 0x7f800000 | (m << 13);
    else f = (s << 31) | ((e - 15 + 127) << 23) | (m << 13);
    float r;
    memcpy(&r, &f, 4);
    return r;
}

// ============================================================================
// Configuracion
// ============================================================================
struct Config
{
    int mode = 1;       // 0 = x2 fijo, 1 = adaptativo
    int targetFps = 0;  // 0 = frecuencia de la pantalla
    int quality = 0;    // 0 = rendimiento (Vega 8), 1 = calidad
    int scale = 0;      // 0 = apagado, 1 = FSR 1, 2 = bilineal
    int sharp = 5;      // 0..10
    int showFps = 1;
};

static std::mutex g_cfgMx;
static Config g_cfg;

static Config GetCfg() { std::lock_guard<std::mutex> lk(g_cfgMx); return g_cfg; }
static void SetCfg(const Config& c) { std::lock_guard<std::mutex> lk(g_cfgMx); g_cfg = c; }

static std::wstring CfgPath() { return AppDataDir() + L"\\config.ini"; }

static void LoadCfg()
{
    std::wstring p = CfgPath();
    Config c;
    c.mode = GetPrivateProfileIntW(L"fg", L"mode", c.mode, p.c_str());
    c.targetFps = GetPrivateProfileIntW(L"fg", L"targetFps", c.targetFps, p.c_str());
    c.quality = GetPrivateProfileIntW(L"fg", L"quality", c.quality, p.c_str());
    c.scale = GetPrivateProfileIntW(L"fg", L"scale", c.scale, p.c_str());
    c.sharp = GetPrivateProfileIntW(L"fg", L"sharp", c.sharp, p.c_str());
    c.showFps = GetPrivateProfileIntW(L"fg", L"showFps", c.showFps, p.c_str());
    c.mode = std::clamp(c.mode, 0, 1);
    c.quality = std::clamp(c.quality, 0, 2);
    c.scale = std::clamp(c.scale, 0, 2);
    c.sharp = std::clamp(c.sharp, 0, 10);
    SetCfg(c);
}

static void SaveCfg()
{
    Config c = GetCfg();
    std::wstring p = CfgPath();
    auto W = [&](const wchar_t* k, int v) { wchar_t b[32]; swprintf(b, 32, L"%d", v); WritePrivateProfileStringW(L"fg", k, b, p.c_str()); };
    W(L"mode", c.mode); W(L"targetFps", c.targetFps); W(L"quality", c.quality);
    W(L"scale", c.scale); W(L"sharp", c.sharp); W(L"showFps", c.showFps);
}

// ============================================================================
// Motor GPU
// ============================================================================
struct Tex
{
    ComPtr<ID3D11Texture2D> t;
    ComPtr<ID3D11ShaderResourceView> srv;
    ComPtr<ID3D11UnorderedAccessView> uav;
    int w = 0, h = 0;
    DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
};

static bool MakeTex(ID3D11Device* dev, Tex& tx, int w, int h, DXGI_FORMAT fmt, bool uav)
{
    if (tx.t && tx.w == w && tx.h == h && tx.fmt == fmt) return true;
    tx = Tex();
    D3D11_TEXTURE2D_DESC d = {};
    d.Width = (UINT)std::max(1, w);
    d.Height = (UINT)std::max(1, h);
    d.MipLevels = 1;
    d.ArraySize = 1;
    d.Format = fmt;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE | (uav ? D3D11_BIND_UNORDERED_ACCESS : 0);
    if (FAILED(dev->CreateTexture2D(&d, nullptr, &tx.t))) { Log("CreateTexture2D %dx%d fmt %d fallo", w, h, (int)fmt); return false; }
    if (FAILED(dev->CreateShaderResourceView(tx.t.Get(), nullptr, &tx.srv))) return false;
    if (uav && FAILED(dev->CreateUnorderedAccessView(tx.t.Get(), nullptr, &tx.uav))) return false;
    tx.w = w; tx.h = h; tx.fmt = fmt;
    return true;
}

struct CBData
{
    float size[2], invSize[2], prevSize[2];
    float levelScale, t, radius, lambda, zeroBias, occl;
    float fullSize[2], invFull[2];
};
static_assert(sizeof(CBData) == 64, "CB");

struct CBPData
{
    uint32_t con0[4], con1[4], con2[4], con3[4], rcas[4];
    float dst[4];
};
static_assert(sizeof(CBPData) == 96, "CBP");

struct Slot
{
    Tex color;      // BGRA8 (copia del escritorio)
    Tex lum[4];     // 1/2, 1/4, 1/8, 1/16
    uint64_t seq = 0;
    int64_t ts = 0;
};

class Engine
{
public:
    static const int kSlots = 6;
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    bool warp = false;
    ComPtr<ID3D11ComputeShader> csLuma, csDown, csDiff, csCoarse, csRefine, csMed, csWarp, csEasu;
    ComPtr<ID3D11VertexShader> vsFull;
    ComPtr<ID3D11PixelShader> psCopy, psRcas;
    ComPtr<ID3D11SamplerState> samp;
    ComPtr<ID3D11Buffer> cb, cbp;
    ComPtr<ID3D11Buffer> diffBuf, diffStage;
    ComPtr<ID3D11UnorderedAccessView> diffUav;
    bool diffPending = false;
    Slot slots[kSlots];
    int srcW = 0, srcH = 0;
    int lw[4] = {}, lh[4] = {};
    Tex motion[4];
    Tex motionMed;  // campo grueso filtrado con mediana
    Tex gen, easu;
    int finalMotion = 1;
    int mA = -1, mB = -1;
    uint64_t mSeqA = 0, mSeqB = 0;
    int mQuality = -1;
    // tiempos GPU
    struct QSet { ComPtr<ID3D11Query> dis, t0, t1; bool used = false; };
    QSet qs[4];
    int qIdx = 0;
    double gpuMs = 0;
    int motionCount = 0, warpCount = 0;

    bool Init(IDXGIAdapter* adapter, bool forceWarp)
    {
        UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
        D3D_FEATURE_LEVEL fls[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
        D3D_FEATURE_LEVEL got;
        HRESULT hr = E_FAIL;
        if (!forceWarp)
        {
            hr = D3D11CreateDevice(adapter, adapter ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE, nullptr, flags, fls, 2, D3D11_SDK_VERSION, &dev, &got, &ctx);
            if (FAILED(hr)) hr = D3D11CreateDevice(adapter, adapter ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE, nullptr, flags, fls + 1, 1, D3D11_SDK_VERSION, &dev, &got, &ctx);
        }
        if (FAILED(hr))
        {
            hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, flags, fls, 2, D3D11_SDK_VERSION, &dev, &got, &ctx);
            warp = SUCCEEDED(hr);
        }
        if (FAILED(hr)) { Log("D3D11CreateDevice fallo hr=0x%08x", (unsigned)hr); return false; }
        ComPtr<IDXGIDevice> dxd;
        if (SUCCEEDED(dev.As(&dxd)))
        {
            ComPtr<IDXGIAdapter> ad;
            dxd->GetAdapter(&ad);
            DXGI_ADAPTER_DESC ds;
            if (ad && SUCCEEDED(ad->GetDesc(&ds))) Log("GPU: %ls (VRAM dedicada %u MB, compartida %u MB) nivel 0x%x%s", ds.Description,
                (unsigned)(ds.DedicatedVideoMemory >> 20), (unsigned)(ds.SharedSystemMemory >> 20), (unsigned)got, warp ? " [WARP]" : "");
            ComPtr<IDXGIDevice1> d1;
            if (SUCCEEDED(dev.As(&d1))) d1->SetMaximumFrameLatency(1);
            HRESULT hp = dxd->SetGPUThreadPriority(7);
            if (FAILED(hp)) Log("Prioridad GPU alta no disponible (0x%08x)", (unsigned)hp);
        }
#define MKCS(var, name) if (FAILED(dev->CreateComputeShader(name, sizeof(name), nullptr, &var))) { Log("shader " #name " fallo"); return false; }
        MKCS(csLuma, g_CSLuma);
        MKCS(csDown, g_CSDown);
        MKCS(csDiff, g_CSDiff);
        MKCS(csCoarse, g_CSMotionCoarse);
        MKCS(csRefine, g_CSMotionRefine);
        MKCS(csMed, g_CSMedian);
        MKCS(csWarp, g_CSWarp);
        MKCS(csEasu, g_CSEasu);
#undef MKCS
        if (FAILED(dev->CreateVertexShader(g_VSFull, sizeof(g_VSFull), nullptr, &vsFull))) return false;
        if (FAILED(dev->CreatePixelShader(g_PSCopy, sizeof(g_PSCopy), nullptr, &psCopy))) return false;
        if (FAILED(dev->CreatePixelShader(g_PSRcas, sizeof(g_PSRcas), nullptr, &psRcas))) return false;

        D3D11_SAMPLER_DESC sd = {};
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.MaxLOD = D3D11_FLOAT32_MAX;
        if (FAILED(dev->CreateSamplerState(&sd, &samp))) return false;

        D3D11_BUFFER_DESC bd = {};
        bd.ByteWidth = sizeof(CBData);
        bd.Usage = D3D11_USAGE_DYNAMIC;
        bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (FAILED(dev->CreateBuffer(&bd, nullptr, &cb))) return false;
        bd.ByteWidth = sizeof(CBPData);
        if (FAILED(dev->CreateBuffer(&bd, nullptr, &cbp))) return false;

        D3D11_BUFFER_DESC db = {};
        db.ByteWidth = 16;
        db.Usage = D3D11_USAGE_DEFAULT;
        db.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
        db.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
        if (FAILED(dev->CreateBuffer(&db, nullptr, &diffBuf))) return false;
        D3D11_UNORDERED_ACCESS_VIEW_DESC ud = {};
        ud.Format = DXGI_FORMAT_R32_TYPELESS;
        ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
        ud.Buffer.NumElements = 4;
        ud.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
        if (FAILED(dev->CreateUnorderedAccessView(diffBuf.Get(), &ud, &diffUav))) return false;
        D3D11_BUFFER_DESC sb = {};
        sb.ByteWidth = 16;
        sb.Usage = D3D11_USAGE_STAGING;
        sb.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(dev->CreateBuffer(&sb, nullptr, &diffStage))) return false;

        for (auto& q : qs)
        {
            D3D11_QUERY_DESC qd = { D3D11_QUERY_TIMESTAMP_DISJOINT, 0 };
            dev->CreateQuery(&qd, &q.dis);
            qd.Query = D3D11_QUERY_TIMESTAMP;
            dev->CreateQuery(&qd, &q.t0);
            dev->CreateQuery(&qd, &q.t1);
        }
        return true;
    }

    bool EnsureSource(int w, int h)
    {
        if (w == srcW && h == srcH && slots[0].color.t) return true;
        srcW = w; srcH = h;
        for (int k = 0; k < 4; k++)
        {
            lw[k] = std::max(1, w >> (k + 1));
            lh[k] = std::max(1, h >> (k + 1));
        }
        for (auto& s : slots)
        {
            if (!MakeTex(dev.Get(), s.color, w, h, DXGI_FORMAT_B8G8R8A8_UNORM, false)) return false;
            for (int k = 0; k < 4; k++) if (!MakeTex(dev.Get(), s.lum[k], lw[k], lh[k], DXGI_FORMAT_R16_FLOAT, true)) return false;
            s.seq = 0;
        }
        for (int k = 0; k < 4; k++) if (!MakeTex(dev.Get(), motion[k], lw[k], lh[k], DXGI_FORMAT_R16G16B16A16_FLOAT, true)) return false;
        if (!MakeTex(dev.Get(), motionMed, lw[3], lh[3], DXGI_FORMAT_R16G16B16A16_FLOAT, true)) return false;
        if (!MakeTex(dev.Get(), gen, w, h, DXGI_FORMAT_R8G8B8A8_UNORM, true)) return false;
        mA = mB = -1;
        Log("Fuente %dx%d, movimiento final a %dx%d", w, h, lw[1], lh[1]);
        return true;
    }

    void SetCB(const CBData& d)
    {
        D3D11_MAPPED_SUBRESOURCE m;
        if (SUCCEEDED(ctx->Map(cb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) { memcpy(m.pData, &d, sizeof(d)); ctx->Unmap(cb.Get(), 0); }
    }
    void SetCBP(const CBPData& d)
    {
        D3D11_MAPPED_SUBRESOURCE m;
        if (SUCCEEDED(ctx->Map(cbp.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) { memcpy(m.pData, &d, sizeof(d)); ctx->Unmap(cbp.Get(), 0); }
    }

    void Run(ID3D11ComputeShader* cs, std::initializer_list<ID3D11ShaderResourceView*> srvs, ID3D11UnorderedAccessView* uav, int w, int h)
    {
        ID3D11ShaderResourceView* s[3] = {};
        int n = 0;
        for (auto v : srvs) { if (n < 3) s[n++] = v; }
        ctx->CSSetShader(cs, nullptr, 0);
        ctx->CSSetShaderResources(0, 3, s);
        ctx->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
        ID3D11Buffer* cbs[2] = { cb.Get(), cbp.Get() };
        ctx->CSSetConstantBuffers(0, 2, cbs);
        ID3D11SamplerState* ss = samp.Get();
        ctx->CSSetSamplers(0, 1, &ss);
        ctx->Dispatch((UINT)((w + 7) / 8), (UINT)((h + 7) / 8), 1);
        ID3D11ShaderResourceView* ns[3] = {};
        ID3D11UnorderedAccessView* nu = nullptr;
        ctx->CSSetShaderResources(0, 3, ns);
        ctx->CSSetUnorderedAccessViews(0, 1, &nu, nullptr);
    }

    static CBData MkCB(int w, int h)
    {
        CBData d = {};
        d.size[0] = (float)w; d.size[1] = (float)h;
        d.invSize[0] = 1.0f / w; d.invSize[1] = 1.0f / h;
        return d;
    }

    void BuildPyramid(int si)
    {
        Slot& s = slots[si];
        CBData d = MkCB(lw[0], lh[0]);
        d.fullSize[0] = (float)srcW; d.fullSize[1] = (float)srcH;
        d.invFull[0] = 1.0f / srcW; d.invFull[1] = 1.0f / srcH;
        SetCB(d);
        Run(csLuma.Get(), { s.color.srv.Get() }, s.lum[0].uav.Get(), lw[0], lh[0]);
        for (int k = 1; k < 4; k++)
        {
            CBData e = MkCB(lw[k], lh[k]);
            e.prevSize[0] = (float)lw[k - 1]; e.prevSize[1] = (float)lh[k - 1];
            SetCB(e);
            Run(csDown.Get(), { s.lum[k - 1].srv.Get() }, s.lum[k].uav.Get(), lw[k], lh[k]);
        }
    }

    // Compara dos frames (nivel 1/4) para detectar duplicados. Resultado asincrono.
    void Diff(int a, int b)
    {
        UINT zero[4] = { 0, 0, 0, 0 };
        ctx->ClearUnorderedAccessViewUint(diffUav.Get(), zero);
        SetCB(MkCB(lw[1], lh[1]));
        Run(csDiff.Get(), { slots[a].lum[1].srv.Get(), slots[b].lum[1].srv.Get() }, diffUav.Get(), lw[1], lh[1]);
        ctx->CopyResource(diffStage.Get(), diffBuf.Get());
        ctx->Flush();
        diffPending = true;
    }
    // devuelve 1 listo, 0 no listo
    int DiffResult(uint32_t& maxq, uint32_t& sumq, bool wait)
    {
        if (!diffPending) return 0;
        D3D11_MAPPED_SUBRESOURCE m;
        for (;;)
        {
            HRESULT hr = ctx->Map(diffStage.Get(), 0, D3D11_MAP_READ, wait ? 0 : D3D11_MAP_FLAG_DO_NOT_WAIT, &m);
            if (hr == DXGI_ERROR_WAS_STILL_DRAWING) { if (!wait) return 0; continue; }
            if (FAILED(hr)) { diffPending = false; maxq = 65535; sumq = 0; return 1; }
            break;
        }
        uint32_t* p = (uint32_t*)m.pData;
        maxq = p[0]; sumq = p[1];
        ctx->Unmap(diffStage.Get(), 0);
        diffPending = false;
        return 1;
    }

    void ComputeMotion(int a, int b, int quality)
    {
        Slot& A = slots[a];
        Slot& B = slots[b];
        // nivel grueso 1/16
        CBData d = MkCB(lw[3], lh[3]);
        d.levelScale = 16.0f;
        d.radius = 5.0f;
        d.lambda = 0.004f;
        d.zeroBias = 0.85f;
        SetCB(d);
        Run(csCoarse.Get(), { A.lum[3].srv.Get(), B.lum[3].srv.Get() }, motion[3].uav.Get(), lw[3], lh[3]);
        // mediana 3x3: quita vectores sueltos erroneos antes de refinar
        Run(csMed.Get(), { nullptr, nullptr, motion[3].srv.Get() }, motionMed.uav.Get(), lw[3], lh[3]);
        int last = quality == 1 ? 0 : quality == 2 ? 2 : 1; // 0 = 1/4, 1 = calidad 1/2, 2 = ultra 1/8
        for (int k = 2; k >= last; k--)
        {
            CBData e = MkCB(lw[k], lh[k]);
            e.prevSize[0] = (float)lw[k + 1]; e.prevSize[1] = (float)lh[k + 1];
            e.levelScale = (float)(2 << k);
            e.radius = 2.0f; // anillos de busqueda: paso 1 y 0.5
            e.lambda = 0.004f;
            e.zeroBias = 0.85f;
            SetCB(e);
            ID3D11ShaderResourceView* prev = (k == 2) ? motionMed.srv.Get() : motion[k + 1].srv.Get();
            Run(csRefine.Get(), { A.lum[k].srv.Get(), B.lum[k].srv.Get(), prev }, motion[k].uav.Get(), lw[k], lh[k]);
        }
        finalMotion = last;
        mA = a; mB = b; mSeqA = A.seq; mSeqB = B.seq; mQuality = quality;
        motionCount++;
    }

    ID3D11ShaderResourceView* Interpolate(int a, int b, float t, int quality)
    {
        QSet& q = qs[qIdx];
        bool timing = !q.used && q.dis;
        if (timing) { ctx->Begin(q.dis.Get()); ctx->End(q.t0.Get()); }
        if (!(mA == a && mB == b && mSeqA == slots[a].seq && mSeqB == slots[b].seq && mQuality == quality)) ComputeMotion(a, b, quality);
        CBData d = MkCB(srcW, srcH);
        d.prevSize[0] = (float)motion[finalMotion].w; d.prevSize[1] = (float)motion[finalMotion].h;
        d.t = t;
        d.occl = 0.10f;
        d.fullSize[0] = (float)srcW; d.fullSize[1] = (float)srcH;
        d.invFull[0] = 1.0f / srcW; d.invFull[1] = 1.0f / srcH;
        SetCB(d);
        Run(csWarp.Get(), { slots[a].color.srv.Get(), slots[b].color.srv.Get(), motion[finalMotion].srv.Get() }, gen.uav.Get(), srcW, srcH);
        if (timing) { ctx->End(q.t1.Get()); ctx->End(q.dis.Get()); q.used = true; qIdx = (qIdx + 1) % 4; }
        warpCount++;
        return gen.srv.Get();
    }

    void PollTiming()
    {
        for (auto& q : qs)
        {
            if (!q.used) continue;
            D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj;
            if (ctx->GetData(q.dis.Get(), &dj, sizeof(dj), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) continue;
            UINT64 a = 0, b = 0;
            if (ctx->GetData(q.t0.Get(), &a, sizeof(a), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) continue;
            if (ctx->GetData(q.t1.Get(), &b, sizeof(b), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) continue;
            q.used = false;
            if (!dj.Disjoint && dj.Frequency) { double ms = (double)(b - a) * 1000.0 / (double)dj.Frequency; gpuMs = gpuMs * 0.9 + ms * 0.1; }
        }
    }

    // Dibuja src (sw x sh) en el rectangulo dst del render target, con escalado elegido
    void Draw(ID3D11ShaderResourceView* src, int sw, int sh, ID3D11RenderTargetView* rtv, int rtW, int rtH, RECT dst, int scaleMode, int sharp)
    {
        int dw = dst.right - dst.left, dh = dst.bottom - dst.top;
        if (dw <= 0 || dh <= 0) return;
        bool full = (dst.left == 0 && dst.top == 0 && dw == rtW && dh == rtH);
        if (!full) { float black[4] = { 0, 0, 0, 1 }; ctx->ClearRenderTargetView(rtv, black); }
        CBPData p = {};
        ID3D11ShaderResourceView* input = src;
        ID3D11PixelShader* ps = psCopy.Get();
        bool fsr = (scaleMode == 1);
        if (fsr)
        {
            if (dw != sw || dh != sh)
            {
                MakeTex(dev.Get(), easu, dw, dh, DXGI_FORMAT_R8G8B8A8_UNORM, true);
                FsrEasuCon(p.con0, p.con1, p.con2, p.con3, (AF1)sw, (AF1)sh, (AF1)sw, (AF1)sh, (AF1)dw, (AF1)dh);
                p.dst[0] = 0; p.dst[1] = 0; p.dst[2] = (float)dw; p.dst[3] = (float)dh;
                SetCBP(p);
                Run(csEasu.Get(), { src }, easu.uav.Get(), dw, dh);
                input = easu.srv.Get();
            }
            FsrRcasCon(p.rcas, (AF1)((10 - sharp) * 0.2f));
            ps = psRcas.Get();
        }
        p.dst[0] = (float)dst.left; p.dst[1] = (float)dst.top; p.dst[2] = (float)dw; p.dst[3] = (float)dh;
        SetCBP(p);
        D3D11_VIEWPORT vp = { (float)dst.left, (float)dst.top, (float)dw, (float)dh, 0, 1 };
        ctx->RSSetViewports(1, &vp);
        ctx->OMSetRenderTargets(1, &rtv, nullptr);
        ctx->IASetInputLayout(nullptr);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->VSSetShader(vsFull.Get(), nullptr, 0);
        ctx->PSSetShader(ps, nullptr, 0);
        ID3D11Buffer* cbs[2] = { cb.Get(), cbp.Get() };
        ctx->PSSetConstantBuffers(0, 2, cbs);
        ID3D11SamplerState* ss = samp.Get();
        ctx->PSSetSamplers(0, 1, &ss);
        ctx->PSSetShaderResources(0, 1, &input);
        ctx->Draw(3, 0);
        ID3D11ShaderResourceView* nul = nullptr;
        ctx->PSSetShaderResources(0, 1, &nul);
        ctx->OMSetRenderTargets(0, nullptr, nullptr);
    }
};

// ============================================================================
// Captura con DXGI Desktop Duplication
// ============================================================================
static bool RectsIntersect(const RECT& a, const RECT& b)
{
    return a.left < b.right && b.left < a.right && a.top < b.bottom && b.top < a.bottom;
}

class DdaCapture
{
public:
    ComPtr<IDXGIOutputDuplication> dup;
    ComPtr<IDXGIOutput1> out1;
    RECT outRect = {};
    std::vector<BYTE> meta;
    bool loggedFmt = false;

    bool Init(ID3D11Device* dev, IDXGIOutput* out)
    {
        dup.Reset();
        if (FAILED(out->QueryInterface(IID_PPV_ARGS(&out1)))) { Log("IDXGIOutput1 no disponible"); return false; }
        DXGI_OUTPUT_DESC od;
        out->GetDesc(&od);
        outRect = od.DesktopCoordinates;
        HRESULT hr = E_FAIL;
        ComPtr<IDXGIOutput5> out5;
        if (SUCCEEDED(out->QueryInterface(IID_PPV_ARGS(&out5))))
        {
            // pide siempre BGRA 8 bits: si Windows tiene HDR activado, lo convierte solo
            DXGI_FORMAT fmts[] = { DXGI_FORMAT_B8G8R8A8_UNORM };
            hr = out5->DuplicateOutput1(dev, 0, 1, fmts, &dup);
        }
        if (FAILED(hr)) hr = out1->DuplicateOutput(dev, &dup);
        if (FAILED(hr)) { Log("DuplicateOutput fallo hr=0x%08x", (unsigned)hr); return false; }
        DXGI_OUTDUPL_DESC dd;
        dup->GetDesc(&dd);
        Log("Captura DXGI: %ux%u formato %d rotacion %d", dd.ModeDesc.Width, dd.ModeDesc.Height, (int)dd.ModeDesc.Format, (int)dd.Rotation);
        return true;
    }

    // 1 = frame del juego copiado, 0 = nada nuevo, -1 = hay que reiniciar la captura
    int Acquire(ID3D11DeviceContext* ctx, ID3D11Texture2D* dstTex, const RECT& srcScreen, int64_t& ts, UINT timeoutMs)
    {
        if (!dup) return -1;
        DXGI_OUTDUPL_FRAME_INFO fi;
        ComPtr<IDXGIResource> res;
        HRESULT hr = dup->AcquireNextFrame(timeoutMs, &fi, &res);
        if (hr == DXGI_ERROR_WAIT_TIMEOUT) return 0;
        if (FAILED(hr)) { Log("AcquireNextFrame hr=0x%08x", (unsigned)hr); dup.Reset(); return -1; }
        int result = 0;
        RECT rel = { srcScreen.left - outRect.left, srcScreen.top - outRect.top, srcScreen.right - outRect.left, srcScreen.bottom - outRect.top };
        if (fi.LastPresentTime.QuadPart != 0)
        {
            bool touches = true;
            if (fi.TotalMetadataBufferSize > 0)
            {
                touches = false;
                if (meta.size() < fi.TotalMetadataBufferSize) meta.resize(fi.TotalMetadataBufferSize);
                UINT req = 0;
                if (SUCCEEDED(dup->GetFrameMoveRects((UINT)meta.size(), (DXGI_OUTDUPL_MOVE_RECT*)meta.data(), &req)))
                {
                    auto* mr = (DXGI_OUTDUPL_MOVE_RECT*)meta.data();
                    for (UINT i = 0; i < req / sizeof(DXGI_OUTDUPL_MOVE_RECT); i++) if (RectsIntersect(mr[i].DestinationRect, rel)) touches = true;
                }
                req = 0;
                if (!touches && SUCCEEDED(dup->GetFrameDirtyRects((UINT)meta.size(), (RECT*)meta.data(), &req)))
                {
                    RECT* dr = (RECT*)meta.data();
                    for (UINT i = 0; i < req / sizeof(RECT); i++) if (RectsIntersect(dr[i], rel)) { touches = true; break; }
                }
            }
            if (touches)
            {
                ComPtr<ID3D11Texture2D> desk;
                if (SUCCEEDED(res.As(&desk)))
                {
                    D3D11_TEXTURE2D_DESC dd;
                    desk->GetDesc(&dd);
                    if (dd.Format != DXGI_FORMAT_B8G8R8A8_UNORM)
                    {
                        if (!loggedFmt) { Log("Formato de escritorio no soportado (%d). Desactiva HDR.", (int)dd.Format); loggedFmt = true; }
                    }
                    else
                    {
                        D3D11_BOX box = { (UINT)std::max(0L, rel.left), (UINT)std::max(0L, rel.top), 0, (UINT)std::min((LONG)dd.Width, rel.right), (UINT)std::min((LONG)dd.Height, rel.bottom), 1 };
                        if (box.right > box.left && box.bottom > box.top)
                        {
                            ctx->CopySubresourceRegion(dstTex, 0, 0, 0, 0, desk.Get(), 0, &box);
                            ts = fi.LastPresentTime.QuadPart;
                            result = 1;
                        }
                    }
                }
            }
        }
        dup->ReleaseFrame();
        return result;
    }
};

// ============================================================================
// Sesion: ventana superpuesta + hilo de render
// ============================================================================
namespace selftest
{
static bool Readback(Engine& e, ID3D11Texture2D* t, std::vector<uint8_t>& bgra, std::vector<float>* f4);
static bool SavePng(const std::wstring& path, const std::vector<uint8_t>& bgra, int W, int H);
}
struct Stats
{
    std::atomic<int> realFps{ 0 }, outFps{ 0 };
    std::atomic<int> totalReal{ 0 }, totalDup{ 0 }, totalPresent{ 0 }, totalGen{ 0 }, totalCand{ 0 };
    std::atomic<int> gpuMsX100{ 0 };
    std::atomic<int> ok{ 0 }; // 1 = funcionando, -1 = error
};

static const UINT WM_APP_STATUS = WM_APP + 1;
static HWND g_mainWnd = nullptr;
static std::mutex g_statusMx;
static std::wstring g_statusText;

static void PostStatus(const std::wstring& s)
{
    { std::lock_guard<std::mutex> lk(g_statusMx); g_statusText = s; }
    if (g_mainWnd) PostMessageW(g_mainWnd, WM_APP_STATUS, 0, 0);
}

static LRESULT CALLBACK OverlayProc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    switch (m)
    {
    case WM_NCHITTEST: return HTTRANSPARENT;
    case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
    case WM_ERASEBKGND: return 1;
    }
    return DefWindowProcW(h, m, w, l);
}

class Session
{
public:
    HWND game = nullptr;
    std::thread th;
    std::atomic<bool> stopFlag{ false };
    std::atomic<bool> running{ false };
    Stats st;
    std::wstring dumpPath;  // solo pruebas: guarda una captura de lo que muestra la superposicion
    int dumpAt = 60;

    void Start(HWND g)
    {
        game = g;
        stopFlag = false;
        running = true;
        th = std::thread([this] { Run(); running = false; });
    }
    void Stop()
    {
        stopFlag = true;
        if (th.joinable()) th.join();
    }

private:
    Engine eng;
    DdaCapture cap;
    HWND ovl = nullptr;
    ComPtr<IDXGISwapChain1> swap;
    ComPtr<ID3D11RenderTargetView> rtv;
    int bbW = 0, bbH = 0;
    ComPtr<ID2D1Factory> d2f;
    ComPtr<IDWriteFactory> dwf;
    ComPtr<ID2D1RenderTarget> d2rt;
    ComPtr<ID2D1SolidColorBrush> brText, brBack;
    ComPtr<IDWriteTextFormat> tfmt;
    ComPtr<IDXGIOutput> output;
    RECT ovlRect = {}, srcRect = {}, dstRect = {};
    int curScale = -1;
    bool visible = false;

    struct Hist { int slot; int64_t ts; int64_t start; int64_t raw; };
    std::vector<Hist> hist;
    int pending = -1;
    uint64_t seqCounter = 0;
    double emaQ = 0; // intervalo medio entre frames reales (ticks QPC)
    // x2
    int schedSlot = -1;
    int64_t schedTime = 0;
    // adaptativo
    int64_t nextPresent = 0;
    int64_t refreshQ = 0; // duracion de un refresco de la pantalla (ticks QPC)
    // contadores por segundo
    int secReal = 0, secOut = 0;
    int64_t secStart = 0;
    int lastShownSlot = -1;

    bool FindOutput(HMONITOR mon, ComPtr<IDXGIAdapter1>& adOut)
    {
        ComPtr<IDXGIFactory1> f;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&f)))) return false;
        ComPtr<IDXGIAdapter1> ad;
        for (UINT i = 0; f->EnumAdapters1(i, &ad) != DXGI_ERROR_NOT_FOUND; i++)
        {
            ComPtr<IDXGIOutput> o;
            for (UINT j = 0; ad->EnumOutputs(j, &o) != DXGI_ERROR_NOT_FOUND; j++)
            {
                DXGI_OUTPUT_DESC od;
                if (SUCCEEDED(o->GetDesc(&od)) && od.Monitor == mon) { adOut = ad; output = o; return true; }
                o.Reset();
            }
            ad.Reset();
        }
        return false;
    }

    bool ComputeGeometry(const Config& c, RECT& ovR, RECT& srcR, RECT& dstR)
    {
        RECT cr;
        if (!GetClientRect(game, &cr)) return false;
        POINT tl = { cr.left, cr.top }, br = { cr.right, cr.bottom };
        ClientToScreen(game, &tl);
        ClientToScreen(game, &br);
        RECT client = { tl.x, tl.y, br.x, br.y };
        RECT mon = cap.outRect;
        RECT s;
        if (!IntersectRect(&s, &client, &mon)) return false;
        if (s.right - s.left < 64 || s.bottom - s.top < 64) return false;
        srcR = s;
        int sw = s.right - s.left, sh = s.bottom - s.top;
        if (c.scale == 0)
        {
            ovR = s;
            dstR = { 0, 0, sw, sh };
        }
        else
        {
            ovR = mon;
            int mw = mon.right - mon.left, mh = mon.bottom - mon.top;
            double k = std::min((double)mw / sw, (double)mh / sh);
            int dw = std::max(1, (int)std::lround(sw * k)), dh = std::max(1, (int)std::lround(sh * k));
            int ox = (mw - dw) / 2, oy = (mh - dh) / 2;
            dstR = { ox, oy, ox + dw, oy + dh };
        }
        return true;
    }

    bool CreateOverlay()
    {
        static bool reg = false;
        if (!reg)
        {
            WNDCLASSEXW wc = { sizeof(wc) };
            wc.lpfnWndProc = OverlayProc;
            wc.hInstance = GetModuleHandleW(nullptr);
            wc.lpszClassName = L"FrameGenVegaOverlay";
            wc.hCursor = nullptr;
            RegisterClassExW(&wc);
            reg = true;
        }
        DWORD ex = WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT | WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_NOREDIRECTIONBITMAP;
        ovl = CreateWindowExW(ex, L"FrameGenVegaOverlay", L"FrameGen Vega Overlay", WS_POPUP,
            ovlRect.left, ovlRect.top, ovlRect.right - ovlRect.left, ovlRect.bottom - ovlRect.top, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
        if (!ovl) { Log("CreateWindowEx overlay fallo %lu", GetLastError()); return false; }
        SetLayeredWindowAttributes(ovl, 0, 255, LWA_ALPHA);
        if (!SetWindowDisplayAffinity(ovl, WDA_EXCLUDEFROMCAPTURE)) Log("SetWindowDisplayAffinity fallo %lu (Windows 10 2004+ requerido)", GetLastError());
        return CreateSwap();
    }

    bool CreateSwap()
    {
        ComPtr<IDXGIDevice> dxd;
        eng.dev.As(&dxd);
        ComPtr<IDXGIAdapter> ad;
        dxd->GetAdapter(&ad);
        ComPtr<IDXGIFactory2> f2;
        ad->GetParent(IID_PPV_ARGS(&f2));
        bbW = ovlRect.right - ovlRect.left;
        bbH = ovlRect.bottom - ovlRect.top;
        DXGI_SWAP_CHAIN_DESC1 sd = {};
        sd.Width = (UINT)bbW;
        sd.Height = (UINT)bbH;
        sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        sd.SampleDesc.Count = 1;
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.BufferCount = 2;
        sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        sd.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
        HRESULT hr = f2->CreateSwapChainForHwnd(eng.dev.Get(), ovl, &sd, nullptr, nullptr, &swap);
        if (FAILED(hr))
        {
            Log("Swapchain flip fallo hr=0x%08x, probando modo clasico", (unsigned)hr);
            sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
            sd.BufferCount = 1;
            hr = f2->CreateSwapChainForHwnd(eng.dev.Get(), ovl, &sd, nullptr, nullptr, &swap);
        }
        if (FAILED(hr)) { Log("CreateSwapChainForHwnd fallo hr=0x%08x", (unsigned)hr); return false; }
        f2->MakeWindowAssociation(ovl, DXGI_MWA_NO_ALT_ENTER);
        return CreateTargets();
    }

    bool CreateTargets()
    {
        rtv.Reset();
        d2rt.Reset();
        brText.Reset();
        brBack.Reset();
        ComPtr<ID3D11Texture2D> bb;
        if (FAILED(swap->GetBuffer(0, IID_PPV_ARGS(&bb)))) return false;
        if (FAILED(eng.dev->CreateRenderTargetView(bb.Get(), nullptr, &rtv))) return false;
        if (d2f)
        {
            ComPtr<IDXGISurface> surf;
            if (SUCCEEDED(bb.As(&surf)))
            {
                D2D1_RENDER_TARGET_PROPERTIES rp = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_DEFAULT,
                    D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE), 96.0f, 96.0f);
                if (SUCCEEDED(d2f->CreateDxgiSurfaceRenderTarget(surf.Get(), &rp, &d2rt)))
                {
                    d2rt->CreateSolidColorBrush(D2D1::ColorF(1.0f, 0.95f, 0.2f), &brText);
                    d2rt->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0, 0.6f), &brBack);
                }
            }
        }
        return true;
    }

    bool ResizeOverlay()
    {
        SetWindowPos(ovl, HWND_TOPMOST, ovlRect.left, ovlRect.top, ovlRect.right - ovlRect.left, ovlRect.bottom - ovlRect.top, SWP_NOACTIVATE);
        rtv.Reset();
        d2rt.Reset();
        brText.Reset();
        brBack.Reset();
        eng.ctx->ClearState();
        eng.ctx->Flush();
        bbW = ovlRect.right - ovlRect.left;
        bbH = ovlRect.bottom - ovlRect.top;
        HRESULT hr = swap->ResizeBuffers(0, (UINT)bbW, (UINT)bbH, DXGI_FORMAT_UNKNOWN, 0);
        if (FAILED(hr)) { Log("ResizeBuffers fallo hr=0x%08x", (unsigned)hr); return false; }
        return CreateTargets();
    }

    int PickSlot()
    {
        for (int i = 0; i < Engine::kSlots; i++)
        {
            bool used = (i == pending) || (i == schedSlot);
            for (auto& h : hist) if (h.slot == i) used = true;
            if (!used) return i;
        }
        // no deberia pasar: recicla el mas viejo del historial
        int s = hist.front().slot;
        hist.erase(hist.begin());
        return s;
    }

    void ShowFrame(ID3D11ShaderResourceView* srv, const Config& c, const wchar_t* tag)
    {
        if (!visible || !rtv) return;
        eng.Draw(srv, eng.srcW, eng.srcH, rtv.Get(), bbW, bbH, dstRect, c.scale, c.sharp);
        if (c.showFps && d2rt && tfmt)
        {
            wchar_t txt[160];
            int gx = st.gpuMsX100.load();
            if (gx > 0) swprintf(txt, 160, L"FrameGen %ls  |  real %d FPS  →  %d FPS  |  GPU %d.%02d ms", tag, st.realFps.load(), st.outFps.load(), gx / 100, gx % 100);
            else swprintf(txt, 160, L"FrameGen %ls  |  real %d FPS  →  %d FPS", tag, st.realFps.load(), st.outFps.load());
            d2rt->BeginDraw();
            D2D1_RECT_F r = D2D1::RectF((float)dstRect.left + 8, (float)dstRect.top + 8, (float)dstRect.left + 520, (float)dstRect.top + 38);
            d2rt->FillRectangle(r, brBack.Get());
            D2D1_RECT_F tr = D2D1::RectF(r.left + 8, r.top + 4, r.right, r.bottom);
            d2rt->DrawText(txt, (UINT32)wcslen(txt), tfmt.Get(), tr, brText.Get());
            if (d2rt->EndDraw() == D2DERR_RECREATE_TARGET) CreateTargets();
        }
        if (!dumpPath.empty() && st.totalPresent == dumpAt)
        {
            ComPtr<ID3D11Texture2D> bb;
            std::vector<uint8_t> img;
            if (SUCCEEDED(swap->GetBuffer(0, IID_PPV_ARGS(&bb))) && selftest::Readback(eng, bb.Get(), img, nullptr))
                selftest::SavePng(dumpPath, img, bbW, bbH);
        }
        HRESULT hr = swap->Present(0, 0);
        if (FAILED(hr)) Log("Present fallo hr=0x%08x", (unsigned)hr);
        secOut++;
        st.totalPresent++;
    }

    void ShowReal(int slot, const Config& c)
    {
        ShowFrame(eng.slots[slot].color.srv.Get(), c, c.mode == 0 ? L"x2" : L"Adapt.");
        lastShownSlot = slot;
    }
    void ShowGen(int a, int b, float t, const Config& c)
    {
        ID3D11ShaderResourceView* g = eng.Interpolate(a, b, t, c.quality);
        st.totalGen++;
        ShowFrame(g, c, c.mode == 0 ? L"x2" : L"Adapt.");
        lastShownSlot = -1;
    }

    void Accept(int slot, const Config& c)
    {
        int64_t raw = eng.slots[slot].ts;
        int64_t ts = raw;
        int64_t start = ts;
        if (!hist.empty())
        {
            int64_t prev = hist.back().ts;
            int64_t iv = raw - hist.back().raw;
            if (iv <= 0) iv = (int64_t)std::max(1.0, emaQ);
            bool stale = emaQ > 0 && iv > 2.5 * emaQ;
            if (!stale) emaQ = emaQ <= 0 ? (double)iv : emaQ * 0.9 + (double)iv * 0.1;
            if (!stale && emaQ > 0)
            {
                // tiempo de contenido suavizado: la pantalla redondea los frames a cada vblank
                // (p. ej. 45 FPS en 60 Hz = 16/16/33 ms); el juego los genero a intervalos parejos
                double pred = (double)prev + emaQ;
                double t2 = pred + 0.25 * ((double)raw - pred);
                t2 = std::clamp(t2, (double)prev + 0.5 * emaQ, (double)prev + 1.5 * emaQ);
                ts = (int64_t)t2;
            }
            start = stale ? ts - (int64_t)emaQ : prev;
            if (ts <= prev) ts = prev + (int64_t)std::max(1.0, emaQ);
        }
        hist.push_back({ slot, ts, start, raw });
        while (hist.size() > 3) hist.erase(hist.begin());
        secReal++;
        st.totalReal++;

        if (c.mode == 0)
        {
            // x2: frame intermedio ya, el real medio intervalo despues.
            // Si el juego ya va a mas de la mitad de los Hz de la pantalla, x2 no cabe: se muestra tal cual.
            bool fits = refreshQ == 0 || emaQ > 1.8 * (double)refreshQ;
            if (fits && hist.size() >= 2 && hist.back().start == hist[hist.size() - 2].ts)
            {
                ShowGen(hist[hist.size() - 2].slot, slot, 0.5f, c);
                schedSlot = slot;
                schedTime = QpcNow() + (int64_t)(emaQ * 0.5);
            }
            else
            {
                ShowReal(slot, c);
                schedSlot = -1;
            }
        }
    }

    void PresentAdaptive(int64_t displayTime, const Config& c)
    {
        if (hist.empty()) return;
        for (int i = (int)hist.size() - 1; i >= 1; i--)
        {
            const Hist& h = hist[i];
            if (displayTime >= h.ts) { ShowReal(h.slot, c); return; }
            if (displayTime >= h.start)
            {
                double t = (double)(displayTime - h.start) / (double)std::max<int64_t>(1, h.ts - h.start);
                if (h.start != hist[i - 1].ts) { ShowReal(t < 0.5 ? hist[i - 1].slot : h.slot, c); return; }
                if (t < 0.03) { ShowReal(hist[i - 1].slot, c); return; }
                if (t > 0.97) { ShowReal(h.slot, c); return; }
                ShowGen(hist[i - 1].slot, h.slot, (float)t, c);
                return;
            }
        }
        ShowReal(hist.front().slot, c);
    }

    void Run()
    {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
        st.ok = 0;
        Log("Iniciando sesion para ventana 0x%p", (void*)game);
        HMONITOR mon = MonitorFromWindow(game, MONITOR_DEFAULTTONEAREST);
        ComPtr<IDXGIAdapter1> ad;
        if (!FindOutput(mon, ad)) { Fail(L"No se encontró la pantalla del juego."); return; }
        if (!eng.Init(ad.Get(), false)) { Fail(L"No se pudo iniciar Direct3D 11."); return; }
        if (!cap.Init(eng.dev.Get(), output.Get())) { Fail(L"No se pudo capturar la pantalla (Desktop Duplication)."); return; }
        D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, d2f.GetAddressOf());
        DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), (IUnknown**)dwf.GetAddressOf());
        if (dwf) dwf->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 16.0f, L"es-es", &tfmt);

        Config c = GetCfg();
        curScale = c.scale;
        if (!ComputeGeometry(c, ovlRect, srcRect, dstRect)) { Fail(L"La ventana del juego no es válida o está minimizada."); return; }
        if (!eng.EnsureSource(srcRect.right - srcRect.left, srcRect.bottom - srcRect.top)) { Fail(L"Sin memoria de video."); return; }
        if (!CreateOverlay()) { Fail(L"No se pudo crear la ventana superpuesta."); return; }

        HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        if (!timer) timer = CreateWaitableTimerW(nullptr, FALSE, nullptr);
        timeBeginPeriodSafe(1);

        st.ok = 1;
        secStart = QpcNow();
        int64_t lastGeo = 0;
        int64_t lastWarnFmt = 0;
        (void)lastWarnFmt;
        PostStatus(L"Activo: generando frames. Ctrl+Alt+F para desactivar.");

        while (!stopFlag)
        {
            MSG msg;
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
            c = GetCfg();
            int64_t now = QpcNow();

            // geometria / visibilidad cada 200 ms
            if (now - lastGeo > MsToQpc(200))
            {
                lastGeo = now;
                if (!IsWindow(game)) { Log("La ventana del juego se cerro"); break; }
                HWND fg = GetForegroundWindow();
                bool want = (fg == game || fg == ovl) && !IsIconic(game);
                RECT o, s, d;
                bool geoOk = want && ComputeGeometry(c, o, s, d);
                if (geoOk && (!EqualRect(&o, &ovlRect) || !EqualRect(&s, &srcRect) || !EqualRect(&d, &dstRect) || c.scale != curScale))
                {
                    bool ovChanged = !EqualRect(&o, &ovlRect);
                    ovlRect = o; srcRect = s; dstRect = d; curScale = c.scale;
                    if (!eng.EnsureSource(s.right - s.left, s.bottom - s.top)) { Fail(L"Sin memoria de video."); break; }
                    hist.clear(); pending = -1; schedSlot = -1; eng.diffPending = false;
                    if (ovChanged && !ResizeOverlay()) { Fail(L"No se pudo redimensionar la ventana superpuesta."); break; }
                    Log("Geometria: fuente %ldx%ld destino %ldx%ld", s.right - s.left, s.bottom - s.top, d.right - d.left, d.bottom - d.top);
                }
                if (geoOk != visible)
                {
                    visible = geoOk;
                    ShowWindow(ovl, visible ? SW_SHOWNOACTIVATE : SW_HIDE);
                    if (visible) SetWindowPos(ovl, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
                    Log(visible ? "Superposicion visible" : "Superposicion oculta (juego sin foco)");
                }
            }

            // estadisticas cada segundo
            if (now - secStart >= QpcFreq())
            {
                double k = (double)QpcFreq() / (double)(now - secStart);
                st.realFps = (int)std::lround(secReal * k);
                st.outFps = (int)std::lround(secOut * k);
                eng.PollTiming();
                st.gpuMsX100 = (int)std::lround(eng.gpuMs * 100.0);
                DWM_TIMING_INFO tiq = {};
                tiq.cbSize = sizeof(tiq);
                if (SUCCEEDED(DwmGetCompositionTimingInfo(nullptr, &tiq)) && tiq.qpcRefreshPeriod > 0) refreshQ = (int64_t)tiq.qpcRefreshPeriod;
                secReal = secOut = 0;
                secStart = now;
            }

            // cuando toca la siguiente presentacion
            int64_t deadline = now + MsToQpc(8);
            if (c.mode == 0 && schedSlot >= 0) deadline = std::min(deadline, schedTime);
            if (c.mode == 1 && hist.size() > 0 && nextPresent > 0) deadline = std::min(deadline, nextPresent);
            double waitMs = QpcToMs(deadline - now);
            UINT to = waitMs <= 0.5 ? 0 : (UINT)std::min(8.0, waitMs - 0.5);

            int slot = PickSlot();
            int64_t ts = 0;
            int r = cap.Acquire(eng.ctx.Get(), eng.slots[slot].color.t.Get(), srcRect, ts, to);
            if (r < 0)
            {
                Sleep(50);
                if (!cap.Init(eng.dev.Get(), output.Get())) { Sleep(200); }
                continue;
            }
            if (r == 1)
            {
                st.totalCand++;
                // si hay una comparacion pendiente, resolverla primero
                if (pending >= 0)
                {
                    uint32_t mx = 65535, sm = 0;
                    eng.DiffResult(mx, sm, true);
                    if (mx > 120) Accept(pending, c); else st.totalDup++;
                    pending = -1;
                }
                eng.slots[slot].ts = ts;
                eng.slots[slot].seq = ++seqCounter;
                eng.BuildPyramid(slot);
                if (hist.empty()) Accept(slot, c);
                else { eng.Diff(hist.back().slot, slot); pending = slot; }
            }
            if (pending >= 0)
            {
                uint32_t mx = 65535, sm = 0;
                if (eng.DiffResult(mx, sm, false))
                {
                    if (mx > 120) Accept(pending, c); else st.totalDup++;
                    pending = -1;
                }
            }

            now = QpcNow();
            if (c.mode == 0)
            {
                if (schedSlot >= 0 && now >= schedTime)
                {
                    ShowReal(schedSlot, c);
                    schedSlot = -1;
                }
            }
            else if (!hist.empty())
            {
                if (nextPresent == 0 || now >= nextPresent)
                {
                    // momento del proximo vblank segun DWM
                    DWM_TIMING_INFO ti = {};
                    ti.cbSize = sizeof(ti);
                    int64_t period = 0, vb = 0;
                    if (SUCCEEDED(DwmGetCompositionTimingInfo(nullptr, &ti)) && ti.qpcRefreshPeriod > 0)
                    {
                        period = (int64_t)ti.qpcRefreshPeriod;
                        int64_t base = (int64_t)ti.qpcVBlank;
                        int64_t n = (now - base) / period + 1;
                        vb = base + n * period;
                    }
                    else
                    {
                        period = QpcFreq() / 60;
                        vb = now + period;
                    }
                    double refresh = (double)QpcFreq() / (double)period;
                    double target = c.targetFps > 0 ? std::min((double)c.targetFps, refresh) : refresh;
                    int every = std::max(1, (int)std::lround(refresh / target));
                    int64_t delay = (int64_t)emaQ + MsToQpc(4.0);
                    if (nextPresent != 0) PresentAdaptive(vb - delay, c);
                    nextPresent = vb + (int64_t)(every - 1) * period - MsToQpc(2.5);
                    if (nextPresent <= now) nextPresent = now + MsToQpc(1);
                }
            }
        }

        if (timer) CloseHandle(timer);
        timeEndPeriodSafe(1);
        if (ovl) { DestroyWindow(ovl); ovl = nullptr; }
        Log("Sesion terminada: reales=%d duplicados=%d generados=%d presentados=%d", st.totalReal.load(), st.totalDup.load(), st.totalGen.load(), st.totalPresent.load());
        if (st.ok == 1) PostStatus(L"Desactivado. Pulsa Ctrl+Alt+F dentro del juego para activar.");
        st.ok = 0;
        CoUninitialize();
    }

    void Fail(const std::wstring& msg)
    {
        Log("ERROR: %ls", msg.c_str());
        st.ok = -1;
        PostStatus(L"Error: " + msg + L" (revisa log.txt)");
        if (ovl) { DestroyWindow(ovl); ovl = nullptr; }
    }

    static void timeBeginPeriodSafe(UINT p)
    {
        typedef UINT(WINAPI * F)(UINT);
        static HMODULE m = LoadLibraryW(L"winmm.dll");
        if (m) { F f = (F)GetProcAddress(m, "timeBeginPeriod"); if (f) f(p); }
    }
    static void timeEndPeriodSafe(UINT p)
    {
        typedef UINT(WINAPI * F)(UINT);
        static HMODULE m = LoadLibraryW(L"winmm.dll");
        if (m) { F f = (F)GetProcAddress(m, "timeEndPeriod"); if (f) f(p); }
    }
};

static std::unique_ptr<Session> g_session;

static bool SessionActive() { return g_session && g_session->running; }

static void StopSession()
{
    if (g_session) { g_session->Stop(); g_session.reset(); }
}

static void StartSession(HWND game)
{
    StopSession();
    g_session.reset(new Session());
    g_session->Start(game);
}

// ============================================================================
// Autoprueba (sin GPU real: usa WARP) + simulacion de costo en Vega 8
// ============================================================================
namespace selftest
{
static float Hash(int x, int y, int s)
{
    uint32_t h = (uint32_t)x * 374761393u + (uint32_t)y * 668265263u + (uint32_t)s * 2246822519u;
    h = (h ^ (h >> 13)) * 1274126177u;
    h ^= h >> 16;
    return (h & 0xffffff) / 16777215.0f;
}
static float VNoise(float x, float y, float cell, int s)
{
    float fx = x / cell, fy = y / cell;
    int ix = (int)std::floor(fx), iy = (int)std::floor(fy);
    float ux = fx - ix, uy = fy - iy;
    ux = ux * ux * (3 - 2 * ux);
    uy = uy * uy * (3 - 2 * uy);
    float a = Hash(ix, iy, s), b = Hash(ix + 1, iy, s), c = Hash(ix, iy + 1, s), d = Hash(ix + 1, iy + 1, s);
    return (a + (b - a) * ux) + ((c + (d - c) * ux) - (a + (b - a) * ux)) * uy;
}
static void Pattern(float x, float y, int s, float out[3])
{
    for (int ch = 0; ch < 3; ch++)
    {
        int ss = s * 7 + ch;
        float v = 0.45f * VNoise(x, y, 64, ss) + 0.35f * VNoise(x, y, 13, ss + 31) + 0.20f * VNoise(x, y, 3.5f, ss + 77);
        out[ch] = std::min(1.0f, std::max(0.0f, v * 1.2f - 0.1f));
    }
}

struct Scene
{
    float bgV[2], objV[2];
    float obj0[2];
    int objSize;
    int kind;   // 0 = paneo + objeto, 1 = zoom (caminar hacia delante), 2 = paneo con cambio de brillo
};

// Imagen BGRA8 de la escena en el tiempo t (0..1)
static void Render(const Scene& sc, int W, int H, float t, std::vector<uint8_t>& out)
{
    out.resize((size_t)W * H * 4);
    float ox = sc.obj0[0] + t * sc.objV[0], oy = sc.obj0[1] + t * sc.objV[1];
    float zs = 1.0f + 0.04f * t, gain = sc.kind == 2 ? 1.0f + 0.08f * t : 1.0f;
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++)
        {
            float px = x + 0.5f, py = y + 0.5f;
            float c[3];
            if (sc.kind == 1)
            {
                Pattern((px - W * 0.5f) / zs + W * 0.5f, (py - H * 0.5f) / zs + H * 0.5f, 1, c);
            }
            else if (x >= 24 && x < 360 && y >= 24 && y < 84)
            {
                // HUD estatico (barras tipo texto)
                bool on = ((x / 6) % 3 != 0) && ((y / 10) % 2 == 0);
                c[0] = on ? 0.95f : 0.1f; c[1] = on ? 0.9f : 0.1f; c[2] = on ? 0.3f : 0.15f;
            }
            else if (px >= ox && px < ox + sc.objSize && py >= oy && py < oy + sc.objSize)
            {
                Pattern(px - ox, py - oy, 5, c);
                c[0] = c[0] * 0.5f + 0.5f;
            }
            else
            {
                Pattern(px - t * sc.bgV[0], py - t * sc.bgV[1], 1, c);
                for (int ch = 0; ch < 3; ch++) c[ch] = std::min(1.0f, c[ch] * gain);
            }
            uint8_t* p = &out[((size_t)y * W + x) * 4];
            p[0] = (uint8_t)std::lround(c[2] * 255); p[1] = (uint8_t)std::lround(c[1] * 255); p[2] = (uint8_t)std::lround(c[0] * 255); p[3] = 255;
        }
}

static void Upload(Engine& e, ID3D11Texture2D* t, const std::vector<uint8_t>& img, int W)
{
    e.ctx->UpdateSubresource(t, 0, nullptr, img.data(), (UINT)W * 4, 0);
}

// Lee una textura BGRA8/RGBA8/RGBA16F a un vector BGRA8 (o floats para RGBA16F)
static bool Readback(Engine& e, ID3D11Texture2D* t, std::vector<uint8_t>& bgra, std::vector<float>* f4 = nullptr)
{
    D3D11_TEXTURE2D_DESC d;
    t->GetDesc(&d);
    D3D11_TEXTURE2D_DESC s = d;
    s.Usage = D3D11_USAGE_STAGING;
    s.BindFlags = 0;
    s.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    s.MiscFlags = 0;
    ComPtr<ID3D11Texture2D> st;
    if (FAILED(e.dev->CreateTexture2D(&s, nullptr, &st))) return false;
    e.ctx->CopyResource(st.Get(), t);
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(e.ctx->Map(st.Get(), 0, D3D11_MAP_READ, 0, &m))) return false;
    int W = (int)d.Width, H = (int)d.Height;
    if (d.Format == DXGI_FORMAT_R16G16B16A16_FLOAT)
    {
        if (f4)
        {
            f4->resize((size_t)W * H * 4);
            for (int y = 0; y < H; y++)
            {
                const uint16_t* row = (const uint16_t*)((const uint8_t*)m.pData + (size_t)y * m.RowPitch);
                for (int i = 0; i < W * 4; i++) (*f4)[(size_t)y * W * 4 + i] = HalfToFloat(row[i]);
            }
        }
    }
    else
    {
        bgra.resize((size_t)W * H * 4);
        bool rgba = d.Format == DXGI_FORMAT_R8G8B8A8_UNORM;
        for (int y = 0; y < H; y++)
        {
            const uint8_t* row = (const uint8_t*)m.pData + (size_t)y * m.RowPitch;
            for (int x = 0; x < W; x++)
            {
                uint8_t* o = &bgra[((size_t)y * W + x) * 4];
                const uint8_t* i = row + x * 4;
                if (rgba) { o[0] = i[2]; o[1] = i[1]; o[2] = i[0]; o[3] = 255; }
                else { o[0] = i[0]; o[1] = i[1]; o[2] = i[2]; o[3] = 255; }
            }
        }
    }
    e.ctx->Unmap(st.Get(), 0);
    return true;
}

static double Psnr(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b, int W, int H, int border)
{
    double se = 0;
    size_t n = 0;
    for (int y = border; y < H - border; y++)
        for (int x = border; x < W - border; x++)
            for (int c = 0; c < 3; c++)
            {
                double d = (double)a[((size_t)y * W + x) * 4 + c] - (double)b[((size_t)y * W + x) * 4 + c];
                se += d * d;
                n++;
            }
    double mse = se / std::max<size_t>(1, n);
    if (mse < 1e-9) return 99.0;
    return 10.0 * std::log10(255.0 * 255.0 / mse);
}

static bool SavePng(const std::wstring& path, const std::vector<uint8_t>& bgra, int W, int H)
{
    ComPtr<IWICImagingFactory> f;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f)))) return false;
    ComPtr<IWICStream> s;
    f->CreateStream(&s);
    if (FAILED(s->InitializeFromFilename(path.c_str(), GENERIC_WRITE))) return false;
    ComPtr<IWICBitmapEncoder> enc;
    f->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc);
    enc->Initialize(s.Get(), WICBitmapEncoderNoCache);
    ComPtr<IWICBitmapFrameEncode> fr;
    enc->CreateNewFrame(&fr, nullptr);
    fr->Initialize(nullptr);
    fr->SetSize((UINT)W, (UINT)H);
    WICPixelFormatGUID pf = GUID_WICPixelFormat32bppBGRA;
    fr->SetPixelFormat(&pf);
    fr->WritePixels((UINT)H, (UINT)W * 4, (UINT)bgra.size(), (BYTE*)bgra.data());
    fr->Commit();
    enc->Commit();
    return true;
}

struct Report
{
    FILE* f = nullptr;
    int fails = 0;
    void P(const char* fmt, ...)
    {
        char b[1024];
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(b, sizeof(b), fmt, ap);
        va_end(ap);
        if (f) { fputs(b, f); fputs("\n", f); fflush(f); }
        Log("%s", b);
    }
    void Check(bool ok, const char* what)
    {
        P("[%s] %s", ok ? "OK " : "FALLO", what);
        if (!ok) fails++;
    }
};

// Modelo de costo para AMD Radeon Vega 8 (Ryzen 7 5875U): 8 CU, 512 shaders, hasta 2.0 GHz,
// 32 unidades de textura, DDR4-3200 doble canal (51.2 GB/s compartidos con la CPU).
struct VegaModel
{
    double clockGHz = 1.9;
    double tmus = 32;
    double texEff = 0.45;      // eficiencia realista (cache, ocupacion, juego compitiendo)
    double bwGBs = 51.2;
    double bwEff = 0.55;       // la CPU y el juego tambien usan la memoria
    double lanes = 512;
    double aluEff = 0.5;
    double Pass(double threads, double fetchesPerThread, double aluPerThread, double bytes) const
    {
        double tex = threads * fetchesPerThread / (tmus * clockGHz * 1e9 * texEff);
        double alu = threads * aluPerThread / (lanes * clockGHz * 1e9 * aluEff);
        double mem = bytes / (bwGBs * 1e9 * bwEff);
        double waves = std::ceil(threads / 64.0);
        double launch = 0.012e-3 + (waves < 256 ? 0.010e-3 : 0); // dispatch pequeno = GPU poco ocupada
        return (std::max(tex, std::max(alu, mem)) + launch) * 1000.0;
    }
};

static void CostModel(Report& R, int W, int H, int quality, double& motionMs, double& warpMs, double& pyrMs, double& fsrMs)
{
    VegaModel v;
    double n1 = (W / 2) * (H / 2), n2 = (W / 4) * (H / 4), n3 = (W / 8) * (H / 8), n4 = (W / 16) * (H / 16);
    double full = (double)W * H;
    pyrMs = v.Pass(n1, 1, 6, full * 4 + n1 * 2) + v.Pass(n2, 1, 4, n1 * 2 + n2 * 2) + v.Pass(n3, 1, 4, n2 * 2) + v.Pass(n4, 1, 4, n3 * 2)
        + v.Pass(n2, 2, 6, n2 * 4); // deteccion de duplicados
    int R5 = 5;
    double coarseF = 18.0 * (1 + (2 * R5 + 1) * (2 * R5 + 1));   // parche 3x3 x 2 frames
    double refineF = 18.0 * (1 + 5 + 16) + 5;                     // 5 predictores + busqueda paso 1 y 0.5
    motionMs = v.Pass(n4, coarseF, coarseF * 2.5, n4 * 8 * 2) + v.Pass(n4, 9, 60, n4 * 16) + v.Pass(n3, refineF, refineF * 2.5, n3 * 16)
        + (quality == 2 ? 0.0 : v.Pass(n2, refineF, refineF * 2.5, n2 * 16));
    if (quality == 1) motionMs += v.Pass(n1, refineF, refineF * 2.5, n1 * 16);
    warpMs = v.Pass(full, 27, 90, full * 4 * 2 * 1.5 + full * 4);
    // FSR 1 a 1080p de salida desde la misma resolucion (solo RCAS) o EASU desde 720p
    double outPx = 1920.0 * 1080.0;
    fsrMs = v.Pass(outPx, 12, 120, outPx * 4 + full * 4) + v.Pass(outPx, 5, 40, outPx * 8);
}

static int Run(const std::wstring& outDir, bool forceWarp)
{
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    CreateDirectoryW(outDir.c_str(), nullptr);
    Report R;
    R.f = _wfopen((outDir + L"\\selftest.txt").c_str(), L"w");
    R.P("FrameGen Vega %s - autoprueba", kVersion);
    Engine e;
    if (!e.Init(nullptr, forceWarp)) { R.Check(false, "Iniciar Direct3D 11"); if (R.f) fclose(R.f); return 2; }
    R.Check(true, e.warp ? "Iniciar Direct3D 11 (WARP: GPU simulada por software)" : "Iniciar Direct3D 11 (GPU real)");

    const int W = 1920, H = 1080;
    R.Check(e.EnsureSource(W, H), "Crear texturas 1920x1080");

    struct Case { const char* name; Scene sc; float t; int quality; double minPsnr; };
    Case cases[] = {
        { "Paneo de camara + objeto, t=0.5 (x2)", { { 24, -10 }, { -40, 30 }, { 900, 400 }, 220, 0 }, 0.5f, 0, 30.0 },
        { "Paneo de camara + objeto, t=0.25 (adaptativo)", { { 24, -12 }, { -40, 32 }, { 900, 400 }, 220, 0 }, 0.25f, 0, 30.0 },
        { "Movimiento rapido (ULTRAKILL), t=0.5", { { 64, 8 }, { -56, 0 }, { 1000, 500 }, 260, 0 }, 0.5f, 0, 30.0 },
        { "Paneo de camara + objeto, modo Calidad", { { 24, -10 }, { -40, 30 }, { 900, 400 }, 220, 0 }, 0.5f, 1, 30.0 },
        { "Paneo de camara + objeto, modo Ultra rendimiento", { { 24, -10 }, { -40, 30 }, { 900, 400 }, 220, 0 }, 0.5f, 2, 26.0 },
        { "Caminar hacia delante (zoom 4%, Minecraft/Palworld), t=0.5", { { 0, 0 }, { 0, 0 }, { 0, 0 }, 0, 1 }, 0.5f, 0, 35.0 },
        { "Paneo con cambio de luz (+8% brillo), t=0.5", { { 24, -10 }, { 0, 0 }, { -9999, -9999 }, 0, 2 }, 0.5f, 0, 25.0 },
    };
    std::vector<uint8_t> A, B, G, out, blend;
    int ci = 0;
    for (auto& cs : cases)
    {
        ci++;
        R.P("");
        R.P("== Caso %d: %s", ci, cs.name);
        Render(cs.sc, W, H, 0.0f, A);
        Render(cs.sc, W, H, 1.0f, B);
        Render(cs.sc, W, H, cs.t, G);
        Upload(e, e.slots[0].color.t.Get(), A, W);
        Upload(e, e.slots[1].color.t.Get(), B, W);
        e.slots[0].seq = 100 + ci * 2; e.slots[1].seq = 101 + ci * 2;
        e.BuildPyramid(0);
        e.BuildPyramid(1);
        e.Interpolate(0, 1, cs.t, cs.quality);
        Readback(e, e.gen.t.Get(), out);
        blend.resize(A.size());
        for (size_t i = 0; i < A.size(); i++) blend[i] = (uint8_t)std::lround(A[i] * (1 - cs.t) + B[i] * cs.t);
        const std::vector<uint8_t>& nearest = cs.t < 0.5f ? A : B;
        double pI = Psnr(out, G, W, H, 96), pB = Psnr(blend, G, W, H, 96), pN = Psnr(nearest, G, W, H, 96);
        R.P("PSNR frame generado: %.2f dB | mezcla simple: %.2f dB | repetir frame: %.2f dB", pI, pB, pN);
        {
            // diagnostico por zonas: alrededor del objeto (incluye oclusiones) vs resto
            int x0 = (int)std::min(cs.sc.obj0[0], cs.sc.obj0[0] + cs.sc.objV[0]) - 16, y0 = (int)std::min(cs.sc.obj0[1], cs.sc.obj0[1] + cs.sc.objV[1]) - 16;
            int x1 = (int)std::max(cs.sc.obj0[0], cs.sc.obj0[0] + cs.sc.objV[0]) + cs.sc.objSize + 16, y1 = (int)std::max(cs.sc.obj0[1], cs.sc.obj0[1] + cs.sc.objV[1]) + cs.sc.objSize + 16;
            double se[2] = { 0, 0 };
            double nn[2] = { 0, 0 };
            for (int y = 96; y < H - 96; y++) for (int x = 96; x < W - 96; x++)
            {
                int zone = (x >= x0 && x < x1 && y >= y0 && y < y1) ? 0 : 1;
                for (int c = 0; c < 3; c++) { double d = (double)out[((size_t)y * W + x) * 4 + c] - G[((size_t)y * W + x) * 4 + c]; se[zone] += d * d; nn[zone]++; }
            }
            auto ps = [](double s, double n) { return s < 1e-9 ? 99.0 : 10 * std::log10(255.0 * 255.0 / (s / n)); };
            R.P("  zona del objeto y bordes: %.2f dB | fondo: %.2f dB", ps(se[0], nn[0]), ps(se[1], nn[1]));
        }
        R.Check(pI > pB + 3.0 && pI > pN + 3.0, "El frame generado es claramente mejor que mezclar o repetir");
        {
            char msg[96];
            snprintf(msg, sizeof(msg), "Calidad del frame generado > %.0f dB", cs.minPsnr);
            R.Check(pI > cs.minPsnr, msg);
        }
        if (cs.sc.kind != 0 || cs.quality == 2) continue; // en Ultra el campo es de 1/8: solo se mide la imagen

        // vectores de movimiento
        std::vector<uint8_t> dummy;
        std::vector<float> mv;
        Tex& M = e.motion[e.finalMotion];
        Readback(e, M.t.Get(), dummy, &mv);
        auto at = [&](float fx, float fy, float& vx, float& vy) {
            // mediana de 3x3 texeles alrededor del punto (mide el campo, no un texel suelto)
            int x = std::min(M.w - 2, std::max(1, (int)(fx / W * M.w))), y = std::min(M.h - 2, std::max(1, (int)(fy / H * M.h)));
            float xs[9], ys[9];
            for (int i = 0; i < 9; i++)
            {
                size_t k = ((size_t)(y + i / 3 - 1) * M.w + (x + i % 3 - 1)) * 4;
                xs[i] = mv[k]; ys[i] = mv[k + 1];
            }
            std::sort(xs, xs + 9);
            std::sort(ys, ys + 9);
            vx = xs[4]; vy = ys[4];
        };
        float vx, vy;
        at(1500, 850, vx, vy);
        R.P("Vector fondo: (%.1f, %.1f) esperado (%.0f, %.0f)", vx, vy, cs.sc.bgV[0], cs.sc.bgV[1]);
        R.Check(std::fabs(vx - cs.sc.bgV[0]) < 2.5f && std::fabs(vy - cs.sc.bgV[1]) < 2.5f, "Movimiento del fondo correcto");
        float cx = cs.sc.obj0[0] + cs.t * cs.sc.objV[0] + cs.sc.objSize * 0.5f, cy = cs.sc.obj0[1] + cs.t * cs.sc.objV[1] + cs.sc.objSize * 0.5f;
        at(cx, cy, vx, vy);
        R.P("Vector objeto: (%.1f, %.1f) esperado (%.0f, %.0f)", vx, vy, cs.sc.objV[0], cs.sc.objV[1]);
        R.Check(std::fabs(vx - cs.sc.objV[0]) < 3.0f && std::fabs(vy - cs.sc.objV[1]) < 3.0f, "Movimiento del objeto correcto");
        at(150, 50, vx, vy);
        R.P("Vector HUD: (%.1f, %.1f) esperado (0, 0)", vx, vy);
        R.Check(std::fabs(vx) < 1.0f && std::fabs(vy) < 1.0f, "El HUD estatico no se mueve");
        // HUD nitido
        double hudSe = 0;
        int hudN = 0;
        for (int y = 30; y < 80; y++) for (int x = 30; x < 350; x++) for (int c = 0; c < 3; c++) { double d = (double)out[((size_t)y * W + x) * 4 + c] - G[((size_t)y * W + x) * 4 + c]; hudSe += d * d; hudN++; }
        double hudP = hudSe < 1e-9 ? 99.0 : 10 * std::log10(255.0 * 255.0 / (hudSe / hudN));
        R.P("PSNR del HUD: %.2f dB", hudP);
        R.Check(hudP > 35.0, "HUD sin distorsion");

        if (ci == 1 && !outDir.empty())
        {
            SavePng(outDir + L"\\caso1_A.png", A, W, H);
            SavePng(outDir + L"\\caso1_B.png", B, W, H);
            SavePng(outDir + L"\\caso1_esperado.png", G, W, H);
            SavePng(outDir + L"\\caso1_generado.png", out, W, H);
            SavePng(outDir + L"\\caso1_mezcla.png", blend, W, H);
        }
    }

    // deteccion de duplicados
    R.P("");
    R.P("== Deteccion de frames duplicados");
    {
        Render(cases[0].sc, W, H, 0.0f, A);
        Upload(e, e.slots[2].color.t.Get(), A, W);
        Upload(e, e.slots[3].color.t.Get(), A, W);
        e.BuildPyramid(2);
        e.BuildPyramid(3);
        e.Diff(2, 3);
        uint32_t mx = 0, sm = 0;
        e.DiffResult(mx, sm, true);
        R.P("Frames iguales: max=%u", mx);
        R.Check(mx <= 120, "Frames repetidos se detectan como duplicados");
        Render(cases[0].sc, W, H, 0.05f, B);
        Upload(e, e.slots[3].color.t.Get(), B, W);
        e.BuildPyramid(3);
        e.Diff(2, 3);
        e.DiffResult(mx, sm, true);
        R.P("Frames distintos (movimiento minimo): max=%u", mx);
        R.Check(mx > 120, "Frames nuevos se detectan como nuevos");
    }

    // FSR 1
    R.P("");
    R.P("== Escalado FSR 1 (1280x720 -> 1920x1080)");
    {
        const int sw = 1280, sh = 720;
        Tex src;
        MakeTex(e.dev.Get(), src, sw, sh, DXGI_FORMAT_B8G8R8A8_UNORM, false);
        Scene sc = cases[0].sc;
        Render(sc, sw, sh, 0.0f, A);
        Upload(e, src.t.Get(), A, sw);
        D3D11_TEXTURE2D_DESC td = {};
        td.Width = 1920; td.Height = 1080; td.MipLevels = 1; td.ArraySize = 1; td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1; td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_RENDER_TARGET;
        ComPtr<ID3D11Texture2D> rt;
        ComPtr<ID3D11RenderTargetView> rv;
        e.dev->CreateTexture2D(&td, nullptr, &rt);
        e.dev->CreateRenderTargetView(rt.Get(), nullptr, &rv);
        RECT dst = { 0, 0, 1920, 1080 };
        std::vector<uint8_t> fsr, bil;
        e.Draw(src.srv.Get(), sw, sh, rv.Get(), 1920, 1080, dst, 1, 5);
        Readback(e, rt.Get(), fsr);
        e.Draw(src.srv.Get(), sw, sh, rv.Get(), 1920, 1080, dst, 2, 5);
        Readback(e, rt.Get(), bil);
        auto grad = [&](const std::vector<uint8_t>& im) {
            double g = 0, mean = 0;
            for (int y = 100; y < 980; y++) for (int x = 100; x < 1820; x++)
            {
                const uint8_t* p = &im[((size_t)y * 1920 + x) * 4];
                g += std::abs((int)p[1] - (int)p[1 + 4]);
                mean += p[1];
            }
            return std::make_pair(g, mean / (880.0 * 1720.0));
        };
        auto gf = grad(fsr), gb = grad(bil);
        R.P("Detalle (gradiente) FSR=%.0f bilineal=%.0f | brillo medio FSR=%.1f bilineal=%.1f", gf.first, gb.first, gf.second, gb.second);
        R.Check(gf.first > gb.first * 1.05, "FSR da mas nitidez que el escalado bilineal");
        R.Check(std::fabs(gf.second - gb.second) < 3.0, "FSR conserva los colores");
        if (!outDir.empty()) { SavePng(outDir + L"\\fsr_1080p.png", fsr, 1920, 1080); SavePng(outDir + L"\\bilineal_1080p.png", bil, 1920, 1080); }
    }

    // Tiempos y simulacion Vega 8
    R.P("");
    R.P("== Simulacion de rendimiento en AMD Radeon Vega 8 (Ryzen 7 5875U, 16 GB DDR4 doble canal)");
    R.P("(modelo calculado con las unidades de textura, shaders y ancho de banda de la Vega 8;");
    R.P(" WARP mide en la CPU del servidor y solo sirve como referencia)");
    {
        // tiempo en WARP (referencia)
        int64_t t0 = QpcNow();
        int reps = 3;
        for (int i = 0; i < reps; i++)
        {
            e.slots[0].seq += 10; // fuerza recalcular movimiento
            e.Interpolate(0, 1, 0.5f, 0);
        }
        std::vector<uint8_t> tmp;
        Readback(e, e.gen.t.Get(), tmp);
        double warpRef = QpcToMs(QpcNow() - t0) / reps;
        R.P("Tiempo por frame generado en este servidor (%s): %.1f ms", e.warp ? "WARP/CPU" : "GPU", warpRef);
        struct Res { int w, h; const char* n; } res[] = { { 1920, 1080, "1080p" }, { 1600, 900, "900p" }, { 1280, 720, "720p" } };
        for (auto& r : res)
        {
            for (int q = 0; q < 3; q++)
            {
                double mo, wa, py, fs;
                CostModel(R, r.w, r.h, q, mo, wa, py, fs);
                double perReal = py + mo;  // por cada frame real (movimiento se calcula una vez)
                double perGen = wa;        // por cada frame generado
                double x2At30 = (perReal + perGen) * 30.0 / 10.0; // % de GPU usado a 30 FPS reales (x2)
                double ad45 = (perReal * 45 + perGen * 15 + fs * 0) / 10.0;
                R.P("%s %s: piramide %.2f ms, movimiento %.2f ms, warp %.2f ms, FSR %.2f ms -> x2 a 30 FPS usa ~%.0f%% de la GPU; adaptativo 45->60 ~%.0f%%",
                    r.n, q == 1 ? "Calidad    " : q == 2 ? "Ultra      " : "Rendimiento", py, mo, wa, fs, x2At30, ad45);
                if (r.w == 1920 && q == 0) R.Check(perReal + perGen < 6.0, "1080p modo Rendimiento cabe en la Vega 8 (< 6 ms = menos del 18% de la GPU a 30 FPS)");
                if (r.w == 1280 && q == 0) R.Check(perReal + perGen < 3.0, "720p + FSR modo Rendimiento es ligero en la Vega 8 (< 3 ms = menos del 9% de la GPU a 30 FPS)");
            }
        }
    }

    R.P("");
    R.P(R.fails == 0 ? "RESULTADO: TODO OK" : "RESULTADO: %d FALLOS", R.fails);
    if (R.f) fclose(R.f);
    CoUninitialize();
    return R.fails == 0 ? 0 : 1;
}

// ---------------------------------------------------------------------------
// Prueba en vivo: ventana animada a ~30 FPS + sesion completa (captura, overlay, presentacion)
// ---------------------------------------------------------------------------
static int g_frame = 0;
static LRESULT CALLBACK TestWndProc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    if (m == WM_TIMER) { g_frame++; InvalidateRect(h, nullptr, FALSE); return 0; }
    if (m == WM_PAINT)
    {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        RECT rc;
        GetClientRect(h, &rc);
        HDC mem = CreateCompatibleDC(dc);
        HBITMAP bmp = CreateCompatibleBitmap(dc, rc.right, rc.bottom);
        HGDIOBJ old = SelectObject(mem, bmp);
        for (int i = 0; i < 16; i++)
        {
            RECT b = { (i * 80 + g_frame * 6) % (rc.right + 80) - 80, 0, 0, rc.bottom };
            b.right = b.left + 40;
            HBRUSH br = CreateSolidBrush(RGB(40 + i * 12, 80, 200 - i * 8));
            FillRect(mem, &b, br);
            DeleteObject(br);
        }
        RECT sq = { 100 + (g_frame * 9) % 600, 150, 0, 0 };
        sq.right = sq.left + 120; sq.bottom = sq.top + 120;
        HBRUSH br = CreateSolidBrush(RGB(250, 220, 40));
        FillRect(mem, &sq, br);
        DeleteObject(br);
        BitBlt(dc, 0, 0, rc.right, rc.bottom, mem, 0, 0, SRCCOPY);
        SelectObject(mem, old);
        DeleteObject(bmp);
        DeleteDC(mem);
        EndPaint(h, &ps);
        return 0;
    }
    if (m == WM_ERASEBKGND) return 1;
    return DefWindowProcW(h, m, w, l);
}

static int LiveTest(const std::wstring& outDir, int secs)
{
    CreateDirectoryW(outDir.c_str(), nullptr);
    Report R;
    R.f = _wfopen((outDir + L"\\livetest.txt").c_str(), L"w");
    R.P("FrameGen Vega %s - prueba en vivo (%d s por modo)", kVersion, secs);
    WNDCLASSEXW wc = { sizeof(wc) };
    wc.lpfnWndProc = TestWndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"FGVTestGame";
    RegisterClassExW(&wc);
    HWND w = CreateWindowExW(0, L"FGVTestGame", L"Juego de prueba", WS_POPUP | WS_VISIBLE, 100, 100, 960, 540, nullptr, nullptr, wc.hInstance, nullptr);
    SetTimer(w, 1, 33, nullptr);
    SetForegroundWindow(w);
    for (int run = 0; run < 3; run++)
    {
        int mode = run == 1 ? 0 : 1;
        Config c = GetCfg();
        c.mode = mode;
        c.scale = run == 2 ? 1 : 0;
        c.showFps = 1;
        SetCfg(c);
        Session s;
        s.dumpPath = outDir + (run == 0 ? L"\\overlay_adaptativo.png" : run == 1 ? L"\\overlay_x2.png" : L"\\overlay_fsr.png");
        s.Start(w);
        int64_t end = QpcNow() + MsToQpc(secs * 1000.0);
        while (QpcNow() < end)
        {
            MSG msg;
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
            if (GetForegroundWindow() != w) SetForegroundWindow(w);
            Sleep(5);
        }
        s.Stop();
        R.P("Modo %s: candidatos=%d reales=%d duplicados=%d generados=%d presentados=%d estado=%d",
            run == 2 ? "adaptativo + FSR" : mode ? "adaptativo" : "x2", s.st.totalCand.load(), s.st.totalReal.load(), s.st.totalDup.load(), s.st.totalGen.load(), s.st.totalPresent.load(), s.st.ok.load());
        R.Check(s.st.totalReal > secs * 5, mode ? "Adaptativo: captura frames del juego" : "x2: captura frames del juego");
        R.Check(s.st.totalGen > secs, mode ? "Adaptativo: genera frames" : "x2: genera frames");
        R.Check(s.st.totalPresent > s.st.totalReal, mode ? "Adaptativo: muestra mas FPS que el juego" : "x2: muestra mas FPS que el juego");
    }
    DestroyWindow(w);
    R.P(R.fails == 0 ? "RESULTADO: TODO OK" : "RESULTADO: %d FALLOS", R.fails);
    if (R.f) fclose(R.f);
    return R.fails == 0 ? 0 : 1;
}
} // namespace selftest

// ============================================================================
// Interfaz principal (Win32)
// ============================================================================
enum
{
    IDC_MODE = 101, IDC_FPS, IDC_QUAL, IDC_SCALE, IDC_SHARP, IDC_SHOWFPS, IDC_STATUS, IDC_DELAY, IDC_LOG, IDC_SHARPLBL
};
static const int kHotkeyId = 1;
static HFONT g_font = nullptr;
static int g_delayLeft = 0;

static void UpdateStatusLabel()
{
    std::wstring s;
    { std::lock_guard<std::mutex> lk(g_statusMx); s = g_statusText; }
    SetDlgItemTextW(g_mainWnd, IDC_STATUS, s.c_str());
}

static void ToggleFor(HWND target)
{
    if (SessionActive()) { StopSession(); PostStatus(L"Desactivado. Pulsa Ctrl+Alt+F dentro del juego para activar."); return; }
    StopSession();
    if (!target || target == g_mainWnd || target == GetDesktopWindow() || target == GetShellWindow())
    {
        PostStatus(L"Primero haz clic en la ventana del juego y luego pulsa Ctrl+Alt+F.");
        return;
    }
    wchar_t title[256] = {};
    GetWindowTextW(target, title, 255);
    Log("Activando en: %ls", title);
    StartSession(target);
    PostStatus(std::wstring(L"Iniciando en: ") + title);
}

static void ReadControls(HWND h)
{
    Config c = GetCfg();
    c.mode = (int)SendDlgItemMessageW(h, IDC_MODE, CB_GETCURSEL, 0, 0);
    int fi = (int)SendDlgItemMessageW(h, IDC_FPS, CB_GETCURSEL, 0, 0);
    static const int fpsVals[] = { 0, 60, 75, 90, 120, 144 };
    c.targetFps = fpsVals[std::clamp(fi, 0, 5)];
    c.quality = (int)SendDlgItemMessageW(h, IDC_QUAL, CB_GETCURSEL, 0, 0);
    c.scale = (int)SendDlgItemMessageW(h, IDC_SCALE, CB_GETCURSEL, 0, 0);
    c.sharp = (int)SendDlgItemMessageW(h, IDC_SHARP, TBM_GETPOS, 0, 0);
    c.showFps = IsDlgButtonChecked(h, IDC_SHOWFPS) == BST_CHECKED;
    SetCfg(c);
    SaveCfg();
    wchar_t b[64];
    swprintf(b, 64, L"Nitidez FSR: %d", c.sharp);
    SetDlgItemTextW(h, IDC_SHARPLBL, b);
}

static LRESULT CALLBACK MainProc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    switch (m)
    {
    case WM_CREATE:
    {
        g_mainWnd = h;
        UINT dpi = GetDpiForWindow(h);
        auto S = [&](int v) { return MulDiv(v, (int)dpi, 96); };
        NONCLIENTMETRICSW ncm = { sizeof(ncm) };
        SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0);
        ncm.lfMessageFont.lfHeight = -S(15);
        g_font = CreateFontIndirectW(&ncm.lfMessageFont);
        int y = S(14);
        auto Lbl = [&](const wchar_t* t, int yy, int id = -1, int wdt = 200) {
            HWND c = CreateWindowW(L"STATIC", t, WS_CHILD | WS_VISIBLE, S(16), yy + S(4), S(wdt), S(22), h, (HMENU)(INT_PTR)id, nullptr, nullptr);
            SendMessageW(c, WM_SETFONT, (WPARAM)g_font, TRUE);
            return c;
        };
        auto Combo = [&](int id, int yy, std::initializer_list<const wchar_t*> items, int sel) {
            HWND c = CreateWindowW(L"COMBOBOX", L"", WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST | WS_TABSTOP | WS_VSCROLL, S(220), yy, S(300), S(300), h, (HMENU)(INT_PTR)id, nullptr, nullptr);
            SendMessageW(c, WM_SETFONT, (WPARAM)g_font, TRUE);
            for (auto it : items) SendMessageW(c, CB_ADDSTRING, 0, (LPARAM)it);
            SendMessageW(c, CB_SETCURSEL, sel, 0);
            return c;
        };
        Config c = GetCfg();
        Lbl(L"Modo de frame gen:", y);
        Combo(IDC_MODE, y, { L"x2 (doble de FPS)", L"Adaptativo (llega a los FPS objetivo)" }, c.mode);
        y += S(36);
        Lbl(L"FPS objetivo (adaptativo):", y);
        int fsel = 0;
        static const int fpsVals[] = { 0, 60, 75, 90, 120, 144 };
        for (int i = 0; i < 6; i++) if (fpsVals[i] == c.targetFps) fsel = i;
        Combo(IDC_FPS, y, { L"Hz de la pantalla", L"60", L"75", L"90", L"120", L"144" }, fsel);
        y += S(36);
        Lbl(L"Calidad del movimiento:", y);
        Combo(IDC_QUAL, y, { L"Rendimiento (recomendado Vega 8)", L"Calidad (más GPU)", L"Ultra rendimiento (juegos pesados)" }, c.quality);
        y += S(36);
        Lbl(L"Escalado:", y);
        Combo(IDC_SCALE, y, { L"Apagado (tamaño original)", L"FSR 1 (pantalla completa)", L"Bilineal (pantalla completa)" }, c.scale);
        y += S(36);
        Lbl(L"Nitidez FSR: 5", y, IDC_SHARPLBL);
        HWND tb = CreateWindowW(TRACKBAR_CLASSW, L"", WS_CHILD | WS_VISIBLE | TBS_AUTOTICKS | WS_TABSTOP, S(220), y, S(300), S(30), h, (HMENU)(INT_PTR)IDC_SHARP, nullptr, nullptr);
        SendMessageW(tb, TBM_SETRANGE, TRUE, MAKELPARAM(0, 10));
        SendMessageW(tb, TBM_SETPOS, TRUE, c.sharp);
        y += S(40);
        HWND cbx = CreateWindowW(L"BUTTON", L"Mostrar contador de FPS", WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX | WS_TABSTOP, S(16), y, S(300), S(24), h, (HMENU)IDC_SHOWFPS, nullptr, nullptr);
        SendMessageW(cbx, WM_SETFONT, (WPARAM)g_font, TRUE);
        CheckDlgButton(h, IDC_SHOWFPS, c.showFps ? BST_CHECKED : BST_UNCHECKED);
        y += S(36);
        HWND info = CreateWindowW(L"STATIC",
            L"1) Pon el juego en modo \"ventana sin bordes\" (borderless).\n"
            L"2) Haz clic en el juego y pulsa Ctrl+Alt+F para activar o desactivar.\n"
            L"   O usa el botón y cambia al juego antes de 5 segundos.\n"
            L"Consejo Vega 8: limita el juego a 30 FPS (x2) o 40-45 FPS (adaptativo).",
            WS_CHILD | WS_VISIBLE, S(16), y, S(510), S(80), h, nullptr, nullptr, nullptr);
        SendMessageW(info, WM_SETFONT, (WPARAM)g_font, TRUE);
        y += S(88);
        HWND bt = CreateWindowW(L"BUTTON", L"Activar en 5 segundos", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON | WS_TABSTOP, S(16), y, S(240), S(32), h, (HMENU)IDC_DELAY, nullptr, nullptr);
        SendMessageW(bt, WM_SETFONT, (WPARAM)g_font, TRUE);
        HWND bl = CreateWindowW(L"BUTTON", L"Abrir carpeta del log", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON | WS_TABSTOP, S(280), y, S(240), S(32), h, (HMENU)IDC_LOG, nullptr, nullptr);
        SendMessageW(bl, WM_SETFONT, (WPARAM)g_font, TRUE);
        y += S(44);
        HWND st = CreateWindowW(L"STATIC", L"Listo. Pulsa Ctrl+Alt+F dentro del juego para activar.", WS_CHILD | WS_VISIBLE | SS_LEFT, S(16), y, S(510), S(44), h, (HMENU)IDC_STATUS, nullptr, nullptr);
        SendMessageW(st, WM_SETFONT, (WPARAM)g_font, TRUE);
        ReadControls(h);
        if (!RegisterHotKey(h, kHotkeyId, MOD_CONTROL | MOD_ALT | MOD_NOREPEAT, 'F'))
            PostStatus(L"Aviso: Ctrl+Alt+F ya lo usa otro programa. Usa el botón \"Activar en 5 segundos\".");
        return 0;
    }
    case WM_COMMAND:
        if (LOWORD(w) == IDC_DELAY)
        {
            if (SessionActive()) { ToggleFor(nullptr); return 0; }
            g_delayLeft = 5;
            SetTimer(h, 2, 1000, nullptr);
            PostStatus(L"Cambia al juego... se activa en 5 s");
            return 0;
        }
        if (LOWORD(w) == IDC_LOG)
        {
            ShellExecuteW(h, L"open", AppDataDir().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            return 0;
        }
        if (HIWORD(w) == CBN_SELCHANGE || HIWORD(w) == BN_CLICKED) ReadControls(h);
        return 0;
    case WM_HSCROLL:
        ReadControls(h);
        return 0;
    case WM_TIMER:
        if (w == 2)
        {
            g_delayLeft--;
            if (g_delayLeft <= 0) { KillTimer(h, 2); ToggleFor(GetForegroundWindow()); }
            else { wchar_t b[80]; swprintf(b, 80, L"Cambia al juego... se activa en %d s", g_delayLeft); PostStatus(b); }
        }
        if (w == 3 && SessionActive() && g_session->st.ok == 1)
        {
            wchar_t b[160];
            int gx = g_session->st.gpuMsX100.load();
            swprintf(b, 160, L"Activo: real %d FPS → salida %d FPS | GPU %d.%02d ms por frame generado. Ctrl+Alt+F para desactivar.",
                g_session->st.realFps.load(), g_session->st.outFps.load(), gx / 100, gx % 100);
            PostStatus(b);
        }
        return 0;
    case WM_HOTKEY:
        if (w == kHotkeyId) ToggleFor(GetForegroundWindow());
        return 0;
    case WM_APP_STATUS:
        UpdateStatusLabel();
        return 0;
    case WM_CTLCOLORSTATIC:
        SetBkMode((HDC)w, TRANSPARENT);
        return (LRESULT)GetSysColorBrush(COLOR_WINDOW);
    case WM_DESTROY:
        StopSession();
        UnregisterHotKey(h, kHotkeyId);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

static std::wstring ArgAfter(int argc, wchar_t** argv, const wchar_t* flag, const wchar_t* def)
{
    for (int i = 1; i < argc - 1; i++) if (wcscmp(argv[i], flag) == 0) return argv[i + 1];
    return def;
}
static bool HasArg(int argc, wchar_t** argv, const wchar_t* flag)
{
    for (int i = 1; i < argc; i++) if (wcscmp(argv[i], flag) == 0) return true;
    return false;
}

int WINAPI wWinMain(HINSTANCE hi, HINSTANCE, PWSTR, int show)
{
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    LogOpen(AppDataDir() + L"\\log.txt");
    Log("FrameGen Vega %s", kVersion);
    LoadCfg();

    if (HasArg(argc, argv, L"--selftest"))
    {
        std::wstring out = ArgAfter(argc, argv, L"--selftest", L"selftest_out");
        return selftest::Run(out, HasArg(argc, argv, L"--warp"));
    }
    if (HasArg(argc, argv, L"--livetest"))
    {
        std::wstring out = ArgAfter(argc, argv, L"--livetest", L"selftest_out");
        return selftest::LiveTest(out, 6);
    }

    HANDLE single = CreateMutexW(nullptr, TRUE, L"FrameGenVegaSingleInstance");
    if (GetLastError() == ERROR_ALREADY_EXISTS)
    {
        HWND other = FindWindowW(L"FrameGenVegaMain", nullptr);
        if (other) { ShowWindow(other, SW_RESTORE); SetForegroundWindow(other); }
        return 0;
    }

    INITCOMMONCONTROLSEX icc = { sizeof(icc), ICC_BAR_CLASSES | ICC_STANDARD_CLASSES };
    InitCommonControlsEx(&icc);
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    WNDCLASSEXW wc = { sizeof(wc) };
    wc.lpfnWndProc = MainProc;
    wc.hInstance = hi;
    wc.lpszClassName = L"FrameGenVegaMain";
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.hbrBackground = GetSysColorBrush(COLOR_WINDOW);
    wc.hIcon = LoadIcon(hi, MAKEINTRESOURCE(1));
    if (!wc.hIcon) wc.hIcon = LoadIcon(nullptr, IDI_APPLICATION);
    RegisterClassExW(&wc);

    UINT dpi = GetDpiForSystem();
    int ww = MulDiv(560, (int)dpi, 96), wh = MulDiv(530, (int)dpi, 96);
    HWND h = CreateWindowExW(0, wc.lpszClassName, L"FrameGen Vega 1.0 - Frame Generation para gráficos integrados", WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
        CW_USEDEFAULT, CW_USEDEFAULT, ww, wh, nullptr, nullptr, hi, nullptr);
    ShowWindow(h, show);
    UpdateWindow(h);
    SetTimer(h, 3, 1000, nullptr);

    if (HasArg(argc, argv, L"--uishot"))
    {
        // solo pruebas: guarda una imagen de la ventana principal
        std::wstring out = ArgAfter(argc, argv, L"--uishot", L"selftest_out");
        CreateDirectoryW(out.c_str(), nullptr);
        int64_t end = QpcNow() + MsToQpc(1200);
        MSG m2;
        while (QpcNow() < end) { while (PeekMessageW(&m2, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&m2); DispatchMessageW(&m2); } Sleep(10); }
        RECT wr;
        GetWindowRect(h, &wr);
        int W = wr.right - wr.left, H = wr.bottom - wr.top;
        HDC sdc = GetDC(nullptr);
        HDC mdc = CreateCompatibleDC(sdc);
        BITMAPINFO bi = {};
        bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
        bi.bmiHeader.biWidth = W;
        bi.bmiHeader.biHeight = -H;
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        void* bits = nullptr;
        HBITMAP bmp = CreateDIBSection(sdc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
        HGDIOBJ old = SelectObject(mdc, bmp);
        PrintWindow(h, mdc, 2 /* PW_RENDERFULLCONTENT */);
        std::vector<uint8_t> img((uint8_t*)bits, (uint8_t*)bits + (size_t)W * H * 4);
        for (size_t i = 3; i < img.size(); i += 4) img[i] = 255;
        selftest::SavePng(out + L"\\ui.png", img, W, H);
        SelectObject(mdc, old);
        DeleteObject(bmp);
        DeleteDC(mdc);
        ReleaseDC(nullptr, sdc);
        DestroyWindow(h);
        return 0;
    }

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0)
    {
        if (!IsDialogMessageW(h, &msg)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
    }
    CoUninitialize();
    if (single) CloseHandle(single);
    return 0;
}
