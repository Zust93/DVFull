#include "dv_shared.h"

#include <windows.h>
#include <psapi.h>
#include <shellapi.h>
#include <tlhelp32.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

// ============================================================================
// Constants & Tray Menu IDs
// ============================================================================

constexpr UINT WM_TRAYICON = WM_APP + 1;
constexpr UINT_PTR TIMER_POLL_IPC = 1;

constexpr UINT ID_TRAY_SHOW_STATUS = 1000;
constexpr UINT ID_TRAY_MODE_0 = 1010;
constexpr UINT ID_TRAY_MODE_1 = 1011;
constexpr UINT ID_TRAY_MODE_2 = 1012;
constexpr UINT ID_TRAY_TOGGLE_HUD = 1013;

constexpr UINT ID_TRAY_ENABLED = 1001;
constexpr UINT ID_TRAY_AUTODETECT = 1002;
constexpr UINT ID_TRAY_EDIT_GAMES = 1003;
constexpr UINT ID_TRAY_EDIT_INI = 1004;
constexpr UINT ID_TRAY_RELOAD = 1005;
constexpr UINT ID_TRAY_OPEN_LOG = 1006;
constexpr UINT ID_TRAY_AUTOSTART = 1007;
constexpr UINT ID_TRAY_EXIT = 1008;

static constexpr wchar_t kRunRegKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
static constexpr wchar_t kRunValueName[] = L"DVFullTray";

static std::atomic<bool> g_running{true};
static std::atomic<bool> g_enabled{true};
static std::atomic<bool> g_autoDetect{false};
static std::atomic<uint32_t> g_injectedCount{0};
static std::atomic<int> g_selectedMode{2};

static std::mutex g_listMutex;
static std::unordered_set<std::wstring> g_whitelist;
static std::wstring g_selfDir;
static std::wstring g_dllPath;
static uintptr_t g_initRva = 0;

static DvSharedMemory g_shm;

static HINSTANCE g_hInst = nullptr;
static HWND g_hwnd = nullptr;
static HWND g_statusHwnd = nullptr;
static NOTIFYICONDATAW g_nid{};

static HICON g_iconIdle = nullptr;
static HICON g_iconPaused = nullptr;
static HICON g_iconMode0 = nullptr;
static HICON g_iconMode1 = nullptr;
static HICON g_iconMode2 = nullptr;
static HICON g_curIcon = nullptr;
static std::wstring g_lastTip;

struct LiveTelemetry {
    bool active = false;
    uint32_t pid = 0;
    int32_t mode = 2;
    uint32_t backend = DV_BACKEND_NONE;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t format = 0;
    uint32_t colorSpace = 0;
    bool hasGameMetadata = false;
    float gameMaxMasterNits = 0.0f;
    uint32_t gameMaxCLL = 0;
    uint32_t gameMaxFALL = 0;
    float targetPeakNits = 499.0f;
    bool persistentOsd = false;
    std::wstring exeName;
};

static LiveTelemetry g_live;
static RECT g_btnRects[4]{};
static int g_hoverBtn = -1;

// ============================================================================
// Helpers
// ============================================================================

static std::wstring toLowerW(std::wstring s) {
    for (auto& ch : s) {
        if (ch >= L'A' && ch <= L'Z') ch = static_cast<wchar_t>(ch - L'A' + L'a');
    }
    return s;
}

static std::wstring trimW(const std::wstring& s) {
    size_t a = s.find_first_not_of(L" \t\r\n");
    if (a == std::wstring::npos) return {};
    size_t b = s.find_last_not_of(L" \t\r\n");
    return s.substr(a, b - a + 1);
}

static std::wstring widenAscii(const char* s) {
    if (!s || !*s) return {};
    std::wstring out;
    while (*s) {
        out.push_back(static_cast<wchar_t>(static_cast<unsigned char>(*s++)));
    }
    return out;
}

static std::wstring getSelfDirW() {
    wchar_t buf[MAX_PATH]{};
    GetModuleFileNameW(nullptr, buf, MAX_PATH);
    std::wstring s(buf);
    size_t pos = s.find_last_of(L"\\/");
    return (pos == std::wstring::npos) ? L"." : s.substr(0, pos);
}

static uintptr_t getExportRva(const std::wstring& dllPath, const char* exportName) {
    HMODULE local = LoadLibraryExW(dllPath.c_str(), nullptr, DONT_RESOLVE_DLL_REFERENCES);
    if (!local) return 0;
    FARPROC fn = GetProcAddress(local, exportName);
    uintptr_t rva = fn ? (reinterpret_cast<uintptr_t>(fn) - reinterpret_cast<uintptr_t>(local)) : 0;
    FreeLibrary(local);
    return rva;
}

static const wchar_t* modeShortNameW(int m) {
    switch (m) {
        case 0: return L"Passthrough";
        case 1: return L"Static Meta";
        case 2: return L"Dynamic L1";
        default: return L"Unknown";
    }
}

static const wchar_t* backendNameW(uint32_t b) {
    switch (b) {
        case DV_BACKEND_DX12: return L"DX12 (GPU Active)";
        case DV_BACKEND_DX11: return L"DX11 (GPU Active)";
        case DV_BACKEND_DX12_NO_QUEUE: return L"DX12 (DV Lock Only)";
        default: return L"Standby";
    }
}

static const wchar_t* backendShortW(uint32_t b) {
    switch (b) {
        case DV_BACKEND_DX12: return L"DX12";
        case DV_BACKEND_DX11: return L"DX11";
        case DV_BACKEND_DX12_NO_QUEUE: return L"DX12*";
        default: return L"-";
    }
}

static const wchar_t* formatNameW(uint32_t fmt, uint32_t cs) {
    if (fmt == 10) return L"scRGB (RGBA16F)";
    if (fmt == 24) return (cs == 12 || cs == 14) ? L"PQ10 HDR10 (R10G10B10A2)" : L"R10G10B10A2";
    if (fmt == 28 || fmt == 87) return L"SDR (8-bit)";
    return L"Other";
}

