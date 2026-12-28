#!/usr/bin/env python3
# Sony 12-bit SRAW Importer — DaVinci Resolve Workflow Integration Script
#
# Installed at:
#   /Library/Application Support/Blackmagic Design/DaVinci Resolve/Workflow Integration Plugins/Sony SRAW Importer.py
#
# Opens from DaVinci Resolve:
#   Workspace -> Workflow Integrations -> Sony SRAW Importer

import glob
import json
import os
from pathlib import Path
import subprocess
import sys

WIN_ID = "org.a7s3plus.resolve.SonySrawImporter"

SCRIPT_DIR = Path(__file__).resolve().parent
TOOL_CANDIDATES = [
    SCRIPT_DIR / "SRAWStudio" / "sraw_resolve_tool",
    SCRIPT_DIR.parent / "build" / "sraw_resolve_tool",
    Path("/Library/Application Support/Blackmagic Design/DaVinci Resolve/Workflow Integration Plugins/SRAWStudio/sraw_resolve_tool"),
]


def find_tool() -> str:
    for cand in TOOL_CANDIDATES:
        if cand.is_file() and os.access(cand, os.X_OK):
            return str(cand)
    return ""


def inspect_sraw(tool_bin: str, clip_path: str) -> dict:
    if not tool_bin:
        return {"valid": False, "path": clip_path}
    try:
        out = subprocess.check_output([tool_bin, "--json-info", clip_path], stderr=subprocess.STDOUT, text=True)
        for line in out.splitlines():
            line = line.strip()
            if line.startswith("{") and line.endswith("}"):
                return json.loads(line)
    except Exception:
        pass
    return {"valid": False, "path": clip_path}


