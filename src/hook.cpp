// evo-dlss-hook: version.dll proxy for Assetto Corsa EVO.
//
// EVO runs DLSS through NVIDIA Streamline; the NGX core in the driver loads
// NVIDIA's signed nvngx_dlss.dll (Super Resolution) and nvngx_dlssnr.dll
// (DLSS 5 Neural Rendering) from the EVO folder. Those files stay untouched.
// This DLL is loaded by EVO as version.dll (it forwards every version.dll
// function to System32) and watches DLL loads. When NVIDIA's DLLs load it
// points some of their exports (export table + a jump page next to the module)
// at its own pre-hooks, which always end by JUMPING to NVIDIA's original code:
//
//   nvngx_dlss.dll   CreateFeature: force the DLSS SR render preset (default L)
//                    on every quality mode before DLSS is created.
//   nvngx_dlssnr.dll Evaluate: run Neural Rendering on the centre screen only,
//                    side screens get the plain image (port of the AC
//                    dlssnr-centre proxy):
//                      * one wide triple image -> copy the side thirds
//                        Color->Output, NR only on the centre third through
//                        DLSSNR's subrect parameters
//                      * one call per screen   -> centre forwarded, sides copied
//
// Config, log and hotkey: <EVO>\evo-dlss\evo_dlss.ini / evo_dlss.log, README.md.

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <wctype.h>
#include <math.h>
#include "hotkey_text.h"
#include "osd.h"
#include <initializer_list>

// ---------------------------------------------------------------------------
// Minimal NGX declarations. NVSDK_NGX_Parameter must keep the exact
// declaration order of nvsdk_ngx_defs.h so MSVC builds the same vtable.
// ---------------------------------------------------------------------------
typedef int NVSDK_NGX_Result;
static const unsigned NGX_FAIL = 0xBAD00000u;
static inline bool NgxOk(NVSDK_NGX_Result r) { return (((unsigned)r) & 0xFFF00000u) != NGX_FAIL; }

struct NVSDK_NGX_Handle { unsigned int Id; };
struct ID3D11Resource;

struct NVSDK_NGX_Parameter
{
    virtual void Set(const char *InName, unsigned long long InValue) = 0;
    virtual void Set(const char *InName, float InValue) = 0;
    virtual void Set(const char *InName, double InValue) = 0;
    virtual void Set(const char *InName, unsigned int InValue) = 0;
    virtual void Set(const char *InName, int InValue) = 0;
    virtual void Set(const char *InName, ID3D11Resource *InValue) = 0;
    virtual void Set(const char *InName, ID3D12Resource *InValue) = 0;
    virtual void Set(const char *InName, void *InValue) = 0;

    virtual NVSDK_NGX_Result Get(const char *InName, unsigned long long *OutValue) const = 0;
    virtual NVSDK_NGX_Result Get(const char *InName, float *OutValue) const = 0;
    virtual NVSDK_NGX_Result Get(const char *InName, double *OutValue) const = 0;
    virtual NVSDK_NGX_Result Get(const char *InName, unsigned int *OutValue) const = 0;
    virtual NVSDK_NGX_Result Get(const char *InName, int *OutValue) const = 0;
    virtual NVSDK_NGX_Result Get(const char *InName, ID3D11Resource **OutValue) const = 0;
    virtual NVSDK_NGX_Result Get(const char *InName, ID3D12Resource **OutValue) const = 0;
    virtual NVSDK_NGX_Result Get(const char *InName, void **OutValue) const = 0;

    virtual void Reset() = 0;
};

// NVSDK_NGX_Feature (nvsdk_ngx_defs.h): SuperSampling = 1; DLSSNR reports 18.
static const int NGX_FEATURE_SUPERSAMPLING = 1;
static const int NGX_FEATURE_NR = 18;

// ---------------------------------------------------------------------------
// Tables shared with stubs.asm
// ---------------------------------------------------------------------------
extern "C" void *g_verFns[16];
extern "C" void *g_ngxFns[16];
enum
{
    NGX_SR_CREATE = 0,
    NGX_NR_INITEXT = 1,
    NGX_NR_CREATE = 2,
    NGX_NR_EVAL = 3,
    NGX_NR_RELEASE = 4,
    NGX_SR_EVAL = 5,
    NGX_SR_RELEASE = 6,
};
extern "C" void Hook_SR_CreateFeature();
extern "C" void Hook_SR_EvaluateFeature();
extern "C" void Hook_SR_ReleaseFeature();
extern "C" void Hook_NR_Init_Ext();
extern "C" void Hook_NR_CreateFeature();
extern "C" void Hook_NR_EvaluateFeature();
extern "C" void Hook_NR_ReleaseFeature();

static const char *const kVerNames[] = {
    "GetFileVersionInfoA",     "GetFileVersionInfoByHandle", "GetFileVersionInfoExA", "GetFileVersionInfoExW",
    "GetFileVersionInfoSizeA", "GetFileVersionInfoSizeExA",  "GetFileVersionInfoSizeExW", "GetFileVersionInfoSizeW",
    "GetFileVersionInfoW",     "VerFindFileA",               "VerFindFileW",          "VerInstallFileA",
    "VerInstallFileW",         "VerQueryValueA",             "VerQueryValueW",
};
enum
{
    VER_GetFileVersionInfoSizeW = 7,
    VER_GetFileVersionInfoW = 8,
    VER_VerQueryValueW = 14,
};

// ---------------------------------------------------------------------------
// Globals
// ---------------------------------------------------------------------------
static HMODULE g_self = nullptr;
static wchar_t g_selfPath[MAX_PATH];
static wchar_t g_root[MAX_PATH];
static wchar_t g_cfgDir[MAX_PATH];
static wchar_t g_iniPath[MAX_PATH];
static wchar_t g_logPath[MAX_PATH];

static HANDLE g_log = INVALID_HANDLE_VALUE;
static SRWLOCK g_logLock = SRWLOCK_INIT;
static SRWLOCK g_verLock = SRWLOCK_INIT;
static volatile LONG g_verState = 0;
static LARGE_INTEGER g_qpf, g_t0;

// hooked NVIDIA modules
static void *volatile g_srBase = nullptr;
static void *volatile g_nrBase = nullptr;
static volatile SIZE_T g_nrSize = 0;
static wchar_t g_srPath[MAX_PATH];
static wchar_t g_nrPath[MAX_PATH];
static volatile LONG g_srVersionLogged = 0;
static volatile LONG g_nrVersionLogged = 0;

struct Config
{
    // [preset]
    unsigned preset;        // DLSS SR preset forced at create (0 = leave EVO's choice; 12 = L); centre screen
    unsigned sidePreset;    // preset for the side screens' DLSS features (same as preset unless set)
    // [centre]
    int nrHook;             // 0 = do not hook nvngx_dlssnr.dll at all
    int mode;               // 0 = pass-through (full NR), 1 = centre-only NR, 2 = NR off (copy only)
    int centreViewIndex;
    int expectedViews;
    double centreTolerance;
    double regionStart;
    double regionEnd;
    double wideAspect;
    double frameGapMs;
    unsigned colorState;
    unsigned outputState;
    HotkeyDef hkCycle;      // cycles Mode 1 -> 0 -> 2 -> 1
    HotkeyDef hkMode[3];    // jump straight to Mode 0 / 1 / 2 (vk 0 = none)
    double osdSeconds;      // on-screen mode text after a shortcut switch (0 = none)
    int logEvaluates;
    double statsSeconds;
    // [vrs]
    int vrsEnable;          // coarse shading on the side screens (0 = off, not even installed)
    unsigned vrsRate;       // D3D12_SHADING_RATE for the side thirds (0x5 = 2x2)
    int vrsLdr;             // 1 = also passes that write only 8/10-bit targets (final image, UI)
    int vrsHotkeyVK;        // Ctrl+Shift+<key> toggles it live (0 = no hotkey)
    // [lowres]
    int lrEnable;           // NR on a shrunken copy of the centre screen
    double lrScale;         // side length of the copy, 0.5 .. 1.0 of the screen
    double lrStrength;      // how much of NR's change is applied (1 = all)
    unsigned lrState;       // D3D12 state EVO's NR image is in around the NR call
    int lrSetSize;          // 1 = also set DLSSNR.Width/Height to the copy's size
    double lrMaxWaitMs;     // longest wait for the NR call that follows the centre's
    HotkeyDef hkLowRes;     // toggles it live
    HotkeyDef hkPanel;      // opens/closes the in-game settings panel
};
static Config g_cfg;
static volatile LONG g_mode = 1;
static volatile LONG g_vrsOn = 1;
static volatile LONG g_lowRes = 0;
static volatile LONG g_iniDirty = 0; // the settings panel wrote the ini: reload at once
static void PanelPoll();
static bool g_lowResKeyWasDown = false;
static void VrsInstallDevice(ID3D12Device *devIn, const char *where);
static FILETIME g_iniTime;
static LARGE_INTEGER g_lastIniCheck;
static bool g_hotWasDown = false;
static bool g_modeKeyWasDown[3] = {false, false, false};
static char g_hotkeyProblems[256] = "";

static const char *ModeName(int m)
{
    switch (m)
    {
    case 0: return "full NR (pass-through)";
    case 1: return "centre-only NR";
    case 2: return "NR off (copy only)";
    default: return "?";
    }
}

static char PresetLetter(unsigned v) { return (v >= 1 && v <= 26) ? (char)('A' + v - 1) : '-'; }

// ---------------------------------------------------------------------------
// Logging
// ---------------------------------------------------------------------------
static double NowMs()
{
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return (double)(t.QuadPart - g_t0.QuadPart) * 1000.0 / (double)g_qpf.QuadPart;
}

static void Log(const char *fmt, ...)
{
    if (g_log == INVALID_HANDLE_VALUE)
        return;
    char buf[2048];
    int n = _snprintf_s(buf, sizeof(buf), _TRUNCATE, "%10.1f  ", NowMs());
    if (n < 0)
        n = 0;
    va_list ap;
    va_start(ap, fmt);
    int m = _vsnprintf_s(buf + n, sizeof(buf) - (size_t)n - 2, _TRUNCATE, fmt, ap);
    va_end(ap);
    if (m < 0)
        m = (int)strlen(buf + n);
    n += m;
    buf[n++] = '\r';
    buf[n++] = '\n';
    AcquireSRWLockExclusive(&g_logLock);
    DWORD written = 0;
    WriteFile(g_log, buf, (DWORD)n, &written, nullptr);
    ReleaseSRWLockExclusive(&g_logLock);
}

// ---------------------------------------------------------------------------
// Paths / config
// ---------------------------------------------------------------------------
static void DirOf(const wchar_t *path, wchar_t *out, size_t cap)
{
    wcsncpy_s(out, cap, path, _TRUNCATE);
    wchar_t *s = wcsrchr(out, L'\\');
    if (!s)
        s = wcsrchr(out, L'/');
    if (s)
        *s = 0;
}

