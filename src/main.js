import * as THREE from 'three';
import { SculptMesh } from './mesh.js';
import { BRUSHES, applyDab, grabStart, grabApply, snakeDab } from './brushes.js';
import { Multires, voxelRemesh } from './topology.js';
import { History } from './history.js';
import { PRIMITIVES, parseOBJ, toOBJ } from './io.js';
import { MATCAPS, makeMatcap } from './matcaps.js';

const $ = (s) => document.querySelector(s);
const $$ = (s) => [...document.querySelectorAll(s)];

// ---------- settings ----------
const S = {
  brush: 'standard', size: 70, intensity: 0.5, focal: 0,
  sub: false, smooth: false, mask: false,
  symX: true, symY: false, symZ: false, radial: 1,
  pSize: true, pInt: true, lazy: 0, spacing: 0.12,
  color: '#b0402a', res: 128, matcap: 0, wire: false, flat: false,
};
const TRANSIENT = ['sub', 'smooth', 'mask'];
try { Object.assign(S, JSON.parse(localStorage.getItem('argile.settings') || '{}')); } catch { /* bad settings: use defaults */ }
for (const k of TRANSIENT) S[k] = false;
const save = () => { try { localStorage.setItem('argile.settings', JSON.stringify(S)); } catch { /* storage blocked: settings just don't persist */ } };

// ---------- scene ----------
const canvas = $('#view');
const renderer = new THREE.WebGLRenderer({ canvas, antialias: true, alpha: true });
renderer.setPixelRatio(Math.min(devicePixelRatio, 2));
const scene = new THREE.Scene();
const camera = new THREE.PerspectiveCamera(30, 1, 0.01, 200);
camera.position.set(0, 0, 4.5);
const target = new THREE.Vector3();

const matcaps = MATCAPS.map((m) => makeMatcap(m));
const material = new THREE.MeshMatcapMaterial({
  matcap: matcaps[S.matcap] || matcaps[0], vertexColors: true,
  polygonOffset: true, polygonOffsetFactor: 1, polygonOffsetUnits: 1,
});
const wireMat = new THREE.MeshBasicMaterial({ color: 0x000000, wireframe: true, transparent: true, opacity: 0.2 });
const obj = new THREE.Mesh(new THREE.BufferGeometry(), material);
const wire = new THREE.Mesh(obj.geometry, wireMat);
obj.frustumCulled = wire.frustumCulled = false; // sculpting outgrows the bounding sphere
scene.add(obj, wire);

const mesh = new SculptMesh();
const multires = new Multires();
mesh.onGeometry = (g) => { obj.geometry = g; wire.geometry = g; };
const history = new History(
  mesh,
  () => ({ mesh: mesh.snapshot(), mr: multires.capture() }),
  (st) => { mesh.restore(st.mesh); multires.restore(st.mr); },
  () => { refreshUI(); needsRender = true; },
);

let needsRender = true;
function resize() {
  renderer.setSize(innerWidth, innerHeight, false);
  camera.aspect = innerWidth / innerHeight;
  camera.updateProjectionMatrix();
  needsRender = true;
}
addEventListener('resize', resize);
resize();

(function frame() {
  requestAnimationFrame(frame);
  if (mesh.flush()) needsRender = true;
  if (needsRender) { renderer.render(scene, camera); needsRender = false; }
})();

