# Development, Packaging & Testing

This document covers building TailRemote from source, signing/notarizing macOS releases, and running end-to-end tests.

---

## Build from Source

### macOS
Requires Xcode Command Line Tools (Swift 5.10+) on Apple Silicon (macOS 13.0+):

```sh
./macos/install.sh
open ~/Applications/TailRemote.app
```

This builds `TailRemote.app`, installs it to `~/Applications/TailRemote.app`, and symlinks the CLI to `/opt/homebrew/bin/tailremote`.

Settings are persisted in `~/Library/Application Support/TailRemote/settings.json`.

### Windows
Requires CMake 3.24+ and Visual Studio 2022 Build Tools. See [windows/README.md](../windows/README.md) for full Windows setup and build instructions:

```powershell
.\windows\build.ps1 -Architecture x64
```

### Omarchy / Arch Linux
Requires CMake, Ninja, GCC, `wayland`, `wayland-protocols`, `libpipewire`, `wl-clipboard`, and `curl`:

```sh
./tailrtc/scripts/build_mbedtls_min.sh
cmake -S linux -B linux/build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build linux/build
ctest --test-dir linux/build --output-on-failure
```

### X11 / Server without a GPU (Debian, Ubuntu)
When the XCB and x264 development packages are present, the Linux host also supports X11 desktops (Xorg, TigerVNC, Xvfb) and falls back to software H.264 when NVENC and VA-API are unavailable:

```sh
sudo apt install cmake ninja-build gcc pkg-config libwayland-dev libwayland-bin wayland-protocols \
  libssl-dev libpipewire-0.3-dev libpulse-dev libx264-dev libxcb1-dev libxcb-shm0-dev libxcb-damage0-dev \
  libxcb-xfixes0-dev libxcb-randr0-dev libxcb-xtest0-dev xclip
cmake -S linux -B out -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build out
DISPLAY=:1 ./out/tailremote up --web-dir web
```

X11 is selected when `DISPLAY` is set and no Wayland session is detected; set `TAILREMOTE_BACKEND=x11` or `wayland` to override. The Hub UI (`tailremote panel`) works on both; virtual displays remain Hyprland only.

To run it as a user service with an entry in the applications menu (the launcher opens the Hub):

```sh
sudo install -Dm755 -s out/tailremote /usr/local/bin/tailremote
sudo mkdir -p /usr/local/share/tailremote && sudo cp -r web /usr/local/share/tailremote/
install -Dm644 linux/packaging/tailremote-host-x11.service ~/.config/systemd/user/tailremote-host.service
install -Dm644 linux/packaging/tailremote-x11.desktop ~/.local/share/applications/tailremote.desktop
sudo tailscale set --operator=$USER   # lets the service publish its HTTPS URL
systemctl --user daemon-reload && systemctl --user enable --now tailremote-host.service
```

Set `DISPLAY` in the service to the display you want to share. Without operator rights, add `--no-serve` to `ExecStart` and run `sudo tailscale serve --bg --https=7443 http://127.0.0.1:7442` once.

### Slim WebRTC Source Build (macOS Benchmark / Receiver Harness Only)
Production macOS, Windows, and Linux builds use the in-tree C `tailrtc/` engine. If you want to run the macOS head-to-head `MediaTransport` benchmark against libwebrtc M158 as a reference receiver:

```sh
# macOS: build slim WebRTC.xcframework for the reference receiver / benchmark harness
./scripts/webrtc/build-macos.sh
TAILREMOTE_WEBRTC_LOCAL_PATH=/path/to/WebRTC.xcframework swift test --package-path macos
```

---

## Packaging & Notarization (macOS Release)

To build a signed `.dmg` and `.zip` for distribution (requires a `Developer ID Application` certificate):

```sh
# One-time setup for Apple notarization credentials
xcrun notarytool store-credentials tailremote \
  --apple-id <your-apple-id> \
  --team-id <YOUR_TEAM_ID> \
  --password <app-specific-password>

# Build, sign with hardened runtime, notarize, and staple
NOTARY_PROFILE=tailremote ./macos/release.sh
```

Output artifacts are written to `macos/dist/`.

---

## End-to-End Tests

With a virtual display active on macOS, run the visual input fixture on the host:

```sh
swift tests/e2e/input-fixture.swift
```

On the viewer machine (Chrome + Node.js 22+):

```sh
HEADED=1 node tests/e2e/viewer.mjs "$HOST_URL/display/virtual" --fixture
```
