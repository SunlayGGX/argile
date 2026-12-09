// Node self-check for the sculpt core: node test/selfcheck.mjs
import assert from 'node:assert/strict';
import * as THREE from 'three';
import { SculptMesh, buildAdjacency } from '../src/mesh.js';
import { applyDab, grabStart, grabApply } from '../src/brushes.js';
import { loopSubdivide, Multires, voxelRemesh } from '../src/topology.js';
import { History } from '../src/history.js';
import { PRIMITIVES, parseOBJ, toOBJ } from '../src/io.js';

const t0 = performance.now();
const edges = (n, index) => buildAdjacency(n, index).nbList.length / 2;
const radiusStats = (pos) => {
  let mn = Infinity, mx = 0;
  for (let i = 0; i < pos.length; i += 3) { const r = Math.hypot(pos[i], pos[i + 1], pos[i + 2]); mn = Math.min(mn, r); mx = Math.max(mx, r); }
  return [mn, mx];
};

// Primitive sphere is closed genus 0.
const s = PRIMITIVES.Sphere();
const V = s.pos.length / 3, F = s.index.length / 3;
assert.equal(V - edges(V, s.index) + F, 2, 'sphere Euler characteristic');

// Loop subdivision: V' = V + E, F' = 4F, stays closed, stays near the sphere.
const sub = loopSubdivide(s.pos, s.index);
assert.equal(sub.pos.length / 3, V + edges(V, s.index));
assert.equal(sub.index.length, s.index.length * 4);
assert.equal(sub.pos.length / 3 - edges(sub.pos.length / 3, sub.index) + sub.index.length / 3, 2);
const [smin, smax] = radiusStats(sub.pos);
assert.ok(smin > 0.99 && smax < 1.001, `subdivided radius ${smin}..${smax}`);

// Mesh + brushes + undo.
const mesh = new SculptMesh();
mesh.setData(s.pos.slice(), s.index.slice());
const mr = new Multires(); mr.reset(mesh);
const hist = new History(mesh, () => ({ mesh: mesh.snapshot(), mr: mr.capture() }), (st) => { mesh.restore(st.mesh); mr.restore(st.mr); });
const ray = new THREE.Ray(new THREE.Vector3(0, 0, 5), new THREE.Vector3(0, 0, -1));
const hit = mesh.raycast(ray);
assert.ok(hit && Math.abs(hit.point.z - 1) < 0.01, 'raycast hits sphere front');
const before = mesh.pos.slice();
hist.begin();
for (const brush of ['standard', 'clay', 'claybuildup', 'inflate', 'layer', 'crease', 'pinch', 'flatten', 'polish', 'smooth', 'mask', 'paint'])
  applyDab(mesh, { brush, c: hit.point, r: 0.3, s: 0.8, sign: 1, focal: 0, color: [1, 0, 0], rec: hist.rec, orig: hist.orig });
hist.end();
assert.ok(mesh.mask.some((m) => m > 0), 'mask brush masks');
assert.ok(mesh.paint.some((c) => c < 1), 'paint brush paints');
mesh.mask.fill(0);
hist.begin();
applyDab(mesh, { brush: 'standard', c: hit.point, r: 0.3, s: 1, sign: 1, focal: 0, color: [1, 1, 1], rec: hist.rec, orig: hist.orig });
hist.end();
let moved = 0;
for (let i = 0; i < before.length; i++) moved = Math.max(moved, Math.abs(mesh.pos[i] - before[i]));
assert.ok(moved > 0.001, 'brushes deform');
mesh.flush(); // once per frame in the app: normals + BVH refit
assert.ok(mesh.raycast(ray).point.z > 1, 'bump raised under ray');
hist.undo(); hist.undo();
for (let i = 0; i < before.length; i++) assert.ok(Math.abs(mesh.pos[i] - before[i]) < 1e-6, 'undo restores');
hist.redo();
assert.ok(mesh.raycast(ray).point.z > 1, 'redo reapplies');

// Move brush.
hist.begin();
const g = grabStart(mesh, hit.point, 0.3, 0, hist.rec);
grabApply(mesh, g, new THREE.Vector3(0, 0, 0.5));
hist.end();
mesh.flush();
assert.ok(mesh.raycast(ray).point.z > 1.4, 'move pulls');

// Multires: divide, edit high, down, edit low, up keeps high detail on top of low edit.
hist.pushTopo();
mr.divide(mesh);
const highN = mesh.n;
hist.begin();
applyDab(mesh, { brush: 'standard', c: new THREE.Vector3(1, 0, 0), r: 0.1, s: 1, sign: 1, focal: 0, color: [1, 1, 1], rec: hist.rec, orig: hist.orig });
hist.end();
mesh.flush();
const high = mesh.canon(mesh.pos, 3); // vertex order may change between builds: compare canonical
mr.down(mesh);
assert.equal(mesh.n, V);
mr.up(mesh);
assert.equal(mesh.n, highN);
let err = 0;
const after = mesh.canon(mesh.pos, 3);
for (let i = 0; i < high.length; i++) err = Math.max(err, Math.abs(after[i] - high[i]));
assert.ok(err < 1e-4, `multires round trip err ${err}`);
hist.undo(); hist.undo();
assert.equal(mesh.n, V, 'undo topology');

// Voxel remesh of a sphere stays a sphere.
const rm = voxelRemesh({ ...mesh.snapshot(), bvh: mesh.bvh }, 64);
const [rmin, rmax] = radiusStats(rm.pos);
assert.ok(rm.index.length > 1000, 'remesh produced faces');
assert.ok(rmin > 0.9 && rmax < 1.6, `remesh radius ${rmin}..${rmax}`);
const rn = rm.pos.length / 3, re = edges(rn, rm.index);
assert.ok(Math.abs(rn - re + rm.index.length / 3 - 2) <= 4, 'remesh nearly closed genus 0');

// OBJ round trip.
mesh.paint[0] = 0.2; mesh.paint[1] = 0.5; mesh.paint[2] = 0.9;
const back = parseOBJ(toOBJ(mesh));
assert.equal(back.index.length, mesh.index.length);
assert.equal(back.pos.length, mesh.pos.length);
let colorFound = false; // welding reorders vertices, so search by value
for (let i = 0; back.paint && i < back.paint.length; i += 3)
  if (Math.abs(back.paint[i] - 0.2) < 1e-3 && Math.abs(back.paint[i + 1] - 0.5) < 1e-3 && Math.abs(back.paint[i + 2] - 0.9) < 1e-3) colorFound = true;
assert.ok(colorFound, 'OBJ color round trip');

console.log(`selfcheck ok (${(performance.now() - t0).toFixed(0)} ms): sphere ${V}v, L1 ${highN}v, remesh ${rn}v`);
