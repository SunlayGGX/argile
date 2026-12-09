// JS core benchmark, same scenario as `argile_test --bench` (C++): node test/bench.mjs
import * as THREE from 'three';
import { SculptMesh } from '../src/mesh.js';
import { applyDab } from '../src/brushes.js';
import { loopSubdivide } from '../src/topology.js';
import { History } from '../src/history.js';

// icosphere: icosahedron + 6 Loop subdivisions, normalized (40962 verts, like the C++ primitive)
const t = (1 + Math.sqrt(5)) / 2;
let pos = new Float32Array([-1, t, 0, 1, t, 0, -1, -t, 0, 1, -t, 0, 0, -1, t, 0, 1, t, 0, -1, -t, 0, 1, -t, t, 0, -1, t, 0, 1, -t, 0, -1, -t, 0, 1]);
let idx = new Uint32Array([0, 11, 5, 0, 5, 1, 0, 1, 7, 0, 7, 10, 0, 10, 11, 1, 5, 9, 5, 11, 4, 11, 10, 2, 10, 7, 6, 7, 1, 8,
  3, 9, 4, 3, 4, 2, 3, 2, 6, 3, 6, 8, 3, 8, 9, 4, 9, 5, 2, 4, 11, 6, 2, 10, 8, 6, 7, 9, 8, 1]);
for (let s = 0; s < 8; s++) {
  ({ pos, index: idx } = loopSubdivide(pos, idx));
  if (s === 5 || s === 7) bench(pos, idx);
}

function bench(cpos, cidx) {
  const p = cpos.slice();
  for (let i = 0; i < p.length; i += 3) { const l = Math.hypot(p[i], p[i + 1], p[i + 2]); p[i] /= l; p[i + 1] /= l; p[i + 2] /= l; }
  const mesh = new SculptMesh();
  mesh.setData(p, cidx.slice());
  const hist = new History(mesh, () => null, () => {});
  const ray = new THREE.Ray(), o = new THREE.Vector3(0, 0, 4), d = new THREE.Vector3();
  for (const rad of [0.15, 0.5]) for (const brush of ['standard', 'clay', 'smooth', 'inflate']) {
    let tDab = 0, tRay = 0, tFlush = 0, dabs = 0, frames = 0;
    hist.begin();
    for (let i = 0; i < 400; i++) {
      const a = -0.6 + 1.2 * i / 400;
      ray.set(o, d.set(Math.sin(a) * 0.25, 0.1, -1).normalize());
      let t0 = performance.now();
      const hit = mesh.raycast(ray);
      tRay += performance.now() - t0;
      if (!hit) continue;
      t0 = performance.now();
      for (const sx of [1, -1]) {
        applyDab(mesh, { brush, c: new THREE.Vector3(hit.point.x * sx, hit.point.y, hit.point.z), r: rad, s: 0.5, sign: 1, focal: 0, color: [1, 1, 1], rec: hist.rec, orig: hist.orig });
        dabs++;
      }
      tDab += performance.now() - t0;
      if (i % 4 === 3) { t0 = performance.now(); mesh.flush(); tFlush += performance.now() - t0; frames++; }
    }
    hist.end();
    hist.undo();
    mesh.flush();
    const us = (x) => (x * 1000).toFixed(1).padStart(7);
    console.log(`  ${String(mesh.n).padStart(8)} verts  r=${rad.toFixed(2)} ${brush.padEnd(9)} dab ${us(tDab / dabs)} us   raycast ${us(tRay / (dabs / 2))} us   frame flush ${us(tFlush / frames)} us   frame total ${us((tDab + tRay + tFlush) / frames)} us`);
  }
}
