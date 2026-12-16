// lowres_nr.h - Neural Rendering on a shrunken copy of the centre screen.
// Included by hook.cpp after the VRS section (uses Log, g_cfg, Call, Barrier, SetSub, GetUI, g_origOMSetRT).
//
// EVO runs DLSS NR in place on the centre third of a 3-screen-wide 8-bit image, and NR's cost follows
// the number of pixels. With [lowres] Enable=1 the hook instead:
//   A (before the centre NR call): draws the centre third, scaled down by Scale, into a scratch
//     texture ("in"), copies that into a second scratch texture ("io") and points NR's Color and
//     Output at "io", so NR works on fewer pixels;
//   B (at the next NR call on the same command list, i.e. the right screen's, which the hook skips
//     anyway): adds (io - in), scaled back up, onto the full-resolution centre third. Only what NR
//     changed is scaled up, so the sharp detail of the original image stays.
// The hook's stubs tail-jump into NVIDIA's code and never get control back after it, so step B runs
// at the first command the game (not NVIDIA's NR DLL) records on that command list afterwards:
// ResourceBarrier, OMSetRenderTargets, CopyResource, CopyTextureRegion or Close (vtable hooks,
// installed the first time low-res NR is used), or at the next NR call, whichever comes first.
#pragma once
#include <intrin.h>

