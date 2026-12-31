# Slop Upscaling and Framegen (FSR4Standalone)

SKSE plugin targeting **Skyrim SE 1.5.97** and **Skyrim AE 1.6.x (up to 1.6.1170; tested on Skyrim AE 1.6.1170)**. **Skyrim VR and AE >= 1.6.1180 are not supported** (the plugin disables itself at load if detected). Replaces the game's TAA with an upscaler and adds frame generation. Works both with and without ENB (no Community Shaders required).

## Requirements
### Required
- **Skyrim SE (1.5.97)** or **Skyrim AE (1.6.x up to 1.6.1170)**
- **SKSE64** (matching your Skyrim version)
- **Address Library for SKSE Plugins** (matching your Skyrim version)
- **Windows 10/11 x64** and a **Shader Model 6.4+ GPU** (for AMD FSR, Intel XeSS, FSR FG, XeFG)
- **Frame Generation:** Borderless or Windowed mode and **120 Hz+** display (or `AllowBelow120Hz=true` in `FSR4Standalone.ini`)

### Optional / Hardware-Specific
- **SKSE Menu Framework** (optional — in-game menu and HUD overlay; falls back to D3D11 overlay if absent)
- **ENB** (supported — `Shift+Enter` editor widget, Native AA, and Render-Smaller modes)
- **AMD Adrenalin 26.10.1+** (needed on RX 6000 / RDNA 2 for FSR 4.1.2; otherwise falls back to FSR 3.1)
- **NVIDIA RTX GPU** (needed for DLSS, Reflex, and Neural Rendering; **RTX 40/50 series** for native DLSS-G)
- **NVIDIA `nvngx_dlssnr.dll` (310.8.x / 310.9.x)** (user-supplied for optional DLSS 5 Neural Rendering)
- **OptiScaler / DLSS-NR-on-AMD** (optional compatibility with GPU spoofing)

- Upscalers (switch live): AMD FSR 4 (FSR 3.1 fallback), Intel XeSS 3 (works in both ENB and Non-ENB), NVIDIA DLSS / DLAA (Non-ENB).
- Frame generators (FSR FG <-> XeFG switch live; DLSS-G needs a restart the first time): AMD FSR FG (+Anti-Lag 2, with live `AsyncCompute` toggle on the General tab), Intel XeFG (+XeLL), NVIDIA DLSS-G incl. multi-frame (+Reflex).
- NVIDIA DLSS 5 Neural Rendering (optional; supply nvngx_dlssnr.dll 310.8.x/310.9.x yourself).
- Performance overlay (rendered as an SKSE Menu Framework HUD widget when SMF is installed, with a D3D11 fallback) with individually toggleable items (version, real/shown FPS, frame time, 1% low,
  frame-time graph, upscaler, frame generator state, low latency, GPU, VRAM, CPU, RAM), conflicting-mod list,
  in-game log viewer and diagnostics export (SKSE log folder, FSR4Standalone_diagnostics_<time>.txt).
- Menu: header with active profile (ENB / Non-ENB), save state, restart list, and live status;
  three tabs - General (upscaling, frame generation, FPS limit, plus collapsible Advanced sections for
  fine-tuning, latency, VSync/limiters, inactive-profile pre-configuration, conflicts, and diagnostics),
  Overlay & Hotkeys, and Guide (plain-English descriptions), plus a Log page in the sidebar. Settings apply
  live unless marked [restart], what the GPU cannot run is greyed out with tooltips explaining why, and
  settings save when the menu closes.
- The ENB profile supports live AMD FSR <-> Intel XeSS switching in both Native AA and Render-Smaller modes;
  NVIDIA DLSS and Neural Rendering apply only without ENB.
- FPS cap on shown frames, enforced last before the display (XeLL paces it with XeFG), VSync override,
  live Force Override VSync & FPS Cap, and a list of other active limiters (game VSync, SSE Display Tweaks, ENB, RTSS, FPS Stabilizer).
- With ENB: supports Native AA and Render-Smaller modes, live controls in both SKSE Menu Framework and
  ENB's `Shift+Enter` editor widget, and history reset on ENB reloads. Frame generation keeps working on top of the ENB image.
