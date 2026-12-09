// Undo/redo. Strokes store old values of touched vertices; topology changes store full snapshots.
// Entries are swapped (not copied) on undo/redo, so the same entry flips back and forth.
const MAX_ENTRIES = 60, MAX_TOPO = 6;

class Grow {
  constructor() { this.a = new Float32Array(4096); this.n = 0; }
  push(x) {
    if (this.n === this.a.length) { const b = new Float32Array(this.a.length * 2); b.set(this.a); this.a = b; }
    this.a[this.n++] = x;
  }
  done() { return this.a.slice(0, this.n); }
}

export class History {
  constructor(mesh, capture, restore, onChange) {
    Object.assign(this, { mesh, capture, restore, onChange });
    this.undos = []; this.redos = []; this.cur = null;
    this.rec = this.rec.bind(this);
    this.orig = this.orig.bind(this);
  }

  begin() {
    this.mesh.strokeId++;
    this.cur = { idx: [], pos: new Grow(), mask: new Grow(), paint: new Grow() };
  }

  // Record vertex v before its first change in the current stroke.
  rec(v) {
    const m = this.mesh, c = this.cur;
    if (m.touched[v] === m.strokeId) return;
    m.touched[v] = m.strokeId;
    m.recIdx[v] = c.idx.length;
    c.idx.push(v);
    for (let k = 0; k < 3; k++) { c.pos.push(m.pos[3 * v + k]); c.paint.push(m.paint[3 * v + k]); }
    c.mask.push(m.mask[v]);
  }

  // Position of v at stroke start (component k).
  orig(v, k) {
    const m = this.mesh;
    return m.touched[v] === m.strokeId ? this.cur.pos.a[3 * m.recIdx[v] + k] : m.pos[3 * v + k];
  }

  end() {
    const c = this.cur;
    this.cur = null;
    if (!c || !c.idx.length) return;
    this.push({ idx: Uint32Array.from(c.idx), pos: c.pos.done(), mask: c.mask.done(), paint: c.paint.done() });
  }

  // Call before a topology change.
  pushTopo() { this.push({ topo: this.capture() }); }

  push(e) {
    this.undos.push(e);
    this.redos = [];
    while (this.undos.length > MAX_ENTRIES || this.undos.filter((u) => u.topo).length > MAX_TOPO) this.undos.shift();
    this.onChange?.();
  }

  undo() { return this.move(this.undos, this.redos); }
  redo() { return this.move(this.redos, this.undos); }

  move(from, to) {
    const e = from.pop();
    if (!e) return false;
    if (e.topo) {
      const now = this.capture();
      this.restore(e.topo);
      e.topo = now;
    } else {
      const m = this.mesh, { idx, pos, mask, paint } = e;
      for (let i = 0; i < idx.length; i++) {
        const v = idx[i];
        for (let k = 0; k < 3; k++) {
          let t = m.pos[3 * v + k]; m.pos[3 * v + k] = pos[3 * i + k]; pos[3 * i + k] = t;
          t = m.paint[3 * v + k]; m.paint[3 * v + k] = paint[3 * i + k]; paint[3 * i + k] = t;
        }
        const t = m.mask[v]; m.mask[v] = mask[i]; mask[i] = t;
        m.updateColor(v);
      }
      m.updateNormals(idx, idx.length);
      m.bvh.refit();
    }
    to.push(e);
    this.onChange?.();
    return true;
  }

  clear() { this.undos = []; this.redos = []; this.onChange?.(); }
}