// Create a crisp 16x16 "DV" icon with color-coded border/glyph for state & mode
static HICON createDvTrayIcon(uint32_t bgArgb, uint32_t borderArgb, uint32_t textArgb, uint32_t dotArgb) {
    const int W = 16, H = 16;
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = W;
    bi.bmiHeader.biHeight = -H;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;

    uint32_t* pixels = nullptr;
    HDC hdc = GetDC(nullptr);
    HBITMAP hColor = CreateDIBSection(hdc, &bi, DIB_RGB_COLORS, reinterpret_cast<void**>(&pixels), nullptr, 0);
    HBITMAP hMask = CreateBitmap(W, H, 1, 1, nullptr);
    ReleaseDC(nullptr, hdc);
    if (!hColor || !hMask || !pixels) {
        if (hColor) DeleteObject(hColor);
        if (hMask) DeleteObject(hMask);
        return LoadIconW(nullptr, MAKEINTRESOURCEW(32512));
    }

    static const char* kGlyph[16] = {
        "................",
        ".BBBBBBBBBBBBBB.",
        ".B............B.",
        ".B.CCC...C..C.B.",
        ".B.C..C..C..C.B.",
        ".B.C..C..C..C.B.",
        ".B.C..C..C..C.B.",
        ".B.C..C..C..C.B.",
        ".B.C..C..C..C.B.",
        ".B.C..C..C..C.B.",
        ".B.C..C...CC..B.",
        ".B.CCC....CC..B.",
        ".B...........DB.",
        ".BBBBBBBBBBBBBB.",
        "................",
        "................"
    };

    for (int y = 0; y < H; ++y) {
        for (int x = 0; x < W; ++x) {
            char ch = kGlyph[y][x];
            if (ch == 'C') pixels[y * W + x] = textArgb;
            else if (ch == 'B') pixels[y * W + x] = borderArgb;
            else if (ch == 'D') pixels[y * W + x] = dotArgb;
            else pixels[y * W + x] = bgArgb;
        }
    }

    ICONINFO ii{};
    ii.fIcon = TRUE;
    ii.hbmColor = hColor;
    ii.hbmMask = hMask;
    HICON hIcon = CreateIconIndirect(&ii);
    DeleteObject(hColor);
    DeleteObject(hMask);
    return hIcon ? hIcon : LoadIconW(nullptr, MAKEINTRESOURCEW(32512));
}

// ============================================================================
// Whitelist & Config Files
// ============================================================================

static void ensureDefaultFiles() {
    std::wstring gamesPath = g_selfDir + L"\\dv_games.txt";
    if (GetFileAttributesW(gamesPath.c_str()) == INVALID_FILE_ATTRIBUTES) {
        std::ofstream out(gamesPath, std::ios::out | std::ios::trunc);
        if (out) {
            out << "# DVFull - Game Whitelist (one executable filename per line)\n"
                << "# Lines starting with # or ; are ignored.\n"
                << "# Changes can be reloaded from the tray menu -> Reload dv_games.txt.\n\n"
                << "witcher3.exe\n"
                << "Cyberpunk2077.exe\n"
                << "dx12_dv_test.exe\n";
        }
    }

    std::wstring iniPath = g_selfDir + L"\\dv_hook.ini";
    if (GetFileAttributesW(iniPath.c_str()) == INVALID_FILE_ATTRIBUTES) {
        std::ofstream out(iniPath, std::ios::out | std::ios::trunc);
        if (out) {
            out << "; DVFull - Windows 11 Dolby Vision (LLDV) Lock & GPU Tone-Mapper Config\n"
                << "; Hotkeys in-game:\n"
                << ";   Ctrl+Alt+F9  = Cycle mode (0=Passthrough -> 1=StaticMeta -> 2=DynamicL1)\n"
                << ";   Ctrl+Alt+F8  = Reload dv_hook.ini on the fly\n"
                << ";   Ctrl+Alt+F10 = Toggle persistent in-game Micro-HUD\n\n"
                << "[General]\n"
                << "; 0 = Passthrough (0.00ms, DV Dark lock only), 1 = StaticMeta BT.2390, 2 = DynamicL1\n"
                << "mode = 0\n"
                << "; 0 or auto = auto-detect display peak nits from Windows HDR / NVAPI (or specify e.g. 499.0)\n"
                << "target_peak_nits = 0\n"
                << "fallback_source_peak_nits = 1000.0\n"
                << "l1_adapt_up = 0.15\n"
                << "l1_adapt_down = 0.05\n"
                << "l1_max_nits = 4000.0\n"
                << "preserve_hue = 1\n"
                << "hotkey_beep = 1\n"
                << "osd_toast_sec = 3.0\n"
                << "osd_startup_toast = 1\n"
                << "spoof_hdr10plus_gaming = 1\n"
                << "spoof_hdr10plus_ext = 0x59\n";
        }
    }
}

// ============================================================================
// Live Desktop Dolby Vision System Template Capture via NVAPI (no SDK needed)
// ============================================================================

#pragma pack(push, 8)
struct TrayNvHdrColorDataV2 {
    uint32_t version;
    uint32_t cmd;
    uint32_t hdrMode;
    uint32_t static_metadata_descriptor_id;
    uint16_t mastering[12];
    uint32_t hdrColorFormat;
    uint32_t hdrDynamicRange;
    uint32_t hdrBpc;
};

struct TrayNvHdrCapsV3 {
    uint32_t version;
    uint32_t flags;
    uint32_t static_metadata_descriptor_id;
    uint16_t primaries[8];
    uint16_t desired_content_max_luminance;
    uint16_t desired_content_min_luminance;
    uint16_t desired_content_max_fall;
    uint16_t pad0;
    uint8_t  dv_static_metadata[24];
    uint32_t hdr10plus_gaming_caps;
};
#pragma pack(pop)

static bool g_capturedDvTpl = false;
static uint16_t g_capturedMaxCLL = 1022;
static uint16_t g_capturedMaxFALL = 938;
static float g_capturedAutoPeak = 0.0f;

static void captureDesktopDvTemplate() {
    DvSharedState* s = g_shm.ptr();
    if (!s) return;

    HMODULE nv = LoadLibraryW(L"nvapi64.dll");
    if (!nv) return;
    using PFN_QI = void*(__cdecl*)(uint32_t);
    auto qi = reinterpret_cast<PFN_QI>(GetProcAddress(nv, "nvapi_QueryInterface"));
    if (!qi) {
        FreeLibrary(nv);
        return;
    }

    using PFN_Init = int32_t(__cdecl*)();
    using PFN_GetPrimary = int32_t(__cdecl*)(uint32_t*);
    using PFN_HdrCtrl = int32_t(__cdecl*)(uint32_t, void*);
    using PFN_GetCaps = int32_t(__cdecl*)(uint32_t, void*);

    auto pInit = reinterpret_cast<PFN_Init>(qi(0x0150E828));
    auto pPrimary = reinterpret_cast<PFN_GetPrimary>(qi(0x1E9D8A31));
    auto pHdrCtrl = reinterpret_cast<PFN_HdrCtrl>(qi(0x351DA224));
    auto pGetCaps = reinterpret_cast<PFN_GetCaps>(qi(0x84F2A8DF));

    uint32_t dispId = 0;
    if (pInit && pPrimary && pInit() == 0 && pPrimary(&dispId) == 0 && dispId != 0) {
        if (pGetCaps) {
            TrayNvHdrCapsV3 caps{};
            caps.version = (3u << 16) | static_cast<uint32_t>(sizeof(caps));
            caps.flags = (1u << 3);  // driverExpandDefaultHdrParameters
            if (pGetCaps(dispId, &caps) == 0 &&
                caps.desired_content_max_luminance >= 100 &&
                caps.desired_content_max_luminance <= 4000) {
                g_capturedAutoPeak = static_cast<float>(caps.desired_content_max_luminance);
                s->autoTargetPeakNits = g_capturedAutoPeak;
            }
        }
        if (pHdrCtrl) {
            TrayNvHdrColorDataV2 cur{};
            cur.version = (2u << 16) | static_cast<uint32_t>(sizeof(cur));
            cur.cmd = 0;  // NV_HDR_CMD_GET
            if (pHdrCtrl(dispId, &cur) == 0 && cur.hdrMode == 2 &&
                cur.mastering[0] > 0 && cur.mastering[10] > 0 && cur.mastering[11] > 0) {
                std::memcpy(s->dvMastering, cur.mastering, sizeof(s->dvMastering));
                s->hasDvTemplate = 1u;
                g_capturedDvTpl = true;
                g_capturedMaxCLL = cur.mastering[10];
                g_capturedMaxFALL = cur.mastering[11];
            }
        }
    }
    FreeLibrary(nv);
}

