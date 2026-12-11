#include <windows.h>
#include <tlhelp32.h>
#include <d3d11.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "dv_shared.h"

using Microsoft::WRL::ComPtr;

// ============================================================================
// Logging (%TEMP%\dv_hook_<pid>.log + OutputDebugString)
// ============================================================================

static std::mutex g_logMutex;
static FILE* g_logFile = nullptr;
static HMODULE g_selfModule = nullptr;
static char g_exeBaseName[64] = "unknown.exe";

static void openLogLocked() {
    if (g_logFile) return;
    char tempDir[MAX_PATH]{};
    GetTempPathA(MAX_PATH, tempDir);
    char path[MAX_PATH]{};
    std::snprintf(path, sizeof(path), "%sdv_hook_%lu.log", tempDir, GetCurrentProcessId());
    g_logFile = std::fopen(path, "a");
}

static void logMsg(const char* fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);

    SYSTEMTIME st{};
    GetLocalTime(&st);
    char line[1152];
    std::snprintf(line, sizeof(line), "[%02u:%02u:%02u.%03u][pid=%lu] %s\n",
                  st.wHour, st.wMinute, st.wSecond, st.wMilliseconds,
                  GetCurrentProcessId(), buf);

    OutputDebugStringA(line);
    std::lock_guard<std::mutex> lk(g_logMutex);
    openLogLocked();
    if (g_logFile) {
        std::fputs(line, g_logFile);
        std::fflush(g_logFile);
    }
}

// ============================================================================
// Configuration (dv_hook.ini next to dv_hook.dll) + OSD Toast State
// ============================================================================

struct HotkeyBinding {
    bool enabled = false;
    bool ctrl = false;
    bool alt = false;
    bool shift = false;
    bool win = false;
    UINT vk = 0;
    std::string display = "None";
};

struct HookConfig {
    int mode = 0;                     // 0 = Passthrough, 1 = StaticMeta, 2 = DynamicL1
    float targetPeakNits = 499.0f;    // Auto-detected display peak in nits
    float fallbackSourcePeak = 1000.0f;
    float l1AdaptUp = 0.15f;
    float l1AdaptDown = 0.05f;
    float l1MaxNits = 4000.0f;
    int preserveHue = 1;
    int hotkeyBeep = 1;
    float osdToastSec = 3.0f;         // Seconds to display in-shader toast on change
    int osdStartupToast = 1;          // Show brief toast on first HDR frame
    int spoofHdr10PlusGaming = 1;     // Spoof HDR10+ Gaming caps/output mode for games like Cyberpunk 2077
    int spoofHdr10PlusExt = 0x59;     // CTA-861 HDR10+ Gaming VSVDB capability byte (AppVer=1 + Gaming/SSTM/VRR)

    // Configurable in-game hotkeys (defaults work on 60%/65%/75%/TKL/full keyboards
    // and avoid F5/F9 quick-save/load & Alt+Z/R overlays)
    HotkeyBinding hkCycleMode{true, true, true, false, false, VK_OEM_4, "Ctrl+Alt+["};
    HotkeyBinding hkToggleHud{true, true, true, false, false, VK_OEM_6, "Ctrl+Alt+]"};
    HotkeyBinding hkReloadIni{true, true, true, false, false, VK_OEM_5, "Ctrl+Alt+\\"};
};

static std::mutex g_cfgMutex;
static HookConfig g_cfg{};

static std::atomic<uint64_t> g_osdUntilMs{0};
static std::atomic<bool> g_osdPersistent{false};
static std::atomic<bool> g_processExiting{false};
static std::atomic<uint32_t> g_spoofedOutputMode{1};       // 1=HDR10, 2=HDR10+ Gaming
static std::atomic<uint32_t> g_spoofedSourceCs{0xFFFFFFFFu}; // 0xFFFFFFFF = unset, 0/1/12 = spoofed NV_COLORSPACE_TYPE

static DvSharedMemory g_shm;
static LONG g_lastHandledCmdSeq = 0;
static LONG g_lastHandledToggleOsdSeq = 0;
static LONG g_lastHandledReloadSeq = 0;

static void triggerOsdToast(float seconds = -1.0f) {
    float dur = (seconds > 0.0f) ? seconds : g_cfg.osdToastSec;
    if (dur <= 0.0f) return;
    uint64_t until = GetTickCount64() + static_cast<uint64_t>(dur * 1000.0f);
    g_osdUntilMs.store(until, std::memory_order_relaxed);
}

static std::string getDllDirA() {
    char buf[MAX_PATH]{};
    GetModuleFileNameA(g_selfModule, buf, MAX_PATH);
    std::string s(buf);
    size_t pos = s.find_last_of("\\/");
    return (pos == std::string::npos) ? "." : s.substr(0, pos);
}

static const char* modeLabel(int m) {
    switch (m) {
        case 0: return "Passthrough (0.00ms)";
        case 1: return "StaticMeta BT.2390";
        case 2: return "DynamicL1 (Xbox-style)";
        default: return "Unknown";
    }
}

static std::string trimStr(const std::string& s) {
    size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return {};
    size_t b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}

