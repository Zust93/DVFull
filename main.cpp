#include <windows.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

// ============================================================================
// Minimal NVAPI definitions (no external NVAPI SDK required)
// Dynamic resolution via nvapi64.dll!nvapi_QueryInterface
// ============================================================================

using NvU8 = uint8_t;
using NvU16 = uint16_t;
using NvU32 = uint32_t;
using NvS32 = int32_t;
using NvAPI_Status = NvS32;

constexpr NvU32 NVAPI_SHORT_STRING_MAX = 64;
using NvAPI_ShortString = char[NVAPI_SHORT_STRING_MAX];

struct NvDisplayHandle__;
using NvDisplayHandle = NvDisplayHandle__*;

constexpr NvAPI_Status NVAPI_OK = 0;
constexpr NvAPI_Status NVAPI_ERROR = -1;
constexpr NvAPI_Status NVAPI_END_ENUMERATION = -7;
constexpr NvAPI_Status NVAPI_INCOMPATIBLE_STRUCT_VERSION = -9;

#define MAKE_NVAPI_VERSION(typeName, ver) (NvU32)(sizeof(typeName) | ((ver) << 16))

#pragma pack(push, 8)

enum NV_HDR_CMD : NvU32 {
    NV_HDR_CMD_GET = 0,
    NV_HDR_CMD_SET = 1
};

enum NV_HDR_MODE : NvU32 {
    NV_HDR_MODE_OFF = 0,
    NV_HDR_MODE_UHDA = 2,
    NV_HDR_MODE_EDR = 3,
    NV_HDR_MODE_SDR = 4,
    NV_HDR_MODE_UHDA_PASSTHROUGH = 5,
    NV_HDR_MODE_UHDA_NB = 6,
    NV_HDR_MODE_DOLBY_VISION = 7
};

enum NV_STATIC_METADATA_DESCRIPTOR_ID : NvU32 {
    NV_STATIC_METADATA_TYPE_1 = 0
};

enum NV_COLOR_FORMAT : NvU32 {
    NV_COLOR_FORMAT_RGB = 0,
    NV_COLOR_FORMAT_YUV422 = 1,
    NV_COLOR_FORMAT_YUV444 = 2,
    NV_COLOR_FORMAT_YUV420 = 3,
    NV_COLOR_FORMAT_DEFAULT = 0xFE,
    NV_COLOR_FORMAT_AUTO = 0xFF
};

enum NV_DYNAMIC_RANGE : NvU32 {
    NV_DYNAMIC_RANGE_VESA = 0x0,
    NV_DYNAMIC_RANGE_CEA = 0x1,
    NV_DYNAMIC_RANGE_AUTO = 0xFF
};

enum NV_BPC : NvU32 {
    NV_BPC_DEFAULT = 0,
    NV_BPC_6 = 1,
    NV_BPC_8 = 2,
    NV_BPC_10 = 3,
    NV_BPC_12 = 4,
    NV_BPC_16 = 5
};

struct NV_HDR_MASTERING_DISPLAY_DATA {
    NvU16 displayPrimary_x0;
    NvU16 displayPrimary_y0;
    NvU16 displayPrimary_x1;
    NvU16 displayPrimary_y1;
    NvU16 displayPrimary_x2;
    NvU16 displayPrimary_y2;
    NvU16 displayWhitePoint_x;
    NvU16 displayWhitePoint_y;
    NvU16 max_display_mastering_luminance;
    NvU16 min_display_mastering_luminance;
    NvU16 max_content_light_level;
    NvU16 max_frame_average_light_level;
};

struct NV_HDR_COLOR_DATA_V1 {
    NvU32 version;
    NV_HDR_CMD cmd;
    NV_HDR_MODE hdrMode;
    NV_STATIC_METADATA_DESCRIPTOR_ID static_metadata_descriptor_id;
    NV_HDR_MASTERING_DISPLAY_DATA mastering_display_data;
};

struct NV_HDR_COLOR_DATA_V2 {
    NvU32 version;
    NV_HDR_CMD cmd;
    NV_HDR_MODE hdrMode;
    NV_STATIC_METADATA_DESCRIPTOR_ID static_metadata_descriptor_id;
    NV_HDR_MASTERING_DISPLAY_DATA mastering_display_data;
    NV_COLOR_FORMAT hdrColorFormat;
    NV_DYNAMIC_RANGE hdrDynamicRange;
    NV_BPC hdrBpc;
};

static_assert(sizeof(NV_HDR_COLOR_DATA_V1) == 40, "Unexpected NV_HDR_COLOR_DATA_V1 size");
static_assert(sizeof(NV_HDR_COLOR_DATA_V2) == 52, "Unexpected NV_HDR_COLOR_DATA_V2 size");

constexpr NvU32 NV_HDR_COLOR_DATA_VER1 = MAKE_NVAPI_VERSION(NV_HDR_COLOR_DATA_V1, 1);
constexpr NvU32 NV_HDR_COLOR_DATA_VER2 = MAKE_NVAPI_VERSION(NV_HDR_COLOR_DATA_V2, 2);

struct NV_HDR_CAPABILITIES_DISPLAY_DATA {
    NvU16 displayPrimary_x0;
    NvU16 displayPrimary_y0;
    NvU16 displayPrimary_x1;
    NvU16 displayPrimary_y1;
    NvU16 displayPrimary_x2;
    NvU16 displayPrimary_y2;
    NvU16 displayWhitePoint_x;
    NvU16 displayWhitePoint_y;
    NvU16 desired_content_max_luminance;
    NvU16 desired_content_min_luminance;
    NvU16 desired_content_max_frame_average_luminance;
};

struct NV_HDR_CAPABILITIES_V1 {
    NvU32 version;
    NvU32 isST2084EotfSupported : 1;
    NvU32 isTraditionalHdrGammaSupported : 1;
    NvU32 isEdrSupported : 1;
    NvU32 driverExpandDefaultHdrParameters : 1;
    NvU32 isTraditionalSdrGammaSupported : 1;
    NvU32 reserved : 27;
    NV_STATIC_METADATA_DESCRIPTOR_ID static_metadata_descriptor_id;
    NV_HDR_CAPABILITIES_DISPLAY_DATA display_data;
};

struct NV_DV_STATIC_METADATA {
    NvU32 rawFlags;  // Packed VSVDB bitfields (bits 0..2: VSVDB_version, bits 3..5: dm_version, etc.)
    NvU16 target_min_luminance;
    NvU16 target_max_luminance;
    NvU16 cc_red_x;
    NvU16 cc_red_y;
    NvU16 cc_green_x;
    NvU16 cc_green_y;
    NvU16 cc_blue_x;
    NvU16 cc_blue_y;
    NvU16 cc_white_x;
    NvU16 cc_white_y;
};

