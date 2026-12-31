r"""One private, bounded native DRM trial from a separate, active login VT.

Record the existing graphical VT and verify the card, connector and panel first.
Use only a trusted, foreground Wayland probe without child processes. Keep the
arguments and the entire output directory private. Example for the probe:

  python3 tools/rolling/trial.py --umbriel "$build/bin/umbriel" --gpu "$card" \
    --model "$model" --output DP-1 --app-id rolling-feedback --results "$dir" \
    "$dir/feedback" 500

Use --vrr for the bypass control. Use --late-ms 1 or 2 for the timing experiment.
Supply only panel-verified --max, --max-fall or --min in cd/m². No override
persists in the login session. Super+Ctrl+Shift+Escape exits the test compositor.
After it exits, use Ctrl+Alt+Fn to return to the recorded VT. Verify the daily
session output and settings again. Interleave at least three runs per condition.
Use python3 tools/rolling/summary.py "$dir"/umbriel-*/sample.json to group runs.
"""

import argparse
import contextlib
import json
import math
import os
from pathlib import Path
import re
import signal
import socket
import struct
import subprocess
import tempfile
import time


def check(condition, message):
    if not condition:
        raise ValueError(message)


def one(items, **match):
    found = [item for item in items if match.items() <= item.items()]
    check(len(found) == 1, f"expected exactly one {match}, got {len(found)}")
    return found[0]


def config(args):
    check(re.fullmatch(r"[A-Za-z0-9_-]+", args.output), "invalid connector")
    extra = {}
    if args.late_ms:
        extra["max_render_time"] = args.late_ms
    for key, value in args.hdr.items():
        check(math.isfinite(value) and value >= 0, "invalid luminance")
        extra[f"hdr_{'max_average' if key == 'max_fall' else key}_luminance"] = value
    return f"""[general]
mod_key = "Super"
show_cheatsheet = false
xwayland = false
autostart = []
[keybinds]
"Mod+Ctrl+Shift+Escape" = "session-quit skip-confirmation"
[input.cursor]
hardware_cursor = true
vrr_cursor_pacing = true
vrr_cursor_min_fps = 10
[output.{args.output}]
mode = "3840x2160@240"
scale = 1.5
hdr = "on"
sdr_white = {args.white}
vrr = "{'always' if args.vrr else 'disabled'}"
direct_scanout = false
""" + "".join(f"{key} = {value}\n" for key, value in extra.items())


def snapshot(query, args, pid):
    output = one(query("outputs"), name=args.output, model=args.model, enabled=True,
                 powered=True, focused=True, scale=1.5, hdr_active=True, adaptive_sync=args.vrr)
    mode = one(output["modes"], current=True, width=3840, height=2160)
    check(abs(mode["refresh_mhz"] - 240000) <= 500, "wrong refresh")
    check(not output["direct_scanout"]["active"], "scanout active")
    check(output.get("late_composition", {}).get("budget_ms", 0) == args.late_ms, "wrong budget")
    settings = {k: query("config-get", k)["value"] for k in ("input.cursor", f"output.{args.output}")}
    cursor = settings["input.cursor"]
    check(cursor["hardware_cursor"] and cursor["vrr_cursor_pacing"] and
          cursor["vrr_cursor_min_fps"] == 10, "cursor policy mismatch")
    check(not settings[f"output.{args.output}"]["direct_scanout"], "scanout enabled")
    color = query("color")
    panel = one(color["outputs"], name=args.output, hdr_active=True, sdr_white=args.white)
    hdr = panel.get("hdr_luminance") or {}
    sources = {k for k, v in hdr.get("source", {}).items() if v == "config"}
    check(sources == set(args.hdr) and not hdr.get("min_rejected"), "wrong HDR sources")
    for key, value in args.hdr.items():
        precision = 10000 if key == "min" else 1
        expected = math.floor(value * precision + 0.5) / precision
        if key == "max_fall" and hdr["max"]:
            expected = min(expected, hdr["max"])
        check(math.isclose(hdr[key], expected), f"wrong HDR {key}")
    window = one([query("focused-window")], focused=True, app_id=args.app_id,
                 pid=pid, output=args.output)
    view = one(color["surfaces"], id=window["id"], app_id=args.app_id)
    surface = one(view["buffers"], role=args.role)
    return dict(output=output, settings=settings, panel=panel, window=window,
                surface=surface, tearing=one(query("tearing")["outputs"], name=args.output))