namespace lr
{
typedef HRESULT(WINAPI *PFN_D3DCompile)(LPCVOID, SIZE_T, LPCSTR, const void *, void *, LPCSTR, LPCSTR, UINT, UINT, ID3DBlob **, ID3DBlob **);
typedef HRESULT(WINAPI *PFN_SerializeRS)(const D3D12_ROOT_SIGNATURE_DESC *, D3D_ROOT_SIGNATURE_VERSION, ID3DBlob **, ID3DBlob **);

static const char kShader[] =
    "cbuffer C : register(b0) { float4 a; float4 b; float4 c; };\n"
    "Texture2D t0 : register(t0); Texture2D t1 : register(t1); SamplerState s : register(s0);\n"
    "struct V { float4 p : SV_Position; float2 uv : TEXCOORD0; };\n"
    "V vs(uint id : SV_VertexID) { V o; float2 q = float2((id << 1) & 2, id & 2); o.uv = q;\n"
    "  o.p = float4(q * float2(2, -2) + float2(-1, 1), 0, 1); return o; }\n"
    "float4 psDown(V i) : SV_Target { float2 uv = clamp(i.uv * a.xy + a.zw, b.xy, b.zw); return t0.SampleLevel(s, uv, 0); }\n"
    "float4 psDelta(V i) : SV_Target { float2 uv = clamp(i.uv * a.xy + a.zw, b.xy, b.zw);\n"
    "  float3 d = (t0.SampleLevel(s, uv, 0).rgb - t1.SampleLevel(s, uv, 0).rgb) * c.x; return float4(max(d, 0), 0); }\n";

static const int kSets = 16; // descriptor sets (ring): 3 SRVs + 2 RTVs each

struct Grave
{
    ID3D12Resource *r;
    double ms;
};

struct State
{
    bool failed;      // gave up (logged once)
    int drops;        // frames whose step B could not run
    ID3D12Device *dev;
    ID3D12RootSignature *rs;
    ID3D12PipelineState *psoDown, *psoAdd, *psoSub;
    DXGI_FORMAT psoFmt;
    ID3D12DescriptorHeap *srvHeap, *rtvHeap;
    UINT srvInc, rtvInc;
    ID3D12Resource *in, *io; // scratch textures, one screen in size
    UINT tw, th;
    DXGI_FORMAT tfmt;
    unsigned ioState;
    int set;                // current descriptor set
    ID3D12Resource *setTex; // game texture the current set was written for
    Grave grave[8];
    // step B waiting
    volatile bool pending;
    int hooks; // 0 = not tried, 1 = command list hooks in, -1 = failed
    ID3D12GraphicsCommandList *pcmd;
    double pms;
    ID3D12Resource *pC;
    unsigned px, py, pw, ph, lw, lh;
    bool sizeSet, resetSet;
    unsigned savedW, savedH;
    bool wasLow; // previous centre frame used low-res (for the history reset on a switch)
    // stats
    double statMs;
    unsigned applied, dropped, viaHook;
};
static State g;

static DXGI_FORMAT ViewFormat(DXGI_FORMAT f)
{
    switch (f)
    {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
    case DXGI_FORMAT_R10G10B10A2_UNORM:
        return DXGI_FORMAT_R10G10B10A2_UNORM;
    default:
        return DXGI_FORMAT_UNKNOWN;
    }
}

static void Fail(const char *why)
{
    if (!g.failed)
        Log("[lowres] %s: low-res NR switched off, NR runs at full resolution", why);
    g.failed = true;
    g.pending = false;
}

static void Bury(ID3D12Resource *r, double nowMs)
{
    if (!r)
        return;
    for (Grave &x : g.grave)
        if (!x.r)
        {
            x.r = r;
            x.ms = nowMs;
            return;
        }
    // table full: the oldest has long been unused
    g.grave[0].r->Release();
    g.grave[0].r = r;
    g.grave[0].ms = nowMs;
}

static void Reap(double nowMs)
{
    for (Grave &x : g.grave)
        if (x.r && nowMs - x.ms > 3000.0)
        {
            x.r->Release();
            x.r = nullptr;
        }
}

static bool Compile(PFN_D3DCompile comp, const char *entry, const char *target, ID3DBlob **out)
{
    ID3DBlob *err = nullptr;
    HRESULT hr = comp(kShader, sizeof(kShader) - 1, "lowres_nr", nullptr, nullptr, entry, target, 0, 0, out, &err);
    if (FAILED(hr))
        Log("[lowres] shader %s failed (0x%08lX): %s", entry, (unsigned long)hr, err ? (const char *)err->GetBufferPointer() : "?");
    if (err)
        err->Release();
    return SUCCEEDED(hr);
}

static bool InitPipeline(ID3D12Device *dev, DXGI_FORMAT fmt)
{
    if (g.psoDown && g.psoFmt == fmt)
        return true;
    if (g.psoDown)
        return false; // format changed mid-run: not handled
    HMODULE hc = LoadLibraryW(L"d3dcompiler_47.dll");
    PFN_D3DCompile comp = hc ? (PFN_D3DCompile)GetProcAddress(hc, "D3DCompile") : nullptr;
    HMODULE hd = GetModuleHandleW(L"d3d12.dll");
    PFN_SerializeRS ser = hd ? (PFN_SerializeRS)GetProcAddress(hd, "D3D12SerializeRootSignature") : nullptr;
    if (!comp || !ser)
    {
        Log("[lowres] d3dcompiler_47.dll or D3D12SerializeRootSignature not found");
        return false;
    }
    ID3DBlob *vs = nullptr, *pd = nullptr, *pl = nullptr, *rsb = nullptr, *err = nullptr;
    bool ok = Compile(comp, "vs", "vs_5_0", &vs) && Compile(comp, "psDown", "ps_5_0", &pd) && Compile(comp, "psDelta", "ps_5_0", &pl);

    if (ok)
    {
        D3D12_DESCRIPTOR_RANGE range = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 0, 0, 0};
        D3D12_ROOT_PARAMETER rp[2] = {};
        rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        rp[0].Constants.ShaderRegister = 0;
        rp[0].Constants.Num32BitValues = 12;
        rp[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        rp[1].DescriptorTable.NumDescriptorRanges = 1;
        rp[1].DescriptorTable.pDescriptorRanges = &range;
        rp[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        D3D12_STATIC_SAMPLER_DESC ss = {};
        ss.Filter = D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT;
        ss.AddressU = ss.AddressV = ss.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        ss.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
        ss.MaxLOD = D3D12_FLOAT32_MAX;
        ss.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        D3D12_ROOT_SIGNATURE_DESC rd = {2, rp, 1, &ss, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        ok = SUCCEEDED(ser(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &rsb, &err)) &&
             SUCCEEDED(dev->CreateRootSignature(0, rsb->GetBufferPointer(), rsb->GetBufferSize(), IID_PPV_ARGS(&g.rs)));
        if (!ok)
            Log("[lowres] root signature failed");
    }
    for (int i = 0; ok && i < 3; ++i)
    {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC d = {};
        d.pRootSignature = g.rs;
        d.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
        ID3DBlob *ps = i == 0 ? pd : pl;
        d.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
        D3D12_RENDER_TARGET_BLEND_DESC &b = d.BlendState.RenderTarget[0];
        b.RenderTargetWriteMask = i == 0 ? D3D12_COLOR_WRITE_ENABLE_ALL
                                         : (D3D12_COLOR_WRITE_ENABLE_RED | D3D12_COLOR_WRITE_ENABLE_GREEN | D3D12_COLOR_WRITE_ENABLE_BLUE);
        if (i > 0)
        {
            b.BlendEnable = TRUE;
            b.SrcBlend = b.DestBlend = D3D12_BLEND_ONE;
            b.SrcBlendAlpha = D3D12_BLEND_ZERO;
            b.DestBlendAlpha = D3D12_BLEND_ONE;
            b.BlendOp = i == 1 ? D3D12_BLEND_OP_ADD : D3D12_BLEND_OP_REV_SUBTRACT; // 2: dest - src
            b.BlendOpAlpha = D3D12_BLEND_OP_ADD;
        }
        d.SampleMask = 0xFFFFFFFFu;
        d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        d.NumRenderTargets = 1;
        d.RTVFormats[0] = fmt;
        d.SampleDesc.Count = 1;
        ID3D12PipelineState **dst = i == 0 ? &g.psoDown : (i == 1 ? &g.psoAdd : &g.psoSub);
        ok = SUCCEEDED(dev->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(dst)));
        if (!ok)
            Log("[lowres] pipeline %d failed", i);
    }
    if (ok)
    {
        D3D12_DESCRIPTOR_HEAP_DESC hd1 = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, (UINT)kSets * 3, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
        D3D12_DESCRIPTOR_HEAP_DESC hd2 = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, (UINT)kSets * 2, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
        ok = SUCCEEDED(dev->CreateDescriptorHeap(&hd1, IID_PPV_ARGS(&g.srvHeap))) && SUCCEEDED(dev->CreateDescriptorHeap(&hd2, IID_PPV_ARGS(&g.rtvHeap)));
        g.srvInc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        g.rtvInc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        if (!ok)
            Log("[lowres] descriptor heaps failed");
    }
    for (ID3DBlob *x : {vs, pd, pl, rsb, err})
        if (x)
            x->Release();
    if (ok)
    {
        g.psoFmt = fmt;
        g.set = -1;
        dev->AddRef();
        g.dev = dev;
    }
    return ok;
}

static bool InitTextures(ID3D12Device *dev, const D3D12_RESOURCE_DESC &game, UINT w, UINT h, double nowMs)
{
    if (g.in && g.io && g.tw == w && g.th == h && g.tfmt == game.Format && g.ioState == g_cfg.lrState)
        return true;
    Bury(g.in, nowMs);
    Bury(g.io, nowMs);
    g.in = g.io = nullptr;
    g.setTex = nullptr;
    D3D12_HEAP_PROPERTIES hp = {};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC d = game; // same format and flags as the game's NR image
    d.Alignment = 0;
    d.Width = w;
    d.Height = h;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.SampleDesc.Count = 1;
    d.SampleDesc.Quality = 0;
    d.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    HRESULT h1 = dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, (D3D12_RESOURCE_STATES)g_cfg.lrState, nullptr, IID_PPV_ARGS(&g.io));
    d.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    HRESULT h2 = dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr, IID_PPV_ARGS(&g.in));
    if (FAILED(h1) || FAILED(h2))
    {
        Log("[lowres] scratch textures %ux%u fmt %d failed (0x%08lX, 0x%08lX)", w, h, (int)game.Format, (unsigned long)h1, (unsigned long)h2);
        return false;
    }
    g.tw = w;
    g.th = h;
    g.tfmt = game.Format;
    g.ioState = g_cfg.lrState;
    Log("[lowres] scratch textures ready: 2 x %ux%u fmt %d (%.0f MB)", w, h, (int)game.Format, 2.0 * w * h * 4 / 1048576.0);
    return true;
}

