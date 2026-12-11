# DVFull

**Lock Windows 11 Dolby Vision (LLDV) in HDR10 games while preserving hardware G-Sync / VRR — supports both 10-bit (DP/HDMI) and 12-bit (HDMI) outputs, no bundled third-party libraries, portable native C++.**

## The Problem

On Windows 11 with NVIDIA GPUs and Dolby Vision OLED monitors (such as the **Alienware AW3225QF**, ASUS PG32UCDM, LG OLED TVs, etc.), the desktop runs in **Dolby Vision (LLDV)** — but the moment you launch a native HDR10 game, the game calls `IDXGISwapChain4::SetHDRMetaData` with its own static metadata. The NVIDIA driver immediately drops Dolby Vision VSIF and switches the display to **HDR10 (`DisplayHDR True Black`)**, causing:
- Black-screen flicker on launch and on every `Alt+Tab` or overlay pop-up
- Different EOTF tracking / color calibration between desktop (DV Dark) and game (HDR10)

## What DVFull Does

- **Locks Dolby Vision (LLDV)** (preserving your current 10-bit or 12-bit RGB output) across DX11 and DX12 HDR10 games (`R10G10B10A2` PQ and `R16G16B16A16F` scRGB), eliminating mode-switch flicker on launch and `Alt+Tab` in tested games and drivers.
- **Preserves hardware G-Sync / VRR** in tested setups by keeping `Hardware: Independent Flip` intact (no overlay windows, no DWM composition fallback, no virtual displays).
- **Auto-captures your Windows 11 DV desktop metadata template & display peak brightness** live via NVAPI on startup (reads the primary display rather than hardcoding a single monitor).
- **Zero extra GPU shader pass in Passthrough mode** (only minimal CPU overhead in the `Present` hook), plus optional **Xbox-style GPU Tone-Mapping** (`Static Meta BT.2390` and approximate per-frame `Dynamic L1` scene peak analysis) switchable on the fly.
- **In-shader Micro-OSD** rendered inside the game's own swapchain pass (no separate overlay window) + **System Tray daemon (`dv_tray.exe`)** with Live Status and Hotkey Settings windows.
- **Bonus — Software `HDR10+ Gaming` unlock (e.g. Cyberpunk 2077):** optionally spoofs `NV_HDR_CAPABILITIES_V3` (including CTA-861 HDR10+ Gaming VSVDB byte `0x59`) and NVAPI output/colorspace calls so games with native `HDR10+ Gaming` engage their Source-Based Tone Mapping directly into `DV Dark` — on an unmodified EDID.

---

## ⚠️ Anti-Cheat & Antivirus Notice (Read Before Use)

`dv_hook.dll` uses DLL injection (`LoadLibraryW` via `CreateRemoteThread`), DXGI/D3D12 vtable hooks, and NVAPI inline hooks inside the target game process.

- **Use ONLY for single-player / offline HDR games** (e.g. *The Witcher 3*, *Cyberpunk 2077*, *Alan Wake 2*, etc.).
- **Do NOT add anti-cheat or online multiplayer games** (VAC / CS2, EAC, BattlEye, Vanguard, Ricochet, Javelin, Path of Exile 2, etc.) to `dv_games.txt`.
- By default, `dv_tray.exe` runs in strict **Whitelist mode** (`Auto-Detect` OFF) and never opens or touches processes not listed in `dv_games.txt`.
- **Windows SmartScreen / Defender:** Because the release binaries are unsigned and use standard DLL injection APIs, SmartScreen or antivirus heuristics may flag them as a false positive. All official release zips are built transparently from this repository via [GitHub Actions](.github/workflows/release.yml) (with `SHA256SUMS.txt`; CI verifies compilation/packaging on GitHub-hosted runners rather than live GPU tests), or you can inspect the code and build locally in ~10 seconds (instructions below).

---

## Quick Start

1. Download a release (or build from source — see below) so `dv_tray.exe` and `dv_hook.dll` are in the same folder.
2. Make sure Windows 11 HDR + Dolby Vision is active on your desktop.
3. Run **`dv_tray.exe`**.
   - On first run it creates `dv_games.txt` (whitelist) and `dv_hook.ini` next to the `.exe`.
   - Right-click the tray icon → **Edit dv_games.txt** and add the `.exe` names of your single-player HDR games (one per line), then click **Reload Config & Whitelist**.
