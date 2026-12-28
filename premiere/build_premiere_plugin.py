#!/usr/bin/env python3
"""Build, test, and install SRAWImporter.bundle, SRAWSourceSettings.plugin, and SRAWControls.plugin (ad-hoc signed Universal macOS) for Adobe Premiere Pro & After Effects."""

from __future__ import annotations

import argparse
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parent
REPO_ROOT = ROOT.parent
PLUGIN_VERSION = "1.3.1"
IMPORTER_BUNDLE_ID = "org.a7s3plus.premiere.SRAWImporter"
SRC_FX_BUNDLE_ID = "org.a7s3plus.premiere.SRAWSourceSettings"
CTRL_FX_BUNDLE_ID = "org.a7s3plus.premiere.SRAWControls"
DEFAULT_INSTALL_DIR = Path("/Library/Application Support/Adobe/Common/Plug-ins/7.0/MediaCore")


def make_info_plist(exec_name: str, bundle_id: str, pkg_type: str, signature: str) -> str:
    return f"""<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
\t<key>CFBundleDevelopmentRegion</key>
\t<string>English</string>
\t<key>CFBundleExecutable</key>
\t<string>{exec_name}</string>
\t<key>CFBundleIdentifier</key>
\t<string>{bundle_id}</string>
\t<key>CFBundleInfoDictionaryVersion</key>
\t<string>6.0</string>
\t<key>CFBundleName</key>
\t<string>{exec_name}</string>
\t<key>CFBundlePackageType</key>
\t<string>{pkg_type}</string>
\t<key>CFBundleShortVersionString</key>
\t<string>{PLUGIN_VERSION}</string>
\t<key>CFBundleSignature</key>
\t<string>{signature}</string>
\t<key>CFBundleSupportedPlatforms</key>
\t<array>
\t\t<string>MacOSX</string>
\t</array>
\t<key>CFBundleVersion</key>
\t<string>{PLUGIN_VERSION}</string>
\t<key>CSResourcesFileMapped</key>
\t<true/>
\t<key>LSMinimumSystemVersion</key>
\t<string>13.0</string>
</dict>
</plist>
"""


IMPORTER_PIPL_R = """type 'IMPT' {
    longint;
};
resource 'IMPT' (1000) {
    0x53524157 /* 'SRAW' */
};
"""