- ENB profile ([ENB] in the ini, used only with ENB): own FSR version and sharpness; 'Render smaller for more
  FPS' renders the game and ENB at a smaller size and FSR enlarges it. With Native-resolution UI, the UI that
  ENB collects in its own texture is drawn at full resolution into a separate layer instead; FSR upscales the
  UI-free ENB frame and the layer is laid on top (the approach of PureDark's Skyrim-Upscaler and Theo's
  Render Pipeline). Texture sharpening keeps textures crisp.
  Without ENB, presets render only the 3D world smaller and switch live.
- GPU time of anti-aliasing and frame generation in the overlay and menu.
- Optional GPU spoofing: reports an RTX 4090 to NVIDIA components only, for DLSS-on-AMD layers.
- Frame generator GPU support:
  - AMD FSR FG: any GPU (Shader Model 6.4+).
  - Intel XeFG: best on Intel Arc; runs on other Shader Model 6.4+ GPUs, but heavy on AMD.
  - NVIDIA DLSS-G: NVIDIA RTX 40/50 series only (or a DLSS-on-AMD layer plus GPU spoofing).
- Upscaler GPU support: AMD FSR and Intel XeSS run on any Shader Model 6.4+ GPU. NVIDIA DLSS, Reflex and
  Neural Rendering need an RTX GPU, or a DLSS-on-AMD layer (DLSS-NR-on-AMD / OptiScaler) plus GPU spoofing.

- AMD FidelityFX SDK 2.4 runtime DLLs ship in `SKSE/Plugins/FSR4Standalone/`. On RX 6000 (RDNA 2) FSR 4.1.2
  needs Adrenalin 26.10.1 or newer; otherwise the runtime falls back to FSR 3.1.