static bool FileExists(const wchar_t *p)
{
    DWORD a = GetFileAttributesW(p);
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

static bool DirExists(const wchar_t *p)
{
    DWORD a = GetFileAttributesW(p);
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}

static void IniStr(const wchar_t *sec, const wchar_t *key, const wchar_t *def, wchar_t *out, DWORD cap)
{
    GetPrivateProfileStringW(sec, key, def, out, cap, g_iniPath);
    wchar_t *c = wcschr(out, L';');
    if (c)
        *c = 0;
    size_t len = wcslen(out);
    while (len && (out[len - 1] == L' ' || out[len - 1] == L'\t'))
        out[--len] = 0;
}

static long IniLong(const wchar_t *sec, const wchar_t *key, long def)
{
    wchar_t buf[64];
    IniStr(sec, key, L"", buf, 64);
    if (!buf[0])
        return def;
    return (long)wcstol(buf, nullptr, 0);
}

static unsigned IniUInt(const wchar_t *sec, const wchar_t *key, unsigned def)
{
    wchar_t buf[64];
    IniStr(sec, key, L"", buf, 64);
    if (!buf[0])
        return def;
    return (unsigned)wcstoul(buf, nullptr, 0);
}

static double IniDouble(const wchar_t *sec, const wchar_t *key, double def)
{
    wchar_t buf[64];
    IniStr(sec, key, L"", buf, 64);
    if (!buf[0])
        return def;
    return _wtof(buf);
}

// "L" -> 12, "12" -> 12, "0"/"off"/"default"/"" -> 0
static unsigned ParsePreset(const wchar_t *s)
{
    while (*s == L' ' || *s == L'\t')
        ++s;
    if (!*s)
        return 0;
    if (iswalpha(*s) && !iswalpha(s[1]))
    {
        wchar_t c = (wchar_t)towupper(*s);
        return (unsigned)(c - L'A' + 1);
    }
    if (_wcsnicmp(s, L"off", 3) == 0 || _wcsnicmp(s, L"default", 7) == 0)
        return 0;
    return (unsigned)wcstoul(s, nullptr, 0);
}

// "2x2" -> D3D12_SHADING_RATE_2X2 (0x5); unknown -> 2x2
static unsigned ParseRate(const wchar_t *s)
{
    while (*s == L' ' || *s == L'\t')
        ++s;
    if (!s[0] || !s[1] || !s[2])
        return 0x5;
    int a = s[0] - L'0', b = s[2] - L'0';
    if ((s[1] != L'x' && s[1] != L'X') || (a != 1 && a != 2 && a != 4) || (b != 1 && b != 2 && b != 4))
        return 0x5;
    if (a == 1 && b == 4)
        b = 2;
    if (a == 4 && b == 1)
        a = 2;
    int la = a == 1 ? 0 : (a == 2 ? 1 : 2), lb = b == 1 ? 0 : (b == 2 ? 1 : 2);
    return (unsigned)((la << 2) | lb);
}

static const char *RateName(unsigned r)
{
    switch (r)
    {
    case 0x0: return "1x1 (full)";
    case 0x1: return "1x2";
    case 0x4: return "2x1";
    case 0x5: return "2x2";
    case 0x6: return "2x4";
    case 0x9: return "4x2";
    case 0xA: return "4x4";
    default: return "?";
    }
}

// Reads a "Ctrl+Shift+N" style shortcut. A key that isn't in the ini gets def; one that can't be read
// is noted in g_hotkeyProblems (logged) and gets def too.
static HotkeyDef IniHotkey(const wchar_t *sec, const wchar_t *key, const wchar_t *def)
{
    wchar_t buf[128];
    IniStr(sec, key, L"\x01", buf, 128);
    HotkeyDef h = {0, false, false, false};
    if (wcscmp(buf, L"\x01") == 0)
    {
        ParseHotkey(def, &h);
        return h;
    }
    if (!ParseHotkey(buf, &h))
    {
        char note[128];
        _snprintf_s(note, sizeof(note), _TRUNCATE, " %ls=\"%ls\"", key, buf);
        strncat_s(g_hotkeyProblems, sizeof(g_hotkeyProblems), note, _TRUNCATE);
        ParseHotkey(def, &h);
    }
    return h;
}

static void LoadConfig()
{
    Config c;
    g_hotkeyProblems[0] = 0;
    wchar_t ps[32];
    IniStr(L"preset", L"Preset", L"L", ps, 32);
    c.preset = ParsePreset(ps);
    if (c.preset > 26)
        c.preset = 0;
    IniStr(L"preset", L"SidePreset", L"", ps, 32);
    c.sidePreset = ps[0] ? ParsePreset(ps) : c.preset;
    if (c.sidePreset > 26)
        c.sidePreset = c.preset;

    c.nrHook = (int)IniLong(L"centre", L"Enable", 1);
    c.mode = (int)IniLong(L"centre", L"Mode", 1);
    c.centreViewIndex = (int)IniLong(L"centre", L"CentreViewIndex", 1);
    c.expectedViews = (int)IniLong(L"centre", L"ExpectedViews", 3);
    c.centreTolerance = IniDouble(L"centre", L"CentreTolerance", 0.17);
    c.regionStart = IniDouble(L"centre", L"RegionStart", 1.0 / 3.0);
    c.regionEnd = IniDouble(L"centre", L"RegionEnd", 2.0 / 3.0);
    c.wideAspect = IniDouble(L"centre", L"WideAspect", 2.5);
    c.frameGapMs = IniDouble(L"centre", L"FrameGapMs", 4.0);
    c.colorState = IniUInt(L"centre", L"ColorState", (unsigned)(D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE));
    c.outputState = IniUInt(L"centre", L"OutputState", (unsigned)D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    {
        // Old ini files have HotkeyVK / HotkeyCtrl / HotkeyShift / HotkeyAlt instead of Hotkey=Ctrl+Shift+N.
        HotkeyDef old = {(int)IniLong(L"centre", L"HotkeyVK", 0x4E), IniLong(L"centre", L"HotkeyCtrl", 1) != 0,
                         IniLong(L"centre", L"HotkeyShift", 1) != 0, IniLong(L"centre", L"HotkeyAlt", 0) != 0};
        if (old.vk < 0 || old.vk > 255)
            old.vk = 0;
        char oldName[64];
        HotkeyName(old, oldName, sizeof(oldName));
        wchar_t oldW[64];
        _snwprintf_s(oldW, 64, _TRUNCATE, L"%hs", oldName);
        c.hkCycle = IniHotkey(L"centre", L"Hotkey", old.vk ? oldW : L"none");
        c.hkMode[0] = IniHotkey(L"centre", L"HotkeyFull", L"");
        c.hkMode[1] = IniHotkey(L"centre", L"HotkeyCentre", L"");
        c.hkMode[2] = IniHotkey(L"centre", L"HotkeyOff", L"");
    }
    c.osdSeconds = IniDouble(L"centre", L"OsdSeconds", 2.0);
    c.logEvaluates = (int)IniLong(L"centre", L"LogEvaluates", 30);
    c.statsSeconds = IniDouble(L"centre", L"StatsSeconds", 5.0);

    c.lrEnable = (int)IniLong(L"lowres", L"Enable", 0);
    c.lrScale = IniDouble(L"lowres", L"Scale", 0.667);
    c.lrStrength = IniDouble(L"lowres", L"Strength", 1.0);
    c.lrState = IniUInt(L"lowres", L"ImageState", (unsigned)D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    c.lrSetSize = (int)IniLong(L"lowres", L"SetSize", 0);
    c.lrMaxWaitMs = IniDouble(L"lowres", L"MaxWaitMs", 5.0);
    c.hkLowRes = IniHotkey(L"lowres", L"Hotkey", L"Ctrl+Shift+R");
    c.hkPanel = IniHotkey(L"panel", L"Hotkey", L"Ctrl+Shift+D");
    c.vrsEnable = (int)IniLong(L"vrs", L"Enable", 1);
    wchar_t rs[32];
    IniStr(L"vrs", L"SideRate", L"2x2", rs, 32);
    c.vrsRate = ParseRate(rs);
    c.vrsHotkeyVK = (int)IniLong(L"vrs", L"HotkeyVK", 0x56);
    c.vrsLdr = (int)IniLong(L"vrs", L"LdrPasses", 0);

    if (c.mode < 0 || c.mode > 2)
        c.mode = 1;
    if (c.expectedViews < 1 || c.expectedViews > 8)
        c.expectedViews = 3;
    if (c.centreViewIndex < 0 || c.centreViewIndex >= c.expectedViews)
        c.centreViewIndex = c.expectedViews / 2;
    if (c.regionStart < 0.0)
        c.regionStart = 0.0;
    if (c.regionEnd > 1.0)
        c.regionEnd = 1.0;
    if (c.regionEnd <= c.regionStart + 0.01)
    {
        c.regionStart = 1.0 / 3.0;
        c.regionEnd = 2.0 / 3.0;
    }
    if (c.statsSeconds < 0.5)
        c.statsSeconds = 0.5;
    g_cfg = c;
}

static void LogConfig(const char *why)
{
    Log("[config] %s: Preset=%c (%u) SidePreset=%c (%u) | NR hook %s, Mode=%d (%s) CentreViewIndex=%d ExpectedViews=%d "
        "Region=[%.4f, %.4f) WideAspect=%.2f FrameGapMs=%.2f ColorState=0x%X OutputState=0x%X",
        why, PresetLetter(g_cfg.preset), g_cfg.preset, PresetLetter(g_cfg.sidePreset), g_cfg.sidePreset,
        g_cfg.nrHook ? "on" : "OFF", g_cfg.mode, ModeName(g_cfg.mode),
        g_cfg.centreViewIndex, g_cfg.expectedViews, g_cfg.regionStart, g_cfg.regionEnd, g_cfg.wideAspect, g_cfg.frameGapMs,
        g_cfg.colorState, g_cfg.outputState);
    {
        char cyc[64], full[64], centre[64], off[64];
        HotkeyName(g_cfg.hkCycle, cyc, sizeof(cyc));
        HotkeyName(g_cfg.hkMode[0], full, sizeof(full));
        HotkeyName(g_cfg.hkMode[1], centre, sizeof(centre));
        HotkeyName(g_cfg.hkMode[2], off, sizeof(off));
        Log("[config] %s: NR shortcuts: cycle %s, centre-only %s, full NR %s, NR off %s; on-screen text %.1f s", why, cyc, centre,
            full, off, g_cfg.osdSeconds);
        if (g_hotkeyProblems[0])
            Log("WARNING: couldn't read these shortcuts, kept the defaults:%s (write them like Ctrl+Shift+N, Alt+F9, F10, Num1)", g_hotkeyProblems);
    }
    Log("[config] %s: VRS on side screens %s, SideRate %s, hotkey Ctrl+Shift+0x%02X", why, g_cfg.vrsEnable ? "on" : "OFF",
        RateName(g_cfg.vrsRate), g_cfg.vrsHotkeyVK);
    char lrKey[64];
    HotkeyName(g_cfg.hkLowRes, lrKey, sizeof(lrKey));
    char pnKey[64];
    HotkeyName(g_cfg.hkPanel, pnKey, sizeof(pnKey));
    Log("[config] %s: settings panel shortcut %s", why, pnKey);
    Log("[config] %s: low-res NR %s, Scale %.3f, Strength %.2f, ImageState 0x%X, SetSize %d, shortcut %s", why, g_cfg.lrEnable ? "on" : "OFF",
        g_cfg.lrScale, g_cfg.lrStrength, g_cfg.lrState, g_cfg.lrSetSize, lrKey);
}

static void ReloadConfigIfChanged()
{
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    if (now.QuadPart - g_lastIniCheck.QuadPart <= g_qpf.QuadPart && !InterlockedExchange(&g_iniDirty, 0))
        return;
    g_lastIniCheck = now;
    WIN32_FILE_ATTRIBUTE_DATA fa;
    if (GetFileAttributesExW(g_iniPath, GetFileExInfoStandard, &fa) && CompareFileTime(&fa.ftLastWriteTime, &g_iniTime) != 0)
    {
        g_iniTime = fa.ftLastWriteTime;
        LoadConfig();
        g_mode = g_cfg.mode;
        g_vrsOn = g_cfg.vrsEnable ? 1 : 0;
        g_lowRes = g_cfg.lrEnable ? 1 : 0;
        LogConfig("reloaded");
    }
}

// ---------------------------------------------------------------------------
// version.dll forwarding
// ---------------------------------------------------------------------------
extern "C" void VerEnsureReal()
{
    if (g_verState != 0)
        return;
    AcquireSRWLockExclusive(&g_verLock);
    if (g_verState == 0)
    {
        wchar_t sys[MAX_PATH], path[MAX_PATH];
        GetSystemDirectoryW(sys, MAX_PATH);
        _snwprintf_s(path, MAX_PATH, _TRUNCATE, L"%s\\version.dll", sys);
        HMODULE h = LoadLibraryExW(path, nullptr, 0);
        if (h)
        {
            for (int i = 0; i < (int)(sizeof(kVerNames) / sizeof(kVerNames[0])); ++i)
                g_verFns[i] = (void *)GetProcAddress(h, kVerNames[i]);
            g_verState = 1;
        }
        else
        {
            g_verState = -1;
        }
    }
    ReleaseSRWLockExclusive(&g_verLock);
}

static void LogFileVersion(const char *what, const wchar_t *path)
{
    VerEnsureReal();
    typedef DWORD(WINAPI * PFN_Size)(LPCWSTR, LPDWORD);
    typedef BOOL(WINAPI * PFN_Info)(LPCWSTR, DWORD, DWORD, LPVOID);
    typedef BOOL(WINAPI * PFN_Query)(LPCVOID, LPCWSTR, LPVOID *, PUINT);
    PFN_Size fSize = (PFN_Size)g_verFns[VER_GetFileVersionInfoSizeW];
    PFN_Info fInfo = (PFN_Info)g_verFns[VER_GetFileVersionInfoW];
    PFN_Query fQuery = (PFN_Query)g_verFns[VER_VerQueryValueW];
    if (!fSize || !fInfo || !fQuery)
        return;
    DWORD dummy = 0, sz = fSize(path, &dummy);
    if (!sz || sz > 1 << 20)
        return;
    void *buf = HeapAlloc(GetProcessHeap(), 0, sz);
    if (!buf)
        return;
    if (fInfo(path, 0, sz, buf))
    {
        VS_FIXEDFILEINFO *fi = nullptr;
        UINT len = 0;
        if (fQuery(buf, L"\\", (LPVOID *)&fi, &len) && fi && len >= sizeof(*fi))
            Log("%s file version %u.%u.%u.%u: %ls", what, HIWORD(fi->dwFileVersionMS), LOWORD(fi->dwFileVersionMS),
                HIWORD(fi->dwFileVersionLS), LOWORD(fi->dwFileVersionLS), path);
    }
    HeapFree(GetProcessHeap(), 0, buf);
}

// ---------------------------------------------------------------------------
// Export-table hooks
// ---------------------------------------------------------------------------
// A page of jumps inside the module's +2 GB window (export RVAs are 32-bit).
static BYTE *AllocNear(BYTE *base, SIZE_T imageSize)
{
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    ULONG_PTR gran = si.dwAllocationGranularity;
    ULONG_PTR a = ((ULONG_PTR)base + imageSize + gran - 1) & ~(gran - 1);
    ULONG_PTR limit = (ULONG_PTR)base + 0x7FF00000ull;
    while (a < limit)
    {
        MEMORY_BASIC_INFORMATION mbi;
        if (!VirtualQuery((void *)a, &mbi, sizeof(mbi)))
            break;
        ULONG_PTR rbase = (ULONG_PTR)mbi.BaseAddress, rend = rbase + mbi.RegionSize;
        if (mbi.State == MEM_FREE)
        {
            ULONG_PTR cand = (rbase + gran - 1) & ~(gran - 1);
            if (cand + 4096 <= rend && cand + 4096 < limit)
            {
                void *p = VirtualAlloc((void *)cand, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
                if (p)
                    return (BYTE *)p;
            }
        }
        if (rend <= a)
            break;
        a = rend;
    }
    return nullptr;
}

// Points export `name` of the module at a jump to `hook`; the original address
// goes to g_ngxFns[idx] first, so the hook can jump on.
static bool HookExport(BYTE *base, BYTE *page, int slot, const char *name, void *hook, int idx)
{
    IMAGE_DOS_HEADER *dos = (IMAGE_DOS_HEADER *)base;
    IMAGE_NT_HEADERS *nt = (IMAGE_NT_HEADERS *)(base + dos->e_lfanew);
    IMAGE_DATA_DIRECTORY dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    if (!dir.VirtualAddress)
        return false;
    IMAGE_EXPORT_DIRECTORY *ed = (IMAGE_EXPORT_DIRECTORY *)(base + dir.VirtualAddress);
    DWORD *funcs = (DWORD *)(base + ed->AddressOfFunctions);
    DWORD *names = (DWORD *)(base + ed->AddressOfNames);
    WORD *ords = (WORD *)(base + ed->AddressOfNameOrdinals);
    for (DWORD i = 0; i < ed->NumberOfNames; ++i)
    {
        if (strcmp((const char *)(base + names[i]), name) != 0)
            continue;
        WORD fi = ords[i];
        if (fi >= ed->NumberOfFunctions)
            return false;
        DWORD rva = funcs[fi];
        if (rva >= dir.VirtualAddress && rva < dir.VirtualAddress + dir.Size)
            return false; // forwarder
        g_ngxFns[idx] = base + rva;

        BYTE *t = page + slot * 16;
        t[0] = 0xFF; // jmp qword ptr [rip+0]
        t[1] = 0x25;
        *(DWORD *)(t + 2) = 0;
        *(void **)(t + 6) = hook;

        DWORD old;
        if (!VirtualProtect(&funcs[fi], sizeof(DWORD), PAGE_READWRITE, &old))
            return false;
        funcs[fi] = (DWORD)(t - base);
        VirtualProtect(&funcs[fi], sizeof(DWORD), old, &old);
        return true;
    }
    return false;
}

struct HookSpec
{
    const char *name;
    void *hook;
    int idx;
};

static int HookModule(const char *what, BYTE *base, SIZE_T size, const HookSpec *specs, int n)
{
    BYTE *page = AllocNear(base, size);
    if (!page)
    {
        Log("ERROR: %s: no free memory near the module for the jump page; not hooked", what);
        return 0;
    }
    int ok = 0;
    for (int i = 0; i < n; ++i)
    {
        bool h = HookExport(base, page, i, specs[i].name, specs[i].hook, specs[i].idx);
        Log("  %s %s: %s (original %p)", what, specs[i].name, h ? "hooked" : "NOT FOUND", h ? g_ngxFns[specs[i].idx] : nullptr);
        ok += h ? 1 : 0;
    }
    DWORD old;
    VirtualProtect(page, 4096, PAGE_EXECUTE_READ, &old);
    FlushInstructionCache(GetCurrentProcess(), page, 4096);
    return ok;
}

// ---------------------------------------------------------------------------
// DLL load notifications
// ---------------------------------------------------------------------------
static void SrForgetAll();

struct UNICODE_STR
{
    USHORT Length;
    USHORT MaximumLength;
    PWSTR Buffer;
};
struct LDR_NOTIF_DATA
{
    ULONG Flags;
    const UNICODE_STR *FullDllName;
    const UNICODE_STR *BaseDllName;
    PVOID DllBase;
    ULONG SizeOfImage;
};
typedef VOID(CALLBACK *PFN_LdrNotify)(ULONG Reason, const LDR_NOTIF_DATA *Data, PVOID Context);
typedef LONG(NTAPI *PFN_LdrRegisterDllNotification)(ULONG Flags, PFN_LdrNotify Fn, PVOID Context, PVOID *Cookie);
static PVOID g_ldrCookie = nullptr;

static void CopyUS(const UNICODE_STR *s, wchar_t *out, size_t cap)
{
    out[0] = 0;
    if (!s || !s->Buffer)
        return;
    size_t n = s->Length / sizeof(wchar_t);
    if (n >= cap)
        n = cap - 1;
    memcpy(out, s->Buffer, n * sizeof(wchar_t));
    out[n] = 0;
}

static bool HasI(const wchar_t *hay, const wchar_t *needle)
{
    wchar_t a[MAX_PATH], b[64];
    wcsncpy_s(a, MAX_PATH, hay, _TRUNCATE);
    wcsncpy_s(b, 64, needle, _TRUNCATE);
    _wcslwr_s(a, MAX_PATH);
    _wcslwr_s(b, 64);
    return wcsstr(a, b) != nullptr;
}

static void OnLoaded(const wchar_t *full, const wchar_t *name, BYTE *base, SIZE_T size)
{
    bool sr = _wcsicmp(name, L"nvngx_dlss.dll") == 0 || HasI(full, L"\\ngx\\models\\dlss\\");
    bool nr = _wcsicmp(name, L"nvngx_dlssnr.dll") == 0 || HasI(full, L"\\ngx\\models\\dlssnr\\");
    if (sr || nr || HasI(name, L"nvngx") || HasI(full, L"\\ngx\\models\\") || HasI(name, L"sl."))
        Log("[module] loaded %ls at %p", full, base);

    if (sr)
    {
        if (!g_cfg.preset)
        {
            Log("  DLSS SR: Preset=0 in the ini, leaving EVO's preset alone (not hooked)");
            return;
        }
        static const HookSpec specs[] = {
            {"NVSDK_NGX_D3D12_CreateFeature", (void *)Hook_SR_CreateFeature, NGX_SR_CREATE},
            {"NVSDK_NGX_D3D12_EvaluateFeature", (void *)Hook_SR_EvaluateFeature, NGX_SR_EVAL},
            {"NVSDK_NGX_D3D12_ReleaseFeature", (void *)Hook_SR_ReleaseFeature, NGX_SR_RELEASE},
        };
        g_ngxFns[NGX_SR_CREATE] = g_ngxFns[NGX_SR_EVAL] = g_ngxFns[NGX_SR_RELEASE] = nullptr;
        int ok = HookModule("DLSS SR", base, size, specs, 3);
        if (ok < 3)
            Log("WARNING: DLSS SR: only %d/3 exports hooked; %s", ok,
                g_ngxFns[NGX_SR_CREATE] ? "per-screen preset check and SR fps readout off" : "preset NOT forced");
        if (g_ngxFns[NGX_SR_CREATE])
        {
            wcsncpy_s(g_srPath, MAX_PATH, full, _TRUNCATE);
            g_srVersionLogged = 0;
            g_srBase = base;
        }
    }
    else if (nr)
    {
        if (!g_cfg.nrHook)
        {
            Log("  DLSS NR: Enable=0 in the ini, NR left alone (not hooked)");
            return;
        }
        static const HookSpec specs[] = {
            {"NVSDK_NGX_D3D12_Init_Ext", (void *)Hook_NR_Init_Ext, NGX_NR_INITEXT},
            {"NVSDK_NGX_D3D12_CreateFeature", (void *)Hook_NR_CreateFeature, NGX_NR_CREATE},
            {"NVSDK_NGX_D3D12_EvaluateFeature", (void *)Hook_NR_EvaluateFeature, NGX_NR_EVAL},
            {"NVSDK_NGX_D3D12_ReleaseFeature", (void *)Hook_NR_ReleaseFeature, NGX_NR_RELEASE},
        };
        int ok = HookModule("DLSS NR", base, size, specs, 4);
        if (ok == 4)
        {
            wcsncpy_s(g_nrPath, MAX_PATH, full, _TRUNCATE);
            g_nrVersionLogged = 0;
            g_nrBase = base;
            g_nrSize = size;
        }
        else
            Log("ERROR: DLSS NR: only %d/4 exports hooked; centre-only NR will not work", ok);
    }
}

static void OnUnloaded(const wchar_t *full, BYTE *base)
{
    if (base == g_srBase)
    {
        g_srBase = nullptr;
        g_ngxFns[NGX_SR_CREATE] = g_ngxFns[NGX_SR_EVAL] = g_ngxFns[NGX_SR_RELEASE] = nullptr;
        SrForgetAll();
        Log("[module] unloaded %ls (DLSS SR)", full);
    }
    else if (base == g_nrBase)
    {
        g_nrBase = nullptr;
        for (int i = NGX_NR_INITEXT; i <= NGX_NR_RELEASE; ++i)
            g_ngxFns[i] = nullptr;
        Log("[module] unloaded %ls (DLSS NR)", full);
    }
}

static VOID CALLBACK LdrNotify(ULONG reason, const LDR_NOTIF_DATA *d, PVOID)
{
    if (!d)
        return;
    wchar_t full[MAX_PATH], name[MAX_PATH];
    CopyUS(d->FullDllName, full, MAX_PATH);
    CopyUS(d->BaseDllName, name, MAX_PATH);
    if (reason == 1)
        OnLoaded(full, name, (BYTE *)d->DllBase, d->SizeOfImage);
    else if (reason == 2)
        OnUnloaded(full, (BYTE *)d->DllBase);
}

// ---------------------------------------------------------------------------
// DLSS Super Resolution: force the render preset
// ---------------------------------------------------------------------------
static const char *const kPresetHints[] = {
    "DLSS.Hint.Render.Preset.DLAA",        "DLSS.Hint.Render.Preset.Quality",          "DLSS.Hint.Render.Preset.Balanced",
    "DLSS.Hint.Render.Preset.Performance", "DLSS.Hint.Render.Preset.UltraPerformance", "DLSS.Hint.Render.Preset.UltraQuality",
};
static const char *const kPresetShort[] = {"DLAA", "Quality", "Balanced", "Perf", "UltraPerf", "UltraQuality"};

static const char *PerfQualityName(unsigned v)
{
    switch (v)
    {
    case 0: return "Performance";
    case 1: return "Balanced";
    case 2: return "Quality";
    case 3: return "Ultra Performance";
    case 4: return "Ultra Quality";
    case 5: return "DLAA";
    default: return "?";
    }
}

static void HintsText(const NVSDK_NGX_Parameter *p, char *buf, size_t cap)
{
    int n = 0;
    buf[0] = 0;
    for (int i = 0; i < 6; ++i)
    {
        unsigned v = 0;
        bool has = NgxOk(p->Get(kPresetHints[i], &v));
        int m = has ? _snprintf_s(buf + n, cap - (size_t)n, _TRUNCATE, "%s%s=%c(%u)", i ? " " : "", kPresetShort[i],
                                  v ? PresetLetter(v) : '0', v)
                    : _snprintf_s(buf + n, cap - (size_t)n, _TRUNCATE, "%s%s=unset", i ? " " : "", kPresetShort[i]);
        if (m < 0)
            break;
        n += m;
    }
}

// --- Per-screen presets ------------------------------------------------------
// In triple-screen mode EVO makes one DLSS SR feature per screen, back to back,
// each right before that screen's first evaluate, so the order of the creates
// is the screen order (left, centre, right). A create cannot see which screen it
// is for, so the preset is chosen from that order (centre screen -> Preset,
// others -> SidePreset). The first evaluate of every new feature then checks the
// guess against DLSS.Output.Subrect.Base.X inside the shared 3-screen output
// texture; a wrong guess is logged and learned for the next time EVO creates
// its DLSS features (restart, or a DLSS mode change).
struct SrPending
{
    double ms;
    unsigned preset;
    int burstIdx;
    int guess; // screen guessed at create, -1 = one wide feature for all screens
    bool learned;
    unsigned ow, oh;
};
struct SrFeat
{
    bool used;
    unsigned id;
    unsigned preset;
    int burstIdx;
    int guess;
    bool learned;
    unsigned ow, oh;
    bool checked;
};
static SRWLOCK g_srLock = SRWLOCK_INIT;
static SrPending g_srPend[8];
static int g_srPendHead = 0, g_srPendCount = 0;
static SrFeat g_srFeats[16];
static double g_srLastCreateMs = -1e12;
static int g_srBurst = -1;
static int g_srLearned[8] = {-1, -1, -1, -1, -1, -1, -1, -1}; // create order in a batch -> screen

static void SrForgetAll()
{
    AcquireSRWLockExclusive(&g_srLock);
    g_srPendHead = g_srPendCount = 0;
    memset(g_srFeats, 0, sizeof(g_srFeats));
    g_srLastCreateMs = -1e12;
    g_srBurst = -1;
    ReleaseSRWLockExclusive(&g_srLock);
}

struct SrCreateInfo
{
    unsigned w, h, ow, oh, pq;
    char before[256];
};

static bool SrReadCreate(const NVSDK_NGX_Parameter *p, SrCreateInfo *ci)
{
    __try
    {
        p->Get("Width", &ci->w);
        p->Get("Height", &ci->h);
        p->Get("OutWidth", &ci->ow);
        p->Get("OutHeight", &ci->oh);
        p->Get("PerfQualityValue", &ci->pq);
        HintsText(p, ci->before, sizeof(ci->before));
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

static bool SrWritePreset(NVSDK_NGX_Parameter *p, unsigned preset, char *after, size_t cap)
{
    __try
    {
        for (int i = 0; i < 6; ++i)
            p->Set(kPresetHints[i], preset);
        HintsText(p, after, cap);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

static const char *ScreenName(int s)
{
    if (s < 0)
        return "all screens";
    if (g_cfg.expectedViews == 3)
        return s == 0 ? "left" : (s == 1 ? "centre" : (s == 2 ? "right" : "?"));
    return s == g_cfg.centreViewIndex ? "centre" : "side";
}

static void SrForce(NVSDK_NGX_Parameter *p)
{
    SrCreateInfo ci;
    memset(&ci, 0, sizeof(ci));
    ci.pq = 99;
    if (!SrReadCreate(p, &ci))
    {
        Log("WARNING: exception while reading the DLSS SR create parameters; created with EVO's own settings");
        return;
    }
    const unsigned centre = g_cfg.preset, side = g_cfg.sidePreset;
    const int ev = g_cfg.expectedViews, cIdx = g_cfg.centreViewIndex;
    const bool wide = ci.oh && (double)ci.ow >= g_cfg.wideAspect * (double)ci.oh;
    const double now = NowMs();

    AcquireSRWLockExclusive(&g_srLock);
    g_srBurst = (now - g_srLastCreateMs > 1500.0) ? 0 : g_srBurst + 1;
    g_srLastCreateMs = now;
    const int k = g_srBurst;
    const bool learned = !wide && k < 8 && g_srLearned[k] >= 0;
    const int guess = wide ? -1 : (learned ? g_srLearned[k] : k % ev);
    const unsigned preset = (wide || guess == cIdx) ? centre : side;
    if (g_srPendCount == 8)
    {
        g_srPendHead = (g_srPendHead + 1) % 8;
        --g_srPendCount;
    }
    SrPending &pe = g_srPend[(g_srPendHead + g_srPendCount) % 8];
    pe.ms = now;
    pe.preset = preset;
    pe.burstIdx = k;
    pe.guess = guess;
    pe.learned = learned;
    pe.ow = ci.ow;
    pe.oh = ci.oh;
    ++g_srPendCount;
    ReleaseSRWLockExclusive(&g_srLock);

    Log("[DLSS SR] create %ux%u -> %ux%u, mode %s (%u)", ci.w, ci.h, ci.ow, ci.oh, PerfQualityName(ci.pq), ci.pq);
    Log("  EVO asked for: %s", ci.before);
    if (!preset)
    {
        Log("  preset 0 in the ini for this screen: EVO's own preset kept");
        return;
    }
    char after[256] = "";
    if (!SrWritePreset(p, preset, after, sizeof(after)))
    {
        Log("WARNING: exception while setting the DLSS SR preset; created with EVO's own settings");
        return;
    }
    if (centre == side)
        Log("  forced preset %c (%u) on every mode: %s", PresetLetter(preset), preset, after);
    else if (wide)
        Log("  one wide feature for all screens -> preset %c (%u): %s", PresetLetter(preset), preset, after);
    else
        Log("  create #%d of this batch -> %s screen (%s) -> preset %c (%u): %s", k + 1, ScreenName(guess),
            learned ? "learned order" : "create order", PresetLetter(preset), preset, after);
}

enum
{
    PRE_FORWARD = 0,
    PRE_HANDLED = 1,
    PRE_FAIL = 2
};

extern "C" int SrCreateFeaturePre(ID3D12GraphicsCommandList *cmd, int feature, NVSDK_NGX_Parameter *p, NVSDK_NGX_Handle **out)
{
    if (!g_ngxFns[NGX_SR_CREATE])
        return PRE_FAIL;
    if (InterlockedExchange(&g_srVersionLogged, 1) == 0)
        LogFileVersion("DLSS SR", g_srPath);
    ReloadConfigIfChanged();
    if (feature != NGX_FEATURE_SUPERSAMPLING || !p)
    {
        Log("[DLSS SR] CreateFeature(feature=%d) -> forwarded untouched", feature);
        return PRE_FORWARD;
    }
    SrForce(p);
    return PRE_FORWARD;
}

// ===========================================================================
// DLSS Neural Rendering: centre screen only (port of the AC dlssnr-centre proxy)
// ===========================================================================
static bool ForegroundIsUs()
{
    HWND w = GetForegroundWindow();
    if (!w)
        return false;
    DWORD pid = 0;
    GetWindowThreadProcessId(w, &pid);
    return pid == GetCurrentProcessId();
}

static const wchar_t *ModeOsdText(int m)
{
    switch (m)
    {
    case 0: return L"NR: full";
    case 1: return L"NR: centre only";
    case 2: return L"NR: off";
    default: return L"NR: ?";
    }
}

// Shows the mode text on the centre screen (the game window is in front: hotkeys only fire then).
static void ShowOsd(const wchar_t *text)
{
    if (g_cfg.osdSeconds <= 0.0)
        return;
    osd::OsdShow(text, GetForegroundWindow(), (UINT)(g_cfg.osdSeconds * 1000.0));
}

static void PollRuntime()
{
    ReloadConfigIfChanged();
    PanelPoll();
    if (HotkeyPressed(g_cfg.hkCycle, g_hotWasDown) && ForegroundIsUs())
    {
        int m = g_mode;
        int next = m == 1 ? 0 : (m == 0 ? 2 : 1);
        g_mode = next;
        Log("[hotkey] mode %d -> %d: %s", m, next, ModeName(next));
        ShowOsd(ModeOsdText(next));
    }
    if (HotkeyPressed(g_cfg.hkLowRes, g_lowResKeyWasDown) && ForegroundIsUs())
    {
        g_lowRes = g_lowRes ? 0 : 1;
        Log("[hotkey] low-res NR %s", g_lowRes ? "ON" : "OFF");
        ShowOsd(g_lowRes ? L"NR: low-res" : L"NR: full-res");
    }
    for (int i = 0; i < 3; ++i)
        if (HotkeyPressed(g_cfg.hkMode[i], g_modeKeyWasDown[i]) && ForegroundIsUs() && g_mode != i)
        {
            Log("[hotkey] mode %d -> %d: %s", (int)g_mode, i, ModeName(i));
            g_mode = i;
            ShowOsd(ModeOsdText(i));
        }
}

struct Stats
{
    double windowStartMs;
    unsigned calls, forwarded, copied, wide, frames, creates;
};
static Stats g_stats;

static IDXGIAdapter3 *g_adapter = nullptr;

static void VramInit(ID3D12Device *dev)
{
    if (g_adapter || !dev)
        return;
    HMODULE dxgi = GetModuleHandleW(L"dxgi.dll");
    if (!dxgi)
        dxgi = LoadLibraryW(L"dxgi.dll");
    typedef HRESULT(WINAPI * PFN_CF1)(REFIID, void **);
    PFN_CF1 cf = dxgi ? (PFN_CF1)GetProcAddress(dxgi, "CreateDXGIFactory1") : nullptr;
    IDXGIFactory4 *f = nullptr;
    if (!cf || FAILED(cf(__uuidof(IDXGIFactory4), (void **)&f)) || !f)
    {
        Log("[vram] no DXGI factory: VRAM readout off");
        return;
    }
    LUID luid = dev->GetAdapterLuid();
    if (FAILED(f->EnumAdapterByLuid(luid, __uuidof(IDXGIAdapter3), (void **)&g_adapter)))
        g_adapter = nullptr;
    f->Release();
    Log("[vram] readout %s", g_adapter ? "on" : "off (adapter not found)");
}

static void VramText(char *buf, size_t n)
{
    buf[0] = 0;
    if (!g_adapter)
        return;
    DXGI_QUERY_VIDEO_MEMORY_INFO loc = {}, sys = {};
    if (FAILED(g_adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &loc)))
        return;
    g_adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &sys);
    const double GB = 1024.0 * 1024.0 * 1024.0;
    _snprintf_s(buf, n, _TRUNCATE, " | VRAM %.2f/%.2f GB, sys %.2f GB", loc.CurrentUsage / GB, loc.Budget / GB, sys.CurrentUsage / GB);
}

enum Kind
{
    K_PASS = 0,
    K_CENTRE,
    K_SIDE,
    K_WIDE,
    K_OFFCOPY,
};
static const char *KindName(int k)
{
    switch (k)
    {
    case K_PASS: return "pass";
    case K_CENTRE: return "centre:NR";
    case K_SIDE: return "side:copy";
    case K_WIDE: return "wide:split";
    case K_OFFCOPY: return "off:copy";
    default: return "?";
    }
}

struct Res
{
    ID3D12Resource *r;
    D3D12_RESOURCE_DESC d;
    bool ok;
};

struct Call
{
    Res color, output, depth, mvec;
    bool appSub;
    unsigned csx, csy, csw, csh;
    bool appOutSub;
    unsigned osx, osy, osw, osh;
    int kind;
    int viewIdx;
    const char *method;
    bool frameStart;
};

struct PtrTracker
{
    void *cur[8];
    int curN;
    void *last[8];
    int lastN;
    int stable;
};
struct GapTracker
{
    double lastMs;
    int curLen;
    int lastLen;
    int stable;
};
static PtrTracker g_ptr;
static GapTracker g_gap;
static int g_lock = 0;
static void *g_lockKeys[8];
static const char *g_lastMethod = "";
static int g_lastKindLogged[8];
static bool g_subTouched = false;
static unsigned g_callNo = 0;
static bool g_warnedCopy = false;
static bool g_warnedWide = false;

static void ResetTrackers()
{
    memset(&g_ptr, 0, sizeof(g_ptr));
    memset(&g_gap, 0, sizeof(g_gap));
    g_lock = 0;
    memset(g_lockKeys, 0, sizeof(g_lockKeys));
}

static int PtrTrack(void *key)
{
    PtrTracker &t = g_ptr;
    if (t.curN > 0 && key == t.cur[0])
    {
        bool same = t.curN == t.lastN;
        for (int i = 0; same && i < t.curN; ++i)
            same = t.cur[i] == t.last[i];
        if (same)
            t.stable++;
        else
        {
            t.stable = 0;
            memcpy(t.last, t.cur, sizeof(t.cur));
            t.lastN = t.curN;
        }
        t.curN = 0;
    }
    else
    {
        for (int i = 1; i < t.curN; ++i)
            if (t.cur[i] == key)
            {
                t.curN = 0;
                t.stable = 0;
                t.lastN = 0;
                break;
            }
    }
    if (t.curN >= 8)
    {
        t.curN = 0;
        t.stable = 0;
        t.lastN = 0;
    }
    int idx = t.curN;
    t.cur[t.curN++] = key;
    return idx;
}

static int GapTrack(double nowMs, double gapMs)
{
    GapTracker &g = g_gap;
    if (g.lastMs == 0.0 || nowMs - g.lastMs > gapMs)
    {
        if (g.curLen > 0)
        {
            if (g.curLen == g.lastLen)
                g.stable++;
            else
            {
                g.stable = 0;
                g.lastLen = g.curLen;
            }
        }
        g.curLen = 0;
    }
    g.lastMs = nowMs;
    return g.curLen++;
}

static bool GetRes(const NVSDK_NGX_Parameter *p, const char *name, Res *out)
{
    out->r = nullptr;
    out->ok = false;
    ID3D12Resource *r = nullptr;
    if (NgxOk(p->Get(name, &r)) && r)
    {
        out->r = r;
        out->d = r->GetDesc();
        out->ok = out->d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    }
    return out->ok;
}

static bool GetUI(const NVSDK_NGX_Parameter *p, const char *name, unsigned *v)
{
    unsigned x = 0;
    if (NgxOk(p->Get(name, &x)))
    {
        *v = x;
        return true;
    }
    return false;
}

static void ClassifyInner(const NVSDK_NGX_Parameter *p, Call *c, double nowMs)
{
    memset(c, 0, sizeof(*c));
    c->kind = K_PASS;
    c->viewIdx = -1;
    c->method = "-";
    c->frameStart = true;

    GetRes(p, "DLSSNR.Color", &c->color);
    GetRes(p, "DLSSNR.Output", &c->output);
    GetRes(p, "DLSSNR.Depth", &c->depth);
    GetRes(p, "DLSSNR.MVec", &c->mvec);

    // a subrect narrower than the texture, set by the game itself (not by us)
    unsigned w = 0;
    if (!g_subTouched && GetUI(p, "DLSSNR.ColorSubrectWidth", &w) && w > 0 && c->color.ok && w < (unsigned)c->color.d.Width)
    {
        c->appSub = true;
        c->csw = w;
        GetUI(p, "DLSSNR.ColorSubrectBaseX", &c->csx);
        GetUI(p, "DLSSNR.ColorSubrectBaseY", &c->csy);
        if (!GetUI(p, "DLSSNR.ColorSubrectHeight", &c->csh) || !c->csh)
            c->csh = c->color.d.Height;
        unsigned ow = 0;
        if (GetUI(p, "DLSSNR.OutputSubrectWidth", &ow) && ow > 0)
        {
            c->appOutSub = true;
            c->osw = ow;
            GetUI(p, "DLSSNR.OutputSubrectBaseX", &c->osx);
            GetUI(p, "DLSSNR.OutputSubrectBaseY", &c->osy);
            if (!GetUI(p, "DLSSNR.OutputSubrectHeight", &c->osh) || !c->osh)
                c->osh = c->csh;
        }
    }

    void *key = c->output.r ? (void *)c->output.r : (void *)c->color.r;
    PtrTrack(key);
    int gIdx = GapTrack(nowMs, g_cfg.frameGapMs);

    int mode = g_mode;
    if (mode == 0 || !c->color.ok || !c->output.ok)
    {
        c->frameStart = gIdx == 0;
        return;
    }
    if (mode == 2)
    {
        c->kind = K_OFFCOPY;
        c->method = "mode2";
        c->frameStart = gIdx == 0;
        return;
    }
    if (c->appSub)
    {
        double cx = ((double)c->csx + 0.5 * (double)c->csw) / (double)c->color.d.Width;
        c->kind = fabs(cx - 0.5) <= g_cfg.centreTolerance ? K_CENTRE : K_SIDE;
        c->method = "game-subrect";
        c->frameStart = gIdx == 0;
        return;
    }
    if ((double)c->color.d.Width >= g_cfg.wideAspect * (double)c->color.d.Height)
    {
        c->kind = K_WIDE;
        c->method = "wide";
        c->frameStart = true;
        return;
    }

    const int ev = g_cfg.expectedViews;
    bool ptrGood = g_ptr.stable >= 2 && g_ptr.lastN == ev;
    bool gapGood = g_gap.stable >= 3 && g_gap.lastLen == ev;
    if (g_lock == 1 && !ptrGood && g_ptr.stable >= 2)
        g_lock = 0;
    if (g_lock == 2 && !gapGood && g_gap.stable >= 3)
        g_lock = 0;
    if (g_lock == 0)
    {
        if (ptrGood)
            g_lock = 1;
        else if (gapGood)
            g_lock = 2;
    }
    if (g_lock == 1 && ptrGood)
        memcpy(g_lockKeys, g_ptr.last, sizeof(g_lockKeys));

    int idx = -1;
    if (g_lock == 1)
    {
        for (int i = 0; i < ev; ++i)
            if (g_lockKeys[i] == key)
                idx = i;
        if (idx < 0)
        {
            c->method = "pointer-cycle(new texture)";
            c->frameStart = gIdx == 0;
            return;
        }
        c->method = "pointer-cycle";
        c->frameStart = idx == 0;
    }
    else if (g_lock == 2 && gIdx < ev)
    {
        idx = gIdx;
        c->method = "frame-gap";
        c->frameStart = gIdx == 0;
    }
    else if (g_ptr.stable >= 2 && g_ptr.lastN == 1 && g_gap.lastLen <= 1)
    {
        c->method = "single-view";
        c->frameStart = true;
        return;
    }
    else
    {
        c->method = "learning";
        c->frameStart = gIdx == 0;
        return;
    }
    c->viewIdx = idx;
    c->kind = idx == g_cfg.centreViewIndex ? K_CENTRE : K_SIDE;
}

static bool Classify(const NVSDK_NGX_Parameter *p, Call *c, double nowMs)
{
    __try
    {
        ClassifyInner(p, c, nowMs);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

struct CopyJob
{
    unsigned sx, sy, w, h, dx, dy;
};

static void Barrier(D3D12_RESOURCE_BARRIER *b, ID3D12Resource *r, unsigned before, unsigned after)
{
    memset(b, 0, sizeof(*b));
    b->Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b->Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
    b->Transition.pResource = r;
    b->Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b->Transition.StateBefore = (D3D12_RESOURCE_STATES)before;
    b->Transition.StateAfter = (D3D12_RESOURCE_STATES)after;
}

static bool CopyCompatible(const Call *c)
{
    return c->color.ok && c->output.ok && c->color.d.Format == c->output.d.Format && c->color.d.SampleDesc.Count == 1 &&
           c->output.d.SampleDesc.Count == 1;
}

static void RecordCopies(ID3D12GraphicsCommandList *cmd, const Call *c, const CopyJob *jobs, int n)
{
    if (c->color.r == c->output.r || n <= 0)
        return; // NR works in place: the untouched area already holds the plain image
    const unsigned cs = g_cfg.colorState, os = g_cfg.outputState;
    const unsigned src = (unsigned)D3D12_RESOURCE_STATE_COPY_SOURCE, dst = (unsigned)D3D12_RESOURCE_STATE_COPY_DEST;
    D3D12_RESOURCE_BARRIER b[2];
    int nb = 0;
    if (cs != src)
        Barrier(&b[nb++], c->color.r, cs, src);
    if (os != dst)
        Barrier(&b[nb++], c->output.r, os, dst);
    if (nb)
        cmd->ResourceBarrier((UINT)nb, b);

    D3D12_TEXTURE_COPY_LOCATION dl = {}, sl = {};
    dl.pResource = c->output.r;
    dl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    sl.pResource = c->color.r;
    sl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    for (int i = 0; i < n; ++i)
    {
        const CopyJob &j = jobs[i];
        if (!j.w || !j.h)
            continue;
        D3D12_BOX box = {j.sx, j.sy, 0, j.sx + j.w, j.sy + j.h, 1};
        cmd->CopyTextureRegion(&dl, j.dx, j.dy, 0, &sl, &box);
    }

    nb = 0;
    if (cs != src)
        Barrier(&b[nb++], c->color.r, src, cs);
    if (os != dst)
        Barrier(&b[nb++], c->output.r, dst, os);
    if (nb)
        cmd->ResourceBarrier((UINT)nb, b);
}

static unsigned MinU(unsigned a, unsigned b) { return a < b ? a : b; }

static bool CopyWhole(ID3D12GraphicsCommandList *cmd, const Call *c)
{
    if (!CopyCompatible(c))
        return false;
    CopyJob j = {};
    unsigned cw = (unsigned)c->color.d.Width, ch = c->color.d.Height;
    unsigned ow = (unsigned)c->output.d.Width, oh = c->output.d.Height;
    if (c->appSub)
    {
        j.sx = c->csx;
        j.sy = c->csy;
        j.dx = c->appOutSub ? c->osx : c->csx;
        j.dy = c->appOutSub ? c->osy : c->csy;
        j.w = c->csw;
        j.h = c->csh;
        if (c->appOutSub && (c->osw != c->csw || c->osh != c->csh))
            return false;
    }
    else
    {
        if (cw != ow || ch != oh)
            return false;
        j.w = cw;
        j.h = ch;
    }
    if (j.sx >= cw || j.sy >= ch || j.dx >= ow || j.dy >= oh)
        return false;
    j.w = MinU(j.w, MinU(cw - j.sx, ow - j.dx));
    j.h = MinU(j.h, MinU(ch - j.sy, oh - j.dy));
    RecordCopies(cmd, c, &j, 1);
    return true;
}

static void SetSub(NVSDK_NGX_Parameter *p, const char *prefix, unsigned x, unsigned y, unsigned w, unsigned h)
{
    char name[96];
    _snprintf_s(name, sizeof(name), _TRUNCATE, "%sSubrectBaseX", prefix);
    p->Set(name, x);
    _snprintf_s(name, sizeof(name), _TRUNCATE, "%sSubrectBaseY", prefix);
    p->Set(name, y);
    _snprintf_s(name, sizeof(name), _TRUNCATE, "%sSubrectWidth", prefix);
    p->Set(name, w);
    _snprintf_s(name, sizeof(name), _TRUNCATE, "%sSubrectHeight", prefix);
    p->Set(name, h);
}

static void ScaleRange(unsigned x0, unsigned x1, unsigned W, unsigned rw, unsigned *ox, unsigned *ow)
{
    unsigned a = (unsigned)((unsigned long long)x0 * rw / W);
    unsigned b = (unsigned)((unsigned long long)x1 * rw / W);
    if (b > rw)
        b = rw;
    *ox = a;
    *ow = b > a ? b - a : 0;
}

static bool PrepareWide(ID3D12GraphicsCommandList *cmd, NVSDK_NGX_Parameter *p, const Call *c)
{
    if (!CopyCompatible(c))
        return false;
    unsigned W = (unsigned)c->color.d.Width, H = c->color.d.Height;
    if ((unsigned)c->output.d.Width != W || c->output.d.Height != H)
        return false;
    unsigned x0 = (unsigned)floor(g_cfg.regionStart * W + 0.5);
    unsigned x1 = (unsigned)floor(g_cfg.regionEnd * W + 0.5);
    if (x1 > W)
        x1 = W;
    if (x1 < x0 + 64)
        return false;

    CopyJob jobs[2] = {};
    int n = 0;
    if (x0 > 0)
    {
        jobs[n].w = x0;
        jobs[n].h = H;
        ++n;
    }
    if (x1 < W)
    {
        jobs[n].sx = x1;
        jobs[n].dx = x1;
        jobs[n].w = W - x1;
        jobs[n].h = H;
        ++n;
    }
    RecordCopies(cmd, c, jobs, n);

    SetSub(p, "DLSSNR.Color", x0, 0, x1 - x0, H);
    SetSub(p, "DLSSNR.Output", x0, 0, x1 - x0, H);
    unsigned ox, ow;
    if (c->depth.ok)
    {
        ScaleRange(x0, x1, W, (unsigned)c->depth.d.Width, &ox, &ow);
        SetSub(p, "DLSSNR.Depth", ox, 0, ow, c->depth.d.Height);
    }
    if (c->mvec.ok)
    {
        ScaleRange(x0, x1, W, (unsigned)c->mvec.d.Width, &ox, &ow);
        SetSub(p, "DLSSNR.MVec", ox, 0, ow, c->mvec.d.Height);
    }
    g_subTouched = true;
    return true;
}

static void RestoreFullSubrects(NVSDK_NGX_Parameter *p, const Call *c)
{
    if (c->color.ok)
        SetSub(p, "DLSSNR.Color", 0, 0, (unsigned)c->color.d.Width, c->color.d.Height);
    if (c->output.ok)
        SetSub(p, "DLSSNR.Output", 0, 0, (unsigned)c->output.d.Width, c->output.d.Height);
    if (c->depth.ok)
        SetSub(p, "DLSSNR.Depth", 0, 0, (unsigned)c->depth.d.Width, c->depth.d.Height);
    if (c->mvec.ok)
        SetSub(p, "DLSSNR.MVec", 0, 0, (unsigned)c->mvec.d.Width, c->mvec.d.Height);
    g_subTouched = false;
}

static bool LowResBegin(ID3D12GraphicsCommandList *cmd, NVSDK_NGX_Parameter *p, const Call *c, unsigned sx, unsigned sy, unsigned sw, unsigned sh);
static void LowResFlush(ID3D12GraphicsCommandList *cmd, const NVSDK_NGX_Parameter *p, double nowMs);

// 0 = forward, 1 = handled (skip NR), -1 = error -> forward
static int ActInner(ID3D12GraphicsCommandList *cmd, const NVSDK_NGX_Parameter *pc, Call *c)
{
    NVSDK_NGX_Parameter *p = const_cast<NVSDK_NGX_Parameter *>(pc);
    switch (c->kind)
    {
    case K_SIDE:
    case K_OFFCOPY:
    {
        if (g_subTouched)
            RestoreFullSubrects(p, c);
        if (!CopyWhole(cmd, c))
        {
            if (!g_warnedCopy)
            {
                g_warnedCopy = true;
                Log("WARNING: cannot stand in for NR with a copy (formats/sizes differ: color %llux%u fmt %d, output %llux%u fmt %d); forwarding",
                    c->color.d.Width, c->color.d.Height, (int)c->color.d.Format, c->output.d.Width, c->output.d.Height, (int)c->output.d.Format);
            }
            c->kind = K_PASS;
            return 0;
        }
        return 1;
    }
    case K_WIDE:
        if (!PrepareWide(cmd, p, c))
        {
            if (!g_warnedWide)
            {
                g_warnedWide = true;
                Log("WARNING: wide image cannot be split (color %llux%u fmt %d, output %llux%u fmt %d); full NR on it",
                    c->color.d.Width, c->color.d.Height, (int)c->color.d.Format, c->output.d.Width, c->output.d.Height, (int)c->output.d.Format);
            }
            c->kind = K_PASS;
            if (g_subTouched)
                RestoreFullSubrects(p, c);
        }
        else
        {
            const unsigned W = (unsigned)c->color.d.Width;
            unsigned x0 = (unsigned)floor(g_cfg.regionStart * W + 0.5), x1 = (unsigned)floor(g_cfg.regionEnd * W + 0.5);
            if (x1 > W)
                x1 = W;
            LowResBegin(cmd, p, c, x0, 0, x1 - x0, c->color.d.Height);
        }
        return 0;
    default:
        if (g_subTouched)
            RestoreFullSubrects(p, c);
        if (c->kind == K_CENTRE && c->appSub)
            LowResBegin(cmd, p, c, c->csx, c->csy, c->csw, c->csh);
        return 0;
    }
}

static int Act(ID3D12GraphicsCommandList *cmd, const NVSDK_NGX_Parameter *p, Call *c)
{
    __try
    {
        return ActInner(cmd, p, c);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return -1;
    }
}

static void DumpParamsInner(const NVSDK_NGX_Parameter *p)
{
    static const char *const kNames[] = {
        "DLSSNR.Width", "DLSSNR.Height", "DLSSNR.InputWidth", "DLSSNR.InputHeight", "DLSSNR.OutputWidth",
        "DLSSNR.OutputHeight", "DLSSNR.Upscaling", "DLSSNR.Scale", "DLSSNR.Style", "DLSSNR.Intensity",
        "DLSSNR.LocalToneStrength", "DLSSNR.LocalStructureStrength", "DLSSNR.SkinStructureStrength", "DLSSNR.UseAutoMask",
        "DLSSNR.Reset", "DLSSNR.Enabled", "DLSSNR.DepthInverted", "DLSSNR.MVecScaleX", "DLSSNR.MVecScaleY",
        "DLSSNR.Hint.Render.Preset", "DLSSNR.ColorSubrectBaseX", "DLSSNR.ColorSubrectBaseY", "DLSSNR.ColorSubrectWidth",
        "DLSSNR.ColorSubrectHeight", "DLSSNR.OutputSubrectBaseX", "DLSSNR.OutputSubrectWidth", "DLSSNR.DepthSubrectWidth",
        "DLSSNR.MVecSubrectWidth",
    };
    char line[1536];
    int n = 0;
    line[0] = 0;
    for (size_t i = 0; i < sizeof(kNames) / sizeof(kNames[0]); ++i)
    {
        unsigned u = 0;
        float f = 0.f;
        bool hu = NgxOk(p->Get(kNames[i], &u));
        bool hf = NgxOk(p->Get(kNames[i], &f));
        if (!hu && !hf)
            continue;
        int m = _snprintf_s(line + n, sizeof(line) - (size_t)n, _TRUNCATE, " %s=", kNames[i] + 7);
        if (m < 0)
            break;
        n += m;
        m = hu ? _snprintf_s(line + n, sizeof(line) - (size_t)n, _TRUNCATE, "%u", u) : 0;
        if (m < 0)
            break;
        n += m;
        if (hf)
        {
            m = _snprintf_s(line + n, sizeof(line) - (size_t)n, _TRUNCATE, "%s%.3ff", hu ? "/" : "", f);
            if (m < 0)
                break;
            n += m;
        }
    }
    Log("  params:%s", line[0] ? line : " (none of the known numeric parameters are set)");
}

static void DumpParams(const NVSDK_NGX_Parameter *p)
{
    __try
    {
        DumpParamsInner(p);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        Log("  params: <exception while reading>");
    }
}

static void LogRes(const char *name, const Res &r)
{
    if (!r.r)
        Log("  %-6s -", name);
    else
        Log("  %-6s %p %llux%u fmt=%d flags=0x%X%s", name, r.r, r.d.Width, r.d.Height, (int)r.d.Format, (unsigned)r.d.Flags,
            r.ok ? "" : " (not a 2D texture)");
}

static void MaybeLogStats(double nowMs)
{
    if (g_stats.windowStartMs == 0.0)
    {
        g_stats.windowStartMs = nowMs;
        return;
    }
    double dt = (nowMs - g_stats.windowStartMs) / 1000.0;
    if (dt < g_cfg.statsSeconds)
        return;
    char vram[96];
    VramText(vram, sizeof(vram));
    Log("[stats] mode=%d %s | %.1f fps (frames seen by NR) | per s: %.1f calls, %.1f to NR, %.1f copied, %.1f wide | %u feature creates%s",
        (int)g_mode, ModeName(g_mode), g_stats.frames / dt, g_stats.calls / dt, g_stats.forwarded / dt, g_stats.copied / dt,
        g_stats.wide / dt, g_stats.creates, vram);
    memset(&g_stats, 0, sizeof(g_stats));
    g_stats.windowStartMs = nowMs;
}

extern "C" int NrInitExtPre(unsigned long long appId, const wchar_t *path, void *dev, uintptr_t ver)
{
    if (!g_ngxFns[NGX_NR_INITEXT])
        return PRE_FAIL;
    if (InterlockedExchange(&g_nrVersionLogged, 1) == 0)
        LogFileVersion("DLSS NR", g_nrPath);
    Log("[DLSS NR] Init_Ext(appId=0x%llX, device=%p, sdkVersion=0x%llX) -> forwarded", appId, dev, (unsigned long long)ver);
    VramInit((ID3D12Device *)dev);
    VrsInstallDevice((ID3D12Device *)dev, "DLSS NR Init_Ext");
    return PRE_FORWARD;
}

extern "C" int NrCreateFeaturePre(ID3D12GraphicsCommandList *cmd, int feature, NVSDK_NGX_Parameter *p, NVSDK_NGX_Handle **out)
{
    if (!g_ngxFns[NGX_NR_CREATE])
        return PRE_FAIL;
    char vram[96];
    VramText(vram, sizeof(vram));
    g_stats.creates++;
    Log("[DLSS NR] CreateFeature(feature=%d, params=%p) -> forwarded%s", feature, p, vram);
    if (p)
        DumpParams(p);
    ResetTrackers();
    g_subTouched = false;
    return PRE_FORWARD;
}

extern "C" int NrReleaseFeaturePre(NVSDK_NGX_Handle *h)
{
    if (!g_ngxFns[NGX_NR_RELEASE])
        return PRE_FAIL;
    unsigned id = 0;
    __try
    {
        if (h)
            id = h->Id;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
    }
    Log("[DLSS NR] ReleaseFeature(handle id %u) -> forwarded", id);
    ResetTrackers();
    return PRE_FORWARD;
}

extern "C" int NrEvaluatePre(ID3D12GraphicsCommandList *cmd, const NVSDK_NGX_Handle *h, const NVSDK_NGX_Parameter *p, void *cb)
{
    if (!g_ngxFns[NGX_NR_EVAL])
        return PRE_FAIL;
    if (!cmd || !p)
        return PRE_FORWARD;

    PollRuntime();

    double nowMs = NowMs();
    static double s_prevMs = 0.0;
    double dtUs = s_prevMs > 0.0 ? (nowMs - s_prevMs) * 1000.0 : 0.0;
    s_prevMs = nowMs;
    unsigned callNo = ++g_callNo;
    LowResFlush(cmd, p, nowMs); // finish the previous call's low-res NR first

    Call c;
    if (!Classify(p, &c, nowMs))
    {
        static bool warned = false;
        if (!warned)
        {
            warned = true;
            Log("WARNING: exception while reading evaluate parameters; forwarding untouched");
        }
        return PRE_FORWARD;
    }

    if ((int)callNo <= g_cfg.logEvaluates)
    {
        unsigned hid = 0;
        __try
        {
            if (h)
                hid = h->Id;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
        }
        Log("[eval #%u] dt=%.0f us cmd=%p type=%d handle=%u -> %s (view %d, %s)%s", callNo, dtUs, cmd, (int)cmd->GetType(), hid,
            KindName(c.kind), c.viewIdx, c.method, c.frameStart ? " frame-start" : "");
        LogRes("color", c.color);
        LogRes("output", c.output);
        LogRes("depth", c.depth);
        LogRes("mvec", c.mvec);
        if (c.appSub)
            Log("  game subrect: color (%u,%u %ux%u) output %s(%u,%u %ux%u)", c.csx, c.csy, c.csw, c.csh, c.appOutSub ? "" : "n/a ",
                c.osx, c.osy, c.osw, c.osh);
        if (callNo <= 3)
            DumpParams(p);
    }
    if (strcmp(c.method, g_lastMethod) != 0)
    {
        Log("[classify] call #%u: method %s -> %s (kind %s, view %d, color %llux%u, output %s color)", callNo, g_lastMethod, c.method,
            KindName(c.kind), c.viewIdx, c.color.ok ? c.color.d.Width : 0ull, c.color.ok ? c.color.d.Height : 0u,
            c.color.r == c.output.r ? "same texture as" : "separate from");
        g_lastMethod = c.method;
    }

    int acted = Act(cmd, p, &c);
    if (acted < 0)
    {
        static bool warned2 = false;
        if (!warned2)
        {
            warned2 = true;
            Log("WARNING: exception while preparing call #%u; forwarding untouched", callNo);
        }
        c.kind = K_PASS;
        acted = 0;
    }

    g_stats.calls++;
    if (c.frameStart)
        g_stats.frames++;
    if (acted == 1)
        g_stats.copied++;
    else
    {
        g_stats.forwarded++;
        if (c.kind == K_WIDE)
            g_stats.wide++;
    }

    int k = c.kind & 7;
    if (!g_lastKindLogged[k])
    {
        g_lastKindLogged[k] = 1;
        Log("[first] call #%u was the first '%s' call", callNo, KindName(c.kind));
    }
    MaybeLogStats(nowMs);
    return acted == 1 ? PRE_HANDLED : PRE_FORWARD;
}

// ===========================================================================
// Variable rate shading (VRS) on the side screens
// ===========================================================================
// In-car EVO renders the three screens side by side into one wide render target
// (7680x1440 at DLAA, 5774x1082 at Ultra Quality), one viewport per screen.
// When the game binds such a 3-screen-wide render target, the hook binds a
// shading-rate image (D3D12 VRS tier 2) that shades the side thirds at
// SideRate (2x2 = one pixel-shader run per 2x2 pixels) and the centre third at
// full rate. Render targets are recognised by size (width/height 4.5..6.5, i.e.
// three 16:9 screens); passes that write only 8/10-bit LDR targets (final
// image, UI, the NR image) are left alone unless LdrPasses=1, so the side
// screens' HUD and final image stay sharp. Any rate the hook set on a command
// list is cleared again when the next non-wide target is bound.
// Hooked (vtables, installed when DLSS initialises): ID3D12Device::
// CreateRenderTargetView (slot 20) / CreateDepthStencilView (21) to learn each
// view's size and format, ID3D12GraphicsCommandList::OMSetRenderTargets (46).
typedef void(STDMETHODCALLTYPE *PFN_CreateRTV)(ID3D12Device *, ID3D12Resource *, const D3D12_RENDER_TARGET_VIEW_DESC *, D3D12_CPU_DESCRIPTOR_HANDLE);
typedef void(STDMETHODCALLTYPE *PFN_CreateDSV)(ID3D12Device *, ID3D12Resource *, const D3D12_DEPTH_STENCIL_VIEW_DESC *, D3D12_CPU_DESCRIPTOR_HANDLE);
typedef void(STDMETHODCALLTYPE *PFN_OMSetRT)(ID3D12GraphicsCommandList *, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE *, BOOL,
                                             const D3D12_CPU_DESCRIPTOR_HANDLE *);
static PFN_CreateRTV g_origCreateRTV = nullptr;
static PFN_CreateDSV g_origCreateDSV = nullptr;
static PFN_OMSetRT g_origOMSetRT = nullptr;
static UINT g_rtvInc = 0;
static volatile LONG g_vrsInstalled = 0; // 0 = not tried, 2 = trying, 1 = on, -1 = unavailable
static ID3D12Device *g_vrsDev = nullptr;
static UINT g_vrsTile = 16;
static bool g_vrsExtraRates = false;
static SRWLOCK g_vrsLock = SRWLOCK_INIT;
struct VrsImg
{
    UINT W, H, rate;
    ID3D12Resource *tex;
};
static VrsImg g_vrsImgs[16];
static int g_vrsImgCount = 0;
static bool g_vrsImgFailed = false;
static ID3D12CommandQueue *g_vrsQueue = nullptr;
static ID3D12Fence *g_vrsFence = nullptr;
static UINT64 g_vrsFenceVal = 0;
static bool g_vrsHotWasDown = false;

struct VrsCounters
{
    volatile LONG sets, wide, applied, ldr, unknown, rtvs;
};
static VrsCounters g_vrsCnt;
static UINT g_vrsLastW = 0, g_vrsLastH = 0;

// descriptor handle -> view size/format (open addressing; key 0 = empty)
struct ViewEnt
{
    SIZE_T key;
    UINT w, h;
    DXGI_FORMAT fmt;
};
static const int kViewBits = 15;
static ViewEnt g_views[1 << kViewBits];
static SRWLOCK g_viewLock = SRWLOCK_INIT;

static inline unsigned ViewHash(SIZE_T k) { return (unsigned)(((unsigned long long)k * 0x9E3779B97F4A7C15ull) >> (64 - kViewBits)); }

static void ViewPut(SIZE_T k, UINT w, UINT h, DXGI_FORMAT f)
{
    if (!k)
        return;
    const unsigned mask = (1u << kViewBits) - 1, home = ViewHash(k);
    AcquireSRWLockExclusive(&g_viewLock);
    unsigned slot = home;
    for (int i = 0; i < 64; ++i)
    {
        unsigned s = (home + (unsigned)i) & mask;
        if (g_views[s].key == k || g_views[s].key == 0)
        {
            slot = s;
            break;
        }
    }
    g_views[slot] = {k, w, h, f};
    ReleaseSRWLockExclusive(&g_viewLock);
}

static bool ViewGet(SIZE_T k, ViewEnt *out)
{
    if (!k)
        return false;
    const unsigned mask = (1u << kViewBits) - 1, home = ViewHash(k);
    bool found = false;
    AcquireSRWLockShared(&g_viewLock);
    for (int i = 0; i < 64; ++i)
    {
        const ViewEnt &e = g_views[(home + (unsigned)i) & mask];
        if (e.key == k)
        {
            *out = e;
            found = true;
            break;
        }
        if (e.key == 0)
            break;
    }
    ReleaseSRWLockShared(&g_viewLock);
    return found;
}

static bool IsLdrFormat(DXGI_FORMAT f)
{
    switch (f)
    {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8X8_UNORM:
    case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
    case DXGI_FORMAT_R10G10B10A2_UNORM:
        return true;
    default:
        return false;
    }
}

static inline bool IsTripleWide(UINT w, UINT h)
{
    if (!h || w < 1536)
        return false;
    const double a = (double)w / (double)h;
    return a >= 4.5 && a <= 6.5;
}

static thread_local ID3D12GraphicsCommandList *t_vrsLists[8];

// remembers (on = true) / forgets (on = false) that this thread set VRS on cl;
// returns whether it was set before
static bool VrsThreadMark(ID3D12GraphicsCommandList *cl, bool on)
{
    for (int i = 0; i < 8; ++i)
        if (t_vrsLists[i] == cl)
        {
            if (!on)
                t_vrsLists[i] = nullptr;
            return true;
        }
    if (on)
    {
        for (int i = 0; i < 8; ++i)
            if (!t_vrsLists[i])
            {
                t_vrsLists[i] = cl;
                return false;
            }
        t_vrsLists[((uintptr_t)cl >> 6) & 7] = cl;
    }
    return false;
}

static void ViewSize(ID3D12Resource *r, UINT mip, UINT *w, UINT *h)
{
    *w = *h = 0;
    if (!r)
        return;
    D3D12_RESOURCE_DESC d = r->GetDesc();
    if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D)
        return;
    UINT64 ww = d.Width >> mip;
    UINT hh = d.Height >> mip;
    *w = ww ? (UINT)ww : 1;
    *h = hh ? hh : 1;
}

static void STDMETHODCALLTYPE Hk_CreateRTV(ID3D12Device *d, ID3D12Resource *r, const D3D12_RENDER_TARGET_VIEW_DESC *desc,
                                           D3D12_CPU_DESCRIPTOR_HANDLE h)
{
    g_origCreateRTV(d, r, desc, h);
    UINT mip = 0;
    if (desc && desc->ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2D)
        mip = desc->Texture2D.MipSlice;
    else if (desc && desc->ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2DARRAY)
        mip = desc->Texture2DArray.MipSlice;
    UINT w, hh;
    ViewSize(r, mip, &w, &hh);
    DXGI_FORMAT f = desc ? desc->Format : (r ? r->GetDesc().Format : DXGI_FORMAT_UNKNOWN);
    ViewPut(h.ptr, w, hh, f);
    InterlockedIncrement(&g_vrsCnt.rtvs);
}

static void STDMETHODCALLTYPE Hk_CreateDSV(ID3D12Device *d, ID3D12Resource *r, const D3D12_DEPTH_STENCIL_VIEW_DESC *desc,
                                           D3D12_CPU_DESCRIPTOR_HANDLE h)
{
    g_origCreateDSV(d, r, desc, h);
    UINT mip = 0;
    if (desc && desc->ViewDimension == D3D12_DSV_DIMENSION_TEXTURE2D)
        mip = desc->Texture2D.MipSlice;
    else if (desc && desc->ViewDimension == D3D12_DSV_DIMENSION_TEXTURE2DARRAY)
        mip = desc->Texture2DArray.MipSlice;
    UINT w, hh;
    ViewSize(r, mip, &w, &hh);
    ViewPut(h.ptr, w, hh, DXGI_FORMAT_D32_FLOAT); // depth: never "LDR"
}

// Builds a tile image: side thirds = rate, centre third (and any tile touching it) = 1x1.
static ID3D12Resource *VrsCreateImage(UINT W, UINT H, UINT rate)
{
    ID3D12Device *d = g_vrsDev;
    const UINT T = g_vrsTile ? g_vrsTile : 16;
    const UINT tw = (W + T - 1) / T, th = (H + T - 1) / T;
    ID3D12Resource *tex = nullptr, *up = nullptr;
    ID3D12CommandAllocator *al = nullptr;
    ID3D12GraphicsCommandList *cl = nullptr;
    bool ok = false;

    D3D12_HEAP_PROPERTIES hpDef = {};
    hpDef.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC td = {};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = tw;
    td.Height = th;
    td.DepthOrArraySize = 1;
    td.MipLevels = 1;
    td.Format = DXGI_FORMAT_R8_UINT;
    td.SampleDesc.Count = 1;
    td.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    if (FAILED(d->CreateCommittedResource(&hpDef, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&tex))))
        goto done;
    {
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp = {};
        UINT64 total = 0;
        d->GetCopyableFootprints(&td, 0, 1, 0, &fp, nullptr, nullptr, &total);
        D3D12_HEAP_PROPERTIES hpUp = {};
        hpUp.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC bd = {};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = total;
        bd.Height = 1;
        bd.DepthOrArraySize = 1;
        bd.MipLevels = 1;
        bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(d->CreateCommittedResource(&hpUp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&up))))
            goto done;
        BYTE *map = nullptr;
        D3D12_RANGE none = {0, 0};
        if (FAILED(up->Map(0, &none, (void **)&map)) || !map)
            goto done;
        const double third = (double)W / 3.0;
        for (UINT y = 0; y < th; ++y)
        {
            BYTE *row = map + fp.Offset + (UINT64)y * fp.Footprint.RowPitch;
            for (UINT x = 0; x < tw; ++x)
            {
                const double x0 = (double)x * T, x1 = x0 + T;
                const bool side = x1 <= third || x0 >= 2.0 * third;
                row[x] = (BYTE)(side ? rate : 0u);
            }
        }
        up->Unmap(0, nullptr);

        if (!g_vrsQueue)
        {
            D3D12_COMMAND_QUEUE_DESC qd = {};
            qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
            if (FAILED(d->CreateCommandQueue(&qd, IID_PPV_ARGS(&g_vrsQueue))))
                goto done;
            if (FAILED(d->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_vrsFence))))
                goto done;
        }
        if (FAILED(d->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&al))))
            goto done;
        if (FAILED(d->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, al, nullptr, IID_PPV_ARGS(&cl))))
            goto done;
        D3D12_TEXTURE_COPY_LOCATION dst = {}, src = {};
        dst.pResource = tex;
        dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        src.pResource = up;
        src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        src.PlacedFootprint = fp;
        cl->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        D3D12_RESOURCE_BARRIER b;
        Barrier(&b, tex, (unsigned)D3D12_RESOURCE_STATE_COPY_DEST, (unsigned)D3D12_RESOURCE_STATE_SHADING_RATE_SOURCE);
        cl->ResourceBarrier(1, &b);
        if (FAILED(cl->Close()))
            goto done;
        ID3D12CommandList *lists[] = {cl};
        g_vrsQueue->ExecuteCommandLists(1, lists);
        const UINT64 v = ++g_vrsFenceVal;
        g_vrsQueue->Signal(g_vrsFence, v);
        if (g_vrsFence->GetCompletedValue() < v)
        {
            HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            if (ev)
            {
                g_vrsFence->SetEventOnCompletion(v, ev);
                WaitForSingleObject(ev, 2000);
                CloseHandle(ev);
            }
        }
        ok = g_vrsFence->GetCompletedValue() >= v;
    }