// ---------- camera ----------
const _v = new THREE.Vector3(), _v2 = new THREE.Vector3(), _q = new THREE.Quaternion(), _q2 = new THREE.Quaternion();
const viewDir = () => camera.getWorldDirection(new THREE.Vector3());
function worldPerPx(p) {
  const d = camera.getWorldDirection(_v2).dot(_v.copy(p).sub(camera.position));
  return (2 * d * Math.tan(THREE.MathUtils.degToRad(camera.fov / 2))) / canvas.clientHeight;
}
function orbit(dx, dy) {
  const k = 0.006;
  const up = _v.set(0, 1, 0).applyQuaternion(camera.quaternion);
  const right = _v2.set(1, 0, 0).applyQuaternion(camera.quaternion);
  _q.setFromAxisAngle(up, -dx * k).multiply(_q2.setFromAxisAngle(right, -dy * k));
  const off = camera.position.clone().sub(target).applyQuaternion(_q);
  camera.quaternion.premultiply(_q);
  camera.position.copy(target).add(off);
  needsRender = true;
}
function pan(dx, dy) {
  const s = worldPerPx(target);
  const m = new THREE.Vector3(-dx * s, dy * s, 0).applyQuaternion(camera.quaternion);
  camera.position.add(m); target.add(m);
  needsRender = true;
}
function zoom(f) {
  const off = camera.position.clone().sub(target);
  off.setLength(THREE.MathUtils.clamp(off.length() * f, 0.05, 60));
  camera.position.copy(target).add(off);
  needsRender = true;
}
function frameMesh() {
  mesh.geometry.computeBoundingSphere();
  const bs = mesh.geometry.boundingSphere;
  target.copy(bs.center);
  const dist = (bs.radius / Math.sin(THREE.MathUtils.degToRad(camera.fov / 2))) * 1.15;
  camera.position.copy(target).addScaledVector(viewDir(), -dist);
  needsRender = true;
}

// ---------- picking ----------
const raycaster = new THREE.Raycaster(), ndc = new THREE.Vector2();
function rayAt(x, y) {
  const r = canvas.getBoundingClientRect();
  ndc.set(((x - r.left) / r.width) * 2 - 1, -((y - r.top) / r.height) * 2 + 1);
  raycaster.setFromCamera(ndc, camera);
  return raycaster.ray;
}
const pick = (x, y) => mesh.raycast(rayAt(x, y));

// ---------- strokes ----------
const mods = { alt: false, shift: false, ctrl: false };
const paintColor = () => { const c = new THREE.Color(S.color); return [c.r, c.g, c.b]; };
const pressureOf = (e) => (e.pointerType === 'pen' ? Math.max(e.pressure, 0.02) : 1);
const pxRadius = (p) => S.size * (S.pSize ? 0.15 + 0.85 * p : 1);

function effective(e) {
  const pen = e.pointerType === 'pen';
  const eraser = pen && (e.buttons & 32);
  const barrel = pen && (e.buttons & 2);
  let brush = S.brush;
  if (S.mask || mods.ctrl) brush = 'mask';
  else if (S.smooth || mods.shift || eraser) brush = 'smooth';
  const sign = S.sub !== (mods.alt || !!barrel) ? -1 : 1;
  return { brush, sign };
}

function symTransforms() {
  const list = [];
  for (const sx of S.symX ? [1, -1] : [1]) for (const sy of S.symY ? [1, -1] : [1]) for (const sz of S.symZ ? [1, -1] : [1]) {
    const m = new THREE.Matrix4().makeScale(sx, sy, sz);
    for (let r = 0; r < S.radial; r++) list.push(new THREE.Matrix4().makeRotationY((2 * Math.PI * r) / S.radial).multiply(m));
  }
  return list;
}

let stroke = null;

function beginStroke(e, hit) {
  const { brush, sign } = effective(e);
  const p = pressureOf(e);
  history.begin();
  stroke = { id: e.pointerId, brush, sign, T: symTransforms(), x: e.clientX, y: e.clientY, lx: e.clientX, ly: e.clientY, color: paintColor() };
  if (brush === 'move' || brush === 'snake') {
    stroke.R = pxRadius(p) * worldPerPx(hit.point);
    stroke.anchor = hit.point.clone();
    stroke.plane = new THREE.Plane().setFromNormalAndCoplanarPoint(viewDir(), hit.point);
    if (brush === 'move') stroke.grabs = stroke.T.map((M) => grabStart(mesh, hit.point.clone().applyMatrix4(M), stroke.R, S.focal, history.rec));
  } else {
    dab(e.clientX, e.clientY, p);
  }
}

function dab(x, y, p) {
  const hit = pick(x, y);
  if (!hit) return;
  const r = pxRadius(p) * worldPerPx(hit.point);
  const s = S.intensity * (S.pInt ? p : 1);
  const done = [];
  for (const M of stroke.T) {
    const c = hit.point.clone().applyMatrix4(M);
    if (done.some((d) => d.distanceTo(c) < r * 0.25)) continue; // dab on the symmetry plane: apply once
    done.push(c);
    applyDab(mesh, { brush: stroke.brush, c, r, s, sign: stroke.sign, focal: S.focal, color: stroke.color, rec: history.rec, orig: history.orig });
  }
}

