#!/usr/bin/env python3
"""Build, test, and install SRAWStudio.ofx.bundle + Workflow Integration for DaVinci Resolve on macOS."""

from __future__ import annotations

import argparse
import os
from pathlib import Path
import shutil
import subprocess

ROOT = Path(__file__).resolve().parent
REPO_ROOT = ROOT.parent
BUNDLE_ID = "org.a7s3plus.resolve.SRAWStudio"
VERSION = "1.3.0"

DEFAULT_OFX_SDK = Path("/Library/Application Support/Blackmagic Design/DaVinci Resolve/Developer/OpenFX")
OFX_INSTALL_DIR = Path("/Library/OFX/Plugins")
WORKFLOW_INSTALL_DIR = Path("/Library/Application Support/Blackmagic Design/DaVinci Resolve/Workflow Integration Plugins")

OFX_SUPPORT_CPP = [
    "ofxsCore.cpp",
    "ofxsImageEffect.cpp",
    "ofxsInteract.cpp",
    "ofxsLog.cpp",
    "ofxsMultiThread.cpp",
    "ofxsParams.cpp",
    "ofxsProperty.cpp",
    "ofxsPropertyValidation.cpp",
]

INFO_PLIST = f"""<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
\t<key>CFBundleDevelopmentRegion</key>
\t<string>English</string>
\t<key>CFBundleExecutable</key>
\t<string>SRAWStudio.ofx</string>
\t<key>CFBundleIdentifier</key>
\t<string>{BUNDLE_ID}</string>
\t<key>CFBundleInfoDictionaryVersion</key>
\t<string>6.0</string>
\t<key>CFBundleName</key>
\t<string>SRAWStudio</string>
\t<key>CFBundlePackageType</key>
\t<string>BNDL</string>
\t<key>CFBundleShortVersionString</key>
\t<string>{VERSION}</string>
\t<key>CFBundleVersion</key>
\t<string>{VERSION}</string>
\t<key>CSResourcesFileMapped</key>
\t<true/>
\t<key>LSMinimumSystemVersion</key>
\t<string>13.0</string>
</dict>
</plist>
"""


def find_ofx_sdk(explicit: Path | None = None) -> Path:
    candidates: list[Path] = []
    if explicit:
        candidates.append(explicit.expanduser())
    env_sdk = os.environ.get("OFX_SDK_ROOT", "").strip()
    if env_sdk:
        candidates.append(Path(env_sdk).expanduser())
    candidates.extend([
        ROOT / "sdk" / "OpenFX",
        DEFAULT_OFX_SDK,
    ])
    for cand in candidates:
        if (cand / "OpenFX-1.4" / "include" / "ofxCore.h").is_file() and (cand / "Support" / "include" / "ofxsImageEffect.h").is_file():
            return cand.resolve()
    raise SystemExit(
        "ERROR: DaVinci Resolve OpenFX SDK not found.\n"
        "Install DaVinci Resolve (which includes /Library/Application Support/Blackmagic Design/DaVinci Resolve/Developer/OpenFX)\n"
        "or set OFX_SDK_ROOT=/path/to/Developer/OpenFX"
    )


def run(cmd):
    print("+", " ".join(str(x) for x in cmd), flush=True)
    subprocess.run([str(x) for x in cmd], check=True)


