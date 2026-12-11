#pragma once

#include <windows.h>
#include <cstdint>

constexpr uint32_t kDvSharedMagic = 0x44564632u;  // "DVF2"
constexpr uint32_t kDvSharedVersion = 2u;
constexpr wchar_t kDvSharedMapName[] = L"Local\\DVFull_SharedState_v2";

enum DvBackendType : uint32_t {
    DV_BACKEND_NONE = 0,
    DV_BACKEND_DX11 = 1,
    DV_BACKEND_DX12 = 2,
    DV_BACKEND_DX12_NO_QUEUE = 3
};

struct DvSharedState {
    uint32_t magic;
    uint32_t version;

    // Commands from dv_tray.exe -> dv_hook.dll
    volatile LONG desiredMode;            // -1 = untouched, 0/1/2 = requested mode
    volatile LONG commandSeq;             // bumped when tray sets desiredMode
    volatile LONG toggleOsdSeq;           // bumped when tray toggles persistent HUD

    // Telemetry from dv_hook.dll -> dv_tray.exe
    uint32_t activePid;
    uint64_t lastUpdateTickMs;
    int32_t  currentMode;                 // 0 = Passthrough, 1 = StaticMeta, 2 = DynamicL1
    uint32_t backend;                     // DvBackendType
    uint32_t width;
    uint32_t height;
    uint32_t format;
    uint32_t colorSpace;
    uint32_t hasGameMetadata;
    float    gameMaxMasterNits;
    uint32_t gameMaxCLL;
    uint32_t gameMaxFALL;
    float    targetPeakNits;
    uint32_t persistentOsd;
    volatile LONG reloadConfigSeq;        // bumped when tray updates dv_hook.ini (e.g. hotkeys)
    char     exeName[64];

    // Live Windows 11 Dolby Vision desktop metadata template captured by dv_tray.exe
    uint32_t hasDvTemplate;               // 1 if dvMastering[] contains a live desktop capture
    float    autoTargetPeakNits;          // Auto-detected display peak nits from NVAPI/Windows HDR
    uint16_t dvMastering[12];             // R(x,y), G(x,y), B(x,y), W(x,y), maxMaster, minMaster, maxCLL, maxFALL
};

class DvSharedMemory {
public:
    bool openOrCreate() {
        if (view_) return true;
        hMap_ = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
                                   0, sizeof(DvSharedState), kDvSharedMapName);
        if (!hMap_) return false;
        bool existed = (GetLastError() == ERROR_ALREADY_EXISTS);
        view_ = static_cast<DvSharedState*>(
            MapViewOfFile(hMap_, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(DvSharedState)));
        if (!view_) {
            CloseHandle(hMap_);
            hMap_ = nullptr;
            return false;
        }
        if (!existed || view_->magic != kDvSharedMagic || view_->version != kDvSharedVersion) {
            ZeroMemory(view_, sizeof(DvSharedState));
            view_->magic = kDvSharedMagic;
            view_->version = kDvSharedVersion;
            view_->desiredMode = -1;
        }
        return true;
    }

    DvSharedState* ptr() const { return view_; }

    ~DvSharedMemory() {
        if (view_) UnmapViewOfFile(view_);
        if (hMap_) CloseHandle(hMap_);
    }

private:
    HANDLE hMap_ = nullptr;
    DvSharedState* view_ = nullptr;
};
