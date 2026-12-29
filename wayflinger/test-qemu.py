#!/usr/bin/env python3
"""Exercise the real XDG close and disconnect paths in a dedicated Lomiri VM."""
import argparse
import json
import re
import shlex
import socket
import subprocess
import tempfile
import time
from contextlib import contextmanager
from dataclasses import dataclass

PROBE = "org.waydroid.cardprobe"
APPS = ["org.fdroid.fdroid", "net.gsantner.markor", "de.danoeh.antennapod",
        "org.videolan.vlc", "org.localsend.localsend_app"]

GUEST = """set -eu
export XDG_RUNTIME_DIR=/run/user/$(id -u) WAYLAND_DISPLAY=wayland-0
export DBUS_SESSION_BUS_ADDRESS=unix:path=$XDG_RUNTIME_DIR/bus
android() {
    timeout 15 sudo -n lxc-attach -P /var/lib/waydroid/lxc -n waydroid --clear-env -- \\
        /system/bin/env PATH=/system/bin:/vendor/bin "$@" </dev/null
}
"""

SNAPSHOT = """android sh -c '
p=$(pidof waydroid-compositor surfaceflinger)
echo sf=$p system=$(pidof system_server) open=$(getprop waydroid.open_windows)
echo fds=$(ls /proc/$p/fd | wc -l) rss=$(grep VmRSS /proc/$p/status | tr -dc 0-9)
dumpsys SurfaceFlinger
'
"""


def guest_ssh():
    ssh = ["ssh", "-oLogLevel=ERROR", "-oBatchMode=yes", "-oConnectTimeout=5", "-p", str(args.port)]
    if args.identity:
        ssh += ["-i", args.identity]
    return ssh + [args.guest, "bash -s"]


def guest(command):
    return subprocess.run(guest_ssh(), input=GUEST + command, text=True,
                          stdout=subprocess.PIPE, check=True, timeout=30).stdout


@contextmanager
def qmp():
    with socket.socket(socket.AF_UNIX) as sock:
        sock.settimeout(4)
        sock.connect(args.qmp)
        with sock.makefile("rwb") as stream:
            def execute(name, **kwargs):
                stream.write(json.dumps({"execute": name, "arguments": kwargs}).encode() + b"\n")
                stream.flush()
                while True:
                    message = json.loads(stream.readline())
                    if "error" in message:
                        raise RuntimeError(message)
                    if "return" in message:
                        return
            if "QMP" not in json.loads(stream.readline()):
                raise RuntimeError("Missing QMP greeting")
            execute("qmp_capabilities")
            yield execute


def keys(*names):
    with qmp() as execute:
        execute("send-key", keys=[{"type": "qcode", "data": key} for key in names])


@dataclass
class State:
    pids: tuple
    backend: str
    windows: int
    cards: dict
    active: str
    waiting: int
    resources: str

    def roots(self, exclude=None):
        return {pkg: (v["card"], v["root"]) for pkg, v in self.cards.items() if pkg != exclude}


def snapshot():
    lines = guest(SNAPSHOT).splitlines()
    status = dict(field.split("=") for field in lines[0].split())
    if not status.get("sf") or not status.get("system"):
        raise RuntimeError(lines[:2])
    cards = {}
    layers = 0
    active = ""
    waiting = None
    backend = None
    for line in lines:
        if line.startswith("card="):
            card = dict(field.split("=") for field in line.split())
            pkg = card["package"]
            if pkg in cards:
                raise RuntimeError("Test requires one card per package, duplicate " + pkg)
            cards[pkg] = card
        elif line.startswith("presentation="):
            backend = line.split()[0].partition("=")[2]
        elif line.startswith("waitingForRelease="):
            waiting = int(line.partition("=")[2])
        elif line[:1].isdigit() and " parent=" in line:
            layers += 1
    if waiting is None or backend not in ("shm", "direct"):
        raise RuntimeError("Missing multi-window compositor diagnostics")
    focused = [pkg for pkg, card in cards.items() if card["active"] == "1"]
    if len(focused) == 1:
        active = focused[0]
    return State((status["sf"], status["system"]), backend, int(status["open"] or 0),
                 cards, active, waiting, f"{lines[1]}kB layers={layers} waiting={waiting}")


def wait_for(description, check, full_ui=False):
    limit = time.monotonic() + 15
    while True:
        state = snapshot()
        if (state.windows == (1 if full_ui else len(state.cards)) and
                all(c["mapped"] == "1" for c in state.cards.values()) and check(state)):
            return state
        if time.monotonic() > limit:
            raise RuntimeError(f"Timeout waiting for {description}, last state {state}")
        time.sleep(.25)


