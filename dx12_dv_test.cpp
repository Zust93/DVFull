#include <windows.h>
#include <mmsystem.h>

#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

// ============================================================================
// Optional NVAPI read-only state probe (to log HDR mode while DX12 runs)
// ============================================================================

namespace nvprobe {
using NvU16 = uint16_t;
using NvU32 = uint32_t;
using NvS32 = int32_t;

#pragma pack(push, 8)
struct HDR_COLOR_DATA_V2 {
    NvU32 version;
    NvU32 cmd;
    NvU32 hdrMode;
    NvU32 static_metadata_descriptor_id;
    NvU16 mastering[12];
    NvU32 hdrColorFormat;
    NvU32 hdrDynamicRange;
    NvU32 hdrBpc;
};
#pragma pack(pop)

using PFN_QI = void*(__cdecl*)(NvU32);
using PFN_Init = NvS32(__cdecl*)();
using PFN_Unload = NvS32(__cdecl*)();
using PFN_GetPrimary = NvS32(__cdecl*)(NvU32*);
using PFN_HdrCtrl = NvS32(__cdecl*)(NvU32, void*);

struct Probe {
    HMODULE dll = nullptr;
    PFN_Unload unload = nullptr;
    PFN_HdrCtrl hdrCtrl = nullptr;
    NvU32 displayId = 0;
    bool ready = false;

    void init() {
        dll = LoadLibraryA("nvapi64.dll");
        if (!dll) return;
        auto qi = reinterpret_cast<PFN_QI>(GetProcAddress(dll, "nvapi_QueryInterface"));
        if (!qi) return;
        auto fnInit = reinterpret_cast<PFN_Init>(qi(0x0150E828));
        unload = reinterpret_cast<PFN_Unload>(qi(0xD22BDD7E));
        auto fnPrimary = reinterpret_cast<PFN_GetPrimary>(qi(0x1E9D8A31));
        hdrCtrl = reinterpret_cast<PFN_HdrCtrl>(qi(0x351DA224));
        if (!fnInit || !fnPrimary || !hdrCtrl) return;
        if (fnInit() != 0) return;
        if (fnPrimary(&displayId) != 0) return;
        ready = true;
    }

    ~Probe() {
        if (ready && unload) unload();
        if (dll) FreeLibrary(dll);
    }

    std::string summary() const {
        if (!ready) return "NVAPI: n/a";
        HDR_COLOR_DATA_V2 d{};
        d.version = static_cast<NvU32>(sizeof(d) | (2u << 16));
        d.cmd = 0;  // GET
        NvS32 st = hdrCtrl(displayId, &d);
        if (st != 0) {
            return "NVAPI GET err=" + std::to_string(st);
        }
        static const char* bpcNames[] = {"DEF", "6b", "8b", "10b", "12b", "16b"};
        const char* bpcStr = (d.hdrBpc < 6) ? bpcNames[d.hdrBpc] : "?";
        std::ostringstream oss;
        oss << "NVAPI mode=" << d.hdrMode
            << " fmt=" << d.hdrColorFormat
            << " range=" << d.hdrDynamicRange
            << " bpc=" << bpcStr
            << " maxMaster=" << d.mastering[8]
            << " maxCLL=" << d.mastering[10];
        return oss.str();
    }
};
}  // namespace nvprobe

// ============================================================================
// Embedded HLSL Shaders (fullscreen triangle, HDR scRGB / PQ test pattern)
// ============================================================================

static const char* kShaderSource = R"HLSL(
cbuffer Params : register(b0)
{
    float timeSec;
    float barPos;        // 0..1 normalized X position of moving bar
    uint  isPQ;          // 0 = scRGB linear (1.0 = 80 nits), 1 = PQ Rec.2020 (0..1)
    uint  pad0;
    float width;
    float height;
    float pad1;
    float pad2;
};

struct VSOut
{
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};