struct NV_HDR_CAPABILITIES_V2 {
    NvU32 version;
    NvU32 isST2084EotfSupported : 1;
    NvU32 isTraditionalHdrGammaSupported : 1;
    NvU32 isEdrSupported : 1;
    NvU32 driverExpandDefaultHdrParameters : 1;
    NvU32 isTraditionalSdrGammaSupported : 1;
    NvU32 isDolbyVisionSupported : 1;
    NvU32 reserved : 26;
    NV_STATIC_METADATA_DESCRIPTOR_ID static_metadata_descriptor_id;
    NV_HDR_CAPABILITIES_DISPLAY_DATA display_data;
    NV_DV_STATIC_METADATA dv_static_metadata;
};

struct NV_HDR_CAPABILITIES_V3 {
    NvU32 version;
    NvU32 isST2084EotfSupported : 1;
    NvU32 isTraditionalHdrGammaSupported : 1;
    NvU32 isEdrSupported : 1;
    NvU32 driverExpandDefaultHdrParameters : 1;
    NvU32 isTraditionalSdrGammaSupported : 1;
    NvU32 isDolbyVisionSupported : 1;
    NvU32 isHdr10PlusSupported : 1;
    NvU32 isHdr10PlusGamingSupported : 1;
    NvU32 reserved : 24;
    NV_STATIC_METADATA_DESCRIPTOR_ID static_metadata_descriptor_id;
    NV_HDR_CAPABILITIES_DISPLAY_DATA display_data;
    NV_DV_STATIC_METADATA dv_static_metadata;
    NvU32 hdr10plus_ext;
};

static_assert(sizeof(NV_HDR_CAPABILITIES_V1) == 36, "Unexpected NV_HDR_CAPABILITIES_V1 size");
static_assert(sizeof(NV_HDR_CAPABILITIES_V2) == 60, "Unexpected NV_HDR_CAPABILITIES_V2 size");
static_assert(sizeof(NV_HDR_CAPABILITIES_V3) == 64, "Unexpected NV_HDR_CAPABILITIES_V3 size");

constexpr NvU32 NV_HDR_CAPABILITIES_VER1 = MAKE_NVAPI_VERSION(NV_HDR_CAPABILITIES_V1, 1);
constexpr NvU32 NV_HDR_CAPABILITIES_VER2 = MAKE_NVAPI_VERSION(NV_HDR_CAPABILITIES_V2, 2);
constexpr NvU32 NV_HDR_CAPABILITIES_VER3 = MAKE_NVAPI_VERSION(NV_HDR_CAPABILITIES_V3, 3);

#pragma pack(pop)

// ============================================================================
// nvapi_QueryInterface IDs & Function Pointers
// ============================================================================

namespace nvapi_id {
constexpr NvU32 Initialize = 0x0150E828;
constexpr NvU32 Unload = 0xD22BDD7E;
constexpr NvU32 GetErrorMessage = 0x6C2D048C;
constexpr NvU32 SYS_GetDriverAndBranchVersion = 0x2926AAAD;
constexpr NvU32 EnumNvidiaDisplayHandle = 0x9ABDD40D;
constexpr NvU32 GetAssociatedNvidiaDisplayName = 0x22A78B05;
constexpr NvU32 DISP_GetGDIPrimaryDisplayId = 0x1E9D8A31;
constexpr NvU32 DISP_GetDisplayIdByDisplayName = 0xAE457190;
constexpr NvU32 Disp_GetHdrCapabilities = 0x84F2A8DF;
constexpr NvU32 Disp_HdrColorControl = 0x351DA224;
}  // namespace nvapi_id

using PFN_nvapi_QueryInterface = void*(__cdecl*)(NvU32 id);
using PFN_NvAPI_Initialize = NvAPI_Status(__cdecl*)();
using PFN_NvAPI_Unload = NvAPI_Status(__cdecl*)();
using PFN_NvAPI_GetErrorMessage = NvAPI_Status(__cdecl*)(NvAPI_Status nr, NvAPI_ShortString szDesc);
using PFN_NvAPI_SYS_GetDriverAndBranchVersion = NvAPI_Status(__cdecl*)(NvU32* pDriverVersion, NvAPI_ShortString szBuildBranchString);
using PFN_NvAPI_EnumNvidiaDisplayHandle = NvAPI_Status(__cdecl*)(NvU32 thisEnum, NvDisplayHandle* pNvDispHandle);
using PFN_NvAPI_GetAssociatedNvidiaDisplayName = NvAPI_Status(__cdecl*)(NvDisplayHandle NvDispHandle, NvAPI_ShortString szDisplayName);
using PFN_NvAPI_DISP_GetGDIPrimaryDisplayId = NvAPI_Status(__cdecl*)(NvU32* displayId);
using PFN_NvAPI_DISP_GetDisplayIdByDisplayName = NvAPI_Status(__cdecl*)(const char* displayName, NvU32* displayId);
using PFN_NvAPI_Disp_GetHdrCapabilities = NvAPI_Status(__cdecl*)(NvU32 displayId, void* pHdrCapabilities);
using PFN_NvAPI_Disp_HdrColorControl = NvAPI_Status(__cdecl*)(NvU32 displayId, void* pHdrColorData);

struct NvApiLoader {
    HMODULE dll = nullptr;
    bool initialized = false;

    PFN_nvapi_QueryInterface QueryInterface = nullptr;
    PFN_NvAPI_Initialize Initialize = nullptr;
    PFN_NvAPI_Unload Unload = nullptr;
    PFN_NvAPI_GetErrorMessage GetErrorMessage = nullptr;
    PFN_NvAPI_SYS_GetDriverAndBranchVersion GetDriverAndBranchVersion = nullptr;
    PFN_NvAPI_EnumNvidiaDisplayHandle EnumNvidiaDisplayHandle = nullptr;
    PFN_NvAPI_GetAssociatedNvidiaDisplayName GetAssociatedNvidiaDisplayName = nullptr;
    PFN_NvAPI_DISP_GetGDIPrimaryDisplayId GetGDIPrimaryDisplayId = nullptr;
    PFN_NvAPI_DISP_GetDisplayIdByDisplayName GetDisplayIdByDisplayName = nullptr;
    PFN_NvAPI_Disp_GetHdrCapabilities Disp_GetHdrCapabilities = nullptr;
    PFN_NvAPI_Disp_HdrColorControl Disp_HdrColorControl = nullptr;

    template <typename Fn>
    bool resolve(Fn& out, NvU32 id, const char* name, bool required = true) {
        out = reinterpret_cast<Fn>(QueryInterface(id));
        if (!out && required) {
            std::cerr << "[ERROR] Failed to resolve " << name << " (0x"
                      << std::hex << std::uppercase << id << std::dec << ")\n";
            return false;
        }
        return true;
    }