def verify(args, before, after, report):
    for key in ("settings", "surface"):
        check(before[key] == after[key], f"{key} changed")
    if args.late_ms:
        first, last = (state["output"]["late_composition"] for state in (before, after))
        counts = {key: last[key] - first[key] for key in ("delayed", "fallbacks", "bypasses")}
        check(min(counts.values()) >= 0, "late composition counters reset")
        if args.vrr:
            check(counts["delayed"] == 0 and counts["bypasses"] > 0, "missing VRR bypass")
        elif args.require_majority:
            check(2 * counts[args.require_majority] > sum(counts.values()),
                  f"expected a majority of {args.require_majority}, observed {counts}")
        else:
            check(counts["delayed"] > 0, "no delayed composition")
    window = report["window"]
    target = before["window"]
    check(target["id"] == after["window"]["id"] == window["id"] and
          window["app_id"] == args.app_id, "wrong window")
    surface = before["surface"]
    if args.role == "subsurface":
        source = one(window["subsurfaces"], surface_id=surface["surface_id"],
                     width=surface["width"], height=surface["height"])
    else:
        check(not window["subsurfaces"], "unexpected child")
        source = window
    check(source["buffers"]["events"] >= 2, "no rendering stream")
    check(report["stop_reason"] == "requested" and not report["active"] and
          0 <= report["elapsed_ms"] - args.seconds * 1000 < 1000, "interrupted trial")
    out = report["output"]
    n = out["presentations"]["events"]
    check(out["name"] == args.output and abs(out["refresh_mhz"] - 240000) <= 500 and n >= 2 and
          out["hdr_presents"] == n and out["vrr_presents"] == n * args.vrr and
          not out["scanout_commits"] and not out["invalid_timestamps"],
          "output changed or invalid presentation timestamps")
    check(not out["captured_presents"] and not window["captured_presents"], "unexpected capture")


@contextlib.contextmanager
def launch(command, env, home, log):
    with log.open("xb") as stream:
        child = subprocess.Popen(command, cwd=home, env=env, stdin=subprocess.DEVNULL,
                                 stdout=stream, stderr=subprocess.STDOUT)
        try:
            yield child
        finally:
            child.terminate()
            try:
                child.wait(timeout=5)
            except subprocess.TimeoutExpired:
                child.kill()
                child.wait()


def connect(path, pid):
    sock = socket.socket(socket.AF_UNIX)
    sock.settimeout(3)
    sock.connect(str(path))
    peer, uid, _ = struct.unpack("3i", sock.getsockopt(socket.SOL_SOCKET, socket.SO_PEERCRED, 12))
    check(peer == pid and uid == os.getuid(), "unexpected socket owner")
    return sock


def observe(proc, device, seconds):
    def cpu():
        fields = (proc / "stat").read_text().rsplit(")", 1)[1].split()
        return (int(fields[11]) + int(fields[12])) / os.sysconf("SC_CLK_TCK")

    sensors = {"gpu_busy_percent": device / "gpu_busy_percent",
               "gpu_power_uw": next(device.glob("hwmon/hwmon*/power1_average"), None)}
    samples = {name: [] for name in sensors}
    start = time.monotonic()
    initial = cpu()
    for i in range(seconds):
        time.sleep(max(0, start + i + 1 - time.monotonic()))
        check((proc / "exe").exists(), "session ended")
        for key, sensor in sensors.items():
            if sensor:
                with contextlib.suppress(OSError, ValueError):
                    samples[key].append(int(sensor.read_text()))
    return dict(samples, compositor_cpu_s=cpu() - initial)