static std::string toLowerAscii(std::string s) {
    for (char& c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

static bool parseKeyToken(const std::string& tokLower, UINT& outVk, std::string& outName) {
    if (tokLower.size() == 1) {
        char c = tokLower[0];
        if (c >= 'a' && c <= 'z') {
            outVk = static_cast<UINT>('A' + (c - 'a'));
            outName.assign(1, static_cast<char>('A' + (c - 'a')));
            return true;
        }
        if (c >= '0' && c <= '9') {
            outVk = static_cast<UINT>('0' + (c - '0'));
            outName.assign(1, c);
            return true;
        }
    }

    if (tokLower.size() >= 2 && tokLower[0] == 'f') {
        bool allDigits = true;
        for (size_t i = 1; i < tokLower.size(); ++i) {
            if (!std::isdigit(static_cast<unsigned char>(tokLower[i]))) { allDigits = false; break; }
        }
        if (allDigits) {
            int n = std::atoi(tokLower.c_str() + 1);
            if (n >= 1 && n <= 24) {
                outVk = static_cast<UINT>(VK_F1 + (n - 1));
                outName = "F" + std::to_string(n);
                return true;
            }
        }
    }

    auto parseNumpadDigit = [&](const char* prefix) -> bool {
        size_t plen = std::strlen(prefix);
        if (tokLower.size() == plen + 1 && tokLower.compare(0, plen, prefix) == 0 &&
            tokLower[plen] >= '0' && tokLower[plen] <= '9') {
            int d = tokLower[plen] - '0';
            outVk = static_cast<UINT>(VK_NUMPAD0 + d);
            outName = "Num" + std::to_string(d);
            return true;
        }
        return false;
    };
    if (parseNumpadDigit("num") || parseNumpadDigit("numpad")) return true;

    struct KeyAlias { const char* alias; UINT vk; const char* canon; };
    static const KeyAlias kAliases[] = {
        {"pageup", VK_PRIOR, "PageUp"}, {"pgup", VK_PRIOR, "PageUp"}, {"prior", VK_PRIOR, "PageUp"},
        {"pagedown", VK_NEXT, "PageDown"}, {"pgdn", VK_NEXT, "PageDown"}, {"next", VK_NEXT, "PageDown"},
        {"home", VK_HOME, "Home"},
        {"end", VK_END, "End"},
        {"insert", VK_INSERT, "Insert"}, {"ins", VK_INSERT, "Insert"},
        {"delete", VK_DELETE, "Delete"}, {"del", VK_DELETE, "Delete"},
        {"pause", VK_PAUSE, "Pause"}, {"break", VK_PAUSE, "Pause"},
        {"scrolllock", VK_SCROLL, "ScrollLock"}, {"scrlk", VK_SCROLL, "ScrollLock"},
        {"printscreen", VK_SNAPSHOT, "PrintScreen"}, {"prtsc", VK_SNAPSHOT, "PrintScreen"}, {"snapshot", VK_SNAPSHOT, "PrintScreen"},
        {"space", VK_SPACE, "Space"},
        {"tab", VK_TAB, "Tab"},
        {"backspace", VK_BACK, "Backspace"}, {"bs", VK_BACK, "Backspace"},
        {"enter", VK_RETURN, "Enter"}, {"return", VK_RETURN, "Enter"},
        {"esc", VK_ESCAPE, "Esc"}, {"escape", VK_ESCAPE, "Esc"},
        {"up", VK_UP, "Up"}, {"down", VK_DOWN, "Down"}, {"left", VK_LEFT, "Left"}, {"right", VK_RIGHT, "Right"},
        {"numadd", VK_ADD, "NumAdd"}, {"numsub", VK_SUBTRACT, "NumSub"},
        {"nummul", VK_MULTIPLY, "NumMul"}, {"numdiv", VK_DIVIDE, "NumDiv"}, {"numdec", VK_DECIMAL, "NumDec"},
        {"minus", VK_OEM_MINUS, "-"}, {"-", VK_OEM_MINUS, "-"},
        {"equals", VK_OEM_PLUS, "="}, {"equal", VK_OEM_PLUS, "="}, {"=", VK_OEM_PLUS, "="},
        {"lbracket", VK_OEM_4, "["}, {"[", VK_OEM_4, "["},
        {"rbracket", VK_OEM_6, "]"}, {"]", VK_OEM_6, "]"},
        {"backslash", VK_OEM_5, "\\"}, {"\\", VK_OEM_5, "\\"},
        {"semicolon", VK_OEM_1, "Semicolon"}, {";", VK_OEM_1, "Semicolon"},
        {"apostrophe", VK_OEM_7, "'"}, {"quote", VK_OEM_7, "'"}, {"'", VK_OEM_7, "'"},
        {"comma", VK_OEM_COMMA, ","}, {",", VK_OEM_COMMA, ","},
        {"period", VK_OEM_PERIOD, "."}, {".", VK_OEM_PERIOD, "."},
        {"slash", VK_OEM_2, "/"}, {"/", VK_OEM_2, "/"},
        {"grave", VK_OEM_3, "~"}, {"tilde", VK_OEM_3, "~"}, {"`", VK_OEM_3, "~"}, {"~", VK_OEM_3, "~"},
    };
    for (const auto& a : kAliases) {
        if (tokLower == a.alias) {
            outVk = a.vk;
            outName = a.canon;
            return true;
        }
    }

    if (tokLower.size() > 2 && tokLower[0] == '0' && tokLower[1] == 'x') {
        char* endPtr = nullptr;
        unsigned long val = std::strtoul(tokLower.c_str(), &endPtr, 16);
        if (endPtr && *endPtr == '\0' && val >= 1 && val <= 0xFE) {
            outVk = static_cast<UINT>(val);
            char hexBuf[16]{};
            std::snprintf(hexBuf, sizeof(hexBuf), "0x%02lX", val);
            outName = hexBuf;
            return true;
        }
    }
    return false;
}

static HotkeyBinding parseHotkeyString(const std::string& raw, const HotkeyBinding& fallback, const char* keyNameForLog) {
    std::string trimmed = trimStr(raw);
    std::string low = toLowerAscii(trimmed);
    if (low.empty() || low == "none" || low == "off" || low == "disabled" || low == "0") {
        return HotkeyBinding{false, false, false, false, false, 0, "None"};
    }

    HotkeyBinding out{};
    std::string keyName;
    size_t pos = 0;
    while (pos <= trimmed.size()) {
        size_t plus = trimmed.find('+', pos);
        std::string part = (plus == std::string::npos) ? trimmed.substr(pos) : trimmed.substr(pos, plus - pos);
        part = toLowerAscii(trimStr(part));
        if (!part.empty()) {
            if (part == "ctrl" || part == "control") out.ctrl = true;
            else if (part == "alt" || part == "menu") out.alt = true;
            else if (part == "shift") out.shift = true;
            else if (part == "win" || part == "super" || part == "meta") out.win = true;
            else {
                UINT vk = 0;
                std::string canon;
                if (parseKeyToken(part, vk, canon)) {
                    out.vk = vk;
                    keyName = canon;
                } else {
                    logMsg("WARN: Unknown hotkey token '%s' in %s='%s'; keeping default %s",
                           part.c_str(), keyNameForLog, trimmed.c_str(), fallback.display.c_str());
                    return fallback;
                }
            }
        }
        if (plus == std::string::npos) break;
        pos = plus + 1;
    }

    if (out.vk == 0) {
        logMsg("WARN: Missing main key in %s='%s'; keeping default %s",
               keyNameForLog, trimmed.c_str(), fallback.display.c_str());
        return fallback;
    }

    out.enabled = true;
    out.display.clear();
    if (out.ctrl)  out.display += "Ctrl+";
    if (out.alt)   out.display += "Alt+";
    if (out.shift) out.display += "Shift+";
    if (out.win)   out.display += "Win+";
    out.display += keyName;
    return out;
}

static bool isHotkeyDown(const HotkeyBinding& hk) {
    if (!hk.enabled || hk.vk == 0) return false;
    const bool ctrl  = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
    const bool alt   = (GetAsyncKeyState(VK_MENU)    & 0x8000) != 0;
    const bool shift = (GetAsyncKeyState(VK_SHIFT)   & 0x8000) != 0;
    const bool win   = ((GetAsyncKeyState(VK_LWIN) | GetAsyncKeyState(VK_RWIN)) & 0x8000) != 0;
    if (ctrl != hk.ctrl || alt != hk.alt || shift != hk.shift || win != hk.win) return false;
    return (GetAsyncKeyState(static_cast<int>(hk.vk)) & 0x8000) != 0;
}

static void writeDefaultIniIfMissing(const std::string& iniPath) {
    if (GetFileAttributesA(iniPath.c_str()) != INVALID_FILE_ATTRIBUTES) return;
    std::ofstream out(iniPath, std::ios::out | std::ios::trunc);
    if (!out) return;
    out << "; DVFull - Windows 11 Dolby Vision (LLDV) Lock & GPU Tone-Mapper Config\n"
        << "; Configurable hotkeys syntax: [Ctrl+][Alt+][Shift+][Win+]<Key> or None to disable.\n"
        << "; Examples: Ctrl+Alt+[, Ctrl+Alt+Insert, Ctrl+Shift+M, Alt+Home, Num1, 0x78, None\n\n"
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
        << "spoof_hdr10plus_ext = 0x59\n\n"
        << "; In-game hotkeys (defaults work on 60%/65%/75%/TKL/full keyboards)\n"
        << "hotkey_cycle_mode = Ctrl+Alt+[\n"
        << "hotkey_toggle_hud = Ctrl+Alt+]\n"
        << "hotkey_reload_ini = Ctrl+Alt+\\\n";
}

// Live captured Windows 11 Dolby Vision system metadata template + auto display peak
static std::mutex g_dvTplMutex;
static uint16_t g_dvMastering[12] = {
    35366, 14710, 8456, 39806, 6650, 2118, 15854, 16432,
    1000, 0, 1022, 938
};
static float g_autoTargetPeakNits = 499.0f;

static void loadConfig() {
    std::string iniPath = getDllDirA() + "\\dv_hook.ini";
    writeDefaultIniIfMissing(iniPath);

    HookConfig cfg{};
    cfg.targetPeakNits = g_autoTargetPeakNits;
    std::ifstream in(iniPath);
    if (in) {
        std::string line;
        while (std::getline(in, line)) {
            std::string t = trimStr(line);
            if (t.empty() || t[0] == ';' || t[0] == '#' || t[0] == '[') continue;
            // Strip inline comments only when preceded by whitespace (preserves e.g. Ctrl+Alt+;)
            for (size_t i = 1; i < t.size(); ++i) {
                if ((t[i] == ';' || t[i] == '#') && (t[i - 1] == ' ' || t[i - 1] == '\t')) {
                    t = trimStr(t.substr(0, i));
                    break;
                }
            }
            size_t eq = t.find('=');
            if (eq == std::string::npos) continue;
            std::string k = trimStr(t.substr(0, eq));
            std::string v = trimStr(t.substr(eq + 1));
            if (k == "mode") cfg.mode = std::clamp(std::atoi(v.c_str()), 0, 2);
            else if (k == "target_peak_nits") {
                float parsed = static_cast<float>(std::atof(v.c_str()));
                if (v == "auto" || v == "AUTO" || parsed <= 0.0f) {
                    cfg.targetPeakNits = g_autoTargetPeakNits;
                } else {
                    cfg.targetPeakNits = std::clamp(parsed, 100.0f, 4000.0f);
                }
            }
            else if (k == "fallback_source_peak_nits") cfg.fallbackSourcePeak = std::clamp(static_cast<float>(std::atof(v.c_str())), 200.0f, 10000.0f);
            else if (k == "l1_adapt_up") cfg.l1AdaptUp = std::clamp(static_cast<float>(std::atof(v.c_str())), 0.01f, 1.0f);
            else if (k == "l1_adapt_down") cfg.l1AdaptDown = std::clamp(static_cast<float>(std::atof(v.c_str())), 0.005f, 1.0f);
            else if (k == "l1_max_nits") cfg.l1MaxNits = std::clamp(static_cast<float>(std::atof(v.c_str())), 500.0f, 10000.0f);
            else if (k == "preserve_hue") cfg.preserveHue = (std::atoi(v.c_str()) != 0) ? 1 : 0;
            else if (k == "hotkey_beep") cfg.hotkeyBeep = (std::atoi(v.c_str()) != 0) ? 1 : 0;
            else if (k == "osd_toast_sec") cfg.osdToastSec = std::clamp(static_cast<float>(std::atof(v.c_str())), 0.0f, 15.0f);
            else if (k == "osd_startup_toast") cfg.osdStartupToast = (std::atoi(v.c_str()) != 0) ? 1 : 0;
            else if (k == "spoof_hdr10plus_gaming") cfg.spoofHdr10PlusGaming = (std::atoi(v.c_str()) != 0) ? 1 : 0;
            else if (k == "spoof_hdr10plus_ext") cfg.spoofHdr10PlusExt = static_cast<int>(std::strtol(v.c_str(), nullptr, 0));
            else if (k == "hotkey_cycle_mode") cfg.hkCycleMode = parseHotkeyString(v, cfg.hkCycleMode, "hotkey_cycle_mode");
            else if (k == "hotkey_toggle_hud") cfg.hkToggleHud = parseHotkeyString(v, cfg.hkToggleHud, "hotkey_toggle_hud");
            else if (k == "hotkey_reload_ini") cfg.hkReloadIni = parseHotkeyString(v, cfg.hkReloadIni, "hotkey_reload_ini");
        }
    }

    // Respect tray's desiredMode if tray already set one before game start
    if (DvSharedState* s = g_shm.ptr()) {
        LONG dm = s->desiredMode;
        if (dm >= 0 && dm <= 2) {
            cfg.mode = static_cast<int>(dm);
        }
        g_lastHandledCmdSeq = s->commandSeq;
        g_lastHandledToggleOsdSeq = s->toggleOsdSeq;
        g_lastHandledReloadSeq = s->reloadConfigSeq;
    }

    {
        std::lock_guard<std::mutex> lk(g_cfgMutex);
        g_cfg = cfg;
    }
    logMsg("Config loaded (%s): mode=%d (%s), targetPeak=%.1f (auto=%.1f), fallbackPeak=%.1f, osdToast=%.1fs, spoofH10PG=%d, spoofExt=0x%X, hotkeys=[mode=%s, hud=%s, reload=%s]",
           iniPath.c_str(), cfg.mode, modeLabel(cfg.mode), cfg.targetPeakNits, g_autoTargetPeakNits,
           cfg.fallbackSourcePeak, cfg.osdToastSec, cfg.spoofHdr10PlusGaming, cfg.spoofHdr10PlusExt,
           cfg.hkCycleMode.display.c_str(), cfg.hkToggleHud.display.c_str(), cfg.hkReloadIni.display.c_str());
}

static HookConfig getConfigSnapshot() {
    std::lock_guard<std::mutex> lk(g_cfgMutex);
    return g_cfg;
}

// ============================================================================
// Windows 11 Dolby Vision System Metadata Template (dynamic + fallback)
// ============================================================================

static DXGI_HDR_METADATA_HDR10 makeDvSystemTemplate() {
    uint16_t cur[12]{};
    {
        std::lock_guard<std::mutex> lk(g_dvTplMutex);
        std::memcpy(cur, g_dvMastering, sizeof(cur));
    }
    DXGI_HDR_METADATA_HDR10 m{};
    m.RedPrimary[0] = cur[0];
    m.RedPrimary[1] = cur[1];
    m.GreenPrimary[0] = cur[2];
    m.GreenPrimary[1] = cur[3];
    m.BluePrimary[0] = cur[4];
    m.BluePrimary[1] = cur[5];
    m.WhitePoint[0] = cur[6];
    m.WhitePoint[1] = cur[7];
    m.MaxMasteringLuminance = static_cast<UINT>(cur[8]);
    m.MinMasteringLuminance = static_cast<UINT>(cur[9]);
    m.MaxContentLightLevel = cur[10];
    m.MaxFrameAverageLightLevel = cur[11];
    return m;
}

static float normalizeMaxMasteringNits(UINT raw) {
    if (raw == 0) return 0.0f;
    if (raw > 65535u) return static_cast<float>(raw) / 10000.0f;
    return static_cast<float>(raw);
}

// ============================================================================
// OSD String Packing (ASCII -> compact 0..46 glyph index for HLSL 5x7 font)
//   0=' '  1..10='0'..'9'  11..36='A'..'Z'
//   37=':' 38='/' 39='.' 40='-' 41='(' 42=')' 43='|' 44='[' 45=']' 46='>'
// ============================================================================

static uint8_t encodeOsdChar(char c) {
    if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
    if (c >= '0' && c <= '9') return static_cast<uint8_t>(1 + (c - '0'));
    if (c >= 'A' && c <= 'Z') return static_cast<uint8_t>(11 + (c - 'A'));
    switch (c) {
        case ':': return 37;
        case '/': return 38;
        case '.': return 39;
        case '-': return 40;
        case '(': return 41;
        case ')': return 42;
        case '|': return 43;
        case '[': return 44;
        case ']': return 45;
        case '>': return 46;
        default: return 0;
    }
}

static uint32_t packOsdLine(const char* str, uint32_t outWords[12]) {
    std::memset(outWords, 0, sizeof(uint32_t) * 12);
    uint32_t len = 0;
    for (; str[len] != '\0' && len < 48; ++len) {
        uint8_t g = encodeOsdChar(str[len]);
        outWords[len / 4] |= static_cast<uint32_t>(g) << ((len % 4) * 8);
    }
    return len;
}

// ============================================================================
// Shared 256-byte Constant Buffer (exact D3D12 CBV alignment, shared with D3D11)
// ============================================================================

struct ToneMapConstants {
    float targetPeakNits;
    float sourcePeakNits;
    float l1MaxNits;
    float adaptUp;

    float adaptDown;
    uint32_t mode;          // 0 = Passthrough+OSD, 1 = StaticMeta, 2 = DynamicL1
    uint32_t isScRGB;       // 0 = PQ BT.2020, 1 = scRGB linear 709
    uint32_t preserveHue;

    uint32_t width;
    uint32_t height;
    uint32_t gridW;
    uint32_t gridH;

    float osdAlpha;         // 0.0 = off, >0 = render compact top-left HUD pill
    uint32_t osdScale;      // pixel scale (2 at 1080p, 3 at 4K)
    uint32_t osdLine1Len;
    uint32_t osdLine2Len;

    float osdAccentR;
    float osdAccentG;
    float osdAccentB;
    uint32_t osdL1Col;      // 0 = no live L1 digits, >0 = 1-based char index on line2 for 4 live digits

    uint32_t osdLine1[12];  // 48 packed glyph indices
    uint32_t osdLine2[12];  // 48 packed glyph indices
    uint32_t pad[20];       // pad to exact 256 bytes
};
static_assert(sizeof(ToneMapConstants) == 256, "ToneMapConstants must be 256 bytes");

// ============================================================================
// Shared HLSL Shaders (SM 5.0, identical for D3D11 and D3D12)
// Includes: CS_L1Analyze, CS_L1Smooth, VS_Main, PS_ToneMap + Crisp 5x7 OSD
// ============================================================================

static const char* kToneMapHlsl = R"HLSL(
cbuffer ToneMapParams : register(b0)
{
    float targetPeakNits;
    float sourcePeakNits;
    float l1MaxNits;
    float adaptUp;

    float adaptDown;
    uint  mode;
    uint  isScRGB;
    uint  preserveHue;

    uint  width;
    uint  height;
    uint  gridW;
    uint  gridH;

    float osdAlpha;
    uint  osdScale;
    uint  osdLine1Len;
    uint  osdLine2Len;

    float osdAccentR;
    float osdAccentG;
    float osdAccentB;
    uint  osdL1Col;

    uint4 osdLine1[3];
    uint4 osdLine2[3];
};

static const float PQ_M1 = 2610.0f / 16384.0f;
static const float PQ_M2 = 2523.0f / 32.0f;
static const float PQ_C1 = 3424.0f / 4096.0f;
static const float PQ_C2 = 2413.0f / 128.0f;
static const float PQ_C3 = 2392.0f / 128.0f;

float NitsToPQ1(float nits)
{
    float L = saturate(nits / 10000.0f);
    float Lm1 = pow(max(L, 0.0f), PQ_M1);
    return pow((PQ_C1 + PQ_C2 * Lm1) / (1.0f + PQ_C3 * Lm1), PQ_M2);
}

float3 NitsToPQ3(float3 nits)
{
    float3 L = saturate(nits / 10000.0f);
    float3 Lm1 = pow(max(L, 0.0f), PQ_M1);
    return pow((PQ_C1 + PQ_C2 * Lm1) / (1.0f + PQ_C3 * Lm1), PQ_M2);
}

float PQToNits1(float pq)
{
    float p = pow(saturate(pq), 1.0f / PQ_M2);
    float num = max(p - PQ_C1, 0.0f);
    float den = max(PQ_C2 - PQ_C3 * p, 1e-6f);
    return pow(num / den, 1.0f / PQ_M1) * 10000.0f;
}

float3 PQToNits3(float3 pq)
{
    float3 p = pow(saturate(pq), 1.0f / PQ_M2);
    float3 num = max(p - PQ_C1, 0.0f);
    float3 den = max(PQ_C2 - PQ_C3 * p, 1e-6f);
    return pow(num / den, 1.0f / PQ_M1) * 10000.0f;
}

float3 Linear709To2020(float3 c)
{
    const float3x3 m = float3x3(
        0.6274040f, 0.3292820f, 0.0433136f,
        0.0690970f, 0.9195400f, 0.0113612f,
        0.0163916f, 0.0880132f, 0.8955950f
    );
    return mul(m, c);
}

float3 Linear2020To709(float3 c)
{
    const float3x3 m = float3x3(
         1.6604910f, -0.5876411f, -0.0728499f,
        -0.1245505f,  1.1328999f, -0.0083494f,
        -0.0181508f, -0.1005789f,  1.1187297f
    );
    return mul(m, c);
}

// ============================================================================
// Pass 1a & 1b: Dynamic L1 GPU Peak Analysis + Smooth Adaptation
// ============================================================================
Texture2D<float4> g_srcTex : register(t0);
RWByteAddressBuffer g_l1Uav : register(u0);

groupshared uint gs_maxPQ[256];

[numthreads(16, 16, 1)]
void CS_L1Analyze(uint3 dtid : SV_DispatchThreadID, uint gidx : SV_GroupIndex)
{
    uint val = 0;
    if (dtid.x < gridW && dtid.y < gridH)
    {
        uint px = min((dtid.x * width) / max(gridW, 1u) + (width / max(gridW * 2u, 1u)), width - 1u);
        uint py = min((dtid.y * height) / max(gridH, 1u) + (height / max(gridH * 2u, 1u)), height - 1u);
        float3 rgb = g_srcTex.Load(int3(px, py, 0)).rgb;

        float pqPeak = 0.0f;
        if (isScRGB != 0u)
        {
            float3 n2020 = max(Linear709To2020(rgb * 80.0f), 0.0f);
            pqPeak = NitsToPQ1(max(n2020.r, max(n2020.g, n2020.b)));
        }
        else
        {
            pqPeak = saturate(max(rgb.r, max(rgb.g, rgb.b)));
        }
        val = (uint)(pqPeak * 65535.0f + 0.5f);
    }

    gs_maxPQ[gidx] = val;
    GroupMemoryBarrierWithGroupSync();

    [unroll]
    for (uint stride = 128; stride > 0; stride >>= 1)
    {
        if (gidx < stride)
            gs_maxPQ[gidx] = max(gs_maxPQ[gidx], gs_maxPQ[gidx + stride]);
        GroupMemoryBarrierWithGroupSync();
    }

    if (gidx == 0)
    {
        uint dummy;
        g_l1Uav.InterlockedMax(0, gs_maxPQ[0], dummy);
    }
}

[numthreads(1, 1, 1)]
void CS_L1Smooth()
{
    uint rawU32 = g_l1Uav.Load(0);
    float rawPQ = saturate((float)rawU32 / 65535.0f);
    float measuredNits = clamp(PQToNits1(rawPQ), targetPeakNits, l1MaxNits);

    uint inited = g_l1Uav.Load(12);
    float smoothed = measuredNits;
    if (inited != 0u)
    {
        float prev = asfloat(g_l1Uav.Load(8));
        if (prev < targetPeakNits || prev > l1MaxNits || isnan(prev))
            prev = measuredNits;
        float alpha = (measuredNits > prev) ? adaptUp : adaptDown;
        smoothed = lerp(prev, measuredNits, alpha);
    }
    else
    {
        g_l1Uav.Store(12, 1u);
    }

    g_l1Uav.Store(8, asuint(smoothed));
    g_l1Uav.Store(0, 0u);
}

// ============================================================================
// Compact 5x7 Bitmap Font (47 glyphs: space, 0-9, A-Z, : / . - ( ) | [ ] >)
// Each glyph packed in uint2: .x = rows 0..3 (5 bits/row), .y = rows 4..6
// Bit 4 is leftmost pixel (x=0), Bit 0 is rightmost pixel (x=4).
// ============================================================================
#define R4(a,b,c,d) ((uint)(a) | ((uint)(b)<<5) | ((uint)(c)<<10) | ((uint)(d)<<15))
#define R3(e,f,g)   ((uint)(e) | ((uint)(f)<<5) | ((uint)(g)<<10))

static const uint2 kFont[47] = {
    uint2(R4( 0, 0, 0, 0), R3( 0, 0, 0)), //  0: ' '
    uint2(R4(14,17,19,21), R3(25,17,14)), //  1: '0'
    uint2(R4( 4,12, 4, 4), R3( 4, 4,14)), //  2: '1'
    uint2(R4(14,17, 1, 2), R3( 4, 8,31)), //  3: '2'
    uint2(R4(30, 1, 1,14), R3( 1, 1,30)), //  4: '3'
    uint2(R4( 2, 6,10,18), R3(31, 2, 2)), //  5: '4'
    uint2(R4(31,16,30, 1), R3( 1,17,14)), //  6: '5'
    uint2(R4( 6, 8,16,30), R3(17,17,14)), //  7: '6'
    uint2(R4(31, 1, 2, 4), R3( 8, 8, 8)), //  8: '7'
    uint2(R4(14,17,17,14), R3(17,17,14)), //  9: '8'
    uint2(R4(14,17,17,15), R3( 1, 2,12)), // 10: '9'
    uint2(R4(14,17,17,31), R3(17,17,17)), // 11: 'A'
    uint2(R4(30,17,17,30), R3(17,17,30)), // 12: 'B'
    uint2(R4(14,17,16,16), R3(16,17,14)), // 13: 'C'
    uint2(R4(28,18,17,17), R3(17,18,28)), // 14: 'D'
    uint2(R4(31,16,16,30), R3(16,16,31)), // 15: 'E'
    uint2(R4(31,16,16,30), R3(16,16,16)), // 16: 'F'
    uint2(R4(14,17,16,23), R3(17,17,15)), // 17: 'G'
    uint2(R4(17,17,17,31), R3(17,17,17)), // 18: 'H'
    uint2(R4(14, 4, 4, 4), R3( 4, 4,14)), // 19: 'I'
    uint2(R4( 7, 2, 2, 2), R3(18,18,12)), // 20: 'J'
    uint2(R4(17,18,20,24), R3(20,18,17)), // 21: 'K'
    uint2(R4(16,16,16,16), R3(16,16,31)), // 22: 'L'
    uint2(R4(17,27,21,21), R3(17,17,17)), // 23: 'M'
    uint2(R4(17,25,21,19), R3(17,17,17)), // 24: 'N'
    uint2(R4(14,17,17,17), R3(17,17,14)), // 25: 'O'
    uint2(R4(30,17,17,30), R3(16,16,16)), // 26: 'P'
    uint2(R4(14,17,17,17), R3(21,18,13)), // 27: 'Q'
    uint2(R4(30,17,17,30), R3(20,18,17)), // 28: 'R'
    uint2(R4(15,16,16,14), R3( 1, 1,30)), // 29: 'S'
    uint2(R4(31, 4, 4, 4), R3( 4, 4, 4)), // 30: 'T'
    uint2(R4(17,17,17,17), R3(17,17,14)), // 31: 'U'
    uint2(R4(17,17,17,17), R3(17,10, 4)), // 32: 'V'
    uint2(R4(17,17,17,21), R3(21,27,17)), // 33: 'W'
    uint2(R4(17,17,10, 4), R3(10,17,17)), // 34: 'X'
    uint2(R4(17,17,10, 4), R3( 4, 4, 4)), // 35: 'Y'
    uint2(R4(31, 1, 2, 4), R3( 8,16,31)), // 36: 'Z'
    uint2(R4( 0, 4, 4, 0), R3( 4, 4, 0)), // 37: ':'
    uint2(R4( 1, 2, 2, 4), R3( 8, 8,16)), // 38: '/'
    uint2(R4( 0, 0, 0, 0), R3( 0,12,12)), // 39: '.'
    uint2(R4( 0, 0, 0,31), R3( 0, 0, 0)), // 40: '-'
    uint2(R4( 2, 4, 8, 8), R3( 8, 4, 2)), // 41: '('
    uint2(R4( 8, 4, 2, 2), R3( 2, 4, 8)), // 42: ')'
    uint2(R4( 4, 4, 4, 4), R3( 4, 4, 4)), // 43: '|'
    uint2(R4(14, 8, 8, 8), R3( 8, 8,14)), // 44: '['
    uint2(R4(14, 2, 2, 2), R3( 2, 2,14)), // 45: ']'
    uint2(R4(16, 8, 4, 2), R3( 4, 8,16))  // 46: '>'
};

uint fetchPackedChar(uint4 arr[3], uint idx)
{
    uint wordIdx = idx >> 2;
    uint byteIdx = idx & 3u;
    uint4 vec = arr[wordIdx >> 2];
    uint w = 0;
    uint comp = wordIdx & 3u;
    if (comp == 0u) w = vec.x;
    else if (comp == 1u) w = vec.y;
    else if (comp == 2u) w = vec.z;
    else w = vec.w;
    return (w >> (byteIdx * 8u)) & 0xFFu;
}

float sampleGlyph(uint ch, uint gx, uint gy)
{
    if (ch >= 47u || gx >= 5u || gy >= 7u) return 0.0f;
    uint2 g = kFont[ch];
    uint rowBits = (gy < 4u) ? ((g.x >> (gy * 5u)) & 31u) : ((g.y >> ((gy - 4u) * 5u)) & 31u);
    return ((rowBits >> (4u - gx)) & 1u) ? 1.0f : 0.0f;
}

// ============================================================================
// Pass 2: Fullscreen Tone-Mapper + Optional Micro-OSD Overlay
// ============================================================================
ByteAddressBuffer g_l1Srv : register(t1);

struct VSOut
{
    float4 pos : SV_Position;
};

VSOut VS_Main(uint vid : SV_VertexID)
{
    VSOut o;
    float2 p = float2((vid << 1) & 2, vid & 2);
    o.pos = float4(p * float2(2.0f, -2.0f) + float2(-1.0f, 1.0f), 0.0f, 1.0f);
    return o;
}

float BT2390_EETF(float eNorm, float maxLum)
{
    float ks = 1.5f * maxLum - 0.5f;
    if (eNorm <= ks)
        return eNorm;
    float denom = max(1.0f - ks, 1e-5f);
    float t = saturate((eNorm - ks) / denom);
    float t2 = t * t;
    float t3 = t2 * t;
    return (2.0f * t3 - 3.0f * t2 + 1.0f) * ks
         + (t3 - 2.0f * t2 + t) * denom
         + (-2.0f * t3 + 3.0f * t2) * maxLum;
}

float4 PS_ToneMap(VSOut i) : SV_Target
{
    int2 coord = int2(i.pos.xy);
    float4 raw = g_srcTex.Load(int3(coord, 0));

    float liveL1Nits = asfloat(g_l1Srv.Load(8));
    bool validL1 = (liveL1Nits >= targetPeakNits && liveL1Nits <= l1MaxNits && !isnan(liveL1Nits));

    float3 out2020;
    bool didToneMap = false;

    if (mode != 0u)
    {
        float srcPeak = sourcePeakNits;
        if (mode == 2u && validL1)
            srcPeak = liveL1Nits;

        if (srcPeak > targetPeakNits + 1.0f)
        {
            float3 c2020 = (isScRGB != 0u) ? Linear709To2020(raw.rgb * 80.0f) : PQToNits3(raw.rgb);
            float3 pos2020 = max(c2020, 0.0f);
            float origMax = max(pos2020.r, max(pos2020.g, pos2020.b));
            if (origMax > 1e-5f)
            {
                float eSrcPeak = max(NitsToPQ1(srcPeak), 1e-5f);
                float eTgtPeak = NitsToPQ1(targetPeakNits);
                float maxLum = saturate(eTgtPeak / eSrcPeak);

                float eOrig = NitsToPQ1(origMax);
                float eNorm = saturate(eOrig / eSrcPeak);
                float eMapped = BT2390_EETF(eNorm, maxLum) * eSrcPeak;
                float mappedMax = PQToNits1(eMapped);

                out2020 = c2020 * (mappedMax / origMax);

                if (preserveHue != 0u && eNorm > (1.5f * maxLum - 0.5f))
                {
                    float ks = 1.5f * maxLum - 0.5f;
                    float t = saturate((eNorm - ks) / max(1.0f - ks, 1e-5f));
                    float lum = dot(max(out2020, 0.0f), float3(0.2627f, 0.6780f, 0.0593f));
                    out2020 = lerp(out2020, float3(lum, lum, lum), t * t * 0.18f);
                }
                didToneMap = true;
            }
        }
    }

    // Fast path: no tone-map and no OSD active -> exact bit-identical passthrough
    if (!didToneMap && osdAlpha <= 0.001f)
        return raw;

    // Optional compact Micro-OSD in top-left corner (zero separate window / zero DWM impact)
    if (osdAlpha > 0.001f)
    {
        uint sc = max(osdScale, 1u);
        uint maxChars = max(osdLine1Len, osdLine2Len);
        uint padX = 6u * sc;
        uint padY = 5u * sc;
        uint accentW = 3u * sc;
        uint boxX = 12u * sc;
        uint boxY = 12u * sc;
        uint boxW = accentW + padX * 2u + maxChars * 6u * sc;
        uint boxH = padY * 2u + (7u + 4u + 7u) * sc;

        if (coord.x >= (int)boxX && coord.x < (int)(boxX + boxW) &&
            coord.y >= (int)boxY && coord.y < (int)(boxY + boxH))
        {
            if (!didToneMap)
            {
                out2020 = (isScRGB != 0u) ? Linear709To2020(raw.rgb * 80.0f) : PQToNits3(raw.rgb);
                didToneMap = true;
            }

            uint lx = (uint)(coord.x - (int)boxX);
            uint ly = (uint)(coord.y - (int)boxY);

            // Dark translucent panel (~4 nits)
            float3 panel2020 = float3(4.0f, 4.0f, 6.0f);
            float panelAlpha = 0.84f * osdAlpha;
            float3 accent2020 = Linear709To2020(float3(osdAccentR, osdAccentG, osdAccentB)) * 220.0f;

            // Left colored accent bar + subtle 1px border
            if (lx < accentW)
            {
                out2020 = lerp(out2020, accent2020, 0.95f * osdAlpha);
            }
            else if (lx < accentW + sc / 2u || lx + 1u >= boxW || ly < 1u || ly + 1u >= boxH)
            {
                out2020 = lerp(out2020, accent2020 * 0.35f, 0.75f * osdAlpha);
            }
            else
            {
                out2020 = lerp(out2020, panel2020, panelAlpha);

                // Text area
                uint tx = lx - (accentW + padX);
                uint ty = ly - padY;
                if (lx >= accentW + padX && ly >= padY)
                {
                    uint charCol = tx / (6u * sc);
                    uint gx = (tx % (6u * sc)) / sc;

                    // Line 1 (rows 0..6)
                    if (ty < 7u * sc && charCol < osdLine1Len)
                    {
                        uint gy = ty / sc;
                        uint ch = fetchPackedChar(osdLine1, charCol);
                        if (sampleGlyph(ch, gx, gy) > 0.5f)
                        {
                            float3 txt2020 = float3(220.0f, 220.0f, 220.0f);
                            out2020 = lerp(out2020, txt2020, osdAlpha);
                        }
                    }
                    // Line 2 (rows 11..17)
                    else if (ty >= 11u * sc && ty < 18u * sc && charCol < osdLine2Len)
                    {
                        uint gy = (ty - 11u * sc) / sc;
                        uint ch = fetchPackedChar(osdLine2, charCol);

                        // Live GPU-side 4-digit L1 readout (zero CPU readback!)
                        if (osdL1Col > 0u)
                        {
                            uint startCol = osdL1Col - 1u;
                            if (charCol >= startCol && charCol < startCol + 4u)
                            {
                                uint n = (uint)clamp(round(validL1 ? liveL1Nits : targetPeakNits), 0.0f, 9999.0f);
                                uint dIdx = charCol - startCol;
                                uint digit = 0u;
                                if (dIdx == 0u) digit = (n / 1000u) % 10u;
                                else if (dIdx == 1u) digit = (n / 100u) % 10u;
                                else if (dIdx == 2u) digit = (n / 10u) % 10u;
                                else digit = n % 10u;
                                // Suppress leading zero on thousands if < 1000
                                if (dIdx == 0u && n < 1000u) ch = 0u;
                                else ch = 1u + digit;
                            }
                        }

                        if (sampleGlyph(ch, gx, gy) > 0.5f)
                        {
                            float3 sub2020 = Linear709To2020(float3(0.70f, 0.90f, 1.0f)) * 165.0f;
                            out2020 = lerp(out2020, sub2020, osdAlpha);
                        }
                    }
                }
            }
        }
    }

    if (!didToneMap)
        return raw;

    if (isScRGB != 0u)
        return float4(Linear2020To709(out2020) / 80.0f, raw.a);
    else
        return float4(NitsToPQ3(max(out2020, 0.0f)), raw.a);
}
)HLSL";

// ============================================================================
// Compiled Shader Cache
// ============================================================================

struct CompiledShaders {
    ComPtr<ID3DBlob> vs;
    ComPtr<ID3DBlob> ps;
    ComPtr<ID3DBlob> csAnalyze;
    ComPtr<ID3DBlob> csSmooth;
    bool tried = false;
    bool ok = false;
};

static std::mutex g_shaderMutex;
static CompiledShaders g_shaders{};

static bool ensureShadersCompiled() {
    std::lock_guard<std::mutex> lk(g_shaderMutex);
    if (g_shaders.tried) return g_shaders.ok;
    g_shaders.tried = true;

    auto compile = [](const char* entry, const char* target, ComPtr<ID3DBlob>& out) -> bool {
        ComPtr<ID3DBlob> err;
        HRESULT hr = D3DCompile(kToneMapHlsl, std::strlen(kToneMapHlsl), "dv_tonemap.hlsl",
                                nullptr, nullptr, entry, target, D3DCOMPILE_OPTIMIZATION_LEVEL3,
                                0, &out, &err);
        if (FAILED(hr)) {
            logMsg("[ERROR] D3DCompile(%s, %s) failed 0x%08lX: %s",
                   entry, target, hr,
                   err ? static_cast<const char*>(err->GetBufferPointer()) : "<no msg>");
            return false;
        }
        return true;
    };

    g_shaders.ok = compile("VS_Main", "vs_5_0", g_shaders.vs) &&
                   compile("PS_ToneMap", "ps_5_0", g_shaders.ps) &&
                   compile("CS_L1Analyze", "cs_5_0", g_shaders.csAnalyze) &&
                   compile("CS_L1Smooth", "cs_5_0", g_shaders.csSmooth);
    if (g_shaders.ok) {
        logMsg("Compiled Tone-Mapper + OSD HLSL shaders OK.");
    }
    return g_shaders.ok;
}

// ============================================================================
// D3D12 Tone-Mapper (with 256-byte ring upload CBV, zero CPU stalls)
// ============================================================================

struct Dx12ToneMapper {
    static constexpr uint32_t kRingSize = 3;

    ID3D12Device* device = nullptr;
    ID3D12CommandQueue* queue = nullptr;
    bool failed = false;
    bool initialized = false;

    uint32_t width = 0;
    uint32_t height = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;

    ComPtr<ID3D12RootSignature> rootSig;
    ComPtr<ID3D12PipelineState> psoPS;
    ComPtr<ID3D12PipelineState> psoCSAnalyze;
    ComPtr<ID3D12PipelineState> psoCSSmooth;

    ComPtr<ID3D12CommandAllocator> allocs[kRingSize];
    ComPtr<ID3D12GraphicsCommandList> cmdList;
    ComPtr<ID3D12Fence> fence;
    HANDLE fenceEvent = nullptr;
    uint64_t fenceVals[kRingSize]{};
    uint64_t nextFence = 1;
    uint32_t ringIdx = 0;

    ComPtr<ID3D12DescriptorHeap> srvUavHeap;
    ComPtr<ID3D12DescriptorHeap> rtvHeap;
    UINT srvUavStride = 0;

    ComPtr<ID3D12Resource> cbUpload;
    uint8_t* cbMapped = nullptr;

    ComPtr<ID3D12Resource> copyTex;
    bool copyTexInSrvState = false;

    ComPtr<ID3D12Resource> l1Buf;
    bool l1InUavState = true;

    ~Dx12ToneMapper() {
        const bool exiting = g_processExiting.load(std::memory_order_acquire);
        const bool idle = exiting ? false : waitIdle();
        if (idle) {
            if (cbUpload && cbMapped) {
                cbUpload->Unmap(0, nullptr);
                cbMapped = nullptr;
            }
            if (fenceEvent) {
                CloseHandle(fenceEvent);
                fenceEvent = nullptr;
            }
        } else {
            // Either the process is terminating (DLL_PROCESS_DETACH under loader lock, where calling
            // D3D12/COM Release on a torn-down device is unsafe) or the GPU fence timed out:
            // detach GPU-owned COM references safely instead of risking a use-after-free or loader-lock deadlock.
            if (!exiting) {
                logMsg("WARN: Dx12ToneMapper teardown skipped resource release after fence timeout");
            }
            cbMapped = nullptr;
            cmdList.Detach();
            for (uint32_t i = 0; i < kRingSize; ++i) allocs[i].Detach();
            cbUpload.Detach();
            copyTex.Detach();
            l1Buf.Detach();
            psoPS.Detach();
            psoCSAnalyze.Detach();
            psoCSSmooth.Detach();
            rootSig.Detach();
            srvUavHeap.Detach();
            rtvHeap.Detach();
            fence.Detach();
            fenceEvent = nullptr;
        }
    }

    bool waitForFenceValue(uint64_t targetVal, DWORD timeoutMs) {
        if (targetVal == 0) return true;
        if (!fence || !fenceEvent) return false;
        uint64_t completed = fence->GetCompletedValue();
        if (completed == UINT64_MAX) return false;
        if (completed >= targetVal) return true;
        if (FAILED(fence->SetEventOnCompletion(targetVal, fenceEvent))) return false;
        DWORD wr = WaitForSingleObject(fenceEvent, timeoutMs);
        if (wr != WAIT_OBJECT_0) return false;
        completed = fence->GetCompletedValue();
        return (completed != UINT64_MAX && completed >= targetVal);
    }

    bool waitIdle() {
        if (!queue || !fence || !fenceEvent) return true;
        if (device && device->GetDeviceRemovedReason() != S_OK) {
            return true;
        }
        const uint64_t target = nextFence++;
        HRESULT hr = queue->Signal(fence.Get(), target);
        if (FAILED(hr)) {
            logMsg("WARN: Dx12ToneMapper::waitIdle Signal failed (hr=0x%08X)", static_cast<unsigned>(hr));
            return (device && device->GetDeviceRemovedReason() != S_OK);
        }
        if (waitForFenceValue(target, 5000)) return true;
        if (device && device->GetDeviceRemovedReason() != S_OK) return true;
        logMsg("WARN: Dx12ToneMapper::waitIdle timed out waiting for fence %llu (completed=%llu)",
               static_cast<unsigned long long>(target),
               static_cast<unsigned long long>(fence->GetCompletedValue()));
        return false;
    }

    bool releaseSizeDependent() {
        if (!waitIdle()) {
            return false;
        }
        copyTex.Reset();
        copyTexInSrvState = false;
        psoPS.Reset();
        width = 0;
        height = 0;
        format = DXGI_FORMAT_UNKNOWN;
        return true;
    }

    bool initCore(ID3D12Device* dev, ID3D12CommandQueue* q) {
        if (initialized) return true;
        if (failed) return false;
        if (!ensureShadersCompiled()) { failed = true; return false; }

        device = dev;
        queue = q;

        // Root signature:
        // [0] Root CBV b0 (ToneMapConstants, 256 bytes)
        // [1] DescriptorTable SRV t0 (srcTex)
        // [2] DescriptorTable SRV t1 (l1Buf raw)
        // [3] DescriptorTable UAV u0 (l1Buf raw)
        D3D12_DESCRIPTOR_RANGE rSrc{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0};
        D3D12_DESCRIPTOR_RANGE rL1S{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 1, 0, 0};
        D3D12_DESCRIPTOR_RANGE rL1U{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 0};

        D3D12_ROOT_PARAMETER params[4]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        params[0].Descriptor = {0, 0};
        params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1].DescriptorTable = {1, &rSrc};
        params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

        params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[2].DescriptorTable = {1, &rL1S};
        params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

        params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[3].DescriptorTable = {1, &rL1U};
        params[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

        D3D12_ROOT_SIGNATURE_DESC rsDesc{};
        rsDesc.NumParameters = 4;
        rsDesc.pParameters = params;
        rsDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;

        ComPtr<ID3DBlob> rsBlob, errBlob;
        if (FAILED(D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, &errBlob))) {
            failed = true;
            return false;
        }
        if (FAILED(device->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(),
                                               IID_PPV_ARGS(&rootSig)))) {
            failed = true;
            return false;
        }

        D3D12_COMPUTE_PIPELINE_STATE_DESC cdesc{};
        cdesc.pRootSignature = rootSig.Get();
        cdesc.CS = {g_shaders.csAnalyze->GetBufferPointer(), g_shaders.csAnalyze->GetBufferSize()};
        if (FAILED(device->CreateComputePipelineState(&cdesc, IID_PPV_ARGS(&psoCSAnalyze)))) {
            failed = true;
            return false;
        }
        cdesc.CS = {g_shaders.csSmooth->GetBufferPointer(), g_shaders.csSmooth->GetBufferSize()};
        if (FAILED(device->CreateComputePipelineState(&cdesc, IID_PPV_ARGS(&psoCSSmooth)))) {
            failed = true;
            return false;
        }

        for (uint32_t i = 0; i < kRingSize; ++i) {
            if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocs[i])))) {
                failed = true;
                return false;
            }
        }
        if (FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocs[0].Get(), nullptr,
                                             IID_PPV_ARGS(&cmdList)))) {
            failed = true;
            return false;
        }
        cmdList->Close();

        if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) {
            failed = true;
            return false;
        }
        fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!fenceEvent) {
            failed = true;
            return false;
        }

        D3D12_DESCRIPTOR_HEAP_DESC shd{};
        shd.NumDescriptors = 3;
        shd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        shd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        if (FAILED(device->CreateDescriptorHeap(&shd, IID_PPV_ARGS(&srvUavHeap)))) {
            failed = true;
            return false;
        }
        srvUavStride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

        D3D12_DESCRIPTOR_HEAP_DESC rhd{};
        rhd.NumDescriptors = 1;
        rhd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        if (FAILED(device->CreateDescriptorHeap(&rhd, IID_PPV_ARGS(&rtvHeap)))) {
            failed = true;
            return false;
        }

        // Persistently mapped ring upload CBV (3 * 256 = 768 bytes)
        D3D12_HEAP_PROPERTIES upHp{};
        upHp.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC cbd{};
        cbd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        cbd.Width = kRingSize * sizeof(ToneMapConstants);
        cbd.Height = 1;
        cbd.DepthOrArraySize = 1;
        cbd.MipLevels = 1;
        cbd.SampleDesc.Count = 1;
        cbd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(device->CreateCommittedResource(&upHp, D3D12_HEAP_FLAG_NONE, &cbd,
                                                   D3D12_RESOURCE_STATE_GENERIC_READ,
                                                   nullptr, IID_PPV_ARGS(&cbUpload)))) {
            failed = true;
            return false;
        }
        D3D12_RANGE readRange{0, 0};
        if (FAILED(cbUpload->Map(0, &readRange, reinterpret_cast<void**>(&cbMapped)))) {
            failed = true;
            return false;
        }

        // Persistent 16-byte GPU L1 buffer
        D3D12_HEAP_PROPERTIES defHp{};
        defHp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC lbd{};
        lbd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        lbd.Width = 16;
        lbd.Height = 1;
        lbd.DepthOrArraySize = 1;
        lbd.MipLevels = 1;
        lbd.SampleDesc.Count = 1;
        lbd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        lbd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        if (FAILED(device->CreateCommittedResource(&defHp, D3D12_HEAP_FLAG_NONE, &lbd,
                                                   D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                                   nullptr, IID_PPV_ARGS(&l1Buf)))) {
            failed = true;
            return false;
        }
        l1InUavState = true;

        D3D12_CPU_DESCRIPTOR_HANDLE h1 = srvUavHeap->GetCPUDescriptorHandleForHeapStart();
        h1.ptr += srvUavStride;
        D3D12_SHADER_RESOURCE_VIEW_DESC l1Srv{};
        l1Srv.Format = DXGI_FORMAT_R32_TYPELESS;
        l1Srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        l1Srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        l1Srv.Buffer.NumElements = 4;
        l1Srv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
        device->CreateShaderResourceView(l1Buf.Get(), &l1Srv, h1);

        D3D12_CPU_DESCRIPTOR_HANDLE h2 = srvUavHeap->GetCPUDescriptorHandleForHeapStart();
        h2.ptr += static_cast<SIZE_T>(2) * srvUavStride;
        D3D12_UNORDERED_ACCESS_VIEW_DESC l1Uav{};
        l1Uav.Format = DXGI_FORMAT_R32_TYPELESS;
        l1Uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        l1Uav.Buffer.NumElements = 4;
        l1Uav.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
        device->CreateUnorderedAccessView(l1Buf.Get(), nullptr, &l1Uav, h2);

        initialized = true;
        logMsg("Dx12ToneMapper initialized on device=%p queue=%p", device, queue);
        return true;
    }

    bool ensureSizeAndFormat(uint32_t w, uint32_t h, DXGI_FORMAT fmt) {
        if (copyTex && psoPS && width == w && height == h && format == fmt) return true;
        if (!releaseSizeDependent()) return false;

        D3D12_GRAPHICS_PIPELINE_STATE_DESC gdesc{};
        gdesc.pRootSignature = rootSig.Get();
        gdesc.VS = {g_shaders.vs->GetBufferPointer(), g_shaders.vs->GetBufferSize()};
        gdesc.PS = {g_shaders.ps->GetBufferPointer(), g_shaders.ps->GetBufferSize()};
        gdesc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        gdesc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        gdesc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        gdesc.SampleMask = UINT_MAX;
        gdesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        gdesc.NumRenderTargets = 1;
        gdesc.RTVFormats[0] = fmt;
        gdesc.SampleDesc.Count = 1;
        if (FAILED(device->CreateGraphicsPipelineState(&gdesc, IID_PPV_ARGS(&psoPS)))) return false;

        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC td{};
        td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        td.Width = w;
        td.Height = h;
        td.DepthOrArraySize = 1;
        td.MipLevels = 1;
        td.Format = fmt;
        td.SampleDesc.Count = 1;
        td.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td,
                                                   D3D12_RESOURCE_STATE_COPY_DEST,
                                                   nullptr, IID_PPV_ARGS(&copyTex)))) {
            return false;
        }
        copyTexInSrvState = false;

        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.Format = fmt;
        srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv.Texture2D.MipLevels = 1;
        device->CreateShaderResourceView(copyTex.Get(), &srv,
                                         srvUavHeap->GetCPUDescriptorHandleForHeapStart());

        width = w;
        height = h;
        format = fmt;
        logMsg("Dx12ToneMapper ready for %ux%u fmt=%d", w, h, static_cast<int>(fmt));
        return true;
    }

    void execute(IDXGISwapChain4* sc4, const ToneMapConstants& params) {
        if (!initialized || !queue || !cbMapped) return;

        UINT bbIdx = sc4->GetCurrentBackBufferIndex();
        ComPtr<ID3D12Resource> bb;
        if (FAILED(sc4->GetBuffer(bbIdx, IID_PPV_ARGS(&bb))) || !bb) return;

        D3D12_RESOURCE_DESC bbd = bb->GetDesc();
        if (bbd.SampleDesc.Count > 1) return;
        if (!ensureSizeAndFormat(static_cast<uint32_t>(bbd.Width), bbd.Height, bbd.Format)) return;

        if (!waitForFenceValue(fenceVals[ringIdx], 2000)) {
            static std::atomic<uint32_t> s_waitWarn{0};
            if (s_waitWarn.fetch_add(1, std::memory_order_relaxed) < 8) {
                logMsg("WARN: Dx12ToneMapper skipping frame (slot %u fence %llu incomplete, completed=%llu)",
                       ringIdx,
                       static_cast<unsigned long long>(fenceVals[ringIdx]),
                       fence ? static_cast<unsigned long long>(fence->GetCompletedValue()) : 0ull);
            }
            return;
        }

        // Write CB for this ring slot
        std::memcpy(cbMapped + ringIdx * sizeof(ToneMapConstants), &params, sizeof(ToneMapConstants));
        const D3D12_GPU_VIRTUAL_ADDRESS cbGpuAddr =
            cbUpload->GetGPUVirtualAddress() + static_cast<UINT64>(ringIdx) * sizeof(ToneMapConstants);

        if (FAILED(allocs[ringIdx]->Reset())) return;
        if (FAILED(cmdList->Reset(allocs[ringIdx].Get(), nullptr))) return;

        D3D12_RESOURCE_BARRIER bPre[2]{};
        UINT bPreCount = 0;
        bPre[bPreCount].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        bPre[bPreCount].Transition = {bb.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                      D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_SOURCE};
        ++bPreCount;
        if (copyTexInSrvState) {
            bPre[bPreCount].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            bPre[bPreCount].Transition = {copyTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                          D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                                          D3D12_RESOURCE_STATE_COPY_DEST};
            ++bPreCount;
        }
        cmdList->ResourceBarrier(bPreCount, bPre);

        cmdList->CopyResource(copyTex.Get(), bb.Get());

        D3D12_RESOURCE_BARRIER bMid[2]{};
        bMid[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        bMid[0].Transition = {copyTex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                              D3D12_RESOURCE_STATE_COPY_DEST,
                              D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
        bMid[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        bMid[1].Transition = {bb.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                              D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET};
        cmdList->ResourceBarrier(2, bMid);
        copyTexInSrvState = true;

        ID3D12DescriptorHeap* heaps[] = {srvUavHeap.Get()};
        cmdList->SetDescriptorHeaps(1, heaps);

        D3D12_GPU_DESCRIPTOR_HANDLE gpuBase = srvUavHeap->GetGPUDescriptorHandleForHeapStart();
        D3D12_GPU_DESCRIPTOR_HANDLE gpuSrc = gpuBase;
        D3D12_GPU_DESCRIPTOR_HANDLE gpuL1Srv{gpuBase.ptr + srvUavStride};
        D3D12_GPU_DESCRIPTOR_HANDLE gpuL1Uav{gpuBase.ptr + static_cast<UINT64>(2) * srvUavStride};

        if (params.mode == 2u) {
            if (!l1InUavState) {
                D3D12_RESOURCE_BARRIER toUav{};
                toUav.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                toUav.Transition = {l1Buf.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                    D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
                cmdList->ResourceBarrier(1, &toUav);
                l1InUavState = true;
            }

            cmdList->SetComputeRootSignature(rootSig.Get());
            cmdList->SetComputeRootConstantBufferView(0, cbGpuAddr);
            cmdList->SetComputeRootDescriptorTable(1, gpuSrc);
            cmdList->SetComputeRootDescriptorTable(3, gpuL1Uav);

            cmdList->SetPipelineState(psoCSAnalyze.Get());
            cmdList->Dispatch((params.gridW + 15u) / 16u, (params.gridH + 15u) / 16u, 1u);

            D3D12_RESOURCE_BARRIER uavBar{};
            uavBar.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            uavBar.UAV.pResource = l1Buf.Get();
            cmdList->ResourceBarrier(1, &uavBar);

            cmdList->SetPipelineState(psoCSSmooth.Get());
            cmdList->Dispatch(1u, 1u, 1u);

            D3D12_RESOURCE_BARRIER toSrv{};
            toSrv.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            toSrv.Transition = {l1Buf.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
            cmdList->ResourceBarrier(1, &toSrv);
            l1InUavState = false;
        } else if (l1InUavState) {
            D3D12_RESOURCE_BARRIER toSrv{};
            toSrv.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            toSrv.Transition = {l1Buf.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
            cmdList->ResourceBarrier(1, &toSrv);
            l1InUavState = false;
        }

        D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtvHeap->GetCPUDescriptorHandleForHeapStart();
        device->CreateRenderTargetView(bb.Get(), nullptr, rtv);

        cmdList->SetGraphicsRootSignature(rootSig.Get());
        cmdList->SetPipelineState(psoPS.Get());
        cmdList->SetGraphicsRootConstantBufferView(0, cbGpuAddr);
        cmdList->SetGraphicsRootDescriptorTable(1, gpuSrc);
        cmdList->SetGraphicsRootDescriptorTable(2, gpuL1Srv);

        D3D12_VIEWPORT vp{0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height), 0.0f, 1.0f};
        D3D12_RECT scissor{0, 0, static_cast<LONG>(width), static_cast<LONG>(height)};
        cmdList->RSSetViewports(1, &vp);
        cmdList->RSSetScissorRects(1, &scissor);
        cmdList->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
        cmdList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        cmdList->DrawInstanced(3, 1, 0, 0);

        D3D12_RESOURCE_BARRIER toPresent{};
        toPresent.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        toPresent.Transition = {bb.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT};
        cmdList->ResourceBarrier(1, &toPresent);

        if (FAILED(cmdList->Close())) return;
        ID3D12CommandList* lists[] = {cmdList.Get()};
        queue->ExecuteCommandLists(1, lists);

        const uint64_t sigVal = nextFence;
        HRESULT sigHr = queue->Signal(fence.Get(), sigVal);
        if (SUCCEEDED(sigHr)) {
            fenceVals[ringIdx] = sigVal;
            ++nextFence;
            ringIdx = (ringIdx + 1u) % kRingSize;
        } else {
            logMsg("WARN: Dx12ToneMapper queue->Signal failed (hr=0x%08X); disabling DX12 pass",
                   static_cast<unsigned>(sigHr));
            failed = true;
            initialized = false;
        }
    }
};

// ============================================================================
// D3D11 Tone-Mapper
// ============================================================================

struct Dx11ToneMapper {
    ID3D11Device* device = nullptr;
    ComPtr<ID3D11DeviceContext> ctx;
    bool failed = false;
    bool initialized = false;

    uint32_t width = 0;
    uint32_t height = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;

    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    ComPtr<ID3D11ComputeShader> csAnalyze;
    ComPtr<ID3D11ComputeShader> csSmooth;
    ComPtr<ID3D11Buffer> cb;
    ComPtr<ID3D11Buffer> l1Buf;
    ComPtr<ID3D11ShaderResourceView> l1Srv;
    ComPtr<ID3D11UnorderedAccessView> l1Uav;
    ComPtr<ID3D11RasterizerState> rs;
    ComPtr<ID3D11DepthStencilState> dss;
    ComPtr<ID3D11BlendState> bs;

    ComPtr<ID3D11Texture2D> copyTex;
    ComPtr<ID3D11ShaderResourceView> copySrv;

    bool releaseSizeDependent() {
        copySrv.Reset();
        copyTex.Reset();
        width = 0;
        height = 0;
        format = DXGI_FORMAT_UNKNOWN;
        return true;
    }

    bool initCore(ID3D11Device* dev) {
        if (initialized) return true;
        if (failed) return false;
        if (!ensureShadersCompiled()) { failed = true; return false; }

        device = dev;
        device->GetImmediateContext(&ctx);
        if (!ctx) { failed = true; return false; }

        if (FAILED(device->CreateVertexShader(g_shaders.vs->GetBufferPointer(), g_shaders.vs->GetBufferSize(), nullptr, &vs)) ||
            FAILED(device->CreatePixelShader(g_shaders.ps->GetBufferPointer(), g_shaders.ps->GetBufferSize(), nullptr, &ps)) ||
            FAILED(device->CreateComputeShader(g_shaders.csAnalyze->GetBufferPointer(), g_shaders.csAnalyze->GetBufferSize(), nullptr, &csAnalyze)) ||
            FAILED(device->CreateComputeShader(g_shaders.csSmooth->GetBufferPointer(), g_shaders.csSmooth->GetBufferSize(), nullptr, &csSmooth))) {
            failed = true;
            return false;
        }

        D3D11_BUFFER_DESC cbd{};
        cbd.ByteWidth = sizeof(ToneMapConstants);
        cbd.Usage = D3D11_USAGE_DYNAMIC;
        cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (FAILED(device->CreateBuffer(&cbd, nullptr, &cb))) { failed = true; return false; }

        D3D11_BUFFER_DESC lbd{};
        lbd.ByteWidth = 16;
        lbd.Usage = D3D11_USAGE_DEFAULT;
        lbd.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
        lbd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
        uint32_t zeros[4]{0, 0, 0, 0};
        D3D11_SUBRESOURCE_DATA initData{zeros, 0, 0};
        if (FAILED(device->CreateBuffer(&lbd, &initData, &l1Buf))) { failed = true; return false; }

        D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = DXGI_FORMAT_R32_TYPELESS;
        sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX;
        sd.BufferEx.NumElements = 4;
        sd.BufferEx.Flags = D3D11_BUFFEREX_SRV_FLAG_RAW;
        if (FAILED(device->CreateShaderResourceView(l1Buf.Get(), &sd, &l1Srv))) { failed = true; return false; }

        D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
        ud.Format = DXGI_FORMAT_R32_TYPELESS;
        ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
        ud.Buffer.NumElements = 4;
        ud.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
        if (FAILED(device->CreateUnorderedAccessView(l1Buf.Get(), &ud, &l1Uav))) { failed = true; return false; }

        D3D11_RASTERIZER_DESC rsd{};
        rsd.FillMode = D3D11_FILL_SOLID;
        rsd.CullMode = D3D11_CULL_NONE;
        device->CreateRasterizerState(&rsd, &rs);

        D3D11_DEPTH_STENCIL_DESC dsd{};
        dsd.DepthEnable = FALSE;
        device->CreateDepthStencilState(&dsd, &dss);

        D3D11_BLEND_DESC bsd{};
        bsd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        device->CreateBlendState(&bsd, &bs);

        initialized = true;
        logMsg("Dx11ToneMapper initialized on device=%p", device);
        return true;
    }

    bool ensureSizeAndFormat(uint32_t w, uint32_t h, DXGI_FORMAT fmt) {
        if (copyTex && copySrv && width == w && height == h && format == fmt) return true;
        if (!releaseSizeDependent()) return false;

        D3D11_TEXTURE2D_DESC td{};
        td.Width = w;
        td.Height = h;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = fmt;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(device->CreateTexture2D(&td, nullptr, &copyTex))) return false;
        if (FAILED(device->CreateShaderResourceView(copyTex.Get(), nullptr, &copySrv))) return false;

        width = w;
        height = h;
        format = fmt;
        logMsg("Dx11ToneMapper ready for %ux%u fmt=%d", w, h, static_cast<int>(fmt));
        return true;
    }

    void execute(IDXGISwapChain4* sc4, const ToneMapConstants& params) {
        if (!initialized || !ctx) return;

        ComPtr<ID3D11Texture2D> bb;
        if (FAILED(sc4->GetBuffer(0, IID_PPV_ARGS(&bb))) || !bb) return;
        D3D11_TEXTURE2D_DESC bbd{};
        bb->GetDesc(&bbd);
        if (bbd.SampleDesc.Count > 1) return;
        if (!ensureSizeAndFormat(bbd.Width, bbd.Height, bbd.Format)) return;

        ComPtr<ID3D11RenderTargetView> bbRtv;
        if (FAILED(device->CreateRenderTargetView(bb.Get(), nullptr, &bbRtv))) return;

        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(ctx->Map(cb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) return;
        std::memcpy(mapped.pData, &params, sizeof(params));
        ctx->Unmap(cb.Get(), 0);

        ID3D11RenderTargetView* oldRtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
        ComPtr<ID3D11DepthStencilView> oldDsv;
        ctx->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, oldRtvs, &oldDsv);
        ComPtr<ID3D11BlendState> oldBs;
        float oldBlendFactor[4]{};
        UINT oldSampleMask = 0;
        ctx->OMGetBlendState(&oldBs, oldBlendFactor, &oldSampleMask);
        ComPtr<ID3D11DepthStencilState> oldDss;
        UINT oldStencilRef = 0;
        ctx->OMGetDepthStencilState(&oldDss, &oldStencilRef);
        ComPtr<ID3D11RasterizerState> oldRs;
        ctx->RSGetState(&oldRs);
        D3D11_VIEWPORT oldVps[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
        UINT oldVpCount = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
        ctx->RSGetViewports(&oldVpCount, oldVps);
        D3D11_PRIMITIVE_TOPOLOGY oldTopo = D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
        ctx->IAGetPrimitiveTopology(&oldTopo);
        ComPtr<ID3D11InputLayout> oldIL;
        ctx->IAGetInputLayout(&oldIL);
        ComPtr<ID3D11VertexShader> oldVs;
        ComPtr<ID3D11PixelShader> oldPs;
        ComPtr<ID3D11ComputeShader> oldCs;
        ID3D11ClassInstance* oldVsCI[256]{};
        ID3D11ClassInstance* oldPsCI[256]{};
        ID3D11ClassInstance* oldCsCI[256]{};
        UINT oldVsCICount = 256, oldPsCICount = 256, oldCsCICount = 256;
        ctx->VSGetShader(&oldVs, oldVsCI, &oldVsCICount);
        ctx->PSGetShader(&oldPs, oldPsCI, &oldPsCICount);
        ctx->CSGetShader(&oldCs, oldCsCI, &oldCsCICount);
        ComPtr<ID3D11Buffer> oldPsCb, oldCsCb;
        ctx->PSGetConstantBuffers(0, 1, &oldPsCb);
        ctx->CSGetConstantBuffers(0, 1, &oldCsCb);
        ID3D11ShaderResourceView* oldPsSrvs[2]{};
        ID3D11ShaderResourceView* oldCsSrvs[1]{};
        ctx->PSGetShaderResources(0, 2, oldPsSrvs);
        ctx->CSGetShaderResources(0, 1, oldCsSrvs);
        ID3D11UnorderedAccessView* oldCsUavs[1]{};
        ctx->CSGetUnorderedAccessViews(0, 1, oldCsUavs);

        ID3D11RenderTargetView* nullRtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
        ctx->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, nullRtvs, nullptr);
        ctx->CopyResource(copyTex.Get(), bb.Get());

        if (params.mode == 2u) {
            ID3D11ShaderResourceView* nullSrvs[2]{nullptr, nullptr};
            ctx->PSSetShaderResources(0, 2, nullSrvs);

            ID3D11Buffer* cbs[] = {cb.Get()};
            ID3D11ShaderResourceView* csSrvs[] = {copySrv.Get()};
            ID3D11UnorderedAccessView* csUavs[] = {l1Uav.Get()};
            ctx->CSSetConstantBuffers(0, 1, cbs);
            ctx->CSSetShaderResources(0, 1, csSrvs);
            ctx->CSSetUnorderedAccessViews(0, 1, csUavs, nullptr);

            ctx->CSSetShader(csAnalyze.Get(), nullptr, 0);
            ctx->Dispatch((params.gridW + 15u) / 16u, (params.gridH + 15u) / 16u, 1u);

            ctx->CSSetShader(csSmooth.Get(), nullptr, 0);
            ctx->Dispatch(1u, 1u, 1u);

            ID3D11UnorderedAccessView* nullUav = nullptr;
            ctx->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);
        }

        ID3D11RenderTargetView* rtvs[] = {bbRtv.Get()};
        ctx->OMSetRenderTargets(1, rtvs, nullptr);
        float bf[4]{0, 0, 0, 0};
        ctx->OMSetBlendState(bs.Get(), bf, 0xFFFFFFFFu);
        ctx->OMSetDepthStencilState(dss.Get(), 0);
        ctx->RSSetState(rs.Get());
        D3D11_VIEWPORT vp{0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height), 0.0f, 1.0f};
        ctx->RSSetViewports(1, &vp);
        ctx->IASetInputLayout(nullptr);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx->VSSetShader(vs.Get(), nullptr, 0);
        ctx->PSSetShader(ps.Get(), nullptr, 0);
        ID3D11Buffer* cbs[] = {cb.Get()};
        ctx->PSSetConstantBuffers(0, 1, cbs);
        ID3D11ShaderResourceView* psSrvs[] = {copySrv.Get(), l1Srv.Get()};
        ctx->PSSetShaderResources(0, 2, psSrvs);
        ctx->Draw(3, 0);

        ID3D11ShaderResourceView* nullSrvs[2]{nullptr, nullptr};
        ctx->PSSetShaderResources(0, 2, nullSrvs);
        ctx->CSSetShaderResources(0, 1, nullSrvs);
        ctx->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, oldRtvs, oldDsv.Get());
        ctx->OMSetBlendState(oldBs.Get(), oldBlendFactor, oldSampleMask);
        ctx->OMSetDepthStencilState(oldDss.Get(), oldStencilRef);
        ctx->RSSetState(oldRs.Get());
        ctx->RSSetViewports(oldVpCount, oldVps);
        ctx->IASetPrimitiveTopology(oldTopo);
        ctx->IASetInputLayout(oldIL.Get());
        ctx->VSSetShader(oldVs.Get(), oldVsCI, oldVsCICount);
        ctx->PSSetShader(oldPs.Get(), oldPsCI, oldPsCICount);
        ctx->CSSetShader(oldCs.Get(), oldCsCI, oldCsCICount);
        ID3D11Buffer* rPsCb[] = {oldPsCb.Get()};
        ID3D11Buffer* rCsCb[] = {oldCsCb.Get()};
        ctx->PSSetConstantBuffers(0, 1, rPsCb);
        ctx->CSSetConstantBuffers(0, 1, rCsCb);
        ctx->PSSetShaderResources(0, 2, oldPsSrvs);
        ctx->CSSetShaderResources(0, 1, oldCsSrvs);
        ctx->CSSetUnorderedAccessViews(0, 1, oldCsUavs, nullptr);

        for (auto*& p : oldRtvs)   { if (p) { p->Release(); p = nullptr; } }
        for (auto*& p : oldPsSrvs) { if (p) { p->Release(); p = nullptr; } }
        for (auto*& p : oldCsSrvs) { if (p) { p->Release(); p = nullptr; } }
        for (auto*& p : oldCsUavs) { if (p) { p->Release(); p = nullptr; } }
        for (UINT i = 0; i < oldVsCICount; ++i) { if (oldVsCI[i]) oldVsCI[i]->Release(); }
        for (UINT i = 0; i < oldPsCICount; ++i) { if (oldPsCI[i]) oldPsCI[i]->Release(); }
        for (UINT i = 0; i < oldCsCICount; ++i) { if (oldCsCI[i]) oldCsCI[i]->Release(); }
    }
};