    bool load() {
        dll = LoadLibraryA("nvapi64.dll");
        if (!dll) {
            std::cerr << "[ERROR] LoadLibraryA(\"nvapi64.dll\") failed. Win32 error: "
                      << GetLastError() << "\n";
            return false;
        }

        QueryInterface = reinterpret_cast<PFN_nvapi_QueryInterface>(
            GetProcAddress(dll, "nvapi_QueryInterface"));
        if (!QueryInterface) {
            std::cerr << "[ERROR] GetProcAddress(\"nvapi_QueryInterface\") failed.\n";
            return false;
        }

        bool ok = true;
        ok &= resolve(Initialize, nvapi_id::Initialize, "NvAPI_Initialize");
        ok &= resolve(Unload, nvapi_id::Unload, "NvAPI_Unload", false);
        ok &= resolve(GetErrorMessage, nvapi_id::GetErrorMessage, "NvAPI_GetErrorMessage");
        ok &= resolve(GetDriverAndBranchVersion, nvapi_id::SYS_GetDriverAndBranchVersion,
                      "NvAPI_SYS_GetDriverAndBranchVersion", false);
        ok &= resolve(EnumNvidiaDisplayHandle, nvapi_id::EnumNvidiaDisplayHandle,
                      "NvAPI_EnumNvidiaDisplayHandle");
        ok &= resolve(GetAssociatedNvidiaDisplayName, nvapi_id::GetAssociatedNvidiaDisplayName,
                      "NvAPI_GetAssociatedNvidiaDisplayName");
        ok &= resolve(GetGDIPrimaryDisplayId, nvapi_id::DISP_GetGDIPrimaryDisplayId,
                      "NvAPI_DISP_GetGDIPrimaryDisplayId");
        ok &= resolve(GetDisplayIdByDisplayName, nvapi_id::DISP_GetDisplayIdByDisplayName,
                      "NvAPI_DISP_GetDisplayIdByDisplayName");
        ok &= resolve(Disp_GetHdrCapabilities, nvapi_id::Disp_GetHdrCapabilities,
                      "NvAPI_Disp_GetHdrCapabilities");
        ok &= resolve(Disp_HdrColorControl, nvapi_id::Disp_HdrColorControl,
                      "NvAPI_Disp_HdrColorControl");
        if (!ok) {
            return false;
        }

        NvAPI_Status st = Initialize();
        if (st != NVAPI_OK) {
            std::cerr << "[ERROR] NvAPI_Initialize failed: " << formatStatus(st) << "\n";
            return false;
        }
        initialized = true;
        return true;
    }

    ~NvApiLoader() {
        if (initialized && Unload) {
            Unload();
        }
        if (dll) {
            FreeLibrary(dll);
        }
    }

    std::string formatStatus(NvAPI_Status st) const {
        NvAPI_ShortString msg{};
        if (GetErrorMessage) {
            GetErrorMessage(st, msg);
        } else {
            std::snprintf(msg, sizeof(msg), "<no GetErrorMessage>");
        }
        std::ostringstream oss;
        oss << st << " (" << msg << ")";
        return oss.str();
    }
};

// ============================================================================
// Formatting Helpers
// ============================================================================

static std::string hdrModeName(NvU32 mode) {
    switch (mode) {
        case NV_HDR_MODE_OFF: return "NV_HDR_MODE_OFF (0)";
        case NV_HDR_MODE_UHDA: return "NV_HDR_MODE_UHDA / HDR10 (2)";
        case NV_HDR_MODE_EDR: return "NV_HDR_MODE_EDR (3)";
        case NV_HDR_MODE_SDR: return "NV_HDR_MODE_SDR (4)";
        case NV_HDR_MODE_UHDA_PASSTHROUGH: return "NV_HDR_MODE_UHDA_PASSTHROUGH (5)";
        case NV_HDR_MODE_UHDA_NB: return "NV_HDR_MODE_UHDA_NB (6)";
        case NV_HDR_MODE_DOLBY_VISION: return "NV_HDR_MODE_DOLBY_VISION (7)";
        default: {
            std::ostringstream oss;
            oss << "UNKNOWN (" << mode << ")";
            return oss.str();
        }
    }
}

static std::string colorFormatName(NvU32 fmt) {
    switch (fmt) {
        case NV_COLOR_FORMAT_RGB: return "RGB (0)";
        case NV_COLOR_FORMAT_YUV422: return "YUV422 (1)";
        case NV_COLOR_FORMAT_YUV444: return "YUV444 (2)";
        case NV_COLOR_FORMAT_YUV420: return "YUV420 (3)";
        case NV_COLOR_FORMAT_DEFAULT: return "DEFAULT (0xFE)";
        case NV_COLOR_FORMAT_AUTO: return "AUTO (0xFF)";
        default: {
            std::ostringstream oss;
            oss << "UNKNOWN (" << fmt << ")";
            return oss.str();
        }
    }
}

static std::string dynamicRangeName(NvU32 range) {
    switch (range) {
        case NV_DYNAMIC_RANGE_VESA: return "VESA/Full (0)";
        case NV_DYNAMIC_RANGE_CEA: return "CEA/Limited (1)";
        case NV_DYNAMIC_RANGE_AUTO: return "AUTO (0xFF)";
        default: {
            std::ostringstream oss;
            oss << "UNKNOWN (" << range << ")";
            return oss.str();
        }
    }
}

static std::string bpcName(NvU32 bpc) {
    switch (bpc) {
        case NV_BPC_DEFAULT: return "DEFAULT (0)";
        case NV_BPC_6: return "6-bit (1)";
        case NV_BPC_8: return "8-bit (2)";
        case NV_BPC_10: return "10-bit (3)";
        case NV_BPC_12: return "12-bit (4)";
        case NV_BPC_16: return "16-bit (5)";
        default: {
            std::ostringstream oss;
            oss << "UNKNOWN (" << bpc << ")";
            return oss.str();
        }
    }
}

static std::string hex32(NvU32 v) {
    std::ostringstream oss;
    oss << "0x" << std::hex << std::uppercase << std::setw(8) << std::setfill('0') << v;
    return oss.str();
}

static std::string timestampNow() {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%02u:%02u:%02u.%03u",
                  st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    return buf;
}

static std::string getMonitorFriendlyName(const std::string& gdiName) {
    DISPLAY_DEVICEA dd{};
    dd.cb = sizeof(dd);
    if (EnumDisplayDevicesA(gdiName.c_str(), 0, &dd, 0)) {
        return std::string(dd.DeviceString);
    }
    return {};
}

static bool parseU32(const std::string& s, NvU32& out) {
    if (s.empty()) return false;
    char* end = nullptr;
    unsigned long val = std::strtoul(s.c_str(), &end, 0);
    if (end == s.c_str() || *end != '\0') return false;
    out = static_cast<NvU32>(val);
    return true;
}

static bool parseColorFormatArg(const std::string& s, NV_COLOR_FORMAT& out) {
    if (s == "rgb") { out = NV_COLOR_FORMAT_RGB; return true; }
    if (s == "yuv422") { out = NV_COLOR_FORMAT_YUV422; return true; }
    if (s == "yuv444") { out = NV_COLOR_FORMAT_YUV444; return true; }
    if (s == "yuv420") { out = NV_COLOR_FORMAT_YUV420; return true; }
    if (s == "default") { out = NV_COLOR_FORMAT_DEFAULT; return true; }
    if (s == "auto") { out = NV_COLOR_FORMAT_AUTO; return true; }
    return false;
}