static int readIniMode() {
    std::wstring iniPath = g_selfDir + L"\\dv_hook.ini";
    UINT val = GetPrivateProfileIntW(L"General", L"mode", 2, iniPath.c_str());
    return (val <= 2) ? static_cast<int>(val) : 2;
}

static void writeIniMode(int mode) {
    if (mode < 0 || mode > 2) return;
    std::wstring iniPath = g_selfDir + L"\\dv_hook.ini";
    wchar_t buf[8]{};
    std::swprintf(buf, 8, L"%d", mode);
    WritePrivateProfileStringW(L"General", L"mode", buf, iniPath.c_str());
}

static void loadWhitelist() {
    std::wstring gamesPath = g_selfDir + L"\\dv_games.txt";
    std::unordered_set<std::wstring> next;
    std::wifstream in(gamesPath);
    if (in) {
        std::wstring line;
        while (std::getline(in, line)) {
            size_t c = line.find_first_of(L"#;");
            if (c != std::wstring::npos) line = line.substr(0, c);
            line = trimW(line);
            if (!line.empty()) {
                next.insert(toLowerW(line));
            }
        }
    }
    std::lock_guard<std::mutex> lk(g_listMutex);
    g_whitelist = std::move(next);
}

static bool isBlacklistedForAutoDetect(const std::wstring& exeLower, const std::wstring& fullPathLower) {
    if (fullPathLower.find(L"\\windows\\") != std::wstring::npos) return true;
    if (fullPathLower.find(L"\\windowsapps\\") != std::wstring::npos) return true;
    if (fullPathLower.find(L"\\nvidia corporation\\") != std::wstring::npos) return true;

    static const std::unordered_set<std::wstring> kDeny = {
        L"explorer.exe", L"dwm.exe", L"csrss.exe", L"shellexperiencehost.exe",
        L"startmenuexperiencehost.exe", L"searchhost.exe", L"textinputhost.exe",
        L"chrome.exe", L"msedge.exe", L"firefox.exe", L"brave.exe", L"opera.exe", L"vivaldi.exe",
        L"discord.exe", L"telegram.exe", L"steam.exe", L"steamwebhelper.exe",
        L"epicgameslauncher.exe", L"galaxyclient.exe", L"code.exe", L"devenv.exe",
        L"obs64.exe", L"vlc.exe", L"mpv.exe", L"mpc-hc64.exe", L"mpc-be64.exe",
        L"dv_tray.exe", L"dv_run.exe", L"dvfull.exe", L"antigravity.exe", L"codex.exe",
        L"windowsterminal.exe", L"powershell.exe", L"pwsh.exe", L"cmd.exe",
        L"nvcontainer.exe", L"nvidia overlay.exe", L"rtss.exe", L"msiafterburner.exe"
    };
    return kDeny.count(exeLower) > 0;
}

// ============================================================================
// IPC Commands & Telemetry Polling
// ============================================================================

static void pollSharedTelemetry();
static void updateTrayVisuals();

static void sendModeToActiveGame(int mode) {
    if (mode < 0 || mode > 2) return;
    g_selectedMode.store(mode);
    writeIniMode(mode);
    if (DvSharedState* s = g_shm.ptr()) {
        s->desiredMode = mode;
        InterlockedIncrement(&s->commandSeq);
    }
    if (g_live.active) {
        g_live.mode = mode;
    }
    updateTrayVisuals();
    if (g_statusHwnd && IsWindowVisible(g_statusHwnd)) {
        InvalidateRect(g_statusHwnd, nullptr, FALSE);
    }
}

static void sendToggleHudToActiveGame() {
    if (DvSharedState* s = g_shm.ptr()) {
        InterlockedIncrement(&s->toggleOsdSeq);
    }
    if (g_live.active) {
        g_live.persistentOsd = !g_live.persistentOsd;
    }
    if (g_statusHwnd && IsWindowVisible(g_statusHwnd)) {
        InvalidateRect(g_statusHwnd, nullptr, FALSE);
    }
}

static void pollSharedTelemetry() {
    LiveTelemetry next{};
    next.mode = g_selectedMode.load();

    if (DvSharedState* s = g_shm.ptr()) {
        uint64_t now = GetTickCount64();
        uint32_t pid = s->activePid;
        uint64_t ts = s->lastUpdateTickMs;
        if (s->magic == kDvSharedMagic && pid != 0 && now >= ts && (now - ts) < 3000) {
            next.active = true;
            next.pid = pid;
            next.mode = (s->currentMode >= 0 && s->currentMode <= 2) ? s->currentMode : 2;
            next.backend = s->backend;
            next.width = s->width;
            next.height = s->height;
            next.format = s->format;
            next.colorSpace = s->colorSpace;
            next.hasGameMetadata = (s->hasGameMetadata != 0);
            next.gameMaxMasterNits = s->gameMaxMasterNits;
            next.gameMaxCLL = s->gameMaxCLL;
            next.gameMaxFALL = s->gameMaxFALL;
            next.targetPeakNits = (s->targetPeakNits > 10.0f) ? s->targetPeakNits : 499.0f;
            next.persistentOsd = (s->persistentOsd != 0);

            char exeBuf[64]{};
            std::memcpy(exeBuf, s->exeName, sizeof(exeBuf) - 1);
            next.exeName = widenAscii(exeBuf);

            // Sync mode if user cycled via Ctrl+Alt+F9 in-game
            if (g_selectedMode.load() != next.mode) {
                g_selectedMode.store(next.mode);
            }
        }
    }

    bool changed = (next.active != g_live.active) ||
                   (next.pid != g_live.pid) ||
                   (next.mode != g_live.mode) ||
                   (next.backend != g_live.backend) ||
                   (next.width != g_live.width) ||
                   (next.height != g_live.height) ||
                   (next.format != g_live.format) ||
                   (next.hasGameMetadata != g_live.hasGameMetadata) ||
                   (next.gameMaxCLL != g_live.gameMaxCLL) ||
                   (next.gameMaxFALL != g_live.gameMaxFALL) ||
                   (next.persistentOsd != g_live.persistentOsd) ||
                   (next.exeName != g_live.exeName);

    g_live = std::move(next);
    if (changed) {
        updateTrayVisuals();
        if (g_statusHwnd && IsWindowVisible(g_statusHwnd)) {
            InvalidateRect(g_statusHwnd, nullptr, FALSE);
        }
    }
}