// ============================================================================
// Late-Attach Direct Queue Capture (ID3D12CommandQueue::ExecuteCommandLists)
// ============================================================================

constexpr size_t kQueueSlotExecuteCommandLists = 10;
using PFN_ExecuteCommandLists = void(STDMETHODCALLTYPE*)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);
static PFN_ExecuteCommandLists g_origExecuteCommandLists = nullptr;
static std::atomic<ID3D12CommandQueue*> g_lastDirectQueue{nullptr};
static std::atomic<ID3D12Device*> g_lastDirectQueueDev{nullptr};
static thread_local bool tls_inInternal = false;

static void STDMETHODCALLTYPE Hook_ExecuteCommandLists(
    ID3D12CommandQueue* This, UINT NumCommandLists, ID3D12CommandList* const* ppCommandLists)
{
    if (!tls_inInternal && This && g_lastDirectQueue.load(std::memory_order_relaxed) != This) {
        D3D12_COMMAND_QUEUE_DESC qd = This->GetDesc();
        if (qd.Type == D3D12_COMMAND_LIST_TYPE_DIRECT) {
            ComPtr<ID3D12Device> dev;
            if (SUCCEEDED(This->GetDevice(IID_PPV_ARGS(&dev))) && dev) {
                g_lastDirectQueueDev.store(dev.Get(), std::memory_order_relaxed);
                g_lastDirectQueue.store(This, std::memory_order_release);
            }
        }
    }
    if (g_origExecuteCommandLists) {
        g_origExecuteCommandLists(This, NumCommandLists, ppCommandLists);
    }
}