def launch(pkg, focus=True):
    guest("timeout 12 waydroid app launch " + shlex.quote(pkg))
    return wait_for(pkg, lambda s: (not focus or s.active == pkg) and pkg in s.cards and
                    int(s.cards[pkg]["frames"]) > 0)


def verify(before, after, exclude=None):
    if after.pids != before.pids or after.roots(exclude) != before.roots(exclude):
        raise RuntimeError(f"Unexpected change closing {exclude}\n{before}\n{after}")
    for pkg in before.roots(exclude):
        if int(after.cards[pkg]["frames"]) < int(before.cards[pkg]["frames"]):
            raise RuntimeError("Commit counter reset for " + pkg)
        if after.cards[pkg]["losses"] != before.cards[pkg]["losses"]:
            raise RuntimeError("Host dropped " + pkg)


def manager():
    status = guest("""m=$(systemctl show -p MainPID --value waydroid-container.service)
test "$m" -gt 1
echo "$m" "$(sudo -n ls /proc/$m/fd | wc -l)" """)
    pid, count = map(int, status.split())
    if not count:
        raise RuntimeError("Cannot read the Waydroid manager file descriptors")
    return pid, count


def check_logs(start, initial_manager):
    pid, count = manager()
    if pid != initial_manager[0] or count > initial_manager[1] + 64:
        raise RuntimeError(f"Unstable Waydroid manager {initial_manager} -> {(pid, count)}")
    problems = guest(f"""android logcat -T {start} -d -b events -s am_anr am_crash |
    grep -E "am_anr|am_crash" || true
android logcat -T {start} -d -s BLASTBufferQueue Wayflinger SFProbe WayDroidClipboard:E InputDispatcher:E |
    grep -E "Faking release|Failed to find matching|rejected transaction|transaction failed|video error=|composing .* failed|GLES .* failed|WayDroidClipboard: .*([Ee]rror|null service)|Inconsistent event:|Wayflinger: input .* failed" |
    tail -10""")
    if problems.strip():
        raise RuntimeError(problems)


def mode(name):
    guest("android am start --activity-single-top -n " + PROBE + "/.MainActivity --es mode " + name)


