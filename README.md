# Liquid Notch

A lightweight, native C++20 Windows desktop notch with real-time **Direct3D 11 Snell's Law liquid-glass refraction**, **WASAPI sub-bass 3D ripples**, **live synced lyrics**, **cursor-tracking idle eyes**, and **one-click in-app auto-updates** — built with zero Electron/WebView overhead and zero disk caching.

> **Demo Tip:** Drag and drop a short `.mp4` or `.gif` screen recording here in GitHub's README editor to showcase the liquid-glass refraction, eye-to-title transfusion, and bouncing vinyl player.

---

## Features

- **Real-Time Liquid Glass Physics (D3D11 + HLSL):** Captures the live desktop behind the notch via GPU-to-GPU DXGI Desktop Duplication and renders curved Snell's Law light bending, RGB chromatic dispersion, and a dark-top to translucent-bottom optical gradient.
- **Flush Top-Edge Notch & True Click-Through:** Anchored flush against the top edge of the display with outward-curving concave fillets and cross-process click-through outside the live notch silhouette.
- **Audio-Reactive 3D Sub-Bass Ripples:** Passively monitors system audio via WASAPI Loopback using a 95 Hz 2nd-order Butterworth filter (auto-switches when plugging in headphones or Bluetooth) to emit crisp single-crest 3D liquid waves on deep bass hits.
- **Cursor-Tracking Eyes & Liquid Transfusion:**
  - **Idle:** Blinking eyes smoothly track your cursor anywhere across the screen.
  - **Playing:** Eyes melt via a GPU metaball transition into the centered song title, which floats and physically bends on top of the rippling water surface while the notch width adapts dynamically to the track name.
- **Split Expanded Media Player & Synced Lyrics:**
  - **Left Pane:** Rotating vinyl album disc that bounces along the Z-axis on bass hits, animated wavy progress scrubber, and non-focus-stealing Prev / Play-Pause / Next controls.
  - **Right Pane:** In-memory synced lyrics fetched from [LRCLIB](https://lrclib.net/) (0 bytes cached on disk), smooth scrollbar-free mouse-wheel scrolling, and **click-any-line to seek & play**.
- **In-Notch Settings & System Tray:**
  - **Bass Wave Intensity** (`0%–200%`) with live preview ripples.
  - **Liquid Glass Transparency** (`Solid` obsidian with glassy edges to `100%` full transparent liquid glass).
  - **Start with Windows** toggle (`HKCU\...\Run`).
  - **Check Updates** button with live status.
- **Seamless One-Click In-App Auto-Updates:** Periodically checks GitHub Releases (ETag-cached), displays an in-notch update notification (**Update Now** / **Later**), verifies downloads cryptographically against `SHA256SUMS.txt` via Windows CNG (`bcrypt`), and atomically replaces the running executable in place while keeping all saved preferences intact.
- **Fullscreen Auto-Hide:** Automatically tucks away when games or fullscreen videos are active.

---

## Download & Run

1. Open the **[Releases](https://github.com/probalkar/Liquid-Notch/releases)** page.
2. Download **`LiquidNotch.exe`** (standalone portable executable) or **`LiquidNotch-v1.0.0-win64.zip`**.
3. Run `LiquidNotch.exe` — no installer or VC++ Redistributable required.

> **Windows SmartScreen Note:** Because this is a free, unsigned open-source executable, Windows Defender SmartScreen may display a prompt on first launch. Click **More info → Run anyway**, verify the hash against `SHA256SUMS.txt`, or build directly from source below.

---

## Controls & Shortcuts

| Action | Behavior |
| :--- | :--- |
| **Hover over notch** | Smoothly expands into the Media + Synced Lyrics card |
| **Scroll on right pane** | Scroll lyrics manually (auto-sync resumes after 3.5 s) |
| **Click any synced lyric** | Jumps the song straight to that lyric and starts playing |
| **Drag wavy progress bar** | Scrub playback position with zero snap-back |
| **Click top-right gear icon** | Pins the Settings panel open (click `X` or outside to close) |
| **Tray Icon (Left / Right Click)** | Open Settings, Check for Updates, Start with Windows, Screenshot Freeze, or Exit |
| **`Ctrl + Shift + P`** | Toggle **Screenshot Freeze** (freezes backdrop so the notch appears in screenshots) |

---

## System Requirements & Footprint

- **OS:** Windows 10 (1903+) or Windows 11 (x64) with a Direct3D 11 GPU
- **Memory:** ~18–35 MB Private RAM, ~8–16 MB Dedicated VRAM
- **CPU:** ~0–0.2% idle, ~0.5–1.5% during active 60fps playback
- **Disk:** 0 bytes of runtime cache (settings persisted in `HKCU\Software\LiquidNotch`)

---

## Building from Source

Requires **CMake 3.24+**, **Visual Studio 2022/2026 Build Tools** (Desktop development with C++), and the **Windows 10/11 SDK**.

```powershell
git clone [https://github.com/](https://github.com/)probalkar/Liquid-Notch.git
cd Liquid-Notch
.\build.ps1 -Run