// ============================================================================
// Per-SwapChain State
// ============================================================================

struct GameSwapChainState {
    DXGI_COLOR_SPACE_TYPE colorSpace = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    uint32_t width = 0;
    uint32_t height = 0;

    bool hasGameMetadata = false;
    DXGI_HDR_METADATA_HDR10 gameMetadata{};
    bool templateApplied = false;
    bool shownStartupToast = false;
    uint64_t presentCount = 0;
    uint64_t lastShmPublishMs = 0;

    ID3D12CommandQueue* dx12Queue = nullptr;
    std::unique_ptr<Dx12ToneMapper> dx12TM;
    std::unique_ptr<Dx11ToneMapper> dx11TM;
};

static std::mutex g_stateMutex;
static std::unordered_map<IDXGISwapChain4*, std::unique_ptr<GameSwapChainState>> g_swapStates;

static GameSwapChainState& getOrCreateStateLocked(IDXGISwapChain4* sc4) {
    auto& ptr = g_swapStates[sc4];
    if (!ptr) ptr = std::make_unique<GameSwapChainState>();
    return *ptr;
}

static bool isHdrColorSpace(DXGI_COLOR_SPACE_TYPE cs) {
    return cs == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 ||
           cs == DXGI_COLOR_SPACE_RGB_STUDIO_G2084_NONE_P2020 ||
           cs == DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709;
}

static bool isSupportedHdrFormat(DXGI_FORMAT fmt) {
    return fmt == DXGI_FORMAT_R10G10B10A2_UNORM || fmt == DXGI_FORMAT_R16G16B16A16_FLOAT;
}

// ============================================================================
// Hotkeys & Shared-Memory IPC Sync (from dv_tray.exe <-> dv_hook.dll)
// ============================================================================

static void pollHotkeysAndTrayCommands(IDXGISwapChain4* activeSc4) {
    // 1. Check commands from dv_tray.exe via shared memory
    if (DvSharedState* s = g_shm.ptr()) {
        LONG seq = s->commandSeq;
        if (seq != g_lastHandledCmdSeq) {
            g_lastHandledCmdSeq = seq;
            LONG dm = s->desiredMode;
            if (dm >= 0 && dm <= 2) {
                {
                    std::lock_guard<std::mutex> lk(g_cfgMutex);
                    g_cfg.mode = static_cast<int>(dm);
                }
                logMsg("[TRAY CMD] Switched Tone-Mapper mode -> %ld (%s)", dm, modeLabel(static_cast<int>(dm)));
                triggerOsdToast();
            }
        }
        LONG osdSeq = s->toggleOsdSeq;
        if (osdSeq != g_lastHandledToggleOsdSeq) {
            g_lastHandledToggleOsdSeq = osdSeq;
            bool next = !g_osdPersistent.load(std::memory_order_relaxed);
            g_osdPersistent.store(next, std::memory_order_relaxed);
            if (!next) triggerOsdToast(1.5f);
            logMsg("[TRAY CMD] Persistent in-game HUD -> %s", next ? "ON" : "OFF");
        }
        LONG reloadSeq = s->reloadConfigSeq;
        if (reloadSeq != g_lastHandledReloadSeq) {
            g_lastHandledReloadSeq = reloadSeq;
            loadConfig();
            triggerOsdToast();
            logMsg("[TRAY CMD] Reloaded dv_hook.ini");
        }
    }

    // 2. Check configurable hotkeys (edge-triggered, exact modifier match)
    static bool prevCycle = false, prevHud = false, prevReload = false;
    HotkeyBinding hkCycle, hkHud, hkReload;
    {
        std::lock_guard<std::mutex> lk(g_cfgMutex);
        hkCycle  = g_cfg.hkCycleMode;
        hkHud    = g_cfg.hkToggleHud;
        hkReload = g_cfg.hkReloadIni;
    }

    const bool curCycle  = isHotkeyDown(hkCycle);
    const bool curHud    = isHotkeyDown(hkHud);
    const bool curReload = isHotkeyDown(hkReload);

    if (curCycle && !prevCycle) {
        int newMode = 0;
        int beep = 0;
        {
            std::lock_guard<std::mutex> lk(g_cfgMutex);
            g_cfg.mode = (g_cfg.mode + 1) % 3;
            newMode = g_cfg.mode;
            beep = g_cfg.hotkeyBeep;
        }
        if (DvSharedState* s = g_shm.ptr()) {
            s->desiredMode = newMode;
        }
        triggerOsdToast();
        logMsg("[HOTKEY %s] Mode -> %d (%s)", hkCycle.display.c_str(), newMode, modeLabel(newMode));
        if (beep) Beep(static_cast<DWORD>(440 + newMode * 220), 60);
    }

    if (curReload && !prevReload) {
        loadConfig();
        triggerOsdToast();
        logMsg("[HOTKEY %s] Reloaded dv_hook.ini", hkReload.display.c_str());
        if (getConfigSnapshot().hotkeyBeep) Beep(1046, 50);
    }

    if (curHud && !prevHud) {
        bool next = !g_osdPersistent.load(std::memory_order_relaxed);
        g_osdPersistent.store(next, std::memory_order_relaxed);
        if (!next) triggerOsdToast(1.5f);

        HookConfig cfg = getConfigSnapshot();
        std::lock_guard<std::mutex> lk(g_stateMutex);
        auto it = g_swapStates.find(activeSc4);
        if (it != g_swapStates.end() && it->second) {
            const auto& st = *it->second;
            logMsg("[HOTKEY %s] HUD=%s | sc=%p %ux%u fmt=%d cs=%d mode=%d(%s) target=%.1f maxMaster=%.1f maxCLL=%u maxFALL=%u dx12Q=%p presents=%llu",
                   hkHud.display.c_str(),
                   next ? "ON" : "OFF",
                   activeSc4, st.width, st.height, static_cast<int>(st.format), static_cast<int>(st.colorSpace),
                   cfg.mode, modeLabel(cfg.mode), cfg.targetPeakNits,
                   st.hasGameMetadata ? normalizeMaxMasteringNits(st.gameMetadata.MaxMasteringLuminance) : 0.0f,
                   st.hasGameMetadata ? st.gameMetadata.MaxContentLightLevel : 0u,
                   st.hasGameMetadata ? st.gameMetadata.MaxFrameAverageLightLevel : 0u,
                   st.dx12Queue,
                   static_cast<unsigned long long>(st.presentCount));
        }
        if (cfg.hotkeyBeep) Beep(next ? 880 : 523, 50);
    }

    prevCycle  = curCycle;
    prevHud    = curHud;
    prevReload = curReload;
}

