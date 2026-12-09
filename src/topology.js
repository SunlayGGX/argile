import * as THREE from 'three';
import { buildAdjacency, computeNormals } from './mesh.js';

// Loop subdivision. Original vertices keep indices 0..n-1; edge vertices follow.
// Deterministic for a given (index) array, which multires relies on.
export function loopSubdivide(pos, index, paint = null, mask = null) {
  const n = pos.length / 3, F = index.length / 3;
  const { nbStart, nbList } = buildAdjacency(n, index);
  // Edge ids: one per (a,b) with a<b, stored on a's neighbor slot.
  const eid = new Int32Array(nbList.length).fill(-1);
  let E = 0;
  for (let a = 0; a < n; a++)
    for (let s = nbStart[a]; s < nbStart[a + 1]; s++) if (nbList[s] > a) eid[s] = E++;
  const edgeOf = (a, b) => {
    if (a > b) { const t = a; a = b; b = t; }
    for (let s = nbStart[a]; s < nbStart[a + 1]; s++) if (nbList[s] === b) return eid[s];
    return -1;
  };
  const ea = new Uint32Array(E), eb = new Uint32Array(E);
  const opp = new Float32Array(E * 3), oppN = new Uint8Array(E);
  const fe = new Uint32Array(F * 3);
  for (let f = 0; f < F; f++) {
    for (let k = 0; k < 3; k++) {
      const a = index[3 * f + k], b = index[3 * f + (k + 1) % 3], o = index[3 * f + (k + 2) % 3];
      const e = edgeOf(a, b);
      fe[3 * f + k] = e;
      ea[e] = Math.min(a, b); eb[e] = Math.max(a, b);
      opp[3 * e] += pos[3 * o]; opp[3 * e + 1] += pos[3 * o + 1]; opp[3 * e + 2] += pos[3 * o + 2];
      oppN[e]++;
    }
  }
  const out = new Float32Array((n + E) * 3);
  const boundary = new Uint8Array(n);
  for (let e = 0; e < E; e++) {
    const a = 3 * ea[e], b = 3 * eb[e], x = 3 * (n + e);
    if (oppN[e] === 2) {
      for (let k = 0; k < 3; k++) out[x + k] = 0.375 * (pos[a + k] + pos[b + k]) + 0.125 * opp[3 * e + k];
    } else {
      for (let k = 0; k < 3; k++) out[x + k] = 0.5 * (pos[a + k] + pos[b + k]);
      boundary[ea[e]] = boundary[eb[e]] = 1;
    }
  }
  for (let v = 0; v < n; v++) {
    const x = 3 * v, val = nbStart[v + 1] - nbStart[v];
    if (boundary[v] || val < 3) { out[x] = pos[x]; out[x + 1] = pos[x + 1]; out[x + 2] = pos[x + 2]; continue; } // shortcut: boundary verts pinned, not Loop boundary rule
    const beta = val === 3 ? 3 / 16 : 3 / (8 * val);
    let sx = 0, sy = 0, sz = 0;
    for (let s = nbStart[v]; s < nbStart[v + 1]; s++) { const u = 3 * nbList[s]; sx += pos[u]; sy += pos[u + 1]; sz += pos[u + 2]; }
    const k = 1 - val * beta;
    out[x] = pos[x] * k + sx * beta; out[x + 1] = pos[x + 1] * k + sy * beta; out[x + 2] = pos[x + 2] * k + sz * beta;
  }
  const idx = new Uint32Array(F * 12);
  for (let f = 0; f < F; f++) {
    const a = index[3 * f], b = index[3 * f + 1], c = index[3 * f + 2];
    const ab = n + fe[3 * f], bc = n + fe[3 * f + 1], ca = n + fe[3 * f + 2];
    idx.set([a, ab, ca, b, bc, ab, c, ca, bc, ab, bc, ca], 12 * f);
  }
  const res = { pos: out, index: idx };
  if (paint) {
    res.paint = new Float32Array((n + E) * 3);
    res.paint.set(paint);
    for (let e = 0; e < E; e++) for (let k = 0; k < 3; k++)
      res.paint[3 * (n + e) + k] = 0.5 * (paint[3 * ea[e] + k] + paint[3 * eb[e] + k]);
  }
  if (mask) {
    res.mask = new Float32Array(n + E);
    res.mask.set(mask);
    for (let e = 0; e < E; e++) res.mask[n + e] = 0.5 * (mask[ea[e]] + mask[eb[e]]);
  }
  return res;
}

