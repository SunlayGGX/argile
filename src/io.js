import * as THREE from 'three';
import { mergeVertices } from 'three/addons/utils/BufferGeometryUtils.js';

// Indexed, position-only data from any three.js geometry.
function fromGeometry(g) {
  for (const name of Object.keys(g.attributes)) if (name !== 'position') g.deleteAttribute(name);
  const m = mergeVertices(g.index ? g.toNonIndexed() : g, 1e-5);
  return { pos: new Float32Array(m.attributes.position.array), index: new Uint32Array(m.index.array) };
}

export const PRIMITIVES = {
  Sphere: () => fromGeometry(new THREE.IcosahedronGeometry(1, 40)),
  Cube: () => fromGeometry(new THREE.BoxGeometry(1.4, 1.4, 1.4, 28, 28, 28)),
  Cylinder: () => fromGeometry(new THREE.CylinderGeometry(0.6, 0.6, 1.8, 96, 48, false)),
  Torus: () => fromGeometry(new THREE.TorusGeometry(0.75, 0.32, 64, 160)),
  Plane: () => fromGeometry(new THREE.PlaneGeometry(2, 2, 160, 160)),
};

// Center at origin, fit in unit sphere.
export function normalize(pos) {
  const box = new THREE.Box3().setFromArray(pos), c = box.getCenter(new THREE.Vector3());
  let r = 0;
  for (let i = 0; i < pos.length; i += 3) r = Math.max(r, Math.hypot(pos[i] - c.x, pos[i + 1] - c.y, pos[i + 2] - c.z));
  const s = r > 0 ? 1 / r : 1;
  for (let i = 0; i < pos.length; i += 3) {
    pos[i] = (pos[i] - c.x) * s; pos[i + 1] = (pos[i + 1] - c.y) * s; pos[i + 2] = (pos[i + 2] - c.z) * s;
  }
  return pos;
}

// OBJ vertex colors are sRGB; paint is stored linear (three.js working space).
const toLinear = (c) => (c <= 0.04045 ? c / 12.92 : Math.pow((c + 0.055) / 1.055, 2.4));
const toSRGB = (c) => (c <= 0.0031308 ? 12.92 * c : 1.055 * Math.pow(c, 1 / 2.4) - 0.055);

// OBJ with optional vertex colors ("v x y z r g b"), polygons fan-triangulated.
export function parseOBJ(text) {
  const P = [], C = [], I = [];
  let hasColor = false;
  for (const line of text.split('\n')) {
    if (line.startsWith('v ')) {
      const t = line.trim().split(/\s+/);
      P.push(+t[1], +t[2], +t[3]);
      if (t.length >= 7) { C.push(toLinear(+t[4]), toLinear(+t[5]), toLinear(+t[6])); hasColor = true; } else C.push(1, 1, 1);
    } else if (line.startsWith('f ')) {
      const t = line.trim().split(/\s+/).slice(1).map((s) => {
        const i = parseInt(s, 10);
        return i < 0 ? P.length / 3 + i : i - 1;
      });
      for (let k = 1; k + 1 < t.length; k++) I.push(t[0], t[k], t[k + 1]);
    }
  }
  const n = P.length / 3;
  if (!n || !I.length) throw new Error('No mesh found in OBJ');
  if (I.some((i) => !(i >= 0 && i < n))) throw new Error('OBJ face index out of range');
  // weld duplicate positions (seams from UV splits) so sculpting doesn't tear
  const g = new THREE.BufferGeometry();
  g.setAttribute('position', new THREE.BufferAttribute(new Float32Array(P), 3));
  g.setAttribute('color', new THREE.BufferAttribute(new Float32Array(C), 3));
  g.setIndex(I);
  const m = mergeVertices(g.toNonIndexed(), 1e-6);
  const pos = normalize(new Float32Array(m.attributes.position.array));
  return {
    pos,
    index: new Uint32Array(m.index.array),
    paint: hasColor ? new Float32Array(m.attributes.color.array) : null,
  };
}

export function toOBJ(mesh) {
  const { pos, paint, index } = mesh, out = ['# Argile sculpt export'];
  const colored = paint.some((x) => x < 0.999);
  for (let v = 0; v < mesh.n; v++) {
    const x = 3 * v;
    out.push(colored
      ? `v ${pos[x].toFixed(6)} ${pos[x + 1].toFixed(6)} ${pos[x + 2].toFixed(6)} ${toSRGB(paint[x]).toFixed(4)} ${toSRGB(paint[x + 1]).toFixed(4)} ${toSRGB(paint[x + 2]).toFixed(4)}`
      : `v ${pos[x].toFixed(6)} ${pos[x + 1].toFixed(6)} ${pos[x + 2].toFixed(6)}`);
  }
  for (let i = 0; i < index.length; i += 3) out.push(`f ${index[i] + 1} ${index[i + 1] + 1} ${index[i + 2] + 1}`);
  return out.join('\n') + '\n';
}