static void publishSharedTelemetryLocked(const GameSwapChainState& st, const HookConfig& cfg, DvBackendType backend, uint64_t nowMs) {
    DvSharedState* s = g_shm.ptr();
    if (!s) return;
    s->magic = kDvSharedMagic;
    s->activePid = GetCurrentProcessId();
    s->lastUpdateTickMs = nowMs;
    s->currentMode = cfg.mode;
    s->backend = backend;
    s->width = st.width;
    s->height = st.height;
    s->format = static_cast<uint32_t>(st.format);
    s->colorSpace = static_cast<uint32_t>(st.colorSpace);
    s->hasGameMetadata = st.hasGameMetadata ? 1u : 0u;
    s->gameMaxMasterNits = st.hasGameMetadata ? normalizeMaxMasteringNits(st.gameMetadata.MaxMasteringLuminance) : 0.0f;
    s->gameMaxCLL = st.hasGameMetadata ? st.gameMetadata.MaxContentLightLevel : 0u;
    s->gameMaxFALL = st.hasGameMetadata ? st.gameMetadata.MaxFrameAverageLightLevel : 0u;
    s->targetPeakNits = cfg.targetPeakNits;
    s->persistentOsd = g_osdPersistent.load(std::memory_order_relaxed) ? 1u : 0u;
    std::strncpy(s->exeName, g_exeBaseName, sizeof(s->exeName) - 1);
    s->exeName[sizeof(s->exeName) - 1] = '\0';
}

// ============================================================================
// Tone-Mapper + Micro-OSD Invocation Before Present
// ============================================================================

static void runToneMapperIfActive(IDXGISwapChain* rawSc) {
    if (!rawSc) return;
    auto* sc4 = reinterpret_cast<IDXGISwapChain4*>(rawSc);
    pollHotkeysAndTrayCommands(sc4);

    HookConfig cfg = getConfigSnapshot();
    const uint64_t nowMs = GetTickCount64();

    std::lock_guard<std::mutex> lk(g_stateMutex);
    GameSwapChainState& st = getOrCreateStateLocked(sc4);
    ++st.presentCount;

    if (st.format == DXGI_FORMAT_UNKNOWN || st.width == 0) {
        DXGI_SWAP_CHAIN_DESC1 d1{};
        if (SUCCEEDED(sc4->GetDesc1(&d1))) {
            st.format = d1.Format;
            st.width = d1.Width;
            st.height = d1.Height;
        }
    }

    // Also infer HDR if late-attached (missed SetColorSpace1) and format is R10G10B10A2 or R16G16B16A16F
    const bool hdrFormat = isSupportedHdrFormat(st.format);
    const bool hdrActive = isHdrColorSpace(st.colorSpace) || (st.hasGameMetadata && hdrFormat);

    // Late-attach fallback for DX12 CommandQueue via ExecuteCommandLists hook
    ComPtr<ID3D12Device> dev12;
    const bool isDx12 = SUCCEEDED(sc4->GetDevice(IID_PPV_ARGS(&dev12))) && dev12;
    if (isDx12 && !st.dx12Queue) {
        ID3D12CommandQueue* q = g_lastDirectQueue.load(std::memory_order_acquire);
        ID3D12Device* qDev = g_lastDirectQueueDev.load(std::memory_order_relaxed);
        if (q && qDev == dev12.Get()) {
            st.dx12Queue = q;
            logMsg("Late-attached DX12 DIRECT CommandQueue %p for SwapChain %p via ExecuteCommandLists!", q, sc4);
        }
    }

    ComPtr<ID3D11Device> dev11;
    const bool isDx11 = !isDx12 && SUCCEEDED(sc4->GetDevice(IID_PPV_ARGS(&dev11))) && dev11;

    DvBackendType backend = DV_BACKEND_NONE;
    if (isDx12) backend = st.dx12Queue ? DV_BACKEND_DX12 : DV_BACKEND_DX12_NO_QUEUE;
    else if (isDx11) backend = DV_BACKEND_DX11;

    // Publish live telemetry to dv_tray.exe ~4x/sec (or on first few frames)
    if (st.presentCount <= 3 || (nowMs - st.lastShmPublishMs) >= 250) {
        st.lastShmPublishMs = nowMs;
        publishSharedTelemetryLocked(st, cfg, backend, nowMs);
    }

    if (!hdrActive || !hdrFormat) return;

    // Trigger brief startup banner once on first HDR frame
    if (!st.shownStartupToast) {
        st.shownStartupToast = true;
        if (cfg.osdStartupToast && cfg.osdToastSec > 0.0f) {
            triggerOsdToast(cfg.osdToastSec + 0.5f);
        }
    }

    // Compute OSD alpha (persistent HUD or smooth 0.5s fade-out of toast)
    float osdAlpha = 0.0f;
    if (g_osdPersistent.load(std::memory_order_relaxed)) {
        osdAlpha = 1.0f;
    } else {
        uint64_t until = g_osdUntilMs.load(std::memory_order_relaxed);
        if (until > nowMs) {
            uint64_t rem = until - nowMs;
            osdAlpha = (rem < 500) ? (static_cast<float>(rem) / 500.0f) : 1.0f;
        }
    }

    // Zero overhead when in Passthrough and OSD is hidden!
    if (cfg.mode == 0 && osdAlpha <= 0.001f) return;

    float srcPeak = cfg.fallbackSourcePeak;
    if (st.hasGameMetadata) {
        float cll = static_cast<float>(st.gameMetadata.MaxContentLightLevel);
        float master = normalizeMaxMasteringNits(st.gameMetadata.MaxMasteringLuminance);
        if (cll > 10.0f && cll <= 10000.0f) srcPeak = cll;
        else if (master > 10.0f && master <= 10000.0f) srcPeak = master;
    }

    // In StaticMeta mode with no clipping needed and no OSD -> 0.00ms skip!
    if (cfg.mode == 1 && srcPeak <= cfg.targetPeakNits + 1.0f && osdAlpha <= 0.001f) {
        return;
    }

    ToneMapConstants params{};
    params.targetPeakNits = cfg.targetPeakNits;
    params.sourcePeakNits = srcPeak;
    params.l1MaxNits = cfg.l1MaxNits;
    params.adaptUp = cfg.l1AdaptUp;
    params.adaptDown = cfg.l1AdaptDown;
    params.mode = static_cast<uint32_t>(cfg.mode);
    params.isScRGB = (st.format == DXGI_FORMAT_R16G16B16A16_FLOAT) ? 1u : 0u;
    params.preserveHue = static_cast<uint32_t>(cfg.preserveHue);
    params.width = st.width;
    params.height = st.height;
    params.gridW = 160u;
    params.gridH = 90u;
    params.osdAlpha = osdAlpha;
    params.osdScale = (st.height >= 1800) ? 3u : 2u;

    if (osdAlpha > 0.001f) {
        const char* apiTag = isDx12 ? "DX12" : "DX11";
        char line1[64]{};
        char line2[64]{};

        if (cfg.mode == 0) {
            params.osdAccentR = 0.30f; params.osdAccentG = 0.90f; params.osdAccentB = 0.55f;
            std::snprintf(line1, sizeof(line1), "DVFULL: PASSTHROUGH (0MS) [%s]", apiTag);
        } else if (cfg.mode == 1) {
            params.osdAccentR = 1.00f; params.osdAccentG = 0.72f; params.osdAccentB = 0.15f;
            std::snprintf(line1, sizeof(line1), "DVFULL: STATIC META > %.0f NIT [%s]", cfg.targetPeakNits, apiTag);
        } else {
            params.osdAccentR = 0.00f; params.osdAccentG = 0.88f; params.osdAccentB = 1.00f;
            std::snprintf(line1, sizeof(line1), "DVFULL: DYNAMIC L1 > %.0f NIT [%s]", cfg.targetPeakNits, apiTag);
        }

        const bool h10pgActive = (g_spoofedOutputMode.load(std::memory_order_relaxed) == 2u);
        if (cfg.mode == 2) {
            if (h10pgActive) {
                std::snprintf(line2, sizeof(line2), "HDR10P GAMING | L1 PEAK: 0000 NIT");
            } else if (st.hasGameMetadata) {
                std::snprintf(line2, sizeof(line2), "GAME %u/%u | L1 PEAK: 0000 NIT",
                              st.gameMetadata.MaxContentLightLevel,
                              st.gameMetadata.MaxFrameAverageLightLevel);
            } else {
                std::snprintf(line2, sizeof(line2), "NO META | L1 PEAK: 0000 NIT");
            }
            const char* p = std::strstr(line2, "0000");
            params.osdL1Col = p ? static_cast<uint32_t>((p - line2) + 1) : 0u;
        } else {
            if (h10pgActive) {
                std::snprintf(line2, sizeof(line2), "HDR10P GAMING -> DV LOCK ACTIVE");
            } else if (st.hasGameMetadata) {
                std::snprintf(line2, sizeof(line2), "GAME CLL:%u FALL:%u | DV LOCK",
                              st.gameMetadata.MaxContentLightLevel,
                              st.gameMetadata.MaxFrameAverageLightLevel);
            } else {
                std::snprintf(line2, sizeof(line2), "DV LOCK ACTIVE | %s",
                              params.isScRGB ? "SCRGB" : "PQ10");
            }
            params.osdL1Col = 0u;
        }

        params.osdLine1Len = packOsdLine(line1, params.osdLine1);
        params.osdLine2Len = packOsdLine(line2, params.osdLine2);
    }

    if (isDx12 && st.dx12Queue) {
        if (!st.dx12TM) st.dx12TM = std::make_unique<Dx12ToneMapper>();
        if (st.dx12TM->initCore(dev12.Get(), st.dx12Queue)) {
            tls_inInternal = true;
            st.dx12TM->execute(sc4, params);
            tls_inInternal = false;
        }
        return;
    }

    if (isDx11) {
        if (!st.dx11TM) st.dx11TM = std::make_unique<Dx11ToneMapper>();
        if (st.dx11TM->initCore(dev11.Get())) {
            st.dx11TM->execute(sc4, params);
        }
    }
}

// ============================================================================
// VTable Hooks: IDXGISwapChain4 + IDXGIFactory2 + ID3D12CommandQueue
// ============================================================================

constexpr size_t kSlotPresent = 8;
constexpr size_t kSlotResizeBuffers = 13;
constexpr size_t kSlotPresent1 = 22;
constexpr size_t kSlotSetColorSpace1 = 38;
constexpr size_t kSlotResizeBuffers1 = 39;
constexpr size_t kSlotSetHDRMetaData = 40;

constexpr size_t kFactorySlotCreateSwapChain = 10;
constexpr size_t kFactorySlotCreateSwapChainForHwnd = 15;
constexpr size_t kFactorySlotCreateSwapChainForCoreWindow = 16;
constexpr size_t kFactorySlotCreateSwapChainForComposition = 24;

using PFN_Present = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
using PFN_ResizeBuffers = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);
using PFN_Present1 = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*);
using PFN_SetColorSpace1 = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain3*, DXGI_COLOR_SPACE_TYPE);
using PFN_ResizeBuffers1 = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain3*, UINT, UINT, UINT, DXGI_FORMAT, UINT, const UINT*, IUnknown* const*);
using PFN_SetHDRMetaData = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain4*, DXGI_HDR_METADATA_TYPE, UINT, void*);

using PFN_CreateSwapChain = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory*, IUnknown*, DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**);
using PFN_CreateSwapChainForHwnd = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory2*, IUnknown*, HWND, const DXGI_SWAP_CHAIN_DESC1*, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGIOutput*, IDXGISwapChain1**);
using PFN_CreateSwapChainForCoreWindow = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory2*, IUnknown*, IUnknown*, const DXGI_SWAP_CHAIN_DESC1*, IDXGIOutput*, IDXGISwapChain1**);
using PFN_CreateSwapChainForComposition = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory2*, IUnknown*, const DXGI_SWAP_CHAIN_DESC1*, IDXGIOutput*, IDXGISwapChain1**);

struct HookedSwapChainVTable {
    void** vtbl = nullptr;
    PFN_Present origPresent = nullptr;
    PFN_ResizeBuffers origResizeBuffers = nullptr;
    PFN_Present1 origPresent1 = nullptr;
    PFN_SetColorSpace1 origSetColorSpace1 = nullptr;
    PFN_ResizeBuffers1 origResizeBuffers1 = nullptr;
    PFN_SetHDRMetaData origSetHDRMetaData = nullptr;

    // Clean original method addresses resolved from the unmodified module on disk (e.g. dxgi.dll).
    // Used to break overlay VTable hook recursion (e.g. Steam gameoverlayrenderer64.dll).
    PFN_Present cleanPresent = nullptr;
    PFN_ResizeBuffers cleanResizeBuffers = nullptr;
    PFN_Present1 cleanPresent1 = nullptr;
    PFN_SetColorSpace1 cleanSetColorSpace1 = nullptr;
    PFN_ResizeBuffers1 cleanResizeBuffers1 = nullptr;
    PFN_SetHDRMetaData cleanSetHDRMetaData = nullptr;
};

struct HookedFactoryVTable {
    void** vtbl = nullptr;
    PFN_CreateSwapChain origCreateSwapChain = nullptr;
    PFN_CreateSwapChainForHwnd origCreateSwapChainForHwnd = nullptr;
    PFN_CreateSwapChainForCoreWindow origCreateSwapChainForCoreWindow = nullptr;
    PFN_CreateSwapChainForComposition origCreateSwapChainForComposition = nullptr;

    PFN_CreateSwapChain cleanCreateSwapChain = nullptr;
    PFN_CreateSwapChainForHwnd cleanCreateSwapChainForHwnd = nullptr;
    PFN_CreateSwapChainForCoreWindow cleanCreateSwapChainForCoreWindow = nullptr;
    PFN_CreateSwapChainForComposition cleanCreateSwapChainForComposition = nullptr;
};

static std::mutex g_hookMutex;
static constexpr size_t kMaxHookedVTables = 16;
static HookedSwapChainVTable g_scVTables[kMaxHookedVTables]{};
static std::atomic<size_t> g_scVTableCount{0};
static HookedFactoryVTable g_facVTables[kMaxHookedVTables]{};
static std::atomic<size_t> g_facVTableCount{0};
static int g_scVTableSuspendDepth = 0;

static HRESULT STDMETHODCALLTYPE Hook_Present(IDXGISwapChain* This, UINT SyncInterval, UINT Flags);
static HRESULT STDMETHODCALLTYPE Hook_ResizeBuffers(IDXGISwapChain* This, UINT BufferCount, UINT Width, UINT Height, DXGI_FORMAT NewFormat, UINT SwapChainFlags);
static HRESULT STDMETHODCALLTYPE Hook_Present1(IDXGISwapChain1* This, UINT SyncInterval, UINT PresentFlags, const DXGI_PRESENT_PARAMETERS* pParams);
static HRESULT STDMETHODCALLTYPE Hook_SetColorSpace1(IDXGISwapChain3* This, DXGI_COLOR_SPACE_TYPE ColorSpace);
static HRESULT STDMETHODCALLTYPE Hook_ResizeBuffers1(IDXGISwapChain3* This, UINT BufferCount, UINT Width, UINT Height, DXGI_FORMAT Format, UINT SwapChainFlags, const UINT* pCreationNodeMask, IUnknown* const* ppPresentQueue);
static HRESULT STDMETHODCALLTYPE Hook_SetHDRMetaData(IDXGISwapChain4* This, DXGI_HDR_METADATA_TYPE Type, UINT Size, void* pMetaData);
static void patchSwapChainVTable(IDXGISwapChain4* sc4, const char* tag);

// Temporarily restore SwapChain VTables to clean dxgi.dll pointers during CreateSwapChain* calls so
// overlays like Steam (gameoverlayrenderer64.dll) that inline-hook whatever address is in the VTable
// during SwapChain creation see dxgi.dll instead of dv_hook.dll and never build a hook cycle.
static void setSwapChainVTablesHookedLocked(bool hook) {
    const size_t n = g_scVTableCount.load(std::memory_order_acquire);
    for (size_t i = 0; i < n; ++i) {
        auto& e = g_scVTables[i];
        if (!e.vtbl) continue;
        DWORD oldProt = 0;
        const size_t span = sizeof(void*) * (kSlotSetHDRMetaData - kSlotPresent + 1);
        if (VirtualProtect(&e.vtbl[kSlotPresent], span, PAGE_EXECUTE_READWRITE, &oldProt)) {
            if (hook) {
                e.vtbl[kSlotPresent]        = reinterpret_cast<void*>(&Hook_Present);
                e.vtbl[kSlotResizeBuffers]  = reinterpret_cast<void*>(&Hook_ResizeBuffers);
                e.vtbl[kSlotPresent1]       = reinterpret_cast<void*>(&Hook_Present1);
                e.vtbl[kSlotSetColorSpace1] = reinterpret_cast<void*>(&Hook_SetColorSpace1);
                e.vtbl[kSlotResizeBuffers1] = reinterpret_cast<void*>(&Hook_ResizeBuffers1);
                e.vtbl[kSlotSetHDRMetaData] = reinterpret_cast<void*>(&Hook_SetHDRMetaData);
            } else {
                e.vtbl[kSlotPresent]        = reinterpret_cast<void*>(e.cleanPresent ? e.cleanPresent : e.origPresent);
                e.vtbl[kSlotResizeBuffers]  = reinterpret_cast<void*>(e.cleanResizeBuffers ? e.cleanResizeBuffers : e.origResizeBuffers);
                e.vtbl[kSlotPresent1]       = reinterpret_cast<void*>(e.cleanPresent1 ? e.cleanPresent1 : e.origPresent1);
                e.vtbl[kSlotSetColorSpace1] = reinterpret_cast<void*>(e.cleanSetColorSpace1 ? e.cleanSetColorSpace1 : e.origSetColorSpace1);
                e.vtbl[kSlotResizeBuffers1] = reinterpret_cast<void*>(e.cleanResizeBuffers1 ? e.cleanResizeBuffers1 : e.origResizeBuffers1);
                e.vtbl[kSlotSetHDRMetaData] = reinterpret_cast<void*>(e.cleanSetHDRMetaData ? e.cleanSetHDRMetaData : e.origSetHDRMetaData);
            }
            DWORD dummy = 0;
            VirtualProtect(&e.vtbl[kSlotPresent], span, oldProt, &dummy);
            FlushInstructionCache(GetCurrentProcess(), e.vtbl, sizeof(void*) * (kSlotSetHDRMetaData + 1));
        }
    }
}

struct ScopedSuspendScVTables {
    ScopedSuspendScVTables() {
        std::lock_guard<std::mutex> lk(g_hookMutex);
        if (g_scVTableSuspendDepth++ == 0) {
            setSwapChainVTablesHookedLocked(false);
        }
    }
    ~ScopedSuspendScVTables() {
        std::lock_guard<std::mutex> lk(g_hookMutex);
        if (--g_scVTableSuspendDepth == 0) {
            setSwapChainVTablesHookedLocked(true);
        }
    }
};

struct ScopedRecursionDepth {
    int& depth;
    explicit ScopedRecursionDepth(int& d) : depth(d) { ++depth; }
    ~ScopedRecursionDepth() { --depth; }
};