// Per-vertex frame (tangent, bitangent, normal) from a deterministic neighbor.
function frames(pos, index) {
  const n = pos.length / 3, N = computeNormals(pos, index), T = new Float32Array(n * 3);
  const first = new Int32Array(n).fill(-1);
  for (let i = 0; i < index.length; i++) {
    const v = index[i];
    if (first[v] < 0) first[v] = index[i - (i % 3) + ((i % 3) + 1) % 3];
  }
  for (let v = 0; v < n; v++) {
    const x = 3 * v, u = 3 * Math.max(first[v], 0);
    let tx = pos[u] - pos[x], ty = pos[u + 1] - pos[x + 1], tz = pos[u + 2] - pos[x + 2];
    const d = tx * N[x] + ty * N[x + 1] + tz * N[x + 2];
    tx -= N[x] * d; ty -= N[x + 1] * d; tz -= N[x + 2] * d;
    const l = Math.hypot(tx, ty, tz) || 1;
    T[x] = tx / l; T[x + 1] = ty / l; T[x + 2] = tz / l;
  }
  return { N, T };
}

function encodeDetail(high, base, index) {
  const { N, T } = frames(base, index), out = new Float32Array(high.length);
  for (let x = 0; x < high.length; x += 3) {
    const dx = high[x] - base[x], dy = high[x + 1] - base[x + 1], dz = high[x + 2] - base[x + 2];
    const nx = N[x], ny = N[x + 1], nz = N[x + 2], tx = T[x], ty = T[x + 1], tz = T[x + 2];
    const bx = ny * tz - nz * ty, by = nz * tx - nx * tz, bz = nx * ty - ny * tx;
    out[x] = dx * tx + dy * ty + dz * tz;
    out[x + 1] = dx * bx + dy * by + dz * bz;
    out[x + 2] = dx * nx + dy * ny + dz * nz;
  }
  return out;
}

function decodeDetail(base, detail, index) {
  const { N, T } = frames(base, index), out = new Float32Array(base.length);
  for (let x = 0; x < base.length; x += 3) {
    const nx = N[x], ny = N[x + 1], nz = N[x + 2], tx = T[x], ty = T[x + 1], tz = T[x + 2];
    const bx = ny * tz - nz * ty, by = nz * tx - nx * tz, bz = nx * ty - ny * tx;
    const a = detail[x], b = detail[x + 1], c = detail[x + 2];
    out[x] = base[x] + tx * a + bx * b + nx * c;
    out[x + 1] = base[x + 1] + ty * a + by * b + ny * c;
    out[x + 2] = base[x + 2] + tz * a + bz * b + nz * c;
  }
  return out;
}

// Subdivision levels with detail kept in tangent space, so lower-level edits carry fine detail along.
export class Multires {
  constructor() { this.levels = []; this.L = 0; }
  reset(mesh) { this.levels = [{ n: mesh.n, index: mesh.canonIndex() }]; this.L = 0; }
  get top() { return this.levels.length - 1; }
  capture() { return { levels: this.levels.map((l) => ({ ...l })), L: this.L }; }
  restore(s) { this.levels = s.levels.map((l) => ({ ...l })); this.L = s.L; }

  divide(mesh) {
    if (this.L !== this.top) return false;
    const s = loopSubdivide(mesh.canon(mesh.pos, 3), this.levels[this.L].index, mesh.canon(mesh.paint, 3), mesh.canon(mesh.mask, 1));
    this.levels.push({ n: s.pos.length / 3, index: s.index });
    this.L++;
    mesh.setData(s.pos, s.index, s.paint, s.mask);
    return true;
  }

  down(mesh) {
    if (this.L === 0) return false;
    const hi = this.levels[this.L], lo = this.levels[this.L - 1];
    const cpos = mesh.canon(mesh.pos, 3), low = cpos.slice(0, lo.n * 3);
    hi.detail = encodeDetail(cpos, loopSubdivide(low, lo.index).pos, hi.index);
    hi.paint = mesh.canon(mesh.paint, 3); hi.mask = mesh.canon(mesh.mask, 1);
    this.L--;
    mesh.setData(low, lo.index, hi.paint.slice(0, lo.n * 3), hi.mask.slice(0, lo.n));
    return true;
  }

  up(mesh) {
    if (this.L === this.top) return false;
    const lo = this.levels[this.L], hi = this.levels[this.L + 1];
    const pos = decodeDetail(loopSubdivide(mesh.canon(mesh.pos, 3), lo.index).pos, hi.detail, hi.index);
    this.L++;
    mesh.setData(pos, hi.index, hi.paint, hi.mask);
    return true;
  }

  deleteHigher() { this.levels.length = this.L + 1; }
}