VSOut VSMain(uint vid : SV_VertexID)
{
    VSOut o;
    float2 p = float2((vid << 1) & 2, vid & 2);
    o.pos = float4(p * float2(2.0f, -2.0f) + float2(-1.0f, 1.0f), 0.0f, 1.0f);
    o.uv = p;
    return o;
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

float3 LinearNitsToPQ(float3 nits)
{
    float3 L = saturate(nits / 10000.0f);
    const float m1 = 2610.0f / 16384.0f;
    const float m2 = 2523.0f / 32.0f;
    const float c1 = 3424.0f / 4096.0f;
    const float c2 = 2413.0f / 128.0f;
    const float c3 = 2392.0f / 128.0f;
    float3 Lm1 = pow(max(L, 0.0f), m1);
    return pow((c1 + c2 * Lm1) / (1.0f + c3 * Lm1), m2);
}

float4 PSMain(VSOut i) : SV_Target
{
    float2 uv = i.uv;

    // Dark neutral OLED background (~5 nits) with subtle grid
    float3 nits709 = float3(5.0f, 5.0f, 5.0f);
    float gx = abs(frac(uv.x * 16.0f) - 0.5f);
    float gy = abs(frac(uv.y * 9.0f) - 0.5f);
    if (gx < 0.008f || gy < 0.008f)
    {
        nits709 = float3(16.0f, 16.0f, 16.0f);
    }

    // Top band: HDR luminance patches (80, 200, 350, 500, 1000 nits)
    if (uv.y > 0.08f && uv.y < 0.24f && uv.x > 0.05f && uv.x < 0.95f)
    {
        float t = (uv.x - 0.05f) / 0.90f;
        float lvl = 80.0f;
        if (t < 0.20f)      lvl = 80.0f;
        else if (t < 0.40f) lvl = 200.0f;
        else if (t < 0.60f) lvl = 350.0f;
        else if (t < 0.80f) lvl = 500.0f;
        else                lvl = 1000.0f;
        nits709 = float3(lvl, lvl, lvl);
    }

    // Middle-upper band: Smooth HDR ramp 0..1000 nits (checks banding / EOTF / clipping)
    if (uv.y > 0.28f && uv.y < 0.38f && uv.x > 0.05f && uv.x < 0.95f)
    {
        float t = saturate((uv.x - 0.05f) / 0.90f);
        float lvl = pow(t, 2.2f) * 1000.0f;
        nits709 = float3(lvl, lvl, lvl);
    }

    // Lower band: Saturated RGB/CMY color bars at 250 nits (checks DV/HDR10 color correctness)
    if (uv.y > 0.72f && uv.y < 0.88f && uv.x > 0.05f && uv.x < 0.95f)
    {
        float t = (uv.x - 0.05f) / 0.90f;
        float3 col = float3(1.0f, 1.0f, 1.0f);
        if (t < 1.0f / 6.0f)      col = float3(1.0f, 0.0f, 0.0f);
        else if (t < 2.0f / 6.0f) col = float3(0.0f, 1.0f, 0.0f);
        else if (t < 3.0f / 6.0f) col = float3(0.0f, 0.0f, 1.0f);
        else if (t < 4.0f / 6.0f) col = float3(0.0f, 1.0f, 1.0f);
        else if (t < 5.0f / 6.0f) col = float3(1.0f, 0.0f, 1.0f);
        else                      col = float3(1.0f, 1.0f, 0.0f);
        nits709 = col * 250.0f;
    }

    // Center motion band: Smooth sweeping HDR bar to visually verify VRR/G-Sync & tearing
    if (uv.y > 0.42f && uv.y < 0.68f)
    {
        float dist = abs(uv.x - barPos);
        if (dist < 0.015f)
        {
            nits709 = float3(450.0f, 450.0f, 450.0f);
        }
        else if (dist < 0.022f)
        {
            nits709 = float3(80.0f, 160.0f, 400.0f);
        }
    }

    if (isPQ != 0)
    {
        float3 nits2020 = Linear709To2020(nits709);
        return float4(LinearNitsToPQ(nits2020), 1.0f);
    }
    else
    {
        // scRGB: linear Rec.709 where 1.0 = 80 nits
        return float4(nits709 / 80.0f, 1.0f);
    }
}
)HLSL";

struct ShaderParams {
    float timeSec;
    float barPos;
    uint32_t isPQ;
    uint32_t pad0;
    float width;
    float height;
    float pad1;
    float pad2;
};

// ============================================================================
// Options & Frame Pacing Modes
// ============================================================================

enum class FpsMode {
    Sweep,   // Smooth sine wave 70..170 FPS (ideal to watch monitor Hz counter!)
    Fixed75,
    Fixed120,
    Fixed165,
    Uncapped
};

struct AppOptions {
    bool usePQ = false;          // false = scRGB R16G16B16A16_FLOAT (default)
    bool useTearing = true;      // ALLOW_TEARING flag (default true)
    bool vsync = false;          // SyncInterval 0 vs 1
    bool setHdrMeta = false;     // Control test: call SetHDRMetaData(ST2086)
    bool topmost = false;        // Optional WS_EX_TOPMOST
    bool windowed = false;       // Optional non-fullscreen 1280x720 window
    uint32_t bufferCount = 3;
    FpsMode fpsMode = FpsMode::Sweep;
    double durationSec = 0.0;    // 0 = run until ESC/Q
};