4. Launch your game normally — `dv_tray.exe` injects `dv_hook.dll` automatically.

### Injection Modes: `dv_tray.exe` vs `dv_run.exe`

- **`dv_tray.exe` (Whitelist / Auto-Detect):** Convenient background watcher. Whitelist polling (`200 ms`) usually attaches early before swapchain creation; `Auto-Detect` waits until a large DX11/DX12 window appears and may miss the game's very first `SetColorSpace1` / `SetHDRMetaData` transition (toggling HDR off/on in-game or switching fullscreen/borderless recovers it).
- **`dv_run.exe <path\to\game.exe> [args...]` (Early Injection):** Creates the process suspended, injects and initializes `dv_hook.dll` before the game's entry point runs, and then resumes execution. Prefer `dv_run.exe` if a game initializes HDR too early for `dv_tray.exe` to catch.

### In-Game Hotkeys (Configurable via Tray Menu or `dv_hook.ini`)

Right-click the tray icon → **Configure Hotkeys...** (or click the hotkey bar in the **Live Status** window) to rebind or clear any hotkey interactively — changes are saved to `dv_hook.ini` and applied to running games immediately without restarting.

Defaults work on every keyboard layout (including 60%/65%/75% keyboards without `End`/`PgUp`) and avoid `F5`/`F9` (Quick Save/Load in RPGs like Cyberpunk 2077) and `Alt+Z`/`Alt+R` (NVIDIA Overlay):

| Default Hotkey | INI Key | Action |
| :--- | :--- | :--- |
| **`Ctrl + Alt + [`** | `hotkey_cycle_mode` | Cycle tone-mapping mode (`0: Passthrough` → `1: Static Meta` → `2: Dynamic L1`) |
| **`Ctrl + Alt + ]`** | `hotkey_toggle_hud` | Toggle persistent in-shader Micro-HUD (shows active mode, API, game metadata & live GPU `L1 PEAK`) |
| **`Ctrl + Alt + \`** | `hotkey_reload_ini` | Hot-reload `dv_hook.ini` (including updated hotkeys) without restarting the game |

Manual `dv_hook.ini` syntax: `[Ctrl+][Alt+][Shift+][Win+]<Key>` (case-insensitive) or `None` / `Off` to disable. Supports `A`–`Z`, `0`–`9`, `F1`–`F24`, `Num0`–`Num9`, `Insert`/`Ins`, `Delete`/`Del`, `Home`, `End`, `PageUp`/`PgUp`, `PageDown`/`PgDn`, `Pause`, `ScrollLock`, punctuation keys (`[`, `]`, `\`, `-`, `=`, `Semicolon`, etc.), or raw hex virtual-key codes (e.g. `0x78`). Exact modifier matching is enforced so combos never misfire on single-key presses.

### Tone-Mapping Modes

| Mode | Name | GPU Overhead | When to Use |
| :---: | :--- | :---: | :--- |
| **`0`** | **Passthrough** *(default)* | **No GPU shader pass** | Best for most games & monitors whose DV Dark engine already rolls off cleanly (e.g. AW3225QF DM v4 up to ~1000–1200 nits) or games calibrated to your panel peak. GPU shader is completely skipped once the 3s toast fades (only minimal CPU work in `Present`). |
| **`1`** | **Static Meta (BT.2390)** | ~0.12 ms | Uses the game's real intercepted `MaxCLL` / `MaxMasteringLuminance` to roll highlights smoothly into your display peak. |
| **`2`** | **Dynamic L1 (Xbox-style)** | ~0.15 ms | Per-frame GPU Compute Shader estimates live scene peak (L1) using an approximate `160×90` grid sample with temporal smoothing and applies hue-preserving BT.2390 into your display peak. Useful for games that blast 2000–4000 nit unmapped highlights. |

### Configuration (`dv_hook.ini`)

```ini
[General]
; 0 = Passthrough (0.00ms, DV lock only), 1 = StaticMeta BT.2390, 2 = DynamicL1
mode = 0

; 0 or auto = auto-detect display peak nits from Windows HDR / NVAPI (or specify e.g. 499.0)
target_peak_nits = 0

