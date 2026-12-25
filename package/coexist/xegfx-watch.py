#!/usr/bin/python3
"""xegfx-watch: one line per second of the XeGfx accelerator state, for the iGPU freeze investigation.

Runs from org.codebh.xegfx-watch.plist at boot. It waits for the coexist daemon to pipe the Arc panel
(debug.xegfxaccel_heads_piped == 16), turns the xeflip zero-copy path on exactly once, and then samples every
second into /var/log/xegfx-watch/<bootsessionuuid>.log, fsyncing each line so the last state before a freeze or a
panic stays on disk. On a boot without the accelerator it gives up after five minutes.

Since the 2026-12-05 11:33 boot the watcher also records where the memory goes (vm_stat classes and the top RSS
processes), because that boot was down to 14 MB of free pages two minutes before it froze.

Nothing here is required for the display to work: without the watcher the daemon and the kexts behave exactly the
same, the zero-copy path just stays off (its sysctl default).
"""
import ctypes
import datetime
import os
import re
import signal
import subprocess
import sys
import time

LOGDIR = os.environ.get("XEGFX_WATCH_LOGDIR", "/var/log/xegfx-watch")
WAIT_SYSCTL = 300          # seconds to wait for the accelerator to show up on a boot
ENABLE_AFTER_PIPED = True  # turn debug.xegfxaccel_xeflip on once heads_piped == 16
ENABLE_DELAY = 3           # seconds after heads_piped == 16 before engaging zero-copy xeflip
PANEL_HEAD = 4
VMSTAT_EVERY = 5           # seconds between vm_stat class snapshots
RSS_EVERY = 30             # seconds between top-RSS snapshots
LOWMEM_PAGES = 150000      # ~600 MB: below this log RSS more often
LOWMEM_RSS_EVERY = 5       # ... but still not every second, the sysctl line is already 1 Hz
WS_TUNE_EVERY = 5          # seconds between WindowServer GuC HIGH PID & nc_reuse checks
NC_REUSE_TARGET = 256      # 1 MiB non-contiguous shmem backing reuse pool (256 MiB max; drains on lowmem)
NO_AUTO_TUNE = "/private/var/run/xegfx-no-auto-tune"

libc = ctypes.CDLL("libc.dylib", use_errno=True)
libc.sysctlbyname.restype = ctypes.c_int
libc.sysctlbyname.argtypes = [ctypes.c_char_p, ctypes.c_void_p, ctypes.POINTER(ctypes.c_size_t),
                              ctypes.c_void_p, ctypes.c_size_t]

# The counters that tell the two scan-out paths apart: iop_* is the copy into the boot framebuffer, xeflip_* the
# GGTT slot scan-out. vm_*/res_*/map_* show the plugin's surface churn (each entry is a GEM object plus, on the copy
# path, a kernel mapping of the surface). spin is XeGfx's own long-spin counter.
NAMES = [
    "debug.xegfx_stage", "debug.xegfx_progress", "debug.xegfx_running", "debug.xegfx_spin",
    "debug.xegfxaccel_xeflip", "debug.xegfxaccel_xeflip_flips", "debug.xegfxaccel_xeflip_maps",
    "debug.xegfxaccel_xeflip_homes", "debug.xegfxaccel_xeflip_idle_homes", "debug.xegfxaccel_xeflip_kept",
    "debug.xegfxaccel_xeflip_copied", "debug.xegfxaccel_xeflip_last_why", "debug.xegfxaccel_xeflip_map_us",
    "debug.xegfxaccel_xeflip_flip_us",
    "debug.xegfxaccel_iop", "debug.xegfxaccel_iop_ok", "debug.xegfxaccel_iop_ok_h4", "debug.xegfxaccel_iop_fail",
    "debug.xegfxaccel_iop_copy_us", "debug.xegfxaccel_iop_copy_us_max", "debug.xegfxaccel_iop_vbl_wait_us",
    "debug.xegfxaccel_iop_vbl_miss", "debug.xegfxaccel_iop_src_res",
    "debug.xegfxaccel_heads_piped", "debug.xegfxaccel_heads_registered",
    "debug.xegfxaccel_vm_alloc", "debug.xegfxaccel_vm_dealloc", "debug.xegfxaccel_vm_refused",
    "debug.xegfxaccel_res_new", "debug.xegfxaccel_res_free", "debug.xegfxaccel_map_commit",
    "debug.xegfxaccel_map_release", "debug.xegfxaccel_map_free",
    "debug.xegfxaccel_surface_gpu_on", "debug.xegfxaccel_surface_gpu_marks", "debug.xegfxaccel_surface_gpu_waits",
    "debug.xegfxaccel_surface_gpu_timeouts", "debug.xegfxaccel_surface_gpu_pend",
    "debug.xegfxaccel_iop_async", "debug.xegfxaccel_iop_async_flips", "debug.xegfxaccel_iop_async_refused",
    "debug.xegfxaccel_iop_late", "debug.xegfxaccel_scanout_copies",
    "vm.page_free_count", "kern.memorystatus_vm_pressure_level",
]

