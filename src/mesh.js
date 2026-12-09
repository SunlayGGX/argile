import * as THREE from 'three';
import { MeshBVH, INTERSECTED, NOT_INTERSECTED } from 'three-mesh-bvh';

// Vertex->face and vertex->vertex adjacency in CSR form.
export function buildAdjacency(n, index) {
  const vfStart = new Uint32Array(n + 1);
  for (let i = 0; i < index.length; i++) vfStart[index[i] + 1]++;
  for (let i = 0; i < n; i++) vfStart[i + 1] += vfStart[i];
  const vfList = new Uint32Array(index.length);
  const fill = vfStart.slice(0, n);
  for (let f = 0, F = index.length / 3; f < F; f++)
    for (let k = 0; k < 3; k++) { const v = index[3 * f + k]; vfList[fill[v]++] = f; }

  // neighbors: two passes with a "last seen by" mark instead of per-vertex dedupe loops
  const mark = new Int32Array(n).fill(-1);
  const nbStart = new Uint32Array(n + 1);
  let nbList = null;
  for (let pass = 0; pass < 2; pass++) {
    mark.fill(-1);
    for (let v = 0; v < n; v++) {
      let c = pass ? nbStart[v] : 0;
      for (let s = vfStart[v], e = vfStart[v + 1]; s < e; s++) {
        const f = 3 * vfList[s];
        for (let k = 0; k < 3; k++) {
          const u = index[f + k];
          if (u === v || mark[u] === v) continue;
          mark[u] = v;
          if (pass) nbList[c] = u;
          c++;
        }
      }
      if (!pass) nbStart[v + 1] = nbStart[v] + c;
    }
    if (!pass) nbList = new Uint32Array(nbStart[n]);
  }
  return { vfStart, vfList, nbStart, nbList };
}

// Area-weighted vertex normals.
export function computeNormals(pos, index, nrm = new Float32Array(pos.length)) {
  nrm.fill(0);
  for (let i = 0; i < index.length; i += 3) {
    const a = 3 * index[i], b = 3 * index[i + 1], c = 3 * index[i + 2];
    const e1x = pos[b] - pos[a], e1y = pos[b + 1] - pos[a + 1], e1z = pos[b + 2] - pos[a + 2];
    const e2x = pos[c] - pos[a], e2y = pos[c + 1] - pos[a + 1], e2z = pos[c + 2] - pos[a + 2];
    const nx = e1y * e2z - e1z * e2y, ny = e1z * e2x - e1x * e2z, nz = e1x * e2y - e1y * e2x;
    nrm[a] += nx; nrm[a + 1] += ny; nrm[a + 2] += nz;
    nrm[b] += nx; nrm[b + 1] += ny; nrm[b + 2] += nz;
    nrm[c] += nx; nrm[c + 1] += ny; nrm[c + 2] += nz;
  }
  for (let i = 0; i < nrm.length; i += 3) {
    const l = Math.sqrt(nrm[i] * nrm[i] + nrm[i + 1] * nrm[i + 1] + nrm[i + 2] * nrm[i + 2]) || 1;
    nrm[i] /= l; nrm[i + 1] /= l; nrm[i + 2] /= l;
  }
  return nrm;
}

const _sphere = new THREE.Sphere();

// One sculptable triangle mesh: positions + normals + polypaint + mask, with a BVH for picking/brush queries.
// Vertices are stored in BVH order (first use by the BVH's triangle order), so a brush touches a few compact index
// ranges and the per-frame GPU upload stays small. perm maps that order back to the caller's ("canonical") order.
// Normals, BVH refit and GPU upload are deferred to flush(), once per frame.
export class SculptMesh {
  constructor() {
    this.geometry = null;
    this.onGeometry = null;
    this.tag = 0;
    this.frameTag = 1;
    this.strokeId = 0;
    this.nodes = new Set();
    this.frameNodes = new Set();
    this.allDirty = false;
  }