done:
    if (cl)
        cl->Release();
    if (al)
        al->Release();
    if (up)
        up->Release();
    if (!ok && tex)
    {
        tex->Release();
        tex = nullptr;
    }
    Log("[vrs] shading-rate image for %ux%u (%ux%u tiles of %u px, sides %s): %s", W, H, tw, th, T, RateName(rate), tex ? "ready" : "FAILED");
    return tex;
}

static ID3D12Resource *VrsImageFor(UINT W, UINT H, UINT rate)
{
    ID3D12Resource *r = nullptr;
    AcquireSRWLockShared(&g_vrsLock);
    for (int i = 0; i < g_vrsImgCount; ++i)
        if (g_vrsImgs[i].W == W && g_vrsImgs[i].H == H && g_vrsImgs[i].rate == rate)
            r = g_vrsImgs[i].tex;
    ReleaseSRWLockShared(&g_vrsLock);
    if (r || g_vrsImgFailed)
        return r;
    AcquireSRWLockExclusive(&g_vrsLock);
    for (int i = 0; i < g_vrsImgCount && !r; ++i)
        if (g_vrsImgs[i].W == W && g_vrsImgs[i].H == H && g_vrsImgs[i].rate == rate)
            r = g_vrsImgs[i].tex;
    if (!r && !g_vrsImgFailed && g_vrsImgCount < 16)
    {
        r = VrsCreateImage(W, H, rate);
        if (r)
            g_vrsImgs[g_vrsImgCount++] = {W, H, rate, r};
        else
            g_vrsImgFailed = true; // don't stall every frame retrying
    }
    ReleaseSRWLockExclusive(&g_vrsLock);
    return r;
}