// Descriptor set for (game texture, io, in): SRVs [game, io, in], RTVs [in, game].
static void EnsureSet(ID3D12Resource *gameTex, DXGI_FORMAT vf)
{
    if (g.set >= 0 && g.setTex == gameTex)
        return;
    g.set = (g.set + 1) % kSets;
    g.setTex = gameTex;
    D3D12_SHADER_RESOURCE_VIEW_DESC sd = {};
    sd.Format = vf;
    sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sd.Texture2D.MipLevels = 1;
    D3D12_CPU_DESCRIPTOR_HANDLE s = g.srvHeap->GetCPUDescriptorHandleForHeapStart();
    s.ptr += (SIZE_T)g.set * 3 * g.srvInc;
    ID3D12Resource *srvs[3] = {gameTex, g.io, g.in};
    for (int i = 0; i < 3; ++i)
    {
        g.dev->CreateShaderResourceView(srvs[i], &sd, s);
        s.ptr += g.srvInc;
    }
    D3D12_RENDER_TARGET_VIEW_DESC rd = {};
    rd.Format = vf;
    rd.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    D3D12_CPU_DESCRIPTOR_HANDLE r = g.rtvHeap->GetCPUDescriptorHandleForHeapStart();
    r.ptr += (SIZE_T)g.set * 2 * g.rtvInc;
    ID3D12Resource *rtvs[2] = {g.in, gameTex};
    for (int i = 0; i < 2; ++i)
    {
        // straight to the driver: the VRS hook must not learn these views
        if (g_origCreateRTV)
            g_origCreateRTV(g.dev, rtvs[i], &rd, r);
        else
            g.dev->CreateRenderTargetView(rtvs[i], &rd, r);
        r.ptr += g.rtvInc;
    }
}

