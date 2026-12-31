#!/usr/bin/env python3
import os
import sys
import time
import traceback
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
LOG_PATH = ROOT / 'analysis' / 'last_load_output.txt'


class Tee:
    def __init__(self, stream, log_file):
        self.stream = stream
        self.log_file = log_file

    def write(self, data):
        self.stream.write(data)
        self.stream.flush()
        self.log_file.write(data)
        self.log_file.flush()

    def flush(self):
        self.stream.flush()
        self.log_file.flush()


log_fh = open(LOG_PATH, 'w', encoding='utf-8')
try:
    os.chmod(LOG_PATH, 0o666)
except Exception:
    pass
sys.stdout = Tee(sys.__stdout__, log_fh)
sys.stderr = Tee(sys.__stderr__, log_fh)

for sp in (ROOT / '.venv/lib').glob('python*/site-packages'):
    sys.path.insert(0, str(sp))
if (ROOT / 'vendor').exists():
    sys.path.insert(0, str(ROOT / 'vendor'))
sys.path.insert(0, str(ROOT / 'analysis'))
sys.path.insert(0, str(ROOT / 'sony-pmca-re'))

from stand import (
    complete,
    read_file,
    write_file,
    unmount_pmhome,
    run_script,
    LIBJIT,
    format_jiritsu_status,
    emergency_free_jiritsu_space,
)
from pmca.commands.usb import senserShellCommand

MAX_DOOM_WAD_BYTES = 8_500_000  # /tmp/jiritsu is 24 MiB total; only Shareware DOOM1.WAD (~4.2 MB) fits safely

ENABLE_PERSISTENT = '--persistent' in sys.argv
FORCE_RELOAD = '--reload' in sys.argv
pos_args = [a for a in sys.argv[1:] if not a.startswith('--')]
ARG = pos_args[0] if pos_args else 'doom'
if ARG == 'all':
    ARG = 'doom'
if ARG in ('1', '6', 'fhd1', 'noaction'):
    sys.exit(f'Refusing profile {ARG}: unsafe on A7S III (use doom, og_menu, dci4k, fhd6, 2, 3, or base).')


def ensure_doom_wad_gz():
    """Locate or compress user-supplied Shareware DOOM1.WAD (<= 8.5 MB) into runtime/doom1.wad.gz."""
    import gzip
    import struct
    gz_path = ROOT / 'runtime' / 'doom1.wad.gz'
    candidates = [
        ROOT / 'DOOM1.WAD', ROOT / 'doom1.wad', ROOT / 'freedoom1.wad', ROOT / 'DOOM.WAD', ROOT / 'doom.wad',
        ROOT / 'runtime' / 'DOOM1.WAD', ROOT / 'runtime' / 'doom1.wad', ROOT / 'runtime' / 'freedoom1.wad',
    ]
    oversized = []
    for cand in candidates:
        if cand.is_file() and cand.stat().st_size > 100_000:
            sz = cand.stat().st_size
            if sz > MAX_DOOM_WAD_BYTES:
                oversized.append((cand, sz))
                continue
            raw = cand.read_bytes()
            if raw[:4] not in (b'IWAD', b'PWAD'):
                sys.exit(f'[ERROR] {cand.name} is not a valid DOOM IWAD/PWAD file (bad header {raw[:4]!r}).')
            if not gz_path.exists() or cand.stat().st_mtime > gz_path.stat().st_mtime:
                print(f'[WAD] Compressing {cand.name} ({len(raw)} bytes) -> runtime/doom1.wad.gz ...')
                gz_path.write_bytes(gzip.compress(raw, compresslevel=9))
            return gz_path, len(raw)
    if oversized:
        bad_cand, bad_sz = oversized[0]
        if gz_path.is_file():
            try:
                cached_sz = struct.unpack('<I', gz_path.read_bytes()[-4:])[0]
                if cached_sz > MAX_DOOM_WAD_BYTES:
                    gz_path.unlink()
            except Exception:
                pass
        sys.exit(
            f'[ERROR] {bad_cand.name} is {bad_sz / (1024 * 1024):.1f} MB, which exceeds the 8.5 MB camera limit!\n'
            f'        The camera\'s /tmp/jiritsu partition is only 24 MiB total.\n'
            f'        Remove {bad_cand.name} and use the 1993 Shareware DOOM1.WAD (~4.2 MB, Episode 1 E1M1) instead,\n'
            f'        or run "./install_clean_camera.sh og_menu" to load Open Gate 3:2 + Cinema Unlocks without DOOM.'
        )
    if gz_path.is_file() and gz_path.stat().st_size > 50_000:
        raw_sz = struct.unpack('<I', gz_path.read_bytes()[-4:])[0]
        if raw_sz > MAX_DOOM_WAD_BYTES:
            gz_path.unlink()
            sys.exit(
                f'[ERROR] Cached runtime/doom1.wad.gz unpacked size ({raw_sz / (1024 * 1024):.1f} MB) exceeds 8.5 MB.\n'
                f'        Removed oversized runtime/doom1.wad.gz; place Shareware DOOM1.WAD (~4.2 MB) and re-run.'
            )
        return gz_path, raw_sz
    return None, 0