static bool g_running = true;
static AppOptions g_opts{};

static const char* fpsModeName(FpsMode m) {
    switch (m) {
        case FpsMode::Sweep: return "SWEEP 70-170 FPS";
        case FpsMode::Fixed75: return "FIXED 75 FPS";
        case FpsMode::Fixed120: return "FIXED 120 FPS";
        case FpsMode::Fixed165: return "FIXED 165 FPS";
        case FpsMode::Uncapped: return "UNCAPPED";
    }
    return "?";
}

static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_CLOSE:
        case WM_DESTROY:
            g_running = false;
            PostQuitMessage(0);
            return 0;
        case WM_KEYDOWN:
            switch (wp) {
                case VK_ESCAPE:
                case 'Q':
                    g_running = false;
                    PostQuitMessage(0);
                    return 0;
                case '1':
                    g_opts.fpsMode = FpsMode::Fixed75;
                    std::cout << "[KEY] FPS mode -> " << fpsModeName(g_opts.fpsMode) << "\n";
                    return 0;
                case '2':
                    g_opts.fpsMode = FpsMode::Fixed120;
                    std::cout << "[KEY] FPS mode -> " << fpsModeName(g_opts.fpsMode) << "\n";
                    return 0;
                case '3':
                    g_opts.fpsMode = FpsMode::Fixed165;
                    std::cout << "[KEY] FPS mode -> " << fpsModeName(g_opts.fpsMode) << "\n";
                    return 0;
                case '4':
                    g_opts.fpsMode = FpsMode::Sweep;
                    std::cout << "[KEY] FPS mode -> " << fpsModeName(g_opts.fpsMode) << "\n";
                    return 0;
                case '5':
                    g_opts.fpsMode = FpsMode::Uncapped;
                    std::cout << "[KEY] FPS mode -> " << fpsModeName(g_opts.fpsMode) << "\n";
                    return 0;
                case 'V':
                    g_opts.vsync = !g_opts.vsync;
                    std::cout << "[KEY] VSync -> " << (g_opts.vsync ? "ON (SyncInterval=1)" : "OFF (SyncInterval=0)") << "\n";
                    return 0;
                default:
                    break;
            }
            break;
        default:
            break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static void checkHr(HRESULT hr, const char* what) {
    if (FAILED(hr)) {
        std::cerr << "[ERROR] " << what << " failed with HRESULT 0x"
                  << std::hex << std::uppercase << static_cast<uint32_t>(hr) << std::dec << "\n";
        std::exit(1);
    }
}

static void printUsage(const char* exe) {
    std::cout
        << "dx12_dv_test - Stage 2 DX12 Borderless scRGB / Independent Flip DV + G-Sync Test\n\n"
        << "Usage: " << exe << " [options]\n\n"
        << "Default configuration (recommended first test):\n"
        << "  Borderless fullscreen on primary monitor\n"
        << "  DXGI_FORMAT_R16G16B16A16_FLOAT + DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709 (scRGB)\n"
        << "  DXGI_SWAP_EFFECT_FLIP_DISCARD + DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING\n"
        << "  NO SetHDRMetaData calls\n"
        << "  Smooth FPS sweep 70..170 FPS to verify hardware G-Sync Hz counter\n\n"
        << "Options:\n"
        << "  --pq             Use R10G10B10A2_UNORM + RGB_FULL_G2084_NONE_P2020 instead of scRGB\n"
        << "  --with-metadata  Control test: call IDXGISwapChain4::SetHDRMetaData(HDR10 ST2086)\n"
        << "  --no-tearing     Create swapchain WITHOUT DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING\n"
        << "  --vsync          Start with SyncInterval=1 instead of 0\n"
        << "  --buffers <2|3>  Swapchain buffer count (default 3)\n"
        << "  --fps <mode>     sweep | 75 | 120 | 165 | uncapped (default: sweep)\n"
        << "  --topmost        Use WS_EX_TOPMOST on borderless window\n"
        << "  --windowed       1280x720 borderless window (for sanity check)\n"
        << "  --seconds <N>    Auto-exit after N seconds (default 0 = until ESC/Q)\n\n"
        << "Runtime Hotkeys (while window is focused):\n"
        << "  1 = 75 FPS | 2 = 120 FPS | 3 = 165 FPS | 4 = Sweep 70..170 FPS | 5 = Uncapped\n"
        << "  V = Toggle VSync (SyncInterval 0 <-> 1) | ESC / Q = Exit\n";
}