  // Arrays are in canonical order; they are kept (permuted copies are made).
  setData(cpos, cindex, cpaint = null, cmask = null) {
    const n = cpos.length / 3;
    const g = new THREE.BufferGeometry();
    g.setIndex(new THREE.BufferAttribute(cindex.slice(), 1));
    g.setAttribute('position', new THREE.BufferAttribute(cpos, 3));
    const bvh = new MeshBVH(g, { targetLeafSize: 64 }); // reorders triangles in place; bigger leaves = cheaper brush queries + refits
    const I = g.index.array;
    const newId = new Int32Array(n).fill(-1), perm = new Uint32Array(n);
    let c = 0;
    for (let t = 0; t < I.length; t++) {
      const v = I[t];
      if (newId[v] < 0) { newId[v] = c; perm[c++] = v; }
      I[t] = newId[v];
    }
    for (let v = 0; v < n; v++) if (newId[v] < 0) { newId[v] = c; perm[c++] = v; }
    const pos = new Float32Array(n * 3), paint = new Float32Array(n * 3), mask = new Float32Array(n);
    for (let i = 0; i < n; i++) {
      const o = perm[i];
      pos[3 * i] = cpos[3 * o]; pos[3 * i + 1] = cpos[3 * o + 1]; pos[3 * i + 2] = cpos[3 * o + 2];
      if (cpaint) { paint[3 * i] = cpaint[3 * o]; paint[3 * i + 1] = cpaint[3 * o + 1]; paint[3 * i + 2] = cpaint[3 * o + 2]; }
      if (cmask) mask[i] = cmask[o];
    }
    if (!cpaint) paint.fill(1);
    this.n = n;
    this.perm = perm;
    this.pos = pos; this.paint = paint; this.mask = mask;
    this.nrm = new Float32Array(n * 3);
    this.col = new Float32Array(n * 3);
    g.setAttribute('position', new THREE.BufferAttribute(pos, 3).setUsage(THREE.DynamicDrawUsage));
    g.setAttribute('normal', new THREE.BufferAttribute(this.nrm, 3).setUsage(THREE.DynamicDrawUsage));
    g.setAttribute('color', new THREE.BufferAttribute(this.col, 3).setUsage(THREE.DynamicDrawUsage));
    this.bvh = bvh;
    g.boundsTree = bvh;
    this.index = I;
    this.F = I.length / 3;
    Object.assign(this, buildAdjacency(n, I));
    computeNormals(pos, I, this.nrm);
    this.stamp = new Uint32Array(n);
    this.frameStamp = new Uint32Array(n);
    this.sel = new Uint32Array(n);
    this.seld = new Float32Array(n);
    this.ring = new Uint32Array(n);
    this.wbuf = new Float32Array(n);
    this.moved = new Uint32Array(n); this.movedCount = 0; this.movedStamp = new Uint32Array(n);
    this.changed = new Uint32Array(n); this.changedCount = 0;
    this.touched = new Uint32Array(n);
    this.recIdx = new Int32Array(n);
    this.tag = 0; this.frameTag = 1;
    this.frameNodes.clear();
    for (let v = 0; v < n; v++) this.packColor(v);
    g.computeBoundingSphere();
    const old = this.geometry;
    this.geometry = g;
    this.allDirty = false;
    this.onGeometry?.(g);
    old?.dispose();
  }

  // Copy of a per-vertex array (comps values per vertex) in canonical order.
  canon(a, comps) {
    const out = new Float32Array(a.length), P = this.perm;
    for (let i = 0; i < this.n; i++) for (let k = 0; k < comps; k++) out[P[i] * comps + k] = a[i * comps + k];
    return out;
  }
  canonIndex() {
    const out = new Uint32Array(this.index.length);
    for (let i = 0; i < out.length; i++) out[i] = this.perm[this.index[i]];
    return out;
  }
  snapshot() {
    return { pos: this.canon(this.pos, 3), index: this.canonIndex(), paint: this.canon(this.paint, 3), mask: this.canon(this.mask, 1) };
  }
  restore(s) { this.setData(s.pos.slice(), s.index.slice(), s.paint.slice(), s.mask.slice()); }

  // Collect vertices inside sphere into this.sel (with d^2/r^2 in this.seld); returns count.
  // BVH nodes visited go to this.nodes (for refit).
  gather(c, r) {
    const tag = ++this.tag, st = this.stamp, sel = this.sel, sd = this.seld, P = this.pos, I = this.index;
    const r2 = r * r, inv = 1 / r2, cx = c.x, cy = c.y, cz = c.z;
    let cnt = 0;
    _sphere.center.copy(c); _sphere.radius = r;
    const nodes = this.nodes; nodes.clear();
    this.bvh.shapecast({
      intersectsBounds: (box, isLeaf, score, depth, nodeIndex) => {
        if (!box.intersectsSphere(_sphere)) return NOT_INTERSECTED;
        nodes.add(nodeIndex);
        return INTERSECTED;
      },
      intersectsRange: (offset, count) => {
        for (let t = offset * 3, e = (offset + count) * 3; t < e; t++) {
          const v = I[t];
          if (st[v] === tag) continue;
          st[v] = tag;
          const dx = P[3 * v] - cx, dy = P[3 * v + 1] - cy, dz = P[3 * v + 2] - cz;
          const d2 = dx * dx + dy * dy + dz * dz;
          if (d2 < r2) { sel[cnt] = v; sd[cnt++] = d2 * inv; }
        }
        return false;
      },
    });
    return cnt;
  }