if ARG == 'doom':
    _wad_gz, _wad_sz = ensure_doom_wad_gz()
    if _wad_gz is None:
        print(
            '[NOTE] No DOOM1.WAD / freedoom1.wad found in repository root or runtime/.\n'
            '       Falling back to "og_menu" (Open Gate 3:2 + Native Menu Toggle + Cinema Unlocks).\n'
            '       To enable 1993 DOOM (E1M1), drop DOOM1.WAD or freedoom1.wad into this folder and re-run!'
        )
        ARG = 'og_menu'

Z256 = ' '.join(['00'] * 256)
P_E011 = ' '.join(['11' if i == 0x8a else ('e0' if i == 0x8b else ('01' if i == 0x93 else '00')) for i in range(256)])
P_5020 = ' '.join(['20' if i == 0x8a else ('50' if i == 0x8b else ('01' if i == 0x93 else '00')) for i in range(256)])
RESET_BK_SH = f"#!/bin/sh\n/tmp/jiritsu/bk.elf wc 00030072 {Z256} >/dev/null 2>&1\n"

CAMERA_RECORD_CMD = (
    "L=/tmp/jiritsu/auto-cycle.log; F=/tmp/jiritsu/failsafe.pid; "
    "K='/tmp/jiritsu/inject-key 0x807a0020 0x92840747'; "
    "rm -f $L $F; "
    "(sleep 35; echo 'FAILSAFE REBOOT' >> $L; /bin/sh /tmp/jiritsu/reset_bk.sh; /bin/busybox sync; /usr/bin/ud_send_lsi.elf 0; sleep 1; /bin/busybox reboot -f) </dev/null >/dev/null 2>&1 & "
    "echo $! > $F; "
    "("
    "echo '1: sleep 3 in Senser Movie Live View' > $L; "
    "sleep 3; "
    "echo '2: inject MOVIE REC (0x01f0) START tap' >> $L; "
    "$K 0x01f0 0 1 0 1 >> $L 2>&1; $K 0x01f0 0 0 0 1 >> $L 2>&1; "
    "sleep 5; "
    "echo '3: inject MOVIE REC (0x01f0) STOP tap' >> $L; "
    "$K 0x01f0 0 1 0 1 >> $L 2>&1; $K 0x01f0 0 0 0 1 >> $L 2>&1; "
    "sleep 4; "
    "/bin/sh /tmp/jiritsu/reset_bk.sh; "
    "/bin/busybox sync; "
    "echo '4: recording + sync complete, rebooting back to USB MSC' >> $L; "
    "/usr/bin/ud_send_lsi.elf 0 >> $L 2>&1; sleep 1; /bin/busybox sync; /bin/busybox reboot -f"
    ") </dev/null >/dev/null 2>&1 &"
)

ran_ok = False


def load_one_so(camera, so_path: Path, wait_s: float = 2.5):
    payload = so_path.read_bytes()
    print(f'[STEP] Loading {so_path.name} ({len(payload)} bytes) via LIBJIT...')
    res = write_file(camera, LIBJIT, payload)
    if res == b'\x0f\x00\x00\x10':
        freed = emergency_free_jiritsu_space(camera)
        print(f'[RECOVERY] /tmp/jiritsu full while writing {so_path.name}; freed {freed} bytes and retrying...')
        res = write_file(camera, LIBJIT, payload)
    if res != b'\x00\x00\x00\x00':
        raise RuntimeError(f'write LIBJIT ({so_path.name}) failed: {format_jiritsu_status(res)}')
    time.sleep(wait_s)
    print(f'[STEP] Finished {so_path.name} (waited {wait_s}s)')


def ensure_base_loaded(camera):
    ram_chk = run_script(
        camera,
        'P=$(pidof im.elf); [ -n "$P" ] && grep -q menu_repair /proc/$P/maps 2>/dev/null && cat /tmp_wbshd/menu_repair_ram.ok 2>/dev/null || true',
        wait=0.8,
    ).strip()
    if ram_chk == '1' and ARG not in ('base', 'dci4k', 'dci3_rec', 'modee011_rec', 'mode5020_rec', 'sethd', 'fhd6', 'fhd6_rec'):
        print('Base modules already armed in RAM (/proc/*/maps + /tmp_wbshd/menu_repair_ram.ok), skipping reload')
        return
    if ARG in ('dci4k', 'dci3_rec', 'modee011_rec', 'mode5020_rec'):
        write_file(camera, '/tmp/jiritsu/set-dci4k.flag', b'1\n')
    elif ARG in ('sethd', 'fhd6', 'fhd6_rec'):
        write_file(camera, '/tmp/jiritsu/set-hd.flag', b'1\n')
    write_file(camera, '/tmp/jiritsu/menu-stage.txt', b'PENDING\n')
    write_file(camera, '/tmp/jiritsu/menu-repair.txt', b'PENDING\n')
    write_file(camera, '/tmp/jiritsu/high-res-display.txt', b'PENDING\n')
    for name in ('menu_repair.so', 'high_res_display_v10.so', 'big6_key_hook.so'):
        so_path = ROOT / 'runtime' / name
        if not so_path.exists():
            continue
        load_one_so(camera, so_path, 2.5)
        print(f'Loaded {name} ({so_path.stat().st_size} bytes)')
    for tag_file in ('menu-stage.txt', 'menu-repair.txt', 'high-res-display.txt'):
        val = (read_file(camera, f'/tmp/jiritsu/{tag_file}') or b'').decode('ascii', 'replace').strip()
        print(f'{tag_file}: {val}')
    run_script(camera, 'echo 1 > /tmp_wbshd/menu_repair_ram.ok', wait=0.5)