def main():
    ap = argparse.ArgumentParser(description="Build and self-test Universal macOS SRAWStudio.ofx.bundle for DaVinci Resolve")
    ap.add_argument("--out", type=Path, default=ROOT / "build")
    ap.add_argument("--sdk", type=Path, default=None, help="Path to DaVinci Resolve Developer/OpenFX directory")
    ap.add_argument("--install", action="store_true", help="Install SRAWStudio.ofx.bundle and Workflow Integration on macOS")
    args = ap.parse_args()

    ofx_sdk = find_ofx_sdk(args.sdk)
    ofx_inc = ofx_sdk / "OpenFX-1.4" / "include"
    sup_inc = ofx_sdk / "Support" / "include"
    sup_lib = ofx_sdk / "Support" / "Library"

    out = args.out.resolve()
    out.mkdir(parents=True, exist_ok=True)
    home = Path.home().resolve()

    prefix_maps = [
        f"-ffile-prefix-map={REPO_ROOT}=.",
        f"-ffile-prefix-map={ofx_sdk}=/ofxsdk",
        f"-ffile-prefix-map={out}=/build",
        f"-ffile-prefix-map={home}=/builder",
    ]

    common_flags = [
        "xcrun", "clang++", "-std=c++17", "-O3",
        "-mmacosx-version-min=13.0",
        "-Wall", "-Wextra", "-Wno-deprecated-declarations", "-Wno-unused-parameter",
        *prefix_maps,
        "-I", str(ofx_inc),
        "-I", str(sup_inc),
        "-I", str(ROOT),
        "-I", str(REPO_ROOT / "premiere"),
    ]

    frameworks = [
        "-framework", "CoreFoundation",
        "-framework", "Foundation",
        "-framework", "Metal",
    ]

    # 1. Build & run ASan + UBSan self-test binary (codec + 5 Resolve color sciences + 3D LUT + Metal==CPU parity)
    tool_asan = out / "sraw_resolve_tool_asan"
    run(common_flags + [
        "-fobjc-arc", "-arch", "arm64", "-g", "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
        str(ROOT / "sraw_resolve_tool.mm"),
        str(ROOT / "sraw_ofx_metal.mm"),
        *frameworks,
        "-o", str(tool_asan),
    ])
    run([tool_asan, "--self-test"])

    # 2. Build Universal (arm64 + x86_64) ad-hoc signed sraw_resolve_tool CLI
    tool_bin = out / "sraw_resolve_tool"
    run(common_flags + [
        "-fobjc-arc", "-arch", "arm64", "-arch", "x86_64",
        str(ROOT / "sraw_resolve_tool.mm"),
        str(ROOT / "sraw_ofx_metal.mm"),
        *frameworks,
        "-o", str(tool_bin),
    ])
    run(["strip", "-x", str(tool_bin)])
    run(["codesign", "--force", "--sign", "-", "--identifier", f"{BUNDLE_ID}.tool", str(tool_bin)])

    # 3. Compile OpenFX C++ Support objects + plugin Universal (arm64 + x86_64)
    obj_dir = out / "objs"
    obj_dir.mkdir(parents=True, exist_ok=True)
    obj_files: list[Path] = []

    for src_name in OFX_SUPPORT_CPP:
        src_path = sup_lib / src_name
        obj_path = obj_dir / (Path(src_name).stem + ".o")
        run(common_flags + [
            "-arch", "arm64", "-arch", "x86_64",
            "-fvisibility=hidden",
            "-Wno-unused-variable", "-Wno-sign-compare",
            "-c", str(src_path), "-o", str(obj_path),
        ])
        obj_files.append(obj_path)

    plug_obj = obj_dir / "sraw_ofx_plugin.o"
    run(common_flags + [
        "-arch", "arm64", "-arch", "x86_64",
        "-fvisibility=hidden",
        "-c", str(ROOT / "sraw_ofx_plugin.cpp"), "-o", str(plug_obj),
    ])
    obj_files.append(plug_obj)

    metal_obj = obj_dir / "sraw_ofx_metal.o"
    run(common_flags + [
        "-fobjc-arc",
        "-arch", "arm64", "-arch", "x86_64",
        "-fvisibility=hidden",
        "-c", str(ROOT / "sraw_ofx_metal.mm"), "-o", str(metal_obj),
    ])
    obj_files.append(metal_obj)

    bundle = out / "SRAWStudio.ofx.bundle"
    if bundle.exists():
        shutil.rmtree(bundle)
    macos_dir = bundle / "Contents" / "MacOS"
    macos_dir.mkdir(parents=True, exist_ok=True)
    (bundle / "Contents" / "Info.plist").write_text(INFO_PLIST)
    (bundle / "Contents" / "PkgInfo").write_text("BNDL????")

    ofx_exec = macos_dir / "SRAWStudio.ofx"
    run([
        "xcrun", "clang++", "-std=c++17", "-O3",
        "-mmacosx-version-min=13.0",
        "-arch", "arm64", "-arch", "x86_64",
        "-bundle", "-fvisibility=hidden",
        *[str(o) for o in obj_files],
        *frameworks,
        "-framework", "OpenCL",
        "-framework", "AppKit",
        "-o", str(ofx_exec),
    ])
    run(["strip", "-x", str(ofx_exec)])
    run(["codesign", "--force", "--sign", "-", "--identifier", BUNDLE_ID, str(ofx_exec)])
    run(["codesign", "--force", "--sign", "-", "--identifier", BUNDLE_ID, str(bundle)])
    run(["codesign", "--verify", "--strict", "--verbose=1", str(bundle)])

    # 4. Run OpenFX dynamic export & host initialization ABI test
    run([tool_bin, "--test-ofx", ofx_exec])

    if args.install:
        try:
            OFX_INSTALL_DIR.mkdir(parents=True, exist_ok=True)
            dest_ofx = OFX_INSTALL_DIR / "SRAWStudio.ofx.bundle"
            if dest_ofx.exists():
                shutil.rmtree(dest_ofx)
            shutil.copytree(bundle, dest_ofx)
            run(["xattr", "-cr", str(dest_ofx)])
            run(["codesign", "--force", "--sign", "-", "--identifier", BUNDLE_ID, str(dest_ofx / "Contents/MacOS/SRAWStudio.ofx")])
            run(["codesign", "--force", "--sign", "-", "--identifier", BUNDLE_ID, str(dest_ofx)])

            WORKFLOW_INSTALL_DIR.mkdir(parents=True, exist_ok=True)
            wf_helper_dir = WORKFLOW_INSTALL_DIR / "SRAWStudio"
            wf_helper_dir.mkdir(parents=True, exist_ok=True)
            dest_tool = wf_helper_dir / "sraw_resolve_tool"
            shutil.copy2(tool_bin, dest_tool)
            os.chmod(dest_tool, 0o755)
            run(["xattr", "-cr", str(dest_tool)])
            run(["codesign", "--force", "--sign", "-", "--identifier", f"{BUNDLE_ID}.tool", str(dest_tool)])

            dest_script = WORKFLOW_INSTALL_DIR / "Sony SRAW Importer.py"
            shutil.copy2(ROOT / "Sony SRAW Importer.py", dest_script)
            os.chmod(dest_script, 0o755)
            run(["xattr", "-cr", str(dest_script)])

            print(f"INSTALLED OpenFX Plugin:      {dest_ofx}", flush=True)
            print(f"INSTALLED Workflow Importer:  {dest_script}", flush=True)
        except PermissionError:
            raise SystemExit(
                f"ERROR: /Library/OFX/Plugins requires root permissions on macOS.\n"
                f"Run: sudo python3 {ROOT / 'build_davinci_plugin.py'} --install\n"
                f"or run: ./davinci/installer/install_macos.command"
            )


if __name__ == "__main__":
    main()