static void BindCommon(ID3D12GraphicsCommandList *cmd, int rtvIdx, unsigned x, unsigned y, unsigned w, unsigned h)
{
    if (g_vrsInstalled == 1)
    {
        ID3D12GraphicsCommandList5 *c5 = (ID3D12GraphicsCommandList5 *)cmd; // same object: checked at VRS install
        c5->RSSetShadingRateImage(nullptr);
        c5->RSSetShadingRate(D3D12_SHADING_RATE_1X1, nullptr);
    }
    cmd->SetDescriptorHeaps(1, &g.srvHeap);
    cmd->SetGraphicsRootSignature(g.rs);
    cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    D3D12_VIEWPORT vp = {(float)x, (float)y, (float)w, (float)h, 0.f, 1.f};
    D3D12_RECT sc = {(LONG)x, (LONG)y, (LONG)(x + w), (LONG)(y + h)};
    cmd->RSSetViewports(1, &vp);
    cmd->RSSetScissorRects(1, &sc);
    D3D12_CPU_DESCRIPTOR_HANDLE r = g.rtvHeap->GetCPUDescriptorHandleForHeapStart();
    r.ptr += ((SIZE_T)g.set * 2 + (SIZE_T)rtvIdx) * g.rtvInc;
    if (g_origOMSetRT)
        g_origOMSetRT(cmd, 1, &r, FALSE, nullptr);
    else
        cmd->OMSetRenderTargets(1, &r, FALSE, nullptr);
}

static D3D12_GPU_DESCRIPTOR_HANDLE Table(int first)
{
    D3D12_GPU_DESCRIPTOR_HANDLE h = g.srvHeap->GetGPUDescriptorHandleForHeapStart();
    h.ptr += ((UINT64)g.set * 3 + (UINT64)first) * g.srvInc;
    return h;
}