def upload_chunked_gz(camera, gz_path: Path, remote_target: str, expected_size: int = 0):
    import struct
    if expected_size <= 0 and gz_path.suffix == '.gz':
        raw_gz = gz_path.read_bytes()
        if len(raw_gz) >= 18:
            expected_size = struct.unpack('<I', raw_gz[-4:])[0]
    if expected_size > 0:
        chk = run_script(camera, f"/bin/busybox wc -c < {remote_target} 2>/dev/null || echo 0", wait=1.2).strip().splitlines()
        cur_sz = int(chk[-1].strip()) if chk and chk[-1].strip().isdigit() else 0
        if cur_sz == expected_size:
            print(f'{remote_target} already present ({expected_size} bytes), skipping upload')
            return
    data = gz_path.read_bytes()
    # Remove any old target or leftover chunks first, then verify /tmp/jiritsu has enough free space
    df_raw = run_script(
        camera,
        f"rm -f {remote_target} /tmp/jiritsu/gzpart_*; df -Pk /tmp/jiritsu",
        wait=1.2,
    ).strip()
    df_lines = [ln.strip() for ln in df_raw.splitlines() if ln.strip()]
    df_txt = df_lines[-1] if df_lines else ''
    df_parts = df_txt.split()
    if len(df_parts) >= 4 and df_parts[3].isdigit():
        avail_bytes = int(df_parts[3]) * 1024
        # Stream-deleting gzpart_* during gunzip means peak usage is max(compressed + unpacked_in_flight) <= data + expected_size
        need_bytes = max(len(data), expected_size) + min(len(data), 512 * 1024) + 1_048_576
        if avail_bytes < need_bytes:
            raise RuntimeError(
                f'Not enough free space in /tmp/jiritsu for {remote_target}: '
                f'available {avail_bytes // 1024} KB, need ~{need_bytes // 1024} KB (df: {df_txt})'
            )
    chunk_sz = 24576  # < 32KB SenserChunkSize so USB-C Smart Hubs never stall on multi-frame ZLP transfers
    chunks = [data[i:i + chunk_sz] for i in range(0, len(data), chunk_sz)]
    print(f'Uploading {gz_path.name} ({len(data)} bytes in {len(chunks)} chunks of 24KB)...')
    for idx, ch in enumerate(chunks):
        res = write_file(camera, f'/tmp/jiritsu/gzpart_{idx:03d}', ch)
        if res != b'\x00\x00\x00\x00':
            run_script(camera, 'rm -f /tmp/jiritsu/gzpart_*', wait=1.0)
            raise RuntimeError(f'chunk {idx} write failed: {format_jiritsu_status(res)}')
    unpack_wait = max(3.5, min(15.0, 2.0 + len(chunks) * 0.04))
    out = run_script(
        camera,
        f'rm -f {remote_target}; '
        f'(for f in /tmp/jiritsu/gzpart_*; do [ -f "$f" ] || continue; cat "$f"; rm -f "$f"; done) '
        f'| /bin/busybox gunzip -c > {remote_target} 2>/dev/null; '
        f'rm -f /tmp/jiritsu/gzpart_*; chmod 755 {remote_target} 2>/dev/null; '
        f'/bin/busybox wc -c < {remote_target} 2>/dev/null || echo 0',
        wait=unpack_wait,
    ).strip()
    lines = [ln.strip() for ln in out.splitlines() if ln.strip()]
    got_sz = int(lines[-1]) if lines and lines[-1].isdigit() else -1
    if (expected_size > 0 and got_sz != expected_size) or got_sz <= 0:
        run_script(camera, f'rm -f {remote_target} /tmp/jiritsu/gzpart_*', wait=1.0)
        raise RuntimeError(
            f'Unpack verification failed for {remote_target}: got {got_sz} bytes, expected {expected_size} bytes (out={out!r})'
        )
    print(f'Unpacked -> {remote_target} ({got_sz} bytes, verified OK)')


def upload_bytes_24k_gz(camera, raw_bytes: bytes, remote_target: str):
    import gzip
    gz_d = gzip.compress(raw_bytes, compresslevel=6)
    chunk_sz = 24576
    chunks = [gz_d[i:i + chunk_sz] for i in range(0, len(gz_d), chunk_sz)]
    for idx, ch in enumerate(chunks):
        res = write_file(camera, f'/tmp/jiritsu/dpart_{idx:03d}', ch)
        if res != b'\x00\x00\x00\x00':
            run_script(camera, 'rm -f /tmp/jiritsu/dpart_*', wait=0.8)
            raise RuntimeError(f'daemon chunk {idx} write failed: {format_jiritsu_status(res)}')
    unpack_wait = max(1.5, min(6.0, 1.2 + len(chunks) * 0.04))
    out = run_script(
        camera,
        f'rm -f {remote_target}; '
        f'(for f in /tmp/jiritsu/dpart_*; do [ -f "$f" ] || continue; cat "$f"; rm -f "$f"; done) '
        f'| /bin/busybox gunzip -c > {remote_target}; '
        f'rm -f /tmp/jiritsu/dpart_*; chmod 755 {remote_target}; '
        f'/bin/busybox wc -c < {remote_target} 2>/dev/null || echo 0',
        wait=unpack_wait,
    ).strip()
    lines = [ln.strip() for ln in out.splitlines() if ln.strip()]
    got_sz = int(lines[-1]) if lines and lines[-1].isdigit() else -1
    if got_sz != len(raw_bytes):
        run_script(camera, f'rm -f {remote_target} /tmp/jiritsu/dpart_*', wait=0.8)
        raise RuntimeError(f'daemon unpack mismatch for {remote_target}: got {got_sz}B, expected {len(raw_bytes)}B')
    return b'\x00\x00\x00\x00'