def probe_rect(color="105268"):
    with tempfile.TemporaryDirectory() as work:
        filename = work + "/frame.ppm"
        subprocess.run(["python3", args.vncgrab, f"127.0.0.1:{args.vnc_port}", filename],
                       stdout=subprocess.DEVNULL, check=True, timeout=15)
        with open(filename, "rb") as frame:
            if frame.readline().strip() != b"P6":
                raise RuntimeError("Expected a raw PPM screenshot")
            width, height = map(int, frame.readline().split())
            if frame.readline().strip() != b"255":
                raise RuntimeError("Expected 8-bit RGB")
            marker = bytes.fromhex(color)
            rows = []
            for y in range(height):
                row = frame.read(3 * width)
                if row.count(marker) > 100:
                    rows.append((y, row.find(marker) // 3, row.rfind(marker) // 3 + 1))
    if len(rows) < 70:
        raise RuntimeError("Probe colour missing on the host")
    box = min(r[1] for r in rows), rows[0][0], max(r[2] for r in rows), rows[-1][0] + 1
    return (width, height), box


@contextmanager
def pointer(screen):
    with qmp() as execute:
        def events(*items):
            execute("input-send-event", events=items)

        def move(x, y):
            events(*[dict(type="abs", data=dict(axis=axis, value=round(32767 * v / (size - 1))))
                     for axis, v, size in zip("xy", (x, y), screen)])
            time.sleep(.05)

        def button(name, down):
            events(dict(type="btn", data=dict(button=name, down=down)))
            time.sleep(.07)

        def home():
            # Some guests turn absolute positions into motion from the last one.
            move(screen[0] - 1, screen[1] - 1)
            move(0, 0)
            for _ in range(4):
                events(*[dict(type="rel", data=dict(axis=axis, value=-2000)) for axis in "xy"])
                time.sleep(.025)

        yield execute, home, move, button


def check_input(baseline):
    mode("direct")
    time.sleep(.8)
    screen, box = probe_rect()
    left, top, right, bottom = box
    print("Probe bounds", screen, box, flush=True)
    settled = snapshot()
    verify(baseline, settled)
    view = settled.cards[PROBE]["viewport"]
    w, h = map(int, view.split("x"))
    if settled.active != PROBE:
        raise RuntimeError("Probe lost focus before input")
    if abs(w - (right - left)) > 5 or w + 110 > screen[0] or h + 92 > screen[1]:
        raise RuntimeError(f"A floating probe window is required, viewport={view} box={box}")
    # Lomiri can place new windows flush against the right or bottom edge.
    if right + 4 >= screen[0] or bottom + 4 >= screen[1]:
        with pointer(screen) as (_, home, move, button):
            home()
            x, y = (left + right) // 2, bottom - h - 18
            move(x, y)
            button("left", True)
            try:
                for i in range(1, 13):
                    move(x + round((110 - left) * i / 12), y + round((70 - y) * i / 12))
            finally:
                button("left", False)
        time.sleep(.5)
        screen, box = probe_rect()
        left, top, right, bottom = box
        if right + 4 >= screen[0] or bottom + 4 >= screen[1]:
            raise RuntimeError("Could not expose the resize edge")

    if "displayColorTransform=0" in guest("android dumpsys SurfaceFlinger"):
        invert = [-1, 0, 0, 0, 0, -1, 0, 0, 0, 0, -1, 0, 1, 1, 1, 1]
        try:
            guest("android service call SurfaceFlinger 1015 i32 1 " +
                  " ".join(f"f {v}" for v in invert))
            time.sleep(.5)
            if probe_rect("efad97")[1] != box:
                raise RuntimeError("Inversion changed probe bounds")
        finally:
            guest("android service call SurfaceFlinger 1015 i32 0")
        time.sleep(.5)
        if probe_rect()[1] != box:
            raise RuntimeError("Clearing inversion changed probe bounds")
        print("Display inversion passed", flush=True)

    start = guest("android date +%s.%3N").strip()
    with pointer(screen) as (execute, home, move, button):
        home()
        move((left + right) // 2, (top + bottom) // 2)
        for name in ("wheel-down", "wheel-up", "right", "middle"):
            button(name, True)
            button(name, False)
        home()
        move((left + right) // 2, top - 20)
        button("left", True)
        button("left", False)
        time.sleep(.65)
        for seq in [("ctrl", "a")] + [(k,) for k in "card42"]:
            execute("send-key", keys=[{"type": "qcode", "data": key} for key in seq])
            time.sleep(.18)
        mode("check-text")
        time.sleep(.8)
        log = guest(f"android logcat -T {start} -d -s SFProbe")
        vertical = [float(v) for v in re.findall(r"scroll=[^,]+,(-?[\d.]+)", log)]
        if "keyboard match=true" not in log or not any(v < 0 for v in vertical) or not any(
                v > 0 for v in vertical):
            raise RuntimeError("Probe missed typing or wheel input\n" + log[-1600:])
        # Android names: secondary is 2, tertiary is 4.
        for event in ("HOVER_ENTER button=0 buttons=0", "DOWN button=0 buttons=2",
                      "BUTTON_PRESS button=2 buttons=2", "BUTTON_RELEASE button=2 buttons=0",
                      "BUTTON_PRESS button=4 buttons=4", "UP button=0 buttons=0"):
            if "mouse=ACTION_" + event not in log:
                raise RuntimeError(f"Probe missed mouse {event}\n" + log[-2400:])
        verify(baseline, snapshot())
        home()
        x, y = right + 2, bottom + 2
        move(x, y)
        button("left", True)
        try:
            for i in range(1, 21):
                move(x - round((w - 360) * i / 20), y - 2 * i)
        finally:
            button("left", False)

    wait_for("portrait resize", lambda s: s.active == PROBE and
             s.cards[PROBE]["viewport"] != view and
             int(s.cards[PROBE]["frames"]) > int(baseline.cards[PROBE]["frames"]))
    time.sleep(1)
    resized = snapshot()
    verify(baseline, resized)
    w, h = map(int, resized.cards[PROBE]["viewport"].split("x"))
    _, (left, top, right, bottom) = probe_rect()
    if w >= h or abs(right - left - w) > 5:
        raise RuntimeError(f"Android viewport {w}x{h} did not match host content width {right-left}")
    print("Wheel, typing and portrait resize passed", (w, h), flush=True)

    start = guest("android date +%s.%3N").strip()
    card = resized.cards[PROBE]
    with pointer(screen) as (_, home, move, button):
        home()
        move((left + right) // 2, (top + bottom) // 2)
        button("left", True)
        try:
            time.sleep(.2)
            guest(f"android dumpsys SurfaceFlinger --drop-connection {int(card['card'])}")
            time.sleep(.3)
        finally:
            button("left", False)
    resumed = wait_for("reconnect during touch", lambda s: PROBE in s.cards and
                       int(s.cards[PROBE]["losses"]) == int(card["losses"]) + 1 and
                       int(s.cards[PROBE]["frames"]) > int(card["frames"]))
    verify(resized, resumed, PROBE)
    log = guest(f"android logcat -T {start} -d -s SFProbe")
    if resumed.roots() != resized.roots() or re.findall(r"touch=(\d+)", log) != ["0", "3"]:
        raise RuntimeError("Held touch was not cancelled on disconnect\n" + log[-1200:])
    resumed = launch(PROBE)
    time.sleep(.6)
    screen, (left, top, right, bottom) = probe_rect()
    start = guest("android date +%s.%3N").strip()
    with pointer(screen) as (_, home, move, button):
        home()
        move((left + right) // 2, (top + bottom) // 2)
        button("left", True)
        button("left", False)
    time.sleep(.5)
    log = guest(f"android logcat -T {start} -d -s SFProbe")
    if re.findall(r"touch=(\d+)", log) != ["0", "1"]:
        raise RuntimeError("First click after reconnect failed\n" + log[-1200:])
    mode("direct")
    print("Touch cancelled on disconnect and next click delivered", flush=True)
    return resumed


def check_clipboard(baseline):
    start = guest("android date +%s.%3N").strip()
    mode("copy")
    time.sleep(1)
    script = """testfile=$(mktemp --suffix=.qml)
trap 'rm -f "$testfile"' EXIT
cat > "$testfile" <<'QML'
import QtQuick 2.12
import QtQuick.Window 2.12

Window {
    id: win
    visible: true
    width: 360
    height: 190
    title: "Waydroid clipboard test"
    Text { anchors.centerIn: parent; text: timer.done ? "Sent reply" : "Waiting for probe text" }
    TextEdit { id: field; visible: false; textFormat: TextEdit.PlainText }
    Timer { interval: 3000; running: timer.done && !win.active; onTriggered: Qt.quit() }
    Timer {
        id: timer
        interval: 600
        running: win.active && !done
        repeat: true
        property int tries: 0
        property bool done: false

        onTriggered: {
            field.clear()
            field.paste()
            if (field.text === "Waydroid → Lomiri 🌍 " + "x".repeat(96000)) {
                field.text = "Lomiri → Waydroid 🌍 " + "y".repeat(96000)
                field.selectAll()
                field.copy()
                done = true
                console.log("Sent reply")
            } else if (++tries === 10) {
                console.log("Clipboard from Android missing")
                Qt.quit()
            }
        }
    }
}
QML
QT_QPA_PLATFORM=wayland timeout 15 qmlscene "$testfile" 2>&1 | grep --line-buffered '^qml: '
"""
    with subprocess.Popen(guest_ssh(), stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          text=True) as host:
        host.stdin.write(GUEST + script)
        host.stdin.close()
        if host.stdout.readline().strip() != "qml: Sent reply":
            raise RuntimeError("Qt did not receive Android clipboard text")
        keys("alt", "tab")
        focused = wait_for("return from Qt", lambda s: s.active == PROBE)
        verify(baseline, focused)
        mode("paste")
        time.sleep(1)
        log = guest(f"android logcat -T {start} -d -s SFProbe")
        if "clipboard copied" not in log or "clipboard match=true" not in log:
            raise RuntimeError("Probe did not receive Qt clipboard text")
        if host.wait(timeout=17):
            raise RuntimeError("Qt test window failed")
    print("Clipboard round trip passed", flush=True)
    return focused


def capture_stats():
    # Keep the screenshot in the guest. Detect tiled output as well as missing pixels.
    data = guest("""set -o pipefail
android timeout 6 screencap | python3 -c '
import struct, sys
raw = sys.stdin.buffer.read()
w, h, fmt, _ = struct.unpack("<IIII", raw[:16])
assert fmt == 1 and len(raw) == 16 + w * h * 4
pixels = raw[16:]
assert pixels[3::4].count(255) == w * h
teal = bytes.fromhex("105268ff")
print(pixels.count(teal), pixels.count(teal * 64))
'""")
    return tuple(map(int, data.split()))


def check_capture(baseline):
    counts = []
    for name in ("direct", "secure", "direct"):
        start = snapshot()
        mode(name)
        current = wait_for("capture " + name, lambda s: s.active == PROBE and
                           int(s.cards[PROBE]["frames"]) >= int(start.cards[PROBE]["frames"]) + 30)
        verify(baseline, current)
        counts.append(capture_stats())
    if counts[0][1] < 16 or counts[1][0] or counts[2][1] < 16:
        raise RuntimeError(f"Unexpected probe pixels before/during/after FLAG_SECURE {counts}")
    print("Capture redaction", counts, flush=True)
    return current


def check_renderers(baseline):
    def frames(state, key):
        card = state.cards[PROBE]
        if key == "direct":
            return int(card["frames"]) - int(card["gles"]) - int(card["shm"])
        return int(card[key])

    shm = baseline.backend == "shm"
    tests = [("alpha", "shm" if shm else "gles")]
    if args.video:
        tests.append(("video", "frames"))
    tests.append(("direct", "shm" if shm else "direct"))
    before = baseline
    for name, key in tests:
        mode(name)
        after = wait_for(name, lambda s: PROBE in s.cards and
                         frames(s, key) >= frames(before, key) + 60 and s.waiting < 16)
        verify(before, after)
        print(name, after.cards[PROBE], flush=True)
        before = after
    return before


def check_stall(baseline):
    card = baseline.cards[PROBE]
    guest(f"android dumpsys SurfaceFlinger --stall-card {int(card['card'])}")
    time.sleep(.25)
    held = snapshot()
    time.sleep(1.3)
    later = snapshot()
    verify(baseline, held)
    verify(held, later)
    if held.cards[PROBE]["frames"] != later.cards[PROBE]["frames"] or later.waiting >= 16:
        raise RuntimeError(f"Stalled window did not stop cleanly {held} {later}")
    sibling = "org.localsend.localsend_app"
    drawing = sibling in held.cards and held.cards[sibling]["suspended"] == "0"
    if drawing and int(later.cards[sibling]["frames"]) <= int(held.cards[sibling]["frames"]):
        raise RuntimeError("LocalSend stopped drawing while the probe was stalled")
    resumed = wait_for("animation after host stall", lambda s: PROBE in s.cards and
                       int(s.cards[PROBE]["frames"]) > int(later.cards[PROBE]["frames"]) + 30 and
                       s.waiting < 16)
    verify(baseline, resumed)
    print("Stall recovered", later.resources, "->", resumed.resources, flush=True)
    return resumed


def lifecycle(baseline):
    allowed = {*args.apps, PROBE}
    if not baseline.cards.keys() <= allowed:
        raise RuntimeError("Full UI test requires a dedicated session with only the test apps")
    guest("android am force-stop " + PROBE)
    closed = wait_for("probe death", lambda s: PROBE not in s.cards)
    verify(baseline, closed, PROBE)
    restarted = launch(PROBE)
    verify(closed, restarted, PROBE)
    if restarted.roots()[PROBE] == baseline.roots()[PROBE]:
        raise RuntimeError("Stale probe root after force-stop")
    print("Probe restarted", restarted.resources, flush=True)

    guest("timeout 12 waydroid show-full-ui")
    full = wait_for("full UI", lambda s: not s.cards, full_ui=True)
    time.sleep(args.settle)
    state = launch(args.apps[0])
    if not (baseline.pids == full.pids == state.pids):
        raise RuntimeError("Service restart during mode switch")
    print("Full UI round trip", state.resources, flush=True)
    for _ in range(len(allowed)):
        if not state.cards:
            break
        if not state.cards.keys() <= allowed or not state.active or snapshot().active != state.active:
            raise RuntimeError(f"Unexpected focus while closing remaining apps {state}")
        pkg = state.active
        keys("alt", "f4")
        state = wait_for("close of " + pkg, lambda s: pkg not in s.cards)
        time.sleep(args.settle)
        state = snapshot()
        if state.pids != baseline.pids:
            raise RuntimeError("Service restart while closing " + pkg)
    if state.windows or state.cards:
        raise RuntimeError(f"Leaked windows after close {state}")
    print("All closed", state.resources, flush=True)
    reopened = launch(args.apps[0])
    if reopened.pids != baseline.pids:
        raise RuntimeError("Service restart after last close")
    return reopened


def run():
    guest('[[ $(systemd-detect-virt) =~ ^(kvm|qemu)$ ]]')
    # Waydroid freezes Android while no window is open.
    guest("sudo -n waydroid container unfreeze; timeout 12 waydroid app launch " + PROBE)
    initial_manager = manager()
    start = guest("android date +%s.%3N").strip()
    initial = snapshot()
    print("Starting", initial.backend, initial.pids, initial.resources, "manager", initial_manager, flush=True)
    for pkg in args.apps:
        launch(pkg, focus=False)
    baseline = launch(PROBE)
    if not all(p in baseline.cards for p in args.apps) or baseline.pids != initial.pids:
        raise RuntimeError(f"App launch changed siblings or services, last state {baseline}")
    print("Loaded", baseline.roots(), baseline.resources, flush=True)
    if args.render or args.video:
        baseline = check_renderers(baseline)
        baseline = check_capture(baseline)
        baseline = check_stall(baseline)
        check_logs(start, initial_manager)

    if args.vncgrab:
        baseline = check_input(baseline)
    if args.clipboard:
        baseline = check_clipboard(baseline)

    card = baseline.cards[PROBE]["card"]
    losses = int(baseline.cards[PROBE]["losses"])
    # A drop during the reconnect backoff has no connection to close.
    guest(f"""android sh -c '
for n in {" ".join(str(losses + i) for i in range(1, 7))}; do
    dumpsys SurfaceFlinger --drop-connection {int(card)}
    until dumpsys SurfaceFlinger | grep "^card={int(card)} .* mapped=1 .* losses=$n " >/dev/null; do sleep .05; done
    test "$(getprop waydroid.open_windows)" = {baseline.windows} || exit 1
done'
""")
    first = snapshot()
    recovered = wait_for("redraw after disconnects", lambda s: PROBE in s.cards and
                         int(s.cards[PROBE]["frames"]) > int(first.cards[PROBE]["frames"]) and
                         int(s.cards[PROBE]["losses"]) == losses + 6)
    verify(baseline, recovered, PROBE)
    if baseline.roots() != recovered.roots():
        raise RuntimeError("Probe recreated while reconnecting")
    baseline = recovered
    print("Recovered", recovered.resources, flush=True)
    for step in range(args.cycles):
        pkg = args.apps[step % len(args.apps)]
        before = launch(pkg)
        verify(baseline, before)
        if snapshot().active != pkg:
            raise RuntimeError("Focus moved before closing " + pkg)
        keys("alt", "f4")
        closed = wait_for("close of " + pkg, lambda s: pkg not in s.cards)
        verify(before, closed, pkg)
        launch(PROBE)
        resumed = wait_for("probe animation", lambda s: PROBE in s.cards and
                           int(s.cards[PROBE]["frames"]) > int(before.cards[PROBE]["frames"]))
        verify(closed, resumed)
        baseline = launch(pkg)
        verify(before, baseline, pkg)
        if baseline.roots()[pkg] == before.roots()[pkg]:
            raise RuntimeError("Old card returned for " + pkg)
        print(f"{step + 1} closed and reopened {pkg}", baseline.resources, flush=True)
        # A first-run app can start another activity after its splash screen.
        if step + 1 < args.cycles:
            time.sleep(args.settle)
        if step % 5 == 4:
            check_logs(start, initial_manager)
    if args.lifecycle:
        time.sleep(args.settle)
        baseline = lifecycle(baseline)
    check_logs(start, initial_manager)
    print("Finished", baseline.pids, baseline.resources, "manager", manager(), flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--qmp", required=True, help="UNIX socket for the test VM")
    parser.add_argument("--guest", default="phablet@127.0.0.1")
    parser.add_argument("--port", type=int, default=8023)
    parser.add_argument("--identity")
    parser.add_argument("--cycles", type=int, default=10)
    parser.add_argument("--settle", type=float, default=1.5,
                        help="seconds for startup dialogs before focusing the next close target")
    parser.add_argument("--render", action="store_true", help="test opacity, redraw and a host stall")
    parser.add_argument("--video", action="store_true", help="also play the probe's video.mp4")
    parser.add_argument("--vncgrab", help="path to vncgrab.py for the floating window input test")
    parser.add_argument("--vnc-port", type=int, default=5911)
    parser.add_argument("--clipboard", action="store_true",
                        help="replace the guest clipboard with test text and check both directions")
    parser.add_argument("--lifecycle", action="store_true",
                        help="force-stop the probe, toggle full UI, close all test apps and reopen one")
    parser.add_argument("apps", nargs="*", default=APPS)
    args = parser.parse_args()
    if any(not re.fullmatch(r"[a-zA-Z0-9._]+", pkg) or pkg == PROBE for pkg in args.apps):
        parser.error("Expected package names other than " + PROBE)
    run()