// Step A. Returns true if NR was pointed at the low-res copy.
static void InstallHooks(ID3D12GraphicsCommandList *cmd);

static bool BeginInner(ID3D12GraphicsCommandList *cmd, NVSDK_NGX_Parameter *p, const Call *c, unsigned sx, unsigned sy, unsigned sw,
                       unsigned sh, double nowMs)
{
    if (g.failed || g.pending)
        return false;
    if (cmd->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT)
        return false;
    const D3D12_RESOURCE_DESC &cd = c->color.d;
    const DXGI_FORMAT vf = ViewFormat(cd.Format);
    if (vf == DXGI_FORMAT_UNKNOWN || !(cd.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) || cd.SampleDesc.Count != 1)
    {
        Fail("the game's NR image is not an 8/10-bit render target");
        return false;
    }
    const unsigned W = (unsigned)cd.Width, H = cd.Height;
    if (!sw || !sh || sx + sw > W || sy + sh > H)
        return false;
    double scale = g_cfg.lrScale;
    if (scale < 0.5)
        scale = 0.5; // below half size one bilinear tap per pixel skips source pixels
    if (scale >= 0.999)
        return false;
    const unsigned lw = ((unsigned)(sw * scale + 0.5) + 1) & ~1u, lh = ((unsigned)(sh * scale + 0.5) + 1) & ~1u;
    if (lw < 64 || lh < 64 || lw > sw || lh > sh)
        return false;

    ID3D12Device *dev = g.dev;
    ID3D12Device *got = nullptr;
    if (!dev)
    {
        if (FAILED(cmd->GetDevice(IID_PPV_ARGS(&got))) || !got)
            return false;
        dev = got;
    }
    bool ok = InitPipeline(dev, vf) && InitTextures(dev, cd, sw, sh, nowMs);
    if (got)
        got->Release();
    if (!ok)
    {
        Fail("could not set up the GPU resources");
        return false;
    }
    EnsureSet(c->color.r, vf);
    Reap(nowMs);
    if (!g.hooks)
        InstallHooks(cmd);

    const unsigned gs = g_cfg.lrState; // state the game's NR image (and our "io") is in around the NR call
    const unsigned psr = (unsigned)D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, rt = (unsigned)D3D12_RESOURCE_STATE_RENDER_TARGET;
    D3D12_RESOURCE_BARRIER b[3];
    int nb = 0;
    if (gs != psr)
        Barrier(&b[nb++], c->color.r, gs, psr);
    Barrier(&b[nb++], g.in, psr, rt);
    cmd->ResourceBarrier((UINT)nb, b);

    BindCommon(cmd, 0, 0, 0, lw, lh);
    cmd->SetPipelineState(g.psoDown);
    const float k[12] = {(float)sw / W, (float)sh / H, (float)sx / W, (float)sy / H,
                         (sx + 0.5f) / W, (sy + 0.5f) / H, (sx + sw - 0.5f) / W, (sy + sh - 0.5f) / H, 0, 0, 0, 0};
    cmd->SetGraphicsRoot32BitConstants(0, 12, k, 0);
    cmd->SetGraphicsRootDescriptorTable(1, Table(0));
    cmd->DrawInstanced(3, 1, 0, 0);

    nb = 0;
    if (gs != psr)
        Barrier(&b[nb++], c->color.r, psr, gs);
    Barrier(&b[nb++], g.in, rt, (unsigned)D3D12_RESOURCE_STATE_COPY_SOURCE);
    Barrier(&b[nb++], g.io, gs, (unsigned)D3D12_RESOURCE_STATE_COPY_DEST);
    cmd->ResourceBarrier((UINT)nb, b);
    D3D12_TEXTURE_COPY_LOCATION dl = {}, sl = {};
    dl.pResource = g.io;
    dl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    sl.pResource = g.in;
    sl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    D3D12_BOX box = {0, 0, 0, lw, lh, 1};
    cmd->CopyTextureRegion(&dl, 0, 0, 0, &sl, &box);
    Barrier(&b[0], g.in, (unsigned)D3D12_RESOURCE_STATE_COPY_SOURCE, psr);
    Barrier(&b[1], g.io, (unsigned)D3D12_RESOURCE_STATE_COPY_DEST, gs);
    cmd->ResourceBarrier(2, b);

    // NR now works in place on "io"
    p->Set("DLSSNR.Color", g.io);
    p->Set("DLSSNR.Output", g.io);
    SetSub(p, "DLSSNR.Color", 0, 0, lw, lh);
    SetSub(p, "DLSSNR.Output", 0, 0, lw, lh);
    g.sizeSet = false;
    if (g_cfg.lrSetSize)
    {
        unsigned ow = 0, oh = 0;
        if (GetUI(p, "DLSSNR.Width", &ow) && GetUI(p, "DLSSNR.Height", &oh))
        {
            g.savedW = ow;
            g.savedH = oh;
            g.sizeSet = true;
            p->Set("DLSSNR.Width", lw);
            p->Set("DLSSNR.Height", lh);
        }
    }
    g.resetSet = false;
    if (!g.wasLow)
    {
        p->Set("DLSSNR.Reset", 1u); // NR's history is from the other resolution
        g.resetSet = true;
        Log("[lowres] on: centre %ux%u -> NR at %ux%u (%.0f%% of the pixels)", sw, sh, lw, lh, 100.0 * lw * lh / ((double)sw * sh));
    }
    g.wasLow = true;

    g.pcmd = cmd;
    g.pms = nowMs;
    g.pC = c->color.r;
    g.px = sx;
    g.py = sy;
    g.pw = sw;
    g.ph = sh;
    g.lw = lw;
    g.lh = lh;
    g.pending = true; // last: the command list hooks look at it
    return true;
}