; Fallback source peak when a game omits valid MaxCLL/MaxMastering
fallback_source_peak_nits = 1000.0

; Dynamic L1 temporal smoothing speeds (0.01..1.0)
l1_adapt_up = 0.15
l1_adapt_down = 0.05
l1_max_nits = 4000.0

preserve_hue = 1
hotkey_beep = 1
osd_toast_sec = 3.0
osd_startup_toast = 1

; Spoof NVAPI HDR10+ Gaming capabilities/output mode (e.g. Cyberpunk 2077)
spoof_hdr10plus_gaming = 1
spoof_hdr10plus_ext = 0x59

; Configurable in-game hotkeys (also editable via Tray -> Configure Hotkeys..., or set to None)
hotkey_cycle_mode = Ctrl+Alt+[
hotkey_toggle_hud = Ctrl+Alt+]
hotkey_reload_ini = Ctrl+Alt+\
```

---

## How It Works Under the Hood

1. **Why NVIDIA drops Dolby Vision:** When Windows 11 runs in Dolby Vision (LLDV), DWM programs a specific system HDR10 metadata signature (`MaxMastering=1000`, `MaxCLL=1022`, `MaxFALL=938`, plus system primaries) that tells `nvlddmkm` to keep transmitting the LLDV VSIF over 10-bit/12-bit RGB. When a game calls `SetHDRMetaData` with different values, `nvlddmkm` switches the HDMI/DP InfoFrame to static HDR10.
2. **Dynamic template capture:** On startup (while on the DV desktop), `dv_tray.exe` reads the live `NV_HDR_COLOR_DATA_V2` via `NvAPI_Disp_HdrColorControl(NV_HDR_CMD_GET)` and publishes it to `Local\DVFull_SharedState_v2` along with the display's auto-detected peak brightness (`NvAPI_Disp_GetHdrCapabilities` V3 with `driverExpandDefaultHdrParameters=1`). Standalone `dv_run.exe` launches also capture it directly in `DvHookInit()`.
3. **Interception without breaking VRR:** `dv_hook.dll` saves the game's real metadata for the optional BT.2390 tone-mapper, forwards the captured DV desktop template to DXGI/NVAPI, and runs any optional tone-mapping + Micro-OSD directly inside the game's existing DX12/DX11 swapchain presentation pass — keeping `Hardware: Independent Flip` and hardware G-Sync intact.
4. **HDR10+ Gaming unlock:** Hooks `NvAPI_Disp_GetHdrCapabilities`, `NvAPI_Disp_GetOutputMode`, `NvAPI_Disp_SetOutputMode`, `NvAPI_Disp_GetSourceColorSpace`, `NvAPI_Disp_SetSourceColorSpace`, and `NvAPI_Disp_SetSourceHdrMetadata`. Passing the CTA-861 HDR10+ Gaming VSVDB capability byte `0x59` at `NV_HDR_CAPABILITIES_V3+0x3C` satisfies Cyberpunk 2077's internal HDR10+ Gaming path while keeping the physical output locked to `DV Dark`.

> **Note on NVIDIA driver updates:** Core DXGI hooks (`SetHDRMetaData`, `SetColorSpace1`, `Present`, `ExecuteCommandLists`) are driver-version independent. The NVAPI inline hooks suspend sibling threads and verify exact function prologues before patching; if a future NVIDIA driver changes a function's prologue, that specific NVAPI hook is safely skipped (logged in `%TEMP%\dv_hook_<pid>.log`), meaning NVAPI-specific features like `HDR10+ Gaming` spoof may stop working while the core DXGI path stays safe.

---

## Verified Compatibility

| GPU | Monitor | OS / Driver | Title / App | API / Format | VRR / G-Sync | Notes |
| :--- | :--- | :--- | :--- | :--- | :---: | :--- |
| RTX 5090 | Alienware AW3225QF (4K 240 Hz, 12-bit RGB HDMI 2.1) | Windows 11 24H2 (26100) / NVIDIA `621.47` | *The Witcher 3* | DX12 / PQ10 | Confirmed | DV Dark locked, no launch/Alt+Tab flicker |
| RTX 5090 | Alienware AW3225QF | Windows 11 24H2 (26100) / NVIDIA `621.47` | *Cyberpunk 2077* | DX12 / PQ10 + DLSS FG | Confirmed | DV Dark locked + native `HDR10+ Gaming` ON on unmodified EDID |
| RTX 5090 | Alienware AW3225QF | Windows 11 24H2 (26100) / NVIDIA `621.47` | *Baldur's Gate 3* | DX11 & Vulkan (DXGI interop) / PQ10 | Confirmed | DV Dark locked, Steam Overlay compatible, DX11 & DX12 tone-mappers verified |
| RTX 5090 | Alienware AW3225QF | Windows 11 24H2 (26100) / NVIDIA `621.47` | `dx12_dv_test` | DX12 / PQ10 & scRGB | Confirmed | 70–170 FPS sweep, hardware Hz counter tracks dynamically |

*Tested on the setup above; community reports on other NVIDIA GPUs, 10-bit DisplayPort monitors, and games are welcome via Issues!*

---

## Known Limitations

- **NVIDIA GPUs only (AMD / Intel untested):** Live DV metadata template capture, auto-peak detection, and `HDR10+ Gaming` spoofing rely on `nvapi64.dll`. The core DXGI / DX11 / DX12 hook and tone-mapper layer is vendor-agnostic and skips NVAPI safely if absent, but LLDV lock behavior on AMD Radeon / Intel Arc drivers has not been tested — PRs and test reports for AMD/Intel are welcome.
- **Primary display assumption:** Automatic DV template and peak-brightness capture queries `NvAPI_DISP_GetGDIPrimaryDisplayId`. In multi-monitor setups, make your Dolby Vision display the Windows Primary monitor (or set `target_peak_nits` manually in `dv_hook.ini`).
- **One active game at a time:** Shared memory (`Local\DVFull_SharedState_v2`) holds a single active game telemetry/command slot. Running two hooked games simultaneously will share that slot.
- **Late injection (`Auto-Detect`):** If `dv_hook.dll` attaches after a game has already finished its initial `SetColorSpace1` / `SetHDRMetaData` calls, the initial HDR state may not be detected until the game recreates or updates its swapchain. Whitelist mode usually attaches early enough, while `dv_run.exe` provides guaranteed early capture before the game's entry point runs.
- **Dynamic L1 peak estimation:** Mode `2` samples a `160×90` grid (1 sample per cell) for ~0.15 ms GPU cost — very small specular highlights can fall between sample points.
- **`dvfull.exe` is a diagnostic CLI:** Subcommands such as `set-dv`, `set-hdr10`, `set-off`, and `watch --enforce` directly modify the display's NVAPI HDR state and are intended for troubleshooting only, not regular gaming use.

---

## Project Components

| Binary | Source | Purpose |
| :--- | :--- | :--- |
| **`dv_tray.exe`** | `dv_tray.cpp` | System tray daemon, whitelist watcher, color-coded icon, Live Status & Hotkey Settings windows, desktop DV template capturer |
| **`dv_hook.dll`** | `dv_hook.cpp` | In-process DX11/DX12/NVAPI hook, GPU BT.2390/L1 tone-mapper, in-shader 5×7 Micro-OSD |
| **`dv_run.exe`** | `dv_run.cpp` | Early-injection CLI launcher & watcher (`dv_run.exe <game.exe> [args]`, `--pid`, `--attach`, `--watch`) |
| **`dvfull.exe`** | `main.cpp` | Standalone NVAPI HDR/Dolby Vision **diagnostic** CLI (`status`, `watch`, `set-dv`, `set-hdr10`, `set-off`) |
| **`dx12_dv_test.exe`** | `dx12_dv_test.cpp` | Minimal DX12 Independent Flip + G-Sync test app *(source-only utility; not bundled in release ZIP)* |

---

## Building from Source (Windows, MSVC + CMake)

No external libraries, **no NVAPI SDK installation**, and **no VC++ Redistributable** required (NVAPI functions are resolved dynamically from `nvapi64.dll` via `nvapi_QueryInterface`, and Release builds link the CRT statically).

```powershell
# Standard PowerShell (with Visual Studio 2022/2026 Desktop C++ workload + CMake installed)
cmake -B build -A x64
cmake --build build --config Release
```

Release binaries will be placed in `build\Release\` (or `build\` if using `-G "NMake Makefiles" -DCMAKE_BUILD_TYPE=Release`).

## License

[MIT](LICENSE)