static bool parseDynamicRangeArg(const std::string& s, NV_DYNAMIC_RANGE& out) {
    if (s == "full" || s == "vesa") { out = NV_DYNAMIC_RANGE_VESA; return true; }
    if (s == "limited" || s == "cea") { out = NV_DYNAMIC_RANGE_CEA; return true; }
    if (s == "auto") { out = NV_DYNAMIC_RANGE_AUTO; return true; }
    return false;
}

static bool parseBpcArg(const std::string& s, NV_BPC& out) {
    if (s == "default" || s == "0") { out = NV_BPC_DEFAULT; return true; }
    if (s == "6") { out = NV_BPC_6; return true; }
    if (s == "8") { out = NV_BPC_8; return true; }
    if (s == "10") { out = NV_BPC_10; return true; }
    if (s == "12") { out = NV_BPC_12; return true; }
    if (s == "16") { out = NV_BPC_16; return true; }
    return false;
}

// ============================================================================
// NVAPI Helper Calls
// ============================================================================

struct DisplayInfo {
    NvU32 index = 0;
    NvDisplayHandle handle = nullptr;
    std::string gdiName;
    std::string monitorName;
    NvU32 displayId = 0;
    bool hasDisplayId = false;
    bool isPrimary = false;
};

static std::vector<DisplayInfo> enumerateDisplays(const NvApiLoader& nv, NvU32& primaryId, bool& hasPrimary) {
    primaryId = 0;
    hasPrimary = false;
    if (nv.GetGDIPrimaryDisplayId(&primaryId) == NVAPI_OK) {
        hasPrimary = true;
    }

    std::vector<DisplayInfo> list;
    for (NvU32 i = 0; ; ++i) {
        NvDisplayHandle h = nullptr;
        NvAPI_Status st = nv.EnumNvidiaDisplayHandle(i, &h);
        if (st == NVAPI_END_ENUMERATION) {
            break;
        }
        if (st != NVAPI_OK) {
            std::cerr << "[WARN] NvAPI_EnumNvidiaDisplayHandle(" << i << ") returned "
                      << nv.formatStatus(st) << "\n";
            break;
        }

        DisplayInfo info{};
        info.index = i;
        info.handle = h;

        NvAPI_ShortString name{};
        if (nv.GetAssociatedNvidiaDisplayName(h, name) == NVAPI_OK) {
            info.gdiName = name;
            info.monitorName = getMonitorFriendlyName(info.gdiName);
            NvU32 dispId = 0;
            if (nv.GetDisplayIdByDisplayName(name, &dispId) == NVAPI_OK) {
                info.displayId = dispId;
                info.hasDisplayId = true;
                info.isPrimary = hasPrimary && (dispId == primaryId);
            }
        }
        list.push_back(info);
    }
    return list;
}

static NvAPI_Status getHdrColorControl(const NvApiLoader& nv, NvU32 displayId, NV_HDR_COLOR_DATA_V2& outData, bool& usedV1Fallback) {
    usedV1Fallback = false;
    std::memset(&outData, 0, sizeof(outData));
    outData.version = NV_HDR_COLOR_DATA_VER2;
    outData.cmd = NV_HDR_CMD_GET;

    NvAPI_Status st = nv.Disp_HdrColorControl(displayId, &outData);
    if (st == NVAPI_INCOMPATIBLE_STRUCT_VERSION) {
        NV_HDR_COLOR_DATA_V1 v1{};
        v1.version = NV_HDR_COLOR_DATA_VER1;
        v1.cmd = NV_HDR_CMD_GET;
        st = nv.Disp_HdrColorControl(displayId, &v1);
        if (st == NVAPI_OK) {
            usedV1Fallback = true;
            outData.hdrMode = v1.hdrMode;
            outData.static_metadata_descriptor_id = v1.static_metadata_descriptor_id;
            outData.mastering_display_data = v1.mastering_display_data;
            outData.hdrColorFormat = NV_COLOR_FORMAT_DEFAULT;
            outData.hdrDynamicRange = NV_DYNAMIC_RANGE_AUTO;
            outData.hdrBpc = NV_BPC_DEFAULT;
        }
    }
    return st;
}

static void printHdrColorData(const NV_HDR_COLOR_DATA_V2& data, bool usedV1Fallback, const char* indent = "    ") {
    std::cout << indent << "structVersion              : " << (usedV1Fallback ? "V1 (fallback)" : "V2") << "\n";
    std::cout << indent << "hdrMode                    : " << hdrModeName(data.hdrMode) << "\n";
    std::cout << indent << "static_metadata_desc_id    : " << static_cast<NvU32>(data.static_metadata_descriptor_id) << "\n";
    if (!usedV1Fallback) {
        std::cout << indent << "hdrColorFormat             : " << colorFormatName(data.hdrColorFormat) << "\n";
        std::cout << indent << "hdrDynamicRange            : " << dynamicRangeName(data.hdrDynamicRange) << "\n";
        std::cout << indent << "hdrBpc                     : " << bpcName(data.hdrBpc) << "\n";
    }
    const auto& m = data.mastering_display_data;
    std::cout << indent << "mastering_display_data     : "
              << "R(" << m.displayPrimary_x0 << "," << m.displayPrimary_y0 << ") "
              << "G(" << m.displayPrimary_x1 << "," << m.displayPrimary_y1 << ") "
              << "B(" << m.displayPrimary_x2 << "," << m.displayPrimary_y2 << ") "
              << "W(" << m.displayWhitePoint_x << "," << m.displayWhitePoint_y << ")\n";
    std::cout << indent << "luminance (master/content) : "
              << "maxMaster=" << m.max_display_mastering_luminance << " nit, "
              << "minMaster=" << m.min_display_mastering_luminance << " (0.0001 nit), "
              << "maxCLL=" << m.max_content_light_level << " nit, "
              << "maxFALL=" << m.max_frame_average_light_level << " nit\n";
}

static void printDvMetadata(const NV_DV_STATIC_METADATA& dv) {
    NvU32 vsvdbVer = dv.rawFlags & 0x7u;
    NvU32 dmVer = (dv.rawFlags >> 3) & 0x7u;
    std::cout << "    dv_static_metadata             :\n";
    std::cout << "      rawFlags=" << hex32(dv.rawFlags)
              << " (VSVDB_version=" << vsvdbVer
              << ", dm_version=" << dmVer << ")\n";
    std::cout << "      target_min_luminance=" << dv.target_min_luminance
              << ", target_max_luminance=" << dv.target_max_luminance << "\n";
    std::cout << "      cc R(" << dv.cc_red_x << "," << dv.cc_red_y << ") "
              << "G(" << dv.cc_green_x << "," << dv.cc_green_y << ") "
              << "B(" << dv.cc_blue_x << "," << dv.cc_blue_y << ") "
              << "W(" << dv.cc_white_x << "," << dv.cc_white_y << ")\n";
}

