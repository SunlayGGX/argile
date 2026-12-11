# Argile

A digital sculpting app for pen and touch, built for the Surface Pro. **Download 0.0.4: https://sunlayggx.github.io/argile/** See [FEATURES.md](FEATURES.md) for what it covers compared to ZBrush.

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
| 655k verts | Standard r=0.15 | 37 µs | 0.19 ms | ~370 µs | ~2.0 ms |
| 655k verts | Smooth r=0.15 | 115 µs | 0.28 ms | ~520 µs | ~2.0 ms |
| 2.6M verts | Standard r=0.15 | 138 µs | 0.40 ms | n/a | n/a |

Dynamic topology rebuilds the mesh on every frame that adds triangles: about 19 ms per frame at 135k triangles and 40 ms at 364k (desktop).

For comparison, the first JS version spent about 1 ms per dab on a 269k mesh, before brush math and an upload that could cover most of the mesh. Expect the Surface Pro to run roughly 2–3× slower than these numbers. The desktop app shows `sculpt N ms/frame` at the bottom of the viewport, so you can see the real cost on the device.

## Build

Desktop needs Visual Studio with C++. ARM64 also needs the "MSVC ARM64 build tools" component.

```bat
build.bat arm64     :: Surface Pro (Snapdragon)  -> build\arm64\Argile.exe
build.bat x64       :: Intel/AMD PCs              -> build\x64\Argile.exe
build\x64\argile_test.exe --bench                 :: core tests + benchmark
```

Installer: needs [Inno Setup 6.3+](https://jrsoftware.org/isinfo.php). Build both apps first. The one setup exe holds both builds and installs the right one for the PC. The version number lives only in `native/version.h` (app, exe properties and installer all read it):

```bat
"%LOCALAPPDATA%\Programs\Inno Setup 6\ISCC.exe" native\setup.iss   :: -> build\ArgileSetup-<version>.exe
build\x64\Argile.exe --shot out.png                                 :: scripted self-test: strokes, layer, alpha, dynamic topology, save/reopen, screenshot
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

1. Download `ArgileSetup-0.0.4.exe` from https://sunlayggx.github.io/argile/ (or the GitHub release) and run it.
2. The installer is unsigned, so SmartScreen may warn you. Click *More info → Run anyway*.
3. Follow the wizard: install for you only (no admin) or for all users, then pick the folder, the Start menu folder, whether to add a desktop shortcut and whether `.argile` files open with Argile. Uninstall from *Settings → Apps*.

Nothing else is needed: no npm, Node or runtime. npm is only for developing the web version.

Windows tip: turn on *Settings → Bluetooth & devices → Pen & Windows Ink → Ignore touch input when I'm using my pen* for palm rejection.

## Desktop app features

- **Projects:** `.argile` files keep everything: subdivision levels, paint, mask and layers. Open, Save, Save As (Ctrl+O, Ctrl+S, Ctrl+Shift+S), drop a file on the window, or double-click it. Argile asks before closing with unsaved changes, autosaves every 2 minutes, and offers to recover the work after a crash. Export OBJ (with vertex colors) or STL for 3D printing.
- **Layers:** sculpt on separate layers, each with a strength slider and a show/hide toggle; merge them when done. Dividing, remeshing or changing level merges them first (undo brings them back).
- **Dynamic topology:** turn it on and the mesh gains triangles where you sculpt. *Edge %* sets the triangle size as a share of the brush. It works on one subdivision level.
- **Gizmo (T):** move, rotate or scale the model with on-screen handles. With a mask, only the unmasked part moves. Shift snaps rotation to 15°.
- **Vertex tool (V):** drag single vertices, with symmetry. The vertex under the pen is highlighted.
- **Alphas:** brush stamps (pores, scales, weave, cracks, square) or your own grayscale image. They face the screen; raise *Spacing* for separate stamps.
- **Reference image:** load a picture behind or in front of the model, with opacity, scale and position. View buttons (Front, Right, Top, and opposites; numpad 1, 3, 7, with Ctrl for the opposite) line the model up with blueprints.
- **Settings** (brush, sizes, toggles, material) are remembered between sessions.
- **Update check:** at startup Argile asks GitHub for the latest release (in the background, no user data sent) and shows a banner with a link to the download page when a newer version exists. *Check now* and an on/off toggle are under **Updates** in the panel. Nothing is downloaded or installed automatically.

The web version has the core brushes, masking, paint, subdivision and remesh, but not these.

## Controls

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
| Desktop only | V vertex tool, G move brush, T gizmo, numpad 1 / 3 / 7 views, Ctrl+S save, Ctrl+Shift+S save as, Ctrl+O open, wheel over the panel scrolls it |

## Code map

- `core/argile.h`, `core/argile.cpp`: C++ sculpt core (mesh, BVH, brushes, undo, Loop subdivision levels, voxel remesh, layers, dynamic topology, transform, alphas, OBJ/STL/project files).
- `core/test.cpp`: core tests and benchmark.
- `native/app.cpp`: desktop app. `native/setup.iss`: Inno Setup installer script. `native/version.h`: the version number.
- `native/icon/`: app icon (`icon.svg`, `icon-small.svg` for 32 px and below) and installer art. `python native/icon/make.py` regenerates `argile.ico` and the wizard images; it needs Chrome or Edge and Pillow.
- `src/`: web app and JS core (`mesh.js`, `brushes.js`, `topology.js`, `history.js`, `io.js`, `main.js`).
- `test/selfcheck.mjs`, `test/bench.mjs`: JS tests and benchmark.

## Not done yet

- **WebAssembly build of the C++ core**, so the web version runs at near-desktop speed. It needs a wasm compiler (Zig, Emscripten or wasi-sdk), which isn't installed here.
- **The new desktop features in the web version** (layers, dynamic topology, gizmo, vertex tool, alphas, reference image, project files).
- **Dynamic topology that also coarsens:** triangles only get split, never collapsed. Smooth or Voxel Remesh to even them out.
- **Stencils** (screen-space masks) and a *drag rectangle* stroke for alphas.
- **Orthographic camera** for exact blueprint matching (the view is always perspective, 30° field of view).
- **Gizmo by touch:** the gizmo handles answer to pen and mouse; fingers navigate.

## License

MIT. See [LICENSE](LICENSE).