// Step B: add what NR changed onto the full-resolution image.
static void ApplyInner(ID3D12GraphicsCommandList *cmd)
{
    const unsigned gs = g.ioState;
    const unsigned psr = (unsigned)D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, rt = (unsigned)D3D12_RESOURCE_STATE_RENDER_TARGET;
    D3D12_RESOURCE_BARRIER b[2];
    int nb = 0;
    if (gs != psr)
        Barrier(&b[nb++], g.io, gs, psr);
    if (gs != rt)
        Barrier(&b[nb++], g.pC, gs, rt);
    if (nb)
        cmd->ResourceBarrier((UINT)nb, b);

    BindCommon(cmd, 1, g.px, g.py, g.pw, g.ph);
    float k[12] = {(float)g.lw / g.tw, (float)g.lh / g.th, 0, 0,
                   0.5f / g.tw, 0.5f / g.th, (g.lw - 0.5f) / g.tw, (g.lh - 0.5f) / g.th, (float)g_cfg.lrStrength, 0, 0, 0};
    cmd->SetGraphicsRootDescriptorTable(1, Table(1)); // t0 = io (after NR), t1 = in (before NR)
    cmd->SetPipelineState(g.psoAdd);
    cmd->SetGraphicsRoot32BitConstants(0, 12, k, 0);
    cmd->DrawInstanced(3, 1, 0, 0);
    k[8] = -k[8];
    cmd->SetPipelineState(g.psoSub);
    cmd->SetGraphicsRoot32BitConstants(0, 12, k, 0);
    cmd->DrawInstanced(3, 1, 0, 0);

    nb = 0;
    if (gs != psr)
        Barrier(&b[nb++], g.io, psr, gs);
    if (gs != rt)
        Barrier(&b[nb++], g.pC, rt, gs);
    if (nb)
        cmd->ResourceBarrier((UINT)nb, b);
    g.applied++;
}

static void Apply(ID3D12GraphicsCommandList *cmd)
{
    __try
    {
        ApplyInner(cmd);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        Fail("exception while applying the NR result");
    }
}

// ---- command list hooks: run step B at the game's first command after the NR call
typedef HRESULT(STDMETHODCALLTYPE *PFN_Close)(ID3D12GraphicsCommandList *);
typedef void(STDMETHODCALLTYPE *PFN_CopyRegion)(ID3D12GraphicsCommandList *, const D3D12_TEXTURE_COPY_LOCATION *, UINT, UINT, UINT,
                                                const D3D12_TEXTURE_COPY_LOCATION *, const D3D12_BOX *);
