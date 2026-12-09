# Feature research: ZBrush (Maxon) vs. Argile

ZBrush still ships. Maxon releases it as **ZBrush 2026.x** on desktop and **ZBrush for iPad**, which is the touch and pencil version. Recent releases added Python scripting (2026.0), a Retopo brush plus edge-loop and inset tools (2026.1), and native Windows-on-ARM support (2026.2). That last one matters for Snapdragon Surface Pros. The iPad edition shows what a touch-first workflow looks like: pencil on the model sculpts, pencil on the background orbits, there are on-screen modifier buttons and finger gestures for undo/redo, and a customizable brush toolbar.

Sources: [Maxon What's New](https://help.maxon.net/zbr/en-us/Content/html/features/whats-new-in-zbrush/zbrush-whats-new.html), [CG Channel 2026.1](https://www.cgchannel.com/2025/12/maxon-releases-zbrush-2026-1-and-zbrush-for-ipad-2026-1/), [CG Channel 2026.2](https://www.cgchannel.com/2026/04/maxon-releases-zbrush-2026-2-and-zbrush-for-ipad-2026-2/), [ZBrush for iPad pencil controls](https://help.maxon.net/zbp/en-us/Content/html/3_interface-and-gestures_apple-pencil-controls.html).

Argile is an original app that covers the core sculpting loop. Below is the feature map. "Yes" means it is built in Argile; "No" means it is not built yet.

| Area | ZBrush feature | Argile |
|---|---|---|
| Brushes | Standard, Clay, ClayBuildup, Dam_Standard, Inflate, Pinch, Flatten, hPolish/Trim, Layer, Smooth, Move, Snake Hook | Yes: Standard, Clay, Clay Build, Crease, Inflate, Pinch, Flatten, Polish, Layer, Smooth, Move, Snake Hook |
| Brush settings | Draw Size, Z Intensity, Focal Shift, ZAdd/ZSub, Lazy Mouse, stroke spacing | Yes: Size, Intensity, Focal, Add/Sub, Lazy, Spacing |
| Pen | Pressure to size/intensity | Yes: both toggles. Barrel button inverts; eraser end smooths |
| Modifiers | Alt (sub), Shift (smooth), Ctrl (mask) | Yes, as keys and as on-screen buttons (tap to latch, hold for momentary) |
| Navigation | Free rotate, pan, zoom, frame | Yes: pen/mouse on background, 1-finger orbit, 2-finger pan/pinch, F to frame |
| Gestures (iPad) | 2-finger tap undo, 3-finger tap redo | Yes |
| Symmetry | X/Y/Z mirror, radial | Yes: X/Y/Z plus radial around Y |
| Masking | Mask brush, invert, clear, blur, sharpen | Yes |
| Polypaint | Vertex color painting | Yes: Paint brush, color picker, OBJ vertex-color export |
| Subdivision | Divide, step levels up/down, keep detail across levels, Del Higher | Yes: Loop subdivision, tangent-space detail between levels |
| DynaMesh | Voxel remesh to even topology | Yes: Voxel Remesh (resolution slider; projects back onto the old surface, carries paint and mask) |
| Materials | MatCaps, flat shading, wireframe (PolyFrame) | Yes: 6 procedural matcaps, Flat, Wireframe |
| Undo | Undo history | Yes: 60 steps, within a 1 GB memory budget |
| Import/Export | OBJ, GoZ, FBX, etc. | OBJ (with vertex colors) and STL export (desktop) |
| Project files | ZPR / ZTL, autosave | Yes (desktop): `.argile` with levels, paint, mask and layers; autosave and crash recovery |
| Primitives | Sphere, cube, cylinder, torus, plane | Yes |
| SubTools | Multiple objects, merge, split, append | No |
| Polygroups | Group-by, visibility by group | No |
| Sculptris Pro | Dynamic tessellation while sculpting | Partly (desktop): Dynamic topology splits triangles under the brush; it does not collapse them |
| ZRemesher / Retopo brush | Quad retopology | No |
| ZModeler | Poly modeling (extrude, inset, edge loops) | No |
| ZSpheres | Armature-based base meshes | No |
| Alphas / Stencils | Textured brush stamps | Alphas yes (desktop): 5 built in plus your own image. Stencils no |
| Gizmo / Transpose | Move, rotate, scale tools | Yes (desktop): gizmo moves, rotates and scales the unmasked part |
| Live Boolean | Boolean preview and merge | No |
| Layers / Morph targets | Sculpt layers, morph brush | Layers yes (desktop), with strength and visibility. Morph brush no |
| Point editing | Move single points (ZModeler) | Yes (desktop): Vertex tool |
| Image planes | Reference images, Spotlight | Yes (desktop): one reference image, behind or in front, plus view presets |
| UV Master / textures | UV unwrap, map baking | No |
| BPR render | Shadows, AO, render passes | No (matcap viewport only) |
| Scripting | ZScript, Python | No |
| 3D print hub, Decimation Master | Print export, decimation | No |
