#!/usr/bin/env python3
"""Build, test, and install SRAWImporter.bundle (ad-hoc signed Universal macOS) for Adobe Premiere Pro & After Effects."""

from __future__ import annotations

import argparse
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parent
REPO_ROOT = ROOT.parent
BUNDLE_ID = "org.a7s3plus.premiere.SRAWImporter"
DEFAULT_INSTALL_DIR = Path("/Library/Application Support/Adobe/Common/Plug-ins/7.0/MediaCore")

INFO_PLIST = f"""<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
\t<key>CFBundleDevelopmentRegion</key>
\t<string>English</string>
\t<key>CFBundleExecutable</key>
\t<string>SRAWImporter</string>
\t<key>CFBundleIdentifier</key>
\t<string>{BUNDLE_ID}</string>
\t<key>CFBundleInfoDictionaryVersion</key>
\t<string>6.0</string>
\t<key>CFBundleName</key>
\t<string>SRAWImporter</string>
\t<key>CFBundlePackageType</key>
\t<string>BNDL</string>
\t<key>CFBundleShortVersionString</key>
\t<string>1.2.0</string>
\t<key>CFBundleSignature</key>
\t<string>????</string>
\t<key>CFBundleSupportedPlatforms</key>
\t<array>
\t\t<string>MacOSX</string>
\t</array>
\t<key>CFBundleVersion</key>
\t<string>1.2.0</string>
\t<key>CSResourcesFileMapped</key>
\t<true/>
\t<key>LSMinimumSystemVersion</key>
\t<string>13.0</string>
</dict>
</plist>
"""

PIPL_R = """type 'IMPT' {
    longint;
};
resource 'IMPT' (1000) {
    0x53524157 /* 'SRAW' */
};
"""


def find_sdk(explicit: Path | None = None) -> Path:
    candidates: list[Path] = []
    if explicit:
        candidates.append(explicit.expanduser())
    env_sdk = os.environ.get("PR_SDK_HEADERS", "").strip()
    if env_sdk:
        candidates.append(Path(env_sdk).expanduser())

    candidates.extend([
        ROOT / "sdk" / "Headers",
        ROOT / "sdk" / "Examples" / "Headers",
    ])

    home = Path.home()
    for base_name in ("Developer", "Downloads", "Documents"):
        base = home / base_name
        if base.is_dir():
            for match in sorted(base.glob("**/Premiere Pro * C++ SDK/Examples/Headers"), reverse=True):
                candidates.append(match)

    for cand in candidates:
        if (cand / "PrSDKImport.h").is_file():
            return cand.resolve()

    raise SystemExit(
        "ERROR: Adobe Premiere Pro C++ SDK Headers (PrSDKImport.h) not found.\n"
        "Download the free Premiere Pro C++ SDK from Adobe Developer Console and either:\n"
        "  1) Copy Examples/Headers to premiere/sdk/Headers, or\n"
        "  2) Pass PR_SDK_HEADERS=\"/path/to/Premiere Pro C++ SDK/Examples/Headers\""
    )


def run(cmd):
    print("+", " ".join(str(x) for x in cmd), flush=True)
    subprocess.run([str(x) for x in cmd], check=True)