static void STDMETHODCALLTYPE Hk_OMSetRT(ID3D12GraphicsCommandList *cl, UINT n, const D3D12_CPU_DESCRIPTOR_HANDLE *rtvs, BOOL single,
                                         const D3D12_CPU_DESCRIPTOR_HANDLE *dsv)
{
    g_origOMSetRT(cl, n, rtvs, single, dsv);
    if (g_vrsInstalled != 1)
        return;
    InterlockedIncrement(&g_vrsCnt.sets);
    ViewEnt v0 = {};
    bool known = false;
    if (n > 0 && rtvs)
        known = ViewGet(rtvs[0].ptr, &v0);
    else if (dsv)
        known = ViewGet(dsv->ptr, &v0);
    bool want = false;
    if (!known)
    {
        if (n > 0 || dsv)
            InterlockedIncrement(&g_vrsCnt.unknown);
    }
    else if (IsTripleWide(v0.w, v0.h))
    {
        InterlockedIncrement(&g_vrsCnt.wide);
        bool allLdr = n > 0;
        for (UINT i = 0; i < n && allLdr; ++i)
        {
            ViewEnt vi = v0;
            if (i > 0)
            {
                const SIZE_T k = single ? rtvs[0].ptr + (SIZE_T)i * g_rtvInc : rtvs[i].ptr;
                if (!ViewGet(k, &vi))
                {
                    allLdr = false;
                    break;
                }
            }
            if (!IsLdrFormat(vi.fmt))
                allLdr = false;
        }
        if (allLdr && !g_cfg.vrsLdr)
            InterlockedIncrement(&g_vrsCnt.ldr);
        else
            want = true;
    }
    ID3D12GraphicsCommandList5 *cl5 = (ID3D12GraphicsCommandList5 *)cl; // same object: checked at install
    if (want && g_vrsOn && g_cfg.vrsRate)
    {
        g_vrsLastW = v0.w;
        g_vrsLastH = v0.h;
        ID3D12Resource *img = VrsImageFor(v0.w, v0.h, g_cfg.vrsRate);
        if (img)
        {
            const D3D12_SHADING_RATE_COMBINER comb[2] = {D3D12_SHADING_RATE_COMBINER_PASSTHROUGH, D3D12_SHADING_RATE_COMBINER_MAX};
            cl5->RSSetShadingRate(D3D12_SHADING_RATE_1X1, comb);
            cl5->RSSetShadingRateImage(img);
            VrsThreadMark(cl, true);
            InterlockedIncrement(&g_vrsCnt.applied);
            return;
        }
    }
    if (VrsThreadMark(cl, false))
    {
        cl5->RSSetShadingRateImage(nullptr);
        cl5->RSSetShadingRate(D3D12_SHADING_RATE_1X1, nullptr);
    }
}