  raycast(ray) { return this.bvh.raycastFirst(ray, THREE.DoubleSide); }

  packColor(v) {
    const k = 1 - 0.65 * this.mask[v], P = this.paint, C = this.col;
    C[3 * v] = P[3 * v] * k; C[3 * v + 1] = P[3 * v + 1] * k; C[3 * v + 2] = P[3 * v + 2] * k;
  }
  updateColor(v) { this.packColor(v); this.markChanged(v); }

  markChanged(v) {
    if (this.frameStamp[v] !== this.frameTag) { this.frameStamp[v] = this.frameTag; this.changed[this.changedCount++] = v; }
  }
  markAllDirty() { this.allDirty = true; }

  // Moved vertices: queue normals/refit/upload for flush().
  afterDeform(list, cnt, nodes = this.nodes) {
    const M = this.moved, ms = this.movedStamp, ft = this.frameTag;
    for (let i = 0; i < cnt; i++) {
      const v = list[i];
      if (ms[v] === ft) continue;
      ms[v] = ft;
      M[this.movedCount++] = v;
      this.markChanged(v);
    }
    for (const n of nodes) this.frameNodes.add(n);
  }

  flushNormals() {
    if (this.movedCount) this.updateNormals(this.moved, this.movedCount);
    this.movedCount = 0;
  }

  // Recompute normals of list[0..cnt) and their 1-ring (their faces changed too).
  updateNormals(list, cnt) {
    const tag = ++this.tag, st = this.stamp, ring = this.ring;
    let m = 0;
    for (let i = 0; i < cnt; i++) {
      const v = list[i];
      if (st[v] !== tag) { st[v] = tag; ring[m++] = v; }
      for (let s = this.nbStart[v], e = this.nbStart[v + 1]; s < e; s++) {
        const u = this.nbList[s];
        if (st[u] !== tag) { st[u] = tag; ring[m++] = u; }
      }
    }
    const P = this.pos, I = this.index, N = this.nrm;
    for (let i = 0; i < m; i++) {
      const v = ring[i];
      let nx = 0, ny = 0, nz = 0;
      for (let s = this.vfStart[v], e = this.vfStart[v + 1]; s < e; s++) {
        const f = 3 * this.vfList[s];
        const a = 3 * I[f], b = 3 * I[f + 1], c = 3 * I[f + 2];
        const e1x = P[b] - P[a], e1y = P[b + 1] - P[a + 1], e1z = P[b + 2] - P[a + 2];
        const e2x = P[c] - P[a], e2y = P[c + 1] - P[a + 1], e2z = P[c + 2] - P[a + 2];
        nx += e1y * e2z - e1z * e2y; ny += e1z * e2x - e1x * e2z; nz += e1x * e2y - e1y * e2x;
      }
      const l = Math.sqrt(nx * nx + ny * ny + nz * nz) || 1;
      N[3 * v] = nx / l; N[3 * v + 1] = ny / l; N[3 * v + 2] = nz / l;
      this.markChanged(v);
    }
  }

  // Full refresh after bulk edits (undo).
  refreshAll() {
    computeNormals(this.pos, this.index, this.nrm);
    for (let v = 0; v < this.n; v++) this.packColor(v);
    this.bvh.refit();
    this.movedCount = 0;
    this.frameNodes.clear();
    this.allDirty = true;
  }

  // Once per frame: normals + BVH refit for what moved, then upload changed vertex ranges.
  flush() {
    this.flushNormals();
    if (this.frameNodes.size) { this.bvh.refit(this.frameNodes); this.frameNodes.clear(); }
    if (!this.changedCount && !this.allDirty) return false;
    const attrs = ['position', 'normal', 'color'].map((k) => this.geometry.attributes[k]);
    for (const a of attrs) { a.clearUpdateRanges(); a.needsUpdate = true; }
    if (this.allDirty) {
      for (const a of attrs) a.addUpdateRange(0, this.n * 3);
    } else {
      const list = this.changed.subarray(0, this.changedCount).sort();
      // merge into ranges; small gaps are cheaper to upload than extra GL calls
      let s = list[0], e = s;
      const emit = () => { for (const a of attrs) a.addUpdateRange(s * 3, (e - s + 1) * 3); };
      for (let i = 1; i < list.length; i++) {
        const v = list[i];
        if (v - e > 256) { emit(); s = v; }
        e = v;
      }
      emit();
    }
    this.changedCount = 0;
    this.allDirty = false;
    this.frameTag++;
    return true;
  }
}
