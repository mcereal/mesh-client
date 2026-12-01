# MeshClient

[![CI](https://github.com/mcereal/mesh-client/actions/workflows/ci.yml/badge.svg?branch=main)](https://github.com/mcereal/mesh-client/actions/workflows/ci.yml)
[![Fuzz](https://github.com/mcereal/mesh-client/actions/workflows/fuzz.yml/badge.svg?branch=main)](https://github.com/mcereal/mesh-client/actions/workflows/fuzz.yml)
[![Release](https://img.shields.io/github/v/release/mcereal/mesh-client?sort=semver)](https://github.com/mcereal/mesh-client/releases/latest)
[![Downloads](https://img.shields.io/github/downloads/mcereal/mesh-client/total)](https://github.com/mcereal/mesh-client/releases)
[![License: MIT](https://img.shields.io/github/license/mcereal/mesh-client)](LICENSE)
[![Platform: TrimUI Brick](https://img.shields.io/badge/platform-TrimUI%20Brick%20(tg5040)-blue)](https://github.com/LoveRetro/nextui-pak-store)
[![C17](https://img.shields.io/badge/language-C17-informational)](CMakeLists.txt)

A Meshtastic client for the TrimUI Brick and other NextUI/MinUI handhelds. Read and send
messages, browse the mesh, and edit your radio's settings over Bluetooth LE or USB — no phone
needed.

Small C core, pluggable transports, available in the
[NextUI Pak Store](https://github.com/LoveRetro/nextui-pak-store) or as a sideloadable
`MeshClient.pak`.

<p align="center">
  <img src=".github/resources/screenshots/messages.png" width="180" alt="A channel thread, with sent and received messages">
  <img src=".github/resources/screenshots/nodes.png" width="180" alt="The node roster, with age and signal per node">
  <img src=".github/resources/screenshots/waypoints.png" width="180" alt="The waypoint list, with the distance and bearing to each shared place">
  <img src=".github/resources/screenshots/status.png" width="180" alt="The Radio tab: link, mesh and radio cards">
  <img src=".github/resources/screenshots/settings.png" width="180" alt="The LoRa settings section">
</p>

## Install on a Brick

MeshClient is now live in the [NextUI Pak Store](https://github.com/LoveRetro/nextui-pak-store).
On your Brick, open **Tools → Pak Store**, find **MeshClient** under **Miscellaneous Tools**,
and install it directly on the device. Launch it from **Tools → MeshClient** once installed.

To install a release by hand instead, download `MeshClient.pak.zip` from the
[latest release](https://github.com/mcereal/mesh-client/releases/latest) and unzip it *into* a folder you
make — the zip holds the pak's contents, not the pak folder, because that is what the Pak Store
expects:

```bash
mkdir -p /Volumes/SDCARD/Tools/tg5040/MeshClient.pak
unzip MeshClient.pak.zip -d /Volumes/SDCARD/Tools/tg5040/MeshClient.pak
```

Unzipping it without making that folder first gives you
`MeshClient.pak/MeshClient.pak/launch.sh`, which the launcher will not run. Copying the
already-unpacked `dist/MeshClient.pak/` folder to `Tools/tg5040/` works too.

The app then appears under **Tools** in the NextUI Launcher. Logs go to
`/.userdata/tg5040/logs/MeshClient.txt`. Once it is installed, Settings → About updates it in
place.

## Install on a Miyoo Mini Plus

> **Experimental, and network only.** The Miyoo has no Bluetooth, and its USB port does not
> host a radio, so it reaches a radio over Wi-Fi: an ESP32 radio with Wi-Fi turned on, or
> `meshtasticd`. Tested on a Mini Plus running [Onion OS](https://onionui.github.io).

Download `MeshClient-miyoomini.zip` from the
[latest release](https://github.com/mcereal/mesh-client/releases/latest) and unzip it at the
root of the SD card. It holds `App/MeshClient/`, so it lands in the right place:

```bash
unzip MeshClient-miyoomini.zip -d /Volumes/SDCARD
```

Start it from **Apps → MeshClient**. Then:

- **Turn on network time** (**Apps → Tweaks → Network**). The Miyoo's clock starts at 1970
  without it, and the map downloads and update checks fail with *this device's clock is wrong*.
- **Give it the radio's address** in **Radio → devices**, on the last row. A Meshtastic radio
  listens on port 4403 and a MeshCore Wi-Fi companion on 5000 (`192.168.1.50:5000`). Or set
  `MESHCLIENT_TCP_HOST` in `App/MeshClient/env.sh`, which unzipping a new release never touches.

The log is `App/MeshClient/MeshClient.txt`. Settings → About updates it in place.

## Install on a Mac or a Windows PC

> **Experimental.** The Brick is the target; the desktop builds are newer and less tested.
> Expect rough edges, and please [open an issue](https://github.com/mcereal/mesh-client/issues)
> when you hit one.

The same client runs in a window on a desktop and talks to a radio over Bluetooth, USB or the
network. Each [release](https://github.com/mcereal/mesh-client/releases/latest) carries an
installer for both:

- **macOS** (Apple silicon and Intel, macOS 11 or later): download `MeshClient-macos.dmg`, open
  it, and drag **MeshClient** to **Applications**. New releases are signed and notarized; older
  downloads may still require **System Settings → Privacy & Security → Open Anyway**. The app
  asks for Bluetooth the first time it looks for a radio.
- **Windows** (x64, Windows 10 or later): download and run
  `MeshClient-windows-x86_64-setup.exe`. It installs for your user only and needs no
  administrator. The installer is not code-signed yet, so SmartScreen may say "Windows protected
  your PC". Choose **More info → Run anyway**.

Either one then updates itself from **Settings → About**, exactly as the Brick does: check,
install, and relaunch. On a Mac this works once the app is in Applications. Run straight from
the disk image or from Downloads, macOS runs the app from a read-only copy that cannot be
updated.

## Using it

Five tabs — Messages, Nodes, Map, Radio, Settings — driven by the d-pad and face buttons.
Connect from **Radio → devices** (it bonds and prompts for a PIN-mode node's six digits), or let
auto-connect find your usual radio on its own.

There is a full CLI too, useful on a desktop and for scripting:

```bash
meshclient --list-devices                                    # nearby nodes and USB ports
meshclient --status --json                                   # handshake summary
meshclient --send-text "on my way" --dest '!433d1a2c' --ack  # direct message, wait for the ack
```

Controls, flags and environment variables are in [`docs/cli.md`](docs/cli.md).

## On a desktop or a server

No handheld needed for any of the above: the client's core has no framebuffer under it, so BLE,
serial and TCP, the admin settings, the MQTT proxy and the firmware flasher all run headless.
Releases carry that as one **static binary with nothing to install** — no Python, no runtime, no
libdbus on the target:

```bash
curl -LO https://github.com/mcereal/mesh-client/releases/latest/download/meshclient-linux-x86_64
curl -LO https://github.com/mcereal/mesh-client/releases/latest/download/meshclient-linux-x86_64.sha256
sha256sum -c meshclient-linux-x86_64.sha256
chmod +x meshclient-linux-x86_64 && ./meshclient-linux-x86_64 --status
```

**x86-64 only, as a download.** On an ARM machine — a Raspberry Pi, an ARM server — build it
there instead with `make linux-cli` (needs `musl-tools`), which produces the same static binary
as `meshclient-linux-aarch64`. The other ARM binary in a release, `meshclient-tg5040-aarch64`,
is the *handheld's*: same client, built for the device, and what the in-app updater downloads.
It is not a general ARM CLI and a Pi will not run it.

## Building

Linux is the shipping desktop/server target. On a Linux host:

```bash
git submodule update --init --recursive   # inkwell, inkcell, inkstand, nanopb, protobufs (Mbed TLS nests under inkwell)
make setup                                # libdbus-1-dev + the Python protobuf packages
make debug                                # needs CMake >= 3.21, Ninja and a C17 toolchain
make test
```

The build types are `CMakePresets.json`, so an editor that reads presets - VS Code's CMake
Tools, CLion, anything driving `cmake --preset` - configures exactly what `make debug` does:

```bash
cmake --preset debug && cmake --build build/debug
ctest --preset debug
```

Either route writes `build/debug/compile_commands.json`, which is what `.clangd` points at, so
clangd indexes the tree after the build you were going to run anyway.

The native Windows SDL target builds with MSYS2's UCRT64 toolchain. Its scope, setup commands
and installer are in [`docs/windows.md`](docs/windows.md). `scripts/package-macos.sh` builds the
Mac's `.app` and `.dmg` on a Mac; see [`docs/releasing.md`](docs/releasing.md#the-desktop-downloads).

On macOS, or any host with Docker, use the container targets — they bind-mount the repo and build
into `build/linux/`:

```bash
make docker-test     # debug build + unit tests (image built on first use)
make docker-shell    # bash inside the container
make docker-pak      # static aarch64 build -> dist/MeshClient.pak.zip (+ .sha256)
```

`make help` lists the rest. Sanitizers: `make debug CMAKE_ARGS="-- -DMESHCLIENT_ENABLE_ASAN=ON"`
(or `UBSAN`). `make format` runs clang-format over the tree.

**On a microcontroller.** Under ESP-IDF's build, `CMakeLists.txt` is a component
(`cmake/esp-idf.cmake`).
- **Using it:** put the repository under a firmware's `components/` as `meshclient`, beside
  inkwell, inkcell and inkstand, which are components the same way.
- **What it compiles:** every source and the generated protobufs. Its state, megabytes of it, is
  placed in PSRAM when the firmware enables `CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY`.
- **What refuses:** Bluetooth, serial and the resolver have no backend there, and refuse at run
  time.
- **The protobuf generator:** needs a Python with `protobuf` and `grpcio-tools`. Name one with
  `-DMESHCLIENT_NANOPB_PYTHON=...`, for example the `.venv` that `make setup` makes.

`tests/esp-idf/` builds and links the whole client for an ESP32-S3, and CI builds it.

### Seeing a UI change

`make ui-capture` walks the HUD through a scripted sequence of button presses and renders every
frame off-screen — the real navigation model and the real framebuffer renderer, drawing into
memory instead of `/dev/fb0` — so a change is reviewable as a picture with no Brick anywhere
near. A GIF rather than a still, because most UI changes are about a transition:

```bash
make ui-capture ARGS="devtools/ui_capture/scenes/messages.scene -o messages.gif"
make docker-ui-capture ARGS="..."    # on macOS
```

Scene scripts and the command list are in
[`docs/ui.md`](docs/ui.md#looking-at-a-ui-change).

### Deploying to a device

With the Brick on WiFi and the SSH Server pak installed, skip the SD card: set `BRICK_HOST` in
`.brick.env` (copy `.brick.env.example`), then `make brick` (build + push), `make deploy`,
`make deploy-logs`, `make deploy-check`, `make deploy-shot` (a PNG of the device's screen) and
`make deploy-clip` (a GIF of it). One-time setup and troubleshooting are in
[`docs/device.md`](docs/device.md).

## Repository layout

| Path | Contents |
|---|---|
| `src/` | core, event loop, transports, UI, utilities |
| `include/` | public headers, mirroring `src/` (`core/`, `transport/`, `ui/`, `proto/`, `utils/`) |
| `tests/` | unit tests, one binary run via CTest |
| `scripts/` | build/package automation, `docker.sh`, `cross-build.sh`, device deploy, frame encoding |
| `devtools/` | host-only development tools; today the off-screen UI capture harness |
| `docker/` | `Dockerfile` (`dev` and `cross` stages) and the cross toolchain bootstrap |
| `Tools/tg5040/MeshClient.pak/` | pak scaffold: `launch.sh` |
| `proto/meshtastic/`, `third_party/nanopb/` | upstream protobufs and nanopb (submodules); Mbed TLS is inkwell's, nested inside it |
| `docs/` | architecture, transports, UI, CLI, device and release documentation |
| `site/` | the [meshclient.dev](https://meshclient.dev) website (Astro, served by Cloudflare) |

## Documentation

- [`docs/architecture.md`](docs/architecture.md) — how the client is put together and why
- [`docs/transport.md`](docs/transport.md) — BLE and USB serial, including the Brick's USB quirks
- [`docs/ui.md`](docs/ui.md) — UI store, navigation model, framebuffer rendering
- [`docs/i18n.md`](docs/i18n.md) — the string catalog, adding a string, adding a language
- [`docs/mqtt.md`](docs/mqtt.md) — the MQTT client proxy, and the TLS that goes with it
- [`docs/cli.md`](docs/cli.md) — flags, environment variables, on-device controls
- [`docs/device.md`](docs/device.md) — Brick setup and the deploy loop
- [`docs/help.md`](docs/help.md) — the in-client help screen and what a note may say
- [`docs/testing.md`](docs/testing.md) — test categories and filtering
- [`docs/performance.md`](docs/performance.md) — what a press costs and how it was measured
- [`docs/non-bugs.md`](docs/non-bugs.md) — things that look like bugs and are not
- [`docs/releasing.md`](docs/releasing.md) — commit conventions and releases

## Packaging notes

`pak.json` at the repo root is the [NextUI Pak Store](https://github.com/LoveRetro/nextui-pak-store)
listing. Its `version` must match the release tag, so `scripts/release-build.sh` stamps it and
`@semantic-release/git` commits it — **do not bump it by hand**. The same step regenerates the
`changelog` entry for the release from its commit subjects (`scripts/pak-changelog.py`), so that
is not hand-maintained either. Its `screenshots` are the four stills above, rendered off-screen
from the scenes in `devtools/ui_capture/scenes/shots/` by `make screenshots` — the renderer that
ships, at the panel's own 1024x768, so they are the frames the device would draw. Refresh them
after a UI change with that one command rather than by hand; `make deploy-shot` is still there
for a picture of the real panel.

Mozilla's CA roots are compiled into the binary, from `third_party/mozilla-ca/cacert.pem`
([curl.se/ca](https://curl.se/ca/cacert.pem)). The Brick has no system CA store, and a file in the
pak would not be delivered by self-update, so the roots travel with the binary instead. Refresh
them by re-downloading that file, running `scripts/gen-ca-roots.py`, and committing both.

## Contributing

Follow [`AGENTS.md`](AGENTS.md) for code style, testing and pull request expectations. Commits
follow [Conventional Commits](https://www.conventionalcommits.org/) — see
[`docs/releasing.md`](docs/releasing.md).

## License

Released under the terms of the license in [`LICENSE`](LICENSE).