static void updateTrayVisuals() {
    if (!g_hwnd) return;

    HICON desiredIcon = g_iconIdle;
    if (!g_enabled.load()) {
        desiredIcon = g_iconPaused;
    } else if (g_live.active) {
        if (g_live.mode == 0) desiredIcon = g_iconMode0;
        else if (g_live.mode == 1) desiredIcon = g_iconMode1;
        else desiredIcon = g_iconMode2;
    }

    wchar_t tip[128]{};
    if (!g_enabled.load()) {
        std::swprintf(tip, 128, L"DVFull: PAUSED | Hooked: %u", g_injectedCount.load());
    } else if (g_live.active) {
        if (g_live.hasGameMetadata) {
            std::swprintf(tip, 128, L"DVFull: %s | %s [%s] | %u/%u -> %.0f nit",
                          g_live.exeName.empty() ? L"Game" : g_live.exeName.c_str(),
                          modeShortNameW(g_live.mode),
                          backendShortW(g_live.backend),
                          g_live.gameMaxCLL,
                          g_live.gameMaxFALL,
                          g_live.targetPeakNits);
        } else {
            std::swprintf(tip, 128, L"DVFull: %s | %s [%s] | DV Lock",
                          g_live.exeName.empty() ? L"Game" : g_live.exeName.c_str(),
                          modeShortNameW(g_live.mode),
                          backendShortW(g_live.backend));
        }
    } else {
        std::swprintf(tip, 128, L"DVFull: Idle (%s) | Mode: %s",
                      g_autoDetect.load() ? L"Auto-Detect" : L"Whitelist",
                      modeShortNameW(g_selectedMode.load()));
    }

    std::wstring newTip(tip);
    if (desiredIcon != g_curIcon || newTip != g_lastTip) {
        g_curIcon = desiredIcon;
        g_lastTip = newTip;
        g_nid.hIcon = desiredIcon;
        wcsncpy_s(g_nid.szTip, tip, _TRUNCATE);
        Shell_NotifyIconW(NIM_MODIFY, &g_nid);
    }
}

// ============================================================================
// Autostart (HKCU\...\Run - no Admin required)
// ============================================================================

static bool isAutostartEnabled() {
    HKEY hk = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunRegKey, 0, KEY_QUERY_VALUE, &hk) != ERROR_SUCCESS) {
        return false;
    }
    DWORD type = 0, cb = 0;
    bool exists = (RegQueryValueExW(hk, kRunValueName, nullptr, &type, nullptr, &cb) == ERROR_SUCCESS);
    RegCloseKey(hk);
    return exists;
}

static void toggleAutostart() {
    HKEY hk = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kRunRegKey, 0, nullptr, 0, KEY_SET_VALUE | KEY_QUERY_VALUE,
                        nullptr, &hk, nullptr) != ERROR_SUCCESS) {
        return;
    }
    if (isAutostartEnabled()) {
        RegDeleteValueW(hk, kRunValueName);
    } else {
        wchar_t exePath[MAX_PATH]{};
        GetModuleFileNameW(nullptr, exePath, MAX_PATH);
        std::wstring val = L"\"" + std::wstring(exePath) + L"\"";
        RegSetValueExW(hk, kRunValueName, 0, REG_SZ,
                       reinterpret_cast<const BYTE*>(val.c_str()),
                       static_cast<DWORD>((val.size() + 1) * sizeof(wchar_t)));
    }
    RegCloseKey(hk);
}

// ============================================================================
// Injection & Auto-Detection Logic
// ============================================================================

static HMODULE findRemoteModuleBase(DWORD pid, const std::wstring& modLower) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid);
    if (snap == INVALID_HANDLE_VALUE) return nullptr;
    MODULEENTRY32W me{};
    me.dwSize = sizeof(me);
    HMODULE found = nullptr;
    if (Module32FirstW(snap, &me)) {
        do {
            if (toLowerW(me.szModule) == modLower) {
                found = me.hModule;
                break;
            }
        } while (Module32NextW(snap, &me));
    }
    CloseHandle(snap);
    return found;
}

struct LargeWindowSearch {
    DWORD pid = 0;
    bool found = false;
};

static BOOL CALLBACK enumLargeWindowProc(HWND hwnd, LPARAM lp) {
    auto* s = reinterpret_cast<LargeWindowSearch*>(lp);
    DWORD wpid = 0;
    GetWindowThreadProcessId(hwnd, &wpid);
    if (wpid != s->pid) return TRUE;
    if (!IsWindowVisible(hwnd)) return TRUE;
    RECT rc{};
    if (GetWindowRect(hwnd, &rc)) {
        int w = rc.right - rc.left;
        int h = rc.bottom - rc.top;
        if (w >= 1280 && h >= 720) {
            s->found = true;
            return FALSE;
        }
    }
    return TRUE;
}

static bool hasLoadedD3DAndLargeWindow(DWORD pid) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, pid);
    if (snap == INVALID_HANDLE_VALUE) return false;
    MODULEENTRY32W me{};
    me.dwSize = sizeof(me);
    bool hasDxgi = false;
    bool hasD3d = false;
    if (Module32FirstW(snap, &me)) {
        do {
            std::wstring m = toLowerW(me.szModule);
            if (m == L"dxgi.dll") hasDxgi = true;
            else if (m == L"d3d12.dll" || m == L"d3d12core.dll" || m == L"d3d11.dll") hasD3d = true;
            if (hasDxgi && hasD3d) break;
        } while (Module32NextW(snap, &me));
    }
    CloseHandle(snap);
    if (!hasDxgi || !hasD3d) return false;

    LargeWindowSearch s{pid, false};
    EnumWindows(enumLargeWindowProc, reinterpret_cast<LPARAM>(&s));
    return s.found;
}

