# Smart Games Collection — Modern PC Recomp

Native 64-bit Windows static binary recompilations ("modern PC recomps") of five **Smart Games** titles (1995–1998, Smart Games / KnowWare): **Puzzle Challenge #1, 2, 3**, **Word Puzzles**, and **StrataJams**.

This repository contains **only clean-room recompiler tooling and native 64-bit runtime source code** — no copyrighted game binaries or assets are included. You build ready-to-play standalone executables directly from **your own legitimate game dumps** (original CD-ROM, `.iso` image, or extracted/installed folder).

## Supported Games

| Game | Output Executable | Source Architecture | Verified Retail EXE SHA-256 |
|---|---|---|---|
| **Smart Games Challenge #1** | `SmartGamesPC1.exe` | 16-bit Win16 NE (`SGC1.EXE`) | `462f835f6c76f93376675f72f63b167119c5a616065c2a6fb0705170db09d11c` |
| **Smart Games Puzzle Challenge 2** | `SmartGamesPC2.exe` | 32-bit Borland PE32 (`Sgpc2.exe` + 22 DLL/PDLs) | `2bfe12888fbd7a42511bbb199c73eb75e5749a646f9bb6cb1285b102cc2bca53` |
| **Smart Games Puzzle Challenge 3** | `SmartGamesPC3.exe` | 32-bit MSVC PE32 (`sgpc3.exe` + 22 DLL/PDLs) | `278c282f7d82bb89702961de656b038fc36f98e877874603ae18034e9028fcf1` |
| **Smart Games Word Puzzles** | `SmartGamesWordPuzzles.exe` | 16-bit Win16 NE (`SGWP1.EXE`) | `622bafef69569358d969b86f11da557a208748aa757f630683b26d8c208a1f4d` |
| **Smart Games StrataJams** | `SmartGamesStrataJams.exe` | 16-bit Win16 NE (`SGSJ.EXE`) | `93eb58eecbd064386f8952648f404a5ff1e8cae398ea871d39f9361ca26fc358` |

All five generated executables are native 64-bit x86-64 binaries importing only built-in Windows 10/11 system DLLs (`KERNEL32`, `USER32`, `GDI32`, `WINMM`, `COMDLG32`, and UCRT) — no NTVDM, WinG, Win32s, 256-color mode switching, or external DLLs required.

---

## Quick Start: Use the All-in-One Launcher (Recommended)

Double-click **`SmartGamesLauncher.bat`** (or compile directly with `.\build_launcher.ps1` to build `SmartGamesLauncher.exe`) to open the **Smart Games Collection** native 64-bit Windows WPF desktop launcher & setup assistant — compiled on the spot in ~1 second using Windows' built-in `.NET Framework 4.x` compiler (`csc.exe`) with zero external SDKs required (it runs even before Python or Clang are installed):

- **Automatic prerequisite check & installer**: Shows live status for Python 3 and LLVM-MinGW Clang, with a one-click **Install Tools (winget)** button if either is missing.
- **Drag-and-drop / guided dump setup**: Drop any `.iso` image or extracted game folder onto the window (or click **+ Add .ISO Dump**, **+ Add Folder / CD-ROM**, or **Scan Drives & Dumps**) to auto-detect, recompile, and package the game with live build output and progress tracking.
- **One-click game library**: Shows all five Smart Games titles with their extracted icons, ready status, mute toggle (`--mute`), rebuild button, and quick folder access.

To build the standalone executable directly (optionally with a custom icon or output path):

```powershell
powershell -ExecutionPolicy Bypass -File build_launcher.ps1
# Or customize output path / icon:
powershell -ExecutionPolicy Bypass -File build_launcher.ps1 -OutExe "SmartGamesLauncher.exe" -Icon "build\sg1.ico"
```

---

## Command-Line Quick Start: Build From Your Own Game Dumps

### 1. Install Prerequisites (Windows 10/11)

You only need **Python 3** and **LLVM-MinGW Clang** (`x86_64-w64-windows-gnu`) — no third-party Python packages and no external ISO tools required:

```powershell
winget install Python.Python.3.12
winget install MartinStorsjo.LLVM-MinGW.UCRT
```

*(Restart your terminal after installing so `python` and `clang` are on `PATH`.)*

### 2. Run `recomp.ps1` Against Your Dump