# vm_stat labels -> short names, only the classes that say where the pages went.
VMLABELS = [
    ("Pages free", "free"),
    ("Pages active", "active"),
    ("Pages inactive", "inactive"),
    ("Pages speculative", "spec"),
    ("Pages wired down", "wired"),
    ("Pages occupied by compressor", "comp"),
    ("File-backed pages", "file"),
    ("Anonymous pages", "anon"),
    ("Pages purgeable", "purge"),
]

stop = False


def _term(_sig, _frm):
    global stop
    stop = True


def run(cmd, timeout=10):
    try:
        p = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, timeout=timeout, text=True)
        return p.stdout or ""
    except Exception:
        return ""


def sysctl(name):
    size = ctypes.c_size_t(0)
    if libc.sysctlbyname(name.encode(), None, ctypes.byref(size), None, 0) != 0 or size.value == 0:
        return None
    buf = ctypes.create_string_buffer(size.value)
    if libc.sysctlbyname(name.encode(), buf, ctypes.byref(size), None, 0) != 0:
        return None
    raw = buf.raw[:size.value]
    if size.value == 8:
        return int.from_bytes(raw, "little", signed=True)
    if size.value == 4:
        return int.from_bytes(raw, "little", signed=True)
    return raw.rstrip(b"\x00").decode("utf-8", "replace")


def sysctl_set_int(name, value):
    data = ctypes.c_int(value)
    return libc.sysctlbyname(name.encode(), None, None, ctypes.byref(data), 4) == 0


def sysctl_set_str(name, value):
    buf = ctypes.create_string_buffer(value.encode())
    return libc.sysctlbyname(name.encode(), None, None, buf, len(value) + 1) == 0


def gtawake_gts():
    """The shim reports the level it actually applied as a registry property on the resident."""
    out = run(["/usr/sbin/ioreg", "-l", "-c", "XeGfxResident"])
    for line in out.splitlines():
        if "gtawake" in line:
            return line.strip().replace(" ", "\\s")[:160]
    log = str(sysctl("debug.xegfx_log") or "")
    hits = [ln.strip() for ln in log.splitlines() if "gtawake" in ln]
    return hits[-1].replace(" ", "\\s")[:160] if hits else ""


def arm_gtawake2(emit):
    """Set xegfx.gtawake=2 before the coexist daemon runs stage 4 (the shim only reads it there).

    Returns True once the value is in place (or when this boot does not load XeGfx at all), False while the
    kext is not loaded yet — the watcher starts before the daemon's kmutil load.
    """
    args = (sysctl("kern.bootargs") or "").split()
    if "-xegfxoff" in args or "xegfx=1" not in args:
        return True
    cur = sysctl("debug.xegfx_env")
    if cur is None:
        return False
    cur = str(cur)
    if "xegfx.gtawake=2" in cur:
        emit(["env_set", "gtawake=2", "state=already", "value=" + cur.replace(" ", "\\s")[:160]])
        return True
    sysctl_set_str("debug.xegfx_env", (cur + " xegfx.gtawake=2").strip())
    now = str(sysctl("debug.xegfx_env") or "")
    if "xegfx.gtawake=2" in now:
        emit(["env_set", "gtawake=2", "ok=1", "value=" + now.replace(" ", "\\s")[:160]])
        return True
    return False


def boot_id():
    v = sysctl("kern.bootsessionuuid")
    if v:
        return v
    v = sysctl("kern.boottime")
    return "boot-%s" % (str(v).replace(" ", "-").replace(":", "") if v else int(time.time()))


