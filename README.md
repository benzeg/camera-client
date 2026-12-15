# camera-client

Live telescope viewing for a remote rig driven by [INDI](https://github.com/indilib/indi).

**Status: design in progress — no code has been changed yet.** This document records
the diagnosis of the original WASM client, the measurements behind it, and the target
architecture. It is meant to be reviewed before any refactor starts.

---

## Background

The original version of this project was a **WebAssembly build of an INDI client**:
`libindeclient` + `OpenCV` compiled to wasm, bridged to Svelte through
`emscripten`'s `webidl_binder`, so that the browser could talk to an INDI server
directly and decode camera frames in C++.

It worked — `Client.cpp` connects to a device, exposes camera controls, and renders a
live stream — but the image path was slow enough to be unusable, and the architecture
does not survive two requirements that emerged later:

1. **The browser is remote, over the internet** (not on the telescope's LAN).
2. **The machine at the scope is a Raspberry Pi 5.**

Both are addressed below.

---

## Why the WASM client is being replaced

The browser cannot open a raw TCP socket, which is the sole reason this project needed
`-pthread`, `MAIN_THREAD_EM_ASM`, `SharedArrayBuffer` (and therefore the COOP/COEP
headers in `util/staticserver.sh`), the webidl glue, and 80 MiB of
`-sINITIAL_MEMORY`. None of that complexity is inherent to the problem.

Three problems that WASM cannot solve:

| Problem | Why the WASM client can't fix it |
|---|---|
| **Bandwidth** | Raw Bayer to the browser is 220–270 Mbps (measured below). Remote viewing has 10–40 Mbps of upstream at best. Off by ~100×. |
| **Multiple cameras** | The wasm client is a singleton (`window.client`, one `Client*` from the IDL glue). `index0.html` (commit `4698aaf`) embeds *two iframes of the whole app* to work around this — two 80 MiB heaps, two sockets, no shared state. |
| **Phone CPU** | A phone is the target client (`touch-action: manipulation`, `user-scalable=no`, `navigator.vibrate`, bottom drawer). It's the worst possible host for per-frame scalar pixel work. |

What WASM did buy is `libindi`'s property state machine. That is a few hundred lines of
XML-over-TCP handling — cheaper to reimplement than to keep the build.

**The client code itself is fine and should be kept.** Run `Client.cpp` natively on the
Pi, where it just calls `connect()` to `localhost:7624` as the existing desktop
`main()` already does, and every wasm-specific construct disappears.

---

## Diagnosis: why image decoding was slow

### What the code does per frame

`Client::onBlobUpdated` (`Client.cpp:358`) runs, for every single frame:

```
INDI TCP (base64 blob in XML)
  → zlib inflate            (.stream.z only)
  → cv::cvtColor(COLOR_BayerGB2RGBA)   full resolution, scalar
  → MAIN_THREAD_EM_ASM                 synchronous hop to the main thread
  → HEAPU8.slice()                     fresh JS allocation
  → new ImageData → putImageData
```

### Measured costs

Measured on a 2-core x86-64 VM (Intel Ultra 5 125U) with `bench/decode_bench.cpp`,
which reimplements the same Malvar 5×5 demosaic (OpenCV's
`demosaicing_CFA_Bayer_Malvar2004_CN` algorithm, scalar) plus real `zlib`. It is **not** a
byte-exact copy of OpenCV, so treat the demosaic figures as representative of the
algorithm's op count, not as an OpenCV benchmark. Reproduce with `bench/run_bench.sh`.

**680×680 (0.46 MP) — the ROI hardcoded in `Client.cpp`'s `main()`**

| Stage | `-O0` (project's flags) | `-O2` |
|---|---|---|
| Bayer→RGBA demosaic | **14.4 ms** | **2.1 ms** |
| zlib inflate | 2.1 ms | 2.1 ms |
| JS-side 4-channel copy | 0.06 ms | 0.06 ms |
| **per frame** | **16.6 ms (60 fps)** | **4.3 ms (232 fps)** |

**1936×1096 (2.12 MP) — full IMX290**

| Stage | `-O0` | `-O2` |
|---|---|---|
| Bayer→RGBA demosaic | **64.3 ms** | **9.9 ms** |
| zlib inflate | 9.8 ms | 9.8 ms |
| JS-side 4-channel copy | 0.72 ms | 0.67 ms |
| **per frame** | **75 ms (13 fps)** | **20.4 ms (49 fps)** |

Also measured: base64 decode (INDI wraps every BLOB in base64) is 0.4 ms at 680² and
1.8 ms at full res when optimized — real but not dominant. A no-debayer path
(Bayer→RGBA expand) costs 0.19 ms at 680², ~11× cheaper than the demosaic.

### Root causes

**1. The build was unoptimized — a measured 6.6–7× penalty.**

`CMakeLists.txt` sets `-g -O0` on both the library and the executable, including the
link flags. On the demosaic hot loop that is the difference between 30.3 ns/px and
4.6 ns/px. Separately: `libopencv_*.a` was dropped into the emscripten sysroot by hand,
and a CMake build without `CMAKE_BUILD_TYPE=Release` emits *no* `-O` flag at all —
effectively `-O0` — so `cvtColor` itself may have been running unoptimized too. **This
single item plausibly accounts for most of the perceived slowness.**

**2. Full-resolution debayer for a live preview.**

The preview needs a fraction of those pixels, and the demosaic runs at full ROI
resolution on every frame. A no-debayer path is ~11× cheaper (0.19 ms vs 2.11 ms at
680²), and 2×2 binning to half-resolution is both cheap *and* free of interpolation
artifacts. KStars/Ekos does not debayer live view either — it debayers on capture.

**3. Compression cost more than it saved.**

`.stream.z` gave only **1.47×** byte reduction on a realistic sky frame, and **1.00×**
on noisy data — zlib cannot compress sensor noise. Meanwhile it cost 2.1 ms/frame at
680² and 9.8 ms at full res *on the measured machine*. On a Pi 5 (slower per core, and
compress costs ~2–4× what inflate does) this was likely the dominant throttle — and it
is paid on the **server**, so it delays frame *delivery*, not just decode. Since the
camera→host USB link is upstream of the compressor, compression cannot raise the frame
rate either.

### What it was not

- **Not the JS copy.** 0.06 ms at 680², 0.72 ms at full res. Ruled out.
- **Not the Bayer→RGBA expansion.** Measured at 0.5–1.6 ns/px. The 4-channel output the
  canvas needs is not the problem.
- **Not the sensor.** The IMX290 does 135 fps.

### Two structural problems that made it feel worse than the fps number

- **Synchronous main-thread hop.** `MAIN_THREAD_EM_ASM` parks the INDI thread until the
  main thread finishes rendering. While that happens the socket isn't being read.
- **No frame dropping.** Frames queue when processing can't keep up, so end-to-end
  latency grows without bound. This reads as "getting slower and slower" rather than as
  a low frame rate, and is probably what "slow to decode" actually felt like.

### The real camera ceiling

SVBONY SV305 = Sony IMX290 over **USB 2.0** (~35 MB/s practical):

| mode | bytes/frame | ceiling |
|---|---|---|
| 1936×1096 raw | 2.12 MB | **~15–17 fps** (USB-bound) |
| 680×680 raw | 0.46 MB | ~60 fps |
| 320×240 raw | 77 KB | ~130 fps (sensor-bound) |

So the hardware limit is real but it sits around 16 fps at full resolution. The
unoptimized pipeline managed **13 fps natively** — slower than the camera, before any
wasm penalty. The single-digit frame rates were self-inflicted.

---

## Target architecture

```
┌──────────────────────────────────────┐        ┌────────────────────────────┐
│ Raspberry Pi 5 @ scope               │        │ Browser (phone / laptop)   │
│                                      │        │                            │
│  sv305 driver ─┐                     │  HTTPS │  Svelte UI                 │
│  focuser      ─┼─► indiserver :7624  │   WSS  │   <img>  or  <canvas>      │
│  (INDI)        │   localhost only    │◄──────►│   WebCodecs VideoDecoder   │
│                │                     │        │   REST for controls        │
│                ▼  INDI TCP           │        │                            │
│  camera-client service (C++)         │        └────────────────────────────┘
│   • Client.cpp INDI client           │                  ▲
│   • latest-frame-only sink           │        Tailscale / WireGuard /
│   • ROI + encode (ffmpeg/x264)       │        Cloudflare Tunnel
│   • HTTP + WSS on :8080              │
└──────────────────────────────────────┘
```

### Design rules

1. **Encode on the Pi, never send raw frames off-box.** This is forced by bandwidth,
   not preference.
2. **Latest frame only, everywhere.** The frame sink keeps one frame; if a new one
   arrives before the old one is sent, discard the old one. This makes latency
   structurally bounded and is the real fix for the original symptom.
3. **No debayer for preview.** Send raw Bayer as **4:0:0 grayscale** to x264 (zero pixel
   preparation, no chroma encode), or 2×2 bin to half-res grey. Debayer only for stills
   or a "color" toggle.
4. **ROI at the sensor.** `CCD_FRAME` down to 960×540 cuts USB traffic from 2.12 MB to
   0.52 MB per frame and the Pi never touches the discarded pixels. Cheapest lever
   available. **x/y/width/height must be even**, or the CFA phase shifts and the
   hardcoded `COLOR_BayerGB2RGBA` yields inverted colors. `ROIControl.svelte` currently
   accepts any integer.
5. **`CCD_COMPRESSION=DISABLED`.** See root cause 3 — it costs the server CPU and cannot
   raise the frame rate.
6. **Delete OpenCV from the client.** It is the bulk of the binary for one function that
   a 30-line loop replaces.

### Security

**INDI has no authentication.** Exposing port 7624 — or a raw `websockify` bridge — to
the internet lets anyone drive the mount and camera. `util/staticserver.sh` currently
listens on `0.0.0.0:443` with `Access-Control-Allow-Origin: *`; that must not be the
remote exposure model.

Put the whole thing behind **Tailscale** (WireGuard + stable addressing + MagicDNS, least
effort) or a Cloudflare Tunnel, and bind the service to the tailnet interface only.

---

## Pi 5 budget

Raspberry Pi 5 (**BCM2712**) has **no hardware H.264 encoder** — per Raspberry Pi's
whitepaper RP-010033-WP-1, "all encoding is done through the software." Its own headline
result is 1080p30 real time, but that paper normalizes CPU as a percentage of a *single
core* and 1080p lands above 100%; third-party tests report ~24 fps at 1080p using ~80% of
all four cores.

Since the same four cores must also run `indiserver`, the SV305 driver, base64, and
networking:

| target | encode cost | verdict |
|---|---|---|
| 960×540 @ 30 | < 1 core | comfortable |
| 720p @ 30 | ~1–1.5 cores | **recommended target** |
| 1080p @ 30 | ~3+ cores | leaves nothing for the driver |

Combined with 4:0:0 grayscale (no chroma work) and a reduced sensor ROI, this leaves
headroom. Two operational constraints: **Pi 5 throttles without cooling** — sustained
encode needs a heatsink and fan, plus the 5V/5A supply.

Upstream bandwidth remains the hard ceiling. Design to **1.5–2.5 Mbps**, which means a
real video codec is required; per-frame JPEG at ~300 KB × 15 fps is ~36 Mbps and is only
viable on a LAN.

**Two cameras:** `DEVICE_DATA` declares two SV305s. Both at full res is 2 × 34 MB/s
against a ~35–40 MB/s shared USB 2.0 bus. ROI on both (960×540 ≈ 15 MB/s combined) makes
it work.

### RAM tiers

All Pi 5 variants share the same BCM2712 (4× Cortex-A76 @ 2.4 GHz) and the same
no-hardware-H.264-encoder constraint, so the CPU budget above is identical across every
tier. The only difference is LPDDR4X RAM, and it is not upgradeable. The 1GB and 2GB
boards use the cost-reduced `BCM2712D0` stepping — same features, marginally cooler,
not a slower CPU.

Estimated memory footprint of the planned stack — single camera, Pi OS **Lite** 64-bit,
headless (no OpenCV after Phase 1, no browser on the Pi):

| Process | RAM (est.) |
|---|---|
| Pi OS Lite + systemd/journald | 150–250 MB |
| `indiserver` + sv305 driver | 10–30 MB |
| `camera-client` service + frame buffers | 10–20 MB |
| `ffmpeg` / libx264 subprocess (720p, ultrafast, zerolatency) | 40–80 MB |
| Tailscale + sshd | 50–100 MB |
| **Total** | **~300–500 MB** |

The 1GB board technically fits this with ~500 MB headroom, but it is not the tier to
buy:

- **No margin for Phase 3.** Two cameras mean two INDI drivers plus two
  streams/encoders, roughly doubling the working set.
- **Pi OS Desktop does not fit comfortably** (~400–600 MB on its own). 1GB is
  Lite-only.
- **Swapping defeats the design.** Memory pressure → SD-card swap or zram thrash →
  latency spikes, reintroducing the exact symptom design rule 2 exists to kill.
- **x264 memory is settings-sensitive.** Lookahead presets, 1080p, or more threads
  grow it quickly; 1GB leaves no room to tune.
- **The price delta is small and RAM cannot be upgraded later.** The 1GB SKU exists
  because of 2025–26 memory-price pressure; 2GB and 4GB are the boards with room for
  the roadmap.

| Tier | Verdict |
|---|---|
| 1GB | Works headless, single camera, 960×540–720p. Buy only if already owned or deeply discounted; add `zram-tools` if used. |
| **2GB** | **Minimum to buy new.** Covers Lite today and two cameras later. |
| **4GB** | **Recommended.** Room for a desktop, on-device builds, two cameras, encoder tuning. |
| 8 / 16GB | Unnecessary for this workload. |

Spend the difference on the constraints the CPU budget actually depends on — **heatsink
+ fan** (Pi 5 throttles without one) and the **5V/5A supply** — since no RAM tier changes
the encode headroom. The memory figures above are estimates; Phase 0 should record
actual RSS on the Pi to confirm them.

---

## Phased plan

Each phase has a "done when" that is measurable, so regressions are visible.

**Phase 0 — measure (~half a day, on the Pi).**
- `top`/`mpstat` during streaming: which process pegs a core, and how many cores.
- Set `CCD_COMPRESSION=DISABLED`, re-measure frame delivery. *Done when* we know whether
  compression was the original throttle.
- Record real **upload** Mbps. This sets the video bitrate budget.
- Add per-frame instrumentation to the service: `(seq, bytes, t_received, t_encoded,
  t_sent)`. *Done when* end-to-end latency is a number, and stays flat over 10 minutes.
  There is currently no instrumentation anywhere in the pipeline, which is exactly why
  the original cause was ambiguous.

**Phase 1 — relay a working stream, delete the wasm build.**
- Run `Client` natively on the Pi (the desktop `main()` already does this).
- `CCD_STREAM_ENCODER=MJPEG`, compression off, ROI at 960×540.
- Add `cpp-httplib`: `GET /stream.mjpg` (`multipart/x-mixed-replace`),
  `POST /updateControl` (already called by `MotorControl.svelte`/`ZoomControl.svelte`),
  static file serving.
- `Image.svelte` becomes `<img src="/stream.mjpg">`; the browser handles pacing, decode,
  and frame dropping natively.
- Delete `Client_wasm.idl`, the webidl glue target, the emscripten branch of
  `CMakeLists.txt`, and the COOP/COEP headers.

*Done when* a remote browser shows a live picture, and the CPU cost is known. This phase
is expected to be **less** code than currently exists.

**Phase 2 — make it viable over the internet.**
- x264 via an `ffmpeg` subprocess: `-preset ultrafast -tune zerolatency`, 4:0:0,
  720p or 960×540. Frames are piped in as `-f rawvideo -pix_fmt gray`, i.e. the raw Bayer
  mosaic with no conversion — see design rule 3.
- Deliver over WSS to the browser's `VideoDecoder` (WebCodecs), or WebRTC if congestion
  control on a lossy link becomes necessary.
- Server-side black point + auto-stretch so the phone never deals with 16-bit data.
- Make bitrate/quality a UI setting (cellular vs broadband).
- *Done when* a phone on cellular sustains a usable, bounded-latency stream.

**Phase 3 — controls and multi-device.**
- Focuser/zoom through the `/updateControl` endpoint that already exists in the UI.
- Multi-camera as multiple INDI devices in one process, replacing the two-iframe hack.

---

## Known defects to fix during Phase 1

Found while reading the current tree; none affect the architecture, all need fixing:

- `Image.svelte:44` — `<canvas id="canvas">` is **commented out**, but `renderImage()`
  (through `MAIN_THREAD_EM_ASM` → `updateImage`) and `onMount()` both require it. The
  debayer display path cannot work in the committed tree at all.
- `Image.svelte:29` — `new ImageData(fileBody, width)` throws `RangeError` whenever the
  `roi` store width differs from the actual frame width.
- `Client.cpp:410`, `Client.cpp:446` — `output.clone().data` is a dangling pointer when
  the Mat is not continuous (temporary destroyed at end of expression). Latent UB.
- `Image.svelte:35-39` — a new object URL per frame, revoked 250 ms later, racing the
  JPEG decode; plus no frame dropping.
- `CMakeLists.txt` — hardcoded `/home/desktop-ubu/dev/emsdk/...` paths make the wasm
  build non-reproducible on any other machine; `if (true)` leaves the native branch as
  dead code.
- `util/staticserver.sh` — `0.0.0.0:443` with `Access-Control-Allow-Origin: *`.

---

## Decisions

- **Pi 5 RAM tier: 2GB minimum, 4GB recommended; 1GB not chosen.** Every tier has the
  same CPU and encode budget, so the choice is purely whether the stack and the Phase 3
  two-camera case fit with headroom. Reasoning and the memory budget are in the Pi 5
  budget section.
- **Encoder packaging: an `ffmpeg` subprocess, with frames piped to its stdin.** Chosen
  for implementation speed, and so encode parameters can be tuned without recompiling.
  This is a *packaging* decision, not a codec one — ffmpeg's `libx264` encoder is the
  same library either way.
- **Linking `libx264` directly into the service is the considered alternative, deferred
  — not rejected.** It removes one process and one buffer copy (raw Bayer is currently
  written into the subprocess's stdin). Because the codec and parameters are identical,
  switching later is a plumbing change confined to the frame sink. Revisit it if Phase 0
  telemetry shows the pipe copy or process supervision is material on the Pi 5, or if the
  service should not depend on an `ffmpeg` binary being installed.

## Open questions

- Transport for Phase 2: H.264 over WSS + WebCodecs (simpler, no signalling) vs WebRTC
  (better on lossy links, needs STUN/TURN).
- Telemetry/uptime: does the service need to restart `indiserver`, or is it managed
  independently (`systemd`)?
- Does the service own the two-camera case, or is one instance per camera simpler?

---

## Appendix: reproducing the measurements

```sh
cd bench && ./run_bench.sh
```

Needs `g++` and `python3` (stdlib only), and **no zlib `-dev` package** — the harness
declares `uncompress()` itself and links whatever `libz` is present. Generated frames and
binaries are gitignored.

`decode_bench.cpp` is built once at `-O0` and once at `-O2`; that pairing is the
substantive result, since it quantifies the flag penalty on the demosaic hot loop
(30.3 → 4.6 ns/px). It times, at a given frame size, the best of 15–20 runs after a warmup
pass:

- a scalar Malvar 5×5 demosaic, written to 3-channel and to 4-channel output
- an RGB→RGBA expansion pass, and a 1-channel Bayer→RGBA expand (the no-debayer path)
- `memcpy` of a 1-channel and a 4-channel buffer, standing in for `HEAPU8.slice()`
- real `zlib` `uncompress()` on frames compressed at level 6

`b64bench.cpp` measures base64-decode throughput — the first cost every received frame
pays, since INDI embeds each BLOB as base64 inside XML.

Test frames are synthesised by the script: a starfield over a noisy sky background (which
compresses at ~1.47×) and pure noise (which compresses at ~1.00×, as sensor noise does).