def make_effect_pipl_r(display_name: str, category: str, match_name: str) -> str:
    # PF_VERSION(1, 3, 1, PF_Stage_RELEASE=3, 0) = (1<<19)|(3<<15)|(1<<11)|(3<<9) = 626176
    return f"""#include "AEConfig.h"
#include "AE_EffectVers.h"
#include "AE_General.r"

resource 'PiPL' (16000) {{
    {{
        Kind {{ AEEffect }},
        Name {{ "{display_name}" }},
        Category {{ "{category}" }},
        CodeMacARM64 {{ "EffectMain" }},
        CodeMacIntel64 {{ "EffectMain" }},
        AE_PiPL_Version {{ 2, 0 }},
        AE_Effect_Spec_Version {{ PF_PLUG_IN_VERSION, PF_PLUG_IN_SUBVERS }},
        AE_Effect_Version {{ 626176 }},
        AE_Effect_Info_Flags {{ 0 }},
        AE_Effect_Global_OutFlags {{ 0x06000440 }},
        AE_Effect_Global_OutFlags_2 {{ 0x00000100 }},
        AE_Effect_Match_Name {{ "{match_name}" }},
        AE_Reserved_Info {{ 8 }}
    }}
}};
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


def find_ae_sdk(explicit: Path | None = None) -> Path:
    candidates: list[Path] = []
    if explicit:
        candidates.append(explicit.expanduser())
    env_ae = os.environ.get("AE_SDK_ROOT", "").strip()
    if env_ae:
        candidates.append(Path(env_ae).expanduser())

    candidates.extend([
        ROOT / "sdk" / "AfterEffectsSDK" / "Examples",
        ROOT / "sdk" / "ae_sdk" / "Examples",
    ])

    home = Path.home()
    for base_name in ("Developer", "Downloads", "Documents"):
        base = home / base_name
        if base.is_dir():
            for match in sorted(base.glob("**/AfterEffectsSDK*/**/Examples"), reverse=True):
                candidates.append(match)

    for cand in candidates:
        cand_ex = cand if (cand / "Headers" / "AE_Effect.h").is_file() else (cand / "Examples")
        if (cand_ex / "Headers" / "AE_Effect.h").is_file() and (cand_ex / "Resources" / "AE_General.r").is_file():
            return cand_ex.resolve()

    raise SystemExit(
        "ERROR: Adobe After Effects C++ SDK Examples (Headers/AE_Effect.h) not found.\n"
        "Download the free After Effects C++ SDK from Adobe Developer Console and either:\n"
        "  1) Copy Examples/ to premiere/sdk/AfterEffectsSDK/Examples, or\n"
        "  2) Pass AE_SDK_ROOT=\"/path/to/AfterEffectsSDK/Examples\""
    )


def run(cmd):
    print("+", " ".join(str(x) for x in cmd), flush=True)
    subprocess.run([str(x) for x in cmd], check=True)


def build_effect_plugin(
    out_dir: Path,
    bundle_name: str,
    exec_name: str,
    bundle_id: str,
    display_name: str,
    category: str,
    match_name: str,
    is_source_settings: bool,
    common_flags: list[str],
    pr_sdk: Path,
    ae_examples: Path,
) -> Path:
    bundle = out_dir / bundle_name
    if bundle.exists():
        shutil.rmtree(bundle)
    macos_dir = bundle / "Contents" / "MacOS"
    res_dir = bundle / "Contents" / "Resources"
    macos_dir.mkdir(parents=True)
    res_dir.mkdir(parents=True)

    (bundle / "Contents" / "Info.plist").write_text(make_info_plist(exec_name, bundle_id, "eFKT", "FXTC"))
    (bundle / "Contents" / "PkgInfo").write_text("eFKTFXTC")

    pipl_src = make_effect_pipl_r(display_name, category, match_name)
    with tempfile.NamedTemporaryFile("w", suffix=".r", delete=False) as tf:
        tf.write(pipl_src)
        r_path = Path(tf.name)
    try:
        run([
            "xcrun", "Rez", "-useDF",
            "-i", str(ae_examples / "Headers"),
            "-i", str(ae_examples / "Resources"),
            "-i", str(pr_sdk),
            "-D", "__MACH__",
            str(r_path),
            "-o", str(res_dir / f"{exec_name}.rsrc"),
        ])
    finally:
        r_path.unlink(missing_ok=True)

    extra_defs = ["-DSRAW_SOURCE_SETTINGS_MODE=1"] if is_source_settings else []
    exec_bin = macos_dir / exec_name
    run(
        common_flags
        + [
            "-I", str(ae_examples / "Headers"),
            "-I", str(ae_examples / "Headers" / "SP"),
            "-I", str(ae_examples / "Util"),
            *extra_defs,
            "-arch", "arm64", "-arch", "x86_64", "-bundle", "-fvisibility=hidden",
            str(ROOT / "sraw_controls_effect.mm"),
            str(ROOT / "sraw_metal_ui.mm"),
            "-o", str(exec_bin),
        ]
    )
    run(["strip", "-x", str(exec_bin)])
    run(["codesign", "--force", "--sign", "-", "--identifier", bundle_id, str(exec_bin)])
    run(["codesign", "--force", "--sign", "-", "--identifier", bundle_id, str(bundle)])
    run(["codesign", "--verify", "--strict", "--verbose=1", str(bundle)])
    return bundle


def install_bundle(src_bundle: Path, dest_dir: Path, bundle_id: str, exec_name: str):
    dest = dest_dir / src_bundle.name
    if dest.exists():
        shutil.rmtree(dest)
    shutil.copytree(src_bundle, dest)
    run(["xattr", "-cr", str(dest)])
    run(["codesign", "--force", "--sign", "-", "--identifier", bundle_id, str(dest / "Contents" / "MacOS" / exec_name)])
    run(["codesign", "--force", "--sign", "-", "--identifier", bundle_id, str(dest)])
    print(f"INSTALLED: {dest}", flush=True)


def main():
    ap = argparse.ArgumentParser(description="Build and self-test Universal macOS Sony SRAW Premiere Pro plugins")
    ap.add_argument("--out", type=Path, default=ROOT / "build")
    ap.add_argument("--sdk", type=Path, default=None, help="Path to Premiere Pro C++ SDK Examples/Headers")
    ap.add_argument("--ae-sdk", type=Path, default=None, help="Path to After Effects C++ SDK Examples/")
    ap.add_argument("--install", action="store_true", help="Install bundles into system Adobe MediaCore folder")
    args = ap.parse_args()

    sdk = find_sdk(args.sdk)
    ae_examples = find_ae_sdk(args.ae_sdk)
    out = args.out.resolve()
    out.mkdir(parents=True, exist_ok=True)
    home = Path.home().resolve()

    prefix_maps = [
        f"-ffile-prefix-map={REPO_ROOT}=.",
        f"-ffile-prefix-map={sdk}=/prsdk",
        f"-ffile-prefix-map={ae_examples}=/aesdk",
        f"-ffile-prefix-map={out}=/build",
        f"-ffile-prefix-map={home}=/builder",
    ]

    common = [
        "xcrun", "clang++", "-std=c++17", "-O3", "-fobjc-arc",
        "-mmacosx-version-min=13.0",
        "-Wall", "-Wextra", "-Wno-deprecated-declarations", "-Wno-unused-parameter", "-Wno-reorder-ctor",
        "-Wno-missing-field-initializers",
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

    # 2. Build Universal (arm64 + x86_64) release CLI tool
    sraw_tool = out / "sraw_tool"
    run(common + ["-DSRAW_CLI_TOOL=1", "-arch", "arm64", "-arch", "x86_64", str(ROOT / "sraw_tool.cpp"), str(ROOT / "sraw_metal_ui.mm"), "-o", str(sraw_tool)])
    run(["strip", "-x", str(sraw_tool)])

    # 3. Build Universal (arm64 + x86_64) ad-hoc signed SRAWImporter.bundle
    imp_bundle = out / "SRAWImporter.bundle"
    if imp_bundle.exists():
        shutil.rmtree(imp_bundle)
    macos_dir = imp_bundle / "Contents" / "MacOS"
    res_dir = imp_bundle / "Contents" / "Resources"
    macos_dir.mkdir(parents=True)
    res_dir.mkdir(parents=True)

    (imp_bundle / "Contents" / "Info.plist").write_text(
        make_info_plist("SRAWImporter", IMPORTER_BUNDLE_ID, "BNDL", "????")
    )
    (imp_bundle / "Contents" / "PkgInfo").write_text("BNDL????")

    with tempfile.NamedTemporaryFile("w", suffix=".r", delete=False) as tf:
        tf.write(IMPORTER_PIPL_R)
        r_path = Path(tf.name)
    try:
        run(["xcrun", "Rez", "-useDF", str(r_path), "-o", str(res_dir / "SRAWImporter.rsrc")])
    finally:
        r_path.unlink(missing_ok=True)

    imp_exec = macos_dir / "SRAWImporter"
    run(common + ["-arch", "arm64", "-arch", "x86_64", "-bundle", "-fvisibility=hidden",
                  str(ROOT / "sraw_importer.cpp"), str(ROOT / "sraw_metal_ui.mm"), "-o", str(imp_exec)])
    run(["strip", "-x", str(imp_exec)])
    run(["codesign", "--force", "--sign", "-", "--identifier", IMPORTER_BUNDLE_ID, str(imp_exec)])
    run(["codesign", "--force", "--sign", "-", "--identifier", IMPORTER_BUNDLE_ID, str(imp_bundle)])
    run(["codesign", "--verify", "--strict", "--verbose=1", str(imp_bundle)])

    # 4. Build Universal SRAWSourceSettings.plugin (dockable Effect Controls "Source" tab) & SRAWControls.plugin (Video Effects)
    src_fx_bundle = build_effect_plugin(
        out,
        "SRAWSourceSettings.plugin",
        "SRAWSourceSettings",
        SRC_FX_BUNDLE_ID,
        "Sony SRAW Source Settings",
        "Sony SRAW",
        "A7S3.SRAWSourceSettings",
        True,
        common,
        sdk,
        ae_examples,
    )
    ctrl_fx_bundle = build_effect_plugin(
        out,
        "SRAWControls.plugin",
        "SRAWControls",
        CTRL_FX_BUNDLE_ID,
        "Sony SRAW Controls",
        "Sony SRAW",
        "A7S3.SRAWControls",
        False,
        common,
        sdk,
        ae_examples,
    )

    # 5. End-to-end 4288x2848 (active 4240x2832) Open Gate 12-bit RDC6 + 48kHz WAV Premiere ABI test
    sample_clip = out / "A7S3_OpenGate_4240x2832_12bit.sraw"
    run([sraw_tool, "--make-test", sample_clip, "24", "4288", "2848"])
    run([sraw_tool, "--info", sample_clip])
    run([sraw_tool, "--test-plugin", imp_exec, sample_clip])

    if args.install:
        DEFAULT_INSTALL_DIR.mkdir(parents=True, exist_ok=True)
        # Update or remove any duplicate SRAWImporter.bundle placed in vendor subdirectories
        for dup in sorted(DEFAULT_INSTALL_DIR.glob("*/SRAWImporter.bundle")):
            try:
                shutil.rmtree(dup)
                print(f"REMOVED DUPLICATE: {dup}", flush=True)
            except PermissionError:
                print(f"NOTE: Updating duplicate in place not permitted without root: {dup}", flush=True)
        install_bundle(imp_bundle, DEFAULT_INSTALL_DIR, IMPORTER_BUNDLE_ID, "SRAWImporter")
        install_bundle(src_fx_bundle, DEFAULT_INSTALL_DIR, SRC_FX_BUNDLE_ID, "SRAWSourceSettings")
        install_bundle(ctrl_fx_bundle, DEFAULT_INSTALL_DIR, CTRL_FX_BUNDLE_ID, "SRAWControls")


if __name__ == "__main__":
    main()