def vmstat_line():
    out = run(["/usr/bin/vm_stat"])
    got = {}
    for line in out.splitlines():
        m = re.match(r"^([A-Za-z][^:]*):\s+([\d,]+)\.?\s*$", line.strip())
        if not m:
            continue
        for label, short in VMLABELS:
            if m.group(1).startswith(label):
                got[short] = int(m.group(2).replace(",", ""))
                break
    return " ".join("%s=%d" % (k, got[k]) for _, k in VMLABELS if k in got) or "vm_stat=unavailable"


def top_rss(n=8):
    out = run(["/bin/ps", "-axo", "rss=,pid=,comm="])
    rows = []
    for line in out.splitlines():
        parts = line.split(None, 2)
        if len(parts) != 3:
            continue
        try:
            rows.append((int(parts[0]), int(parts[1]), parts[2]))
        except ValueError:
            continue
    rows.sort(reverse=True)
    return " ".join("%s:%dM/%d" % (os.path.basename(c.replace(" ", "_"))[:28], r // 1024, p) for r, p, c in rows[:n])


def ws_pid():
    out = run(["/usr/bin/pgrep", "-x", "WindowServer"], timeout=3).strip().splitlines()
    for line in out:
        try:
            pid = int(line.strip())
            if pid > 0:
                return pid
        except ValueError:
            continue
    return 0


def main():
    global stop
    signal.signal(signal.SIGTERM, _term)
    signal.signal(signal.SIGINT, _term)
    os.makedirs(LOGDIR, exist_ok=True)
    path = os.path.join(LOGDIR, boot_id() + ".log")

    def emit(fields):
        line = "t=%.3f " % time.time() + " ".join(fields) + "\n"
        with open(path, "a") as f:
            f.write(line)
            f.flush()
            os.fsync(f.fileno())

    bootargs_str = str(sysctl("kern.bootargs") or "")
    emit([
        "start uptime=%.0f" % time.monotonic(),
        "when=%s" % datetime.datetime.now().isoformat(timespec="seconds"),
        "uname=" + "\\s".join(os.uname()),
        "bootargs=" + bootargs_str.replace(" ", "\\s"),
    ])
    if "-xegfxoff" in bootargs_str.split():
        emit(["disabled", "reason=-xegfxoff"])
        return 0

    started = time.monotonic()
    env_armed = False
    # The coexist daemon does kmutil load right after it sees the framebuffer; stage 4 (where the shim reads
    # xegfx.gtawake) follows within seconds. Poll fast so the env write lands before that, then fall back to 1 Hz.
    arm_deadline = started + 120
    while not stop and time.monotonic() < arm_deadline:
        if arm_gtawake2(emit):
            env_armed = True
            break
        time.sleep(0.05)
    enabled = False
    decided = False
    piped_at = 0.0
    enable_at = 0.0
    flips_base = 0
    iop_base = 0
    wait_logged = 0
    last_mem = 0.0
    last_vmstat = 0.0
    last_rss = 0.0
    last_ws_tune = 0.0
    low_since = 0.0
    low_logged = 0.0
    while not stop:
        now = time.monotonic()
        if not env_armed:
            env_armed = arm_gtawake2(emit)
        piped = sysctl("debug.xegfxaccel_heads_piped")
        if piped is None:
            if now - started > WAIT_SYSCTL:
                emit(["giveup", "no_accel_after=%.0fs" % (now - started)])
                return 0
            if now - wait_logged >= 30:
                wait_logged = now
                emit(["wait", "accel=absent", "elapsed=%.0fs" % (now - started)])
            time.sleep(1)
            continue

        if piped == 16 and not piped_at:
            piped_at = now
            emit(["piped", "heads_piped=16"])
            g = gtawake_gts()
            if g:
                emit(["gtawake", g])

        if ENABLE_AFTER_PIPED and not enabled and piped == 16 and now - piped_at >= ENABLE_DELAY:  # heads_published/piped value once the daemon has armed the panel
            if sysctl("debug.xegfxaccel_xeflip") == 0:
                ok = sysctl_set_int("debug.xegfxaccel_xeflip", 1)
                ggtt = str(sysctl("debug.xegfxaccel_xeflip_ggtt"))
                placed = ggtt.split()[0] if ggtt and ggtt != "None" else "?"
                emit(["xeflip_on", "set=%d" % int(ok), "value=%s" % sysctl("debug.xegfxaccel_xeflip"),
                      "ggtt=" + ggtt.replace(" ", "\\s")[:180]])
                try:
                    enabled = int(placed) > 0
                except ValueError:
                    enabled = False
                enable_at = now
                flips_base = sysctl("debug.xegfxaccel_xeflip_flips") or 0
                iop_base = sysctl("debug.xegfxaccel_iop_ok") or 0

        # Fail safe: if the copy path keeps presenting frames but xeflip never flips, the zero-copy path is
        # broken on this panel; go back to the copy path instead of leaving a frozen or black display.
        if enabled and not decided and now - enable_at >= 20:
            fl = sysctl("debug.xegfxaccel_xeflip_flips") or 0
            iopk = sysctl("debug.xegfxaccel_iop_ok") or 0
            if fl == flips_base and iopk > iop_base:
                sysctl_set_int("debug.xegfxaccel_xeflip", 0)
                emit(["xeflip_off", "reason=no_flips_while_copying", "value=%s" % sysctl("debug.xegfxaccel_xeflip"),
                      "flips=%s" % fl, "iop=%s" % iopk, "why=%s" % sysctl("debug.xegfxaccel_xeflip_last_why")])
                decided = True
            elif fl > flips_base:
                emit(["xeflip_engaged", "flips=%s" % fl, "why=%s" % sysctl("debug.xegfxaccel_xeflip_last_why")])
                decided = True  # report once; never revert after it worked

        fields = []
        for n in NAMES:
            v = sysctl(n)
            if v is not None:
                short = n.replace("debug.xegfxaccel_", "").replace("debug.xegfx_", "xg_")
                fields.append("%s=%s" % (short, str(v).replace(" ", "\\s")))
        emit(fields)

        if now - last_mem >= 60:
            last_mem = now
            emit(["mem", "free_pages=%s" % sysctl("vm.page_free_count"),
                  "pressure=%s" % sysctl("kern.memorystatus_vm_pressure_level"),
                  "level=%s" % sysctl("kern.memorystatus_level")])

        free = sysctl("vm.page_free_count")
        pressure = sysctl("kern.memorystatus_vm_pressure_level")
        if free is not None and free < LOWMEM_PAGES:
            if not low_since:
                low_since = now
            if now - low_logged >= LOWMEM_RSS_EVERY:
                low_logged = now
                emit(["lowmem", "free_pages=%d" % free, "since=%.0fs" % (now - low_since), "rss=" + top_rss()])
        else:
            low_since = 0.0

        if not os.path.exists(NO_AUTO_TUNE):
            if pressure is not None and pressure >= 2:
                if (sysctl("debug.xegfx_nc_reuse") or 0) != 0:
                    ok = sysctl_set_int("debug.xegfx_nc_reuse", 0)
                    emit(["nc_reuse", "set=%d" % int(ok), "val=0", "reason=pressure", "pressure=%d" % pressure])
            elif last_ws_tune == 0.0 or now - last_ws_tune >= WS_TUNE_EVERY:
                if sysctl("debug.xegfx_nc_reuse") != NC_REUSE_TARGET:
                    ok = sysctl_set_int("debug.xegfx_nc_reuse", NC_REUSE_TARGET)
                    emit(["nc_reuse", "set=%d" % int(ok), "val=%d" % NC_REUSE_TARGET])
            if last_ws_tune == 0.0 or now - last_ws_tune >= WS_TUNE_EVERY:
                last_ws_tune = now
                wp = ws_pid()
                if wp > 0 and sysctl("debug.xegfx_ws_high_pid") != wp:
                    ok = sysctl_set_int("debug.xegfx_ws_high_pid", wp)
                    emit(["ws_high", "set=%d" % int(ok), "pid=%d" % wp])

        if now - last_vmstat >= VMSTAT_EVERY:
            last_vmstat = now
            emit(["vmstat", vmstat_line()])

        if now - last_rss >= RSS_EVERY:
            last_rss = now
            emit(["rss", top_rss()])
        time.sleep(1)
    return 0


if __name__ == "__main__":
    sys.exit(main())