int main(int argc, char* argv[]) {
    SetConsoleOutputCP(CP_UTF8);
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "-h" || a == "--help") {
            printUsage(argv[0]);
            return 0;
        } else if (a == "--pq") {
            g_opts.usePQ = true;
        } else if (a == "--with-metadata") {
            g_opts.setHdrMeta = true;
        } else if (a == "--no-tearing") {
            g_opts.useTearing = false;
        } else if (a == "--vsync") {
            g_opts.vsync = true;
        } else if (a == "--topmost") {
            g_opts.topmost = true;
        } else if (a == "--windowed") {
            g_opts.windowed = true;
        } else if (a == "--buffers" && i + 1 < argc) {
            int b = std::atoi(argv[++i]);
            if (b < 2 || b > 4) {
                std::cerr << "[ERROR] --buffers must be 2..4\n";
                return 1;
            }
            g_opts.bufferCount = static_cast<uint32_t>(b);
        } else if (a == "--fps" && i + 1 < argc) {
            std::string m = argv[++i];
            if (m == "sweep") g_opts.fpsMode = FpsMode::Sweep;
            else if (m == "75") g_opts.fpsMode = FpsMode::Fixed75;
            else if (m == "120") g_opts.fpsMode = FpsMode::Fixed120;
            else if (m == "165") g_opts.fpsMode = FpsMode::Fixed165;
            else if (m == "uncapped") g_opts.fpsMode = FpsMode::Uncapped;
            else {
                std::cerr << "[ERROR] Unknown --fps mode: " << m << "\n";
                return 1;
            }
        } else if (a == "--seconds" && i + 1 < argc) {
            g_opts.durationSec = std::atof(argv[++i]);
        } else {
            std::cerr << "[ERROR] Unknown option: " << a << "\n";
            return 1;
        }
    }

    nvprobe::Probe nv;
    nv.init();

    // Determine primary monitor bounds
    POINT origin{0, 0};
    HMONITOR hmon = MonitorFromPoint(origin, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(hmon, &mi);

    int winX = mi.rcMonitor.left;
    int winY = mi.rcMonitor.top;
    int winW = mi.rcMonitor.right - mi.rcMonitor.left;
    int winH = mi.rcMonitor.bottom - mi.rcMonitor.top;
    if (g_opts.windowed) {
        winW = 1280;
        winH = 720;
        winX += 100;
        winY += 100;
    }

    std::cout << "=== DX12 Dolby Vision / Independent Flip + G-Sync Test ===\n";
    std::cout << "Window rect    : " << winW << "x" << winH << " at (" << winX << "," << winY << ")"
              << (g_opts.windowed ? " [WINDOWED]" : " [BORDERLESS FULLSCREEN]") << "\n";
    std::cout << "Format/Space   : "
              << (g_opts.usePQ
                      ? "R10G10B10A2_UNORM + RGB_FULL_G2084_NONE_P2020 (PQ HDR10)"
                      : "R16G16B16A16_FLOAT + RGB_FULL_G10_NONE_P709 (scRGB)")
              << "\n";
    std::cout << "SwapEffect     : FLIP_DISCARD, Buffers=" << g_opts.bufferCount
              << ", ALLOW_TEARING=" << (g_opts.useTearing ? "YES" : "NO")
              << ", VSync=" << (g_opts.vsync ? "ON" : "OFF") << "\n";
    std::cout << "SetHDRMetaData : " << (g_opts.setHdrMeta ? "YES (ST2086 control test)" : "NO (omitted)") << "\n";
    std::cout << "FPS Pacing     : " << fpsModeName(g_opts.fpsMode) << "\n";
    std::cout << "Initial " << nv.summary() << "\n";
    std::cout << "Hotkeys        : 1=75 | 2=120 | 3=165 | 4=Sweep | 5=Uncapped | V=VSync | ESC/Q=Quit\n\n";

    // Create borderless popup window
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = WndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512)); // IDC_ARROW
    wc.lpszClassName = L"DX12DvTestWndClass";
    RegisterClassExW(&wc);

    DWORD exStyle = g_opts.topmost ? WS_EX_TOPMOST : 0;
    HWND hwnd = CreateWindowExW(
        exStyle,
        wc.lpszClassName,
        L"DX12 DV Independent Flip Test",
        WS_POPUP | WS_VISIBLE,
        winX, winY, winW, winH,
        nullptr, nullptr, wc.hInstance, nullptr);
    if (!hwnd) {
        std::cerr << "[ERROR] CreateWindowExW failed: " << GetLastError() << "\n";
        return 1;
    }

    ShowWindow(hwnd, SW_SHOW);
    SetForegroundWindow(hwnd);
    SetFocus(hwnd);

    // DXGI Factory + Tearing capability check
    ComPtr<IDXGIFactory6> factory;
    checkHr(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)), "CreateDXGIFactory2");

    BOOL tearingSupported = FALSE;
    ComPtr<IDXGIFactory5> factory5;
    if (SUCCEEDED(factory.As(&factory5))) {
        factory5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING,
                                      &tearingSupported, sizeof(tearingSupported));
    }
    const bool allowTearingActive = g_opts.useTearing && (tearingSupported == TRUE);
    std::cout << "DXGI Tearing   : supported=" << (tearingSupported ? "YES" : "NO")
              << ", active=" << (allowTearingActive ? "YES" : "NO") << "\n";

    // Pick high-performance GPU adapter
    ComPtr<IDXGIAdapter1> adapter;
    checkHr(factory->EnumAdapterByGpuPreference(
                0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter)),
            "EnumAdapterByGpuPreference");

    DXGI_ADAPTER_DESC1 adesc{};
    adapter->GetDesc1(&adesc);
    char adapterName[256]{};
    WideCharToMultiByte(CP_UTF8, 0, adesc.Description, -1, adapterName, sizeof(adapterName), nullptr, nullptr);
    std::cout << "GPU Adapter    : " << adapterName << "\n";

    // Log primary output DXGI_OUTPUT_DESC1 (Windows Advanced Color / HDR state)
    ComPtr<IDXGIOutput> output;
    if (SUCCEEDED(adapter->EnumOutputs(0, &output))) {
        ComPtr<IDXGIOutput6> output6;
        if (SUCCEEDED(output.As(&output6))) {
            DXGI_OUTPUT_DESC1 od{};
            if (SUCCEEDED(output6->GetDesc1(&od))) {
                std::cout << "DXGI Output0   : ColorSpace=" << od.ColorSpace
                          << ", BPC=" << od.BitsPerColor
                          << ", MinLum=" << od.MinLuminance
                          << ", MaxLum=" << od.MaxLuminance
                          << ", MaxFullFrameLum=" << od.MaxFullFrameLuminance << "\n";
            }
        }
    }

    // Create D3D12 Device & Command Queue
    ComPtr<ID3D12Device> device;
    checkHr(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device)),
            "D3D12CreateDevice");

    D3D12_COMMAND_QUEUE_DESC qdesc{};
    qdesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ComPtr<ID3D12CommandQueue> cmdQueue;
    checkHr(device->CreateCommandQueue(&qdesc, IID_PPV_ARGS(&cmdQueue)), "CreateCommandQueue");

    // Create SwapChain
    const DXGI_FORMAT swapFormat =
        g_opts.usePQ ? DXGI_FORMAT_R10G10B10A2_UNORM : DXGI_FORMAT_R16G16B16A16_FLOAT;
    const DXGI_COLOR_SPACE_TYPE swapColorSpace =
        g_opts.usePQ ? DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 : DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709;

    DXGI_SWAP_CHAIN_DESC1 scDesc{};
    scDesc.Width = static_cast<UINT>(winW);
    scDesc.Height = static_cast<UINT>(winH);
    scDesc.Format = swapFormat;
    scDesc.SampleDesc.Count = 1;
    scDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scDesc.BufferCount = g_opts.bufferCount;
    scDesc.Scaling = DXGI_SCALING_NONE;
    scDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    scDesc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    scDesc.Flags = allowTearingActive ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0;

    ComPtr<IDXGISwapChain1> sc1;
    checkHr(factory->CreateSwapChainForHwnd(cmdQueue.Get(), hwnd, &scDesc, nullptr, nullptr, &sc1),
            "CreateSwapChainForHwnd");
    factory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);

    ComPtr<IDXGISwapChain4> swapChain;
    checkHr(sc1.As(&swapChain), "QueryInterface IDXGISwapChain4");

    UINT csSupport = 0;
    checkHr(swapChain->CheckColorSpaceSupport(swapColorSpace, &csSupport), "CheckColorSpaceSupport");
    std::cout << "ColorSpaceSup  : 0x" << std::hex << csSupport << std::dec
              << " (PRESENT=" << ((csSupport & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT) ? "YES" : "NO")
              << ")\n";
    checkHr(swapChain->SetColorSpace1(swapColorSpace), "SetColorSpace1");

    if (g_opts.setHdrMeta) {
        DXGI_HDR_METADATA_HDR10 meta{};
        // BT.2020 primaries & D65 in 0.00002 units
        meta.RedPrimary[0] = 35400; meta.RedPrimary[1] = 14600;
        meta.GreenPrimary[0] = 8500; meta.GreenPrimary[1] = 39850;
        meta.BluePrimary[0] = 6550; meta.BluePrimary[1] = 2300;
        meta.WhitePoint[0] = 15635; meta.WhitePoint[1] = 16450;
        meta.MaxMasteringLuminance = 1000 * 10000;
        meta.MinMasteringLuminance = 0;
        meta.MaxContentLightLevel = 1000;
        meta.MaxFrameAverageLightLevel = 400;
        HRESULT hrMeta = swapChain->SetHDRMetaData(DXGI_HDR_METADATA_TYPE_HDR10, sizeof(meta), &meta);
        std::cout << "SetHDRMetaData : HRESULT=0x" << std::hex << static_cast<uint32_t>(hrMeta) << std::dec << "\n";
    }

    // RTV Descriptor Heap & Backbuffers
    D3D12_DESCRIPTOR_HEAP_DESC rtvHeapDesc{};
    rtvHeapDesc.NumDescriptors = g_opts.bufferCount;
    rtvHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    ComPtr<ID3D12DescriptorHeap> rtvHeap;
    checkHr(device->CreateDescriptorHeap(&rtvHeapDesc, IID_PPV_ARGS(&rtvHeap)), "CreateDescriptorHeap");
    const UINT rtvStride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);

    std::vector<ComPtr<ID3D12Resource>> backBuffers(g_opts.bufferCount);
    std::vector<ComPtr<ID3D12CommandAllocator>> cmdAllocs(g_opts.bufferCount);
    std::vector<uint64_t> fenceValues(g_opts.bufferCount, 0);

    D3D12_CPU_DESCRIPTOR_HANDLE rtvHandle = rtvHeap->GetCPUDescriptorHandleForHeapStart();
    for (uint32_t i = 0; i < g_opts.bufferCount; ++i) {
        checkHr(swapChain->GetBuffer(i, IID_PPV_ARGS(&backBuffers[i])), "GetBuffer");
        device->CreateRenderTargetView(backBuffers[i].Get(), nullptr, rtvHandle);
        rtvHandle.ptr += rtvStride;
        checkHr(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&cmdAllocs[i])),
                "CreateCommandAllocator");
    }

    ComPtr<ID3D12GraphicsCommandList> cmdList;
    checkHr(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, cmdAllocs[0].Get(),
                                      nullptr, IID_PPV_ARGS(&cmdList)),
            "CreateCommandList");
    checkHr(cmdList->Close(), "Close initial cmdList");

    // Compile embedded shaders
    ComPtr<ID3DBlob> vsBlob, psBlob, errBlob;
    HRESULT hrVS = D3DCompile(kShaderSource, std::strlen(kShaderSource), "dv_test.hlsl",
                              nullptr, nullptr, "VSMain", "vs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3,
                              0, &vsBlob, &errBlob);
    if (FAILED(hrVS)) {
        if (errBlob) std::cerr << "[VS ERROR]\n" << static_cast<const char*>(errBlob->GetBufferPointer()) << "\n";
        checkHr(hrVS, "D3DCompile VS");
    }
    errBlob.Reset();
    HRESULT hrPS = D3DCompile(kShaderSource, std::strlen(kShaderSource), "dv_test.hlsl",
                              nullptr, nullptr, "PSMain", "ps_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3,
                              0, &psBlob, &errBlob);
    if (FAILED(hrPS)) {
        if (errBlob) std::cerr << "[PS ERROR]\n" << static_cast<const char*>(errBlob->GetBufferPointer()) << "\n";
        checkHr(hrPS, "D3DCompile PS");
    }

    // Root Signature (single root constant block: 8 x 32-bit values in b0)
    D3D12_ROOT_PARAMETER rp{};
    rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    rp.Constants.ShaderRegister = 0;
    rp.Constants.RegisterSpace = 0;
    rp.Constants.Num32BitValues = sizeof(ShaderParams) / 4;
    rp.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

    D3D12_ROOT_SIGNATURE_DESC rsDesc{};
    rsDesc.NumParameters = 1;
    rsDesc.pParameters = &rp;
    rsDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;

    ComPtr<ID3DBlob> rsBlob;
    errBlob.Reset();
    checkHr(D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &rsBlob, &errBlob),
            "D3D12SerializeRootSignature");
    ComPtr<ID3D12RootSignature> rootSig;
    checkHr(device->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(),
                                        IID_PPV_ARGS(&rootSig)),
            "CreateRootSignature");

    // Graphics PSO
    D3D12_GRAPHICS_PIPELINE_STATE_DESC psoDesc{};
    psoDesc.pRootSignature = rootSig.Get();
    psoDesc.VS = {vsBlob->GetBufferPointer(), vsBlob->GetBufferSize()};
    psoDesc.PS = {psBlob->GetBufferPointer(), psBlob->GetBufferSize()};
    psoDesc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    psoDesc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    psoDesc.RasterizerState.DepthClipEnable = TRUE;
    psoDesc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    psoDesc.SampleMask = UINT_MAX;
    psoDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    psoDesc.NumRenderTargets = 1;
    psoDesc.RTVFormats[0] = swapFormat;
    psoDesc.SampleDesc.Count = 1;

    ComPtr<ID3D12PipelineState> pso;
    checkHr(device->CreateGraphicsPipelineState(&psoDesc, IID_PPV_ARGS(&pso)), "CreateGraphicsPipelineState");

    // Fence for GPU sync
    ComPtr<ID3D12Fence> fence;
    checkHr(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "CreateFence");
    HANDLE fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    uint64_t nextFenceValue = 1;

    // High-resolution timer
    timeBeginPeriod(1);
    LARGE_INTEGER qpcFreq{}, qpcStart{}, qpcLastStat{}, qpcNextTarget{};
    QueryPerformanceFrequency(&qpcFreq);
    QueryPerformanceCounter(&qpcStart);
    qpcLastStat = qpcStart;
    qpcNextTarget = qpcStart;
    const double invFreq = 1.0 / static_cast<double>(qpcFreq.QuadPart);

    uint64_t statFrames = 0;
    uint32_t frameIdx = swapChain->GetCurrentBackBufferIndex();
    std::cout << "\nRunning... Check monitor OSD (DV vs HDR10 + dynamic Hz counter).\n";

    while (g_running) {
        MSG msg{};
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) {
                g_running = false;
                break;
            }
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (!g_running) break;

        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        const double elapsed = static_cast<double>(now.QuadPart - qpcStart.QuadPart) * invFreq;
        if (g_opts.durationSec > 0.0 && elapsed >= g_opts.durationSec) {
            break;
        }

        // Wait if this backbuffer is still in flight on GPU
        if (fence->GetCompletedValue() < fenceValues[frameIdx]) {
            checkHr(fence->SetEventOnCompletion(fenceValues[frameIdx], fenceEvent), "SetEventOnCompletion");
            WaitForSingleObject(fenceEvent, INFINITE);
        }

        // Record commands
        checkHr(cmdAllocs[frameIdx]->Reset(), "CommandAllocator::Reset");
        checkHr(cmdList->Reset(cmdAllocs[frameIdx].Get(), pso.Get()), "CommandList::Reset");

        D3D12_RESOURCE_BARRIER toRT{};
        toRT.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        toRT.Transition.pResource = backBuffers[frameIdx].Get();
        toRT.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
        toRT.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
        toRT.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        cmdList->ResourceBarrier(1, &toRT);

        D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtvHeap->GetCPUDescriptorHandleForHeapStart();
        rtv.ptr += static_cast<SIZE_T>(frameIdx) * rtvStride;
        cmdList->OMSetRenderTargets(1, &rtv, FALSE, nullptr);

        D3D12_VIEWPORT vp{0.0f, 0.0f, static_cast<float>(winW), static_cast<float>(winH), 0.0f, 1.0f};
        D3D12_RECT scissor{0, 0, winW, winH};
        cmdList->RSSetViewports(1, &vp);
        cmdList->RSSetScissorRects(1, &scissor);

        ShaderParams params{};
        params.timeSec = static_cast<float>(elapsed);
        // Smooth ping-pong horizontal bar (period ~2.5s)
        params.barPos = 0.08f + 0.84f * (0.5f + 0.5f * std::sin(static_cast<float>(elapsed) * 2.5f));
        params.isPQ = g_opts.usePQ ? 1u : 0u;
        params.width = static_cast<float>(winW);
        params.height = static_cast<float>(winH);

        cmdList->SetGraphicsRootSignature(rootSig.Get());
        cmdList->SetGraphicsRoot32BitConstants(0, sizeof(params) / 4, &params, 0);
        cmdList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        cmdList->DrawInstanced(3, 1, 0, 0);

        D3D12_RESOURCE_BARRIER toPresent = toRT;
        toPresent.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        toPresent.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
        cmdList->ResourceBarrier(1, &toPresent);

        checkHr(cmdList->Close(), "CommandList::Close");
        ID3D12CommandList* lists[] = {cmdList.Get()};
        cmdQueue->ExecuteCommandLists(1, lists);

        // Compute target FPS for VRR pacing
        double targetFps = 0.0;
        switch (g_opts.fpsMode) {
            case FpsMode::Sweep:
                // Smoothly oscillate between 70 and 170 FPS (8-second cycle)
                targetFps = 120.0 + 50.0 * std::sin(elapsed * (2.0 * 3.14159265358979323846 / 8.0));
                break;
            case FpsMode::Fixed75: targetFps = 75.0; break;
            case FpsMode::Fixed120: targetFps = 120.0; break;
            case FpsMode::Fixed165: targetFps = 165.0; break;
            case FpsMode::Uncapped: targetFps = 0.0; break;
        }

        if (targetFps > 0.0 && !g_opts.vsync) {
            const int64_t frameTicks = static_cast<int64_t>(static_cast<double>(qpcFreq.QuadPart) / targetFps);
            LARGE_INTEGER cur{};
            QueryPerformanceCounter(&cur);
            if (cur.QuadPart > qpcNextTarget.QuadPart + frameTicks * 2) {
                qpcNextTarget.QuadPart = cur.QuadPart;
            }
            qpcNextTarget.QuadPart += frameTicks;

            for (;;) {
                QueryPerformanceCounter(&cur);
                int64_t rem = qpcNextTarget.QuadPart - cur.QuadPart;
                if (rem <= 0) break;
                double remMs = static_cast<double>(rem) * invFreq * 1000.0;
                if (remMs > 2.0) {
                    Sleep(1);
                } else {
                    YieldProcessor();
                }
            }
        }

        const UINT syncInterval = g_opts.vsync ? 1u : 0u;
        const UINT presentFlags = (!g_opts.vsync && allowTearingActive) ? DXGI_PRESENT_ALLOW_TEARING : 0u;
        checkHr(swapChain->Present(syncInterval, presentFlags), "SwapChain::Present");

        fenceValues[frameIdx] = nextFenceValue;
        checkHr(cmdQueue->Signal(fence.Get(), nextFenceValue), "CommandQueue::Signal");
        ++nextFenceValue;
        frameIdx = swapChain->GetCurrentBackBufferIndex();
        ++statFrames;

        // Print 1-second telemetry line
        LARGE_INTEGER statNow{};
        QueryPerformanceCounter(&statNow);
        const double statDt = static_cast<double>(statNow.QuadPart - qpcLastStat.QuadPart) * invFreq;
        if (statDt >= 1.0) {
            const double actualFps = static_cast<double>(statFrames) / statDt;
            std::cout << std::fixed << std::setprecision(1)
                      << "[t=" << std::setw(5) << elapsed << "s] "
                      << "FPS=" << std::setw(6) << actualFps
                      << " (target=" << (targetFps > 0.0 ? std::to_string(static_cast<int>(targetFps + 0.5)) : "max")
                      << ") | Sync=" << syncInterval
                      << " | Tearing=" << ((presentFlags & DXGI_PRESENT_ALLOW_TEARING) ? "ON" : "OFF")
                      << " | " << nv.summary() << "\n";
            std::cout.flush();
            statFrames = 0;
            qpcLastStat = statNow;
        }
    }

    // Drain GPU before shutdown
    const uint64_t finalFence = nextFenceValue++;
    cmdQueue->Signal(fence.Get(), finalFence);
    if (fence->GetCompletedValue() < finalFence) {
        fence->SetEventOnCompletion(finalFence, fenceEvent);
        WaitForSingleObject(fenceEvent, INFINITE);
    }
    CloseHandle(fenceEvent);
    timeEndPeriod(1);
    DestroyWindow(hwnd);

    std::cout << "Exited cleanly.\n";
    return 0;
}