static const wchar_t *ModuleOf(const void *p, wchar_t *buf, DWORD cap)
{
    HMODULE hm = nullptr;
    buf[0] = L'?';
    buf[1] = 0;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)p, &hm))
        GetModuleFileNameW(hm, buf, cap);
    const wchar_t *s = wcsrchr(buf, L'\\');
    return s ? s + 1 : buf;
}

static bool PatchSlot(void **vt, int slot, void *hook, void **orig)
{
    DWORD old;
    if (!VirtualProtect(&vt[slot], sizeof(void *), PAGE_READWRITE, &old))
        return false;
    *orig = vt[slot];
    InterlockedExchangePointer(&vt[slot], hook);
    VirtualProtect(&vt[slot], sizeof(void *), old, &old);
    return true;
}

static void VrsFail(const char *why, ID3D12Device *dev)
{
    Log("[vrs] %s: side-screen VRS off", why);
    if (dev)
        dev->Release();
    g_vrsInstalled = -1;
}

// Installs the device + command list vtable hooks. Called with EVO's D3D12
// device as early as possible (DLSS NR Init_Ext), before the in-car render
// targets exist, so their sizes are known when they are bound.
static void VrsInstallDevice(ID3D12Device *devIn, const char *where)
{
    if (!devIn || InterlockedCompareExchange(&g_vrsInstalled, 2, 0) != 0)
        return;
    if (!g_cfg.vrsEnable)
    {
        Log("[vrs] Enable=0 in the ini at start-up: side-screen VRS not installed (restart EVO to install)");
        g_vrsInstalled = -1;
        return;
    }
    ID3D12Device *dev = devIn;
    dev->AddRef();
    D3D12_FEATURE_DATA_D3D12_OPTIONS6 o6 = {};
    if (FAILED(dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS6, &o6, sizeof(o6))) ||
        o6.VariableShadingRateTier < D3D12_VARIABLE_SHADING_RATE_TIER_2)
        return VrsFail("GPU/driver has no VRS tier 2", dev);

    ID3D12CommandAllocator *al = nullptr;
    ID3D12GraphicsCommandList *cl = nullptr;
    if (FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&al))) ||
        FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, al, nullptr, IID_PPV_ARGS(&cl))))
    {
        if (al)
            al->Release();
        return VrsFail("cannot create a command list", dev);
    }
    ID3D12GraphicsCommandList5 *c5 = nullptr;
    const bool has5 = SUCCEEDED(cl->QueryInterface(IID_PPV_ARGS(&c5))) && c5;
    const bool same = has5 && (void *)c5 == (void *)cl;
    if (c5)
        c5->Release();
    void **lvt = *(void ***)cl;
    void **dvt = *(void ***)dev;
    cl->Close();
    cl->Release();
    al->Release();
    if (!same)
        return VrsFail(has5 ? "ID3D12GraphicsCommandList5 is a separate object" : "no ID3D12GraphicsCommandList5", dev);

    g_vrsDev = dev;
    g_vrsTile = o6.ShadingRateImageTileSize ? o6.ShadingRateImageTileSize : 16;
    g_vrsExtraRates = o6.AdditionalShadingRatesSupported != 0;
    if (!g_vrsExtraRates && (g_cfg.vrsRate == 0x6 || g_cfg.vrsRate == 0x9 || g_cfg.vrsRate == 0xA))
        g_cfg.vrsRate = 0x5;
    g_rtvInc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);

    wchar_t m1[MAX_PATH], m2[MAX_PATH];
    const wchar_t *dm = ModuleOf(dvt[20], m1, MAX_PATH);
    const wchar_t *lm = ModuleOf(lvt[46], m2, MAX_PATH);
    void *o = nullptr;
    if (!PatchSlot(dvt, 20, (void *)Hk_CreateRTV, &o))
        return VrsFail("cannot write the device vtable", nullptr);
    g_origCreateRTV = (PFN_CreateRTV)o;
    if (PatchSlot(dvt, 21, (void *)Hk_CreateDSV, &o))
        g_origCreateDSV = (PFN_CreateDSV)o;
    g_vrsInstalled = 1; // before the command list hook: Hk_OMSetRT checks it
    if (!PatchSlot(lvt, 46, (void *)Hk_OMSetRT, &o))
    {
        Log("[vrs] cannot write the command list vtable: side-screen VRS off (render target sizes still tracked)");
        g_vrsInstalled = -1;
        return;
    }
    g_origOMSetRT = (PFN_OMSetRT)o;
    Log("[vrs] installed at %s: VRS tier %d, tile %u px, 2x4/4x2/4x4 %s; hooked CreateRenderTargetView/CreateDepthStencilView (%ls) "
        "and OMSetRenderTargets (%ls); side screens %s at %s, LDR passes %s",
        where, (int)o6.VariableShadingRateTier, g_vrsTile, g_vrsExtraRates ? "supported" : "not supported", dm, lm,
        g_vrsOn ? "coarse" : "full (switched off)", RateName(g_cfg.vrsRate), g_cfg.vrsLdr ? "included" : "left alone");
}

