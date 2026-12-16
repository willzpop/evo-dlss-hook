// panel.h - small in-game settings panel, opened and closed with one shortcut ([panel] Hotkey).
// Included by hook.cpp after the VRS section (uses g_cfg, g_mode, g_lowRes, g_vrsOn, g_vrsInstalled,
// g_iniPath, g_iniDirty, g_self, Log, RateName).
//
// A topmost, click-through, no-activate window on its own thread, on the game's centre screen.
// While it is open a low-level keyboard hook takes the arrow keys: Up/Down pick a row, Left/Right
// change it. Every change is written to evo_dlss.ini (comments are kept) and picked up by the hook's
// normal ini reload, so the panel and the file never disagree. The panel closes itself after
// 20 s without a key press.
#pragma once

namespace panel
{
static const UINT WM_PANEL_TOGGLE = WM_APP + 11;
static const UINT WM_PANEL_KEY = WM_APP + 12;
static const UINT_PTR TIMER_IDLE = 2;
static const DWORD kIdleMs = 20000;

enum Row { R_MODE, R_LOW, R_SCALE, R_STRENGTH, R_VRS, R_CENTRE, R_SIDE, R_COUNT };
static const wchar_t *const kLabels[R_COUNT] = {
    L"Neural Rendering", L"Low-res NR", L"Low-res size", L"NR strength (low-res)", L"Side coarse shading",
    L"Centre model (after restart)", L"Side model (after restart)"};
static const unsigned kRates[] = {0, 0x5, 0x6, 0xA}; // off, 2x2, 2x4, 4x4
static const unsigned kPresets[] = {11, 12, 13};     // K, L, M

struct Vals
{
    int mode, low, vrs, centre, side; // vrs / centre / side: index into kRates / kPresets
    double scale, strength;
};

static volatile LONG g_started = 0;
static volatile DWORD g_threadId = 0;
static HANDLE g_ready = nullptr;
static HWND g_wnd = nullptr;
static HHOOK g_hook = nullptr;
static volatile LONG g_open = 0;
static int g_sel = 0;
static Vals g_v;
static HFONT g_font = nullptr;
static int g_fontPx = 24;
static RECT g_target;
static DWORD g_lastKey = 0;
static wchar_t g_hotkeyText[64] = L"";

static int PresetIndex(unsigned p)
{
    for (int i = 0; i < 3; ++i)
        if (kPresets[i] == p)
            return i;
    return 1;
}

static void Snapshot()
{
    g_v.mode = g_mode;
    g_v.low = g_lowRes ? 1 : 0;
    g_v.scale = g_cfg.lrScale < 0.5 ? 0.5 : (g_cfg.lrScale > 1.0 ? 1.0 : g_cfg.lrScale);
    g_v.strength = g_cfg.lrStrength < 0.0 ? 0.0 : (g_cfg.lrStrength > 1.0 ? 1.0 : g_cfg.lrStrength);
    g_v.vrs = 0;
    if (g_vrsOn && g_cfg.vrsEnable)
        for (int i = 1; i < 4; ++i)
            if (kRates[i] == g_cfg.vrsRate)
                g_v.vrs = i;
    g_v.centre = PresetIndex(g_cfg.preset);
    g_v.side = PresetIndex(g_cfg.sidePreset ? g_cfg.sidePreset : g_cfg.preset);
}

static void Value(int row, wchar_t *out, size_t cap)
{
    switch (row)
    {
    case R_MODE:
        wcscpy_s(out, cap, g_v.mode == 0 ? L"All screens" : (g_v.mode == 1 ? L"Centre only" : L"Off"));
        break;
    case R_LOW:
        wcscpy_s(out, cap, g_v.low ? L"On" : L"Off");
        break;
    case R_SCALE:
        _snwprintf_s(out, cap, _TRUNCATE, L"%.0f%%  (%.0f%% of the pixels)", g_v.scale * 100.0, g_v.scale * g_v.scale * 100.0);
        break;
    case R_STRENGTH:
        _snwprintf_s(out, cap, _TRUNCATE, L"%.0f%%", g_v.strength * 100.0);
        break;
    case R_VRS:
        if (!g_v.vrs)
            wcscpy_s(out, cap, L"Off");
        else
            _snwprintf_s(out, cap, _TRUNCATE, L"%hs%s", RateName(kRates[g_v.vrs]), g_vrsInstalled == 1 ? L"" : L"  (after restart)");
        break;
    case R_CENTRE:
    case R_SIDE:
        _snwprintf_s(out, cap, _TRUNCATE, L"%c", L'A' + (wchar_t)kPresets[row == R_CENTRE ? g_v.centre : g_v.side] - 1);
        break;
    default:
        out[0] = 0;
    }
}

static void Put(const wchar_t *sec, const wchar_t *key, const wchar_t *fmt, ...)
{
    wchar_t buf[64];
    va_list ap;
    va_start(ap, fmt);
    _vsnwprintf_s(buf, 64, _TRUNCATE, fmt, ap);
    va_end(ap);
    WritePrivateProfileStringW(sec, key, buf, g_iniPath);
    Log("[panel] %ls %ls=%ls", sec, key, buf);
}

static int Clamp(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }

static void Change(int row, int dir)
{
    switch (row)
    {
    case R_MODE:
    {
        // shown order: All screens (0) <-> Centre only (1) <-> Off (2)
        g_v.mode = Clamp(g_v.mode + dir, 0, 2);
        g_mode = g_v.mode;
        Put(L"centre", L"Mode", L"%d", g_v.mode);
        break;
    }
    case R_LOW:
        g_v.low = dir > 0 ? 1 : 0;
        g_lowRes = g_v.low;
        Put(L"lowres", L"Enable", L"%d", g_v.low);
        break;
    case R_SCALE:
        g_v.scale = Clamp((int)(g_v.scale * 20.0 + 0.5) + dir, 10, 20) / 20.0; // steps of 5%
        Put(L"lowres", L"Scale", L"%.2f", g_v.scale);
        break;
    case R_STRENGTH:
        g_v.strength = Clamp((int)(g_v.strength * 10.0 + 0.5) + dir, 0, 10) / 10.0;
        Put(L"lowres", L"Strength", L"%.1f", g_v.strength);
        break;
    case R_VRS:
        g_v.vrs = Clamp(g_v.vrs + dir, 0, 3);
        if (g_v.vrs)
            Put(L"vrs", L"SideRate", L"%hs", RateName(kRates[g_v.vrs]));
        Put(L"vrs", L"Enable", L"%d", g_v.vrs ? 1 : 0);
        break;
    case R_CENTRE:
        g_v.centre = Clamp(g_v.centre + dir, 0, 2);
        Put(L"preset", L"Preset", L"%c", L'A' + (wchar_t)kPresets[g_v.centre] - 1);
        break;
    case R_SIDE:
        g_v.side = Clamp(g_v.side + dir, 0, 2);
        Put(L"preset", L"SidePreset", L"%c", L'A' + (wchar_t)kPresets[g_v.side] - 1);
        break;
    }
    g_iniDirty = 1; // the render thread reloads the ini at its next call
}

static void Paint(HWND h)
{
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(h, &ps);
    RECT rc;
    GetClientRect(h, &rc);
    HBRUSH bg = CreateSolidBrush(RGB(16, 16, 16));
    FillRect(dc, &rc, bg);
    DeleteObject(bg);
    HGDIOBJ old = SelectObject(dc, g_font);
    SetBkMode(dc, TRANSPARENT);
    const int pad = g_fontPx, lineH = g_fontPx * 17 / 10, split = (rc.right - 2 * pad) * 52 / 100;
    RECT r = {pad, pad / 2, rc.right - pad, pad / 2 + lineH};
    SetTextColor(dc, RGB(150, 200, 255));
    DrawTextW(dc, L"EVO DLSS settings", -1, &r, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    for (int i = 0; i < R_COUNT; ++i)
    {
        r.top += lineH;
        r.bottom += lineH;
        const bool sel = i == g_sel;
        if (sel)
        {
            RECT hl = {pad / 2, r.top, rc.right - pad / 2, r.bottom};
            HBRUSH hb = CreateSolidBrush(RGB(48, 72, 110));
            FillRect(dc, &hl, hb);
            DeleteObject(hb);
        }
        SetTextColor(dc, sel ? RGB(255, 255, 255) : RGB(200, 200, 200));
        RECT a = {r.left, r.top, r.left + split, r.bottom}, b = {r.left + split, r.top, r.right, r.bottom};
        DrawTextW(dc, kLabels[i], -1, &a, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        wchar_t val[64], shown[80];
        Value(i, val, 64);
        _snwprintf_s(shown, 80, _TRUNCATE, sel ? L"\x25C4  %s  \x25BA" : L"%s", val);
        DrawTextW(dc, shown, -1, &b, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    }
    r.top += lineH + pad / 3;
    r.bottom += lineH + pad / 3;
    SetTextColor(dc, RGB(140, 140, 140));
    wchar_t foot[160];
    _snwprintf_s(foot, 160, _TRUNCATE, L"\x2191\x2193 pick    \x2190\x2192 change    %s close", g_hotkeyText);
    DrawTextW(dc, foot, -1, &r, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    SelectObject(dc, old);
    EndPaint(h, &ps);
}

static LRESULT CALLBACK WndProc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg)
    {
    case WM_PAINT:
        Paint(h);
        return 0;
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;
    case WM_NCHITTEST:
        return HTTRANSPARENT;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

static bool OurProcessInFront()
{
    DWORD pid = 0;
    HWND w = GetForegroundWindow();
    if (w)
        GetWindowThreadProcessId(w, &pid);
    return pid == GetCurrentProcessId();
}

// Runs on the panel thread (it owns the hook and pumps messages). Takes the arrow keys while open.
static LRESULT CALLBACK KeyProc(int code, WPARAM wp, LPARAM lp)
{
    if (code == HC_ACTION && g_open)
    {
        const KBDLLHOOKSTRUCT *k = (const KBDLLHOOKSTRUCT *)lp;
        const DWORD vk = k->vkCode;
        if ((vk == VK_UP || vk == VK_DOWN || vk == VK_LEFT || vk == VK_RIGHT) && OurProcessInFront())
        {
            if (wp == WM_KEYDOWN || wp == WM_SYSKEYDOWN)
                PostThreadMessageW(GetCurrentThreadId(), WM_PANEL_KEY, vk, 0);
            return 1; // not passed on to the game
        }
    }
    return CallNextHookEx(nullptr, code, wp, lp);
}

static void Close()
{
    if (g_hook)
    {
        UnhookWindowsHookEx(g_hook);
        g_hook = nullptr;
    }
    g_open = 0;
    KillTimer(g_wnd, TIMER_IDLE);
    ShowWindow(g_wnd, SW_HIDE);
}

static void Open()
{
    Snapshot();
    int x0 = g_target.left, x1 = g_target.right, y0 = g_target.top, y1 = g_target.bottom;
    if (x1 - x0 <= 0 || y1 - y0 <= 0)
        x0 = 0, y0 = 0, x1 = GetSystemMetrics(SM_CXSCREEN), y1 = GetSystemMetrics(SM_CYSCREEN);
    int w = x1 - x0;
    const int hgt = y1 - y0;
    if (w >= hgt * 5 / 2) // triple-wide window: centre screen
    {
        x0 += w / 3;
        w /= 3;
    }
    g_fontPx = hgt / 48 < 18 ? 18 : hgt / 48;
    if (g_font)
        DeleteObject(g_font);
    g_font = CreateFontW(-g_fontPx, 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                         CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
    const int lineH = g_fontPx * 17 / 10;
    const int bw = g_fontPx * 34, bh = g_fontPx + lineH * (R_COUNT + 2) + g_fontPx / 3;
    SetWindowPos(g_wnd, HWND_TOPMOST, x0 + (w - bw) / 2, y0 + hgt / 5, bw, bh, SWP_NOACTIVATE | SWP_SHOWWINDOW);
    InvalidateRect(g_wnd, nullptr, TRUE);
    if (!g_hook)
        g_hook = SetWindowsHookExW(WH_KEYBOARD_LL, KeyProc, g_self, 0);
    g_lastKey = GetTickCount();
    SetTimer(g_wnd, TIMER_IDLE, 500, nullptr);
    g_open = 1;
    Log("[panel] opened%s", g_hook ? "" : " (keyboard hook failed: arrow keys will not work)");
}

static DWORD WINAPI Thread(LPVOID)
{
    HINSTANCE inst = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc = {sizeof(wc)};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = inst;
    wc.lpszClassName = L"evo_dlss_panel";
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    RegisterClassExW(&wc);
    g_wnd = CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, wc.lpszClassName,
                            L"", WS_POPUP, 0, 0, 10, 10, nullptr, nullptr, inst, nullptr);
    if (g_wnd)
        SetLayeredWindowAttributes(g_wnd, 0, 228, LWA_ALPHA);
    MSG m;
    PeekMessageW(&m, nullptr, 0, 0, PM_NOREMOVE);
    SetEvent(g_ready);
    while (GetMessageW(&m, nullptr, 0, 0) > 0)
    {
        if (!g_wnd)
            continue;
        if (m.message == WM_PANEL_TOGGLE)
        {
            if (g_open)
            {
                Close();
                Log("[panel] closed");
            }
            else
                Open();
            continue;
        }
        if (m.message == WM_PANEL_KEY && g_open)
        {
            g_lastKey = GetTickCount();
            switch (m.wParam)
            {
            case VK_UP: g_sel = (g_sel + R_COUNT - 1) % R_COUNT; break;
            case VK_DOWN: g_sel = (g_sel + 1) % R_COUNT; break;
            case VK_LEFT: Change(g_sel, -1); break;
            case VK_RIGHT: Change(g_sel, 1); break;
            }
            InvalidateRect(g_wnd, nullptr, TRUE);
            continue;
        }
        if (m.message == WM_TIMER && m.wParam == TIMER_IDLE && g_open)
        {
            if (GetTickCount() - g_lastKey > kIdleMs || !OurProcessInFront())
            {
                Close();
                Log("[panel] closed (idle or game not in front)");
            }
            continue;
        }
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    return 0;
}

// Called from the render thread when the panel shortcut is pressed.
static void Toggle(HWND game, const char *hotkeyName)
{
    if (InterlockedCompareExchange(&g_started, 1, 0) == 0)
    {
        g_ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        DWORD tid = 0;
        HANDLE t = CreateThread(nullptr, 128 * 1024, Thread, nullptr, 0, &tid);
        if (t)
        {
            CloseHandle(t);
            WaitForSingleObject(g_ready, 1000);
            g_threadId = tid;
        }
    }
    if (!g_threadId)
        return;
    if (!g_open)
    {
        if (!game || !GetWindowRect(game, &g_target))
            SetRectEmpty(&g_target);
        _snwprintf_s(g_hotkeyText, 64, _TRUNCATE, L"%hs", hotkeyName);
    }
    PostThreadMessageW(g_threadId, WM_PANEL_TOGGLE, 0, 0);
}
} // namespace panel

static bool g_panelKeyWasDown = false;
static void PanelPoll()
{
    if (HotkeyPressed(g_cfg.hkPanel, g_panelKeyWasDown) && ForegroundIsUs())
    {
        char name[64];
        HotkeyName(g_cfg.hkPanel, name, sizeof(name));
        panel::Toggle(GetForegroundWindow(), name);
    }
}
