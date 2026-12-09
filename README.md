# Argile

A digital sculpting app for pen and touch, built for the Surface Pro. **Download 0.0.1: https://sunlayggx.github.io/argile/** See [FEATURES.md](FEATURES.md) for what it covers compared to ZBrush.

There are two front ends:

- **Desktop app (fast, recommended):** `native/app.cpp`. Win32 with a D3D11 viewport, a Direct2D/DirectWrite touch UI, and WM_POINTER input (pen pressure, barrel button, eraser, multi-touch). It builds for **ARM64** (Snapdragon Surface Pro) and x64. It is a single exe with no runtime to install.
- **Web app:** `src/`. three.js plus Pointer Events, runs in Edge or Chrome. Easier to share, but slower (see below).

## Sculpt core

The C++ core is `core/argile.cpp` and the JS core is `src/mesh.js`, `src/brushes.js` and `src/topology.js`. Both use the same design, PBVH-style:

- The mesh is split into BVH leaves of about 256 triangles, and each leaf owns a contiguous range of vertices.
- A brush dab scans the vertex ranges of the leaves it touches.
- Falloff comes from a lookup table indexed by d²/r², so there is no sqrt or pow per vertex.
- Normals, box refits and GPU uploads happen once per frame, and only for leaves that changed. The upload is a few small buffer ranges.
- Large brushes and mesh-wide operations run on all cores (desktop only).

## Performance

These numbers come from `build\x64\argile_test.exe --bench` and `node test/bench.mjs` on the dev workstation. Each stroke is 400 pointer samples with X symmetry and 4 samples per frame. A radius of 0.15 is about a 70 px brush at the default zoom.

| Mesh | Brush | Desktop (C++) per dab | Desktop per-frame update | Web (JS) per dab | Web per-frame flush |
|---|---|---|---|---|---|
| 655k verts | Standard r=0.15 | 33 µs | 0.14 ms | ~370 µs | ~2.0 ms |
| 655k verts | Smooth r=0.15 | 100 µs | 0.17 ms | ~520 µs | ~2.0 ms |
| 2.6M verts | Standard r=0.15 | 175 µs | 0.31 ms | n/a | n/a |

For comparison, the first JS version spent about 1 ms per dab on a 269k mesh, before brush math and an upload that could cover most of the mesh. Expect the Surface Pro to run roughly 2–3× slower than these numbers. The desktop app shows `sculpt N ms/frame` at the bottom of the viewport, so you can see the real cost on the device.

## Build

Desktop needs Visual Studio with C++. ARM64 also needs the "MSVC ARM64 build tools" component.

```bat
build.bat arm64     :: Surface Pro (Snapdragon)  -> build\arm64\Argile.exe
build.bat x64       :: Intel/AMD PCs              -> build\x64\Argile.exe
build\x64\argile_test.exe --bench                 :: core tests + benchmark
```

Installer: needs [Inno Setup 6.3+](https://jrsoftware.org/isinfo.php). Build both apps first. The one setup exe holds both builds and installs the right one for the PC:

```bat
"%LOCALAPPDATA%\Programs\Inno Setup 6\ISCC.exe" native\setup.iss   :: -> build\ArgileSetup-0.0.1.exe
```

Web:

```sh
npm install
npm run dev        # http://localhost:5173, also served on your LAN
npm test           # JS core self-check
node test/bench.mjs
npm run build      # static site in dist/
```

## Install

1. Download `ArgileSetup-0.0.1.exe` from https://sunlayggx.github.io/argile/ (or the GitHub release) and run it.
2. The installer is unsigned, so SmartScreen may warn you. Click *More info → Run anyway*.
3. Follow the wizard: install for you only (no admin) or for all users, then pick the folder, the Start menu folder and whether to add a desktop shortcut. Uninstall from *Settings → Apps*.

Nothing else is needed: no npm, Node or runtime. npm is only for developing the web version.

Windows tip: turn on *Settings → Bluetooth & devices → Pen & Windows Ink → Ignore touch input when I'm using my pen* for palm rejection.

## Controls (both versions)

| Input | Action |
|---|---|
| Pen on model | Sculpt (pressure sets size/intensity) |
| Pen on background | Rotate |
| Pen barrel button | Invert (Sub) |
| Pen eraser end | Smooth |
| 1 finger | Rotate |
| 2 fingers | Pan + pinch zoom |
| 2-finger tap / 3-finger tap | Undo / Redo |
| Sub, Smooth, Mask buttons | Tap to latch, hold for momentary |
| Mouse | Left: sculpt/rotate, right: rotate, middle: pan, wheel: zoom |
| Keys | Alt invert, Shift smooth, Ctrl mask, `[` `]` size, `1`–`9` brushes, X symmetry, W wireframe, F frame, Ctrl+D divide, D / Shift+D level up/down, Ctrl+Z / Ctrl+Y, F11 full screen, F12 screenshot (desktop) |

## Code map

- `core/argile.h`, `core/argile.cpp`: C++ sculpt core (mesh, BVH, brushes, undo, Loop subdivision levels, voxel remesh, OBJ).
- `core/test.cpp`: core tests and benchmark.
- `native/app.cpp`: desktop app. `native/setup.iss`: Inno Setup installer script.
- `native/icon/`: app icon (`icon.svg`, `icon-small.svg` for 32 px and below) and installer art. `python native/icon/make.py` regenerates `argile.ico` and the wizard images; it needs Chrome or Edge and Pillow.
- `src/`: web app and JS core (`mesh.js`, `brushes.js`, `topology.js`, `history.js`, `io.js`, `main.js`).
- `test/selfcheck.mjs`, `test/bench.mjs`: JS tests and benchmark.

## Not done yet

- **WebAssembly build of the C++ core**, so the web version runs at near-desktop speed. It needs a wasm compiler (Zig, Emscripten or wasi-sdk), which isn't installed here.
- **Settings persistence** in the desktop app.

## License

MIT. See [LICENSE](LICENSE).
