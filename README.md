# a7s3-plus

**Full-Sensor 3:2 Open Gate Video, Simultaneous 12-bit Compressed Bayer `.SRAW` + `XAVC .MP4` Recording (100% Native In-Camera Playback) + Premiere Pro (`Effect Controls` Source Tab + Video Effect) & DaVinci Resolve Metal RAW Plugins (ISO, Eyedropper WB, Sony S-Cinetone, DaVinci Wide Gamut, S-Log3, 3D LUT, Live Scopes), Gyroflow `.gcsv` Export, NEON Hardware Exposure Assist, Cinema Menu Unlocks & 1993 DOOM for Sony A7S III (`ILCE-7SM3`, Firmware `5.01`)**

![Full-Sensor 3:2 Open Gate Signal Chain](docs/media/hero-sensor-3x2.svg)

> [!WARNING]
> **Experimental Research Software — Read Before Running**
> - Targets **Sony A7S III (`ILCE-7SM3`) running firmware `5.01` ONLY**. Every patch verifies expected stock instruction/table bytes before modifying RAM; do not run on other models or firmware versions.
> - **100% Volatile RAM Mode by Default (`./install_clean_camera.sh`):** Turning the camera power switch **OFF** wipes all patches from RAM and returns to stock Sony firmware.
> - **Optional Fail-Safe Persistence v2 (`./install_clean_camera.sh --persist`):** Auto-loads Open Gate 3:2, Cinema unlocks, BIG6, Variable Shutter, and DOOM after power-off & battery pull while keeping Sony's `0.5s` WBI2 fast boot — protected by an **Auto-Disarm dead-man's switch** (`boot_tries >= 2`) and a **physical SD-card kill-switch** (create an empty `NO_MOD` file on any SD card to revert to 100% stock without USB).
> - **Not everything is polished yet:** see [What Works & Known Rough Edges](#what-works--known-rough-edges) below. Use at your own risk.

---

## What `a7s3-plus` Unlocks

1. **True Native `3840 × 2560` (`1:1` SAR, `3:2` DAR) Open Gate Video (`4240 × 2826` readout — `+18.5%` vertical height)**
   - Reconfigures the IMX510 sensor SPI readout window, dual-stripe ISP scalers (`0820_L_CLV` / `0820_R_CLV`), and the surgical Movie YC / VEF scaler on the real-time front-end processor (`CP`) to deliver all **2,826 vertical lines** cleanly at **`3840 × 2560`** without touching HDMI VSYNC timing.
   - Reconfigures Sony's `VDT` PCIe pipeline and `Imola2` dual-core hardware encoder (via a 96 MB `DMM 0x486 ↔ 0x474` `FrmBuf LD` swap and symmetric `2 × 3840×1280` tile split) to encode **true square-pixel `3840 × 2560` (`1:1` SAR, `3:2` DAR)** 10-bit 4:2:2 / 4:2:0 `XAVC HS 4K` (HEVC Level 6.0) and `XAVC S 4K` (H.264) directly to SD/CFexpress with full 48 kHz PCM audio and Sony `rtmd` gyro metadata.
   - **Always-On In-Camera Playback (`3840 × 2560` + `3840 × 2160`):** routes `3840 × 2560` `IMLDEC` decode frames through Sony's native **EBC 1.25 Bpp (`5/4`)** compressed decode pool (`DMM 0x369`), allowing seamless in-camera playback of both Open Gate `3840 × 2560` and standard `3840 × 2160` clips regardless of whether Open Gate is toggled On or Off.
   - **Full-Screen Unsquished `3:2` Display (Live View, Recording, Playback & Focus Magnifier):** hooks `appFw.so`'s CP VDF layout IPC (`CMD=0x0147` manual-rect mode `ent[1]=0` and `CMD=0x014c` Focus Magnifier) plus layout rows 2 & 7 (`0x4b72818`) to render true unsquished `3:2` geometry on the rear LCD/EVF (`0, 26, 640, 428`) and pillarboxed `3:2` on 16:9 HDMI (`50, 0, 540, 480`) — including live 1.0×/4.0× Focus Magnifier with joystick panning — while keeping Still Photo mode 100% stock.
   - **Full-Sensor Defect Pixel Correction (`ZIT`/`DDX`, Zero Hot Pixels across NTSC `59.94p` / PAL `50p` & Dual Base ISO):** redirects CP's in-RAM `0x0820 / 0x2820 / 0x08c0 / 0x28c0` defect dictionaries (`0x01260fc8` factory + `0x012630b8` user Pixel Mapping) to the uncropped `4264 × 2848` full-sensor bucket (`B[0]`) so all 2,826 rows receive exact hardware hot-pixel suppression across `23.98p / 24p / 25p / 29.97p / 50p / 59.94p` and both Base ISOs (`800` & `12800`), restoring stock `16:9` buckets cleanly when Open Gate is toggled Off.
   - **Automatic Lens Distortion Comp. Bypass in `3:2` Open Gate (Zero Row-2160 Seam):** Sony's `CP` lens distortion warp mesh is built for 16:9 (`2160` rows) and produces a horizontal seam near row `2160/2560` when `Lens Compensation → Distortion Comp.` is set or grey-locked to `Auto`. `a7s3-plus` automatically overrides `PID 0x4080` (`0x355c4b0` + batch EE start `0x35538a8` + live `seq 0xb4`) to `Off` while recording/monitoring `3:2` Open Gate Movie/S&Q — without modifying user NVRAM and while keeping Still Photo mode and `16:9` video 100% stock.
   - **Full NTSC (`23.98p / 29.97p / 59.94p`) & PAL (`25p / 50p`) + WBI2 Warm-Wake Parity:** surgically patches all four 4K Movie `DrvParam[10..13]` sensor modes (`0x0820`, `0x2820`, `0x08c0`, `0x28c0`) while preserving boot-computed NTSC/PAL `HMAX/VMAX` frame timing, covers all `XAVC HS 4K` `59.94p` HEVC Level 6.0 `EncStart` tables (`0x3bd2f8..0x3de7f8`), and automatically re-applies `CP`/`AV` Open Gate patches after Sony `WBI2` warm-sleep power cycles even in volatile RAM mode.
   - Zero black bars, zero anamorphic squeeze, zero post-production desqueeze required — native `3840 × 2560` frames open directly in DaVinci Resolve, Premiere Pro, Final Cut Pro, and QuickTime Player.
2. **Native Camera Menu Integration Across All 34 Camera Languages (`Open Gate 3:2 3840x2560`)**
   - Injects a live **On / Off** toggle and feature labels/tooltips right inside Sony's native menu UI across **all 34 firmware menu languages** (English, Simplified & Traditional Chinese, Japanese, Korean, German, French, Spanish, Italian, Portuguese, Dutch, Russian, Ukrainian, Arabic, Thai, and 19 more — preserving sparse delta fallback packs such as Canadian French), cleanly switching all three Bionz XR processors (`MP`, `AV/Imola/VDT`, `CP`) between **Native `3840 × 2560` 3:2 Open Gate** and **Stock `3840 × 2160` 16:9 4K** directly on the camera without a computer.
   - Preserves Sony's native **Anamorphic De-Squeeze Display** menu option intact.
3. **Cinema & Body Firmware Unlocks**
   - **Hardware Shutter Angle (`Shutter Mode: Speed / Angle`):** unlocks `Shutter Mode` and all 29 FX3 shutter angles (`64F..2F`, `360.0°..5.6°`), restores the stripped `ShutterMode == 1` CP `PID 0x401c` encoder (`hook_355bda0`), hooks the physical shutter dial (`hook_26a6f4c`), and automatically recalculates real sensor exposure when switching recording frame rates (`24p / 25p / 30p / 50p / 60p / S&Q`).
   - **Cine EI / Cine EI Quick / Flexible ISO + Base ISO `800 / 12800` + Exposure Index:** unlocks the full FX3 Log Shooting stack with correct `0 = enabled` capability polarity, exact `±2 EV` sensor EI ranges (`200–3200 EI` @ Base 800, `3200–51200 EI` @ Base 12800, `200–51200 EI` in Cine EI Quick), physical ISO-wheel EI stepping hooks (`0x26cb554..0x26c9c84`), and `Embed LUT File` alongside User LUTs / `Display LUT`.
   - **Full 16-Ratio Aspect Markers:** unlocks the 7 hidden Cinema Line frame markers (`9:16`, `4:5`, `1:1`, `17:9`, `1.91:1`, `2:1`, `2.39:1`) cleanly inside the single stock `Aspect Marker` menu item (`0x1a4`, no duplicate entry).
   - **Variable Shutter (Fine Anti-Flicker Decimal Shutter) in Movie Mode:** unlocks `Var. Shutter` / `Var. Shutter Set.` menu items, `Custom Key Setting` bindings (`Var. Shutter Select` / `Var. Shutter Set.`), live decimal `60.0` readout (suppressing the duplicate RTOS OSD), and fine rear-wheel stepping during video shooting.
   - **FX3 BIG6 Cinema Home Screen:** unlocks `"Home"` in `Custom Key Setting` (NVRAM `0x0b70`) and includes `big6_key_hook.so` (`0x114 -> 0x187`) so pressing the assigned Custom Key (or swiping down) opens BIG6 immediately.
   - **Anti-Dust Shutter When Power OFF & 24.00p Modal Bypass:** unlocks hidden body features and suppresses confirmation popups when switching DCI/UHD frame rates.
4. **Full-VSync Hardware OSD Exposure Assist (`ARRI False Color` & `Luma Waveform`)**
   - Injects a live **`Exposure Assist`** menu item (`Off` / `ARRI False Color` / `Luma Waveform` / `False Color + Waveform`) directly inside Sony's native camera menu.
   - Maps shared `DMM 0x192` as Write-Back Cached DRAM (`/dev/mem` without `O_SYNC` + explicit `dc civac` invalidation) and processes `640 × 360` UYVY Live View frames through hand-vectorized **ARM64 NEON SIMD** ARRI False Color and Luma Waveform kernels (`RND = 4.04 ms` False Color, `11.07 ms` simultaneous False Color + Waveform).
   - Uses a lock-free **triple-buffered VSync presenter** (`hook_fbrm_swap`) with **per-64B-cacheline dirty `dc cvac` D-cache flushing** (`WO = 29/30` steady-state write-only updates) to sustain **31.7+ FPS** (100% of 30p Live View VSync, `2.6×` faster than early uncached overlays) with zero MENU ghosting and calibrated **S-Log3 / Cine EI** vs **Rec.709 / PP Off** IRE curves.
5. **Simultaneous In-Camera 12-bit Compressed Bayer RAW (`.SRAW` v3) + Sony `XAVC .MP4` Recording (100% Native Sony Camera Playback)**
   - Captures hardware **BIONZ XR `RDC6` 12-bit block-compressed RGGB Bayer** (`128 B` per `64 × 2` tile, `1 byte/pixel`, `4288 × 2848` physical / **`4240 × 2832` active Open Gate `3:2`**, or `4240 × 2392` `16:9`) directly from `CP CAMLV` dual ping-pong DDR rings (`0x0119c1e8`, stride `136`) alongside Sony's native hardware `Imola2` **`XAVC .MP4`** recording (`Cxxxx.MP4` + `Cxxxx.SRAW` with exact matched clip numbers from `MEDIAPRO.XML`).
   - **100% Native Sony In-Camera Playback (`PLAYBACK`):** pressing physical **`MOVIE REC`** records both `Cxxxx.MP4` and `Cxxxx.SRAW` simultaneously, and pressing physical **`PLAYBACK`** opens Sony's built-in hardware player natively (with full Open Gate `3840 × 2560` video, 48 kHz camera audio over speaker/headphones, native scrubbing, zoom, histogram, thumbnail grid, and clip management).
   - **Exact Camera Base Recording FPS Sync (`23.976p` .. `119.88p` & S&Q):** reads the live configured Base Recording FPS rational (`24000/1001`, `24/1`, `25/1`, `30000/1001`, `50/1`, `60000/1001`, `100/1`, `120000/1001`, and S&Q `Rec Frame Rate`) directly from `appFw.so` and phase-locks VSYNC capture cadence so `Cxxxx.SRAW` matches companion `Cxxxx.MP4` `1:1`.
   - **Dual Quality Modes (`SRAW LT` / `SRAW HQ` / `Auto`):**
     - **`SRAW LT` (`RDC7` v3, adaptive VBR `~26–32 B` per `64 × 2` tile, `~6.0:1–7.5:1` 12-bit sub-range-boosted Green + signed log chroma-difference `C - G` Bayer codec):** 4-core **ARM64 NEON** (`CPU 0..3` lock-free work-stealing) compressed-domain Bayer transcoder with sub-range-boosted 14-bit companded Green, vertical `Gr/Gb` cross-row de-quantization, smooth cross-tile boundary ramps, and adaptive `0/1/2`-bit signed log chroma-difference (`C - G`) sub-blocks — recording continuous **`4240 × 2832` Open Gate `3:2` 12-bit RAW at `~58–70 MB/s`** (`23.976p` / `25p`, `~2.3–2.9 MB/frame`, `>51 dB` Bayer PSNR) alongside `XAVC .MP4` onto regular V60/V90 **SD cards** with zero dropped frames!
     - **`SRAW HQ` (`RDC6`, `128 B` per `64 × 2` tile, `~293 MB/s` @ 24p Open Gate):** bit-exact `1:1` hardware BIONZ XR `RDC6` capture for **CFexpress Type A** cards.
     - **`Auto`:** automatically inspects Sony's `mpr` slot table and selects **`SRAW HQ`** on CFexpress Type A cards and **`SRAW LT`** on SD cards.
   - **Synced 48 kHz 16-bit Stereo Audio (Companion `.MP4` LPCM + Embedded `AUD3` + Broadcast `.WAV`):** automatically links Sony's hardware-synced uncompressed 48 kHz 16-bit LPCM stereo audio track directly from the companion `Cxxxx.MP4` in Premiere Pro, After Effects, DaVinci Resolve, and `sraw_tool` (while retaining full support for standalone embedded `AUD3` and Broadcast `.WAV` clips).
   - **Full Camera & Lens Recording Metadata (`SRAWEXT1` + Hardware-Timed IMU Telemetry):** embeds exact Sony `RTMD` / `M01.XML` recording parameters directly inside `.SRAW` v3 headers (`SRAWEXT1` at `hdr[512..767]`) and `FRM3` packets — **Lens Model Name**, **Aperture (`f/` & `T-Stop`)**, **Focal Length & 35mm Equivalent**, **Focus Distance**, **Hardware Base ISO vs Rated Exposure Index (`Cine EI`)**, **Exact Hardware Shutter Speed & Shutter Angle**, **Exact Camera White Balance Kelvin (including AWB), WB Mode, Tint & ISP WB Gains**, **Capture Gamma (`S-Log3.Cine`, `S-Cinetone`, `Rec.709`, `HLG`) & Color Primaries**, **SteadyShot / IBIS Mode**, **SMPTE LTC Start Timecode**, and **IMU telemetry** (with automatic companion `M01.XML` + `.MP4` `rtmd` enrichment for older clips) for DaVinci Resolve `Camera RAW` / OpenFX auto-detection and **Gyroflow v1.3 `.gcsv`** export.
6. **Native macOS Universal Adobe Premiere Pro & After Effects `.SRAW` Suite v1.5.1 (`SRAWImporter.bundle` + `SRAWSourceSettings.plugin` + `SRAWControls.plugin`)**
   - Universal (`arm64 + x86_64`) MediaCore plugin suite (`premiere/`), verified live on **Adobe Premiere Pro `27.0`**, shipped as a prebuilt certificate-free ad-hoc macOS Universal `.pkg` installer (`premiere/installer/`) and reproducible from source (`premiere/build_pkg.sh`).
   - **Native Dockable `Effect Controls → Source` Panel (`SRAWSourceSettings.plugin`) & `Sony SRAW Controls` Video Effect (`SRAWControls.plugin`):** select any `.SRAW` clip on the timeline and open **`Effect Controls → Source`** for real-time 12-bit RAW Apple Metal GPU **Color Profile (`Auto`, `Sony S-Cinetone`, `Sony S-Log3 / S-Gamut3.Cine`, `Rec.709`, `Linear`)**, **ISO (`As Shot` or `ISO 80 .. 102400`)**, **Exposure (`±6.0 EV`)**, **White Balance (`As Shot` or Custom `2000–12000 K` + `Tint` + 1-Click Neutral Eyedropper)**, **Highlight Recovery (`0–100%`)**, **Contrast & Saturation**, **`.cube` 3D LUT (`MTLTextureType3D` hardware trilinear sampling)**, and an on-demand **RGB phosphor broadcast waveform scope** (plus **`Effects → Video Effects → Sony SRAW → Sony SRAW Controls`** for 32-bit float post-clip grading).
   - **Full Apple Metal GPU Bayer Unpack + Zero-Copy Unified Memory + 8-Frame GPU LRU Cache:** unpacks **`RDC7` (`SRAW LT v3`, 32-lane SIMD-group kernel)**, **`RDC5` (`SRAW LT v2`)**, **`RDC4` (`SRAW LT` 2-pass 2D dual-bucket bilateral chroma kernel)**, **`RDC6` (`SRAW HQ`)**, and 16-bit `RAW16` directly on **Apple Metal GPU Compute**, writes **`BGRA_4444_32f`** zero-copy into page-aligned Unified Memory (`newBufferWithBytesNoCopy`, eliminating `192 MB/frame` CPU copies), and caches unpacked `MTLBuffer` Bayer frames in an 8-slot LRU cache for instant live grading (`>1.0f` superwhite highlight headroom, calibrated Sony IMX510 CAMLV WB & color matrices, signed black-level demosaicing, `4288 × 2848 -> 4240 × 2832` Open Gate `3:2`, **Malvar-He-Cutler 5×5**, anti-aliased `1/2` & `1/4` proxies, SMPTE ST 12-3 BCD Timecode, and synced 48 kHz LPCM audio from companion `.MP4`, `.WAV`, or `AUD3`).
   - **Lossless CinemaDNG 1.4 (Full `ExifIFD` + Dual-Illuminant RAW Calibration), BWF `.WAV` & Gyroflow `.gcsv` CLI Exporter (`sraw_tool`):** converts `.SRAW` clips into uncompressed 16-bit RGGB **CinemaDNG 1.4** frame sequences (with `ExifIFD` lens/aperture/focal-length/focus-distance/shutter/Base-ISO/REI tags and dual-illuminant `StdA + D65` `AsShotNeutral` calibration so DaVinci Resolve's `Camera RAW` tab automatically detects exact Kelvin, Tint, ISO/EI, Shutter, Aperture, and Lens) + synced Broadcast `.WAV`, benchmarks CPU vs Metal GPU decoding (`--bench`), and exports **Gyroflow v1.3 `.gcsv`** motion logs (`--export-gcsv`).
7. **Native macOS Universal DaVinci Resolve `.SRAW` Suite v1.5.1 (`davinci/SRAWStudio.ofx.bundle` + `Sony SRAW Importer`)**
   - Universal (`arm64 + x86_64`) **Apple Metal GPU OpenFX 1.4** plugin (`/Library/OFX/Plugins/SRAWStudio.ofx.bundle`) + native **DaVinci Resolve Workflow Integration** (`Workspace → Workflow Integrations → Sony SRAW Importer`), shipped as a certificate-free ad-hoc macOS Universal `.pkg` installer (`davinci/installer/`) and buildable directly from DaVinci Resolve's pre-installed `Developer/OpenFX` SDK with zero external downloads (`davinci/build_pkg.sh`).
   - **Direct VRAM Metal Compute OpenFX `Sony 12-bit SRAW Reader` (`Generator` & `Color/Edit Filter`) with Automatic Camera Metadata Detection:** unpacks & demosaics 12-bit **`RDC7` (`SRAW LT v3`)**, **`RDC5` (`SRAW LT v2`)**, **`RDC4` (`SRAW LT`)**, **`RDC6` (`SRAW HQ`)**, and **`RAW16`** `.SRAW` files completely on GPU (with an 8-frame GPU `MTLBuffer` LRU cache) directly into DaVinci Resolve's `RGBA32Float` `MTLBuffer` on Resolve's live `MTLCommandQueue` with 5×5 Malvar-He-Cutler demosaicing, **`Auto (From SRAW Camera Metadata)`** gamma/color detection (plus **DaVinci Wide Gamut / DaVinci Intermediate**, **Sony S-Log3 / S-Gamut3.Cine**, **ACEScct / AP1**, **Sony S-Cinetone**, and **Linear**), automatic **Cine EI / Base ISO** baseline exposure, automatic **As-Shot Kelvin & Tint WB**, dedicated Inspector readouts for **Recorded Exposure / Color & WB / Lens & IBIS**, 1-click **`Load Recorded Params to Custom`**, Highlight Recovery, and hardware `MTLTextureType3D` **`.cube` 3D LUT** blending.
   - **1-Click Media Pool & Synced Audio Workflow Importer (`Sony SRAW Importer.py`):** batch-imports `.SRAW` clips or whole SD/CFexpress folders directly into the active DaVinci Resolve Media Pool & Timeline — populating Media Pool camera/lens/exposure/WB/gamma metadata and importing either **Lossless 16-bit CinemaDNG 1.4 + synced 48 kHz BWF `.WAV`** (unlocking Resolve's native Color Page `Camera RAW` tab with full recorded Kelvin/Tint/ISO/Shutter/Lens detection) or **Zero-Bloat Live Metal FCPXML Timelines + synced 48 kHz `.WAV`**, plus automatic **Gyroflow v1.3 `.gcsv`** export.
8. **Bonus Easter Egg: Playable 1993 DOOM (`E1M1`) on Bionz XR**
   - Hidden inside **`MENU → Setup → Display Option → 1993 DOOM (E1M1)`**.
   - Renders directly into Sony's `FBRM` hardware OSD framebuffer with physical camera buttons/wheels mapped to movement, strafing, weapon switching, and fire.

![Bionz XR Tri-Domain Architecture](docs/media/bionz-xr-architecture.svg)

---

## Deep-Dive Documentation

Want to know how everything works at the register, DMA, and instruction level?

- **[`docs/HOW_IT_WORKS.md`](docs/HOW_IT_WORKS.md)** — Full reverse-engineering walkthrough of Sony's Bionz XR tri-processor architecture (`MP` Linux + `AV/BB` Imola RTOS + `CP` ISP/sensor RTOS), PCIe DMA patching, VUI/MP4 container math, UXC menu resource hooking, and the DOOM framebuffer port.
- **[`docs/BIONZ_XR_FIRMWARE_AND_CINEMA_UNLOCKS.md`](docs/BIONZ_XR_FIRMWARE_AND_CINEMA_UNLOCKS.md)** — Cross-body Bionz XR firmware comparison (`A7S III` vs `FX3` vs `A7 IV` vs `ZV-E1`), BIG6 Cinema Home Screen & persistent Custom Key NVRAM IDs, dual-renderer Variable Shutter architecture, and the 116-entry [`analysis/bkid_catalog.csv`](analysis/bkid_catalog.csv) Backup property catalog.
- **[`docs/SAFETY_AND_POSTMORTEM.md`](docs/SAFETY_AND_POSTMORTEM.md)** — Complete NAND partition map (`nflasha*`), post-mortem of an early USB bootloop during persistent-boot testing, the `SET_FILE2` relative-path trap, and how `check_coldboot.py` verifies camera health.
- **[`docs/NATIVE_3840x2560_RESEARCH.md`](docs/NATIVE_3840x2560_RESEARCH.md)** — Complete reverse-engineering write-up of how **native `1:1` square-pixel `3840 × 2560`** hardware encoding was unlocked (`Imola2` `createEncPool` 96 MB DMM pool swap, symmetric `2 × 3840×1280` tile split, `VDT`, and surgical `CP VEF` scaler).

---

## Quick Start (macOS / Linux)

### 1. Prerequisites
- **Camera:** Sony A7S III (`ILCE-7SM3`) on **Firmware `5.01`**, battery > 50%.
- **Camera USB settings:**
  - `MENU → Setup → USB → USB Connection Mode` → **Mass Storage** *(or Sel. When Connect → Mass Storage)*
  - `MENU → Setup → USB → USB LUN Setting` → **Multi**
- **Host computer:** Python 3.9+ and `libusb`:
  ```bash
  # macOS (Homebrew)
  brew install libusb
  ```
  `./install_clean_camera.sh` automatically creates a local `.venv` and installs `requirements.txt` (`pyusb` on macOS/Linux — no `axmlparserpy` or extra PlayMemories packages required). If you run `analysis/*.py` manually without the shell launcher, install dependencies once via `pip install -r requirements.txt`.

### 2. Optional: Add `DOOM1.WAD` (for the in-menu DOOM Easter egg)
For copyright reasons, **no WAD game data is included in this repository**.
- **If you skip this step:** `./install_clean_camera.sh` automatically loads **Open Gate 3:2 + Native Menu Toggle + Cinema Unlocks** without DOOM.
- **To enable `1993 DOOM (E1M1)` in the camera menu:** place a **Shareware Episode 1** IWAD file (`<= 8.5 MB`) in the repository root (next to `install_clean_camera.sh`) named `DOOM1.WAD` or `doom1.wad`:
  - **1993 Shareware Episode 1 (`DOOM1.WAD`, ~4.2 MB — Recommended):** Download id Software's freely redistributable shareware `doom1.wad` (`v1.9`, `4,196,020` bytes, SHA-1 `5b2e249b9c5133ec987b3ea77596381dc0d6bc1d`) from the [Doomworld idgames archive (`doom19s.zip`)](https://www.doomworld.com/idgames/idstuff/doom/doom19s).
  - **Important (`/tmp/jiritsu` 24 MiB Partition Limit):** Do **not** use the full 4-episode retail `DOOM.WAD` (`12.4–14.7 MB`) or full `freedoom1.wad` (`> 8.5 MB`). The camera's `/tmp/jiritsu` scratch partition is `24 MiB` total; `load_opengate_profile.py` automatically rejects WADs larger than `8.5 MB` upfront (and `--recover` automatically purges any oversized WAD or leftover upload chunks if `/tmp/jiritsu` ever fills up).

The loader automatically compresses your WAD file to `runtime/doom1.wad.gz` on first run.

### 3. Load into Camera RAM
Connect the powered-on camera in Movie mode via USB-C and run:

```bash
git clone https://github.com/ilovemycamera/a7s3-plus.git
cd a7s3-plus

# Default: loads Open Gate 3:2 + Native Menu + Cinema Unlocks (+ DOOM if WAD is present)
./install_clean_camera.sh
```

Useful commands:
```bash
# Load Open Gate 3:2 + Cinema Unlocks ONLY in RAM (skip DOOM upload even if WAD exists)
./install_clean_camera.sh og_menu

# Enable fail-safe Persistence v2 (survives Power OFF, WBI2 fast boot & battery pulls)
# Built-in safety: Auto-Disarm after 2 failed boots + SD-card NO_MOD kill-switch
./install_clean_camera.sh --persist

# Disable Persistence v2 (returns to 100% stock Sony boot)
./install_clean_camera.sh --disarm

# Read-only boot, Persistence v2 & partition health check (modifies nothing)
./install_clean_camera.sh --check
./install_clean_camera.sh --persist-status

# Emergency boot-config reset if you ever experiment with custom scripts
./install_clean_camera.sh --recover
```

After `./install_clean_camera.sh` finishes (`=== ALL DONE ===`), unplug USB and shoot!

### Optional: Desktop GUI Launcher (macOS / Linux)
Prefer buttons over terminal commands? Double-click **`A7S3-Control.command`** on macOS or run:
```bash
python3 A7S3-Control.py
```
The built-in `tkinter` control panel lets you check USB/boot status, load `og_menu` or `doom`, toggle CP 3:2 patches, restore clean stock state, and run the Open Gate MP4 inspector/fixer without extra dependencies.

---

## Post-Production: Open Gate 3:2 MP4 Inspector & Lossless Fixer

Included in [`tools/opengate_mp4_tool.py`](tools/opengate_mp4_tool.py) (zero dependencies, pure Python 3 stdlib, supports `>4 GB` Sony XAVC S / HS files):

```bash
# Inspect coded resolution, tkhd display ratio, pasp, and Sony RTMD gyro survival
python3 tools/opengate_mp4_tool.py inspect C0001.MP4

# Losslessly patch MP4 tkhd display height to 3840x2560 (0s re-encode, keeps Sony RTMD gyro intact)
python3 tools/opengate_mp4_tool.py tag-3x2 C0001.MP4 -o C0001_3x2.MP4

# Generate ready-to-run 10-bit ProRes 422 HQ / VideoToolbox HEVC square-pixel 3840x2560 FFmpeg commands
python3 tools/opengate_mp4_tool.py ffmpeg-cmd C0001.MP4
```

### Adobe Premiere Pro 12-bit `.SRAW` Suite (`SRAWImporter.bundle` + `SRAWSourceSettings.plugin` + `SRAWControls.plugin`)

**Option A — Prebuilt Ad-Hoc Universal macOS Installer (`arm64` + `x86_64`, no Apple Developer account or SDK required):**

An ad-hoc signed Universal `.pkg` installer is included in [`premiere/installer/`](premiere/installer/) (zero personal certificates, installs `SRAWImporter.bundle`, `SRAWSourceSettings.plugin`, and `SRAWControls.plugin` into `/Library/Application Support/Adobe/Common/Plug-ins/7.0/MediaCore/`):

```bash
# Strips macOS download quarantine and runs the system .pkg installer
./premiere/installer/install_macos.command

# Or install the ad-hoc .pkg directly via macOS installer CLI
xattr -dr com.apple.quarantine premiere/installer/SRAWImporter-1.5.1-macOS-Universal-adhoc.pkg 2>/dev/null || true
sudo installer -pkg premiere/installer/SRAWImporter-1.5.1-macOS-Universal-adhoc.pkg -target /
```

**Option B — Build the Premiere Pro Suite & `.pkg` Installer Yourself from Source:**

Download the free **Adobe Premiere Pro C++ SDK** and **Adobe After Effects C++ SDK** from Adobe Developer Console and copy `Examples/Headers` to `premiere/sdk/Headers` and `AfterEffectsSDK/Examples` to `premiere/sdk/AfterEffectsSDK/Examples` (or export `PR_SDK_HEADERS` and `AE_SDK_ROOT`):

```bash
# Build Universal (arm64 + x86_64) ad-hoc signed SRAWImporter.bundle + sraw_tool CLI & run ASan/ABI self-tests
python3 premiere/build_premiere_plugin.py

# Build and install directly from source into /Library/Application Support/Adobe/Common/Plug-ins/7.0/MediaCore
sudo python3 premiere/build_premiere_plugin.py --install

# Rebuild the Universal ad-hoc .pkg installer in premiere/installer/
bash premiere/build_pkg.sh

# Inspect any 12-bit .SRAW clip, export a Rec.709 PPM frame, extract full BWF WAV, export Gyroflow v1.3 .gcsv, or convert to lossless CinemaDNG 1.4 (Resolve / ACR)
./premiere/build/sraw_tool --info C0001.SRAW
./premiere/build/sraw_tool --verify-clip C0001.SRAW
./premiere/build/sraw_tool --bench C0001.SRAW 24
./premiere/build/sraw_tool --export-ppm C0001.SRAW 0 frame0.ppm
./premiere/build/sraw_tool --extract-wav C0001.SRAW C0001_full.wav
./premiere/build/sraw_tool --export-gcsv C0001.SRAW C0001.gcsv
./premiere/build/sraw_tool --export-dng C0001.SRAW ./C0001_CDNG
```

> **Tip:** Select any `.SRAW` clip on your Premiere Pro timeline and open **`Effect Controls → Source`** for real-time 12-bit RAW **Color Profile (`Auto`, `Sony S-Cinetone`, `Sony S-Log3`, `Rec.709`, `Linear`)**, **ISO (`As Shot` / `80..102400`)**, **±6 EV RAW Exposure**, **1-Click Eyedropper / Kelvin / Tint White Balance**, **Highlight Recovery**, **Contrast / Saturation**, **`.cube` 3D LUTs**, and an optional **RGB phosphor waveform scope** (or apply **`Effects → Video Effects → Sony SRAW → Sony SRAW Controls`** to any clip).

### DaVinci Resolve 12-bit `.SRAW` Suite (`SRAWStudio.ofx.bundle` + `Sony SRAW Importer`)

**Option A — Prebuilt Ad-Hoc Universal macOS Installer (`arm64` + `x86_64`, DaVinci Resolve Free & Studio):**

Installs `/Library/OFX/Plugins/SRAWStudio.ofx.bundle` (`Sony 12-bit SRAW Reader` Metal OpenFX Generator & Filter) and `/Library/Application Support/Blackmagic Design/DaVinci Resolve/Workflow Integration Plugins/Sony SRAW Importer.py`:

```bash
# Strips macOS download quarantine and runs the system .pkg installer
./davinci/installer/install_macos.command

# Or install the ad-hoc .pkg directly via macOS installer CLI
xattr -dr com.apple.quarantine davinci/installer/SRAWStudio-Resolve-1.5.1-macOS-Universal-adhoc.pkg 2>/dev/null || true
sudo installer -pkg davinci/installer/SRAWStudio-Resolve-1.5.1-macOS-Universal-adhoc.pkg -target /
```

**Option B — Build Yourself from Source (Zero External Downloads Needed — Uses DaVinci Resolve's Built-In `Developer/OpenFX` SDK):**

Every macOS DaVinci Resolve installation already includes `/Library/Application Support/Blackmagic Design/DaVinci Resolve/Developer/OpenFX`:

```bash
# Build Universal (arm64 + x86_64) SRAWStudio.ofx.bundle + sraw_resolve_tool & run ASan/Metal/OpenFX self-tests
python3 davinci/build_davinci_plugin.py

# Build and install directly from source into /Library/OFX/Plugins and Workflow Integration Plugins
sudo python3 davinci/build_davinci_plugin.py --install

# Rebuild the Universal ad-hoc .pkg installer in davinci/installer/
bash davinci/build_pkg.sh
```

> **In DaVinci Resolve:**
> - **Live Metal OpenFX Decoding (Zero Disk Bloat):** drag **`Effects → OpenFX → Generators (or Filters) → a7s3-plus RAW → Sony 12-bit SRAW Reader`** onto any timeline or Color Page node, click **Browse** on `SRAW Clip (.SRAW)`, and grade directly in **DaVinci Wide Gamut / DaVinci Intermediate**, **Sony S-Log3 / S-Gamut3.Cine**, **ACEScct / AP1**, or **Rec.709** with **±6 EV RAW Exposure**, **Kelvin/Tint WB**, **Highlight Recovery**, and **`.cube` 3D LUTs** on Apple Metal GPU.
> - **Batch Media Pool + Synced Audio Import:** open **`Workspace → Workflow Integrations → Sony SRAW Importer`** to batch-import `.SRAW` clips or whole SD/CFexpress folders as lossless 16-bit **CinemaDNG 1.4 + synced 48 kHz BWF `.WAV`** (for Resolve's native `Camera RAW` tab) or lightweight synced-audio **FCPXML timelines**, with optional **Gyroflow v1.3 `.gcsv`** generation.

---

## Developer & Research Bench

For Bionz XR researchers building on top of `a7s3-plus`:

```bash
# Read-only camera telemetry (kernel, im.elf PID, appFw.so base, active maps)
sudo -E .venv/bin/python analysis/stand.py status

# Execute a read-only shell command inside im.elf over USB MSC
sudo -E .venv/bin/python analysis/run_jit_command.py "uname -a; cat /proc/snsc_boot_time"

# Read an arbitrary file from camera RAM/rootfs to stdout
sudo -E .venv/bin/python analysis/read_camera_file.py /tmp/jiritsu/og-menu-daemon.txt
```

Static Backup NVRAM property definitions (`116` verified `BKID_APP_*` records) are indexed in [`analysis/bkid_catalog.csv`](analysis/bkid_catalog.csv).

---

## What Works & Known Rough Edges

| Feature | Status | Notes |
|---|---|---|
| **True Native `3840 × 2560` (`1:1` SAR) Open Gate 3:2 (NTSC & PAL)** | **Working (Default)** | Full `4240 × 2826` sensor height encoded natively at **`3840 × 2560`** square pixels across **NTSC (`23.98p / 29.97p / 59.94p`) & PAL (`25p / 50p`)** and **Dual Base ISO (`800 & 12800`)** (`XAVC HS 4K` HEVC 10-bit 4:2:2/4:2:0 Level 6.0 & `XAVC S 4K` H.264, `1:1` SAR, `3:2` DAR, zero black bars, automatic 16:9 Lens Distortion Comp bypass, full `rtmd` gyro). *Note: toggling `Setup → Area/Date → NTSC/PAL Selector` reboots the camera — reload RAM mode afterwards or enable `--persist`.* |
| **Always-On In-Camera Playback (`3840 × 2560` & `3840 × 2160`)** | **Working** | Permanent 23-word `IMLDEC` EBC `1.25 Bpp` (`5/4`) decode patch plays both Open Gate `3840 × 2560` and standard `3840 × 2160` clips directly on camera, with automatic `CP VDF + EE` resync on `Playback → Movie Live View` return. |
| **Full-Screen Unsquished `3:2` Display & Focus Magnifier (LCD, EVF & HDMI)** | **Working** | CP VDF `CMD=0x0147` manual-rect override + Row 2 / Row 7 layout patching displays accurate unsquished `3:2` proportions in Live View, Recording, Playback, and live 1.0×/4.0× Focus Magnifier (`0,26,640,428` on LCD/EVF; `50,0,540,480` on HDMI, preserving `PIN Aspect == Dev Aspect` in CP VDF `0x001e9204`); Still Photo remains stock. |
| **Full-Sensor Hot-Pixel Suppression (`CP ZIT/DDX`)** | **Working** | Redirects CP's `0x0820 / 0x2820 / 0x08c0 / 0x28c0` factory (`0x01260fc8`) and dynamic Pixel Mapping (`0x012630b8`) defect-correction keys to full-sensor uncropped `B[0]` (`4264 × 2848`) across `24p–59.94p` and ISO `800/12800`; restores stock `16:9` buckets when toggled Off. |
| **Native Menu Toggle (`Open Gate 3:2 3840x2560`, All 34 Languages)** | **Working** | Live On/Off switch and injected labels across all 34 camera menu languages, cleanly toggling `MP`, `AV/Imola/VDT`, `CP_RAM`, `CP_VEF`, `CP_DDX`, and `PID 0x4080` distortion bypass between native `3840 × 2560` 3:2 and stock `3840 × 2160` 16:9 (plus automatic `WBI2` warm-wake CP resync in volatile RAM mode). |
| **Hardware Shutter Angle (`Speed / Angle`)** | **Working** | Restores FX3's `PID 0x401c` CP angle encoder (`hook_355bda0`), physical wheel stepping (`hook_26a6f4c`), and automatic exposure recalculation across Rec FPS / S&Q changes (hardware-verified: e.g. `90.0° @ 50p -> 1/200s` vs `@ 25p -> 1/100s`); persists across cold reboots. |
| **Cine EI / Cine EI Quick / Base ISO `800 & 12800` / Embed LUT** | **Working (Needs More Field Testing)** | Full Log Shooting stack unlocked with native `VDF CMD 0x0134` (`vdf_set_ei_gain`), exact FX3 `±2 EV` EI ranges, 6 ISO-wheel EI stepper hooks, and `Embed LUT File`; live RAM hooks verified across cold reboot. |
| **16-Ratio Aspect Markers (`9:16`, `4:5`, `2.39:1`, …)** | **Working** | All 16 ratios unlocked on stock `Aspect Marker` leaf `0x1a4` with duplicate leaf `0x1a5` kept hidden. |
| **Movie Variable Shutter, BIG6 Home Screen & Power-Off Shutter Unlock** | **Working** | Menu items, Custom Key Setting (`Var. Shutter Select/Set.`, `Home/BIG6`), `C1` → BIG6 key hook, decimal `60.0` readout & rear-wheel stepping. |
| **Hardware OSD Exposure Assist (`ARRI False Color` & `Luma Waveform`)** | **Working (`31.7+ FPS`)** | Cached-DRAM `DMM 0x192` + `640 × 360` ARM64 NEON + triple-buffered VSync presenter + per-64B-cacheline dirty `dc cvac` flush (`DMA = 5.1 ms`, `RND = 4.0 ms` False Color / `11.1 ms` FC+WFM, zero MENU ghosting, calibrated S-Log3 vs Rec.709 luma). |
| **Simultaneous 12-bit Compressed Bayer `.SRAW` v3 + `XAVC .MP4` Recording (100% Native In-Camera Playback & Base FPS Sync)** | **Working (`SRAW LT v3` SD & `SRAW HQ` CFexpress)** | Records matched `Cxxxx.MP4 + Cxxxx.SRAW` pairs on physical `MOVIE REC` with exact **Base Recording FPS sync** (`23.976p .. 119.88p` & S&Q phase-locked VSYNC cadence) so **`PLAYBACK` uses Sony's 100% native built-in camera player** (video + 48 kHz audio + scrub + zoom + thumbnails) while NLEs automatically link synced 48 kHz LPCM stereo audio from companion `Cxxxx.MP4`. **`SRAW LT` (`RDC7` v3, adaptive VBR `~26–32 B/tile`, `~58–70 MB/s @ 24p/25p`, `~6.0:1–7.5:1` sub-range-boosted 12-bit Green + signed log chroma-diff `C - G`)** records zero-drop Open Gate `4240 × 2832` 12-bit RAW onto regular V60/V90 SD cards; **`SRAW HQ` (`RDC6`, `128 B/tile`, `~293 MB/s`)** records `1:1` hardware RDC6 onto CFexpress Type A. |
| **Adobe Premiere Pro `.SRAW` Suite v1.5.1 (`SRAWImporter.bundle` + `SRAWSourceSettings.plugin` + `SRAWControls.plugin`)** | **Working (Verified on Premiere 27.0, Ad-Hoc Universal `.pkg`)** | Universal macOS MediaCore suite (`arm64 + x86_64`) with dockable **`Effect Controls → Source`** tab + **`Sony SRAW Controls`** video effect (**ISO `As Shot` / `80..102400`** with automatic Cine EI offset, **1-Click Neutral Eyedropper + Kelvin/Tint WB**, **±6 EV Exposure**, **Sony S-Cinetone / S-Log3 / Rec.709 / Linear**, **Highlight Recovery**, **Contrast / Saturation**, **`.cube` 3D LUT**, live RGB waveform scope), **Full Apple Metal GPU Bayer Unpack** (`RDC7` + `RDC5` + 2D bilateral `RDC4` + `RDC6` + `RAW16`) + **Zero-Copy Unified Memory** + **8-Frame GPU LRU Cache**, full `SRAWEXT1` + companion `RTMD`/`M01.XML` camera/lens metadata, `--verify-clip` & `--bench`, companion `.MP4` / `.WAV` / `AUD3` audio, **Gyroflow v1.3 `.gcsv`**, and dual-illuminant **CinemaDNG 1.4** (`ExifIFD`) export. |
| **DaVinci Resolve `.SRAW` Suite v1.5.1 (`SRAWStudio.ofx.bundle` + `Sony SRAW Importer`)** | **Working (Ad-Hoc Universal `.pkg`, Zero-Download Source Build)** | Universal macOS **Apple Metal GPU OpenFX 1.4** plugin (`Sony 12-bit SRAW Reader` Generator & Filter, full GPU Bayer unpack + 8-frame GPU LRU cache + direct `MTLCommandQueue` `RGBA32Float` decoding with **`Auto (From SRAW Camera Metadata)`** gamma/color, automatic **Cine EI / Base ISO** & **As-Shot Kelvin/Tint WB**, Inspector readouts for **Recorded Exposure / Color & WB / Lens & IBIS**, 1-click **`Load Recorded Params to Custom`**, **DaVinci Wide Gamut / Intermediate**, **Sony S-Log3 / S-Gamut3.Cine**, **ACEScct / AP1**, **Sony S-Cinetone**, **Linear** & `.cube` 3D LUT) + **`Workspace → Workflow Integrations → Sony SRAW Importer`** batch Media Pool importer (dual-illuminant CinemaDNG 1.4 Camera RAW with full Kelvin/Tint/ISO/Shutter/Aperture/Lens detection, Media Pool metadata sync, synced 48 kHz BWF `.WAV` timelines, and Gyroflow `.gcsv`). |
| **1993 DOOM (`MENU → Setup → Display Option`)** | **Working** | Playable on LCD/EVF with physical controls. |
| **Persistence Across Power Off & Battery Pull (`--persist`)** | **Working (Optional)** | Cold-boot verified (`INIT_V26_CINEMA_LINE`) using an atomic single-FIFO reconfigure (`sequence_set_movie_format` + `sequence_restart_ee` + `sequence_change_hdmi_resolution`) followed by a synchronized post-EE `3:2` viewport refresh — opens directly into clean unsquished `3:2` Live View with zero cold-boot or Playback → Movie glitches. Preserves `0.5s` WBI2 fast boot; protected by Auto-Disarm (`boot_tries >= 2`), SD-card `NO_MOD` kill-switch, and clean USB coexistence. Default mode remains 100% volatile RAM. |
| **High Frame Rates (`100p / 120p`) & S&Q** | **Partial / Untested** | Sensor timing tables (`DrvParam_10`) are tuned for full-sensor readout (`24p / 25p / 30p / 50p / 60p`); switching to `100p/120p` or S&Q may fall back to 16:9 or require toggling Open Gate Off first. |

---

## Rebuilding Camera Modules from Source (Optional)

Prebuilt AArch64 `.so` payloads (`~430 KB` total) are included in `runtime/` for convenience. To rebuild every module from C/C++ source using `clang` + `ld.lld`:

```bash
# macOS
brew install llvm lld

# Build all Open Gate & Cinema Menu .so modules
make -B core

# Rebuild the freestanding AArch64 DOOM engine module (runtime/doom_a7s3.so.gz)
make doom
```

---

## Credits & Acknowledgments

- **Research, Reverse Engineering & Patches:** [@ilovemycamera](https://github.com/ilovemycamera)
- **USB / Senser Protocol Library:** [`ma1co/sony-pmca-re`](https://github.com/ma1co/sony-pmca-re) (MIT License)
- **DOOM Engine Base:** [`ozkl/doomgeneric`](https://github.com/ozkl/doomgeneric) & id Software's GPL-2.0 Linux DOOM release
