# DVFull

**Lock Windows 11 Dolby Vision (LLDV) in HDR10 games without breaking hardware G-Sync / VRR — works on both 10-bit (DP/HDMI) and 12-bit (HDMI) outputs, zero third-party dependencies, portable native C++.**

## The Problem

On Windows 11 with NVIDIA GPUs and Dolby Vision OLED monitors (such as the **Alienware AW3225QF**, ASUS PG32UCDM, LG OLED TVs, etc.), the desktop runs in **Dolby Vision (LLDV)** — but the moment you launch a native HDR10 game, the game calls `IDXGISwapChain4::SetHDRMetaData` with its own static metadata. The NVIDIA driver immediately drops Dolby Vision VSIF and switches the display to **HDR10 (`DisplayHDR True Black`)**, causing:
- Black-screen flicker on launch and on every `Alt+Tab` or overlay pop-up
- Different EOTF tracking / color calibration between desktop (DV Dark) and game (HDR10)

## What DVFull Does

- **Locks Dolby Vision (LLDV)** (preserving your current 10-bit or 12-bit RGB output) across DX11 and DX12 HDR10 games (`R10G10B10A2` PQ and `R16G16B16A16F` scRGB) with **zero flicker** on launch and `Alt+Tab`.
- **Preserves full hardware G-Sync / VRR** (`Hardware: Independent Flip` untouched — no overlay windows, no DWM composition fallback, no virtual displays).
- **Auto-captures your Windows 11 DV desktop metadata template & display peak brightness** live via NVAPI on startup (no hardcoded monitor assumptions; survives future Windows/driver updates).
- **Zero-latency Passthrough (`0.00 ms`)** plus optional **Xbox-style GPU Tone-Mapping** (`Static Meta BT.2390` and per-frame `Dynamic L1` scene peak analysis) switchable on the fly.
- **In-shader Micro-OSD** rendered inside the game's own swapchain pass (no separate overlay window, zero G-Sync impact) + **System Tray daemon (`dv_tray.exe`)** with live status window for a second monitor.
- **Bonus — Software `HDR10+ Gaming` unlock (e.g. Cyberpunk 2077):** optionally spoofs `NV_HDR_CAPABILITIES_V3` (including CTA-861 HDR10+ Gaming VSVDB byte `0x59`) and NVAPI output/colorspace calls so games with native `HDR10+ Gaming` engage their Source-Based Tone Mapping directly into `DV Dark` — on an unmodified EDID.

---

## ⚠️ Anti-Cheat & Antivirus Notice (Read Before Use)

`dv_hook.dll` uses DLL injection (`LoadLibraryW` via `CreateRemoteThread`), DXGI/D3D12 vtable hooks, and NVAPI inline hooks inside the target game process.

- **Use ONLY for single-player / offline HDR games** (e.g. *The Witcher 3*, *Cyberpunk 2077*, *Alan Wake 2*, etc.).
- **Do NOT add anti-cheat or online multiplayer games** (VAC / CS2, EAC, BattlEye, Vanguard, Ricochet, Javelin, Path of Exile 2, etc.) to `dv_games.txt`.
- By default, `dv_tray.exe` runs in strict **Whitelist mode** (`Auto-Detect` OFF) and never opens or touches processes not listed in `dv_games.txt`.
- **Windows SmartScreen / Defender:** Because the release binaries are unsigned and use standard DLL injection APIs, SmartScreen or antivirus heuristics may flag them as a false positive. All official release zips are built transparently from this repository via [GitHub Actions](.github/workflows/release.yml) (with `SHA256SUMS.txt`), or you can inspect the code and build locally in ~10 seconds (instructions below).

---

## Quick Start

1. Download a release (or build from source — see below) so `dv_tray.exe` and `dv_hook.dll` are in the same folder.
2. Make sure Windows 11 HDR + Dolby Vision is active on your desktop.
3. Run **`dv_tray.exe`**.
   - On first run it creates `dv_games.txt` (whitelist) and `dv_hook.ini` next to the `.exe`.
   - Right-click the tray icon → **Edit dv_games.txt** and add the `.exe` names of your single-player HDR games (one per line), then click **Reload Config & Whitelist**.
4. Launch your game normally — `dv_tray.exe` injects `dv_hook.dll` automatically.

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
| **`0`** | **Passthrough** *(default)* | **`0.00 ms`** | Best for most games & monitors whose DV Dark engine already rolls off cleanly (e.g. AW3225QF DM v4 up to ~1000–1200 nits) or games calibrated to your panel peak. Shader is completely skipped once the 3s toast fades. |
| **`1`** | **Static Meta (BT.2390)** | ~0.12 ms | Uses the game's real intercepted `MaxCLL` / `MaxMasteringLuminance` to roll highlights smoothly into your display peak. |
| **`2`** | **Dynamic L1 (Xbox-style)** | ~0.15 ms | Per-frame GPU Compute Shader measures live scene peak (L1) with temporal smoothing and applies hue-preserving BT.2390 into your display peak. Useful for games that blast 2000–4000 nit unmapped highlights. |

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

> **Note on NVIDIA driver updates:** Core DXGI hooks (`SetHDRMetaData`, `SetColorSpace1`, `Present`, `ExecuteCommandLists`) are driver-version independent. The NVAPI inline hooks verify exact function prologues before patching, so if a future NVIDIA driver changes a prologue, the hook safely skips patching that NVAPI function without crashing the game (logged in `%TEMP%\dv_hook_<pid>.log`).

---

## Project Components

| Binary | Source | Purpose |
| :--- | :--- | :--- |
| **`dv_tray.exe`** | `dv_tray.cpp` | System tray daemon, whitelist watcher, color-coded icon, Live Status Window, desktop DV template capturer |
| **`dv_hook.dll`** | `dv_hook.cpp` | In-process DX11/DX12/NVAPI hook, GPU BT.2390/L1 tone-mapper, in-shader 5×7 Micro-OSD |
| **`dv_run.exe`** | `dv_run.cpp` | CLI launcher/injector for testing (`dv_run.exe <game.exe> [args]`, `--pid`, `--attach`, `--watch`) |
| **`dvfull.exe`** | `main.cpp` | Standalone NVAPI HDR/Dolby Vision diagnostic CLI (`dvfull.exe status`, `watch`, `set-dv`, `set-hdr10`) |
| **`dx12_dv_test.exe`** | `dx12_dv_test.cpp` | Minimal DX12 Independent Flip + G-Sync FPS-sweep test app (`scRGB` and `--pq --with-metadata`) |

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