// Resolve unmodified VTable slot targets from the on-disk PE image of the module owning `vtbl` (e.g. dxgi.dll).
static bool resolveCleanVTableSlots(void** vtbl, const size_t* slots, void** outPtrs, size_t count) {
    for (size_t i = 0; i < count; ++i) outPtrs[i] = nullptr;
    if (!vtbl || count == 0) return false;

    HMODULE hMod = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(vtbl), &hMod) || !hMod) {
        return false;
    }

    wchar_t modPath[MAX_PATH]{};
    if (GetModuleFileNameW(hMod, modPath, MAX_PATH) == 0) return false;

    HANDLE hFile = CreateFileW(modPath, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) return false;

    LARGE_INTEGER fileSize{};
    if (!GetFileSizeEx(hFile, &fileSize) || fileSize.QuadPart < 512 || fileSize.QuadPart > 64 * 1024 * 1024) {
        CloseHandle(hFile);
        return false;
    }

    std::vector<uint8_t> img(static_cast<size_t>(fileSize.QuadPart));
    DWORD bytesRead = 0;
    BOOL readOk = ReadFile(hFile, img.data(), static_cast<DWORD>(img.size()), &bytesRead, nullptr);
    CloseHandle(hFile);
    if (!readOk || bytesRead != img.size()) return false;

    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(img.data());
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew < 0 ||
        static_cast<size_t>(dos->e_lfanew) + sizeof(IMAGE_NT_HEADERS64) > img.size()) {
        return false;
    }
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(img.data() + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
        return false;
    }

    const uintptr_t modBase = reinterpret_cast<uintptr_t>(hMod);
    const uintptr_t vtblAddr = reinterpret_cast<uintptr_t>(vtbl);
    if (vtblAddr < modBase || vtblAddr >= modBase + nt->OptionalHeader.SizeOfImage) {
        return false;
    }
    const uint64_t vtblRva = static_cast<uint64_t>(vtblAddr - modBase);

    const auto* secs = IMAGE_FIRST_SECTION(nt);
    const WORD numSecs = nt->FileHeader.NumberOfSections;
    if (reinterpret_cast<const uint8_t*>(secs + numSecs) > img.data() + img.size()) {
        return false;
    }

    auto rvaToFileOffset = [&](uint64_t rva, size_t& outOff) -> bool {
        for (WORD i = 0; i < numSecs; ++i) {
            const uint64_t va = secs[i].VirtualAddress;
            const uint64_t rawSz = secs[i].SizeOfRawData;
            if (rva >= va && rva < va + rawSz) {
                const uint64_t off = static_cast<uint64_t>(secs[i].PointerToRawData) + (rva - va);
                if (off + sizeof(uint64_t) <= img.size()) {
                    outOff = static_cast<size_t>(off);
                    return true;
                }
            }
        }
        return false;
    };

    const uint64_t prefBase = nt->OptionalHeader.ImageBase;
    const uint64_t imgSz = nt->OptionalHeader.SizeOfImage;
    bool any = false;
    for (size_t i = 0; i < count; ++i) {
        size_t fo = 0;
        if (rvaToFileOffset(vtblRva + slots[i] * sizeof(uint64_t), fo)) {
            uint64_t rawPtr = 0;
            std::memcpy(&rawPtr, img.data() + fo, sizeof(rawPtr));
            if (rawPtr >= prefBase && rawPtr < prefBase + imgSz) {
                const uint64_t fnRva = rawPtr - prefBase;
                outPtrs[i] = reinterpret_cast<void*>(modBase + static_cast<uintptr_t>(fnRva));
                any = true;
            }
        }
    }
    return any;
}

template <typename FnT>
static FnT breakOverlayRecursion(FnT& origSlot, FnT cleanSlot, const char* methodName) {
    if (cleanSlot) {
        PVOID prev = InterlockedExchangePointer(reinterpret_cast<PVOID*>(&origSlot), reinterpret_cast<PVOID>(cleanSlot));
        if (prev != reinterpret_cast<PVOID>(cleanSlot)) {
            logMsg("[COMPAT] Broke overlay VTable recursion on %s (prev=%p -> clean=%p)",
                   methodName, prev, reinterpret_cast<void*>(cleanSlot));
        }
        return cleanSlot;
    }
    return nullptr;
}

static HookedSwapChainVTable* findScVTable(void* obj) {
    if (!obj) return nullptr;
    void** vtbl = *reinterpret_cast<void***>(obj);
    const size_t n = g_scVTableCount.load(std::memory_order_acquire);
    for (size_t i = 0; i < n; ++i) {
        if (g_scVTables[i].vtbl == vtbl) return &g_scVTables[i];
    }
    return (n > 0) ? &g_scVTables[0] : nullptr;
}

static HookedFactoryVTable* findFacVTable(void* obj) {
    if (!obj) return nullptr;
    void** vtbl = *reinterpret_cast<void***>(obj);
    const size_t n = g_facVTableCount.load(std::memory_order_acquire);
    for (size_t i = 0; i < n; ++i) {
        if (g_facVTables[i].vtbl == vtbl) return &g_facVTables[i];
    }
    return (n > 0) ? &g_facVTables[0] : nullptr;
}

static void registerCreatedSwapChain(IUnknown* pDevice, IUnknown* pSwapChain, UINT w, UINT h, DXGI_FORMAT fmt) {
    if (!pSwapChain) return;
    ComPtr<IDXGISwapChain4> sc4;
    if (FAILED(pSwapChain->QueryInterface(IID_PPV_ARGS(&sc4))) || !sc4) return;

    ID3D12CommandQueue* q12 = nullptr;
    if (pDevice) {
        ComPtr<ID3D12CommandQueue> tmpQ;
        if (SUCCEEDED(pDevice->QueryInterface(IID_PPV_ARGS(&tmpQ))) && tmpQ) {
            q12 = tmpQ.Get();
        }
    }

    {
        std::lock_guard<std::mutex> lk(g_stateMutex);
        auto& st = getOrCreateStateLocked(sc4.Get());
        st.width = w;
        st.height = h;
        st.format = fmt;
        if (q12) st.dx12Queue = q12;
    }

    patchSwapChainVTable(sc4.Get(), "CreatedSwapChain");
    logMsg("Tracked new SwapChain %p (%ux%u fmt=%d, dx12Queue=%p)",
           sc4.Get(), w, h, static_cast<int>(fmt), q12);
}

static HRESULT STDMETHODCALLTYPE Hook_CreateSwapChain(
    IDXGIFactory* This, IUnknown* pDevice, DXGI_SWAP_CHAIN_DESC* pDesc, IDXGISwapChain** ppSwapChain)
{
    auto* hf = findFacVTable(This);
    if (!hf) return E_FAIL;
    static thread_local int tls_depth = 0;
    if (tls_depth > 0) {
        auto clean = breakOverlayRecursion(hf->origCreateSwapChain, hf->cleanCreateSwapChain, "CreateSwapChain");
        return clean ? clean(This, pDevice, pDesc, ppSwapChain) : E_FAIL;
    }
    auto orig = reinterpret_cast<PFN_CreateSwapChain>(InterlockedCompareExchangePointer(
        reinterpret_cast<PVOID*>(&hf->origCreateSwapChain), nullptr, nullptr));
    if (!orig) return E_FAIL;
    ScopedRecursionDepth guard(tls_depth);
    HRESULT hr;
    {
        ScopedSuspendScVTables suspendGuard;
        hr = orig(This, pDevice, pDesc, ppSwapChain);
    }
    if (!tls_inInternal && SUCCEEDED(hr) && ppSwapChain && *ppSwapChain && pDesc) {
        registerCreatedSwapChain(pDevice, *ppSwapChain,
                                 pDesc->BufferDesc.Width, pDesc->BufferDesc.Height, pDesc->BufferDesc.Format);
    }
    return hr;
}

static HRESULT STDMETHODCALLTYPE Hook_CreateSwapChainForHwnd(
    IDXGIFactory2* This, IUnknown* pDevice, HWND hWnd,
    const DXGI_SWAP_CHAIN_DESC1* pDesc, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* pFsDesc,
    IDXGIOutput* pRestrict, IDXGISwapChain1** ppSwapChain)
{
    auto* hf = findFacVTable(This);
    if (!hf) return E_FAIL;
    static thread_local int tls_depth = 0;
    if (tls_depth > 0) {
        auto clean = breakOverlayRecursion(hf->origCreateSwapChainForHwnd, hf->cleanCreateSwapChainForHwnd, "CreateSwapChainForHwnd");
        return clean ? clean(This, pDevice, hWnd, pDesc, pFsDesc, pRestrict, ppSwapChain) : E_FAIL;
    }
    auto orig = reinterpret_cast<PFN_CreateSwapChainForHwnd>(InterlockedCompareExchangePointer(
        reinterpret_cast<PVOID*>(&hf->origCreateSwapChainForHwnd), nullptr, nullptr));
    if (!orig) return E_FAIL;
    ScopedRecursionDepth guard(tls_depth);
    HRESULT hr;
    {
        ScopedSuspendScVTables suspendGuard;
        hr = orig(This, pDevice, hWnd, pDesc, pFsDesc, pRestrict, ppSwapChain);
    }
    if (!tls_inInternal && SUCCEEDED(hr) && ppSwapChain && *ppSwapChain && pDesc) {
        registerCreatedSwapChain(pDevice, *ppSwapChain, pDesc->Width, pDesc->Height, pDesc->Format);
    }
    return hr;
}

static HRESULT STDMETHODCALLTYPE Hook_CreateSwapChainForCoreWindow(
    IDXGIFactory2* This, IUnknown* pDevice, IUnknown* pWindow,
    const DXGI_SWAP_CHAIN_DESC1* pDesc, IDXGIOutput* pRestrict, IDXGISwapChain1** ppSwapChain)
{
    auto* hf = findFacVTable(This);
    if (!hf) return E_FAIL;
    static thread_local int tls_depth = 0;
    if (tls_depth > 0) {
        auto clean = breakOverlayRecursion(hf->origCreateSwapChainForCoreWindow, hf->cleanCreateSwapChainForCoreWindow, "CreateSwapChainForCoreWindow");
        return clean ? clean(This, pDevice, pWindow, pDesc, pRestrict, ppSwapChain) : E_FAIL;
    }
    auto orig = reinterpret_cast<PFN_CreateSwapChainForCoreWindow>(InterlockedCompareExchangePointer(
        reinterpret_cast<PVOID*>(&hf->origCreateSwapChainForCoreWindow), nullptr, nullptr));
    if (!orig) return E_FAIL;
    ScopedRecursionDepth guard(tls_depth);
    HRESULT hr;
    {
        ScopedSuspendScVTables suspendGuard;
        hr = orig(This, pDevice, pWindow, pDesc, pRestrict, ppSwapChain);
    }
    if (!tls_inInternal && SUCCEEDED(hr) && ppSwapChain && *ppSwapChain && pDesc) {
        registerCreatedSwapChain(pDevice, *ppSwapChain, pDesc->Width, pDesc->Height, pDesc->Format);
    }
    return hr;
}

static HRESULT STDMETHODCALLTYPE Hook_CreateSwapChainForComposition(
    IDXGIFactory2* This, IUnknown* pDevice,
    const DXGI_SWAP_CHAIN_DESC1* pDesc, IDXGIOutput* pRestrict, IDXGISwapChain1** ppSwapChain)
{
    auto* hf = findFacVTable(This);
    if (!hf) return E_FAIL;
    static thread_local int tls_depth = 0;
    if (tls_depth > 0) {
        auto clean = breakOverlayRecursion(hf->origCreateSwapChainForComposition, hf->cleanCreateSwapChainForComposition, "CreateSwapChainForComposition");
        return clean ? clean(This, pDevice, pDesc, pRestrict, ppSwapChain) : E_FAIL;
    }
    auto orig = reinterpret_cast<PFN_CreateSwapChainForComposition>(InterlockedCompareExchangePointer(
        reinterpret_cast<PVOID*>(&hf->origCreateSwapChainForComposition), nullptr, nullptr));
    if (!orig) return E_FAIL;
    ScopedRecursionDepth guard(tls_depth);
    HRESULT hr;
    {
        ScopedSuspendScVTables suspendGuard;
        hr = orig(This, pDevice, pDesc, pRestrict, ppSwapChain);
    }
    if (!tls_inInternal && SUCCEEDED(hr) && ppSwapChain && *ppSwapChain && pDesc) {
        registerCreatedSwapChain(pDevice, *ppSwapChain, pDesc->Width, pDesc->Height, pDesc->Format);
    }
    return hr;
}

static void onBeforeResize(IDXGISwapChain* rawSc) {
    auto* sc4 = reinterpret_cast<IDXGISwapChain4*>(rawSc);
    std::lock_guard<std::mutex> lk(g_stateMutex);
    auto it = g_swapStates.find(sc4);
    if (it != g_swapStates.end() && it->second) {
        if (it->second->dx12TM) it->second->dx12TM->releaseSizeDependent();
        if (it->second->dx11TM) it->second->dx11TM->releaseSizeDependent();
        it->second->width = 0;
        it->second->height = 0;
        it->second->format = DXGI_FORMAT_UNKNOWN;
    }
}

static HRESULT STDMETHODCALLTYPE Hook_ResizeBuffers(
    IDXGISwapChain* This, UINT BufferCount, UINT Width, UINT Height, DXGI_FORMAT NewFormat, UINT SwapChainFlags)
{
    auto* hv = findScVTable(This);
    if (!hv) return E_FAIL;
    static thread_local int tls_depth = 0;
    if (tls_depth > 0) {
        auto clean = breakOverlayRecursion(hv->origResizeBuffers, hv->cleanResizeBuffers, "ResizeBuffers");
        return clean ? clean(This, BufferCount, Width, Height, NewFormat, SwapChainFlags) : E_FAIL;
    }
    auto orig = reinterpret_cast<PFN_ResizeBuffers>(InterlockedCompareExchangePointer(
        reinterpret_cast<PVOID*>(&hv->origResizeBuffers), nullptr, nullptr));
    if (!orig) return E_FAIL;
    ScopedRecursionDepth guard(tls_depth);
    if (!tls_inInternal) onBeforeResize(This);
    HRESULT hr = orig(This, BufferCount, Width, Height, NewFormat, SwapChainFlags);
    if (!tls_inInternal) {
        logMsg("ResizeBuffers(%p, count=%u, %ux%u, fmt=%d, flags=0x%X) -> 0x%08lX",
               This, BufferCount, Width, Height, static_cast<int>(NewFormat), SwapChainFlags, hr);
    }
    return hr;
}

static HRESULT STDMETHODCALLTYPE Hook_ResizeBuffers1(
    IDXGISwapChain3* This, UINT BufferCount, UINT Width, UINT Height, DXGI_FORMAT Format,
    UINT SwapChainFlags, const UINT* pCreationNodeMask, IUnknown* const* ppPresentQueue)
{
    auto* hv = findScVTable(This);
    if (!hv) return E_FAIL;
    static thread_local int tls_depth = 0;
    if (tls_depth > 0) {
        auto clean = breakOverlayRecursion(hv->origResizeBuffers1, hv->cleanResizeBuffers1, "ResizeBuffers1");
        return clean ? clean(This, BufferCount, Width, Height, Format, SwapChainFlags, pCreationNodeMask, ppPresentQueue) : E_FAIL;
    }
    auto orig = reinterpret_cast<PFN_ResizeBuffers1>(InterlockedCompareExchangePointer(
        reinterpret_cast<PVOID*>(&hv->origResizeBuffers1), nullptr, nullptr));
    if (!orig) return E_FAIL;
    ScopedRecursionDepth guard(tls_depth);
    if (!tls_inInternal) onBeforeResize(This);
    HRESULT hr = orig(This, BufferCount, Width, Height, Format, SwapChainFlags, pCreationNodeMask, ppPresentQueue);
    if (!tls_inInternal) {
        logMsg("ResizeBuffers1(%p, count=%u, %ux%u, fmt=%d, flags=0x%X) -> 0x%08lX",
               This, BufferCount, Width, Height, static_cast<int>(Format), SwapChainFlags, hr);
    }
    return hr;
}

static HRESULT STDMETHODCALLTYPE Hook_SetHDRMetaData(
    IDXGISwapChain4* This, DXGI_HDR_METADATA_TYPE Type, UINT Size, void* pMetaData)
{
    auto* hv = findScVTable(This);
    if (!hv) return E_FAIL;
    static thread_local int tls_depth = 0;
    if (tls_depth > 0) {
        auto clean = breakOverlayRecursion(hv->origSetHDRMetaData, hv->cleanSetHDRMetaData, "SetHDRMetaData");
        return clean ? clean(This, Type, Size, pMetaData) : E_FAIL;
    }
    auto orig = reinterpret_cast<PFN_SetHDRMetaData>(InterlockedCompareExchangePointer(
        reinterpret_cast<PVOID*>(&hv->origSetHDRMetaData), nullptr, nullptr));
    if (!orig) return E_FAIL;
    ScopedRecursionDepth guard(tls_depth);
    if (tls_inInternal) return orig(This, Type, Size, pMetaData);

    if (Type == DXGI_HDR_METADATA_TYPE_HDR10 && pMetaData && Size >= sizeof(DXGI_HDR_METADATA_HDR10)) {
        const auto* gm = reinterpret_cast<const DXGI_HDR_METADATA_HDR10*>(pMetaData);
        {
            std::lock_guard<std::mutex> lk(g_stateMutex);
            auto& st = getOrCreateStateLocked(This);
            st.hasGameMetadata = true;
            st.gameMetadata = *gm;
            st.templateApplied = true;
        }
        logMsg("SetHDRMetaData(HDR10) intercepted on %p | GAME: maxMaster=%.1f nit minMaster=%.4f nit maxCLL=%u maxFALL=%u -> DV template (1022/938)",
               This,
               normalizeMaxMasteringNits(gm->MaxMasteringLuminance),
               static_cast<double>(gm->MinMasteringLuminance) / 10000.0,
               gm->MaxContentLightLevel,
               gm->MaxFrameAverageLightLevel);

        DXGI_HDR_METADATA_HDR10 tpl = makeDvSystemTemplate();
        HRESULT hr = orig(This, DXGI_HDR_METADATA_TYPE_HDR10, sizeof(tpl), &tpl);
        logMsg("  -> origSetHDRMetaData(DV template) HRESULT=0x%08lX", hr);
        return hr;
    }

    if (Type == DXGI_HDR_METADATA_TYPE_HDR10PLUS) {
        logMsg("SetHDRMetaData(HDR10PLUS, sz=%u) intercepted on %p -> DV template (1022/938)", Size, This);
        DXGI_HDR_METADATA_HDR10 tpl = makeDvSystemTemplate();
        return orig(This, DXGI_HDR_METADATA_TYPE_HDR10, sizeof(tpl), &tpl);
    }

    if (Type == DXGI_HDR_METADATA_TYPE_NONE) {
        bool inHdr = false;
        {
            std::lock_guard<std::mutex> lk(g_stateMutex);
            auto it = g_swapStates.find(This);
            if (it != g_swapStates.end() && it->second) inHdr = isHdrColorSpace(it->second->colorSpace);
        }
        logMsg("SetHDRMetaData(NONE, inHdr=%d) on %p", inHdr ? 1 : 0, This);
        if (inHdr) {
            DXGI_HDR_METADATA_HDR10 tpl = makeDvSystemTemplate();
            return orig(This, DXGI_HDR_METADATA_TYPE_HDR10, sizeof(tpl), &tpl);
        }
    }

    return orig(This, Type, Size, pMetaData);
}

static HRESULT STDMETHODCALLTYPE Hook_SetColorSpace1(
    IDXGISwapChain3* This, DXGI_COLOR_SPACE_TYPE ColorSpace)
{
    auto* hv = findScVTable(This);
    if (!hv) return E_FAIL;
    static thread_local int tls_depth = 0;
    if (tls_depth > 0) {
        auto clean = breakOverlayRecursion(hv->origSetColorSpace1, hv->cleanSetColorSpace1, "SetColorSpace1");
        return clean ? clean(This, ColorSpace) : E_FAIL;
    }
    auto orig = reinterpret_cast<PFN_SetColorSpace1>(InterlockedCompareExchangePointer(
        reinterpret_cast<PVOID*>(&hv->origSetColorSpace1), nullptr, nullptr));
    if (!orig) return E_FAIL;
    ScopedRecursionDepth guard(tls_depth);
    if (tls_inInternal) return orig(This, ColorSpace);

    HRESULT hr = orig(This, ColorSpace);
    logMsg("SetColorSpace1(%d) on %p -> HRESULT=0x%08lX", static_cast<int>(ColorSpace), This, hr);

    if (SUCCEEDED(hr)) {
        auto* sc4 = reinterpret_cast<IDXGISwapChain4*>(This);
        {
            std::lock_guard<std::mutex> lk(g_stateMutex);
            getOrCreateStateLocked(sc4).colorSpace = ColorSpace;
        }
        if (ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 ||
            ColorSpace == DXGI_COLOR_SPACE_RGB_STUDIO_G2084_NONE_P2020) {
            PFN_SetHDRMetaData metaFn = hv->cleanSetHDRMetaData ? hv->cleanSetHDRMetaData : hv->origSetHDRMetaData;
            if (metaFn) {
                DXGI_HDR_METADATA_HDR10 tpl = makeDvSystemTemplate();
                HRESULT hrMeta = metaFn(sc4, DXGI_HDR_METADATA_TYPE_HDR10, sizeof(tpl), &tpl);
                {
                    std::lock_guard<std::mutex> lk(g_stateMutex);
                    getOrCreateStateLocked(sc4).templateApplied = SUCCEEDED(hrMeta);
                }
                logMsg("  -> proactive DV template after PQ SetColorSpace1: HRESULT=0x%08lX", hrMeta);
            }
        }
    }
    return hr;
}

static HRESULT STDMETHODCALLTYPE Hook_Present(IDXGISwapChain* This, UINT SyncInterval, UINT Flags) {
    auto* hv = findScVTable(This);
    if (!hv) return E_FAIL;
    static thread_local int tls_depth = 0;
    if (tls_depth > 0) {
        auto clean = breakOverlayRecursion(hv->origPresent, hv->cleanPresent, "Present");
        return clean ? clean(This, SyncInterval, Flags) : E_FAIL;
    }
    auto orig = reinterpret_cast<PFN_Present>(InterlockedCompareExchangePointer(
        reinterpret_cast<PVOID*>(&hv->origPresent), nullptr, nullptr));
    if (!orig) return E_FAIL;
    ScopedRecursionDepth guard(tls_depth);
    if (!tls_inInternal) runToneMapperIfActive(This);
    return orig(This, SyncInterval, Flags);
}