typedef void(STDMETHODCALLTYPE *PFN_CopyRes)(ID3D12GraphicsCommandList *, ID3D12Resource *, ID3D12Resource *);
typedef void(STDMETHODCALLTYPE *PFN_Barrier)(ID3D12GraphicsCommandList *, UINT, const D3D12_RESOURCE_BARRIER *);
static PFN_Close oClose;
static PFN_CopyRegion oCopyRegion;
static PFN_CopyRes oCopyRes;
static PFN_Barrier oBarrier;
static PFN_OMSetRT oOMSet;

// ret = return address of the hooked call: commands recorded by NVIDIA's NR DLL itself are part of
// the NR call, not the game's first command after it.
static inline void Check(ID3D12GraphicsCommandList *cl, void *ret)
{
    if (!g.pending || cl != g.pcmd)
        return;
    const BYTE *nb = (const BYTE *)g_nrBase;
    if (nb && (const BYTE *)ret >= nb && (const BYTE *)ret < nb + g_nrSize)
        return;
    HMODULE hm = nullptr; // any other NVIDIA NGX module counts as part of the NR call too
    wchar_t mod[MAX_PATH];
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)ret, &hm) &&
        GetModuleFileNameW(hm, mod, MAX_PATH))
    {
        _wcslwr_s(mod, MAX_PATH);
        if (wcsstr(mod, L"nvngx"))
            return;
    }
    g.pending = false;
    g.viaHook++;
    Apply(cl);
}

static HRESULT STDMETHODCALLTYPE HkClose(ID3D12GraphicsCommandList *cl)
{
    Check(cl, _ReturnAddress());
    return oClose(cl);
}
static void STDMETHODCALLTYPE HkCopyRegion(ID3D12GraphicsCommandList *cl, const D3D12_TEXTURE_COPY_LOCATION *d, UINT x, UINT y, UINT z,
                                           const D3D12_TEXTURE_COPY_LOCATION *s, const D3D12_BOX *b)
{
    Check(cl, _ReturnAddress());
    oCopyRegion(cl, d, x, y, z, s, b);
}
static void STDMETHODCALLTYPE HkCopyRes(ID3D12GraphicsCommandList *cl, ID3D12Resource *d, ID3D12Resource *s)
{
    Check(cl, _ReturnAddress());
    oCopyRes(cl, d, s);
}
static void STDMETHODCALLTYPE HkBarrier(ID3D12GraphicsCommandList *cl, UINT n, const D3D12_RESOURCE_BARRIER *b)
{
    Check(cl, _ReturnAddress());
    oBarrier(cl, n, b);
}
static void STDMETHODCALLTYPE HkOMSet(ID3D12GraphicsCommandList *cl, UINT n, const D3D12_CPU_DESCRIPTOR_HANDLE *r, BOOL single,
                                      const D3D12_CPU_DESCRIPTOR_HANDLE *dsv)
{
    Check(cl, _ReturnAddress());
    oOMSet(cl, n, r, single, dsv);
}

static void InstallHooks(ID3D12GraphicsCommandList *cmd)
{
    void **vt = *(void ***)cmd;
    void *o = nullptr;
    // the originals must be in place before another thread can reach a hook
    oClose = (PFN_Close)vt[9];
    oCopyRegion = (PFN_CopyRegion)vt[16];
    oCopyRes = (PFN_CopyRes)vt[17];
    oBarrier = (PFN_Barrier)vt[26];
    oOMSet = (PFN_OMSetRT)vt[46];
    bool ok = PatchSlot(vt, 9, (void *)HkClose, &o) && PatchSlot(vt, 16, (void *)HkCopyRegion, &o) && PatchSlot(vt, 17, (void *)HkCopyRes, &o) &&
         PatchSlot(vt, 26, (void *)HkBarrier, &o) && PatchSlot(vt, 46, (void *)HkOMSet, &o);
    g.hooks = ok ? 1 : -1;
    Log("[lowres] command list hooks %s (Close, CopyTextureRegion, CopyResource, ResourceBarrier, OMSetRenderTargets)",
        ok ? "installed" : "FAILED: the NR result is applied at the next NR call only");
}

