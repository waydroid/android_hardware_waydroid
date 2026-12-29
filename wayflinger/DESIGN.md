# waydroid-compositor design

The system implementation replaces both SurfaceFlinger and Waydroid HWC.
It exposes one Android display. Full UI presents the whole display in one
Wayland toplevel. In per-app mode each WMS task area gets its own toplevel
(see [Direct per-app trial](#direct-per-app-trial)). Pixel 9 can run it
through the normal Waydroid session manager with regular Android data.

## System rendering path

```text
Apps and WMS → Android Binder transactions → retained display layer tree
                                  ↓
                     acquire fence → GraphicBuffer
                                  ↓
                 LayerTree → planes per window (full UI or card)
                    ↓                                   ↓
   every plane representable                 any plane not representable
                    ↓                                   ↓
 android_wlegl or dma-buf import        GLES → gralloc or CPU → wl_shm
                    ↓                                   ↓
                              Lomiri / Mir
```

[platform.cpp](platform.cpp) validates Binder transactions and retains geometry,
visibility, buffer references and input metadata. The worker waits on the
Android acquire fence before handing the buffer to Wayland. On Pixel 9,
[direct.cpp](direct.cpp) imports compatible Android gralloc handles through
`android_wlegl`. A black SHM root defines the window, and each visible buffer
layer becomes a synchronized subsurface. The root commit publishes their
geometry, crop and stacking together. Pixel data in those layers skips the
replacement's EGL readback and CPU composition. Lomiri still decides how to
composite the imported buffers.

The direct presenter uses `wp_viewporter` and the preferred fractional
scale to map Android display pixels into host window coordinates. Pixel 9
reported a 366×792 logical window at 315/120 scale, corresponding to
961×2079 output pixels after rounding. Full UI retains its configured Android display mode. Cards instead resize
the owning TaskDisplayArea, and can grow or rotate the Android display.
Full-UI input enters the root surface and goes through the shared Waydroid
EventHub FIFOs to Android's normal display-level dispatch. Every seat shares
the FIFOs and only the last one to close unlinks them.

The retained layer, presentation snapshot, and host import can each hold
an attachment. During normal presentation, `wl_buffer.release` clears
the host's attachment reference. The last reference sends the Android
release callback and release-channel notification. The worker sends ON_COMMIT at latch. ON_COMPLETE waits
for the previous buffer on each affected surface to be released, including
earlier completions for the same surface. Otherwise BLAST can recycle a
buffer still in use by the host. A blocked card keeps references to its own
pending frames, letting its producer's queue apply backpressure. Other
cards can still complete. There is no host presentation timestamp or
explicit release fence.

At startup the presenter checks for XDG shell, SHM, subsurfaces and
viewporter. It can run per-app windows on SHM alone. `SF_PRESENT=shm`
forces this path, even when gralloc import is available. The older
single-window copy presenter remains available for missing protocols
or `SF_PRESENT=cpu`.

[layers.cpp](layers.cpp) builds one `LayerTree` for drawing and hit
testing. Geometry follows real parents; order follows relative Z, so the
IME stays above its target. Each plane carries bounds, a sampling
transform, clips with corner radii, opacity and an optional solid colour.

A window is presented directly when every plane is either a buffer with
full opacity, no clip and an axis-aligned, unflipped scale, or an unclipped
solid colour. A colour layer, such as a dialog dim, is a 1×1 premultiplied
ARGB `wl_shm` buffer stretched by its viewport; each connection caches up
to 512 of them. Fades, rounded clips, transforms and display colour
adjustments can require composition. [gles.cpp](gles.cpp) samples gralloc
buffers through external EGL images, blends the layers and draws into a
gralloc buffer. The host can import this as a single surface. The shared
renderer applies the display colour matrix after blending. This also works
on the [CPU path](compose.cpp), which supplies an XRGB SHM buffer when
import or GLES fails, a plane uses copied pixels, or a stack needs more
than two rounded clips per plane. The renderer budgets 192 MiB for output
slots. A GPU slot cannot be reused until the host releases the image.

Closing a card destroys its surfaces and keeps its Wayland connection in
the event loop until outstanding imports are released or 500 ms elapse.
After disconnect, the presenter drops any remaining import references.
Validate this with shared Android buffers across cards and with a stalled
or disconnected compositor.

Measured on Pixel 9 with the screen off: scrolling the launcher cost the
compositor about 4 % CPU on the direct path, against 68 % of a core and
about 10 fps on the copy path. Frame rate with the screen on is not yet
measured.

## Per-app mode

The system implementation boots the whole display first and uses the existing WayDroidService organizer to give each
task area a separate Wayland connection. WMS owns task placement, focus,
visibility and removal. The presenter owns host resources.

### Phone acceptance

Pixel 9 has exercised regular-data boot, Settings, Calculator, the IME,
app switching, rotation, lock and unlock, and Back to Quickstep.
The QEMU tests exercise a different gralloc and GPU stack.

### Lomiri QEMU close regression

Use the Ubuntu Touch 26.04 PDK guest. Launch F-Droid, Markor,
AntennaPod, VLC and LocalSend and record their card IDs and the
SurfaceFlinger and system_server PIDs. With LocalSend focused, press
Alt+F4 in Lomiri. LocalSend's card should disappear and every other card
should keep its original ID, root and accumulated commit count.

Each TaskDisplayArea uses its own DisplayAreaOrganizer Binder. Android
deletes other areas with the same organizer Binder during area teardown.
Sharing one organizer made closing LocalSend recreate every sibling card.

[test-qemu.py](test-qemu.py) drives the real Lomiri close action and
compares sibling roots, frame counts, connection losses and service PIDs.
It can also exercise video, secure capture, a stuck card, repeated connection
loss, physical input, clipboard exchange, and closing the last card. See
[the guest setup](README.md#lomiri-qemu-multi-window-test).

### Running on regular data

Back up `data/system`, `data/system_de`, `data/misc/keystore` and
`data/misc/gatekeeper` first. On Pixel 9 that is
`~/waydroid-data-backup-20261220.tar`; the full data is too large to copy.
A crash loop lets RescueParty reset settings. Watch for FATAL lines during
boot, and afterwards check the mitigation count in
`data/system/package-watchdog.xml`.

`systemctl --user stop waydroid-session` can hang for 90 s under the
replacement and get SIGKILLed. That leaves the container FROZEN, with the
replacement still loaded, and the next start fails with "Already tracking
a session". Recover with `sudo waydroid container stop`,
`sudo systemctl restart waydroid-container.service` and
`systemctl --user reset-failed waydroid-session.service`. The hang is in
Waydroid's tools, not the replacement: with the screen off the container
is frozen, and `do_stop` makes Binder calls into it before stopping it.
Thawing the container first fixes it; the Pixel 9 host tools carry that
patch.

### Binder compatibility and policy

Init mode follows stock authorization: holding a layer handle authorizes
changes to it, so Launcher can apply WMS's sync transaction on WMS-owned
leashes. Without that, BLASTSyncEngine never gets its commit callback and
the screen goes black. For callers without ACCESS_SURFACE_FLINGER, input
info, trusted-overlay and drop-input changes are dropped silently, as stock does.
Display and input commands from them and unknown layers are rejected with
a diagnostic.

Composition draws shadows, background blur, borders, stretch and edge
extension. A plane with an effect is always composed.
[color.cpp](color.cpp) converts HDR and wide-gamut buffers to sRGB. The
host never receives them as HDR. Protected buffers draw black, because
there is no protected path to the host.

[output.cpp](output.cpp) renders each virtual display on its own thread, at
up to 60 fps, for screen recording and casting. Mirrored layers are copies
that share the original's buffers. Secure content is blacked out there. All
physical output is still one Android display.

[sampling.cpp](sampling.cpp) reports the luma behind a region, so the
navigation handle can change colour. Reading it needs READ_FRAME_BUFFER, as
in stock.

Stubs and gaps on the AIDL ISurfaceComposer interface:

- `getSupportedFrameTimestamps` lists none, `onPullAtom` reports no data,
  `getDisplayDecorationSupport` reports none and `setGlobalShadowSettings`
  is ignored. Debug code 1030 (ColorDisplayService) answers true, as stock
  does. `eProducerDisconnect` is accepted; stock only resets frame stats.
- Other unknown codes are logged as `unsupported code=N`. A rejected
  transaction logs `rejected transaction`, the layer change bits, and
  `unsupported code=8` (legacy `SET_TRANSACTION_STATE`).

The retained tree allows up to 4096 layers. Secure layers remain visible
on the host, as in the HWC path. This assumes a trusted host compositor.

[capture.cpp](capture.cpp) serves layer and display captures, including
the oneway display-ID call used by `screencap`. A snapshot resolves secure
and skip-screenshot flags through ancestry before detaching its target
into layer space. It excludes requested handles, filters by UID and applies
crop and scaling. It redacts secure content to black or returns an error
according to the requested mode. Explicit secure capture requires
CAPTURE_BLACKOUT_CONTENT or a trusted service UID. Unprivileged callers
can request their own UID. Reading other UIDs requires READ_FRAME_BUFFER
or a trusted service UID. WM's snapshot persister reads the resulting
RGBA GraphicBuffer on the CPU and needs `SW_READ_OFTEN`.

### Direct per-app trial

In Waydroid's per-app mode, the organizer registers every new task area
with SurfaceFlinger. Stock SurfaceFlinger refuses the unknown code with a
SecurityException after its interface check, and the organizer stops
asking that binder. No property is involved. `SF_PRESENT=shm` on the
service composes cards on hosts without `android_wlegl`.

The area feature ID identifies
the card, the area leash's layer ID identifies its retained root, and the
creating task's package identifies the app. The replacement accepts updates
from system UID. Area deletion unregisters the matching card and root.

The direct presenter creates an XDG toplevel for each registered area with
visible content, each on its own Wayland connection with its own globals,
seat and gralloc imports, as the HWC's task connections do. Lomiri's qtmir
binds a connection to the app of its first surface, so a shared connection
showed every card under one app. The service command line carries
`--desktop_file_hint=Waydroid.desktop`, like the HWC's, so qtmir authorizes
the connections without inventing an application. It cannot read the
environment of another user's process. Every outstanding attachment has its
own import until `wl_buffer.release`. Each card has its own frame callback,
scale and viewport. Host configure, activation and close events go back to
the organizer. Full UI continues to use one toplevel.

When the host drops a connection the presenter rebuilds just that card
from the latest planes. The window count stays published. Repeated losses
increase the retry delay up to 3.2 s. Only an explicit XDG close requests
task removal. New registries are discovered on the normal event loop.

The presenter reports suspension as Hide when the host advertises the
XDG suspended state. The organizer then hides the area and keeps the last
frame until the app draws again. On older hosts, an inactive card whose
frame callback is over a second late counts as hidden, and the callback shows
it again. This works on wlroots. Mir 2.28 keeps sending callbacks every 13 ms
to minimized and covered windows, so they stay active there until Mir has XDG
shell v6.

Focus has two sources. A host activation focuses the card's task. An
Android focus change raises the card through `xdg_activation_v1`, using a
token from the active connection where possible. Front-move events
arrive late, so the organizer raises a card only while its task is still
the focused one. Without that check, stale events made two cards take
focus from each other every 450 ms. Focus changes raise too, since a task
already on top of its own area gets no front move.

Lomiri does not focus a window it did not launch. The organizer raises a
new card whose task is focused, and the presenter holds that raise until
the window has shown a frame. Mir honours the activation token with the
serial of the latest input or, failing that, when it names the surface of
the card the host has active. When a native Lomiri window has focus,
Mir can decline a command-line raise. The dock can still restore the card.
Lomiri interprets underscores in a package as a Click ID. Packages such as
LocalSend therefore use the generic Waydroid desktop ID on Lomiri.

Lomiri cannot show a package it has no desktop entry for (qtmir: "UAL
failed to create app"), and such a window gets no frame callbacks. Waydroid
makes host entries only for launchable apps, so a task of a package
without a launcher activity, such as Settings' search, stays in the area of
the app it came from. Launched with no source, it gets an area named after
the focused card. A host that leaves the size to the client (0×0
configure) gets the size of a sibling card, not a 640×480 placeholder.

Task moves use a synchronized WindowContainerTransaction and stay pending
until its surface transaction arrives. Resize writes both WMS bounds and
the requested viewport into the root metadata. This survives Shell clearing
the crop during activity changes. Input and capture use the same viewport.

Windows outside any task come from WindowManager's card placement
(`DisplayContent.placeWaydroidWindows`, on with
`persist.waydroid.task_streams`). It layers the IME above its target and
system dialogs, toasts and overlays relative to their card's root, and
`LayerTree` follows relative parents into the card. SystemUI dialogs such as
the internet panel use `TYPE_STATUS_BAR_SUB_PANEL`, which the placement
did not cover; they now go to the focused card like other system dialogs.

Root `dumpsys SurfaceFlinger` shows the presentation backend and each
card's root, retained layer count, logical size and Wayland commit count.
Start two apps and check for distinct roots and commits for both cards.
Close one and check that its card disappears.

Each card's root surface is a seat target with its own committed mapping.
[card-input.cpp](card-input.cpp) sends touch to InputFlinger's private
task-injection call with the card's application token, pinned for the
whole gesture, and sets the key target on keyboard focus. A private
InputManager call sends hover, buttons, drags, wheel and modifiers to
the same task, using the committed pointer coordinates. Child
subsurfaces keep an empty input region. Full UI still uses the shared
EventHub FIFOs. Full UI and per-app mode switch both ways: `waydroid
show-full-ui` releases every area and shows one window, and the next app
launch brings the cards back.

[clipboard.cpp](clipboard.cpp) serves Waydroid's clipboard HAL in window
mode. Each connection uses a Wayland data device. Clips can hold text, HTML
and one image. Formats cross HIDL as memfds through `setClip` and `getClip`.
The stock composer answers that it does not support them, and Android then
uses the text calls. Text and HTML are limited to 256 KiB and images to
32 MiB. Each change is returned only once. Android apps read a host image
through Settings' FileProvider, which the system may grant to others.

Drags carry the same formats, as copies only. A host drop goes to
WindowManager with the activity token and is delivered the way an
accessibility drop is, so apps see no hover. When a mouse drag with
`DRAG_FLAG_GLOBAL` leaves its window, the presenter starts a host drag and
Android's own drag ends. There is no drag picture on the host. Tested on Sway.
Lomiri does not deliver a drag to another window, even between two Qt apps.

On Pixel 9, Settings and Calculator acquired distinct roots and both
committed at 366×792 logical pixels. Force-stopping Calculator removed
its card while Settings continued committing.

Measured on Pixel 9 with the screen on (2026-12-20): scrolling Settings
committed about 50 frames per second on the direct path. Over 40 switches
between two apps the replacement's descriptors stayed at 118 to 125 and
its resident memory at 51.8 MB. With the keyboard up, Settings, its
search window and the IME all stayed direct.

## Copy presenter

The fallback for hosts that lack what the direct presenter needs. Its private
test mode runs beside SurfaceFlinger, and the synthetic tests inject task 1.

### Shared system behavior

Android init launches sf-platform as the surfaceflinger service. The trial
checks the Binder device and existing registrations before publishing
SurfaceFlinger and SurfaceFlingerAIDL. The service exposes one
display at the refresh rate of the host output, or 60 Hz if unknown.
The default is 1280×720 at 160 dpi. Init sets `SF_DISPLAY`; on Pixel 9
it is `961x2079@420`. A clock aligned to host frames sends hotplug and vsync
events over BitTube. WindowManager calls bootFinished to end boot animation.

WindowManager creates the display tree. Handle possession authorizes
layer updates (see [Binder compatibility](#binder-compatibility-and-policy)).
Unprivileged parentless layers start
detached. In copy mode, the worker waits for acquire fences and imports GPU-only
buffers through EGLImage for readback. Input window snapshots use the
same parent positions and visibility. InputFlinger receives focus requests.

The init presenter binds a Wayland seat. Touch contacts and primary
pointer drags share ten Android multitouch slots. Keyboard events use
Linux key codes. The presenter writes directly to the Waydroid EventHub
FIFOs and holds them open so init can probe input devices during boot.
Hit testing inverts the same letterbox calculation used for rendering.
The presenter requests wp_fractional_scale_v1 for the system surface.
It rounds each logical dimension times the preferred scale in units of
1/120 to get the SHM size. A wp_viewport preserves the logical destination.
The previous size and input mapping remain active until commit. A change
in preferred scale invalidates the slot generation even without a resize.
Absent either protocol, the presenter uses one pixel per logical unit.

The renderer samples each layer directly into SHM. It interpolates
premultiplied RGBA at pixel centers when the host and display sizes
differ. Wayland input retains subpixel precision until mapped to the
committed buffer.

During boot, several transactions can arrive between host callbacks.
The worker can apply up to 64 transactions per host frame in init mode.
Only ready transactions enter the batch. Each transaction retains its own
completion listeners and surface stats until submission.

If the presenter cannot submit for 120 ms, the worker completes the
Android latch and retains the scene for redraw. While a redraw is due,
the worker uses a 17 ms deadline. This leaves SHM buffers owned by
Wayland until release. The root dump counts deferred batches separately
from submitted frames.

Closing the full display releases the Wayland connection. The service
keeps the Android display and session alive and waits for WayDroidService
to change waydroid.active_apps from none. Reopening republishes the
retained tree and creates fresh seat endpoints.

The retained tree keeps weak Binder handles and stable layer IDs.
Once detached, a layer can be collected when no client or queued
transaction holds the handle. Live children of a collected layer
become detached. Collection runs before preparation and between
creations when no worker snapshot can be invalidated.

The init implementation remains experimental. Projection, effects and
input regions are incomplete.
Window reports currently signal dispatch before listener acknowledgement.
The fixed layer budget limits sustained use. The old copy presenter has no
per-task host focus or close policy.

### Snapshot contract

A source supplies a complete snapshot for a task, a configure generation
and a monotonically increasing serial. An empty snapshot clears the task.
Layer IDs are unique within the task. Parent zero attaches to the task
root. Children use parent-local coordinates and inherit clipping and
visibility. Negative z children draw before their parent, then the parent,
then nonnegative children. Sibling ties use layer ID. The CPU renderer
accepts premultiplied RGBA at native size, with a byte stride.

The scene validates the whole graph before publishing it. Rejection leaves
the previous snapshot and its references intact. The implementation caps
a snapshot at 256 layers and each dimension at 8192 pixels to bound graph
traversal and output allocation. These are prototype limits. Image metadata
and pixels are immutable while referenced. Reference counts belong to the
presentation thread. New references are taken before old ones are dropped,
including when snapshots share an image.

### Resize and lifetime

A toplevel configure proposes dimensions. The corresponding xdg_surface
configure applies them. Zero leaves the chosen dimension unchanged. A
changed extent advances the generation, so even A to B to A rejects a late
frame from the first A.

The software path drops the snapshot after copying it. The Android image
can then be returned even while the host displays the copy. A frame callback
controls pacing. Only wl_buffer.release makes an output slot writable.
Three slots bound outstanding host buffers. Free slots are reallocated lazily
on generation changes. Closing unmaps the surface, ignores late configures,
stops submissions and dispatches releases until all slots are free. Display
loss aborts the connection. A silent host can still stall shutdown.

## Android 16 platform adapter

This section describes the isolated test mode. Init mode relaxes its
ownership and rejection rules as described in
[Binder compatibility](#binder-compatibility-and-policy).

The isolated service registers one AIDL endpoint for connections and one
legacy Binder endpoint for transactions. Both share a layer handle table.
Only the test client installs a process-local service manager that maps the
two standard names to these endpoints. It uses the platform implementation
of SurfaceComposerClient, SurfaceControl and Transaction::apply().

The private waydroid.test.TaskController accepts one same-UID test producer.
OpenTask reserves task 1 with a remote Binder token and installs a death
recipient. BindRoot requires that token and the container at the top of
the retained tree. The creator PID restricts access to this test session.
Transactions require a bound root. The test producer stands in for
WayDroidService and owns the token itself.

CloseTask and token death stop admission. The worker checks cancellation
between short fence waits, drains pending releases and failed callbacks,
drops handles and cached buffers, then requests an empty snapshot. The
same presenter can accept another owner. A stale death notification cannot
retire the next owner because each reservation has its own recipient.

Creation accepts containers and buffer-state layers with known parents.
The Binder thread validates a transaction against a copy of the retained
tree. Supported deltas are visibility, rounded position, reparenting, sibling
z-order, crop, opacity and RGBA buffers. A transaction with unsupported changes
fails as a unit. The table holds at most 4096 layers with 128 MiB of retained
pixels. Handles live until task teardown.

The session resolves libgui cache IDs by the producer Binder token.
A Shell transition may submit a different producer's cached buffer. Cache
changes are staged until validation succeeds. Each accepted transaction
holds strong buffer references so eviction cannot invalidate queued work.
Each cache holds up to 4096 entries. There can be up to 256 owners.
Each nonempty cache tracks its Binder owner. Death drops the cached
buffers without disturbing other producers or queued transactions.
An explicit null buffer clears the retained pixels on commit.

A single FIFO serializes private transactions, with eight waiting plus one
active frame. Init mode preserves FIFO order per apply token. A blocked
acquire fence, BLAST barrier or future presentation time lets other tokens
advance. Init mode allows 128 outstanding transactions, and 1024 when the
system sends one. Synchronous overflow returns WOULD_BLOCK.
The worker reapplies each delta to the latest successful tree so a failed
submission cannot leak geometry or visibility into later frames.

    Idle -> Preparing -> Ready -> Latched -> Idle

A worker waits up to one second per acquire fence, locks each
GraphicBuffer and copies its rows into owned storage. It returns the Android
release callback after CPU access ends. On error the previous scene survives
and the worker reports a negative latch time. The presenter can redraw the
previous scene during preparation. Only a snapshot built from Ready moves
to Latched, so a resize redraw cannot complete a pending transaction.

Completion means the presenter issued wl_surface.commit. The callback
supplies no presentation fence or per-surface stats. The client test checks
release IDs and completion counts. It uses synthetic pixels and eventfd descriptors
to test sync_wait delays and timeouts without a GPU.

## Remaining integration work

- Measure presentation timing, acquire and release fences and GPU memory on
  a phone. Host frame callbacks alone cannot confirm scanout.
- Rotation with the IME open and lock/unlock pass on pixel9 and in the guest.
  A configure has a 500 ms fallback. Area resize can also wait up to one
  second for WM to update its display projection.
- Scrolling Settings at 120 Hz on pixel9 misses 0.5-6% of frame deadlines, stock
  SurfaceFlinger 9-10%. Lomiri pauses for 100-150 ms now and then with either.
- The keyboard needs the WindowManager fix "wait for the sync before handing out
  an insets leash". Without it the keyboard is often invisible after a turn.
- While the screen is off Mir answers a buffer commit in over 100 ms instead
  of a few. A window whose probes stay slow for 2 s counts as hidden.
- Suspension works on Lomiri with the Mir xdg-shell v6 patch. Lomiri does not
  restore a minimised window when the client asks for activation.
- SDR, PQ and HLG video from the hardware decoder of pixel9 looks close to stock.
  HDR highlights are darker, because stock maps them locally. The software HEVC decoder
  sends 8-bit RGB, which leaves a slight tint. Direct dma-buf accepts single-plane formats with `gbm` or `minigbm*`; multi-plane is composed.
- Android sees one display, as with stock SurfaceFlinger. App windows work on
  every monitor, and the display follows the focused one's refresh rate.
- An x86_64 image built with the package below boots in the guest and passes the
  regression run. An arm64 image boots on a phone.

## Packaging

`WAYDROID_NATIVE_COMPOSITOR := true` in the product installs
`waydroid-compositor` in place of SurfaceFlinger and the composer HAL. Set it
to false to keep the stock pair. The service reads the session's
socket and the size and density settings from the usual Waydroid properties.

## Rotation lock

An app that supports only some orientations should keep the phone from turning,
not get letterboxed. The platform service sends each card's orientations with
`SetCardOrientations`, and `direct.cpp` passes them on through version 2 of
`mir_shell_v1` (`mir-shell.h`). Zero means any.

Lomiri needs a Mir and a qtmir that know that version. Other hosts never get the
request, and such apps stay letterboxed there.

## Turned windows

The host turns an app by resizing its window, so Android's display stays at
rotation 0. Camera apps need the real rotation. A resize event says whether the
window lies across the panel, and WM then gives that card the rotation from the
orientation sensor.

Camera buffers are marked to stay fixed to the panel (`transformToDisplayInverse`).
WM sets the card's rotation as the fixed transform hint of its root layer, and
`updatePanelTurns` undoes it for those buffers.

The display's mode follows the window, but apps expect the fixed size of the panel.
Google Camera took the turned mode for a tiny screen and stopped following the
rotation. DisplayManagerService therefore gives apps the mode in the panel's shape.
