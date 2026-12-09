import * as THREE from 'three';

export const BRUSHES = [
  { id: 'standard', name: 'Standard', key: '1' },
  { id: 'clay', name: 'Clay', key: '2' },
  { id: 'claybuildup', name: 'Clay Build', key: '3' },
  { id: 'crease', name: 'Crease', key: '4' },
  { id: 'inflate', name: 'Inflate', key: '5' },
  { id: 'pinch', name: 'Pinch', key: '6' },
  { id: 'flatten', name: 'Flatten', key: '7' },
  { id: 'polish', name: 'Polish', key: '8' },
  { id: 'layer', name: 'Layer', key: '9' },
  { id: 'smooth', name: 'Smooth' },
  { id: 'move', name: 'Move', key: 'g' },
  { id: 'snake', name: 'Snake Hook' },
  { id: 'mask', name: 'Mask' },
  { id: 'paint', name: 'Paint' },
];

// Brush falloff: 1 at center, 0 at edge. focal in [-1,1]: negative = flat/hard, positive = pointy/soft.
export function falloff(t, focal) {
  if (t >= 1) return 0;
  t = Math.pow(t, Math.exp(-focal * 1.5));
  const u = 1 - t;
  return u * u * (3 - 2 * u);
}

// Falloff sampled by d^2/r^2 (no sqrt/pow per vertex), rebuilt when focal changes.
const LUT = new Float32Array(1024);
let lutFocal = NaN;
function lut(focal) {
  if (focal !== lutFocal) {
    lutFocal = focal;
    for (let i = 0; i < 1024; i++) LUT[i] = i === 1023 ? 0 : falloff(Math.sqrt(i / 1023), focal);
  }
  return LUT;
}

const _an = new THREE.Vector3(), _ac = new THREE.Vector3();

// One brush dab at world center c with world radius r.
// d: { brush, c, r, s (strength 0..1), sign (+1/-1), focal, color [r,g,b], rec(v), orig(v, k) }
export function applyDab(mesh, d) {
  const cnt = mesh.gather(d.c, d.r);
  if (!cnt) return 0;
  const { pos: P, nrm: N, mask: M, sel, seld: SD, wbuf: W } = mesh;
  const { c, r, s, sign, brush } = d;
  const useMask = brush !== 'mask';
  const F = lut(d.focal);

  // Weights + area normal/center (normal/center ignore mask so masked areas still define the plane).
  _an.set(0, 0, 0); _ac.set(0, 0, 0);
  let wsum = 0;
  for (let i = 0; i < cnt; i++) {
    const v = sel[i], x = 3 * v;
    const f = F[(SD[i] * 1023) | 0];
    W[i] = useMask ? f * (1 - M[v]) : f;
    _an.x += N[x] * f; _an.y += N[x + 1] * f; _an.z += N[x + 2] * f;
    _ac.x += P[x] * f; _ac.y += P[x + 1] * f; _ac.z += P[x + 2] * f;
    wsum += f;
  }
  if (wsum <= 0) return 0;
  _ac.multiplyScalar(1 / wsum);
  if (_an.lengthSq() === 0) return 0;
  _an.normalize();
  const ax = _an.x, ay = _an.y, az = _an.z;

  for (let i = 0; i < cnt; i++) if (W[i] > 0) d.rec(sel[i]);

  if (brush === 'mask') {
    for (let i = 0; i < cnt; i++) {
      const v = sel[i];
      M[v] = Math.min(1, Math.max(0, M[v] + W[i] * s * sign));
      mesh.updateColor(v);
    }
    return cnt;
  }
  if (brush === 'paint') {
    const C = mesh.paint, [cr, cg, cb] = d.color;
    for (let i = 0; i < cnt; i++) {
      const v = sel[i], x = 3 * v, k = Math.min(1, W[i] * s);
      C[x] += (cr - C[x]) * k; C[x + 1] += (cg - C[x + 1]) * k; C[x + 2] += (cb - C[x + 2]) * k;
      mesh.updateColor(v);
    }
    return cnt;
  }

  if (brush === 'smooth') {
    const k = Math.min(1, s * 1.2);
    for (let i = 0; i < cnt; i++) {
      const v = sel[i], x = 3 * v, w = W[i] * k;
      if (w <= 0) continue;
      const s0 = mesh.nbStart[v], s1 = mesh.nbStart[v + 1];
      if (s1 === s0) continue;
      let sx = 0, sy = 0, sz = 0;
      for (let q = s0; q < s1; q++) { const u = 3 * mesh.nbList[q]; sx += P[u]; sy += P[u + 1]; sz += P[u + 2]; }
      const inv = 1 / (s1 - s0);
      P[x] += (sx * inv - P[x]) * w; P[x + 1] += (sy * inv - P[x + 1]) * w; P[x + 2] += (sz * inv - P[x + 2]) * w;
    }
    mesh.afterDeform(sel, cnt);
    return cnt;
  }

  // Plane-based brushes share a plane through the area center along the area normal.
  const nx = ax * sign, ny = ay * sign, nz = az * sign;
  let qx = _ac.x, qy = _ac.y, qz = _ac.z;
  if (brush === 'clay' || brush === 'claybuildup') {
    const off = r * (brush === 'clay' ? 0.08 : 0.14) * s;
    qx += nx * off; qy += ny * off; qz += nz * off;
  }
  const layerH = r * 0.12 * s * sign;

  for (let i = 0; i < cnt; i++) {
    const w = W[i];
    if (w <= 0) continue;
    const v = sel[i], x = 3 * v;
    let px = P[x], py = P[x + 1], pz = P[x + 2];
    switch (brush) {
      case 'standard': {
        const a = r * 0.05 * s * sign * w;
        px += ax * a; py += ay * a; pz += az * a;
        break;
      }
      case 'inflate': {
        const a = r * 0.04 * s * sign * w;
        px += N[x] * a; py += N[x + 1] * a; pz += N[x + 2] * a;
        break;
      }
      case 'clay': case 'claybuildup': {
        const dist = (px - qx) * nx + (py - qy) * ny + (pz - qz) * nz;
        if (dist < 0) {
          const a = dist * Math.min(1, w * (brush === 'clay' ? 0.5 : 0.8));
          px -= nx * a; py -= ny * a; pz -= nz * a;
        }
        break;
      }
      case 'flatten': case 'polish': {
        const dist = (px - qx) * ax + (py - qy) * ay + (pz - qz) * az;
        // polish only trims peaks (or fills valleys when inverted); flatten does both
        if (brush === 'polish' && dist * sign < 0) break;
        const a = dist * Math.min(1, w * s * 0.6);
        px -= ax * a; py -= ay * a; pz -= az * a;
        break;
      }
      case 'pinch': case 'crease': {
        let tx = c.x - px, ty = c.y - py, tz = c.z - pz;
        const dn = tx * ax + ty * ay + tz * az;
        tx -= ax * dn; ty -= ay * dn; tz -= az * dn;
        const k = (brush === 'pinch' ? 0.25 * sign : 0.3) * s * w;
        px += tx * k; py += ty * k; pz += tz * k;
        if (brush === 'crease') {
          const a = -r * 0.05 * s * sign * w * w; // carve in by default
          px += ax * a; py += ay * a; pz += az * a;
        }
        break;
      }
      case 'layer': {
        // Raise to a fixed height above where the surface was at stroke start.
        const ox = d.orig(v, 0), oy = d.orig(v, 1), oz = d.orig(v, 2);
        const cur = (px - ox) * ax + (py - oy) * ay + (pz - oz) * az;
        const want = layerH * w;
        if (sign > 0 ? want > cur : want < cur) {
          const a = want - cur;
          px += ax * a; py += ay * a; pz += az * a;
        }
        break;
      }
    }
    P[x] = px; P[x + 1] = py; P[x + 2] = pz;
  }
  mesh.afterDeform(sel, cnt);
  return cnt;
}