def collect(args, home, env, server, device):
    runtime = Path(env["XDG_RUNTIME_DIR"])
    deadline = time.monotonic() + 15
    while not list(runtime.glob("umbriel-wayland-*.sock")):
        check(server.poll() is None and time.monotonic() < deadline, "no IPC socket")
        time.sleep(0.05)
    ipc, = runtime.glob("umbriel-wayland-*.sock")
    display = ipc.stem.removeprefix("umbriel-")
    proc = Path(f"/proc/{server.pid}")
    exe = args.umbriel.with_name(".umbriel-wrapped")
    with connect(runtime / display, server.pid):
        pass

    observed = {}

    def query(cmd, *words):
        check(server.poll() is None and (proc / "exe").samefile(exe), "wrong compositor")
        with connect(ipc, server.pid) as sock, sock.makefile("rb") as stream:
            request = {"cmd": cmd}
            if words:
                request["args"] = words
            sock.sendall(json.dumps(request).encode() + b"\n")
            reply = json.loads(stream.readline())
            check("ok" in reply, repr(reply.get("err")))
            observed[" ".join((cmd, *words))] = reply["ok"]
            return reply["ok"]

    check(query("diag", "status") == {"active": False}, "existing diagnostics")
    libs = sorted({line.split()[-1] for line in (proc / "maps").read_text().splitlines()
                   if "wlroots" in line or "mesa" in line.lower()})
    check(any(fd.resolve() == args.gpu for fd in (proc / "fd").iterdir()), "wrong DRM card")
    client_env = dict(env, WAYLAND_DISPLAY=display, UMBRIEL_SOCKET=str(ipc))
    with launch(args.client, client_env, home, home / "client.log") as client:
        time.sleep(args.warmup)
        check(client.poll() is None, "probe exited during warm-up")
        try:
            before = snapshot(query, args, client.pid)
        finally:
            (home / "observed.json").write_text(json.dumps(observed, indent=2))
        target = [before["window"]["id"]]
        if args.role == "subsurface":
            target.append(str(before["surface"]["surface_id"]))
        start = time.monotonic_ns()
        query("diag", "start", *target)
        try:
            cost = observe(proc, device, args.seconds)
        finally:
            report = query("diag", "stop")
            end = time.monotonic_ns()
            (home / "diag.json").write_text(json.dumps(report))
        check(client.poll() is None, "probe exited")
        after = snapshot(query, args, client.pid)
        if args.late_ms:
            timing = [state["output"]["late_composition"] for state in (before, after)]
            (home / "timing.json").write_text(json.dumps(timing, indent=2))
        verify(args, before, after, report)
        return dict(cost=cost, before=before, after=after, diag=report, start_ns=start, end_ns=end,
                    exe=str(exe), pid=server.pid, socket=str(ipc), libraries=libs)