static void VrsTick(double nowMs)
{
    if (g_cfg.vrsHotkeyVK > 0 && g_cfg.vrsHotkeyVK < 256 && g_vrsInstalled == 1)
    {
        bool down = (GetAsyncKeyState(g_cfg.vrsHotkeyVK) & 0x8000) && (GetAsyncKeyState(VK_CONTROL) & 0x8000) &&
                    (GetAsyncKeyState(VK_SHIFT) & 0x8000);
        if (down && !g_vrsHotWasDown && ForegroundIsUs())
        {
            g_vrsOn = g_vrsOn ? 0 : 1;
            Log("[hotkey] side-screen VRS %s", g_vrsOn ? "ON" : "OFF");
            ShowOsd(g_vrsOn ? L"Side-screen VRS: on" : L"Side-screen VRS: off");
        }
        g_vrsHotWasDown = down;
    }
    static double s_start = 0.0;
    if (s_start == 0.0)
    {
        s_start = nowMs;
        return;
    }
    const double dt = (nowMs - s_start) / 1000.0;
    if (dt < g_cfg.statsSeconds || g_vrsInstalled != 1)
        return;
    s_start = nowMs;
    const LONG sets = InterlockedExchange(&g_vrsCnt.sets, 0), wide = InterlockedExchange(&g_vrsCnt.wide, 0),
               app = InterlockedExchange(&g_vrsCnt.applied, 0), ldr = InterlockedExchange(&g_vrsCnt.ldr, 0),
               unk = InterlockedExchange(&g_vrsCnt.unknown, 0), rtvs = InterlockedExchange(&g_vrsCnt.rtvs, 0);
    Log("[vrs] %s, sides %s | per s: %.0f target binds, %.0f 3-screen-wide (%.0f with VRS at %ux%u, %.0f LDR-only left alone), "
        "%.0f unknown targets | %ld render target views created",
        g_vrsOn ? "ON" : "off", RateName(g_cfg.vrsRate), sets / dt, wide / dt, app / dt, g_vrsLastW, g_vrsLastH, ldr / dt, unk / dt, rtvs);
}