static void printHdrCapabilities(const NvApiLoader& nv, NvU32 displayId) {
    NV_HDR_CAPABILITIES_V3 caps3{};
    caps3.version = NV_HDR_CAPABILITIES_VER3;
    NvAPI_Status st3 = nv.Disp_GetHdrCapabilities(displayId, &caps3);

    if (st3 == NVAPI_OK) {
        NvU32 rawCapFlags = 0;
        std::memcpy(&rawCapFlags, reinterpret_cast<const uint8_t*>(&caps3) + 4, sizeof(rawCapFlags));
        std::cout << "  [NvAPI_Disp_GetHdrCapabilities (V3, sizeof=" << sizeof(caps3) << ")] OK\n";
        std::cout << "    rawFlags / hdr10plus_ext       : 0x" << std::hex << std::uppercase << rawCapFlags
                  << " / 0x" << caps3.hdr10plus_ext << std::dec << "\n";
        std::cout << "    isST2084EotfSupported          : " << caps3.isST2084EotfSupported << "\n";
        std::cout << "    isTraditionalHdrGammaSupported : " << caps3.isTraditionalHdrGammaSupported << "\n";
        std::cout << "    isEdrSupported                 : " << caps3.isEdrSupported << "\n";
        std::cout << "    driverExpandDefaultHdrParams   : " << caps3.driverExpandDefaultHdrParameters << "\n";
        std::cout << "    isTraditionalSdrGammaSupported : " << caps3.isTraditionalSdrGammaSupported << "\n";
        std::cout << "    isDolbyVisionSupported         : " << caps3.isDolbyVisionSupported << "\n";
        std::cout << "    isHdr10PlusSupported           : " << caps3.isHdr10PlusSupported << "\n";
        std::cout << "    isHdr10PlusGamingSupported     : " << caps3.isHdr10PlusGamingSupported << "\n";
        std::cout << "    static_metadata_descriptor_id  : " << static_cast<NvU32>(caps3.static_metadata_descriptor_id) << "\n";

        const auto& d = caps3.display_data;
        std::cout << "    display_data primaries         : "
                  << "R(" << d.displayPrimary_x0 << "," << d.displayPrimary_y0 << ") "
                  << "G(" << d.displayPrimary_x1 << "," << d.displayPrimary_y1 << ") "
                  << "B(" << d.displayPrimary_x2 << "," << d.displayPrimary_y2 << ") "
                  << "W(" << d.displayWhitePoint_x << "," << d.displayWhitePoint_y << ")\n";
        std::cout << "    display_data luminance         : "
                  << "max=" << d.desired_content_max_luminance
                  << ", min=" << d.desired_content_min_luminance
                  << ", maxFALL=" << d.desired_content_max_frame_average_luminance << "\n";

        if (caps3.isDolbyVisionSupported) {
            printDvMetadata(caps3.dv_static_metadata);
        }
        return;
    }

    NV_HDR_CAPABILITIES_V2 caps2{};
    caps2.version = NV_HDR_CAPABILITIES_VER2;
    NvAPI_Status st = nv.Disp_GetHdrCapabilities(displayId, &caps2);

    if (st == NVAPI_OK) {
        std::cout << "  [NvAPI_Disp_GetHdrCapabilities (V2, sizeof=" << sizeof(caps2) << ")] OK\n";
        std::cout << "    isST2084EotfSupported          : " << caps2.isST2084EotfSupported << "\n";
        std::cout << "    isTraditionalHdrGammaSupported : " << caps2.isTraditionalHdrGammaSupported << "\n";
        std::cout << "    isEdrSupported                 : " << caps2.isEdrSupported << "\n";
        std::cout << "    driverExpandDefaultHdrParams   : " << caps2.driverExpandDefaultHdrParameters << "\n";
        std::cout << "    isTraditionalSdrGammaSupported : " << caps2.isTraditionalSdrGammaSupported << "\n";
        std::cout << "    isDolbyVisionSupported         : " << caps2.isDolbyVisionSupported << "\n";
        std::cout << "    static_metadata_descriptor_id  : " << static_cast<NvU32>(caps2.static_metadata_descriptor_id) << "\n";

        const auto& d = caps2.display_data;
        std::cout << "    display_data primaries         : "
                  << "R(" << d.displayPrimary_x0 << "," << d.displayPrimary_y0 << ") "
                  << "G(" << d.displayPrimary_x1 << "," << d.displayPrimary_y1 << ") "
                  << "B(" << d.displayPrimary_x2 << "," << d.displayPrimary_y2 << ") "
                  << "W(" << d.displayWhitePoint_x << "," << d.displayWhitePoint_y << ")\n";
        std::cout << "    display_data luminance         : "
                  << "max=" << d.desired_content_max_luminance
                  << ", min=" << d.desired_content_min_luminance
                  << ", maxFALL=" << d.desired_content_max_frame_average_luminance << "\n";

        if (caps2.isDolbyVisionSupported) {
            printDvMetadata(caps2.dv_static_metadata);
        }
        return;
    }

    std::cout << "  [NvAPI_Disp_GetHdrCapabilities (V3/V2)] FAILED: "
              << nv.formatStatus(st) << "\n";

    if (st == NVAPI_INCOMPATIBLE_STRUCT_VERSION) {
        NV_HDR_CAPABILITIES_V1 caps1{};
        caps1.version = NV_HDR_CAPABILITIES_VER1;
        NvAPI_Status st1 = nv.Disp_GetHdrCapabilities(displayId, &caps1);
        if (st1 == NVAPI_OK) {
            std::cout << "  [NvAPI_Disp_GetHdrCapabilities (V1 fallback, sizeof=" << sizeof(caps1) << ")] OK\n";
            std::cout << "    isST2084EotfSupported          : " << caps1.isST2084EotfSupported << "\n";
            std::cout << "    isTraditionalHdrGammaSupported : " << caps1.isTraditionalHdrGammaSupported << "\n";
            std::cout << "    isEdrSupported                 : " << caps1.isEdrSupported << "\n";
            std::cout << "    isTraditionalSdrGammaSupported : " << caps1.isTraditionalSdrGammaSupported << "\n";
            const auto& d = caps1.display_data;
            std::cout << "    display_data luminance         : "
                      << "max=" << d.desired_content_max_luminance
                      << ", min=" << d.desired_content_min_luminance
                      << ", maxFALL=" << d.desired_content_max_frame_average_luminance << "\n";
        } else {
            std::cout << "  [NvAPI_Disp_GetHdrCapabilities (V1 fallback)] FAILED: "
                      << nv.formatStatus(st1) << "\n";
        }
    }
}

// ============================================================================
// Set Options & Commands
// ============================================================================

struct SetOptions {
    bool hasDisplayId = false;
    NvU32 displayId = 0;

    bool hasFormat = false;
    NV_COLOR_FORMAT format = NV_COLOR_FORMAT_DEFAULT;