static bool injectIntoPid(DWORD pid) {
    uintptr_t initRva = getExportRva(g_dllPath, "DvHookInit");
    if (initRva == 0) initRva = g_initRva;
    if (initRva == 0) return false;

    HANDLE hProc = OpenProcess(
        PROCESS_CREATE_THREAD | PROCESS_QUERY_INFORMATION | PROCESS_VM_OPERATION | PROCESS_VM_WRITE | PROCESS_VM_READ,
        FALSE, pid);
    if (!hProc) return false;

    BOOL isWow64 = FALSE;
    if (IsWow64Process(hProc, &isWow64) && isWow64) {
        CloseHandle(hProc);
        return false;
    }

    if (findRemoteModuleBase(pid, L"dv_hook.dll") != nullptr) {
        CloseHandle(hProc);
        return true;
    }

    const size_t bytes = (g_dllPath.size() + 1) * sizeof(wchar_t);
    void* remoteMem = VirtualAllocEx(hProc, nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!remoteMem) {
        CloseHandle(hProc);
        return false;
    }
    if (!WriteProcessMemory(hProc, remoteMem, g_dllPath.c_str(), bytes, nullptr)) {
        VirtualFreeEx(hProc, remoteMem, 0, MEM_RELEASE);
        CloseHandle(hProc);
        return false;
    }

    HMODULE hK32 = GetModuleHandleW(L"kernel32.dll");
    auto pLoadLib = reinterpret_cast<LPTHREAD_START_ROUTINE>(GetProcAddress(hK32, "LoadLibraryW"));
    HANDLE hLoad = CreateRemoteThread(hProc, nullptr, 0, pLoadLib, remoteMem, 0, nullptr);
    if (!hLoad) {
        VirtualFreeEx(hProc, remoteMem, 0, MEM_RELEASE);
        CloseHandle(hProc);
        return false;
    }
    WaitForSingleObject(hLoad, 10000);
    CloseHandle(hLoad);
    VirtualFreeEx(hProc, remoteMem, 0, MEM_RELEASE);

    HMODULE remoteBase = findRemoteModuleBase(pid, L"dv_hook.dll");
    bool ok = false;
    if (remoteBase) {
        auto remoteInit = reinterpret_cast<LPTHREAD_START_ROUTINE>(
            reinterpret_cast<uintptr_t>(remoteBase) + initRva);
        HANDLE hInit = CreateRemoteThread(hProc, nullptr, 0, remoteInit, nullptr, 0, nullptr);
        if (hInit) {
            WaitForSingleObject(hInit, 10000);
            CloseHandle(hInit);
            ok = true;
        }
    }
    CloseHandle(hProc);
    return ok;
}