#include "lowres_nr.h"
#include "panel.h"

// ===========================================================================
// DLSS Super Resolution evaluate: check the per-screen presets, count frames
// ===========================================================================
struct SrEvalInfo
{
    unsigned id;
    Res out;
    bool hasOx;
    unsigned ox, rw, rh, cx;
};

static bool SrReadEval(const NVSDK_NGX_Handle *h, const NVSDK_NGX_Parameter *p, SrEvalInfo *e)
{
    __try
    {
        e->id = h ? h->Id : 0;
        GetRes(p, "Output", &e->out);
        e->hasOx = GetUI(p, "DLSS.Output.Subrect.Base.X", &e->ox);
        GetUI(p, "DLSS.Render.Subrect.Dimensions.Width", &e->rw);
        GetUI(p, "DLSS.Render.Subrect.Dimensions.Height", &e->rh);
        GetUI(p, "DLSS.Input.Color.Subrect.Base.X", &e->cx);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

struct SrStats
{
    double windowStartMs;
    unsigned evals, refEvals, refId;
    unsigned ids[8];
    char letters[8];
    int nIds;
};
static SrStats g_srStats;
static unsigned g_srEvalNo = 0;

// Finds the feature for handle id; a new id takes the oldest pending create.
// Returns a copy in *f; *isNew = first evaluate of this feature.
static bool SrFeatureFor(unsigned id, double now, SrFeat *f, bool *isNew)
{
    *isNew = false;
    bool found = false;
    AcquireSRWLockExclusive(&g_srLock);
    for (int i = 0; i < 16; ++i)
        if (g_srFeats[i].used && g_srFeats[i].id == id)
        {
            *f = g_srFeats[i];
            found = true;
            break;
        }
    if (!found)
    {
        SrFeat nf;
        memset(&nf, 0, sizeof(nf));
        nf.used = true;
        nf.id = id;
        nf.burstIdx = -1;
        nf.guess = -2; // not created while the hook watched
        while (g_srPendCount > 0)
        {
            SrPending pe = g_srPend[g_srPendHead];
            g_srPendHead = (g_srPendHead + 1) % 8;
            --g_srPendCount;
            if (now - pe.ms > 5000.0)
                continue; // a create that never got evaluated
            nf.preset = pe.preset;
            nf.burstIdx = pe.burstIdx;
            nf.guess = pe.guess;
            nf.learned = pe.learned;
            nf.ow = pe.ow;
            nf.oh = pe.oh;
            break;
        }
        int slot = 0;
        for (int i = 0; i < 16; ++i)
            if (!g_srFeats[i].used)
            {
                slot = i;
                break;
            }
            else if (i == 15)
                slot = (int)(id % 16);
        g_srFeats[slot] = nf;
        *f = nf;
        *isNew = true;
        found = true;
    }
    ReleaseSRWLockExclusive(&g_srLock);
    return found;
}

static void SrMarkChecked(unsigned id)
{
    AcquireSRWLockExclusive(&g_srLock);
    for (int i = 0; i < 16; ++i)
        if (g_srFeats[i].used && g_srFeats[i].id == id)
            g_srFeats[i].checked = true;
    ReleaseSRWLockExclusive(&g_srLock);
}

static void SrCheckScreen(const SrFeat &f, const SrEvalInfo &e)
{
    if (f.guess == -2)
    {
        Log("[DLSS SR] feature id %u was created before the hook saw it; preset unknown", e.id);
        return;
    }
    if (!e.out.ok)
    {
        Log("[DLSS SR] feature id %u: no output texture readable; screen not checked", e.id);
        return;
    }
    const unsigned W = (unsigned)e.out.d.Width, H = e.out.d.Height;
    const bool wideTex = H && (double)W >= g_cfg.wideAspect * (double)H;
    if (f.guess == -1 || !wideTex)
    {
        Log("[DLSS SR] feature id %u: %s (output %ux%u), preset %c", e.id, f.guess == -1 ? "one wide feature for all screens" : "single-screen view",
            W, H, PresetLetter(f.preset));
        return;
    }
    if (!e.hasOx)
    {
        Log("[DLSS SR] feature id %u: output %ux%u without DLSS.Output.Subrect.Base.X; screen not checked (preset %c, guessed %s)", e.id,
            W, H, PresetLetter(f.preset), ScreenName(f.guess));
        return;
    }
    const int ev = g_cfg.expectedViews;
    if (!f.ow || fabs((double)f.ow * ev - (double)W) > 0.05 * (double)W)
    {
        Log("[DLSS SR] feature id %u: %u wide at x=%u in a %ux%u texture, not one of %d equal screens; not checked (preset %c)", e.id,
            f.ow, e.ox, W, H, ev, PresetLetter(f.preset));
        return;
    }
    const unsigned fw = f.ow;
    int screen = (int)(((double)e.ox + 0.5 * fw) * ev / (double)W);
    if (screen < 0)
        screen = 0;
    if (screen >= ev)
        screen = ev - 1;
    const unsigned want = screen == g_cfg.centreViewIndex ? g_cfg.preset : g_cfg.sidePreset;
    const bool ok = screen == f.guess;
    if (f.burstIdx >= 0 && f.burstIdx < 8)
        g_srLearned[f.burstIdx] = screen;
    if (ok)
        Log("[DLSS SR] feature id %u (create #%d) is the %s screen (output x=%u of %u): preset %c - OK", e.id, f.burstIdx + 1,
            ScreenName(screen), e.ox, W, PresetLetter(f.preset));
    else
        Log("WARNING: [DLSS SR] feature id %u (create #%d) is the %s screen (output x=%u of %u), not the %s screen it was guessed to be: "
            "it got preset %c instead of %c. Learned; fixed the next time EVO creates DLSS (restart, or change the DLSS mode)",
            e.id, f.burstIdx + 1, ScreenName(screen), e.ox, W, ScreenName(f.guess), PresetLetter(f.preset), PresetLetter(want));
}

static void SrMaybeLogStats(double nowMs)
{
    SrStats &s = g_srStats;
    if (s.windowStartMs == 0.0)
    {
        s.windowStartMs = nowMs;
        return;
    }
    double dt = (nowMs - s.windowStartMs) / 1000.0;
    if (dt < g_cfg.statsSeconds)
        return;
    char feats[64];
    int n = 0;
    feats[0] = 0;
    for (int i = 0; i < s.nIds && n < 56; ++i)
        n += _snprintf_s(feats + n, sizeof(feats) - (size_t)n, _TRUNCATE, "%s%c", i ? "," : "", s.letters[i]);
    char vram[96];
    VramText(vram, sizeof(vram));
    Log("[sr-stats] %.1f fps (DLSS SR) | %.1f SR evals/s | presets in use: %s%s", s.refEvals / dt, s.evals / dt, feats[0] ? feats : "-", vram);
    memset(&s, 0, sizeof(s));
    s.windowStartMs = nowMs;
}

extern "C" int SrEvaluatePre(ID3D12GraphicsCommandList *cmd, const NVSDK_NGX_Handle *h, const NVSDK_NGX_Parameter *p, void *cb)
{
    if (!g_ngxFns[NGX_SR_EVAL])
        return PRE_FAIL;
    if (!h || !p)
        return PRE_FORWARD;
    ReloadConfigIfChanged();
    PanelPoll();
    const double now = NowMs();
    if (g_vrsInstalled == 0 && cmd)
    {
        ID3D12Device *dev = nullptr;
        if (SUCCEEDED(cmd->GetDevice(IID_PPV_ARGS(&dev))) && dev)
        {
            VrsInstallDevice(dev, "first DLSS SR evaluate (render targets made before this are unknown)");
            dev->Release();
        }
    }
    VrsTick(now);
    SrEvalInfo e;
    memset(&e, 0, sizeof(e));
    if (!SrReadEval(h, p, &e))
    {
        static bool warned = false;
        if (!warned)
        {
            warned = true;
            Log("WARNING: exception while reading DLSS SR evaluate parameters; not checked");
        }
        return PRE_FORWARD;
    }
    const unsigned evalNo = ++g_srEvalNo;
    if ((int)evalNo <= g_cfg.logEvaluates / 3)
        Log("[sr-eval #%u] id=%u output %llux%u outX=%s%u render %ux%u colorX=%u", evalNo, e.id, e.out.ok ? e.out.d.Width : 0ull,
            e.out.ok ? e.out.d.Height : 0u, e.hasOx ? "" : "(unset)", e.ox, e.rw, e.rh, e.cx);

    SrFeat f;
    bool isNew = false;
    if (SrFeatureFor(e.id, now, &f, &isNew) && !f.checked)
    {
        SrCheckScreen(f, e);
        SrMarkChecked(e.id);
    }

    SrStats &s = g_srStats;
    if (s.evals == 0)
        s.refId = e.id;
    s.evals++;
    if (e.id == s.refId)
        s.refEvals++;
    bool seen = false;
    for (int i = 0; i < s.nIds; ++i)
        seen = seen || s.ids[i] == e.id;
    if (!seen && s.nIds < 8)
    {
        s.ids[s.nIds] = e.id;
        s.letters[s.nIds] = f.preset ? PresetLetter(f.preset) : '?';
        s.nIds++;
    }
    SrMaybeLogStats(now);
    return PRE_FORWARD;
}

extern "C" int SrReleaseFeaturePre(NVSDK_NGX_Handle *h)
{
    if (!g_ngxFns[NGX_SR_RELEASE])
        return PRE_FAIL;
    unsigned id = 0;
    __try
    {
        if (h)
            id = h->Id;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
    }
    AcquireSRWLockExclusive(&g_srLock);
    for (int i = 0; i < 16; ++i)
        if (g_srFeats[i].used && g_srFeats[i].id == id)
            g_srFeats[i].used = false;
    ReleaseSRWLockExclusive(&g_srLock);
    Log("[DLSS SR] ReleaseFeature(id %u)", id);
    return PRE_FORWARD;
}

// ---------------------------------------------------------------------------
// Start-up
// ---------------------------------------------------------------------------
static void Startup()
{
    QueryPerformanceFrequency(&g_qpf);
    QueryPerformanceCounter(&g_t0);

    GetModuleFileNameW(g_self, g_selfPath, MAX_PATH);
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    DirOf(exe, g_root, MAX_PATH);

    _snwprintf_s(g_cfgDir, MAX_PATH, _TRUNCATE, L"%s\\evo-dlss", g_root);
    if (!DirExists(g_cfgDir))
        CreateDirectoryW(g_cfgDir, nullptr);
    if (!DirExists(g_cfgDir))
        wcsncpy_s(g_cfgDir, MAX_PATH, g_root, _TRUNCATE);
    _snwprintf_s(g_iniPath, MAX_PATH, _TRUNCATE, L"%s\\evo_dlss.ini", g_cfgDir);
    _snwprintf_s(g_logPath, MAX_PATH, _TRUNCATE, L"%s\\evo_dlss.log", g_cfgDir);
    wchar_t prev[MAX_PATH];
    _snwprintf_s(prev, MAX_PATH, _TRUNCATE, L"%s\\evo_dlss.prev.log", g_cfgDir);
    MoveFileExW(g_logPath, prev, MOVEFILE_REPLACE_EXISTING);
    g_log = CreateFileW(g_logPath, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);

    SYSTEMTIME st;
    GetLocalTime(&st);
    Log("evo-dlss-hook (built " __DATE__ " " __TIME__ "), started %04u-%02u-%02u %02u:%02u:%02u, pid %lu", st.wYear, st.wMonth,
        st.wDay, st.wHour, st.wMinute, st.wSecond, GetCurrentProcessId());
    Log("hook module: %ls", g_selfPath);
    Log("exe: %ls", exe);
    Log("ini: %ls (%s)", g_iniPath, FileExists(g_iniPath) ? "found" : "missing, using defaults");

    LoadConfig();
    g_mode = g_cfg.mode;
    g_vrsOn = g_cfg.vrsEnable ? 1 : 0;
    g_lowRes = g_cfg.lrEnable ? 1 : 0;
    WIN32_FILE_ATTRIBUTE_DATA fa;
    if (GetFileAttributesExW(g_iniPath, GetFileExInfoStandard, &fa))
        g_iniTime = fa.ftLastWriteTime;
    QueryPerformanceCounter(&g_lastIniCheck);
    LogConfig("loaded");

    PFN_LdrRegisterDllNotification reg =
        (PFN_LdrRegisterDllNotification)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "LdrRegisterDllNotification");
    LONG st2 = reg ? reg(0, LdrNotify, nullptr, &g_ldrCookie) : -1;
    Log("DLL load watch: %s (status 0x%lX)", st2 == 0 ? "on" : "FAILED - nothing will be hooked", (unsigned long)st2);

    // in case NVIDIA's DLLs are somehow already loaded
    static const wchar_t *const kAlready[] = {L"nvngx_dlss.dll", L"nvngx_dlssnr.dll"};
    for (int i = 0; i < 2; ++i)
    {
        HMODULE m = GetModuleHandleW(kAlready[i]);
        if (m)
        {
            wchar_t full[MAX_PATH];
            GetModuleFileNameW(m, full, MAX_PATH);
            IMAGE_NT_HEADERS *nt = (IMAGE_NT_HEADERS *)((BYTE *)m + ((IMAGE_DOS_HEADER *)m)->e_lfanew);
            OnLoaded(full, kAlready[i], (BYTE *)m, nt->OptionalHeader.SizeOfImage);
        }
    }
}

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH)
    {
        g_self = inst;
        DisableThreadLibraryCalls(inst);
        Startup();
    }
    return TRUE;
}