def run(args):
    tty = Path(os.ttyname(0))
    check(os.getuid() != 0 and os.environ.get("XDG_SESSION_TYPE") == "tty" and
          tty == Path("/dev") / Path("/sys/class/tty/tty0/active").read_text().strip() and
          tty.name == "tty" + os.getenv("XDG_VTNR", ""), "use an active, separate login VT")
    check(not any(os.getenv(k) for k in ("WAYLAND_DISPLAY", "DISPLAY", "UMBRIEL_SOCKET")),
          "refusing graphical session")
    check(args.umbriel.is_relative_to("/nix/store") and args.umbriel.name == "umbriel" and
          args.umbriel.with_name(".umbriel-wrapped").is_file(), "expected Nix bin/umbriel")
    if args.client[:1] == ["--"]:
        args.client.pop(0)
    check(args.client and Path(args.client[0]).is_absolute(), "supply absolute probe path")
    args.client[0] = str(Path(args.client[0]).resolve(strict=True))
    check(re.fullmatch(r"/dev/dri/card[0-9]+", str(args.gpu)), "expected a DRM card")
    device = Path("/sys/class/drm") / args.gpu.name / "device"
    check((device / "driver").resolve().name == "amdgpu", "expected amdgpu")
    text = config(args)
    results = Path(args.results).resolve(strict=True)
    check(not any((p / ".git").exists() for p in (results, *results.parents)), "use a directory outside Git")
    os.umask(0o077)
    home = Path(tempfile.mkdtemp(prefix="umbriel-", dir=results)).resolve()
    print(home, flush=True)
    runtime = home / "run"
    runtime.mkdir()
    check(len(os.fsencode(runtime)) < 80, "results path too long for Unix sockets")
    env = {k: os.environ[k] for k in ("XDG_SESSION_ID", "XDG_VTNR", "XDG_SEAT") if k in os.environ}
    env.update(HOME=str(home), PATH="/nonexistent", XDG_RUNTIME_DIR=str(runtime),
               LIBSEAT_BACKEND="logind", WLR_DRM_DEVICES=str(args.gpu), WLR_BACKENDS="drm,libinput")
    path = home / "config.toml"
    path.write_text(text)
    edid = Path("/sys/class/drm") / f"{args.gpu.name}-{args.output}" / "edid"
    (home / "edid.bin").write_bytes(edid.read_bytes())
    subprocess.run([args.umbriel, "config", "validate", "-c", path], check=True,
                   env=env, cwd=home, timeout=10)
    with launch([args.umbriel, "-c", path], env, home, home / "server.log") as server:
        sample = collect(args, home, env, server, device)
    sample.update(plan=vars(args), kernel=os.uname().release, pci=device.resolve().name,
                  device=(device / "device").read_text().strip())
    (home / "sample.json").write_text(json.dumps(sample, default=str, indent=2))


def interrupt(*_):
    raise KeyboardInterrupt


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--umbriel", type=lambda p: Path(p).resolve(strict=True), required=True)
    parser.add_argument("--gpu", type=lambda p: Path(p).resolve(strict=True), required=True)
    parser.add_argument("--model", required=True)
    parser.add_argument("--output", default="DP-1")
    parser.add_argument("--app-id", required=True)
    parser.add_argument("--role", choices=["root", "subsurface"], default="root")
    parser.add_argument("--white", type=int, choices=[40, 203], default=40)
    parser.add_argument("--late-ms", type=int, choices=[0, 1, 2], default=0)
    parser.add_argument("--vrr", action="store_true")
    parser.add_argument("--require-majority", choices=["delayed", "fallbacks"],
                        help="require this path in more than half the fixed-refresh scheduling decisions")
    parser.add_argument("--max", type=float)
    parser.add_argument("--max-fall", type=float)
    parser.add_argument("--min", type=float)
    parser.add_argument("--warmup", type=int, default=10)
    parser.add_argument("--seconds", type=int, default=45)
    parser.add_argument("--results", required=True, help="existing private directory outside Git")
    parser.add_argument("client", nargs=argparse.REMAINDER)
    args = parser.parse_args()
    if args.require_majority and (not args.late_ms or args.vrr):
        parser.error("--require-majority needs a positive --late-ms and fixed refresh")
    check(30 <= args.seconds <= 600 and 1 <= args.warmup <= 120, "invalid duration")
    args.hdr = {}
    for key in ("max", "max_fall", "min"):
        value = vars(args).pop(key)
        if value is not None:
            args.hdr[key] = value
    for sig in (signal.SIGTERM, signal.SIGHUP, signal.SIGALRM):
        signal.signal(sig, interrupt)
    signal.alarm(args.seconds + args.warmup + 75)
    run(args)