Point `recomp.ps1` at a **`.iso` image**, a **CD-ROM drive** (e.g., `D:\`), or an **extracted/installed game folder**. It automatically extracts ISO-9660/Joliet images (using the built-in zero-dependency `tools/extract_iso.py` — no admin rights needed), auto-detects which game it is, verifies SHA-256, recompiles, compiles, verifies, and packages a self-contained playable folder under `dist\`:

```powershell
# Directly from .iso dumps or extracted folders:
powershell -ExecutionPolicy Bypass -File recomp.ps1 -Source "C:\Path\To\SmartGames1.iso"
powershell -ExecutionPolicy Bypass -File recomp.ps1 -Source "C:\Path\To\SmartGames2.iso"
powershell -ExecutionPolicy Bypass -File recomp.ps1 -Source "C:\Path\To\SmartGames3.iso"
powershell -ExecutionPolicy Bypass -File recomp.ps1 -Source "C:\Path\To\SGWordPuzzles.iso"
powershell -ExecutionPolicy Bypass -File recomp.ps1 -Source "C:\Path\To\SGStrataJams"

# Or from a mounted CD-ROM drive:
powershell -ExecutionPolicy Bypass -File recomp.ps1 -Source "D:\"

# Optional: specify a custom output folder:
powershell -ExecutionPolicy Bypass -File recomp.ps1 -Source "C:\Path\To\SmartGames3.iso" -OutDir "C:\Games"
```

**Batch mode:** Alternatively, drop any combination of `.iso` files or extracted game folders into a `dumps\` folder in this repo and run:

```powershell
powershell -ExecutionPolicy Bypass -File recomp.ps1
```

### 3. Play (or Copy to Another PC)

Each built game is packaged as a completely portable folder in `dist\`:
- `dist\SmartGamesPC1\SmartGamesPC1.exe` (+ `data\SGC1D1.DLL`)
- `dist\SmartGamesPC2\SmartGamesPC2.exe` (+ `data\Sgpc2.ppk`, `*.DF`, `PC2.ICO`)
- `dist\SmartGamesPC3\SmartGamesPC3.exe` (+ `data\Sgpc3.PPK`, `*.df`, `pc3.ico`)
- `dist\SmartGamesWordPuzzles\SmartGamesWordPuzzles.exe` (+ `data\WP*.DLL`, `ANAGRAMS.DAT`, `CROSWORD.DAT`, `WORDMELT.DAT`, `WORDSRCH.DAT`)
- `dist\SmartGamesStrataJams\SmartGamesStrataJams.exe` (+ `data\SJ*.DLL`, `SGSJ.PAK`)

Just double-click the `.exe` to play, or zip/copy that folder to any Windows 10/11 64-bit PC. Saves, rosters, and `.INI` settings are stored locally inside each folder (`userdata_sg1\`, `userdata\`, `userdata_sg3\`, `userdata_sgwp\`, `userdata_sgsj\`).

---

## Modern PC Enhancements

- **Zero-Lag Display Pipeline (`src/runtime/display.c`)**:
  - Persistent 32-bit top-down `CreateDIBSection` front buffer with coalesced single-present-per-frame `StretchBlt`, fast Crisp Pixel scaling by default, optional Smooth Bilinear scaling, and optional **Hi-Res Fonts (ClearType)** native vector text rendering in the `Display` menu (live toggleable mid-game).
  - Exact `636×438` aspect-ratio preservation with clean letterboxing/pillarboxing, Per-Monitor V2 HiDPI awareness, centered `2x` (`1272×876`) default window, `Alt+Enter`/`F11` borderless fullscreen, and `F12` BMP screenshot capture.
  - Accurate mouse coordinate remapping across arbitrary window sizes, fullscreen, and filtered `WM_MOUSEMOVE` `PeekMessage` drains, with `timeBeginPeriod(1)` and `MsgWaitForMultipleObjects(..., QS_ALLINPUT)` idle yielding (zero click/drag lag and low CPU usage).
- **Working Sound Effects & Music**:
  - **Win16 titles — SG1, Word Puzzles, StrataJams (`src/runtime16/win16_host.c`)**: Bridges Win16 `MMSYSTEM` `waveOut*` (including `WHDR_BEGINLOOP | WHDR_ENDLOOP` looping music and `waveOutBreakLoop`) + in-memory `mmio*` (`FOURCC_MEM`) directly to 64-bit `winmm.dll`, with multi-DLL NE resource loading (`WP*.DLL`, `SJ*.DLL`, `SGC1D1.DLL`) and embedded EXE dialog/manifest resources.
  - **PE32 titles — SG2 & SG3 (`src/runtime/audio.c`)**: Paced `CALLBACK_EVENT` worker-thread FIFO (`MAX_INFLIGHT=2`) over native 64-bit `winmm.dll` so `DMAWIN.DLL`'s 4-channel `BenSound` software mixer mixes SFX and music cleanly in-place with `SoundStrategy=4`.

## Controls & Command-Line Flags

- **`Alt+Enter` / `F11`** — Toggle borderless fullscreen
- **`F12`** — Save a 24-bit BMP screenshot
- **`Display` menu** — `1x` / `2x` / `3x` window scale, Crisp Pixel vs Smooth Bilinear scaling, **Hi-Res Fonts (ClearType)** toggle, Fullscreen
- `--hires-fonts` — Start with native ClearType Hi-Res Fonts enabled
- `--mute` — Launch with audio muted
- `--test-pdls` (SG2 & SG3) — Verify attaching all 20 statically recompiled `.PDL` puzzle modules
- `--smoke-audio <dir>` — Run an automated visual + live-audio verification pass

## Advanced / Developer Commands

```powershell
# Recompile + build directly with build.ps1 (incremental by default; add -Regen to regenerate C)
powershell -ExecutionPolicy Bypass -File build.ps1 -Game sg1  -InputDir "C:\Dumps\SG1" -Regen
powershell -ExecutionPolicy Bypass -File build.ps1 -Game sg2  -InputDir "C:\Dumps\SG2" -Regen
powershell -ExecutionPolicy Bypass -File build.ps1 -Game sg3  -InputDir "C:\Dumps\SG3" -Regen
powershell -ExecutionPolicy Bypass -File build.ps1 -Game sgwp -InputDir "C:\Dumps\SGWordPuzzles" -Regen
powershell -ExecutionPolicy Bypass -File build.ps1 -Game sgsj -InputDir "C:\Dumps\SGStrataJams" -Regen

# Invoke the Python recompilers or ISO extractor directly
python tools\extract_iso.py "C:\Path\To\Game.iso" "dumps\extracted"
python tools\recomp16.py --game auto --input "C:\Dumps\SGStrataJams" --out src\generated\sgsj --icon-out build\sgsj.ico
python tools\recomp.py --game auto --input "C:\Dumps\SG3" --out src\generated\sg3
```

## Project Layout

- `src/launcher/SmartGamesLauncher.cs` / `src/launcher/launcher.ico` / `build_launcher.ps1` / `SmartGamesLauncher.bat` — Standalone native C# WPF desktop launcher & setup assistant (compiles to `SmartGamesLauncher.exe` with its embedded custom icon using Windows' built-in `.NET` `csc.exe`) for checking/installing tools, importing/recompiling dumps, and launching all five games.
- `recomp.ps1` — Turnkey one-command user script: extracts `.iso` (if given), auto-detects the game, recompiles, builds, packages `dist\`, and verifies.
- `build.ps1` — Parallel Clang build script supporting `-Game sg1|sg2|sg3|sgwp|sgsj|all`, `-InputDir <path>`, and `-Regen`.
- `makedist.ps1` — Packages already-built executables + assets into `dist\`.
- `tools/extract_iso.py` — Zero-dependency ISO-9660 / Joliet extractor.
- `tools/recomp16.py` — Zero-dependency Win16 NE static recompiler for SG1 (`SGC1.EXE`), Word Puzzles (`SGWP1.EXE`), and StrataJams (`SGSJ.EXE`).
- `tools/recomp.py` — Zero-dependency PE32 static recompiler for Borland SG2 and MSVC SG3.
- `src/runtime16/` — 16-bit LDT/segmented CPU runtime (`cpu16.h`, `cpu16.c`), Win16 API/WinG/MMSYSTEM/multi-DLL NE-resource/dialog host (`win16_host.c`), and entry point (`main16.c`).
- `src/runtime/` — Shared modern 64-bit display engine (`display.h`, `display.c`), 32-bit CPU/FPU runtime (`cpu.h`, `cpu.c`), paced `waveOut`/MCI audio engine (`audio.h`, `audio.c`), Win32 host (`win32_host.c`), and entry point (`main.c`).
