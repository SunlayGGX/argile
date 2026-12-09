import * as THREE from 'three';

// Procedural matcaps (no image assets): diffuse + spec + rim, baked onto a sphere.
export const MATCAPS = [
  { name: 'Red Clay', base: [0.78, 0.3, 0.22], spec: 0.25, shine: 30, rim: 0.25 },
  { name: 'Grey Clay', base: [0.66, 0.64, 0.61], spec: 0.15, shine: 20, rim: 0.2 },
  { name: 'Skin', base: [0.88, 0.64, 0.54], spec: 0.2, shine: 25, rim: 0.4 },
  { name: 'Porcelain', base: [0.92, 0.92, 0.94], spec: 0.5, shine: 60, rim: 0.1 },
  { name: 'Jade', base: [0.32, 0.62, 0.48], spec: 0.45, shine: 50, rim: 0.35 },
  { name: 'Metal', base: [0.5, 0.52, 0.56], spec: 0.9, shine: 12, rim: 0.6, metal: true },
];

export function makeMatcap(m, size = 256) {
  const cv = document.createElement('canvas');
  cv.width = cv.height = size;
  const ctx = cv.getContext('2d'), img = ctx.createImageData(size, size);
  const L = new THREE.Vector3(-0.45, 0.6, 0.66).normalize();
  const F = new THREE.Vector3(0.6, -0.4, 0.5).normalize();
  const H = L.clone().add(new THREE.Vector3(0, 0, 1)).normalize();
  for (let y = 0; y < size; y++) for (let x = 0; x < size; x++) {
    let nx = ((x + 0.5) / size) * 2 - 1, ny = 1 - ((y + 0.5) / size) * 2;
    const r = Math.hypot(nx, ny);
    if (r > 1) { nx /= r; ny /= r; }
    const nz = Math.sqrt(Math.max(0, 1 - nx * nx - ny * ny));
    const dl = nx * L.x + ny * L.y + nz * L.z, df = nx * F.x + ny * F.y + nz * F.z;
    const diff = Math.max(0, (dl + 0.25) / 1.25);
    const spec = Math.pow(Math.max(0, nx * H.x + ny * H.y + nz * H.z), m.shine) * m.spec;
    const rim = Math.pow(1 - nz, 3) * m.rim;
    // metal: fake environment (bright sky above, dark ground below)
    const env = m.metal ? 0.35 + 0.65 * THREE.MathUtils.smoothstep(ny * 0.8 + 0.2, -0.1, 0.3) : 0;
    const i = 4 * (y * size + x);
    for (let k = 0; k < 3; k++) {
      const base = m.base[k];
      const c = m.metal
        ? base * (0.15 + 0.7 * diff) * env + spec + rim * 0.5
        : base * (0.14 + 0.8 * diff + 0.12 * Math.max(0, df)) + spec + rim * (0.5 + 0.5 * base);
      img.data[i + k] = Math.min(255, c * 255);
    }
    img.data[i + 3] = 255;
  }
  ctx.putImageData(img, 0, 0);
  const tex = new THREE.CanvasTexture(cv);
  tex.colorSpace = THREE.SRGBColorSpace;
  tex.userData.url = cv.toDataURL();
  return tex;
}