    bool hasRange = false;
    NV_DYNAMIC_RANGE range = NV_DYNAMIC_RANGE_AUTO;

    bool hasBpc = false;
    NV_BPC bpc = NV_BPC_DEFAULT;

    bool useV1 = false;
    bool preserveCurrent = true;
};

static NvAPI_Status applyHdrMode(const NvApiLoader& nv, NvU32 displayId, NV_HDR_MODE mode, const SetOptions& opts, NV_HDR_COLOR_DATA_V2* sentPayload = nullptr) {
    NV_HDR_COLOR_DATA_V2 cur{};
    bool curUsedV1 = false;
    bool haveCur = false;
    if (opts.preserveCurrent) {
        haveCur = (getHdrColorControl(nv, displayId, cur, curUsedV1) == NVAPI_OK);
    }

    if (opts.useV1) {
        NV_HDR_COLOR_DATA_V1 payload{};
        payload.version = NV_HDR_COLOR_DATA_VER1;
        payload.cmd = NV_HDR_CMD_SET;
        payload.hdrMode = mode;
        payload.static_metadata_descriptor_id = NV_STATIC_METADATA_TYPE_1;
        if (haveCur) {
            payload.static_metadata_descriptor_id = cur.static_metadata_descriptor_id;
            payload.mastering_display_data = cur.mastering_display_data;
        }
        if (sentPayload) {
            std::memset(sentPayload, 0, sizeof(*sentPayload));
            sentPayload->version = payload.version;
            sentPayload->cmd = payload.cmd;
            sentPayload->hdrMode = payload.hdrMode;
            sentPayload->static_metadata_descriptor_id = payload.static_metadata_descriptor_id;
            sentPayload->mastering_display_data = payload.mastering_display_data;
        }
        return nv.Disp_HdrColorControl(displayId, &payload);
    }

    NV_HDR_COLOR_DATA_V2 payload{};
    payload.version = NV_HDR_COLOR_DATA_VER2;
    payload.cmd = NV_HDR_CMD_SET;
    payload.hdrMode = mode;
    payload.static_metadata_descriptor_id = NV_STATIC_METADATA_TYPE_1;
    payload.hdrColorFormat = NV_COLOR_FORMAT_DEFAULT;
    payload.hdrDynamicRange = NV_DYNAMIC_RANGE_AUTO;
    payload.hdrBpc = NV_BPC_DEFAULT;

    if (haveCur) {
        payload.static_metadata_descriptor_id = cur.static_metadata_descriptor_id;
        payload.mastering_display_data = cur.mastering_display_data;
        if (!curUsedV1) {
            payload.hdrColorFormat = cur.hdrColorFormat;
            payload.hdrDynamicRange = cur.hdrDynamicRange;
            payload.hdrBpc = cur.hdrBpc;
        }
    }

    if (opts.hasFormat) payload.hdrColorFormat = opts.format;
    if (opts.hasRange) payload.hdrDynamicRange = opts.range;
    if (opts.hasBpc) payload.hdrBpc = opts.bpc;

    if (sentPayload) {
        *sentPayload = payload;
    }
    return nv.Disp_HdrColorControl(displayId, &payload);
}

static bool resolveTargetDisplay(const NvApiLoader& nv, bool hasExplicitId, NvU32 explicitId, NvU32& outId) {
    if (hasExplicitId) {
        outId = explicitId;
        return true;
    }
    NvAPI_Status st = nv.GetGDIPrimaryDisplayId(&outId);
    if (st != NVAPI_OK) {
        std::cerr << "[ERROR] NvAPI_DISP_GetGDIPrimaryDisplayId failed: " << nv.formatStatus(st) << "\n";
        return false;
    }
    return true;
}

static int cmdStatus(const NvApiLoader& nv) {
    if (nv.GetDriverAndBranchVersion) {
        NvU32 drvVer = 0;
        NvAPI_ShortString branch{};
        if (nv.GetDriverAndBranchVersion(&drvVer, branch) == NVAPI_OK) {
            std::cout << "NVIDIA Driver: " << (drvVer / 100) << "."
                      << std::setw(2) << std::setfill('0') << (drvVer % 100)
                      << " (branch: " << branch << ")\n";
        }
    }

    NvU32 primaryId = 0;
    bool hasPrimary = false;
    auto displays = enumerateDisplays(nv, primaryId, hasPrimary);

    if (hasPrimary) {
        std::cout << "GDI Primary DisplayId: " << hex32(primaryId) << " (" << primaryId << ")\n";
    } else {
        std::cout << "GDI Primary DisplayId: <unavailable>\n";
    }

    std::cout << "Active NVIDIA displays found: " << displays.size() << "\n\n";

    for (const auto& d : displays) {
        std::cout << "Display #" << d.index << ": " << d.gdiName;
        if (!d.monitorName.empty()) {
            std::cout << " [" << d.monitorName << "]";
        }
        if (d.isPrimary) {
            std::cout << " *PRIMARY*";
        }
        std::cout << "\n";

        if (!d.hasDisplayId) {
            std::cout << "  displayId: <failed to resolve>\n\n";
            continue;
        }
        std::cout << "  displayId: " << hex32(d.displayId) << " (" << d.displayId << ")\n";

        printHdrCapabilities(nv, d.displayId);

        NV_HDR_COLOR_DATA_V2 colorData{};
        bool usedV1 = false;
        NvAPI_Status st = getHdrColorControl(nv, d.displayId, colorData, usedV1);
        if (st == NVAPI_OK) {
            std::cout << "  [NvAPI_Disp_HdrColorControl (NV_HDR_CMD_GET)] OK\n";
            printHdrColorData(colorData, usedV1, "    ");
        } else {
            std::cout << "  [NvAPI_Disp_HdrColorControl (NV_HDR_CMD_GET)] FAILED: "
                      << nv.formatStatus(st) << "\n";
        }
        std::cout << "\n";
    }

    return 0;
}