static void watcherLoop() {
    std::unordered_set<DWORD> seenPids;
    const DWORD myPid = GetCurrentProcessId();

    while (g_running.load()) {
        if (g_enabled.load()) {
            HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
            if (snap != INVALID_HANDLE_VALUE) {
                std::unordered_set<DWORD> alive;
                PROCESSENTRY32W pe{};
                pe.dwSize = sizeof(pe);
                if (Process32FirstW(snap, &pe)) {
                    do {
                        DWORD pid = pe.th32ProcessID;
                        alive.insert(pid);
                        if (pid <= 4 || pid == myPid || seenPids.count(pid)) continue;

                        std::wstring exeLower = toLowerW(pe.szExeFile);
                        bool isWhitelisted = false;
                        {
                            std::lock_guard<std::mutex> lk(g_listMutex);
                            isWhitelisted = (g_whitelist.count(exeLower) > 0);
                        }

                        if (isWhitelisted) {
                            if (injectIntoPid(pid)) {
                                seenPids.insert(pid);
                                g_injectedCount.fetch_add(1);
                            }
                        } else if (g_autoDetect.load()) {
                            HANDLE hQ = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
                            std::wstring fullPath;
                            if (hQ) {
                                wchar_t pbuf[MAX_PATH]{};
                                DWORD sz = MAX_PATH;
                                if (QueryFullProcessImageNameW(hQ, 0, pbuf, &sz)) {
                                    fullPath = toLowerW(pbuf);
                                }
                                CloseHandle(hQ);
                            }
                            if (!fullPath.empty() && !isBlacklistedForAutoDetect(exeLower, fullPath)) {
                                if (hasLoadedD3DAndLargeWindow(pid)) {
                                    if (injectIntoPid(pid)) {
                                        seenPids.insert(pid);
                                        g_injectedCount.fetch_add(1);
                                    }
                                }
                            }
                        }
                    } while (Process32NextW(snap, &pe));
                }
                CloseHandle(snap);

                for (auto it = seenPids.begin(); it != seenPids.end();) {
                    if (!alive.count(*it)) it = seenPids.erase(it);
                    else ++it;
                }
            }
        }

        for (int i = 0; i < 4 && g_running.load(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
    }
}

static void openLatestLogInNotepad() {
    wchar_t tempDir[MAX_PATH]{};
    GetTempPathW(MAX_PATH, tempDir);
    std::wstring pat = std::wstring(tempDir) + L"dv_hook_*.log";

    WIN32_FIND_DATAW fd{};
    HANDLE hf = FindFirstFileW(pat.c_str(), &fd);
    if (hf == INVALID_HANDLE_VALUE) {
        MessageBoxW(nullptr, L"No dv_hook_*.log files found in %TEMP% yet.", L"DVFull", MB_ICONINFORMATION);
        return;
    }

    FILETIME bestTime{};
    std::wstring bestName;
    do {
        if (CompareFileTime(&fd.ftLastWriteTime, &bestTime) >= 0) {
            bestTime = fd.ftLastWriteTime;
            bestName = fd.cFileName;
        }
    } while (FindNextFileW(hf, &fd));
    FindClose(hf);

    if (!bestName.empty()) {
        std::wstring full = std::wstring(tempDir) + bestName;
        ShellExecuteW(nullptr, L"open", L"notepad.exe", full.c_str(), nullptr, SW_SHOW);
    }
}

// ============================================================================
// Live Status Window (for 2nd monitor or quick check)
// ============================================================================

static void fillSolidRect(HDC hdc, const RECT& r, COLORREF c) {
    HBRUSH br = CreateSolidBrush(c);
    FillRect(hdc, &r, br);
    DeleteObject(br);
}

static void drawRoundedBox(HDC hdc, const RECT& r, int radius, COLORREF fillCol, COLORREF borderCol) {
    HBRUSH br = CreateSolidBrush(fillCol);
    HPEN pen = CreatePen(PS_SOLID, 1, borderCol);
    HGDIOBJ oldBr = SelectObject(hdc, br);
    HGDIOBJ oldPen = SelectObject(hdc, pen);
    RoundRect(hdc, r.left, r.top, r.right, r.bottom, radius, radius);
    SelectObject(hdc, oldBr);
    SelectObject(hdc, oldPen);
    DeleteObject(br);
    DeleteObject(pen);
}

static void paintStatusWindow(HWND hwnd) {
    PAINTSTRUCT ps{};
    HDC hdc = BeginPaint(hwnd, &ps);
    RECT cr{};
    GetClientRect(hwnd, &cr);
    const int W = cr.right - cr.left;
    const int H = cr.bottom - cr.top;
    if (W <= 0 || H <= 0) {
        EndPaint(hwnd, &ps);
        return;
    }

    HDC memDc = CreateCompatibleDC(hdc);
    HBITMAP bmp = CreateCompatibleBitmap(hdc, W, H);
    HGDIOBJ oldBmp = SelectObject(memDc, bmp);

    // Palette
    const COLORREF colBg = RGB(16, 17, 26);
    const COLORREF colCard = RGB(24, 26, 39);
    const COLORREF colBorder = RGB(45, 50, 74);
    const COLORREF colText = RGB(236, 240, 248);
    const COLORREF colMuted = RGB(145, 154, 178);

    const int activeMode = g_live.active ? g_live.mode : g_selectedMode.load();
    COLORREF colAccent = RGB(124, 77, 255);  // violet idle
    if (!g_enabled.load()) colAccent = RGB(120, 125, 140);
    else if (g_live.active) {
        if (activeMode == 0) colAccent = RGB(76, 230, 140);       // emerald green
        else if (activeMode == 1) colAccent = RGB(255, 184, 38);  // amber
        else colAccent = RGB(0, 224, 255);                        // cyan
    }

    fillSolidRect(memDc, cr, colBg);

    // Top accent bar
    RECT topBar{0, 0, W, 4};
    fillSolidRect(memDc, topBar, colAccent);

    HFONT fTitle = CreateFontW(20, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                               OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                               DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
    HFONT fLabel = CreateFontW(15, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                               OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                               DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
    HFONT fMono = CreateFontW(15, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                              OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                              FIXED_PITCH | FF_MODERN, L"Consolas");
    HFONT fSmall = CreateFontW(13, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                               OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                               DEFAULT_PITCH | FF_SWISS, L"Segoe UI");

    SetBkMode(memDc, TRANSPARENT);

    // Header
    SelectObject(memDc, fTitle);
    SetTextColor(memDc, colText);
    RECT rTitle{16, 14, W - 160, 40};
    DrawTextW(memDc, L"DVFull Live Telemetry", -1, &rTitle, DT_LEFT | DT_VCENTER | DT_SINGLELINE);

    // Status pill on top-right
    RECT rPill{W - 156, 14, W - 16, 40};
    drawRoundedBox(memDc, rPill, 8, RGB(28, 32, 48), colAccent);
    SelectObject(memDc, fLabel);
    SetTextColor(memDc, colAccent);
    const wchar_t* pillText = L"IDLE";
    if (!g_enabled.load()) pillText = L"PAUSED";
    else if (g_live.active) {
        if (activeMode == 0) pillText = L"PASSTHROUGH";
        else if (activeMode == 1) pillText = L"STATIC META";
        else pillText = L"DYNAMIC L1";
    }
    DrawTextW(memDc, pillText, -1, &rPill, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

    // Telemetry card
    RECT rCard{16, 50, W - 16, 198};
    drawRoundedBox(memDc, rCard, 10, colCard, colBorder);

    struct Row { const wchar_t* key; std::wstring val; COLORREF valCol; };
    std::vector<Row> rows;

    wchar_t buf[160]{};
    if (g_live.active) {
        std::swprintf(buf, 160, L"%s  (PID %u)",
                      g_live.exeName.empty() ? L"Unknown" : g_live.exeName.c_str(), g_live.pid);
        rows.push_back({L"Game Process", buf, colText});

        rows.push_back({L"Pipeline", backendNameW(g_live.backend), colAccent});

        std::swprintf(buf, 160, L"%ux%u  |  %s",
                      g_live.width, g_live.height, formatNameW(g_live.format, g_live.colorSpace));
        rows.push_back({L"SwapChain", buf, colText});

        if (g_live.hasGameMetadata) {
            std::swprintf(buf, 160, L"Master %.0f | MaxCLL %u | MaxFALL %u nit",
                          g_live.gameMaxMasterNits, g_live.gameMaxCLL, g_live.gameMaxFALL);
        } else {
            std::swprintf(buf, 160, L"None (using DV system lock)");
        }
        rows.push_back({L"Game Metadata", buf, colText});

        std::swprintf(buf, 160, L"%.0f nit  |  HUD: %s",
                      g_live.targetPeakNits,
                      g_live.persistentOsd ? L"PINNED ON" : L"Auto-Toast (3s)");
        rows.push_back({L"DV Target / HUD", buf, g_live.persistentOsd ? colAccent : colText});
    } else {
        rows.push_back({L"Game Process", L"Waiting for HDR game...", colMuted});
        rows.push_back({L"Watcher Mode", g_autoDetect.load() ? L"Auto-Detect DX11/DX12" : L"Whitelist (dv_games.txt)", colText});
        std::swprintf(buf, 160, L"%d - %s (default for next launch)", activeMode, modeShortNameW(activeMode));
        rows.push_back({L"Selected Mode", buf, colAccent});
        std::swprintf(buf, 160, L"%u process(es) hooked this session", g_injectedCount.load());
        rows.push_back({L"Session", buf, colMuted});
        if (g_capturedDvTpl) {
            if (g_capturedAutoPeak >= 100.0f) {
                std::swprintf(buf, 160, L"Auto-captured (%u/%u) | Peak %.0f nit",
                              g_capturedMaxCLL, g_capturedMaxFALL, g_capturedAutoPeak);
            } else {
                std::swprintf(buf, 160, L"Auto-captured (%u/%u)",
                              g_capturedMaxCLL, g_capturedMaxFALL);
            }
            rows.push_back({L"DV Lock", buf, colText});
        } else {
            rows.push_back({L"DV Lock", L"RGB LLDV (fallback 1022/938)", colText});
        }
    }

    int y = rCard.top + 12;
    for (const auto& row : rows) {
        RECT rKey{rCard.left + 14, y, rCard.left + 138, y + 24};
        RECT rVal{rCard.left + 142, y, rCard.right - 12, y + 24};
        SelectObject(memDc, fLabel);
        SetTextColor(memDc, colMuted);
        DrawTextW(memDc, row.key, -1, &rKey, DT_LEFT | DT_VCENTER | DT_SINGLELINE);

        SelectObject(memDc, fMono);
        SetTextColor(memDc, row.valCol);
        DrawTextW(memDc, row.val.c_str(), -1, &rVal, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
        y += 26;
    }

    // Bottom interactive buttons: [0] Passthrough | [1] Static Meta | [2] Dynamic L1 | HUD Pin
    const wchar_t* btnLabels[4] = {L"0: Passthrough", L"1: Static Meta", L"2: Dynamic L1", L"Pin HUD"};
    const int btnY = 208;
    const int btnH = 30;
    const int gap = 8;
    const int totalW = W - 32 - gap * 3;
    const int w0 = (totalW * 27) / 100;
    const int w1 = (totalW * 27) / 100;
    const int w2 = (totalW * 27) / 100;
    const int w3 = totalW - w0 - w1 - w2;
    const int widths[4] = {w0, w1, w2, w3};

    int bx = 16;
    for (int i = 0; i < 4; ++i) {
        g_btnRects[i] = RECT{bx, btnY, bx + widths[i], btnY + btnH};
        bx += widths[i] + gap;

        bool selected = (i < 3) ? (activeMode == i) : (g_live.active && g_live.persistentOsd);
        bool hovered = (g_hoverBtn == i);

        COLORREF bCol = colBorder;
        COLORREF fCol = hovered ? RGB(38, 42, 62) : colCard;
        COLORREF tCol = colText;
        if (selected) {
            COLORREF accentBtn = (i == 0) ? RGB(76, 230, 140)
                               : (i == 1) ? RGB(255, 184, 38)
                               : (i == 2) ? RGB(0, 224, 255)
                                          : RGB(180, 130, 255);
            bCol = accentBtn;
            fCol = hovered ? RGB(42, 48, 70) : RGB(30, 36, 54);
            tCol = accentBtn;
        }

        drawRoundedBox(memDc, g_btnRects[i], 6, fCol, bCol);
        SelectObject(memDc, fLabel);
        SetTextColor(memDc, tCol);
        DrawTextW(memDc, btnLabels[i], -1, &g_btnRects[i], DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    }

    // Footer hotkeys hint
    SelectObject(memDc, fSmall);
    SetTextColor(memDc, colMuted);
    RECT rFoot{16, 244, W - 16, H - 6};
    DrawTextW(memDc, L"Hotkeys: Ctrl+Alt+F9 Mode  |  Ctrl+Alt+F10 Pin HUD  |  Ctrl+Alt+F8 Reload INI",
              -1, &rFoot, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

    BitBlt(hdc, 0, 0, W, H, memDc, 0, 0, SRCCOPY);

    DeleteObject(fTitle);
    DeleteObject(fLabel);
    DeleteObject(fMono);
    DeleteObject(fSmall);
    SelectObject(memDc, oldBmp);
    DeleteObject(bmp);
    DeleteDC(memDc);
    EndPaint(hwnd, &ps);
}

static LRESULT CALLBACK StatusWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT:
            paintStatusWindow(hwnd);
            return 0;
        case WM_MOUSEMOVE: {
            POINT pt{static_cast<short>(LOWORD(lp)), static_cast<short>(HIWORD(lp))};
            int nextHover = -1;
            for (int i = 0; i < 4; ++i) {
                if (PtInRect(&g_btnRects[i], pt)) {
                    nextHover = i;
                    break;
                }
            }
            if (nextHover != g_hoverBtn) {
                g_hoverBtn = nextHover;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }
        case WM_LBUTTONUP: {
            POINT pt{static_cast<short>(LOWORD(lp)), static_cast<short>(HIWORD(lp))};
            for (int i = 0; i < 4; ++i) {
                if (PtInRect(&g_btnRects[i], pt)) {
                    if (i < 3) sendModeToActiveGame(i);
                    else sendToggleHudToActiveGame();
                    break;
                }
            }
            return 0;
        }
        case WM_CLOSE:
            ShowWindow(hwnd, SW_HIDE);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static void showStatusWindow() {
    if (!g_statusHwnd) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = StatusWndProc;
        wc.hInstance = g_hInst;
        wc.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
        wc.hIcon = g_iconIdle;
        wc.lpszClassName = L"DVFullLiveStatusWnd";
        RegisterClassExW(&wc);

        DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
        RECT rc{0, 0, 480, 272};
        AdjustWindowRectEx(&rc, style, FALSE, 0);

        g_statusHwnd = CreateWindowExW(
            0, wc.lpszClassName, L"DVFull — Live Status",
            style, CW_USEDEFAULT, CW_USEDEFAULT,
            rc.right - rc.left, rc.bottom - rc.top,
            nullptr, nullptr, g_hInst, nullptr);
    }
    if (g_statusHwnd) {
        pollSharedTelemetry();
        ShowWindow(g_statusHwnd, SW_SHOWNORMAL);
        SetForegroundWindow(g_statusHwnd);
        InvalidateRect(g_statusHwnd, nullptr, FALSE);
    }
}

// ============================================================================
// Tray Context Menu & Hidden Message Window
// ============================================================================

static void showTrayMenu(HWND hwnd) {
    pollSharedTelemetry();

    HMENU menu = CreatePopupMenu();

    wchar_t statusLine[160]{};
    if (g_live.active) {
        std::swprintf(statusLine, 160, L"Active: %s | %s [%s]",
                      g_live.exeName.empty() ? L"Game" : g_live.exeName.c_str(),
                      modeShortNameW(g_live.mode),
                      backendShortW(g_live.backend));
        AppendMenuW(menu, MF_STRING | MF_GRAYED, 0, statusLine);

        if (g_live.hasGameMetadata) {
            std::swprintf(statusLine, 160, L"Meta: CLL %u / FALL %u -> %.0f nit",
                          g_live.gameMaxCLL, g_live.gameMaxFALL, g_live.targetPeakNits);
            AppendMenuW(menu, MF_STRING | MF_GRAYED, 0, statusLine);
        }
    } else {
        AppendMenuW(menu, MF_STRING | MF_GRAYED, 0, L"Status: Idle (no active HDR game)");
    }

    AppendMenuW(menu, MF_STRING, ID_TRAY_SHOW_STATUS, L"Open Live Status Window...");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);

    const int curMode = g_live.active ? g_live.mode : g_selectedMode.load();
    AppendMenuW(menu, MF_STRING, ID_TRAY_MODE_0, L"Mode 0: Passthrough (0 ms)");
    AppendMenuW(menu, MF_STRING, ID_TRAY_MODE_1, L"Mode 1: Static Meta (BT.2390)");
    AppendMenuW(menu, MF_STRING, ID_TRAY_MODE_2, L"Mode 2: Dynamic L1 (Xbox-style)");
    CheckMenuRadioItem(menu, ID_TRAY_MODE_0, ID_TRAY_MODE_2, ID_TRAY_MODE_0 + curMode, MF_BYCOMMAND);

    AppendMenuW(menu, MF_STRING | ((g_live.active && g_live.persistentOsd) ? MF_CHECKED : 0),
                ID_TRAY_TOGGLE_HUD, L"Pin In-Game HUD (Ctrl+Alt+F10)");

    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING | (g_enabled.load() ? MF_CHECKED : 0), ID_TRAY_ENABLED, L"DVFull Active");
    AppendMenuW(menu, MF_STRING | (g_autoDetect.load() ? MF_CHECKED : 0), ID_TRAY_AUTODETECT, L"Auto-Detect All DX11/DX12 Games");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, ID_TRAY_EDIT_GAMES, L"Edit dv_games.txt (Whitelist)");
    AppendMenuW(menu, MF_STRING, ID_TRAY_EDIT_INI, L"Edit dv_hook.ini (Tone-Mapper)");
    AppendMenuW(menu, MF_STRING, ID_TRAY_RELOAD, L"Reload dv_games.txt");
    AppendMenuW(menu, MF_STRING, ID_TRAY_OPEN_LOG, L"Open Latest Hook Log");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING | (isAutostartEnabled() ? MF_CHECKED : 0), ID_TRAY_AUTOSTART, L"Start with Windows");
    AppendMenuW(menu, MF_STRING, ID_TRAY_EXIT, L"Exit");

    POINT pt{};
    GetCursorPos(&pt);
    SetForegroundWindow(hwnd);
    TrackPopupMenu(menu, TPM_RIGHTBUTTON | TPM_BOTTOMALIGN, pt.x, pt.y, 0, hwnd, nullptr);
    PostMessageW(hwnd, WM_NULL, 0, 0);
    DestroyMenu(menu);
}

static LRESULT CALLBACK TrayWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_TIMER:
            if (wp == TIMER_POLL_IPC) {
                pollSharedTelemetry();
            }
            return 0;
        case WM_TRAYICON:
            if (lp == WM_RBUTTONUP || lp == WM_CONTEXTMENU) {
                showTrayMenu(hwnd);
            } else if (lp == WM_LBUTTONDBLCLK) {
                showStatusWindow();
            } else if (lp == WM_LBUTTONUP) {
                showTrayMenu(hwnd);
            }
            return 0;
        case WM_COMMAND:
            switch (LOWORD(wp)) {
                case ID_TRAY_SHOW_STATUS:
                    showStatusWindow();
                    return 0;
                case ID_TRAY_MODE_0:
                    sendModeToActiveGame(0);
                    return 0;
                case ID_TRAY_MODE_1:
                    sendModeToActiveGame(1);
                    return 0;
                case ID_TRAY_MODE_2:
                    sendModeToActiveGame(2);
                    return 0;
                case ID_TRAY_TOGGLE_HUD:
                    sendToggleHudToActiveGame();
                    return 0;
                case ID_TRAY_ENABLED:
                    g_enabled.store(!g_enabled.load());
                    updateTrayVisuals();
                    if (g_statusHwnd && IsWindowVisible(g_statusHwnd)) {
                        InvalidateRect(g_statusHwnd, nullptr, FALSE);
                    }
                    return 0;
                case ID_TRAY_AUTODETECT:
                    g_autoDetect.store(!g_autoDetect.load());
                    updateTrayVisuals();
                    if (g_statusHwnd && IsWindowVisible(g_statusHwnd)) {
                        InvalidateRect(g_statusHwnd, nullptr, FALSE);
                    }
                    return 0;
                case ID_TRAY_EDIT_GAMES: {
                    std::wstring p = g_selfDir + L"\\dv_games.txt";
                    ShellExecuteW(nullptr, L"open", L"notepad.exe", p.c_str(), nullptr, SW_SHOW);
                    return 0;
                }
                case ID_TRAY_EDIT_INI: {
                    std::wstring p = g_selfDir + L"\\dv_hook.ini";
                    ShellExecuteW(nullptr, L"open", L"notepad.exe", p.c_str(), nullptr, SW_SHOW);
                    return 0;
                }
                case ID_TRAY_RELOAD:
                    loadWhitelist();
                    if (!g_live.active) {
                        captureDesktopDvTemplate();
                        if (g_statusHwnd && IsWindowVisible(g_statusHwnd)) {
                            InvalidateRect(g_statusHwnd, nullptr, FALSE);
                        }
                    }
                    return 0;
                case ID_TRAY_OPEN_LOG:
                    openLatestLogInNotepad();
                    return 0;
                case ID_TRAY_AUTOSTART:
                    toggleAutostart();
                    return 0;
                case ID_TRAY_EXIT:
                    g_running.store(false);
                    if (g_statusHwnd) {
                        DestroyWindow(g_statusHwnd);
                        g_statusHwnd = nullptr;
                    }
                    DestroyWindow(hwnd);
                    return 0;
            }
            break;
        case WM_DESTROY:
            KillTimer(hwnd, TIMER_POLL_IPC);
            Shell_NotifyIconW(NIM_DELETE, &g_nid);
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, PWSTR, int) {
    g_hInst = hInst;
    HANDLE hMutex = CreateMutexW(nullptr, TRUE, L"Local\\DVFull_Tray_Daemon");
    if (!hMutex || GetLastError() == ERROR_ALREADY_EXISTS) {
        if (hMutex) CloseHandle(hMutex);
        return 0;
    }

    g_selfDir = getSelfDirW();
    g_dllPath = g_selfDir + L"\\dv_hook.dll";
    if (GetFileAttributesW(g_dllPath.c_str()) == INVALID_FILE_ATTRIBUTES) {
        MessageBoxW(nullptr, L"dv_hook.dll not found next to dv_tray.exe!", L"DVFull Error", MB_ICONERROR);
        CloseHandle(hMutex);
        return 1;
    }

    g_initRva = getExportRva(g_dllPath, "DvHookInit");
    if (g_initRva == 0) {
        MessageBoxW(nullptr, L"Failed to resolve DvHookInit export in dv_hook.dll!", L"DVFull Error", MB_ICONERROR);
        CloseHandle(hMutex);
        return 1;
    }

    ensureDefaultFiles();
    loadWhitelist();
    g_selectedMode.store(readIniMode());
    g_shm.openOrCreate();
    captureDesktopDvTemplate();

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = TrayWndProc;
    wc.hInstance = hInst;
    wc.lpszClassName = L"DVFullTrayHiddenWnd";
    RegisterClassExW(&wc);

    g_hwnd = CreateWindowExW(0, wc.lpszClassName, L"DVFullTray", 0, 0, 0, 0, 0,
                             HWND_MESSAGE, nullptr, hInst, nullptr);
    if (!g_hwnd) {
        CloseHandle(hMutex);
        return 1;
    }

    // Create color-coded tray icons (ARGB)
    g_iconIdle   = createDvTrayIcon(0xFF141226u, 0xFF7C4DFFu, 0xFF9BE7FFu, 0xFF141226u);
    g_iconPaused = createDvTrayIcon(0xFF1C1E26u, 0xFF606678u, 0xFF9AA0B0u, 0xFF1C1E26u);
    g_iconMode0  = createDvTrayIcon(0xFF0E241Au, 0xFF4CE68Cu, 0xFF78FFAEu, 0xFF4CE68Cu);  // Green: Passthrough
    g_iconMode1  = createDvTrayIcon(0xFF281D0Cu, 0xFFFFB826u, 0xFFFFD875u, 0xFFFFB826u);  // Amber: Static Meta
    g_iconMode2  = createDvTrayIcon(0xFF0B1E2Cu, 0xFF00E5FFu, 0xFFFFFFFFu, 0xFF00E5FFu);  // Cyan: Dynamic L1
    g_curIcon = g_iconIdle;

    g_nid.cbSize = sizeof(g_nid);
    g_nid.hWnd = g_hwnd;
    g_nid.uID = 1;
    g_nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    g_nid.uCallbackMessage = WM_TRAYICON;
    g_nid.hIcon = g_iconIdle;
    Shell_NotifyIconW(NIM_ADD, &g_nid);
    updateTrayVisuals();

    SetTimer(g_hwnd, TIMER_POLL_IPC, 250, nullptr);

    std::thread watcher(watcherLoop);

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    g_running.store(false);
    if (watcher.joinable()) watcher.join();
    if (g_iconIdle) DestroyIcon(g_iconIdle);
    if (g_iconPaused) DestroyIcon(g_iconPaused);
    if (g_iconMode0) DestroyIcon(g_iconMode0);
    if (g_iconMode1) DestroyIcon(g_iconMode1);
    if (g_iconMode2) DestroyIcon(g_iconMode2);
    CloseHandle(hMutex);
    return 0;
}