const _d = new THREE.Vector3(), _c = new THREE.Vector3(), _hit = new THREE.Vector3();
function strokeTo(x, y, p) {
  const st = stroke;
  if (st.brush === 'move') {
    const q = rayAt(x, y).intersectPlane(st.plane, _hit);
    if (!q) return;
    const delta = q.sub(st.anchor);
    st.T.forEach((M, i) => grabApply(mesh, st.grabs[i], _d.copy(delta).applyMatrix4(M)));
    return;
  }
  if (st.brush === 'snake') {
    const q = rayAt(x, y).intersectPlane(st.plane, _hit);
    if (!q) return;
    const delta = q.clone().sub(st.anchor);
    if (delta.length() < st.R * S.spacing) return;
    for (const M of st.T) snakeDab(mesh, _c.copy(st.anchor).applyMatrix4(M), st.R, S.focal, _d.copy(delta).applyMatrix4(M), history.rec);
    st.anchor.copy(q);
    return;
  }
  let tx = x, ty = y;
  if (S.lazy > 0) {
    const dx = x - st.lx, dy = y - st.ly, d = Math.hypot(dx, dy);
    if (d <= S.lazy) return;
    st.lx += (dx * (d - S.lazy)) / d; st.ly += (dy * (d - S.lazy)) / d;
    tx = st.lx; ty = st.ly;
  }
  const dx = tx - st.x, dy = ty - st.y, dist = Math.hypot(dx, dy);
  const step = Math.max(1.5, pxRadius(p) * S.spacing);
  for (let t = step; t <= dist; t += step) {
    st.x += (dx / dist) * step; st.y += (dy / dist) * step;
    dab(st.x, st.y, p);
  }
}

function endStroke() {
  history.end();
  stroke = null;
  needsRender = true;
}

// ---------- pointer input ----------
const cursor = $('#cursor');
function showCursor(e, p = 1) {
  const r = pxRadius(stroke ? p : 1);
  const mode = S.mask || mods.ctrl ? 'mask' : S.smooth || mods.shift ? 'smooth' : S.sub !== mods.alt ? 'sub' : '';
  cursor.className = mode;
  cursor.style.display = 'block';
  cursor.style.width = cursor.style.height = `${2 * r}px`;
  cursor.style.transform = `translate(${e.clientX - r}px, ${e.clientY - r}px)`;
}

let drag = null;
const touches = new Map();
let tap = null, multi = false;

canvas.addEventListener('pointerdown', (e) => {
  canvas.setPointerCapture(e.pointerId);
  if (e.pointerType === 'touch') { if (!stroke) touchDown(e); return; }
  if (stroke || drag) return;
  if (e.pointerType === 'mouse' && e.button !== 0) {
    drag = { id: e.pointerId, mode: e.button === 1 ? 'pan' : 'orbit', x: e.clientX, y: e.clientY };
    return;
  }
  const hit = pick(e.clientX, e.clientY);
  if (hit) beginStroke(e, hit);
  else drag = { id: e.pointerId, mode: mods.alt ? 'pan' : 'orbit', x: e.clientX, y: e.clientY };
});

canvas.addEventListener('pointermove', (e) => {
  if (e.pointerType === 'touch') { touchMove(e); return; }
  showCursor(e, pressureOf(e));
  if (stroke && e.pointerId === stroke.id) {
    const evs = e.getCoalescedEvents?.() || [];
    for (const ev of evs.length ? evs : [e]) strokeTo(ev.clientX, ev.clientY, pressureOf(ev));
  } else if (drag && e.pointerId === drag.id) {
    const dx = e.clientX - drag.x, dy = e.clientY - drag.y;
    drag.x = e.clientX; drag.y = e.clientY;
    if (drag.mode === 'orbit') orbit(dx, dy); else pan(dx, dy);
  }
});