static int cmdSetMode(const NvApiLoader& nv, NV_HDR_MODE mode, const SetOptions& opts) {
    NvU32 displayId = 0;
    if (!resolveTargetDisplay(nv, opts.hasDisplayId, opts.displayId, displayId)) {
        return 1;
    }

    std::cout << "Target displayId : " << hex32(displayId) << " (" << displayId << ")\n";
    std::cout << "Requested mode   : " << hdrModeName(mode) << "\n";

    NV_HDR_COLOR_DATA_V2 before{};
    bool beforeV1 = false;
    NvAPI_Status stBefore = getHdrColorControl(nv, displayId, before, beforeV1);
    if (stBefore == NVAPI_OK) {
        std::cout << "\n[Before SET (NV_HDR_CMD_GET)]\n";
        printHdrColorData(before, beforeV1, "  ");
    } else {
        std::cout << "\n[Before SET (NV_HDR_CMD_GET)] FAILED: " << nv.formatStatus(stBefore) << "\n";
    }

    NV_HDR_COLOR_DATA_V2 sent{};
    NvAPI_Status stSet = applyHdrMode(nv, displayId, mode, opts, &sent);

    std::cout << "\n[SET Payload (" << (opts.useV1 ? "V1" : "V2") << ")]\n";
    printHdrColorData(sent, opts.useV1, "  ");
    std::cout << "\n[NvAPI_Disp_HdrColorControl (NV_HDR_CMD_SET)] Result: "
              << nv.formatStatus(stSet) << "\n";

    NV_HDR_COLOR_DATA_V2 after{};
    bool afterV1 = false;
    NvAPI_Status stAfter = getHdrColorControl(nv, displayId, after, afterV1);
    if (stAfter == NVAPI_OK) {
        std::cout << "\n[After SET (NV_HDR_CMD_GET)]\n";
        printHdrColorData(after, afterV1, "  ");
    } else {
        std::cout << "\n[After SET (NV_HDR_CMD_GET)] FAILED: " << nv.formatStatus(stAfter) << "\n";
    }

    return (stSet == NVAPI_OK) ? 0 : 2;
}

static std::atomic<bool> g_stopWatch{false};

static BOOL WINAPI consoleCtrlHandler(DWORD ctrlType) {
    if (ctrlType == CTRL_C_EVENT || ctrlType == CTRL_BREAK_EVENT || ctrlType == CTRL_CLOSE_EVENT) {
        g_stopWatch.store(true);
        return TRUE;
    }
    return FALSE;
}

static bool hdrStateChanged(const NV_HDR_COLOR_DATA_V2& a, const NV_HDR_COLOR_DATA_V2& b) {
    return a.hdrMode != b.hdrMode ||
           a.static_metadata_descriptor_id != b.static_metadata_descriptor_id ||
           a.hdrColorFormat != b.hdrColorFormat ||
           a.hdrDynamicRange != b.hdrDynamicRange ||
           a.hdrBpc != b.hdrBpc ||
           a.mastering_display_data.max_display_mastering_luminance != b.mastering_display_data.max_display_mastering_luminance ||
           a.mastering_display_data.max_content_light_level != b.mastering_display_data.max_content_light_level ||
           a.mastering_display_data.max_frame_average_light_level != b.mastering_display_data.max_frame_average_light_level;
}

static std::string oneLineSummary(const NV_HDR_COLOR_DATA_V2& d) {
    std::ostringstream oss;
    oss << "mode=" << hdrModeName(d.hdrMode)
        << " | fmt=" << colorFormatName(d.hdrColorFormat)
        << " | range=" << dynamicRangeName(d.hdrDynamicRange)
        << " | bpc=" << bpcName(d.hdrBpc)
        << " | desc=" << static_cast<NvU32>(d.static_metadata_descriptor_id)
        << " | maxMaster=" << d.mastering_display_data.max_display_mastering_luminance
        << " | maxCLL=" << d.mastering_display_data.max_content_light_level
        << " | maxFALL=" << d.mastering_display_data.max_frame_average_light_level;
    return oss.str();
}

static int cmdWatch(const NvApiLoader& nv, NvU32 intervalMs, bool enforce, const SetOptions& opts) {
    NvU32 displayId = 0;
    if (!resolveTargetDisplay(nv, opts.hasDisplayId, opts.displayId, displayId)) {
        return 1;
    }

    if (intervalMs < 10) intervalMs = 10;
    SetConsoleCtrlHandler(consoleCtrlHandler, TRUE);

    std::cout << "[" << timestampNow() << "] Watching displayId " << hex32(displayId)
              << " (" << displayId << ") every " << intervalMs << " ms"
              << (enforce ? " [ENFORCE=ON -> NV_HDR_MODE_DOLBY_VISION]" : " [MONITOR ONLY]")
              << " (Ctrl+C to stop)\n";

    bool hasPrev = false;
    NV_HDR_COLOR_DATA_V2 prev{};
    NvAPI_Status prevErr = NVAPI_OK;
    NvU32 enforceAttempts = 0;
    NvU32 enforceSuccess = 0;
    NvU32 enforceFailures = 0;

    while (!g_stopWatch.load()) {
        NV_HDR_COLOR_DATA_V2 cur{};
        bool usedV1 = false;
        NvAPI_Status st = getHdrColorControl(nv, displayId, cur, usedV1);

        if (st != NVAPI_OK) {
            if (!hasPrev || prevErr != st) {
                std::cout << "[" << timestampNow() << "] GET FAILED: " << nv.formatStatus(st) << "\n";
                std::cout.flush();
                prevErr = st;
            }
        } else {
            prevErr = NVAPI_OK;
            if (!hasPrev) {
                std::cout << "[" << timestampNow() << "] INITIAL: " << oneLineSummary(cur) << "\n";
                std::cout.flush();
                prev = cur;
                hasPrev = true;
            } else if (hdrStateChanged(prev, cur)) {
                std::cout << "[" << timestampNow() << "] CHANGE : " << oneLineSummary(cur);
                if (prev.hdrMode == NV_HDR_MODE_DOLBY_VISION && cur.hdrMode != NV_HDR_MODE_DOLBY_VISION) {
                    std::cout << "  <<< DROPPED OUT OF DOLBY VISION!";
                } else if (prev.hdrMode != NV_HDR_MODE_DOLBY_VISION && cur.hdrMode == NV_HDR_MODE_DOLBY_VISION) {
                    std::cout << "  >>> ENTERED DOLBY VISION";
                }
                std::cout << "\n";
                std::cout.flush();
                prev = cur;
            }

            if (enforce && cur.hdrMode != NV_HDR_MODE_DOLBY_VISION) {
                ++enforceAttempts;
                NvAPI_Status stSet = applyHdrMode(nv, displayId, NV_HDR_MODE_DOLBY_VISION, opts);
                if (stSet == NVAPI_OK) {
                    ++enforceSuccess;
                } else {
                    ++enforceFailures;
                }
                std::cout << "[" << timestampNow() << "] ENFORCE #" << enforceAttempts
                          << " -> NV_HDR_MODE_DOLBY_VISION: " << nv.formatStatus(stSet) << "\n";

                NV_HDR_COLOR_DATA_V2 verify{};
                bool verifyV1 = false;
                if (getHdrColorControl(nv, displayId, verify, verifyV1) == NVAPI_OK) {
                    std::cout << "[" << timestampNow() << "] VERIFY : " << oneLineSummary(verify) << "\n";
                    prev = verify;
                }
                std::cout.flush();
            }
        }

        // Sleep in small increments so Ctrl+C feels instant
        const NvU32 slice = 50;
        NvU32 remaining = intervalMs;
        while (remaining > 0 && !g_stopWatch.load()) {
            NvU32 step = (remaining < slice) ? remaining : slice;
            std::this_thread::sleep_for(std::chrono::milliseconds(step));
            remaining -= step;
        }
    }

    std::cout << "[" << timestampNow() << "] Stopped.";
    if (enforce) {
        std::cout << " Enforce summary: attempts=" << enforceAttempts
                  << ", ok=" << enforceSuccess
                  << ", failed=" << enforceFailures;
    }
    std::cout << "\n";
    return 0;
}

