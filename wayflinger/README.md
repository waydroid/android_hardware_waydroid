# waydroid-compositor

Replaces SurfaceFlinger and the Waydroid HWC with one Wayland client. Its log tag
is `Wayflinger`. The Android service is still called `surfaceflinger`.

See [the design](DESIGN.md) for snapshot, threading and release contracts.

## Host tests

Run `make check` with a C compiler and Wayland client headers to exercise the
scene and seat without a running compositor. The Soong targets are
`libwaydroid_task_scene` and `waydroid_task_scene_test`.

## Lomiri QEMU multi-window test

Use a dedicated Ubuntu Touch x86_64 QEMU guest with a running Lomiri desktop,
passwordless sudo for `phablet` and a Waydroid 16 image with this compositor.
The test uses **the guest's regular Android data**. Take a VM snapshot first.

Enable `persist.waydroid.task_streams` in Android for per-app mode. Build the
`cardprobe` app, install it and launch it once.

Install F-Droid, Markor, AntennaPod, VLC and LocalSend in the guest,
or pass the installed package names after the options below. Finish any
first-launch setup. For the optional video test, generate the clip on a
machine with ffmpeg and copy it to the guest as `video.mp4`.

```sh
ffmpeg -f lavfi -i testsrc2=s=640x360:r=24 -t 45 -c:v libx264 \
    -pix_fmt yuv420p -profile:v baseline -crf 26 -movflags +faststart video.mp4
```

After the probe's first launch, copy the file to its Android storage
from the guest shell.

```sh
sudo lxc-attach -P /var/lib/waydroid/lxc -n waydroid -- /system/bin/sh -c \
    'cat > /sdcard/Android/data/org.waydroid.cardprobe/files/video.mp4' < video.mp4
```

Run the driver on the **QEMU host** with access to the VM's QMP socket
and SSH forwarding. Leave the guest desktop unlocked and avoid interacting
with it during the run. QMP sends real key and mouse events. These examples
use a guest SSH forward on port 8023.

```sh
python3 test-qemu.py --qmp "$QMP_SOCKET" --identity "$GUEST_KEY" --port 8023 \
    --cycles 10 --render
python3 test-qemu.py --qmp "$QMP_SOCKET" --identity "$GUEST_KEY" --port 8023 \
    --cycles 100 --video --clipboard --lifecycle
```

The driver checks window counts, sibling card and root identity, probe
animation, service PIDs, Binder and release errors, and recovery after six
connection losses. `--render` adds alpha blending, secure capture and a
three-second stall. `--video` includes those checks. `--clipboard` uses
`qmlscene` in the guest and **overwrites the guest clipboard**.
`--lifecycle` force-stops the probe, switches modes, closes all test windows
and reopens one. To test inversion, wheel input, typing, resize and a
disconnect during a held press, add `--vncgrab /path/to/vncgrab.py`.
This expects the PDK helper taking `host:port output.ppm`, a floating
probe window and VNC on localhost port 5911 (override with `--vnc-port`).

Inspect `dumpsys SurfaceFlinger` and the `Wayflinger`, `WaydroidHostAreas` and
`SFProbe` logcat tags inside Android when investigating failures.

On a phone or a guest without an accelerometer, `phone-accel.py` is a virtual
one that follows `/run/vm-accel`. Point sensorfwd's `accelerometeradaptor` at
`vm-accel`, and restart repowerd after restoring the sensor config.