function pointerEnd(e) {
  if (e.pointerType === 'touch') { touchUp(e); return; }
  if (stroke && e.pointerId === stroke.id) endStroke();
  if (drag && e.pointerId === drag.id) drag = null;
}
canvas.addEventListener('pointerup', pointerEnd);
canvas.addEventListener('pointercancel', pointerEnd);
canvas.addEventListener('pointerleave', (e) => { if (e.pointerType !== 'touch') cursor.style.display = 'none'; });
canvas.addEventListener('wheel', (e) => { e.preventDefault(); zoom(Math.exp(e.deltaY * 0.0015)); }, { passive: false });
document.addEventListener('contextmenu', (e) => e.preventDefault());

// Touch: 1 finger orbit, 2 fingers pan + pinch zoom, 2/3-finger tap undo/redo. Ignored while the pen sculpts.
function touchInfo() {
  let cx = 0, cy = 0;
  for (const t of touches.values()) { cx += t.x; cy += t.y; }
  cx /= touches.size; cy /= touches.size;
  let d = 0;
  for (const t of touches.values()) d += Math.hypot(t.x - cx, t.y - cy);
  return { cx, cy, d: d / touches.size };
}
function touchDown(e) {
  touches.set(e.pointerId, { x: e.clientX, y: e.clientY });
  if (touches.size === 1) tap = { t: performance.now(), max: 1, moved: 0 };
  else if (tap) tap.max = Math.max(tap.max, touches.size);
  if (touches.size > 1) multi = true;
}
function touchMove(e) {
  const t = touches.get(e.pointerId);
  if (!t || stroke) return;
  const a = touchInfo();
  if (tap) tap.moved += Math.hypot(e.clientX - t.x, e.clientY - t.y);
  t.x = e.clientX; t.y = e.clientY;
  const b = touchInfo();
  if (touches.size === 1) { if (!multi) orbit(b.cx - a.cx, b.cy - a.cy); return; }
  pan(b.cx - a.cx, b.cy - a.cy);
  if (a.d > 0 && b.d > 0) zoom(a.d / b.d);
}
function touchUp(e) {
  if (!touches.delete(e.pointerId)) return;
  if (touches.size) return;
  if (tap && performance.now() - tap.t < 350 && tap.moved < 25) {
    if (tap.max === 2) undo();
    else if (tap.max === 3) redo();
  }
  tap = null; multi = false;
}

// ---------- actions ----------
const toastEl = $('#toast');
let toastTimer = 0;
function toast(msg, ms = 1800) {
  toastEl.textContent = msg;
  toastEl.classList.toggle('show', !!msg);
  clearTimeout(toastTimer);
  if (msg && ms) toastTimer = setTimeout(() => toastEl.classList.remove('show'), ms);
}
// Long ops: show a message first so it paints before the main thread blocks.
function busy(label, fn) {
  toast(`${label}…`, 0);
  requestAnimationFrame(() => setTimeout(() => {
    try { fn(); toast(''); } catch (err) { console.error(err); toast(err.message, 4000); }
    refreshUI(); needsRender = true;
  }, 20));
}

function newMesh(data, frame = true) {
  mesh.setData(data.pos, data.index, data.paint || null, data.mask || null);
  multires.reset(mesh);
  if (frame) frameMesh();
  refreshUI();
}

function undo() { if (!stroke && history.undo()) refreshUI(); }
function redo() { if (!stroke && history.redo()) refreshUI(); }

// Whole-mesh mask edit, undoable.
function maskOp(fn) {
  history.begin();
  for (let v = 0; v < mesh.n; v++) history.rec(v);
  fn(mesh.mask);
  for (let v = 0; v < mesh.n; v++) mesh.updateColor(v);
  history.end();
}

// When hosted as a claude.ai artifact, file saves go through its downloads capability.
let downloads = null;
window.claude?.use?.('downloads').then((d) => { downloads = d; }, () => {});

const MAX_TRIS = 4e6; // shortcut: hard cap for tablet memory; raise on desktop GPUs