def run_resolve_ui():
    ui = fusion.UIManager
    dispatcher = bmd.UIDispatcher(ui)

    existing = ui.FindWindow(WIN_ID)
    if existing:
        existing.Show()
        existing.Raise()
        return

    tool_bin = find_tool()
    clips = []  # list of metadata dicts

    win = dispatcher.AddWindow(
        {
            "ID": WIN_ID,
            "WindowTitle": "a7s3-plus — Sony 12-bit .SRAW Importer for DaVinci Resolve",
            "Geometry": [140, 130, 980, 560],
        },
        ui.VGroup(
            {"Spacing": 8},
            [
                ui.Label(
                    {
                        "Text": "<b>Sony 12-bit .SRAW Media Pool &amp; Timeline Importer</b> &nbsp; "
                                "<span style='color:#9aa0a6;'>(SRAW LT / SRAW HQ / Open Gate 4240x2832)</span>",
                        "Weight": 0,
                    }
                ),
                ui.HGroup(
                    {"Weight": 0, "Spacing": 6},
                    [
                        ui.Button({"ID": "BtnAddFiles", "Text": "Add .SRAW Clip…"}),
                        ui.Button({"ID": "BtnAddFolder", "Text": "Scan Card / Folder…"}),
                        ui.Button({"ID": "BtnClear", "Text": "Clear List"}),
                        ui.HGap(0, 1),
                    ],
                ),
                ui.Tree(
                    {
                        "ID": "ClipTree",
                        "ColumnCount": 8,
                        "SortingEnabled": False,
                        "AlternatingRowColors": True,
                        "RootIsDecorated": False,
                        "Weight": 1,
                    }
                ),
                ui.HGroup(
                    {"Weight": 0, "Spacing": 8},
                    [
                        ui.Label({"Text": "Import Workflow:", "Weight": 0}),
                        ui.ComboBox({"ID": "ModeCombo", "Weight": 1}),
                    ],
                ),
                ui.HGroup(
                    {"Weight": 0, "Spacing": 8},
                    [
                        ui.Label({"Text": "Output / Cache Folder (optional):", "Weight": 0}),
                        ui.LineEdit(
                            {
                                "ID": "OutDirEdit",
                                "PlaceholderText": "Default: <clip_folder>/SRAW_Resolve",
                                "Weight": 1,
                            }
                        ),
                        ui.Button({"ID": "BtnPickOut", "Text": "Browse…", "Weight": 0}),
                    ],
                ),
                ui.HGroup(
                    {"Weight": 0, "Spacing": 14},
                    [
                        ui.CheckBox(
                            {
                                "ID": "ChkGyro",
                                "Text": "Export Gyroflow v1.3 (.gcsv) motion log",
                                "Checked": True,
                            }
                        ),
                        ui.CheckBox(
                            {
                                "ID": "ChkTimeline",
                                "Text": "Create new timeline from imported CinemaDNG clips",
                                "Checked": False,
                            }
                        ),
                        ui.HGap(0, 1),
                    ],
                ),
                ui.Label(
                    {
                        "ID": "StatusLbl",
                        "Text": "Ready. Tip: You can also drop Effects -> OpenFX -> Generators -> Sony 12-bit SRAW Reader directly onto any timeline.",
                        "WordWrap": True,
                        "Weight": 0,
                    }
                ),
                ui.HGroup(
                    {"Weight": 0, "Spacing": 8},
                    [
                        ui.HGap(0, 1),
                        ui.Button({"ID": "BtnImport", "Text": "Import into Media Pool", "MinimumSize": [190, 32]}),
                        ui.Button({"ID": "BtnClose", "Text": "Close", "MinimumSize": [90, 32]}),
                    ],
                ),
            ],
        ),
    )

    tree = win.Find("ClipTree")
    tree.SetHeaderLabels(["Clip", "Active Res", "Format", "FPS / TC", "Lens & Aperture", "ISO / Shutter", "WB", "Gamma / Audio"])
    for idx, w in enumerate([125, 90, 82, 125, 175, 125, 100, 125]):
        tree.ColumnWidth[idx] = w

    combo = win.Find("ModeCombo")
    combo.AddItems([
        "Native Resolve Camera RAW Tab (Lossless 16-bit CinemaDNG 1.4 + Synced 48 kHz BWF .WAV)",
        "Zero-Bloat Live Metal Timeline (Extract Synced 48 kHz .WAV + FCPXML Timeline for OpenFX SRAW Reader)",
    ])

    status_lbl = win.Find("StatusLbl")
    if not tool_bin:
        status_lbl.Text = "Warning: sraw_resolve_tool helper binary not found in Workflow Integration Plugins/SRAWStudio."

    def format_shutter(info: dict) -> str:
        ang = info.get("shutter_angle_mdeg", 0) or 0
        sh_n, sh_d = info.get("shutter_num", 0) or 0, info.get("shutter_den", 0) or 0
        if ang >= 1000:
            return f"{ang / 1000.0:.1f} deg"
        if sh_n == 1 and sh_d > 0:
            return f"1/{sh_d}s"
        if sh_n > 0 and sh_d > 0:
            return f"{sh_n}/{sh_d}s"
        return "-"

    def format_lens(info: dict) -> str:
        parts = []
        lm = (info.get("lens_model") or "").strip()
        if lm:
            parts.append(lm)
        fl = info.get("focal_length_mm") or 0.0
        if fl > 0 and not lm:
            parts.append(f"{fl:.1f}mm")
        fn = info.get("f_number") or 0.0
        if fn > 0:
            parts.append(f"f/{fn:.2g}")
        fd = info.get("focus_distance_m") or 0.0
        if fd > 0:
            parts.append(f"{fd:.2f}m")
        return "  ".join(parts) if parts else "E-Mount / Manual"

    def apply_resolve_clip_metadata(items, info: dict):
        if not items or not info.get("valid"):
            return
        iso_val = info.get("exposure_index") or info.get("iso") or 0
        base_iso = info.get("base_iso") or iso_val
        sh_s = format_shutter(info)
        fn = info.get("f_number") or 0.0
        fl = info.get("focal_length_mm") or 0.0
        fd = info.get("focus_distance_m") or 0.0
        wb_k = info.get("wb_kelvin") or 5500
        wb_m = info.get("wb_mode") or "Auto"
        wb_t = info.get("wb_tint") or 0
        gamma_lbl = info.get("gamma_label") or ("S-Log3" if info.get("slog3") else "Rec.709")
        prim_lbl = info.get("primaries_label") or ("S-Gamut3.Cine" if info.get("slog3") else "Rec.709")
        lens_m = (info.get("lens_model") or "").strip()
        ibis_m = (info.get("ibis_mode") or "").strip()

        notes = [f"a7s3-plus {info.get('format', 'SRAW')} 12-bit ({info.get('active_w')}x{info.get('active_h')})"]
        if iso_val != base_iso and base_iso:
            notes.append(f"Base ISO {base_iso} / {iso_val} EI")
        elif iso_val:
            notes.append(f"ISO {iso_val}")
        if sh_s != "-":
            notes.append(f"Shutter {sh_s}")
        if fn > 0:
            notes.append(f"f/{fn:.2g}")
        notes.append(f"{wb_k}K ({wb_m})")
        notes.append(f"{gamma_lbl} / {prim_lbl}")
        if lens_m:
            notes.append(lens_m)
        if ibis_m:
            notes.append(ibis_m)

        meta = {
            "Camera Manufacturer": "Sony",
            "Camera Type": "ILCE-7SM3",
            "ISO": str(iso_val) if iso_val else "",
            "White Point (Kelvin)": str(wb_k),
            "White Balance Tint": str(wb_t),
            "Gamma Notes": gamma_lbl,
            "Color Space Notes": prim_lbl,
            "Format": f"Sony 12-bit {info.get('format', 'SRAW')}",
            "Comments": " | ".join(notes),
        }
        if sh_s != "-":
            meta["Shutter"] = sh_s
            meta["Shutter Speed"] = sh_s
        if lens_m:
            meta["Lens Type"] = lens_m
        if fl > 0:
            meta["Focal Point (mm)"] = f"{fl:.1f}"
        if fn > 0:
            meta["Aperture"] = f"f/{fn:.2g}"
        if fd > 0:
            meta["Distance"] = f"{fd:.2f} m"
        reel = (info.get("reel") or "").strip()
        if reel:
            meta["Reel Name"] = reel

        clean_meta = {k: v for k, v in meta.items() if v != ""}
        for item in items:
            try:
                if not item.SetMetadata(clean_meta):
                    for k, v in clean_meta.items():
                        try:
                            item.SetMetadata(k, v)
                        except Exception:
                            pass
            except Exception:
                pass

    def refresh_tree():
        tree.Clear()
        for info in clips:
            it = tree.NewItem()
            p = Path(info["path"])
            it.Text[0] = p.name
            if info.get("valid"):
                it.Text[1] = f"{info['active_w']}x{info['active_h']}"
                it.Text[2] = info.get("format", "SRAW")
                it.Text[3] = f"{info.get('fps', 24.0):.3f}p | {info.get('timecode', '00:00:00:00')}"
                it.Text[4] = format_lens(info)
                iso_v = info.get("exposure_index") or info.get("iso") or 0
                base_v = info.get("base_iso") or iso_v
                iso_s = f"{iso_v} EI (B{base_v})" if (iso_v and base_v and iso_v != base_v) else f"ISO {iso_v}"
                it.Text[5] = f"{iso_s}  {format_shutter(info)}"
                it.Text[6] = f"{info.get('wb_kelvin', 5500)}K ({info.get('wb_mode', 'Auto')})"
                gamma_s = info.get("gamma_label") or ("S-Log3" if info.get("slog3") else "Rec.709")
                aud_s = "48k" if info.get("has_audio") else "NoAud"
                it.Text[7] = f"{gamma_s} | {aud_s}"
            else:
                it.Text[1] = "Invalid / Unreadable"
            tree.AddTopLevelItem(it)

    def add_clip_path(p_str: str):
        if not p_str:
            return
        norm = str(Path(p_str).resolve())
        if any(c["path"] == norm for c in clips):
            return
        clips.append(inspect_sraw(tool_bin, norm))

    def on_add_files(ev):
        chosen = fusion.RequestFile("", "", {"FReqB_SeqGather": False, "FReqS_Title": "Select Sony 12-bit .SRAW Clip"})
        if chosen:
            add_clip_path(str(chosen))
            refresh_tree()
            status_lbl.Text = f"Queued {len(clips)} .SRAW clip(s)."

    def on_add_folder(ev):
        folder = fusion.RequestDir("", {"FReqS_Title": "Select SD / CFexpress Card or Folder with .SRAW Clips"})
        if folder:
            root = Path(str(folder))
            found = sorted(list(root.rglob("*.SRAW")) + list(root.rglob("*.sraw")))
            for f in found:
                add_clip_path(str(f))
            refresh_tree()
            status_lbl.Text = f"Found {len(found)} clip(s) in {root.name} ({len(clips)} total queued)."

    def on_clear(ev):
        clips.clear()
        refresh_tree()
        status_lbl.Text = "Cleared clip queue."

    def on_pick_out(ev):
        folder = fusion.RequestDir("", {"FReqS_Title": "Select Output Folder for Extracted Audio / CinemaDNG"})
        if folder:
            win.Find("OutDirEdit").Text = str(folder)

    def on_import(ev):
        if not tool_bin:
            status_lbl.Text = "Error: sraw_resolve_tool binary is missing."
            return
        valid_clips = [c for c in clips if c.get("valid")]
        if not valid_clips:
            status_lbl.Text = "Add at least one valid .SRAW clip first."
            return

        pm = resolve.GetProjectManager()
        proj = pm.GetCurrentProject() if pm else None
        mp = proj.GetMediaPool() if proj else None
        if not proj or not mp:
            status_lbl.Text = "Error: Open a DaVinci Resolve project before importing."
            return

        mode_idx = combo.CurrentIndex
        custom_out = win.Find("OutDirEdit").Text.strip()
        do_gyro = bool(win.Find("ChkGyro").Checked)
        do_tl = bool(win.Find("ChkTimeline").Checked)

        imported_items = []
        imported_count = 0

        for idx, info in enumerate(valid_clips, 1):
            src = Path(info["path"])
            base_out = Path(custom_out) if custom_out else (src.parent / "SRAW_Resolve")
            base_out.mkdir(parents=True, exist_ok=True)
            status_lbl.Text = f"[{idx}/{len(valid_clips)}] Processing {src.name}…"
            win.Repaint()

            if do_gyro and info.get("gyro_samples", 0) > 0:
                gcsv_path = src.with_suffix(".gcsv")
                subprocess.run([tool_bin, "--export-gcsv", str(src), str(gcsv_path)], check=False)

            if mode_idx == 0:
                dng_dir = base_out / f"{src.stem}_CDNG"
                rc = subprocess.run([tool_bin, "--export-dng", str(src), str(dng_dir)], check=False).returncode
                if rc == 0:
                    dngs = sorted(glob.glob(str(dng_dir / "*.dng")))
                    wavs = sorted(glob.glob(str(dng_dir / "*.wav")) + glob.glob(str(dng_dir / "*.WAV")))
                    to_imp = []
                    if dngs:
                        to_imp.append(str(dng_dir))
                    to_imp.extend(wavs)
                    items = mp.ImportMedia(to_imp) if to_imp else []
                    if items:
                        apply_resolve_clip_metadata(items, info)
                        imported_items.extend(items)
                        imported_count += 1
            else:
                xml_dir = base_out / f"{src.stem}_LiveMetal"
                proc = subprocess.run(
                    [tool_bin, "--export-fcpxml", str(src), str(xml_dir)],
                    capture_output=True,
                    text=True,
                    check=False,
                )
                if proc.returncode == 0:
                    fcpxml_file = xml_dir / f"{src.stem}_Resolve.fcpxml"
                    wav_file = xml_dir / f"{src.stem}_Audio.wav"
                    if wav_file.is_file():
                        aud_items = mp.ImportMedia([str(wav_file)])
                        if aud_items:
                            apply_resolve_clip_metadata(aud_items, info)
                    if fcpxml_file.is_file():
                        mp.ImportTimelineFromFile(
                            str(fcpxml_file),
                            {"timelineName": f"{src.stem}_SRAW", "importSourceClips": True},
                        )
                        imported_count += 1

        if mode_idx == 0 and do_tl and imported_items:
            mp.CreateTimelineFromClips("Sony_SRAW_Timeline", imported_items)

        if mode_idx == 0:
            status_lbl.Text = f"Imported {imported_count}/{len(valid_clips)} clip(s) as lossless 16-bit CinemaDNG 1.4 + synced BWF WAV (Color Page -> Camera RAW ready)."
        else:
            status_lbl.Text = (
                f"Imported {imported_count}/{len(valid_clips)} synced timeline(s)! "
                f"Drop OpenFX -> a7s3-plus RAW -> Sony 12-bit SRAW Reader onto the timeline clip and select the .SRAW file."
            )

    def on_close(ev):
        dispatcher.ExitLoop()

    win.On[WIN_ID].Close = on_close
    win.On["BtnClose"].Clicked = on_close
    win.On["BtnAddFiles"].Clicked = on_add_files
    win.On["BtnAddFolder"].Clicked = on_add_folder
    win.On["BtnClear"].Clicked = on_clear
    win.On["BtnPickOut"].Clicked = on_pick_out
    win.On["BtnImport"].Clicked = on_import

    win.Show()
    dispatcher.RunLoop()


if __name__ in ("__main__", "Sony SRAW Importer"):
    if "fusion" in globals() and "resolve" in globals():
        run_resolve_ui()
    else:
        print("Run this Workflow Integration inside DaVinci Resolve: Workspace -> Workflow Integrations -> Sony SRAW Importer")