def runner(camera):
    global ran_ok
    complete(camera)
    write_file(camera, '/tmp/jiritsu/a7c2-exec.out', b'ok\n')
    # Purge stale upload chunks or oversized retail WAD remnants so /tmp/jiritsu never runs out of space (Issue #3)
    cleanup_info = run_script(
        camera,
        'rm -f /tmp/jiritsu/gzpart_* /tmp/jiritsu/dpart_* /tmp/jiritsu/p2part_* /tmp/jiritsu/st2_* '
        '/tmp/jiritsu/stage_* /tmp/jiritsu/yc-frame.bin /tmp/jiritsu/raw-sample.bin 2>/dev/null; '
        'if [ -f /tmp/jiritsu/doom1.wad ] && [ "$(/bin/busybox wc -c < /tmp/jiritsu/doom1.wad 2>/dev/null || echo 0)" -gt 8500000 ]; then '
        'echo PURGED_OVERSIZED_WAD; rm -f /tmp/jiritsu/doom1.wad; fi; '
        'df -Pk /tmp/jiritsu',
        wait=1.2,
    ).strip()
    print(f'=== JIRITSU STORAGE CHECK ===\n{cleanup_info}')
    pp_log = (read_file(camera, '/tmp/jiritsu/persistent-preload.log') or b'').decode('utf-8', 'replace').strip()
    cb_once = (read_file(camera, '/tmp/jiritsu/cb_once') or b'').decode('utf-8', 'replace').strip()
    bt_log = (read_file(camera, '/proc/snsc_boot_time') or b'').decode('utf-8', 'replace').strip()
    print(f'=== BOOT DIAG: pp_log={pp_log!r} cb_once={cb_once!r} ===\n{bt_log[:600]}\n=== END BOOT DIAG ===')
    write_file(camera, '/tmp/jiritsu/reset_bk.sh', RESET_BK_SH.encode('ascii'))

    def install_persistent_mode():
        from check_coldboot import COLDBOOT_DIAG_SCRIPT, save_coldboot_report
        for dst_name, src_name in (
            ('libcinema_preload.so', 'persistent_preload_v2.so'),
            ('a7s3_wake_inject', 'a7s3_wake_inject'),
            ('libcinema_worker.so', 'libcinema_worker.so'),
            ('libcinema.so', 'persistent_preload.so'),
            ('libjit_warm.so', 'libjit_warm.so'),
            ('menu_repair.so', 'menu_repair.so'),
            ('high_res_display.so', 'high_res_display_v10.so'),
            ('big6_key_hook.so', 'big6_key_hook.so'),
            ('og_menu_daemon.so', 'og_menu_daemon_v15.so'),
        ):
            p_bytes = (ROOT / 'runtime' / src_name).read_bytes()
            if len(p_bytes) > 24576:
                upload_bytes_24k_gz(camera, p_bytes, '/tmp/jiritsu/stage_' + dst_name)
            else:
                write_file(camera, '/tmp/jiritsu/stage_' + dst_name, p_bytes)
            print(f'Staged /tmp/jiritsu/stage_{dst_name} ({len(p_bytes)} bytes)')
        preload_cmd = (
            'rm -f /setting/mode/persist_dryrun; '
            'printf "0\\n" > /setting/mode/boot_tries; '
            'PID=$(pidof im.elf); '
            'if [ -n "$PID" ] && grep -q og_menu_daemon /proc/$PID/maps 2>/dev/null; then : > /tmp_wbshd/.a7s3_armed; fi; '
            'printf "/setting/mode/libcinema_preload.so\\n" > /etc/ld.so.preload && chmod 644 /etc/ld.so.preload /setting/mode/boot_tries; '
            if ENABLE_PERSISTENT
            else 'rm -f /etc/ld.so.preload; '
        )
        df_out = run_script(
            camera,
            'mkdir -p /setting/mode; '
            'rm -f /etc/ld.so.preload 2>/dev/null; '
            'rm -f /tmp/adj.elf /tmp/cinema-preload.active /tmp/inj.txt /tmp/ipc.txt /tmp/ipc0f.txt /tmp/jdata.bin /tmp/jiritsumode /tmp/jit_inject.so /tmp/jpath.bin /tmp/libcinema.so /tmp/menu_repair_ram.ok /tmp/out.txt /tmp/persistent-preload.log /tmp/start_out.txt /tmp/uipc_stat_kernel.txt 2>/dev/null; '
            'rmdir /tmp/a6_mnt /tmp/lib /tmp/log 2>/dev/null; '
            'chmod 777 /setting/mode 2>/dev/null; '
            'chmod 666 /setting/mode/* 2>/dev/null; '
            'rm -f /setting/mode/c3_high_res_hook.so /setting/mode/jit_inject.so /tmp/jiritsu/setting/mode/* 2>/dev/null; '
            'rmdir /tmp/jiritsu/setting/mode /tmp/jiritsu/setting /tmp/jiritsu/etc 2>/dev/null; '
            'for f in libcinema_preload.so a7s3_wake_inject libcinema_worker.so libcinema.so libjit_warm.so menu_repair.so high_res_display.so big6_key_hook.so og_menu_daemon.so; do '
            'rm -f /setting/mode/$f; '
            'cp /tmp/jiritsu/stage_$f /setting/mode/$f; '
            'chmod 755 /setting/mode/$f; '
            'rm -f /tmp/jiritsu/stage_$f; '
            'done; '
            'cp /setting/mode/libcinema.so /setting/libcinema.so 2>/dev/null; '
            + preload_cmd +
            ': > /setting/mode/preload; '
            'printf "3\\n" > /setting/mode/dmode; '
            'chmod 644 /setting/mode/preload /setting/mode/dmode; '
            '/bin/busybox sync; '
            'ls -la /setting/mode/ /tmp/jiritsu/doom_a7s3_v17.so /tmp/jiritsu/doom1.wad 2>&1; '
            'cat /setting/mode/dmode /setting/mode/preload /etc/ld.so.preload 2>&1',
            wait=2.5,
        ).strip()
        print(f'=== PERSISTENT PRELOAD & STORAGE ===\n{df_out}')
        cb_diag = run_script(camera, COLDBOOT_DIAG_SCRIPT, wait=2.5)
        save_coldboot_report(cb_diag)

    if ARG in ('doom', 'doom_log', 'doom_show', 'doom_hide', 'doom_mode0', 'doom_mode1', 'doom_mode2', 'doom_mode3'):
        if ARG in ('doom_show', 'doom_hide'):
            cmd_ch = 'v' if ARG == 'doom_show' else 'h'
            write_file(camera, '/tmp/jiritsu/doom_v14_mode', f'{cmd_ch}\n'.encode('ascii'))
            time.sleep(1.2)
            out = (read_file(camera, '/tmp/jiritsu/doom.log') or b'').decode('utf-8', 'replace')
            print(f'=== Sent {ARG} ({cmd_ch}) ===\n{out}')
            ran_ok = True
            return
        if ARG.startswith('doom_mode'):
            m = ARG[-1]
            write_file(camera, '/tmp/jiritsu/doom_v14_mode', f'{m}\n'.encode('ascii'))
            time.sleep(1.5)
            out = (read_file(camera, '/tmp/jiritsu/doom.log') or b'').decode('utf-8', 'replace')
            print(f'=== Switched doom_v14_mode={m} ===\n{out}')
            ran_ok = True
            return
        if ARG == 'doom_log':
            out = (read_file(camera, '/tmp/jiritsu/doom.log') or b'').decode('utf-8', 'replace')
            ldr = (read_file(camera, '/tmp/jiritsu/doom-loader.txt') or b'').decode('utf-8', 'replace')
            dmn = (read_file(camera, '/tmp/jiritsu/og-menu-daemon.txt') or b'').decode('utf-8', 'replace')
            vdf = (read_file(camera, '/tmp/jiritsu/vdf-log.txt') or b'').decode('utf-8', 'replace')
            print(f'=== doom-loader.txt ===\n{ldr}\n=== og-menu-daemon.txt ===\n{dmn}\n=== vdf-log.txt ===\n{vdf}\n=== doom.log ===\n{out}')
            ran_ok = True
            return
        v17_loaded = run_script(
            camera,
            'grep -q doom_a7s3_v17.so /proc/*/maps 2>/dev/null && echo LOADED || echo NOT_LOADED',
            wait=1.0,
        ).strip()
        print(f'doom_a7s3_v17.so status in /proc/*/maps: {v17_loaded}')
        prev_log = (read_file(camera, '/tmp/jiritsu/doom.log') or b'').decode('utf-8', 'replace')
        print(f'=== PREVIOUS doom.log BEFORE v17 ===\n{prev_log}')
        if 'NOT_LOADED' in v17_loaded:
            write_file(camera, '/tmp/jiritsu/doom_mode', b'0\n')
            write_file(camera, '/tmp/jiritsu/doom_v2_mode', b'q\n')
            write_file(camera, '/tmp/jiritsu/doom_v3_mode', b'q\n')
            write_file(camera, '/tmp/jiritsu/doom_v4_mode', b'q\n')
            write_file(camera, '/tmp/jiritsu/doom_v5_mode', b'q\n')
            write_file(camera, '/tmp/jiritsu/doom_v6_mode', b'q\n')
            write_file(camera, '/tmp/jiritsu/doom_v7_mode', b'q\n')
            write_file(camera, '/tmp/jiritsu/doom_v8_mode', b'q\n')
            write_file(camera, '/tmp/jiritsu/doom_v10_mode', b'q\n')
            write_file(camera, '/tmp/jiritsu/doom_v11_mode', b'q\n')
            write_file(camera, '/tmp/jiritsu/doom_v12_mode', b'q\n')
            write_file(camera, '/tmp/jiritsu/doom_v13_mode', b'q\n')
            write_file(camera, '/tmp/jiritsu/doom_v14_mode', b'q\n')
            write_file(camera, '/tmp/jiritsu/doom_v15_mode', b'q\n')
            write_file(camera, '/tmp/jiritsu/doom_v16_mode', b'q\n')
            time.sleep(0.8)
            run_script(camera, 'rm -f /tmp/jiritsu/doom_a7s3_v*.so /tmp/jiritsu/doom_v3_mode /tmp/jiritsu/doom_v4_mode /tmp/jiritsu/doom_v5_mode /tmp/jiritsu/doom_v6_mode /tmp/jiritsu/doom_v7_mode /tmp/jiritsu/doom_v11_mode /tmp/jiritsu/doom_v12_mode /tmp/jiritsu/doom_v13_mode /tmp/jiritsu/doom_v14_mode /tmp/jiritsu/doom_v15_mode /tmp/jiritsu/doom_v16_mode /tmp/jiritsu/doom_v17_mode /tmp/menu_repair_ram.ok /tmp_wbshd/menu_repair_ram.ok', wait=0.5)
        else:
            run_script(camera, 'rm -f /tmp/menu_repair_ram.ok /tmp_wbshd/menu_repair_ram.ok', wait=0.5)
        ensure_base_loaded(camera)
        og_loaded = run_script(
            camera,
            'grep -q og_menu_daemon_v15.so /proc/*/maps 2>/dev/null && echo LOADED || echo NOT_LOADED',
            wait=1.0,
        ).strip()
        daemon_path = ROOT / 'runtime' / 'og_menu_daemon_v15.so'
        loader_path = ROOT / 'runtime' / 'og_menu_loader.so'
        if 'NOT_LOADED' in og_loaded and daemon_path.exists() and loader_path.exists():
            upload_bytes_24k_gz(camera, daemon_path.read_bytes(), '/tmp/jiritsu/og_menu_daemon_v15.so')
            write_file(camera, '/tmp/jiritsu/og-menu-loader.txt', b'PENDING\n')
            write_file(camera, '/tmp/jiritsu/og-menu-daemon.txt', b'PENDING\n')
            load_one_so(camera, loader_path, 3.5)
            dmn_out = (read_file(camera, '/tmp/jiritsu/og-menu-daemon.txt') or b'').decode('ascii', 'replace').strip()
            print(f'=== OG MENU DAEMON ===\n{dmn_out}')
        else:
            print('og_menu_daemon_v15.so already running in RAM, skipping reload')

        if 'LOADED' in v17_loaded and 'NOT_LOADED' not in v17_loaded:
            install_persistent_mode()
            cur = (read_file(camera, '/tmp/jiritsu/doom.log') or b'').decode('utf-8', 'replace')
            print(f'=== doom_a7s3_v17.so already running in RAM; menu_repair + persistent_preload installed! ===\n{cur}')
            ran_ok = True
            return
        wad_gz, wad_expected_sz = ensure_doom_wad_gz()
        if wad_gz is None:
            raise RuntimeError('Missing DOOM1.WAD / runtime/doom1.wad.gz')
        upload_chunked_gz(camera, wad_gz, '/tmp/jiritsu/doom1.wad', expected_size=wad_expected_sz)
        upload_chunked_gz(camera, ROOT / 'runtime' / 'doom_a7s3.so.gz', '/tmp/jiritsu/doom_a7s3_v17.so')
        install_persistent_mode()
        write_file(camera, '/tmp/jiritsu/doom-loader.txt', b'PENDING\n')
        write_file(camera, '/tmp/jiritsu/doom.log', b'')
        load_one_so(camera, ROOT / 'runtime' / 'doom_loader.so', 0.4)
        ldr_out = (read_file(camera, '/tmp/jiritsu/doom-loader.txt') or b'').decode('utf-8', 'replace').strip()
        print(f'=== doom-loader.txt ===\n{ldr_out}')
        print('=== Streaming /tmp/jiritsu/doom.log (every 0.25s) ===')
        printed_len = 0
        for _ in range(90):
            cur = (read_file(camera, '/tmp/jiritsu/doom.log') or b'').decode('utf-8', 'replace')
            if len(cur) > printed_len:
                sys.stdout.write(cur[printed_len:])
                sys.stdout.flush()
                printed_len = len(cur)
            if '[Standby] DOOM v17 ready!' in cur:
                print('\n>>> [OK] DOOM v17 is ready & hidden in MENU -> Setup -> Display Option -> 1993 DOOM (E1M1)! <<<')
                break
            time.sleep(0.25)
        ran_ok = True
        return
    if ARG == 'reset_bk':
        out = run_script(
            camera,
            "M=/tmp/jiritsu/bk.elf; echo '=== AUTO-CYCLE LOG ==='; cat /tmp/jiritsu/auto-cycle.log 2>&1; "
            "echo '=== 00030072 BEFORE ==='; $M rc 00030072 2>&1; "
            "echo '=== RESETTING 00030072 ==='; /bin/sh /tmp/jiritsu/reset_bk.sh 2>&1; $M s 2>&1; "
            "echo '=== 00030072 AFTER ==='; $M rc 00030072 2>&1; "
            "echo '=== 00bc0016 BASELINE ==='; $M rc 00bc0016 2>&1",
            wait=3.0,
        )
        print(out)
        ran_ok = True
        return
    if ARG in ('og', 'tkhd2560', 'og_menu'):
        prev_dmn = (read_file(camera, '/tmp/jiritsu/og-menu-daemon.txt') or b'').decode('ascii', 'replace').strip()
        prev_vdf = (read_file(camera, '/tmp/jiritsu/vdf-log.txt') or b'').decode('ascii', 'replace').strip()
        print(f'=== PREV OG MENU DAEMON LOG ===\n{prev_dmn}')
        print(f'=== PREV VDF LOG ===\n{prev_vdf}')
        run_script(camera, 'rm -f /tmp/menu_repair_ram.ok /tmp_wbshd/menu_repair_ram.ok', wait=0.5)
        ensure_base_loaded(camera)
        og_loaded = run_script(
            camera,
            'P=$(pidof im.elf); [ -n "$P" ] && grep -q og_menu_daemon /proc/$P/maps 2>/dev/null && echo LOADED || echo NOT_LOADED',
            wait=1.0,
        ).strip()
        daemon_path = ROOT / 'runtime' / 'og_menu_daemon_v15.so'
        loader_path = ROOT / 'runtime' / 'og_menu_loader.so'
        if 'NOT_LOADED' in og_loaded or FORCE_RELOAD:
            target_remote = (
                f'/tmp/jiritsu/og_menu_daemon_hot_{int(time.time()) % 100000}.so'
                if FORCE_RELOAD
                else '/tmp/jiritsu/og_menu_daemon_v15.so'
            )
            run_script(camera, 'rm -f /tmp/jiritsu/og_menu_daemon_hot_*.so /tmp/jiritsu/og_menu_daemon_v2.so /tmp/jiritsu/og_menu_daemon_v3.so /tmp/jiritsu/og_menu_daemon_v4.so /tmp/jiritsu/og_menu_daemon_v5.so /tmp/jiritsu/og_menu_daemon_v6.so /tmp/jiritsu/og_menu_daemon_v7.so /tmp/jiritsu/og_menu_daemon_v8.so /tmp/jiritsu/og_menu_daemon_v9.so /tmp/jiritsu/og_menu_daemon_v10.so /tmp/jiritsu/og_menu_daemon_v11.so /tmp/jiritsu/og_menu_daemon_v12.so /tmp/jiritsu/og_menu_daemon_v13.so /tmp/jiritsu/og_menu_daemon_v14.so', wait=0.8)
            res_d = upload_bytes_24k_gz(camera, daemon_path.read_bytes(), target_remote)
            write_file(camera, '/tmp/jiritsu/og_daemon_path', (target_remote + '\n').encode('ascii'))
            print(f'Uploaded {daemon_path.name} -> {target_remote} ({daemon_path.stat().st_size} bytes) -> {res_d.hex()}')
            write_file(camera, '/tmp/jiritsu/og-menu-loader.txt', b'PENDING\n')
            write_file(camera, '/tmp/jiritsu/og-menu-daemon.txt', b'PENDING\n')
            load_one_so(camera, loader_path, 4.5)
            ldr_out = (read_file(camera, '/tmp/jiritsu/og-menu-loader.txt') or b'').decode('ascii', 'replace').strip()
            dmn_out = (read_file(camera, '/tmp/jiritsu/og-menu-daemon.txt') or b'').decode('ascii', 'replace').strip()
            vdf_out = (read_file(camera, '/tmp/jiritsu/vdf-log.txt') or b'').decode('ascii', 'replace').strip()
            print(f'og-menu-loader.txt: {ldr_out}')
            print(f'=== OG MENU DAEMON ===\n{dmn_out}')
            print(f'=== VDF LOG ===\n{vdf_out}')
        else:
            print('og_menu_daemon_v15.so already running in RAM, skipping reload')
        if ENABLE_PERSISTENT:
            install_persistent_mode()
        ran_ok = True
        return
    if ARG in ('cp_status', 'cp_apply', 'cp_restore'):
        cmd_mode = ARG.split('_')[1]
        write_file(camera, '/tmp/jiritsu/cp_patch_cmd', f'{cmd_mode}\n'.encode('ascii'))
        write_file(camera, '/tmp/jiritsu/cp-opengate-patch.txt', b'PENDING\n')
        so_path = ROOT / 'runtime' / 'cp_opengate_patch.so'
        load_one_so(camera, so_path, 3.0)
        out = (read_file(camera, '/tmp/jiritsu/cp-opengate-patch.txt') or b'').decode('ascii', 'replace').strip()
        print(f'=== {ARG.upper()} ===\n{out}')
        ran_ok = True
        return
    if ARG in ('res2560_status', 'res2560_apply', 'res2560_restore', 'og2560', 'og2560_rec'):
        if ARG in ('og2560', 'og2560_rec'):
            ensure_base_loaded(camera)
            write_file(camera, '/tmp/jiritsu/cp_patch_cmd', b'apply\n')
            write_file(camera, '/tmp/jiritsu/cp-opengate-patch.txt', b'PENDING\n')
            load_one_so(camera, ROOT / 'runtime' / 'cp_opengate_patch.so', 3.0)
            cp_out = (read_file(camera, '/tmp/jiritsu/cp-opengate-patch.txt') or b'').decode('ascii', 'replace').strip()
            print(f'=== CP OG 3:2 ===\n{cp_out}')
            cmd_mode = 'apply'
        else:
            cmd_mode = ARG.split('_')[1]
        write_file(camera, '/tmp/jiritsu/res2560_cmd', f'{cmd_mode}\n'.encode('ascii'))
        write_file(camera, '/tmp/jiritsu/og-3840x2560-patch.txt', b'PENDING\n')
        so_path = ROOT / 'runtime' / 'og_3840x2560_patch.so'
        load_one_so(camera, so_path, 3.0)
        out = (read_file(camera, '/tmp/jiritsu/og-3840x2560-patch.txt') or b'').decode('ascii', 'replace').strip()
        print(f'=== {ARG.upper()} ===\n{out}')
        if ARG == 'og2560_rec':
            print('Waiting 2.5s after 3840x2560 patch, then recording 5s clip...')
            time.sleep(2.5)
            run_script(camera, CAMERA_RECORD_CMD, wait=1.5)
            ran_ok = True
            print('Armed 5s recording + sync + reboot in Senser Movie Live View; waiting 22s...')
            time.sleep(22.0)
            return
        ran_ok = True
        return
    if ARG == 'record':
        print('Entered Senser (Movie Live View); waiting 2s for mode transition...')
        time.sleep(2.0)
        run_script(camera, CAMERA_RECORD_CMD, wait=1.5)
        ran_ok = True
        print('Armed 5s recording + sync + reboot in Senser Movie Live View; waiting 22s...')
        time.sleep(22.0)
        return

    prof_arg = 'fhd6' if ARG == 'fhd6_rec' else ('dci3' if ARG in ('dci3_rec', 'modee011_rec', 'mode5020_rec') else ARG)
    if ARG in ('modee011_rec', 'mode5020_rec'):
        patch_str = P_5020 if ARG == 'mode5020_rec' else P_E011
        out_bk = run_script(
            camera,
            f"M=/tmp/jiritsu/bk.elf; $M wc 00030072 {patch_str} 2>&1; $M rc 00030072 2>&1",
            wait=2.5,
        )
        print(f'Set 00030072 ({ARG}):', out_bk)
    ensure_base_loaded(camera)
    if prof_arg not in ('base', 'dci4k', 'sethd'):
        so_path = ROOT / 'runtime' / f'opengate_profile_{prof_arg}.so'
        if not so_path.exists():
            sys.exit(f'Missing {so_path}')
        write_file(camera, '/tmp/jiritsu/opengate-profile-patch.txt', b'PENDING\n')
        load_one_so(camera, so_path, 2.5)
        out = (read_file(camera, '/tmp/jiritsu/opengate-profile-patch.txt') or b'').decode('ascii', 'replace').strip()
        print(f'Loaded {so_path.name} ({so_path.stat().st_size} bytes) -> {out}')
    if ARG in ('fhd6_rec', 'dci3_rec', 'modee011_rec', 'mode5020_rec'):
        print('Waiting 2.5s after format trigger, then recording 5s clip...')
        time.sleep(2.5)
        run_script(camera, CAMERA_RECORD_CMD, wait=1.5)
        ran_ok = True
        print('Armed 5s recording + sync + reboot in Senser Movie Live View; waiting 22s...')
        time.sleep(22.0)
        return
    ran_ok = True