const actions = {
  undo, redo,
  panel: () => $('#panel').classList.toggle('hidden'),
  frame: frameMesh,
  import: () => $('#file').click(),
  export: async () => {
    const blob = new Blob([toOBJ(mesh)], { type: 'text/plain' });
    if (downloads) {
      // shortcut: the claude.ai artifact host only allows .txt-type saves, not .obj; local/hosted builds save real .obj
      try { await downloads.save({ filename: 'argile.obj.txt', data: blob }); toast('Saved as argile.obj.txt: rename to .obj', 4000); }
      catch (err) { if (err?.code !== 'declined') toast(`Export failed: ${err?.message || err?.code}`, 4000); }
      return;
    }
    const url = URL.createObjectURL(blob);
    const a = Object.assign(document.createElement('a'), { href: url, download: 'argile.obj' });
    a.click();
    setTimeout(() => URL.revokeObjectURL(url), 1000);
  },
  divide: () => {
    if (multires.L !== multires.top) return toast('Go to the highest level first');
    if (mesh.F * 4 > MAX_TRIS) return toast('Mesh too dense to divide again');
    busy('Dividing', () => { history.pushTopo(); multires.divide(mesh); });
  },
  lower: () => { if (multires.L > 0) busy('Lower level', () => { history.pushTopo(); multires.down(mesh); }); },
  higher: () => { if (multires.L < multires.top) busy('Higher level', () => { history.pushTopo(); multires.up(mesh); }); },
  delhigher: () => { if (multires.L < multires.top) { history.pushTopo(); multires.deleteHigher(); refreshUI(); } },
  remesh: () => busy('Remeshing', () => {
    history.pushTopo();
    const r = voxelRemesh({ pos: mesh.pos, index: mesh.index, paint: mesh.paint, mask: mesh.mask, bvh: mesh.bvh }, S.res);
    newMesh(r, false);
  }),
  maskInvert: () => maskOp((m) => { for (let i = 0; i < m.length; i++) m[i] = 1 - m[i]; }),
  maskClear: () => maskOp((m) => m.fill(0)),
  maskBlur: () => maskOp((m) => {
    for (let it = 0; it < 2; it++) {
      const src = m.slice();
      for (let v = 0; v < mesh.n; v++) {
        let s = src[v], c = 1;
        for (let q = mesh.nbStart[v]; q < mesh.nbStart[v + 1]; q++) { s += src[mesh.nbList[q]]; c++; }
        m[v] = s / c;
      }
    }
  }),
  maskSharpen: () => maskOp((m) => { for (let i = 0; i < m.length; i++) m[i] = Math.min(1, Math.max(0, (m[i] - 0.5) * 2 + 0.5)); }),
};

$('#file').addEventListener('change', async (e) => {
  const f = e.target.files[0];
  e.target.value = '';
  if (!f) return;
  const text = await f.text();
  busy('Importing', () => { const d = parseOBJ(text); history.pushTopo(); newMesh(d); });
});

// ---------- UI wiring ----------
const brushBar = $('#brushes');
for (const b of BRUSHES) {
  const el = Object.assign(document.createElement('button'), { textContent: b.name, title: b.key ? `${b.name} (${b.key})` : b.name });
  el.dataset.brush = b.id;
  el.onclick = () => { S.brush = b.id; save(); refreshUI(); };
  brushBar.append(el);
}
for (const name of Object.keys(PRIMITIVES)) {
  const el = Object.assign(document.createElement('button'), { textContent: name });
  el.onclick = () => busy(name, () => { history.pushTopo(); newMesh(PRIMITIVES[name]()); });
  $('#prims').append(el);
}
MATCAPS.forEach((m, i) => {
  const el = Object.assign(document.createElement('button'), { textContent: m.name });
  el.style.backgroundImage = `url(${matcaps[i].userData.url})`;
  el.dataset.matcap = i;
  el.onclick = () => { S.matcap = i; material.matcap = matcaps[i]; save(); refreshUI(); needsRender = true; };
  $('#matcaps').append(el);
});