static HRESULT STDMETHODCALLTYPE Hook_Present1(
    IDXGISwapChain1* This, UINT SyncInterval, UINT PresentFlags, const DXGI_PRESENT_PARAMETERS* pParams)
{
    auto* hv = findScVTable(This);
    if (!hv) return E_FAIL;
    static thread_local int tls_depth = 0;
    if (tls_depth > 0) {
        auto clean = breakOverlayRecursion(hv->origPresent1, hv->cleanPresent1, "Present1");
        return clean ? clean(This, SyncInterval, PresentFlags, pParams) : E_FAIL;
    }
    auto orig = reinterpret_cast<PFN_Present1>(InterlockedCompareExchangePointer(
        reinterpret_cast<PVOID*>(&hv->origPresent1), nullptr, nullptr));
    if (!orig) return E_FAIL;
    ScopedRecursionDepth guard(tls_depth);
    if (!tls_inInternal) runToneMapperIfActive(This);
    return orig(This, SyncInterval, PresentFlags, pParams);
}

static void patchFactoryVTable(IDXGIFactory2* fac, const char* tag) {
    if (!fac) return;
    void** vtbl = *reinterpret_cast<void***>(fac);
    std::lock_guard<std::mutex> lk(g_hookMutex);
    const size_t curCount = g_facVTableCount.load(std::memory_order_relaxed);
    for (size_t i = 0; i < curCount; ++i) {
        if (g_facVTables[i].vtbl == vtbl) return;
    }
    if (curCount >= kMaxHookedVTables) return;

    HookedFactoryVTable entry{};
    entry.vtbl = vtbl;
    entry.origCreateSwapChain = reinterpret_cast<PFN_CreateSwapChain>(vtbl[kFactorySlotCreateSwapChain]);
    entry.origCreateSwapChainForHwnd = reinterpret_cast<PFN_CreateSwapChainForHwnd>(vtbl[kFactorySlotCreateSwapChainForHwnd]);
    entry.origCreateSwapChainForCoreWindow = reinterpret_cast<PFN_CreateSwapChainForCoreWindow>(vtbl[kFactorySlotCreateSwapChainForCoreWindow]);
    entry.origCreateSwapChainForComposition = reinterpret_cast<PFN_CreateSwapChainForComposition>(vtbl[kFactorySlotCreateSwapChainForComposition]);

    const size_t facSlots[4] = {
        kFactorySlotCreateSwapChain, kFactorySlotCreateSwapChainForHwnd,
        kFactorySlotCreateSwapChainForCoreWindow, kFactorySlotCreateSwapChainForComposition
    };
    void* cleanFac[4]{};
    if (resolveCleanVTableSlots(vtbl, facSlots, cleanFac, 4)) {
        entry.cleanCreateSwapChain = reinterpret_cast<PFN_CreateSwapChain>(cleanFac[0]);
        entry.cleanCreateSwapChainForHwnd = reinterpret_cast<PFN_CreateSwapChainForHwnd>(cleanFac[1]);
        entry.cleanCreateSwapChainForCoreWindow = reinterpret_cast<PFN_CreateSwapChainForCoreWindow>(cleanFac[2]);
        entry.cleanCreateSwapChainForComposition = reinterpret_cast<PFN_CreateSwapChainForComposition>(cleanFac[3]);
    }
    g_facVTables[curCount] = entry;
    g_facVTableCount.store(curCount + 1, std::memory_order_release);

    DWORD oldProt = 0;
    const size_t span = sizeof(void*) * (kFactorySlotCreateSwapChainForComposition - kFactorySlotCreateSwapChain + 1);
    if (VirtualProtect(&vtbl[kFactorySlotCreateSwapChain], span, PAGE_EXECUTE_READWRITE, &oldProt)) {
        vtbl[kFactorySlotCreateSwapChain] = reinterpret_cast<void*>(&Hook_CreateSwapChain);
        vtbl[kFactorySlotCreateSwapChainForHwnd] = reinterpret_cast<void*>(&Hook_CreateSwapChainForHwnd);
        vtbl[kFactorySlotCreateSwapChainForCoreWindow] = reinterpret_cast<void*>(&Hook_CreateSwapChainForCoreWindow);
        vtbl[kFactorySlotCreateSwapChainForComposition] = reinterpret_cast<void*>(&Hook_CreateSwapChainForComposition);
        DWORD dummy = 0;
        VirtualProtect(&vtbl[kFactorySlotCreateSwapChain], span, oldProt, &dummy);
        FlushInstructionCache(GetCurrentProcess(), vtbl, sizeof(void*) * (kFactorySlotCreateSwapChainForComposition + 1));
        logMsg("Hooked IDXGIFactory2 vtable %p (%s, cleanResolve=%d)", vtbl, tag, cleanFac[0] ? 1 : 0);
    }
}

static void patchSwapChainVTable(IDXGISwapChain4* sc4, const char* tag) {
    if (!sc4) return;
    void** vtbl = *reinterpret_cast<void***>(sc4);
    std::lock_guard<std::mutex> lk(g_hookMutex);
    const size_t curCount = g_scVTableCount.load(std::memory_order_relaxed);
    for (size_t i = 0; i < curCount; ++i) {
        if (g_scVTables[i].vtbl == vtbl) return;
    }
    if (curCount >= kMaxHookedVTables) return;

    HookedSwapChainVTable entry{};
    entry.vtbl = vtbl;
    entry.origPresent = reinterpret_cast<PFN_Present>(vtbl[kSlotPresent]);
    entry.origResizeBuffers = reinterpret_cast<PFN_ResizeBuffers>(vtbl[kSlotResizeBuffers]);
    entry.origPresent1 = reinterpret_cast<PFN_Present1>(vtbl[kSlotPresent1]);
    entry.origSetColorSpace1 = reinterpret_cast<PFN_SetColorSpace1>(vtbl[kSlotSetColorSpace1]);
    entry.origResizeBuffers1 = reinterpret_cast<PFN_ResizeBuffers1>(vtbl[kSlotResizeBuffers1]);
    entry.origSetHDRMetaData = reinterpret_cast<PFN_SetHDRMetaData>(vtbl[kSlotSetHDRMetaData]);

    const size_t scSlots[6] = {
        kSlotPresent, kSlotResizeBuffers, kSlotPresent1,
        kSlotSetColorSpace1, kSlotResizeBuffers1, kSlotSetHDRMetaData
    };
    void* cleanSc[6]{};
    if (resolveCleanVTableSlots(vtbl, scSlots, cleanSc, 6)) {
        entry.cleanPresent = reinterpret_cast<PFN_Present>(cleanSc[0]);
        entry.cleanResizeBuffers = reinterpret_cast<PFN_ResizeBuffers>(cleanSc[1]);
        entry.cleanPresent1 = reinterpret_cast<PFN_Present1>(cleanSc[2]);
        entry.cleanSetColorSpace1 = reinterpret_cast<PFN_SetColorSpace1>(cleanSc[3]);
        entry.cleanResizeBuffers1 = reinterpret_cast<PFN_ResizeBuffers1>(cleanSc[4]);
        entry.cleanSetHDRMetaData = reinterpret_cast<PFN_SetHDRMetaData>(cleanSc[5]);
    }
    g_scVTables[curCount] = entry;
    g_scVTableCount.store(curCount + 1, std::memory_order_release);

    DWORD oldProt = 0;
    const size_t span = sizeof(void*) * (kSlotSetHDRMetaData - kSlotPresent + 1);
    if (VirtualProtect(&vtbl[kSlotPresent], span, PAGE_EXECUTE_READWRITE, &oldProt)) {
        vtbl[kSlotPresent] = reinterpret_cast<void*>(&Hook_Present);
        vtbl[kSlotResizeBuffers] = reinterpret_cast<void*>(&Hook_ResizeBuffers);
        vtbl[kSlotPresent1] = reinterpret_cast<void*>(&Hook_Present1);
        vtbl[kSlotSetColorSpace1] = reinterpret_cast<void*>(&Hook_SetColorSpace1);
        vtbl[kSlotResizeBuffers1] = reinterpret_cast<void*>(&Hook_ResizeBuffers1);
        vtbl[kSlotSetHDRMetaData] = reinterpret_cast<void*>(&Hook_SetHDRMetaData);
        DWORD dummy = 0;
        VirtualProtect(&vtbl[kSlotPresent], span, oldProt, &dummy);
        FlushInstructionCache(GetCurrentProcess(), vtbl, sizeof(void*) * (kSlotSetHDRMetaData + 1));
        logMsg("Hooked IDXGISwapChain4 vtable %p (%s, cleanResolve=%d)", vtbl, tag, cleanSc[0] ? 1 : 0);
    }
}

static void patchCommandQueueVTable(ID3D12CommandQueue* q) {
    if (!q || g_origExecuteCommandLists) return;
    void** vtbl = *reinterpret_cast<void***>(q);
    DWORD oldProt = 0;
    if (VirtualProtect(&vtbl[kQueueSlotExecuteCommandLists], sizeof(void*), PAGE_EXECUTE_READWRITE, &oldProt)) {
        g_origExecuteCommandLists = reinterpret_cast<PFN_ExecuteCommandLists>(vtbl[kQueueSlotExecuteCommandLists]);
        vtbl[kQueueSlotExecuteCommandLists] = reinterpret_cast<void*>(&Hook_ExecuteCommandLists);
        DWORD dummy = 0;
        VirtualProtect(&vtbl[kQueueSlotExecuteCommandLists], sizeof(void*), oldProt, &dummy);
        FlushInstructionCache(GetCurrentProcess(), &vtbl[kQueueSlotExecuteCommandLists], sizeof(void*));
        logMsg("Hooked ID3D12CommandQueue::ExecuteCommandLists (vtable %p) for late-attach DX12 support.", vtbl);
    }
}

// ============================================================================
// NVAPI Inline Hooks (HdrColorControl + HDR10+ Gaming Spoof)
// ============================================================================

#pragma pack(push, 8)
struct NV_HDR_COLOR_DATA_V2_MIN {
    uint32_t version;
    uint32_t cmd;
    uint32_t hdrMode;
    uint32_t static_metadata_descriptor_id;
    uint16_t mastering[12];
    uint32_t hdrColorFormat;
    uint32_t hdrDynamicRange;
    uint32_t hdrBpc;
};

struct NV_HDR_CAPABILITIES_V3_MIN {
    uint32_t version;                         // +0x00 (V3 = 0x00030040)
    uint32_t flags;                           // +0x04 (bit 6 = HDR10+, bit 7 = HDR10+ Gaming)
    uint32_t static_metadata_descriptor_id;   // +0x08
    uint16_t primaries[8];                    // +0x0C..+0x1B
    uint16_t desired_content_max_luminance;   // +0x1C
    uint16_t desired_content_min_luminance;   // +0x1E
    uint16_t desired_content_max_fall;        // +0x20
    uint16_t pad0;                            // +0x22
    uint8_t  dv_static_metadata[24];          // +0x24..+0x3B
    uint32_t hdr10plus_gaming_caps;           // +0x3C..+0x3F
};
static_assert(sizeof(NV_HDR_CAPABILITIES_V3_MIN) == 64, "NV_HDR_CAPABILITIES_V3_MIN must be 64 bytes");
#pragma pack(pop)

using PFN_nvapi_QueryInterface = void*(__cdecl*)(uint32_t);
using PFN_NvAPI_Disp_HdrColorControl = int32_t(__cdecl*)(uint32_t, void*);
using PFN_NvAPI_Disp_GetHdrCapabilities = int32_t(__cdecl*)(uint32_t, void*);
using PFN_NvAPI_Disp_SetOutputMode = int32_t(__cdecl*)(uint32_t, uint32_t*);
using PFN_NvAPI_Disp_GetOutputMode = int32_t(__cdecl*)(uint32_t, uint32_t*);
using PFN_NvApiGeneric4 = int32_t(__cdecl*)(uint64_t, uint64_t, uint64_t, uint64_t);

static PFN_NvAPI_Disp_HdrColorControl g_origNvHdrCtrl = nullptr;
static PFN_NvAPI_Disp_GetHdrCapabilities g_origNvGetHdrCaps = nullptr;
static PFN_NvAPI_Disp_SetOutputMode g_origNvSetOutputMode = nullptr;
static PFN_NvAPI_Disp_GetOutputMode g_origNvGetOutputMode = nullptr;
static PFN_NvApiGeneric4 g_origNvCEEDC85B = nullptr;
static PFN_NvApiGeneric4 g_origNv473B6CAF = nullptr;
static PFN_NvApiGeneric4 g_origNv905EB63B = nullptr;

static int32_t __cdecl Hook_NvTrace_CEEDC85B(uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3) {
    // NvAPI_Disp_GetSourceColorSpace(displayId, NV_COLORSPACE_TYPE* pCs, NvU64 sourcePID)
    if (getConfigSnapshot().spoofHdr10PlusGaming && a1 != 0) {
        uint32_t spoofCs = g_spoofedSourceCs.load(std::memory_order_acquire);
        uint32_t outCs = (spoofCs != 0xFFFFFFFFu) ? spoofCs : 12u;  // default REC2100 when HDR active
        *reinterpret_cast<uint32_t*>(a1) = outCs;
        static std::atomic<uint32_t> nS{0};
        if (nS.fetch_add(1) < 20) {
            logMsg("[HDR10+G SPOOF] GetSourceColorSpace(0x%llX, pid=%llu) -> cs=%u (NVAPI_OK)",
                   static_cast<unsigned long long>(a0), static_cast<unsigned long long>(a2), outCs);
        }
        return 0;
    }
    int32_t st = g_origNvCEEDC85B(a0, a1, a2, a3);
    static std::atomic<uint32_t> n{0};
    if (n.fetch_add(1) < 12) {
        logMsg("[NVAPI TRACE] GetSourceColorSpace(0x%llX, ptr=0x%llX, pid=%llu) -> %d (cs=%u)",
               static_cast<unsigned long long>(a0), static_cast<unsigned long long>(a1),
               static_cast<unsigned long long>(a2), st,
               a1 ? *reinterpret_cast<uint32_t*>(a1) : 99u);
    }
    return st;
}

static int32_t __cdecl Hook_NvTrace_473B6CAF(uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3) {
    // NvAPI_Disp_SetSourceColorSpace(displayId, NV_COLORSPACE_TYPE colorSpace)
    if (getConfigSnapshot().spoofHdr10PlusGaming) {
        uint32_t cs = static_cast<uint32_t>(a1);
        g_spoofedSourceCs.store(cs, std::memory_order_release);
        static std::atomic<uint32_t> nS{0};
        if (nS.fetch_add(1) < 20) {
            logMsg("[HDR10+G SPOOF] SetSourceColorSpace(0x%llX, cs=%u) -> NVAPI_OK (kept DV Dark)",
                   static_cast<unsigned long long>(a0), cs);
        }
        return 0;
    }
    int32_t st = g_origNv473B6CAF(a0, a1, a2, a3);
    static std::atomic<uint32_t> n{0};
    if (n.fetch_add(1) < 12) {
        logMsg("[NVAPI TRACE] SetSourceColorSpace(0x%llX, cs=%u) -> %d",
               static_cast<unsigned long long>(a0), static_cast<uint32_t>(a1), st);
    }
    return st;
}

static int32_t __cdecl Hook_NvTrace_905EB63B(uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3) {
    // NvAPI_Disp_SetSourceHdrMetadata(displayId, NV_HDR_METADATA_V1* [28 bytes])
    uint32_t ver = 0;
    uint16_t maxM = 0, minM = 0, maxCll = 0, maxFall = 0;
    if (a1) {
        const auto* u32 = reinterpret_cast<const uint32_t*>(a1);
        ver = u32[0];
        const auto* u16 = reinterpret_cast<const uint16_t*>(a1 + 4);
        maxM = u16[8];
        minM = u16[9];
        maxCll = u16[10];
        maxFall = u16[11];
    }
    if (getConfigSnapshot().spoofHdr10PlusGaming && a1 != 0) {
        static std::atomic<uint32_t> nS{0};
        if (nS.fetch_add(1) < 20) {
            logMsg("[HDR10+G SPOOF] SetSourceHdrMetadata(0x%llX, ver=0x%08X, maxM=%u, minM=%u, maxCLL=%u, maxFALL=%u) -> NVAPI_OK",
                   static_cast<unsigned long long>(a0), ver, maxM, minM, maxCll, maxFall);
        }
        return 0;
    }
    int32_t st = g_origNv905EB63B(a0, a1, a2, a3);
    static std::atomic<uint32_t> n{0};
    if (n.fetch_add(1) < 12) {
        logMsg("[NVAPI TRACE] SetSourceHdrMetadata(0x%llX, ver=0x%08X) -> %d",
               static_cast<unsigned long long>(a0), ver, st);
    }
    return st;
}

static int32_t __cdecl Hook_NvAPI_Disp_HdrColorControl(uint32_t displayId, void* pHdrColorData) {
    if (!g_origNvHdrCtrl) return -1;
    if (pHdrColorData) {
        auto* d = reinterpret_cast<NV_HDR_COLOR_DATA_V2_MIN*>(pHdrColorData);
        uint32_t verNum = d->version >> 16;
        uint32_t verSz = d->version & 0xFFFFu;
        if (d->cmd == 1) {
            logMsg("NvAPI_Disp_HdrColorControl(SET, V%u sz=%u, hdrMode=%u, fmt=%u, range=%u, bpc=%u, maxM=%u, maxCLL=%u, maxFALL=%u) on 0x%X",
                   verNum, verSz, d->hdrMode,
                   (verNum >= 2 && verSz >= 52) ? d->hdrColorFormat : 99u,
                   (verNum >= 2 && verSz >= 52) ? d->hdrDynamicRange : 99u,
                   (verNum >= 2 && verSz >= 52) ? d->hdrBpc : 99u,
                   d->mastering[8], d->mastering[10], d->mastering[11], displayId);
        }
        if (d->cmd == 1 && (verNum == 1 || verNum == 2) && verSz >= 40 && d->hdrMode == 2) {
            NV_HDR_COLOR_DATA_V2_MIN patched{};
            std::memcpy(&patched, d, (verSz <= sizeof(patched)) ? verSz : sizeof(patched));
            {
                std::lock_guard<std::mutex> lk(g_dvTplMutex);
                std::memcpy(patched.mastering, g_dvMastering, sizeof(patched.mastering));
            }
            logMsg("  -> intercepted UHDA SET -> DV template (%u/%u)",
                   patched.mastering[10], patched.mastering[11]);
            return g_origNvHdrCtrl(displayId, &patched);
        }
    }
    return g_origNvHdrCtrl(displayId, pHdrColorData);
}

static int32_t __cdecl Hook_NvAPI_Disp_GetHdrCapabilities(uint32_t displayId, void* pHdrCaps) {
    if (!g_origNvGetHdrCaps) return -1;
    uint32_t inFlags = 0;
    if (pHdrCaps) {
        inFlags = reinterpret_cast<const NV_HDR_CAPABILITIES_V3_MIN*>(pHdrCaps)->flags;
    }
    int32_t st = g_origNvGetHdrCaps(displayId, pHdrCaps);
    if (st != 0 || !pHdrCaps) return st;

    HookConfig cfg = getConfigSnapshot();
    if (!cfg.spoofHdr10PlusGaming) return st;

    auto* caps = reinterpret_cast<NV_HDR_CAPABILITIES_V3_MIN*>(pHdrCaps);
    uint32_t verNum = caps->version >> 16;
    uint32_t verSz = caps->version & 0xFFFFu;

    // Only spoof HDR10+ Gaming on HDR-capable displays (ST2084 bit 0 set)
    if (verNum >= 3 && verSz >= 64 && (caps->flags & 0x1u) != 0) {
        uint32_t origFlags = caps->flags;
        uint16_t origMax = caps->desired_content_max_luminance;
        uint16_t origMin = caps->desired_content_min_luminance;
        uint16_t origFall = caps->desired_content_max_fall;
        caps->flags |= (1u << 6) | (1u << 7);  // isHdr10PlusSupported | isHdr10PlusGamingSupported
        uint16_t targetMax = static_cast<uint16_t>(std::clamp(static_cast<int>(cfg.targetPeakNits + 0.5f), 100, 10000));
        if (targetMax > 0) {
            caps->desired_content_max_luminance = targetMax;
        }
        if (caps->desired_content_min_luminance == 0) {
            caps->desired_content_min_luminance = 1;  // 0.0001 nit (prevent any divide-by-zero / log(0))
        }
        if (cfg.spoofHdr10PlusExt != 0) {
            caps->hdr10plus_gaming_caps |= static_cast<uint32_t>(cfg.spoofHdr10PlusExt & 0xFF);
        }

        static std::atomic<uint32_t> s_logCount{0};
        if (s_logCount.fetch_add(1, std::memory_order_relaxed) < 12) {
            logMsg("[HDR10+G SPOOF] GetHdrCapabilities(0x%X, V%u, inFlags=0x%X): flags 0x%X->0x%X, max %u->%u, min %u->%u, fall=%u, ext=0x%X",
                   displayId, verNum, inFlags, origFlags, caps->flags,
                   origMax, caps->desired_content_max_luminance, origMin, caps->desired_content_min_luminance,
                   origFall, caps->hdr10plus_gaming_caps);
        }
    }
    return st;
}