if __name__ == '__main__':
    try:
        import usb.core, usb.util
        unmount_pmhome()
        max_attempts = 10
        for attempt in range(1, max_attempts + 1):
            print(f'=== Attempt {attempt}/{max_attempts} ===')
            for wait_tick in range(30):
                if usb.core.find(idVendor=0x054c) is not None:
                    break
                if wait_tick == 0:
                    print('Waiting for Sony USB device (0x054c) to appear...')
                time.sleep(1.0)
            try:
                unmount_pmhome()
                senserShellCommand(complete=runner)
            except Exception as e:
                if ran_ok:
                    print(f'Note: camera already rebooting during dev.stop ({e})')
                else:
                    print(f'Attempt {attempt} exception: {e}')
                    try:
                        for pid in (0x0336, 0x0d16):
                            d = usb.core.find(idVendor=0x054c, idProduct=pid)
                            if d:
                                if pid == 0x0336:
                                    try:
                                        d.ctrl_transfer(usb.util.CTRL_OUT | usb.util.CTRL_TYPE_VENDOR | usb.util.CTRL_RECIPIENT_OTHER, 1, 0xc800, 0x2855, b'')
                                    except Exception:
                                        pass
                                try:
                                    d.reset()
                                except Exception:
                                    pass
                                break
                    except Exception:
                        pass
                    print('Waiting 4.0s before next attempt...')
                    time.sleep(4.0)
                    unmount_pmhome()
                    if attempt == max_attempts:
                        raise
            if ran_ok:
                print('=== ALL DONE ===')
                break
            time.sleep(4.0)
    except Exception:
        traceback.print_exc()
        sys.exit(1)