def main():
    ap = argparse.ArgumentParser(description="Build and self-test Universal macOS SRAWImporter.bundle (ad-hoc signed)")
    ap.add_argument("--out", type=Path, default=ROOT / "build")
    ap.add_argument("--sdk", type=Path, default=None, help="Path to Premiere Pro C++ SDK Examples/Headers")
    ap.add_argument("--install", action="store_true", help="Install SRAWImporter.bundle into system Adobe MediaCore folder")
    args = ap.parse_args()

    sdk = find_sdk(args.sdk)
    out = args.out.resolve()
    out.mkdir(parents=True, exist_ok=True)
    home = Path.home().resolve()

    prefix_maps = [
        f"-ffile-prefix-map={REPO_ROOT}=.",
        f"-ffile-prefix-map={sdk}=/prsdk",
        f"-ffile-prefix-map={out}=/build",
        f"-ffile-prefix-map={home}=/builder",
    ]

    common = [
        "xcrun", "clang++", "-std=c++17", "-O3", "-fobjc-arc",
        "-mmacosx-version-min=13.0",
        "-Wall", "-Wextra", "-Wno-deprecated-declarations", "-Wno-unused-parameter", "-Wno-reorder-ctor",
        *prefix_maps,
        "-DPRMAC_ENV=1", "-DMAC_ENV=1",
        "-I", str(sdk), "-I", str(ROOT),
        "-framework", "CoreFoundation",
        "-framework", "CoreGraphics",
        "-framework", "Foundation",
        "-framework", "AppKit",
        "-framework", "Metal",
    ]

    # 1. Build & run ASan/UBSan self-test binary
    sraw_tool_asan = out / "sraw_tool_asan"
    run(common + ["-DSRAW_CLI_TOOL=1", "-arch", "arm64", "-g", "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
                  str(ROOT / "sraw_tool.cpp"), str(ROOT / "sraw_metal_ui.mm"), "-o", str(sraw_tool_asan)])
    run([sraw_tool_asan, "--self-test"])

    # 2. Build fast release CLI tool
    sraw_tool = out / "sraw_tool"
    run(common + ["-DSRAW_CLI_TOOL=1", "-arch", "arm64", str(ROOT / "sraw_tool.cpp"), str(ROOT / "sraw_metal_ui.mm"), "-o", str(sraw_tool)])

    # 3. Build Universal (arm64 + x86_64) ad-hoc signed SRAWImporter.bundle
    bundle = out / "SRAWImporter.bundle"
    if bundle.exists():
        shutil.rmtree(bundle)
    macos_dir = bundle / "Contents" / "MacOS"
    res_dir = bundle / "Contents" / "Resources"
    macos_dir.mkdir(parents=True)
    res_dir.mkdir(parents=True)

    (bundle / "Contents" / "Info.plist").write_text(INFO_PLIST)
    (bundle / "Contents" / "PkgInfo").write_text("BNDL????")

    with tempfile.NamedTemporaryFile("w", suffix=".r", delete=False) as tf:
        tf.write(PIPL_R)
        r_path = Path(tf.name)
    try:
        run(["xcrun", "Rez", "-useDF", str(r_path), "-o", str(res_dir / "SRAWImporter.rsrc")])
    finally:
        r_path.unlink(missing_ok=True)

    exec_bin = macos_dir / "SRAWImporter"
    run(common + ["-arch", "arm64", "-arch", "x86_64", "-bundle", "-fvisibility=hidden",
                  str(ROOT / "sraw_importer.cpp"), str(ROOT / "sraw_metal_ui.mm"), "-o", str(exec_bin)])
    run(["strip", "-x", str(exec_bin)])
    run(["codesign", "--force", "--sign", "-", "--identifier", BUNDLE_ID, str(exec_bin)])
    run(["codesign", "--force", "--sign", "-", "--identifier", BUNDLE_ID, str(bundle)])
    run(["codesign", "--verify", "--strict", "--verbose=1", str(bundle)])

    # 4. End-to-end 4288x2848 (active 4240x2832) Open Gate 12-bit RDC6 + 48kHz WAV Premiere ABI test
    sample_clip = out / "A7S3_OpenGate_4240x2832_12bit.sraw"
    run([sraw_tool, "--make-test", sample_clip, "24", "4288", "2848"])
    run([sraw_tool, "--info", sample_clip])
    run([sraw_tool, "--test-plugin", exec_bin, sample_clip])

    if args.install:
        DEFAULT_INSTALL_DIR.mkdir(parents=True, exist_ok=True)
        dest = DEFAULT_INSTALL_DIR / "SRAWImporter.bundle"
        if dest.exists():
            shutil.rmtree(dest)
        shutil.copytree(bundle, dest)
        run(["xattr", "-cr", str(dest)])
        run(["codesign", "--force", "--sign", "-", "--identifier", BUNDLE_ID, str(dest / "Contents/MacOS/SRAWImporter")])
        run(["codesign", "--force", "--sign", "-", "--identifier", BUNDLE_ID, str(dest)])
        print(f"INSTALLED: {dest}", flush=True)


if __name__ == "__main__":
    main()
