# Linux application windows

Each application gets a private Wayland display. The compositor maps its top-level surfaces to independent AppKit windows, with separate routes for transient windows, popups, focus, resizing and fullscreen. The application still runs on Linux. The bridge requests native title bars where the client supports server-side decoration. Some applications draw controls inside their content.

## Build

Run `scripts/build-desktop.sh` to install the portal alongside the launcher. To rebuild just this component from the repository root, use the same `MACSDK` and `ANDROID_NDK` settings as the main build.

```sh
desktop/portal/build "$PWD/build/metal/bin/linux-portal"
desktop/portal/tests/wayland
desktop/portal/tests/xgrab
desktop/portal/tests/sdl-mouse
desktop/portal/tests/media-runtime
```

The build needs a C++20 compiler, pkg-config, Wayland client and server headers, wayland-scanner, wayland-protocols with stable linux-dmabuf, xkbcommon, libdrm, Vulkan and Qt 6 Wayland Compositor. Install matching Qt Core, Gui and Wayland private headers as well. The AppKit host needs Clang, Python 3, a macOS SDK and ld64.lld. Set `LD64` to use a specific linker. The build checks the NDK first and otherwise uses the linker on PATH.

For X11 applications, install Xwayland 23.1 or newer, XCB and xcb-util-cursor development files. Building the helper also requires curl, tar, patch, sha256sum, Clang and Cargo. The build downloads the [xwayland-satellite 0.8.2 source](https://github.com/Supreeeme/xwayland-satellite/tree/v0.8.2), checks its SHA-256 digest and builds against its Cargo.lock. Set `SATELLITE_ARCHIVE` to supply a local copy of the same archive. The cache defaults to `build/portal` and can be moved with `PORTAL_BUILD_DIR`.

The [satellite patch](satellite-output-focus.patch) is under the upstream MPL 2.0 license. It allows the Qt compositor’s xdg_wm_base version 1 and permits keyboard focus when an older Wayland output lacks a name. It includes tests for unnamed outputs, focus before an output enter event and the xdg-output name fallback. Older shell versions have limited popup repositioning. The build installs the upstream license beside the executable.

## Rendering and input

Native Wayland clients negotiate a seat up to version 5 on Qt 6.4, so programs such as Electron receive the end of each mouse wheel update. The packaged Xwayland satellite retains its version 4 adapter. A client must reconnect to renegotiate its seat. Reopen existing Linux windows after upgrading.

Focus changes release abandoned drags and reconcile button and modifier state. The bridge checks its event pipe when reconnecting and drains queued fallback events before resuming direct delivery.

* The broker and compositor select an NVIDIA render node through Vulkan. To request a particular node, set `APFELKERN_RENDER_NODE` to the corresponding DRM device path. The accelerated path requires a compatible NVIDIA driver.
* Eligible single-plane DMA-BUF frames stay alive until the receiver finishes a GPU transfer. AppKit presents the resulting Metal texture. Other supported layouts use GPU staging, with up to three frames per surface and 256 MiB total per broker. Shared-memory clients can supply pixels without DMA-BUF.
* Relative mouse input needs a focused window, a pointer lock or confinement request, and active input capture. Losing focus or missing a heartbeat releases capture.
* A confirmed camera lock hides the macOS pointer. In a confined menu the native pointer follows the game's clipped coordinates. An explicit invisible cursor lets a game draw its own. Releasing the lock, switching apps or closing the window restores normal cursor handling. A stale portal loses its cursor lease after one second. This uses Wayland pointer signals, including those translated from X11. A game that never signals a mode change may need separate handling.
* A focused Linux app can exchange UTF-8 text, PNG images and local file selections with the Mac pasteboard through Command-C, Command-X and Command-V. In terminals use Command-Shift-C and Command-Shift-V. Long selections use 4 KiB packets, bounded by 8 MiB for text, 64 MiB for PNG and 1 MiB for file URLs. Lost focus cancels pending transfers. These app gestures are independent of the desktop clipboard setting.

The offscreen Wayland check uses synthetic windows, shared memory, a simulated handoff and a private clipboard. It checks window relationships, server decorations, focus, input, cancellation, clipboard transfer, fullscreen and teardown. It does not exercise physical input, GPU presentation or the running macOS session.

The Wayland fixture also exercises confinement to a rectangle, overlapping views, click and wheel delivery during capture, and focus changes with a button held. The X11 fixture needs Xwayland and the X11, Xi and Xfixes development packages. It opens a disposable X server and checks that five independent camera movements reach the application before the next click or wheel event. This covers the frame boundaries Satellite supplies when adapting a version 4 Wayland seat to version 5. Both test commands accept a directory containing the built helpers as their first argument.

## Surface delivery

After the first GPU buffer has been negotiated, the compositor can submit another DMA-BUF as soon as the Wayland commit finishes. Synchronized child surfaces finish their state changes before submission. The output clock uses a monotonic timer at the advertised refresh rate, with a Qt timer fallback. It sends one callback batch after a stall. A single mapped shared-memory window can also publish early while its size and crop are stable. Parent and child window updates stay on the output clock. Bursts are coalesced so a busy client cannot enqueue unlimited redraws. Packed shared-memory buffers can skip a temporary allocation. AppKit can copy an uncropped, already premultiplied BGRA buffer directly into its drawable. The texture sampling pass still handles crop and alpha adjustments. Neither path requires a video encoder.

AppKit watches for completed frame metadata appearing in the app’s private surface directory. The refresh timer remains available for dropped notifications, clipboard work and incomplete frames. Each surface submits one frame at a time. A worker waits for Metal while the main thread handles pointer and window events. If several frames arrive during the wait, the renderer reads the newest one when it can reuse the upload buffer. If a GPU command fails, the app requests a fresh copy of the current frame once. The compositor ignores stale requests and shared-memory frames.

A new pointer constraint is checked after the current group of Wayland requests. A short series of retries allows for capture negotiation before returning to the normal heartbeat. Movement after an idle period can wake a pending request. Input still requires host confirmation for the focused surface.

The [frame scheduling check](tests/frame-coalescing.m) holds a simulated Metal command until the main queue responds. It checks frame replacement, failure recovery and a late completion after the window has closed. Build it on macOS from this directory with the same SDK as SurfaceHost.

```sh
clang -fobjc-arc -fblocks -fno-modules tests/frame-coalescing.m -o frame-check \
  -framework AppKit -framework Foundation -framework CoreFoundation -framework ImageIO \
  -framework QuartzCore -framework Metal -framework CoreGraphics
./frame-check
```

## Audio and screen sharing

The app launcher keeps each private Wayland display and looks up the user's existing PulseAudio and PipeWire sockets directly. This avoids passing a symlink as the PulseAudio runtime directory. Explicit server settings take priority. The application and the Linux desktop picker still control access to the selected audio and video sources.

Install the GStreamer 1.0 development headers before running the portal build to include the optional Serein compatibility plugin. On Ubuntu the development package is `libgstreamer1.0-dev`. Only a bridged launch with the desktop ID `cz.viceverse.serein` receives the plugin directory and tracer setting. The helper disables the PipeWire source buffer pool when the application supplies a portal file descriptor, a numeric target and its screen-share keepalive setting. This can add a copy during sharing. Regular app presentation is unaffected. Set `TUX_SEREIN_PORTAL=0` on the Tuxintosh launcher to turn off this workaround. There is no global GStreamer installation or permission change.

## Testing mouse capture

The SDL2 tester needs the SDL2 development headers and the X11 test dependencies. It launches a new client on each private Wayland and X11 display. The fixture checks individual relative movements before any other input, scroll during and after a lock, right click, and repeated focus changes. It also sends an expired movement while the app is unfocused and checks that restoring focus introduces no camera jump. All test input goes to disposable sockets. The tester has no access to the current display through its launch environment.