// Taubin smoothing (no shrink) over whole mesh.
export function taubin(pos, nbStart, nbList, iters) {
  const n = pos.length / 3, tmp = new Float32Array(pos.length);
  for (let it = 0; it < iters * 2; it++) {
    const lam = it % 2 ? -0.53 : 0.5;
    for (let v = 0; v < n; v++) {
      const x = 3 * v, s0 = nbStart[v], s1 = nbStart[v + 1];
      if (s1 === s0) { tmp[x] = pos[x]; tmp[x + 1] = pos[x + 1]; tmp[x + 2] = pos[x + 2]; continue; }
      let sx = 0, sy = 0, sz = 0;
      for (let s = s0; s < s1; s++) { const u = 3 * nbList[s]; sx += pos[u]; sy += pos[u + 1]; sz += pos[u + 2]; }
      const inv = 1 / (s1 - s0), k = lam;
      tmp[x] = pos[x] + (sx * inv - pos[x]) * k;
      tmp[x + 1] = pos[x + 1] + (sy * inv - pos[x + 1]) * k;
      tmp[x + 2] = pos[x + 2] + (sz * inv - pos[x + 2]) * k;
    }
    pos.set(tmp);
  }
}

// Voxel remesh: voxelize (ray parity along X), surface nets, Taubin, project back on the source surface.
// src: { pos, index, paint, mask, bvh? }. res: voxels along the longest axis.
export function voxelRemesh(src, res) {
  const { pos, index } = src;
  const box = new THREE.Box3().setFromArray(pos);
  const size = box.getSize(new THREE.Vector3());
  const h = Math.max(size.x, size.y, size.z) / res;
  const pad = 2;
  const ox = box.min.x - pad * h, oy = box.min.y - pad * h, oz = box.min.z - pad * h;
  const nx = Math.ceil(size.x / h) + 2 * pad + 1, ny = Math.ceil(size.y / h) + 2 * pad + 1, nz = Math.ceil(size.z / h) + 2 * pad + 1;
  if (nx * ny * nz > 2.2e7) throw new Error('Remesh resolution too high for this shape');
  // tiny irrational jitter keeps column centers off exact edges/vertices
  const jy = h * 1.234e-4, jz = h * 2.345e-4;

  // Column crossings, CSR (column = j + ny*k), two passes over triangles.
  const colCount = new Uint32Array(ny * nz + 1);
  const pass = (emit) => {
    for (let t = 0; t < index.length; t += 3) {
      const a = 3 * index[t], b = 3 * index[t + 1], c = 3 * index[t + 2];
      const ay = pos[a + 1], az = pos[a + 2], by = pos[b + 1], bz = pos[b + 2], cy = pos[c + 1], cz = pos[c + 2];
      const det = (by - ay) * (cz - az) - (cy - ay) * (bz - az);
      if (det === 0) continue;
      const j0 = Math.max(0, Math.ceil((Math.min(ay, by, cy) - oy - jy) / h - 0.5));
      const j1 = Math.min(ny - 1, Math.floor((Math.max(ay, by, cy) - oy - jy) / h - 0.5));
      const k0 = Math.max(0, Math.ceil((Math.min(az, bz, cz) - oz - jz) / h - 0.5));
      const k1 = Math.min(nz - 1, Math.floor((Math.max(az, bz, cz) - oz - jz) / h - 0.5));
      for (let k = k0; k <= k1; k++) {
        const pz = oz + (k + 0.5) * h + jz;
        for (let j = j0; j <= j1; j++) {
          const py = oy + (j + 0.5) * h + jy;
          const u = ((py - ay) * (cz - az) - (cy - ay) * (pz - az)) / det;
          const v = ((by - ay) * (pz - az) - (py - ay) * (bz - az)) / det;
          if (u < 0 || v < 0 || u + v > 1) continue;
          emit(j + ny * k, pos[a] + u * (pos[b] - pos[a]) + v * (pos[c] - pos[a]));
        }
      }
    }
  };
  pass((col) => colCount[col + 1]++);
  for (let i = 0; i < ny * nz; i++) colCount[i + 1] += colCount[i];
  const xs = new Float32Array(colCount[ny * nz]);
  const fillAt = colCount.slice(0, ny * nz);
  pass((col, x) => { xs[fillAt[col]++] = x; });

  const occ = new Uint8Array(nx * ny * nz);
  const at = (i, j, k) => i + nx * (j + ny * k);
  for (let k = 0; k < nz; k++) for (let j = 0; j < ny; j++) {
    const col = j + ny * k, s0 = colCount[col], s1 = colCount[col + 1];
    if (s1 - s0 < 2) continue;
    const list = xs.subarray(s0, s1).sort();
    let q = 0, inside = false;
    for (let i = 0; i < nx; i++) {
      const cx = ox + (i + 0.5) * h;
      while (q < list.length && list[q] < cx) { inside = !inside; q++; }
      if (inside) occ[at(i, j, k)] = 1;
    }
  }

  // Surface nets: one vertex per mixed cell (cell = cube of 8 voxel centers starting at i,j,k).
  const cellVert = new Int32Array(nx * ny * nz).fill(-1);
  const verts = [];
  for (let k = 0; k < nz - 1; k++) for (let j = 0; j < ny - 1; j++) for (let i = 0; i < nx - 1; i++) {
    let m = 0;
    for (let c = 0; c < 8; c++) if (occ[at(i + (c & 1), j + ((c >> 1) & 1), k + ((c >> 2) & 1))]) m |= 1 << c;
    if (m === 0 || m === 255) continue;
    // average of crossing-edge midpoints
    let sx = 0, sy = 0, sz = 0, cnt = 0;
    for (const [c0, c1] of CUBE_EDGES) {
      if (((m >> c0) & 1) === ((m >> c1) & 1)) continue;
      sx += ((c0 & 1) + (c1 & 1)) / 2; sy += (((c0 >> 1) & 1) + ((c1 >> 1) & 1)) / 2; sz += (((c0 >> 2) & 1) + ((c1 >> 2) & 1)) / 2;
      cnt++;
    }
    cellVert[at(i, j, k)] = verts.length / 3;
    verts.push(ox + (i + 0.5 + sx / cnt) * h, oy + (j + 0.5 + sy / cnt) * h, oz + (k + 0.5 + sz / cnt) * h);
  }
  const faces = [];
  const quad = (a, b, c, d, flip) => {
    if (a < 0 || b < 0 || c < 0 || d < 0) return;
    if (flip) faces.push(a, c, b, a, d, c); else faces.push(a, b, c, a, c, d);
  };
  for (let k = 1; k < nz - 1; k++) for (let j = 1; j < ny - 1; j++) for (let i = 1; i < nx - 1; i++) {
    const o = occ[at(i, j, k)];
    // edge along +x: u=y, v=z
    if (o !== occ[at(i + 1, j, k)])
      quad(cellVert[at(i, j - 1, k - 1)], cellVert[at(i, j, k - 1)], cellVert[at(i, j, k)], cellVert[at(i, j - 1, k)], !o);
    // edge along +y: u=z, v=x
    if (o !== occ[at(i, j + 1, k)])
      quad(cellVert[at(i - 1, j, k - 1)], cellVert[at(i - 1, j, k)], cellVert[at(i, j, k)], cellVert[at(i, j, k - 1)], !o);
    // edge along +z: u=x, v=y
    if (o !== occ[at(i, j, k + 1)])
      quad(cellVert[at(i - 1, j - 1, k)], cellVert[at(i, j - 1, k)], cellVert[at(i, j, k)], cellVert[at(i - 1, j, k)], !o);
  }
  const out = new Float32Array(verts);
  const idx = new Uint32Array(faces);
  const { nbStart, nbList } = buildAdjacency(out.length / 3, idx);
  taubin(out, nbStart, nbList, 3);

  // Project onto source surface and carry paint/mask across.
  const n = out.length / 3, paint = new Float32Array(n * 3).fill(1), mask = new Float32Array(n);
  if (src.bvh) {
    const p = new THREE.Vector3(), hit = { point: new THREE.Vector3() }, bary = new THREE.Vector3();
    const A = new THREE.Vector3(), B = new THREE.Vector3(), C = new THREE.Vector3();
    const SI = src.bvh.geometry.index.array;
    for (let v = 0; v < n; v++) {
      p.fromArray(out, 3 * v);
      if (!src.bvh.closestPointToPoint(p, hit, 0, 1.5 * h) || hit.distance > 1.5 * h) continue;
      hit.point.toArray(out, 3 * v);
      const f = 3 * hit.faceIndex, a = SI[f], b = SI[f + 1], c = SI[f + 2];
      THREE.Triangle.getBarycoord(hit.point, A.fromArray(pos, 3 * a), B.fromArray(pos, 3 * b), C.fromArray(pos, 3 * c), bary);
      for (let k = 0; k < 3; k++)
        paint[3 * v + k] = src.paint[3 * a + k] * bary.x + src.paint[3 * b + k] * bary.y + src.paint[3 * c + k] * bary.z;
      mask[v] = src.mask[a] * bary.x + src.mask[b] * bary.y + src.mask[c] * bary.z;
    }
  }
  return { pos: out, index: idx, paint, mask };
}

const CUBE_EDGES = [[0, 1], [2, 3], [4, 5], [6, 7], [0, 2], [1, 3], [4, 6], [5, 7], [0, 4], [1, 5], [2, 6], [3, 7]];