const fmt = (k, v) => (k === 'size' || k === 'res' || k === 'radial' || k === 'lazy' ? String(v) : (+v).toFixed(2));
for (const input of $$('[data-key]')) {
  const k = input.dataset.key;
  input.value = S[k];
  const out = input.parentElement.querySelector('output');
  const sync = () => {
    S[k] = input.type === 'color' ? input.value : +input.value;
    if (out) out.textContent = fmt(k, S[k]);
    save();
  };
  input.addEventListener('input', sync);
  if (out) out.textContent = fmt(k, S[k]);
}
for (const el of $$('[data-action]')) el.addEventListener('click', () => actions[el.dataset.action]());
for (const el of $$('[data-toggle]')) el.addEventListener('click', () => { S[el.dataset.toggle] = !S[el.dataset.toggle]; save(); applyDisplay(); refreshUI(); });

// Modifier buttons: quick tap latches, press-and-hold is momentary.
for (const el of $$('[data-mod]')) {
  const k = el.dataset.mod;
  let prev = false, downAt = 0;
  el.addEventListener('pointerdown', (e) => { el.setPointerCapture(e.pointerId); prev = S[k]; S[k] = true; downAt = performance.now(); refreshUI(); });
  const up = () => { if (!downAt) return; S[k] = performance.now() - downAt < 250 ? !prev : false; downAt = 0; refreshUI(); };
  el.addEventListener('pointerup', up);
  el.addEventListener('pointercancel', up);
}

function applyDisplay() {
  wire.visible = S.wire;
  if (material.flatShading !== S.flat) { material.flatShading = S.flat; material.needsUpdate = true; }
  needsRender = true;
}

function refreshUI() {
  for (const el of $$('[data-brush]')) el.classList.toggle('on', el.dataset.brush === S.brush);
  for (const el of $$('[data-toggle]')) el.classList.toggle('on', !!S[el.dataset.toggle]);
  for (const el of $$('[data-mod]')) el.classList.toggle('on', !!S[el.dataset.mod]);
  for (const el of $$('[data-matcap]')) el.classList.toggle('on', +el.dataset.matcap === S.matcap);
  $('[data-action=undo]').disabled = !history.undos.length;
  $('[data-action=redo]').disabled = !history.redos.length;
  $('#level').textContent = `${multires.L + 1} / ${multires.levels.length}`;
  $('#stats').textContent = `${mesh.n.toLocaleString()} verts · ${mesh.F.toLocaleString()} tris`;
}

// ---------- keyboard ----------
function setMods(e) { mods.alt = e.altKey; mods.shift = e.shiftKey; mods.ctrl = e.ctrlKey || e.metaKey; }
addEventListener('keydown', (e) => {
  setMods(e);
  if (e.target.tagName === 'INPUT' && e.target.type !== 'range') return;
  const k = e.key.toLowerCase();
  if (mods.ctrl && k === 'z') { e.preventDefault(); e.shiftKey ? redo() : undo(); return; }
  if (mods.ctrl && k === 'y') { e.preventDefault(); redo(); return; }
  if (mods.ctrl && k === 'd') { e.preventDefault(); actions.divide(); return; }
  if (e.altKey) e.preventDefault(); // keep Alt from focusing the browser menu
  if (mods.ctrl) return;
  if (k === '[' || k === ']') { S.size = THREE.MathUtils.clamp(Math.round(S.size * (k === ']' ? 1.15 : 1 / 1.15)), 5, 300); $('[data-key=size]').value = S.size; $('[data-key=size]').dispatchEvent(new Event('input')); }
  else if (k === 'd') (e.shiftKey ? actions.lower : actions.higher)();
  else if (k === 'x') { S.symX = !S.symX; save(); refreshUI(); }
  else if (k === 'w') { S.wire = !S.wire; save(); applyDisplay(); refreshUI(); }
  else if (k === 'f') frameMesh();
  else {
    const b = BRUSHES.find((b) => b.key === k);
    if (b) { S.brush = b.id; save(); refreshUI(); }
  }
});
addEventListener('keyup', (e) => { setMods(e); if (e.key === 'Alt') e.preventDefault(); });
addEventListener('blur', () => { mods.alt = mods.shift = mods.ctrl = false; });

// ---------- start ----------
applyDisplay();
newMesh(PRIMITIVES.Sphere());
if (innerWidth < 900) $('#panel').classList.add('hidden');

// Debug/automation hook (used by tests; harmless in production).
window.argile = { mesh, multires, history, S, camera, actions, pick };