// Move brush: capture region at stroke start, then offset it by the drag delta.
export function grabStart(mesh, c, r, focal, rec) {
  const cnt = mesh.gather(c, r);
  const idx = mesh.sel.slice(0, cnt), w = new Float32Array(cnt), orig = new Float32Array(cnt * 3), F = lut(focal);
  for (let i = 0; i < cnt; i++) {
    const v = idx[i], x = 3 * v;
    w[i] = F[(mesh.seld[i] * 1023) | 0] * (1 - mesh.mask[v]);
    orig[3 * i] = mesh.pos[x]; orig[3 * i + 1] = mesh.pos[x + 1]; orig[3 * i + 2] = mesh.pos[x + 2];
    rec(v);
  }
  return { idx, w, orig, nodes: new Set(mesh.nodes) };
}

export function grabApply(mesh, g, delta) {
  const P = mesh.pos;
  for (let i = 0; i < g.idx.length; i++) {
    const x = 3 * g.idx[i], w = g.w[i];
    P[x] = g.orig[3 * i] + delta.x * w;
    P[x + 1] = g.orig[3 * i + 1] + delta.y * w;
    P[x + 2] = g.orig[3 * i + 2] + delta.z * w;
  }
  mesh.afterDeform(g.idx, g.idx.length, g.nodes);
}

// Snake hook: drag the region under the previous center along with the pen.
export function snakeDab(mesh, c, r, focal, delta, rec) {
  const cnt = mesh.gather(c, r);
  const P = mesh.pos, sel = mesh.sel, F = lut(focal);
  for (let i = 0; i < cnt; i++) {
    const v = sel[i], x = 3 * v;
    const w = F[(mesh.seld[i] * 1023) | 0] * (1 - mesh.mask[v]);
    if (w <= 0) continue;
    rec(v);
    P[x] += delta.x * w; P[x + 1] += delta.y * w; P[x + 2] += delta.z * w;
  }
  mesh.afterDeform(sel, cnt);
}