// At the start of every NR call: tidy the game's parameter block, and run step B if no command list
// hook got to it (the next NR call on the same list, e.g. the right screen's).
static void FlushInner(ID3D12GraphicsCommandList *cmd, NVSDK_NGX_Parameter *p, double nowMs)
{
    const bool wasPending = g.pending;
    g.pending = false;
    if (g.pC)
    {
        // undo what step A left in the parameter block, in case the game doesn't set these every call
        ID3D12Resource *r = nullptr;
        if (g.io && NgxOk(p->Get("DLSSNR.Color", &r)) && r == g.io)
        {
            p->Set("DLSSNR.Color", g.pC);
            p->Set("DLSSNR.Output", g.pC);
            SetSub(p, "DLSSNR.Color", g.px, g.py, g.pw, g.ph);
            SetSub(p, "DLSSNR.Output", g.px, g.py, g.pw, g.ph);
            static bool told = false;
            if (!told)
            {
                told = true;
                Log("[lowres] note: the game does not set NR's Color every call; restored it");
            }
        }
        if (g.sizeSet)
        {
            p->Set("DLSSNR.Width", g.savedW);
            p->Set("DLSSNR.Height", g.savedH);
            g.sizeSet = false;
        }
        if (g.resetSet)
        {
            p->Set("DLSSNR.Reset", 0u);
            g.resetSet = false;
        }
    }
    if (!wasPending)
        return;
    if (cmd != g.pcmd || nowMs - g.pms > g_cfg.lrMaxWaitMs)
    {
        g.dropped++;
        if (++g.drops <= 3)
            Log("[lowres] nothing followed the centre's NR call on its command list in time (%s, %.2f ms): that frame's centre has no NR",
                cmd != g.pcmd ? "other list" : "same list", nowMs - g.pms);
        if (g.drops >= 30)
            Fail("the NR result could not be applied 30 times");
        return;
    }
    ApplyInner(cmd);
}

static void Stats(double nowMs)
{
    if (g.statMs == 0.0)
    {
        g.statMs = nowMs;
        return;
    }
    const double dt = (nowMs - g.statMs) / 1000.0;
    if (dt < g_cfg.statsSeconds)
        return;
    g.statMs = nowMs;
    if (g.applied || g.dropped)
        Log("[lowres] %s, NR at %ux%u of %ux%u | per s: %.1f applied (%.1f at the game's next command), %.1f dropped",
            g.failed ? "FAILED" : (g_lowRes ? "ON" : "off"), g.lw, g.lh, g.pw, g.ph, g.applied / dt, g.viaHook / dt, g.dropped / dt);
    g.applied = g.dropped = g.viaHook = 0;
}
} // namespace lr

static bool LowResBegin(ID3D12GraphicsCommandList *cmd, NVSDK_NGX_Parameter *p, const Call *c, unsigned sx, unsigned sy, unsigned sw, unsigned sh)
{
    const bool want = g_lowRes && c->color.ok && c->color.r == c->output.r;
    if (want && lr::BeginInner(cmd, p, c, sx, sy, sw, sh, NowMs()))
        return true;
    if (lr::g.wasLow)
    {
        lr::g.wasLow = false;
        p->Set("DLSSNR.Reset", 1u); // back to full resolution: NR's history is from the low-res image
        Log("[lowres] off: NR on the centre at full resolution");
    }
    return false;
}

static void LowResFlush(ID3D12GraphicsCommandList *cmd, const NVSDK_NGX_Parameter *p, double nowMs)
{
    __try
    {
        lr::FlushInner(cmd, const_cast<NVSDK_NGX_Parameter *>(p), nowMs);
        lr::Stats(nowMs);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        lr::Fail("exception while applying the NR result");
    }
}