- Settings: `SKSE/Plugins/FSR4Standalone.ini`, or the in-game page in SKSE Menu Framework (optional). Every save also writes a backup copy to `FSR4Standalone_settings.ini` in your SKSE log folder (`Documents\My Games\Skyrim Special Edition\SKSE\`) so your settings survive mod updates; delete that backup copy before reinstalling if you want a clean reset to defaults (deleting only `FSR4Standalone.ini` will restore your saved settings from the backup on the next start).
  > **Note on Manual INI Edits:** `FSR4Standalone.ini` is wrapped in `SLOP_INI_BEGIN` and `SLOP_INI_END` marker lines to protect against truncated saves—do not remove them. If the closing marker is missing or the file is cut off, the plugin automatically restores your last backup and saves the damaged file as `FSR4Standalone_corrupt.ini` in the SKSE log folder.
- Frame generation needs borderless/windowed mode and 120 Hz+ (or AllowBelow120Hz=true).
- Frame generation switches itself off when another frame generator is installed (ENB Frame Generation,
  DynamicShaderFrameGen, PureDark Upscaler, OptiScaler, Community/Open/Bottled Shaders frame generation).
  Under ENB/ReShade the plugin hooks below them (System32 d3d11.dll): they render into its swap chain and
  frame generation runs on the finished image. [FrameGeneration] ReplaceSwapChain=false leaves the swap
  chain to them (upscaling only).

## Using with OptiScaler (Optional)
- OptiScaler is **not** bundled; download it separately.
- Place OptiScaler's files in `Data\OptiScaler\` (directly or as a regular MO2 mod) and rename OptiScaler's DLL to **`OptiScaler.asi`** (documented non-proxy mode; `OptiScaler.dll` is a warned fallback).
- Recommended `Data\OptiScaler\OptiScaler.ini` settings for Skyrim (or use the in-game **OptiScaler** tab in SKSE Menu Framework → **Apply Skyrim Safe Defaults**):
  - `[FSR] FsrAgilitySDKUpgrade=false` (prevents `0x887E0003` D3D12 init failure)
  - `[Menu] OverlayMenu=true` + `[Hotfix] ManualInputPolling=true` (keeps OptiScaler FG active while avoiding `WndProc` crashes with other SKSE ImGui mods)
  - `[Upscalers] Dx12Upscaler=fsr31` (or `xess`/`dlss` if those DLLs are supplied)
  - `[FrameGen] Enabled=true`, `FGInput=fsrfg`, `FGOutput=fsrfg` (the plugin auto-selects FFX FG + real HUD-less feed when `FGInput=fsrfg` to prevent UI shaking, or plain passthrough when `FGInput=upscaler`; `FGInput=fsrfg` needs an `FGOutput`, e.g. `fsrfg`)
  - `[FSRFG] FramePacingTuning=false` (smoother frame pacing; `[FSRFG] AllowAsync` is left to your choice — worth trying both `true` and `false` depending on your GPU)
- The **OptiScaler** tab in SKSE Menu Framework lets you edit every section/key in `Data\OptiScaler\OptiScaler.ini` in-place (preserving comments, creating a one-time `.bak` backup, with a search filter and single-key hotkey picker), and the performance overlay shows what OptiScaler is actively handling (e.g. `OptiScaler: Upscaling (fsr31) + FG (fsrfg)`).
- Enable **OptiScaler** in the in-game menu (or `[OptiScaler] Enabled=true` in `FSR4Standalone.ini`) and restart Skyrim.
- The plugin's upscaler setting selects OptiScaler's **input**; choose the **output** upscaler and FG inside OptiScaler (`Insert`, configurable via `ShortcutKey` in `OptiScaler.ini`).
- Keep only one FPS limiter / latency tool active (do not stack the plugin's FPS cap with OptiScaler / Fakenvapi / Anti-Lag 2).
- **RDNA 2 note:** OptiScaler releases do not bundle FSR 4 INT8; on RX 6000 GPUs, the plugin's own built-in FSR 4 path remains the better default unless you place the INT8 upscaler DLL in `Data\OptiScaler\`.

Build: `build.bat` on the dev VM (VS 2022 Build Tools, vcpkg at C:\vcpkg). Output: C:\dev\_build\FSR4Standalone\dist.
Dependencies: `fetch_deps.bat` downloads NVIDIA Streamline 2.14.16 to C:\dev\_deps; XeSS 3 comes from C:\dev\xess.
Release zips: `package.bat` -> C:\dev\_releases\FSR4Standalone (main mod zip, optional `.pdb` symbols zip for crash reports, and source zip). The two large AMD DLLs come from the local FidelityFX SDK 2.4.0.
## Credits & Licenses
- **License:** `GPL-3.0-or-later` (see `LICENSE`). Render-path techniques follow **Community Shaders** (`GPL-3.0`).
- **Mods & Techniques Credited:**
  - **Community Shaders** (`GPL-3.0`) — render-path techniques
  - **PureDark's Skyrim-Upscaler** — Native-resolution UI layering approach
  - **Theo's Render Pipeline** — Native-resolution UI layering & sRGB/linear handling
  - **ENB** (Boris Vorontsov) — `d3d11.dll` wrapper interop & `Shift+Enter` editor bridge
  - **SKSE64** (SKSE Team) & **Address Library for SKSE Plugins** (meh321)
  - **SKSE Menu Framework** (`MIT`)
  - **SSE Display Tweaks** — detected/reported in FPS limiter diagnostics
  - **OptiScaler / DLSS-NR-on-AMD** — optional GPU-spoofing compatibility
- **Third-Party SDKs & Libraries:**
  - **CommonLibSSE-NG** (`CharmedBaryon/CommonLibSSE-NG`, `MIT` / `GPL-3.0-or-later`)
  - **AMD FidelityFX SDK 2.4.0** (`MIT`, `extern/FidelityFX/LICENSE.md`) & **AMD Anti-Lag 2**
  - **Intel XeSS 3 SDK** (`MIT`, `extern/xess`)
  - **NVIDIA Streamline SDK 2.14.16** (NVIDIA RTX SDK license, `extern/streamline/license.txt`)
  - **Microsoft Detours**, **`d3dx12.h`** (`MIT`), **spdlog**, **fmt**, **rapidcsv**

## AI Disclosure
- **AI Assisted:** Developed with AI coding assistance (Claude / LLM tooling) for C++ SKSE plugin code, graphics backend integration, UI, and documentation.