static int32_t __cdecl Hook_NvAPI_Disp_SetOutputMode(uint32_t displayId, uint32_t* pDisplayMode) {
    if (!g_origNvSetOutputMode) return -1;
    if (!pDisplayMode) return g_origNvSetOutputMode(displayId, pDisplayMode);

    HookConfig cfg = getConfigSnapshot();
    uint32_t req = *pDisplayMode;
    logMsg("[NVAPI] NvAPI_Disp_SetOutputMode(0x%X, req=%u) spoof=%d", displayId, req, cfg.spoofHdr10PlusGaming);
    if (cfg.spoofHdr10PlusGaming) {
        if (req == 2u) {  // NV_DISPLAY_OUTPUT_MODE_HDR10PLUS_GAMING
            uint32_t prev = g_spoofedOutputMode.exchange(2u, std::memory_order_acq_rel);
            *pDisplayMode = prev;
            logMsg("  -> [HDR10+G SPOOF] returned NVAPI_OK (prev=%u, kept DV Dark)", prev);
            triggerOsdToast();
            return 0;  // NVAPI_OK
        }
        if ((req == 1u || req == 0u) && g_spoofedOutputMode.load(std::memory_order_acquire) == 2u) {
            uint32_t prev = g_spoofedOutputMode.exchange(req, std::memory_order_acq_rel);
            *pDisplayMode = prev;
            logMsg("  -> [HDR10+G SPOOF] exited spoofed HDR10+G -> mode=%u (prev=%u)", req, prev);
            triggerOsdToast();
            return 0;  // NVAPI_OK
        }
    }
    int32_t st = g_origNvSetOutputMode(displayId, pDisplayMode);
    logMsg("  -> orig SetOutputMode returned %d (out=%u)", st, *pDisplayMode);
    return st;
}

static int32_t __cdecl Hook_NvAPI_Disp_GetOutputMode(uint32_t displayId, uint32_t* pDisplayMode) {
    if (!g_origNvGetOutputMode) return -1;
    if (pDisplayMode && getConfigSnapshot().spoofHdr10PlusGaming &&
        g_spoofedOutputMode.load(std::memory_order_acquire) == 2u) {
        *pDisplayMode = 2u;  // NV_DISPLAY_OUTPUT_MODE_HDR10PLUS_GAMING
        static std::atomic<uint32_t> n{0};
        if (n.fetch_add(1) < 10) {
            logMsg("[HDR10+G SPOOF] NvAPI_Disp_GetOutputMode(0x%X) -> 2 (HDR10PLUS_GAMING)", displayId);
        }
        return 0;  // NVAPI_OK
    }
    int32_t st = g_origNvGetOutputMode(displayId, pDisplayMode);
    static std::atomic<uint32_t> nOrig{0};
    if (nOrig.fetch_add(1) < 10) {
        logMsg("[NVAPI] NvAPI_Disp_GetOutputMode(0x%X) -> st=%d mode=%u",
               displayId, st, pDisplayMode ? *pDisplayMode : 99u);
    }
    return st;
}

static bool installInlineHook14(void* target, const uint8_t expected[14], void* hookFn, void** outOrig, const char* name) {
    if (!target) return false;
    if (std::memcmp(target, expected, 14) != 0) {
        logMsg("Skipped inline hook for %s at %p (prologue mismatch)", name, target);
        return false;
    }

    uint8_t* tramp = static_cast<uint8_t*>(
        VirtualAlloc(nullptr, 64, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!tramp) return false;
    std::memcpy(tramp, target, 14);
    tramp[14] = 0xFF;
    tramp[15] = 0x25;
    *reinterpret_cast<uint32_t*>(tramp + 16) = 0;
    *reinterpret_cast<uint64_t*>(tramp + 20) = reinterpret_cast<uint64_t>(target) + 14;
    FlushInstructionCache(GetCurrentProcess(), tramp, 32);

    uint8_t patch[14];
    patch[0] = 0xFF;
    patch[1] = 0x25;
    *reinterpret_cast<uint32_t*>(patch + 2) = 0;
    *reinterpret_cast<uint64_t*>(patch + 6) = reinterpret_cast<uint64_t>(hookFn);

    const DWORD curPid = GetCurrentProcessId();
    const DWORD curTid = GetCurrentThreadId();
    const uintptr_t targetStart = reinterpret_cast<uintptr_t>(target);
    const uintptr_t targetEnd = targetStart + 14;

    bool patched = false;
    const char* failReason = "VirtualProtect failed";
    DWORD failErr = 0;

    // Fail-safe thread suspension: enumerate, open, suspend, and verify RIP for EVERY live sibling thread.
    // If any step cannot confirm all sibling threads are safely outside [target, target+14), skip patching.
    for (int attempt = 0; attempt < 5 && !patched; ++attempt) {
        std::vector<HANDLE> threadHandles;
        std::vector<bool> wasSuspended;

        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
        if (snap == INVALID_HANDLE_VALUE) {
            failReason = "thread snapshot failed";
            failErr = GetLastError();
            Sleep(1);
            continue;
        }

        bool enumOk = true;
        THREADENTRY32 te{};
        te.dwSize = sizeof(te);
        if (Thread32First(snap, &te)) {
            do {
                if (te.th32OwnerProcessID == curPid && te.th32ThreadID != curTid) {
                    HANDLE hTh = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_LIMITED_INFORMATION,
                                            FALSE, te.th32ThreadID);
                    if (hTh) {
                        threadHandles.push_back(hTh);
                    } else {
                        DWORD e = GetLastError();
                        if (e != ERROR_INVALID_PARAMETER) {
                            // ERROR_INVALID_PARAMETER means the thread already exited; any other error aborts safely.
                            enumOk = false;
                            failReason = "OpenThread failed";
                            failErr = e;
                            break;
                        }
                    }
                }
            } while (Thread32Next(snap, &te));
        } else {
            enumOk = false;
            failReason = "Thread32First failed";
            failErr = GetLastError();
        }
        CloseHandle(snap);

        if (!enumOk) {
            for (HANDLE h : threadHandles) CloseHandle(h);
            Sleep(1);
            continue;
        }

        wasSuspended.assign(threadHandles.size(), false);

        // No heap allocations or logging while sibling threads are suspended!
        bool safeToPatch = true;
        bool retryable = false;
        for (size_t i = 0; i < threadHandles.size(); ++i) {
            if (SuspendThread(threadHandles[i]) == static_cast<DWORD>(-1)) {
                DWORD ec = STILL_ACTIVE;
                if (GetExitCodeThread(threadHandles[i], &ec) && ec != STILL_ACTIVE) {
                    continue;  // Thread exited cleanly between OpenThread and SuspendThread
                }
                safeToPatch = false;
                retryable = true;
                failReason = "SuspendThread failed";
                failErr = GetLastError();
                break;
            }
            wasSuspended[i] = true;

            CONTEXT ctx{};
            ctx.ContextFlags = CONTEXT_CONTROL;
            if (!GetThreadContext(threadHandles[i], &ctx)) {
                DWORD ec = STILL_ACTIVE;
                if (GetExitCodeThread(threadHandles[i], &ec) && ec != STILL_ACTIVE) {
                    continue;
                }
                safeToPatch = false;
                retryable = true;
                failReason = "GetThreadContext failed";
                failErr = GetLastError();
                break;
            }

            uintptr_t rip = static_cast<uintptr_t>(ctx.Rip);
            if (rip >= targetStart && rip < targetEnd) {
                safeToPatch = false;
                retryable = true;
                failReason = "thread RIP in prologue";
                failErr = 0;
                break;
            }
        }

        bool mismatchDuringPatch = false;
        if (safeToPatch) {
            if (std::memcmp(target, expected, 14) == 0) {
                DWORD oldProt = 0;
                if (VirtualProtect(target, 14, PAGE_EXECUTE_READWRITE, &oldProt)) {
                    *outOrig = tramp;
                    std::memcpy(target, patch, 14);
                    DWORD dummy = 0;
                    VirtualProtect(target, 14, oldProt, &dummy);
                    FlushInstructionCache(GetCurrentProcess(), target, 14);
                    patched = true;
                } else {
                    failReason = "VirtualProtect failed";
                    failErr = GetLastError();
                }
            } else {
                mismatchDuringPatch = true;
                failReason = "prologue changed";
                failErr = 0;
            }
        }

        for (size_t i = 0; i < threadHandles.size(); ++i) {
            if (wasSuspended[i]) ResumeThread(threadHandles[i]);
            CloseHandle(threadHandles[i]);
        }

        if (mismatchDuringPatch) break;
        if (!patched && retryable) {
            Sleep(1);
        } else if (!patched) {
            break;
        }
    }

    if (!patched) {
        VirtualFree(tramp, 0, MEM_RELEASE);
        logMsg("Skipped inline hook for %s at %p (%s, err=%lu)", name, target, failReason, failErr);
        return false;
    }

    logMsg("Hooked %s at %p", name, target);
    return true;
}

static void tryHookNvApi() {
    HMODULE nv = GetModuleHandleA("nvapi64.dll");
    if (!nv) nv = LoadLibraryA("nvapi64.dll");
    if (!nv) return;
    auto qi = reinterpret_cast<PFN_nvapi_QueryInterface>(GetProcAddress(nv, "nvapi_QueryInterface"));
    if (!qi) return;

    static const uint8_t kPrologueHdr[14] = {
        0x48, 0x89, 0x5C, 0x24, 0x18,
        0x48, 0x89, 0x74, 0x24, 0x20,
        0x55, 0x57, 0x41, 0x56
    };
    static const uint8_t kPrologueSetOut[14] = {
        0x48, 0x89, 0x5C, 0x24, 0x18,
        0x55, 0x56, 0x57,
        0x41, 0x54, 0x41, 0x55, 0x41, 0x56
    };
    static const uint8_t kPrologueGetOut[14] = {
        0x48, 0x89, 0x5C, 0x24, 0x18,
        0x48, 0x89, 0x74, 0x24, 0x20,
        0x55, 0x57, 0x41, 0x54
    };
    static const uint8_t kPrologue473B[14] = {
        0x48, 0x89, 0x5C, 0x24, 0x10,
        0x48, 0x89, 0x74, 0x24, 0x18,
        0x55, 0x57, 0x41, 0x54
    };

    installInlineHook14(qi(0x351DA224), kPrologueHdr,
                        reinterpret_cast<void*>(&Hook_NvAPI_Disp_HdrColorControl),
                        reinterpret_cast<void**>(&g_origNvHdrCtrl),
                        "NvAPI_Disp_HdrColorControl");

    installInlineHook14(qi(0x84F2A8DF), kPrologueHdr,
                        reinterpret_cast<void*>(&Hook_NvAPI_Disp_GetHdrCapabilities),
                        reinterpret_cast<void**>(&g_origNvGetHdrCaps),
                        "NvAPI_Disp_GetHdrCapabilities");

    installInlineHook14(qi(0x98E7661A), kPrologueSetOut,
                        reinterpret_cast<void*>(&Hook_NvAPI_Disp_SetOutputMode),
                        reinterpret_cast<void**>(&g_origNvSetOutputMode),
                        "NvAPI_Disp_SetOutputMode");

    installInlineHook14(qi(0x81FED88D), kPrologueGetOut,
                        reinterpret_cast<void*>(&Hook_NvAPI_Disp_GetOutputMode),
                        reinterpret_cast<void**>(&g_origNvGetOutputMode),
                        "NvAPI_Disp_GetOutputMode");

    installInlineHook14(qi(0xCEEDC85B), kPrologueSetOut,
                        reinterpret_cast<void*>(&Hook_NvTrace_CEEDC85B),
                        reinterpret_cast<void**>(&g_origNvCEEDC85B),
                        "NvAPI_Disp_GetSourceColorSpace");

    installInlineHook14(qi(0x473B6CAF), kPrologue473B,
                        reinterpret_cast<void*>(&Hook_NvTrace_473B6CAF),
                        reinterpret_cast<void**>(&g_origNv473B6CAF),
                        "NvAPI_Disp_SetSourceColorSpace");

    installInlineHook14(qi(0x905EB63B), kPrologue473B,
                        reinterpret_cast<void*>(&Hook_NvTrace_905EB63B),
                        reinterpret_cast<void**>(&g_origNv905EB63B),
                        "NvAPI_Disp_SetSourceHdrMetadata");
}

// ============================================================================
// Init
// ============================================================================

static void installDxgiHooks() {
    tls_inInternal = true;

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = g_selfModule ? g_selfModule : GetModuleHandleW(nullptr);
    wc.lpszClassName = L"DvHookDummyWndClass3";
    RegisterClassExW(&wc);

    HWND dummyHwnd = CreateWindowExW(
        0, wc.lpszClassName, L"", WS_OVERLAPPEDWINDOW,
        0, 0, 64, 64, nullptr, nullptr, wc.hInstance, nullptr);
    if (!dummyHwnd) {
        tls_inInternal = false;
        return;
    }

    ComPtr<IDXGIFactory4> factory;
    if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
        patchFactoryVTable(factory.Get(), "IDXGIFactory4");

        ComPtr<IDXGIFactory6> factory6;
        if (SUCCEEDED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory6)))) {
            patchFactoryVTable(factory6.Get(), "IDXGIFactory6");
        }

        // D3D11 dummy swapchain
        {
            ComPtr<ID3D11Device> dev11;
            ComPtr<ID3D11DeviceContext> ctx11;
            D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
            if (SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
                                            &fl, 1, D3D11_SDK_VERSION, &dev11, nullptr, &ctx11))) {
                DXGI_SWAP_CHAIN_DESC1 sd{};
                sd.Width = 64; sd.Height = 64;
                sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                sd.SampleDesc.Count = 1;
                sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
                sd.BufferCount = 2;
                sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
                ComPtr<IDXGISwapChain1> sc1;
                if (SUCCEEDED(factory->CreateSwapChainForHwnd(dev11.Get(), dummyHwnd, &sd, nullptr, nullptr, &sc1))) {
                    ComPtr<IDXGISwapChain4> sc4;
                    if (SUCCEEDED(sc1.As(&sc4))) patchSwapChainVTable(sc4.Get(), "D3D11");
                }
            }
        }

        // D3D12 dummy swapchain + CommandQueue vtable hook
        {
            ComPtr<ID3D12Device> dev12;
            if (SUCCEEDED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&dev12)))) {
                D3D12_COMMAND_QUEUE_DESC qd{};
                qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
                ComPtr<ID3D12CommandQueue> q12;
                if (SUCCEEDED(dev12->CreateCommandQueue(&qd, IID_PPV_ARGS(&q12)))) {
                    patchCommandQueueVTable(q12.Get());
                    DXGI_SWAP_CHAIN_DESC1 sd{};
                    sd.Width = 64; sd.Height = 64;
                    sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                    sd.SampleDesc.Count = 1;
                    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
                    sd.BufferCount = 2;
                    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
                    ComPtr<IDXGISwapChain1> sc1;
                    if (SUCCEEDED(factory->CreateSwapChainForHwnd(q12.Get(), dummyHwnd, &sd, nullptr, nullptr, &sc1))) {
                        ComPtr<IDXGISwapChain4> sc4;
                        if (SUCCEEDED(sc1.As(&sc4))) patchSwapChainVTable(sc4.Get(), "D3D12");
                    }
                }
            }
        }
    }

    DestroyWindow(dummyHwnd);
    UnregisterClassW(wc.lpszClassName, wc.hInstance);
    tls_inInternal = false;
}

static void captureLiveDvTemplateAndPeak() {
    // Priority 1: Live desktop template captured by dv_tray.exe in Shared Memory
    if (DvSharedState* s = g_shm.ptr()) {
        if (s->autoTargetPeakNits >= 100.0f && s->autoTargetPeakNits <= 4000.0f) {
            g_autoTargetPeakNits = s->autoTargetPeakNits;
        }
        if (s->hasDvTemplate == 1u && s->dvMastering[0] > 0 && s->dvMastering[10] > 0 && s->dvMastering[11] > 0) {
            {
                std::lock_guard<std::mutex> lk(g_dvTplMutex);
                std::memcpy(g_dvMastering, s->dvMastering, sizeof(g_dvMastering));
            }
            logMsg("DV system template loaded from dv_tray Shared Memory: maxMaster=%u maxCLL=%u maxFALL=%u (autoPeak=%.1f nit)",
                   s->dvMastering[8], s->dvMastering[10], s->dvMastering[11], g_autoTargetPeakNits);
            return;
        }
    }

    // Priority 2: Query NVAPI directly right now (standalone dv_run.exe launch before game touches swapchain)
    HMODULE nv = GetModuleHandleA("nvapi64.dll");
    if (!nv) nv = LoadLibraryA("nvapi64.dll");
    if (nv) {
        auto qi = reinterpret_cast<PFN_nvapi_QueryInterface>(GetProcAddress(nv, "nvapi_QueryInterface"));
        if (qi) {
            using PFN_Init = int32_t(__cdecl*)();
            using PFN_GetPrimary = int32_t(__cdecl*)(uint32_t*);
            auto pInit = reinterpret_cast<PFN_Init>(qi(0x0150E828));
            auto pPrimary = reinterpret_cast<PFN_GetPrimary>(qi(0x1E9D8A31));
            auto pHdrCtrl = reinterpret_cast<PFN_NvAPI_Disp_HdrColorControl>(qi(0x351DA224));
            auto pGetCaps = reinterpret_cast<PFN_NvAPI_Disp_GetHdrCapabilities>(qi(0x84F2A8DF));

            uint32_t dispId = 0;
            if (pInit && pPrimary && pInit() == 0 && pPrimary(&dispId) == 0 && dispId != 0) {
                if (pGetCaps) {
                    NV_HDR_CAPABILITIES_V3_MIN caps{};
                    caps.version = (3u << 16) | static_cast<uint32_t>(sizeof(caps));
                    caps.flags = (1u << 3);  // driverExpandDefaultHdrParameters
                    if (pGetCaps(dispId, &caps) == 0 && caps.desired_content_max_luminance >= 100 &&
                        caps.desired_content_max_luminance <= 4000) {
                        g_autoTargetPeakNits = static_cast<float>(caps.desired_content_max_luminance);
                    }
                }
                if (pHdrCtrl) {
                    NV_HDR_COLOR_DATA_V2_MIN cur{};
                    cur.version = (2u << 16) | static_cast<uint32_t>(sizeof(cur));
                    cur.cmd = 0;  // NV_HDR_CMD_GET
                    if (pHdrCtrl(dispId, &cur) == 0 && cur.hdrMode == 2 &&
                        cur.mastering[0] > 0 && cur.mastering[10] > 0 && cur.mastering[11] > 0) {
                        {
                            std::lock_guard<std::mutex> lk(g_dvTplMutex);
                            std::memcpy(g_dvMastering, cur.mastering, sizeof(g_dvMastering));
                        }
                        logMsg("DV system template auto-captured via NVAPI: maxMaster=%u maxCLL=%u maxFALL=%u (autoPeak=%.1f nit)",
                               cur.mastering[8], cur.mastering[10], cur.mastering[11], g_autoTargetPeakNits);
                        return;
                    }
                }
            }
        }
    }

    // Priority 3: Built-in Windows 11 DV system fallback template (1000 / 1022 / 938)
    logMsg("DV system template using built-in fallback (1000 / 1022 / 938, autoPeak=%.1f nit)", g_autoTargetPeakNits);
}

static std::once_flag g_initOnce;

extern "C" __declspec(dllexport) DWORD WINAPI DvHookInit(LPVOID) {
    std::call_once(g_initOnce, []() {
        char exePath[MAX_PATH]{};
        GetModuleFileNameA(nullptr, exePath, MAX_PATH);
        const char* base = std::strrchr(exePath, '\\');
        std::strncpy(g_exeBaseName, base ? (base + 1) : exePath, sizeof(g_exeBaseName) - 1);
        g_exeBaseName[sizeof(g_exeBaseName) - 1] = '\0';

        g_shm.openOrCreate();
        logMsg("=== DvHookInit in %s ===", exePath);
        captureLiveDvTemplateAndPeak();
        loadConfig();
        if (DvSharedState* s = g_shm.ptr()) {
            g_lastHandledCmdSeq = s->commandSeq;
            g_lastHandledToggleOsdSeq = s->toggleOsdSeq;
            if (s->desiredMode >= 0 && s->desiredMode <= 2) {
                std::lock_guard<std::mutex> lk(g_cfgMutex);
                g_cfg.mode = static_cast<int>(s->desiredMode);
                logMsg("Adopted tray desiredMode=%d (%s)", g_cfg.mode, modeLabel(g_cfg.mode));
            }
        }
        installDxgiHooks();
        tryHookNvApi();
        logMsg("=== DvHookInit complete ===");
    });
    return 0;
}

BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID lpReserved) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_selfModule = hModule;
        DisableThreadLibraryCalls(hModule);
    } else if (reason == DLL_PROCESS_DETACH) {
        if (lpReserved != nullptr) {
            g_processExiting.store(true, std::memory_order_release);
        }
        if (DvSharedState* s = g_shm.ptr()) {
            if (s->activePid == GetCurrentProcessId()) {
                s->activePid = 0;
            }
        }
        std::lock_guard<std::mutex> lk(g_logMutex);
        if (g_logFile) {
            std::fclose(g_logFile);
            g_logFile = nullptr;
        }
    }
    return TRUE;
}