// ============================================================================
// CLI Parsing & Entry Point
// ============================================================================

static void printUsage(const char* exe) {
    std::cout
        << "dvfull - NVAPI Dolby Vision / HDR10 Diagnostic CLI (Stage 1)\n\n"
        << "Usage:\n"
        << "  " << exe << " status\n"
        << "      List active NVIDIA displays, GDI primary displayId, HDR/DV capabilities,\n"
        << "      and current NvAPI_Disp_HdrColorControl (GET) state.\n\n"
        << "  " << exe << " set-dv [displayId] [options]\n"
        << "      Set hdrMode = NV_HDR_MODE_DOLBY_VISION (7) via NvAPI_Disp_HdrColorControl.\n\n"
        << "  " << exe << " set-hdr10 [displayId] [options]\n"
        << "      Set hdrMode = NV_HDR_MODE_UHDA (2) (HDR10).\n\n"
        << "  " << exe << " set-off [displayId] [options]\n"
        << "      Set hdrMode = NV_HDR_MODE_OFF (0).\n\n"
        << "  " << exe << " set-mode <mode_int> [displayId] [options]\n"
        << "      Set arbitrary NV_HDR_MODE integer value (e.g. 0, 2, 5, 6, 7).\n\n"
        << "  " << exe << " watch [interval_ms] [--display <displayId>] [--enforce] [options]\n"
        << "      Poll NV_HDR_CMD_GET every interval_ms (default 250) and log transitions.\n"
        << "      With --enforce, attempt to restore NV_HDR_MODE_DOLBY_VISION whenever mode != 7.\n\n"
        << "Options for set-* and watch --enforce:\n"
        << "  --display <id>                         Explicit displayId (hex 0x... or decimal).\n"
        << "  --format rgb|yuv422|yuv444|yuv420|default|auto\n"
        << "  --range full|limited|auto              VESA (full), CEA (limited), or AUTO.\n"
        << "  --bpc default|6|8|10|12|16             Bits per component.\n"
        << "  --no-preserve                          Do not copy current GET fields before SET.\n"
        << "  --v1                                   Use NV_HDR_COLOR_DATA_V1 instead of V2.\n";
}

static bool parseCommonOptions(int argc, char* argv[], int startIdx, SetOptions& opts, bool allowPositionalDisplayId) {
    for (int i = startIdx; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--display" && i + 1 < argc) {
            if (!parseU32(argv[++i], opts.displayId)) {
                std::cerr << "[ERROR] Invalid --display value: " << argv[i] << "\n";
                return false;
            }
            opts.hasDisplayId = true;
        } else if (arg == "--format" && i + 1 < argc) {
            if (!parseColorFormatArg(argv[++i], opts.format)) {
                std::cerr << "[ERROR] Invalid --format value: " << argv[i] << "\n";
                return false;
            }
            opts.hasFormat = true;
        } else if (arg == "--range" && i + 1 < argc) {
            if (!parseDynamicRangeArg(argv[++i], opts.range)) {
                std::cerr << "[ERROR] Invalid --range value: " << argv[i] << "\n";
                return false;
            }
            opts.hasRange = true;
        } else if (arg == "--bpc" && i + 1 < argc) {
            if (!parseBpcArg(argv[++i], opts.bpc)) {
                std::cerr << "[ERROR] Invalid --bpc value: " << argv[i] << "\n";
                return false;
            }
            opts.hasBpc = true;
        } else if (arg == "--no-preserve") {
            opts.preserveCurrent = false;
        } else if (arg == "--v1") {
            opts.useV1 = true;
        } else if (allowPositionalDisplayId && !opts.hasDisplayId && !arg.empty() && arg[0] != '-') {
            if (!parseU32(arg, opts.displayId)) {
                std::cerr << "[ERROR] Invalid displayId: " << arg << "\n";
                return false;
            }
            opts.hasDisplayId = true;
        } else {
            std::cerr << "[ERROR] Unknown argument: " << arg << "\n";
            return false;
        }
    }
    return true;
}

int main(int argc, char* argv[]) {
    SetConsoleOutputCP(CP_UTF8);

    if (argc < 2) {
        printUsage(argv[0]);
        return 1;
    }

    std::string cmd = argv[1];
    if (cmd == "-h" || cmd == "--help" || cmd == "help") {
        printUsage(argv[0]);
        return 0;
    }

    NvApiLoader nv;
    if (!nv.load()) {
        return 1;
    }

    if (cmd == "status") {
        return cmdStatus(nv);
    }

    if (cmd == "set-dv" || cmd == "set-hdr10" || cmd == "set-off") {
        SetOptions opts{};
        if (!parseCommonOptions(argc, argv, 2, opts, true)) {
            return 1;
        }
        NV_HDR_MODE mode = NV_HDR_MODE_OFF;
        if (cmd == "set-dv") mode = NV_HDR_MODE_DOLBY_VISION;
        else if (cmd == "set-hdr10") mode = NV_HDR_MODE_UHDA;
        else if (cmd == "set-off") mode = NV_HDR_MODE_OFF;
        return cmdSetMode(nv, mode, opts);
    }

    if (cmd == "set-mode") {
        if (argc < 3) {
            std::cerr << "[ERROR] set-mode requires <mode_int>\n";
            return 1;
        }
        NvU32 rawMode = 0;
        if (!parseU32(argv[2], rawMode)) {
            std::cerr << "[ERROR] Invalid mode integer: " << argv[2] << "\n";
            return 1;
        }
        SetOptions opts{};
        if (!parseCommonOptions(argc, argv, 3, opts, true)) {
            return 1;
        }
        return cmdSetMode(nv, static_cast<NV_HDR_MODE>(rawMode), opts);
    }

    if (cmd == "watch") {
        NvU32 intervalMs = 250;
        bool enforce = false;
        SetOptions opts{};

        int idx = 2;
        if (idx < argc && argv[idx][0] != '-') {
            if (!parseU32(argv[idx], intervalMs)) {
                std::cerr << "[ERROR] Invalid interval_ms: " << argv[idx] << "\n";
                return 1;
            }
            ++idx;
        }

        // Filter out --enforce and pass rest to common parser
        std::vector<char*> filtered;
        filtered.push_back(argv[0]);
        for (int i = idx; i < argc; ++i) {
            if (std::strcmp(argv[i], "--enforce") == 0) {
                enforce = true;
            } else {
                filtered.push_back(argv[i]);
            }
        }
        if (!parseCommonOptions(static_cast<int>(filtered.size()), filtered.data(), 1, opts, false)) {
            return 1;
        }
        return cmdWatch(nv, intervalMs, enforce, opts);
    }

    std::cerr << "[ERROR] Unknown command: " << cmd << "\n\n";
    printUsage(argv[0]);
    return 1;
}
