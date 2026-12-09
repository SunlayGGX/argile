#include "argile.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <numeric>
#include <unordered_map>

#ifndef __wasm__
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <thread>
#endif

namespace argile {

static constexpr uint32_t LEAF_TRIS = 256;       // sculpt chunk size: small enough for cheap per-frame normals/uploads
static constexpr uint32_t NONE = 0xffffffffu;
static constexpr size_t MAX_UNDO = 60;
static constexpr size_t MAX_TOPO_BYTES = (size_t)1 << 30;  // memory budget of the whole undo history

// ---------------------------------------------------------------- threads
#ifndef __wasm__
class Pool {
  std::vector<std::thread> th;
  std::mutex m;
  std::condition_variable cv, done;
  std::function<void(size_t, size_t)> job;
  size_t n = 0, grain = 1;
  std::atomic<size_t> next{0};
  int active = 0;
  uint64_t gen = 0;
  bool quit = false;
  void run() {
    for (;;) {
      size_t b = next.fetch_add(grain);
      if (b >= n) break;
      job(b, std::min(n, b + grain));
    }
  }
public:
  Pool() {
    unsigned k = std::max(2u, std::thread::hardware_concurrency()) - 1;
    for (unsigned i = 0; i < k; i++)
      th.emplace_back([this] {
        uint64_t seen = 0;
        for (;;) {
          {
            std::unique_lock<std::mutex> l(m);
            cv.wait(l, [&] { return quit || gen != seen; });
            if (quit) return;
            seen = gen;
          }
          run();
          std::lock_guard<std::mutex> l(m);
          if (--active == 0) done.notify_all();
        }
      });
  }
  ~Pool() {
    { std::lock_guard<std::mutex> l(m); quit = true; }
    cv.notify_all();
    for (auto& t : th) t.join();
  }
  void parallelFor(size_t count, size_t g, const std::function<void(size_t, size_t)>& fn) {
    if (count <= g || th.empty()) { if (count) fn(0, count); return; }
    {
      std::lock_guard<std::mutex> l(m);
      job = fn; n = count; grain = g; next = 0; active = (int)th.size(); gen++;
    }
    cv.notify_all();
    run();
    std::unique_lock<std::mutex> l(m);
    done.wait(l, [&] { return active == 0; });
  }
};
static Pool& pool() { static Pool p; return p; }
static void pfor(size_t n, size_t grain, const std::function<void(size_t, size_t)>& fn) { pool().parallelFor(n, grain, fn); }
#else
static void pfor(size_t n, size_t, const std::function<void(size_t, size_t)>& fn) { if (n) fn(0, n); }
#endif

// ---------------------------------------------------------------- small math
static inline float dot3(const float* a, const float* b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
static inline void sub3(const float* a, const float* b, float* o) { o[0] = a[0] - b[0]; o[1] = a[1] - b[1]; o[2] = a[2] - b[2]; }
static inline void cross3(const float* a, const float* b, float* o) {
  o[0] = a[1] * b[2] - a[2] * b[1]; o[1] = a[2] * b[0] - a[0] * b[2]; o[2] = a[0] * b[1] - a[1] * b[0];
}
static inline float clampf(float x, float a, float b) { return x < a ? a : (x > b ? b : x); }
static inline bool finite(float x) { uint32_t u; memcpy(&u, &x, 4); return (u & 0x7f800000u) != 0x7f800000u; }  // safe under /fp:fast

static inline float boxDist2(const Node& n, const float* p) {
  float d2 = 0;
  for (int k = 0; k < 3; k++) {
    float d = p[k] < n.mn[k] ? n.mn[k] - p[k] : (p[k] > n.mx[k] ? p[k] - n.mx[k] : 0.f);
    d2 += d * d;
  }
  return d2;
}

static void faceNormal(const float* P, const uint32_t* t, float* out) {
  const float *a = P + 3 * t[0], *b = P + 3 * t[1], *c = P + 3 * t[2];
  float e1[3], e2[3];
  sub3(b, a, e1); sub3(c, a, e2); cross3(e1, e2, out);
}

static void computeNormals(const float* P, uint32_t n, const std::vector<uint32_t>& idx, std::vector<float>& N) {
  N.assign((size_t)n * 3, 0.f);
  for (size_t i = 0; i < idx.size(); i += 3) {
    float f[3];
    faceNormal(P, &idx[i], f);
    for (int k = 0; k < 3; k++) { float* v = &N[3 * idx[i + k]]; v[0] += f[0]; v[1] += f[1]; v[2] += f[2]; }
  }
  for (uint32_t v = 0; v < n; v++) {
    float* x = &N[3 * v];
    float l = std::sqrt(dot3(x, x));
    if (l > 0) { x[0] /= l; x[1] /= l; x[2] /= l; }
  }
}

// ---------------------------------------------------------------- adjacency (CSR)
struct Adj { std::vector<uint32_t> vfStart, vfList, nbStart, nbList; };

static Adj buildAdj(uint32_t n, const std::vector<uint32_t>& idx) {
  Adj a;
  a.vfStart.assign(n + 1, 0);
  for (uint32_t v : idx) a.vfStart[v + 1]++;
  for (uint32_t i = 0; i < n; i++) a.vfStart[i + 1] += a.vfStart[i];
  a.vfList.resize(idx.size());
  std::vector<uint32_t> fill(a.vfStart.begin(), a.vfStart.end() - 1);
  for (size_t i = 0; i < idx.size(); i++) a.vfList[fill[idx[i]]++] = (uint32_t)(i / 3);
  // neighbors: count, then fill, both in parallel; each vertex dedupes in a small local list (valence is small)
  a.nbStart.assign(n + 1, 0);
  auto neighbors = [&](uint32_t v, uint32_t* out, uint32_t* tmp, uint32_t cap) {
    uint32_t c = 0;
    uint32_t* dst = out ? out : tmp;
    for (uint32_t s = a.vfStart[v]; s < a.vfStart[v + 1]; s++) {
      const uint32_t* t = &idx[3 * a.vfList[s]];
      for (int k = 0; k < 3; k++) {
        uint32_t u = t[k];
        if (u == v) continue;
        bool seen = false;
        for (uint32_t q = 0; q < c && !seen; q++) seen = dst[q] == u;
        if (!seen && c < cap) dst[c++] = u;
      }
    }
    return c;
  };
  pfor(n, 16384, [&](size_t b, size_t e) {
    std::vector<uint32_t> tmp;
    for (size_t v = b; v < e; v++) {
      uint32_t cap = 2 * (a.vfStart[v + 1] - a.vfStart[v]) + 2;  // a manifold fan has one neighbor per face, borders one more
      if (tmp.size() < cap) tmp.resize(cap);
      a.nbStart[v + 1] = neighbors((uint32_t)v, nullptr, tmp.data(), cap);
    }
  });
  for (uint32_t i = 0; i < n; i++) a.nbStart[i + 1] += a.nbStart[i];
  a.nbList.resize(a.nbStart[n]);
  pfor(n, 16384, [&](size_t b, size_t e) {
    for (size_t v = b; v < e; v++) neighbors((uint32_t)v, &a.nbList[a.nbStart[v]], nullptr, a.nbStart[v + 1] - a.nbStart[v]);
  });
  return a;
}

// ---------------------------------------------------------------- BVH build
static inline uint32_t mortonSpread(uint32_t v) {  // 10 bits -> every third bit
  v = (v * 0x00010001u) & 0xFF0000FFu; v = (v * 0x00000101u) & 0x0F00F00Fu;
  v = (v * 0x00000011u) & 0xC30C30C3u; v = (v * 0x00000005u) & 0x49249249u;
  return v;
}

// Triangles sorted along a Morton curve of their centroids, then ranges halved: a balanced tree with compact
// leaves, built in about one sort (the dynamic-topology path rebuilds the mesh every frame).
static std::vector<Node> buildBVH(const float* P, const uint32_t* idx, uint32_t nt, uint32_t leafSize, std::vector<uint32_t>& order) {
  std::vector<float> cen((size_t)nt * 3);
  pfor(nt, 65536, [&](size_t b, size_t e) {
    for (size_t t = b; t < e; t++)
      for (int k = 0; k < 3; k++) cen[3 * t + k] = (P[3 * idx[3 * t] + k] + P[3 * idx[3 * t + 1] + k] + P[3 * idx[3 * t + 2] + k]) * (1.f / 3);
  });
  float mn[3] = {1e30f, 1e30f, 1e30f}, mx[3] = {-1e30f, -1e30f, -1e30f};
  for (size_t i = 0; i < cen.size(); i += 3)
    for (int k = 0; k < 3; k++) { mn[k] = std::min(mn[k], cen[i + k]); mx[k] = std::max(mx[k], cen[i + k]); }
  float ext = std::max({mx[0] - mn[0], mx[1] - mn[1], mx[2] - mn[2], 1e-20f}), q = 1023.f / ext;
  std::vector<uint64_t> keys(nt);
  pfor(nt, 65536, [&](size_t b, size_t e) {
    for (size_t t = b; t < e; t++) {
      uint32_t c[3];
      for (int k = 0; k < 3; k++) c[k] = (uint32_t)clampf((cen[3 * t + k] - mn[k]) * q, 0, 1023);
      keys[t] = (uint64_t)(mortonSpread(c[0]) | mortonSpread(c[1]) << 1 | mortonSpread(c[2]) << 2) << 32 | t;
    }
  });
  std::sort(keys.begin(), keys.end());
  order.resize(nt);
  for (uint32_t i = 0; i < nt; i++) order[i] = (uint32_t)keys[i];
  std::vector<Node> nodes;
  nodes.reserve(4 * (nt / std::max(1u, leafSize / 2)) + 8);
  std::function<int(uint32_t, uint32_t, int)> rec = [&](uint32_t s, uint32_t e, int parent) -> int {
    int id = (int)nodes.size();
    nodes.emplace_back();
    nodes[id].parent = parent; nodes[id].tStart = s; nodes[id].tCount = e - s;
    if (e - s <= leafSize) return id;
    uint32_t mid = s + (e - s) / 2;
    int l = rec(s, mid, id);
    int r = rec(mid, e, id);
    nodes[id].left = l; nodes[id].right = r;
    return id;
  };
  if (nt) rec(0, nt, -1);
  return nodes;
}

// Leaf/internal boxes from triangles (idx already in BVH order).
static void fitLeaf(Node& n, const float* P, const uint32_t* idx) {
  for (int k = 0; k < 3; k++) { n.mn[k] = 1e30f; n.mx[k] = -1e30f; }
  for (uint32_t t = n.tStart * 3, e = (n.tStart + n.tCount) * 3; t < e; t++) {
    const float* p = P + 3 * idx[t];
    for (int k = 0; k < 3; k++) { n.mn[k] = std::min(n.mn[k], p[k]); n.mx[k] = std::max(n.mx[k], p[k]); }
  }
}
static void fitInner(std::vector<Node>& nodes, int i) {
  Node &n = nodes[i], &a = nodes[n.left], &b = nodes[n.right];
  for (int k = 0; k < 3; k++) { n.mn[k] = std::min(a.mn[k], b.mn[k]); n.mx[k] = std::max(a.mx[k], b.mx[k]); }
}

// ---------------------------------------------------------------- closest point (remesh projection)
static void closestPtTri(const float* p, const float* a, const float* b, const float* c, float* out, float* bary) {
  float ab[3], ac[3], ap[3], bp[3], cp[3];
  sub3(b, a, ab); sub3(c, a, ac); sub3(p, a, ap);
  float d1 = dot3(ab, ap), d2 = dot3(ac, ap);
  auto set = [&](float u, float v, float w) {
    bary[0] = u; bary[1] = v; bary[2] = w;
    for (int k = 0; k < 3; k++) out[k] = a[k] * u + b[k] * v + c[k] * w;
  };
  if (d1 <= 0 && d2 <= 0) return set(1, 0, 0);
  sub3(p, b, bp);
  float d3 = dot3(ab, bp), d4 = dot3(ac, bp);
  if (d3 >= 0 && d4 <= d3) return set(0, 1, 0);
  float vc = d1 * d4 - d3 * d2;
  if (vc <= 0 && d1 >= 0 && d3 <= 0) { float v = d1 / (d1 - d3); return set(1 - v, v, 0); }
  sub3(p, c, cp);
  float d5 = dot3(ab, cp), d6 = dot3(ac, cp);
  if (d6 >= 0 && d5 <= d6) return set(0, 0, 1);
  float vb = d5 * d2 - d1 * d6;
  if (vb <= 0 && d2 >= 0 && d6 <= 0) { float w = d2 / (d2 - d6); return set(1 - w, 0, w); }
  float va = d3 * d6 - d5 * d4;
  if (va <= 0 && (d4 - d3) >= 0 && (d5 - d6) >= 0) { float w = (d4 - d3) / ((d4 - d3) + (d5 - d6)); return set(0, 1 - w, w); }
  float den = 1.f / (va + vb + vc), v = vb * den, w = vc * den;
  set(1 - v - w, v, w);
}

// ---------------------------------------------------------------- Loop subdivision (canonical order)
struct SubRes { std::vector<float> pos, paint, mask; std::vector<uint32_t> idx; };

static SubRes loopSubdivide(const float* P, uint32_t n, const std::vector<uint32_t>& idx, const float* paint, const float* mask) {
  const uint32_t F = (uint32_t)idx.size() / 3;
  Adj a = buildAdj(n, idx);
  std::vector<int32_t> eid(a.nbList.size(), -1);
  uint32_t E = 0;
  for (uint32_t v = 0; v < n; v++)
    for (uint32_t s = a.nbStart[v]; s < a.nbStart[v + 1]; s++) if (a.nbList[s] > v) eid[s] = (int32_t)E++;
  auto edgeOf = [&](uint32_t x, uint32_t y) -> uint32_t {
    if (x > y) std::swap(x, y);
    for (uint32_t s = a.nbStart[x]; s < a.nbStart[x + 1]; s++) if (a.nbList[s] == y) return (uint32_t)eid[s];
    return 0;
  };
  std::vector<uint32_t> ea(E), eb(E), fe((size_t)F * 3);
  std::vector<float> opp((size_t)E * 3, 0.f);
  std::vector<uint8_t> oppN(E, 0);
  for (uint32_t f = 0; f < F; f++)
    for (int k = 0; k < 3; k++) {
      uint32_t x = idx[3 * f + k], y = idx[3 * f + (k + 1) % 3], o = idx[3 * f + (k + 2) % 3];
      uint32_t e = edgeOf(x, y);
      fe[3 * f + k] = e; ea[e] = std::min(x, y); eb[e] = std::max(x, y);
      for (int c = 0; c < 3; c++) opp[3 * e + c] += P[3 * o + c];
      oppN[e]++;
    }
  SubRes r;
  r.pos.resize((size_t)(n + E) * 3);
  std::vector<uint8_t> boundary(n, 0);
  for (uint32_t e = 0; e < E; e++) if (oppN[e] != 2) boundary[ea[e]] = boundary[eb[e]] = 1;
  pfor(E, 65536, [&](size_t b, size_t en) {
    for (size_t e = b; e < en; e++) {
      const float *pa = P + 3 * ea[e], *pb = P + 3 * eb[e];
      float* o = &r.pos[3 * (n + e)];
      for (int c = 0; c < 3; c++)
        o[c] = oppN[e] == 2 ? 0.375f * (pa[c] + pb[c]) + 0.125f * opp[3 * e + c] : 0.5f * (pa[c] + pb[c]);
    }
  });
  pfor(n, 65536, [&](size_t b, size_t en) {
    for (size_t v = b; v < en; v++) {
      uint32_t val = a.nbStart[v + 1] - a.nbStart[v];
      float* o = &r.pos[3 * v];
      if (boundary[v] || val < 3) { memcpy(o, P + 3 * v, 12); continue; } // shortcut: boundary verts pinned, not Loop's boundary rule
      float beta = val == 3 ? 3.f / 16 : 3.f / (8.f * val), s[3] = {0, 0, 0};
      for (uint32_t q = a.nbStart[v]; q < a.nbStart[v + 1]; q++)
        for (int c = 0; c < 3; c++) s[c] += P[3 * a.nbList[q] + c];
      for (int c = 0; c < 3; c++) o[c] = P[3 * v + c] * (1 - val * beta) + s[c] * beta;
    }
  });
  r.idx.resize((size_t)F * 12);
  for (uint32_t f = 0; f < F; f++) {
    uint32_t x = idx[3 * f], y = idx[3 * f + 1], z = idx[3 * f + 2];
    uint32_t xy = n + fe[3 * f], yz = n + fe[3 * f + 1], zx = n + fe[3 * f + 2];
    uint32_t t[12] = {x, xy, zx, y, yz, xy, z, zx, yz, xy, yz, zx};
    memcpy(&r.idx[12 * f], t, sizeof t);
  }
  if (paint) {
    r.paint.resize((size_t)(n + E) * 3);
    memcpy(r.paint.data(), paint, (size_t)n * 12);
    for (uint32_t e = 0; e < E; e++)
      for (int c = 0; c < 3; c++) r.paint[3 * (n + e) + c] = 0.5f * (paint[3 * ea[e] + c] + paint[3 * eb[e] + c]);
  }
  if (mask) {
    r.mask.resize(n + E);
    memcpy(r.mask.data(), mask, (size_t)n * 4);
    for (uint32_t e = 0; e < E; e++) r.mask[n + e] = 0.5f * (mask[ea[e]] + mask[eb[e]]);
  }
  return r;
}

// Per-vertex tangent frame from a deterministic neighbor, for tangent-space multires detail.
static void frames(const std::vector<float>& P, const std::vector<uint32_t>& idx, std::vector<float>& N, std::vector<float>& T) {
  uint32_t n = (uint32_t)P.size() / 3;
  computeNormals(P.data(), n, idx, N);
  std::vector<uint32_t> first(n, NONE);
  for (size_t i = 0; i < idx.size(); i++) if (first[idx[i]] == NONE) first[idx[i]] = idx[i - i % 3 + (i % 3 + 1) % 3];
  T.resize(P.size());
  for (uint32_t v = 0; v < n; v++) {
    const float *p = &P[3 * v], *nn = &N[3 * v], *q = &P[3 * (first[v] == NONE ? v : first[v])];
    float t[3];
    sub3(q, p, t);
    float d = dot3(t, nn);
    for (int k = 0; k < 3; k++) t[k] -= nn[k] * d;
    float l = std::sqrt(dot3(t, t));
    if (l == 0) l = 1;
    for (int k = 0; k < 3; k++) T[3 * v + k] = t[k] / l;
  }
}

static std::vector<float> encodeDetail(const std::vector<float>& high, const std::vector<float>& base, const std::vector<uint32_t>& idx) {
  std::vector<float> N, T, out(high.size());
  frames(base, idx, N, T);
  for (size_t x = 0; x < high.size(); x += 3) {
    float d[3], b[3];
    sub3(&high[x], &base[x], d);
    cross3(&N[x], &T[x], b);
    out[x] = dot3(d, &T[x]); out[x + 1] = dot3(d, b); out[x + 2] = dot3(d, &N[x]);
  }
  return out;
}

static std::vector<float> decodeDetail(const std::vector<float>& base, const std::vector<float>& det, const std::vector<uint32_t>& idx) {
  std::vector<float> N, T, out(base.size());
  frames(base, idx, N, T);
  for (size_t x = 0; x < base.size(); x += 3) {
    float b[3];
    cross3(&N[x], &T[x], b);
    for (int k = 0; k < 3; k++) out[x + k] = base[x + k] + T[x + k] * det[x] + b[k] * det[x + 1] + N[x + k] * det[x + 2];
  }
  return out;
}

static void taubin(std::vector<float>& P, const Adj& a, int iters) {
  uint32_t n = (uint32_t)P.size() / 3;
  std::vector<float> tmp(P.size());
  for (int it = 0; it < iters * 2; it++) {
    float lam = (it & 1) ? -0.53f : 0.5f;
    pfor(n, 65536, [&](size_t b, size_t e) {
      for (size_t v = b; v < e; v++) {
        uint32_t s0 = a.nbStart[v], s1 = a.nbStart[v + 1];
        for (int k = 0; k < 3; k++) {
          if (s1 == s0) { tmp[3 * v + k] = P[3 * v + k]; continue; }
          float s = 0;
          for (uint32_t q = s0; q < s1; q++) s += P[3 * a.nbList[q] + k];
          tmp[3 * v + k] = P[3 * v + k] + (s / (s1 - s0) - P[3 * v + k]) * lam;
        }
      }
    });
    P.swap(tmp);
  }
}

// Merge vertices at (nearly) the same position; drops degenerate triangles.
static void weld(std::vector<float>& P, std::vector<uint32_t>& idx, std::vector<float>* paint) {
  uint32_t n = (uint32_t)P.size() / 3;
  float mn[3] = {1e30f, 1e30f, 1e30f}, mx[3] = {-1e30f, -1e30f, -1e30f};
  for (uint32_t v = 0; v < n; v++)
    for (int k = 0; k < 3; k++) { mn[k] = std::min(mn[k], P[3 * v + k]); mx[k] = std::max(mx[k], P[3 * v + k]); }
  float q = std::max({mx[0] - mn[0], mx[1] - mn[1], mx[2] - mn[2], 1e-12f}) * 1e-6f;
  std::unordered_map<uint64_t, uint32_t> map;
  map.reserve(n);
  std::vector<uint32_t> remap(n);
  std::vector<float> np, npaint;
  np.reserve(P.size());
  for (uint32_t v = 0; v < n; v++) {
    uint64_t key = 0;
    for (int k = 0; k < 3; k++) key = key * 2097143ull + (uint64_t)(int64_t)std::llround((P[3 * v + k] - mn[k]) / q);
    auto it = map.find(key);
    if (it != map.end()) { remap[v] = it->second; continue; }
    uint32_t id = (uint32_t)(np.size() / 3);
    map.emplace(key, id);
    remap[v] = id;
    np.insert(np.end(), &P[3 * v], &P[3 * v] + 3);
    if (paint) npaint.insert(npaint.end(), &(*paint)[3 * v], &(*paint)[3 * v] + 3);
  }
  std::vector<uint32_t> ni;
  ni.reserve(idx.size());
  for (size_t t = 0; t < idx.size(); t += 3) {
    uint32_t a = remap[idx[t]], b = remap[idx[t + 1]], c = remap[idx[t + 2]];
    if (a != b && b != c && a != c) { ni.push_back(a); ni.push_back(b); ni.push_back(c); }
  }
  P.swap(np); idx.swap(ni);
  if (paint) paint->swap(npaint);
}

// Center at origin, fit in unit sphere.
static void normalizeMesh(std::vector<float>& P) {
  if (P.empty()) return;
  float mn[3] = {1e30f, 1e30f, 1e30f}, mx[3] = {-1e30f, -1e30f, -1e30f};
  for (size_t i = 0; i < P.size(); i += 3)
    for (int k = 0; k < 3; k++) { mn[k] = std::min(mn[k], P[i + k]); mx[k] = std::max(mx[k], P[i + k]); }
  float c[3] = {(mn[0] + mx[0]) / 2, (mn[1] + mx[1]) / 2, (mn[2] + mx[2]) / 2}, r = 0;
  for (size_t i = 0; i < P.size(); i += 3) { float d[3]; sub3(&P[i], c, d); r = std::max(r, dot3(d, d)); }
  float s = r > 0 ? 1.f / std::sqrt(r) : 1.f;
  for (size_t i = 0; i < P.size(); i += 3)
    for (int k = 0; k < 3; k++) P[i + k] = (P[i + k] - c[k]) * s;
}

// ---------------------------------------------------------------- primitives
template <class F>
static void grid(std::vector<float>& P, std::vector<uint32_t>& I, int nu, int nv, bool wrapU, bool wrapV, bool flip, F f) {
  uint32_t base = (uint32_t)P.size() / 3;
  int cu = wrapU ? nu : nu + 1, cv = wrapV ? nv : nv + 1;
  for (int j = 0; j < cv; j++)
    for (int i = 0; i < cu; i++) { float p[3]; f((float)i / nu, (float)j / nv, p); P.insert(P.end(), p, p + 3); }
  auto at = [&](int i, int j) { return base + (uint32_t)((j % cv) * cu + (i % cu)); };
  for (int j = 0; j < nv; j++)
    for (int i = 0; i < nu; i++) {
      uint32_t a = at(i, j), b = at(i + 1, j), c = at(i + 1, j + 1), d = at(i, j + 1);
      if (flip) { uint32_t t[6] = {a, c, b, a, d, c}; I.insert(I.end(), t, t + 6); }
      else { uint32_t t[6] = {a, b, c, a, c, d}; I.insert(I.end(), t, t + 6); }
    }
}

static void makePrimitive(int kind, std::vector<float>& P, std::vector<uint32_t>& I) {
  const float PI = 3.14159265358979f;
  P.clear(); I.clear();
  if (kind == P_SPHERE) {
    const float t = (1 + std::sqrt(5.f)) / 2;
    P = {-1, t, 0, 1, t, 0, -1, -t, 0, 1, -t, 0, 0, -1, t, 0, 1, t, 0, -1, -t, 0, 1, -t, t, 0, -1, t, 0, 1, -t, 0, -1, -t, 0, 1};
    I = {0, 11, 5, 0, 5, 1, 0, 1, 7, 0, 7, 10, 0, 10, 11, 1, 5, 9, 5, 11, 4, 11, 10, 2, 10, 7, 6, 7, 1, 8,
         3, 9, 4, 3, 4, 2, 3, 2, 6, 3, 6, 8, 3, 8, 9, 4, 9, 5, 2, 4, 11, 6, 2, 10, 8, 6, 7, 9, 8, 1};
    for (int s = 0; s < 6; s++) {
      SubRes r = loopSubdivide(P.data(), (uint32_t)P.size() / 3, I, nullptr, nullptr);
      P.swap(r.pos); I.swap(r.idx);
    }
    for (size_t i = 0; i < P.size(); i += 3) { float l = std::sqrt(dot3(&P[i], &P[i])); for (int k = 0; k < 3; k++) P[i + k] /= l; }
    return;
  }
  if (kind == P_CUBE) {
    const int N = 40; const float h = 0.7f;
    for (int ax = 0; ax < 3; ax++)
      for (int s = -1; s <= 1; s += 2)
        grid(P, I, N, N, false, false, s < 0, [&](float u, float v, float* p) {
          p[ax] = s * h; p[(ax + 1) % 3] = (u * 2 - 1) * h; p[(ax + 2) % 3] = (v * 2 - 1) * h;
        });
  } else if (kind == P_CYLINDER) {
    const float R = 0.6f, H = 1.8f;
    const int NU = 128;
    float sn[NU], cs[NU];  // shared trig so side and cap rims weld exactly
    for (int i = 0; i < NU; i++) { sn[i] = R * std::sin(i * 2 * PI / NU); cs[i] = R * std::cos(i * 2 * PI / NU); }
    auto ui = [&](float u) { return (int)std::lround(u * NU) % NU; };
    grid(P, I, NU, 64, true, false, false, [&](float u, float v, float* p) {
      p[0] = sn[ui(u)]; p[1] = v == 1 ? H / 2 : (v - 0.5f) * H; p[2] = cs[ui(u)];
    });
    for (int s = -1; s <= 1; s += 2)
      grid(P, I, NU, 24, true, false, s > 0, [&](float u, float v, float* p) {
        p[0] = v == 1 ? sn[ui(u)] : v * sn[ui(u)]; p[1] = s * H / 2; p[2] = v == 1 ? cs[ui(u)] : v * cs[ui(u)];
      });
  } else if (kind == P_TORUS) {
    const float R = 0.72f, r = 0.3f;
    grid(P, I, 192, 72, true, true, false, [&](float u, float v, float* p) {
      float a = u * 2 * PI, b = v * 2 * PI;
      p[0] = (R + r * std::cos(b)) * std::sin(a); p[1] = r * std::sin(b); p[2] = (R + r * std::cos(b)) * std::cos(a);
    });
  } else {
    grid(P, I, 200, 200, false, false, false, [&](float u, float v, float* p) { p[0] = u * 2 - 1; p[1] = v * 2 - 1; p[2] = 0; });
  }
  weld(P, I, nullptr);
}

// ================================================================ Sculptor
void Sculptor::setMesh(std::vector<float> cpos, std::vector<uint32_t> cidx, std::vector<float> cpaint, std::vector<float> cmask) {
  Level lv;
  lv.n = (uint32_t)cpos.size() / 3;
  lv.idx = std::make_shared<const std::vector<uint32_t>>(cidx);
  levels = {lv};
  L = 0;
  build(std::move(cpos), std::move(cidx), std::move(cpaint), std::move(cmask));
}

void Sculptor::build(std::vector<float>&& cpos, std::vector<uint32_t>&& cidx, std::vector<float>&& cpaint, std::vector<float>&& cmask,
                     const std::vector<std::vector<float>*>& attrs) {
  nv = (uint32_t)cpos.size() / 3;
  nt = (uint32_t)cidx.size() / 3;
  if (cpaint.size() != (size_t)nv * 3) cpaint.assign((size_t)nv * 3, 1.f);
  if (cmask.size() != nv) cmask.assign(nv, 0.f);
  std::vector<uint32_t> order;
  nodes = buildBVH(cpos.data(), cidx.data(), nt, LEAF_TRIS, order);

  // Vertex ownership: first leaf (in DFS order) that references it. Leaves own contiguous vertex ranges.
  std::vector<uint32_t> newIdx(nv, NONE);
  perm.assign(nv, 0); vleaf.assign(nv, 0); faceLeaf.assign(nt, 0); idx.resize((size_t)nt * 3);
  uint32_t cnt = 0, lastLeaf = 0;
  for (uint32_t i = 0; i < nodes.size(); i++) {
    Node& n = nodes[i];
    if (!n.leaf()) continue;
    n.vStart = cnt;
    for (uint32_t t = n.tStart; t < n.tStart + n.tCount; t++)
      for (int k = 0; k < 3; k++) {
        uint32_t ov = cidx[3 * order[t] + k];
        if (newIdx[ov] == NONE) { newIdx[ov] = cnt; perm[cnt] = ov; vleaf[cnt] = i; cnt++; }
        idx[3 * t + k] = newIdx[ov];
      }
    n.vCount = cnt - n.vStart;
    for (uint32_t t = n.tStart; t < n.tStart + n.tCount; t++) faceLeaf[t] = i;
    lastLeaf = i;
  }
  for (uint32_t ov = 0; ov < nv; ov++)  // unreferenced vertices go to the last leaf (they follow its range)
    if (newIdx[ov] == NONE) { newIdx[ov] = cnt; perm[cnt] = ov; vleaf[cnt] = lastLeaf; cnt++; nodes[lastLeaf].vCount++; }

  pos.resize((size_t)nv * 3); paint.resize((size_t)nv * 3); mask.resize(nv);
  for (uint32_t v = 0; v < nv; v++) {
    memcpy(&pos[3 * v], &cpos[3 * perm[v]], 12);
    memcpy(&paint[3 * v], &cpaint[3 * perm[v]], 12);
    mask[v] = cmask[perm[v]];
  }
  for (std::vector<float>* a : attrs) {
    std::vector<float> src(std::move(*a));
    a->resize((size_t)nv * 3);
    for (uint32_t v = 0; v < nv; v++) memcpy(&(*a)[3 * v], &src[3 * perm[v]], 12);
  }
  if (inStroke) cur = UndoEntry();  // its vertex ids are stale (dynamic topology); the stroke's undo is a snapshot
  Adj a = buildAdj(nv, idx);
  vfStart.swap(a.vfStart); vfList.swap(a.vfList); nbStart.swap(a.nbStart); nbList.swap(a.nbList);
  computeAllNormals();
  col.resize(nv);
  for (uint32_t v = 0; v < nv; v++) packColor(v);
  refitAll();

  vstamp.assign(nv, 0);
  leafGeomStamp.assign(nodes.size(), 0); leafColorStamp.assign(nodes.size(), 0);
  leafStamp.assign(nodes.size(), 0); leafStrokeStamp.assign(nodes.size(), 0);
  touchStamp.assign(nv, 0); recIdx.assign(nv, -1);
  geomLeaves.clear(); colorLeaves.clear(); strokeLeaves.clear(); ranges.clear(); grabs.clear();
  gen = 1;  // strokeId keeps counting: touchStamp is 0 here and a stroke in progress must keep recording
  iperm.swap(newIdx);
  foreignStart.assign(nodes.size() + 1, 0); foreignList.clear();
  for (uint32_t i = 0; i < nodes.size(); i++) {
    const Node& n = nodes[i];
    if (n.leaf())
      for (uint32_t t = n.tStart * 3; t < (n.tStart + n.tCount) * 3; t++) {
        uint32_t u = idx[t];
        if (vleaf[u] != i && vstamp[u] != i + 1) { vstamp[u] = i + 1; foreignList.push_back(u); }
      }
    foreignStart[i + 1] = (uint32_t)foreignList.size();
  }
  std::fill(vstamp.begin(), vstamp.end(), 0u);
  topoVersion++;
}

std::vector<float> Sculptor::canon(const std::vector<float>& a, int comps) const {
  std::vector<float> out(a.size());
  for (uint32_t v = 0; v < nv; v++) memcpy(&out[(size_t)perm[v] * comps], &a[(size_t)v * comps], comps * 4);
  return out;
}

void Sculptor::computeAllNormals() {
  fn.resize((size_t)nt * 3);
  nrm.resize((size_t)nv * 3);
  pfor(nt, 65536, [&](size_t b, size_t e) { for (size_t t = b; t < e; t++) faceNormal(pos.data(), &idx[3 * t], &fn[3 * t]); });
  pfor(nv, 65536, [&](size_t b, size_t e) {
    for (size_t v = b; v < e; v++) {
      float s[3] = {0, 0, 0};
      for (uint32_t q = vfStart[v]; q < vfStart[v + 1]; q++) { const float* f = &fn[3 * vfList[q]]; s[0] += f[0]; s[1] += f[1]; s[2] += f[2]; }
      float l = std::sqrt(dot3(s, s));
      if (l == 0) l = 1;
      nrm[3 * v] = s[0] / l; nrm[3 * v + 1] = s[1] / l; nrm[3 * v + 2] = s[2] / l;
    }
  });
}

void Sculptor::packColor(uint32_t v) {
  auto b = [](float x) { return (uint32_t)(clampf(x, 0, 1) * 255.f + 0.5f); };
  col[v] = b(paint[3 * v]) | (b(paint[3 * v + 1]) << 8) | (b(paint[3 * v + 2]) << 16) | (b(mask[v]) << 24);
}

void Sculptor::refitLeaf(uint32_t i) { fitLeaf(nodes[i], pos.data(), idx.data()); }

void Sculptor::refitUp(const std::vector<uint32_t>& leaves) {
  for (uint32_t l : leaves) {
    refitLeaf(l);
    for (int p = nodes[l].parent; p >= 0; p = nodes[p].parent) fitInner(nodes, p);
  }
}

void Sculptor::refitAll() {
  pfor(nodes.size(), 64, [&](size_t b, size_t e) { for (size_t i = b; i < e; i++) if (nodes[i].leaf()) fitLeaf(nodes[i], pos.data(), idx.data()); });
  for (int i = (int)nodes.size() - 1; i >= 0; i--) if (!nodes[i].leaf()) fitInner(nodes, i);  // children come after parents
}

// ---------------------------------------------------------------- queries
void Sculptor::gather(const float c[3], float r) {
  sel.clear(); seld.clear(); touchedLeaves.clear();
  if (nodes.empty()) return;
  const float r2 = r * r, inv = 1.f / r2;
  int stack[128], sp = 0;
  stack[sp++] = 0;
  const float* P = pos.data();
  while (sp) {
    const Node& n = nodes[stack[--sp]];
    if (boxDist2(n, c) > r2) continue;
    if (!n.leaf()) { stack[sp++] = n.left; stack[sp++] = n.right; continue; }
    touchedLeaves.push_back((uint32_t)(&n - nodes.data()));
    const float cx = c[0], cy = c[1], cz = c[2];
    for (uint32_t v = n.vStart, e = n.vStart + n.vCount; v < e; v++) {
      float dx = P[3 * v] - cx, dy = P[3 * v + 1] - cy, dz = P[3 * v + 2] - cz;
      float d2 = dx * dx + dy * dy + dz * dz;
      if (d2 < r2) { sel.push_back(v); seld.push_back(d2 * inv); }
    }
  }
}

bool Sculptor::raycast(const float o[3], const float d[3], Hit& hit) const {
  if (nodes.empty()) return false;
  float inv[3];
  for (int k = 0; k < 3; k++) inv[k] = 1.f / (std::fabs(d[k]) > 1e-12f ? d[k] : (d[k] < 0 ? -1e-12f : 1e-12f));
  auto slab = [&](const Node& n) {
    float t0 = 0, t1 = 1e30f;
    for (int k = 0; k < 3; k++) {
      float a = (n.mn[k] - o[k]) * inv[k], b = (n.mx[k] - o[k]) * inv[k];
      if (a > b) std::swap(a, b);
      t0 = std::max(t0, a); t1 = std::min(t1, b);
    }
    return t0 <= t1 ? t0 : 1e30f;
  };
  float best = 1e30f;
  int stack[128], sp = 0;
  stack[sp++] = 0;
  const float* P = pos.data();
  while (sp) {
    const Node& n = nodes[stack[--sp]];
    if (slab(n) >= best) continue;
    if (!n.leaf()) {
      float tl = slab(nodes[n.left]), tr = slab(nodes[n.right]);
      if (tl < tr) { if (tr < best) stack[sp++] = n.right; if (tl < best) stack[sp++] = n.left; }
      else { if (tl < best) stack[sp++] = n.left; if (tr < best) stack[sp++] = n.right; }
      continue;
    }
    for (uint32_t t = n.tStart; t < n.tStart + n.tCount; t++) {  // Moller-Trumbore, double sided
      const float *a = P + 3 * idx[3 * t], *b = P + 3 * idx[3 * t + 1], *c = P + 3 * idx[3 * t + 2];
      float e1[3], e2[3], pv[3], tv[3], qv[3];
      sub3(b, a, e1); sub3(c, a, e2); cross3(d, e2, pv);
      float det = dot3(e1, pv);
      if (std::fabs(det) < 1e-14f) continue;
      float id = 1.f / det;
      sub3(o, a, tv);
      float u = dot3(tv, pv) * id;
      if (u < 0 || u > 1) continue;
      cross3(tv, e1, qv);
      float v = dot3(d, qv) * id;
      if (v < 0 || u + v > 1) continue;
      float tt = dot3(e2, qv) * id;
      if (tt > 1e-7f && tt < best) best = tt;
    }
  }
  if (best >= 1e30f) return false;
  hit.t = best;
  for (int k = 0; k < 3; k++) hit.p[k] = o[k] + d[k] * best;
  return true;
}

void Sculptor::bounds(float out[4]) const {
  if (nodes.empty()) { out[0] = out[1] = out[2] = 0; out[3] = 1; return; }
  const Node& r = nodes[0];
  float h[3];
  for (int k = 0; k < 3; k++) { out[k] = (r.mn[k] + r.mx[k]) / 2; h[k] = (r.mx[k] - r.mn[k]) / 2; }
  out[3] = std::sqrt(dot3(h, h));
}

// ---------------------------------------------------------------- strokes
void Sculptor::setFalloff(float focal) {
  if (focal == lutFocal) return;
  lutFocal = focal;
  float ex = std::exp(-focal * 1.5f);
  for (int i = 0; i < 1024; i++) {
    float t = std::pow(std::sqrt(i / 1023.f), ex), u = 1 - t;
    lut[i] = i == 1023 ? 0.f : u * u * (3 - 2 * u);
  }
}

void Sculptor::rec(uint32_t v) {
  if (touchStamp[v] == strokeId) return;
  touchStamp[v] = strokeId;
  recIdx[v] = (int32_t)cur.v.size();
  cur.v.push_back(v);
  cur.pos.insert(cur.pos.end(), &pos[3 * v], &pos[3 * v] + 3);
  cur.paint.insert(cur.paint.end(), &paint[3 * v], &paint[3 * v] + 3);
  cur.mask.push_back(mask[v]);
}

void Sculptor::strokeBegin(bool topology) {
  if (inStroke) strokeEnd();
  if (topology) pushTopo();
  strokeTopo = topology;
  inStroke = true;
  strokeId++;
  cur = UndoEntry();
}

void Sculptor::strokeEnd() {
  if (!inStroke) return;
  inStroke = false;
  grabs.clear();
  refitUp(strokeLeaves);  // exact boxes again after the grow-only updates
  strokeLeaves.clear();
  commitStroke();
  if (strokeTopo) changes++;  // undo is the snapshot taken at strokeBegin
  else if (!cur.v.empty()) {
    for (uint32_t& v : cur.v) v = perm[v];  // canonical: a later snapshot restore rebuilds the node order
    pushUndo(std::move(cur));
  }
  strokeTopo = false;
  cur = UndoEntry();
}

// ---------------------------------------------------------------- layers
std::vector<std::vector<float>*> Sculptor::layerAttrs() {
  std::vector<std::vector<float>*> a;
  if (layers.empty()) return a;
  a.push_back(&base);
  for (Layer& l : layers) a.push_back(&l.d);
  return a;
}

void Sculptor::commitStroke() {
  if (layers.empty() || cur.v.empty()) return;
  int li = active >= 0 && active < (int)layers.size() && layers[active].effective() > 1e-3f ? active : -1;
  std::vector<float>& src = li >= 0 ? layers[li].d : base;
  float k = li >= 0 ? 1.f / layers[li].effective() : 1.f;
  cur.layer = li;
  cur.src.resize(cur.v.size() * 3);
  for (size_t i = 0; i < cur.v.size(); i++) {
    uint32_t v = cur.v[i];
    for (int c = 0; c < 3; c++) {
      cur.src[3 * i + c] = src[3 * v + c];
      src[3 * v + c] += (pos[3 * v + c] - cur.pos[3 * i + c]) * k;
    }
  }
}

void Sculptor::sourcesToPos(uint32_t v) {
  float p[3] = {base[3 * v], base[3 * v + 1], base[3 * v + 2]};
  for (const Layer& l : layers) {
    float e = l.effective();
    if (e != 0) for (int c = 0; c < 3; c++) p[c] += l.d[3 * v + c] * e;
  }
  memcpy(&pos[3 * v], p, 12);
}

void Sculptor::markAllGeom() { for (uint32_t i = 0; i < nodes.size(); i++) if (nodes[i].leaf()) markGeom(i); }

void Sculptor::allSourcesToPos() {
  if (layers.empty()) return;
  pfor(nv, 65536, [&](size_t b, size_t e) { for (size_t v = b; v < e; v++) sourcesToPos((uint32_t)v); });
  markAllGeom();
  refitAll();  // raycast and gather need boxes that contain the new positions now, not after the next update()
}

void Sculptor::bakeLayers() { layers.clear(); std::vector<float>().swap(base); active = -1; }

void Sculptor::addLayer() {
  if (!nt || busy() || layers.size() >= MAX_LAYERS) return;
  pushTopo();
  if (layers.empty()) base = pos;
  Layer l;
  char name[32];
  snprintf(name, sizeof name, "Layer %d", (int)layers.size() + 1);
  l.name = name;
  l.d.assign((size_t)nv * 3, 0.f);
  layers.push_back(std::move(l));
  active = (int)layers.size() - 1;
}

void Sculptor::deleteLayer(int i) {
  if (i < 0 || i >= (int)layers.size() || busy()) return;
  pushTopo();
  layers.erase(layers.begin() + i);
  if (layers.empty()) { pos = base; markAllGeom(); refitAll(); bakeLayers(); }
  else allSourcesToPos();
  if (active == i) active = -1;
  else if (active > i) active--;
}

void Sculptor::mergeLayers() {
  if (layers.empty() || busy()) return;
  pushTopo();
  bakeLayers();
}

void Sculptor::setLayerStrength(int i, float s) {
  if (i < 0 || i >= (int)layers.size() || busy() || layers[i].strength == s) return;
  layers[i].strength = s;
  allSourcesToPos();
  changes++;
}

void Sculptor::setLayerVisible(int i, bool on) {
  if (i < 0 || i >= (int)layers.size() || busy() || layers[i].visible == on) return;
  layers[i].visible = on;
  allSourcesToPos();
  changes++;
}

void Sculptor::dab(int brush, const float c[3], float r, float s, float sign, float focal, const float rgb[3]) {
  if (!nt || r <= 0) return;
  bool own = !inStroke;
  if (own) strokeBegin();
  gather(c, r);
  const size_t n = sel.size();
  if (n) {
    setFalloff(focal);
    w.resize(n);
    const bool useMask = brush != B_MASK;
    float* P = pos.data();
    const uint32_t* S = sel.data();
    // Weights + falloff-weighted area normal/center (ignoring mask so masked areas still define the plane).
    constexpr size_t G = 16384;
    const size_t chunks = (n + G - 1) / G;
    std::vector<float> part(chunks * 7, 0.f);
    const bool useAlpha = alphaN > 1;
    const float ir = 1.f / r, an1 = (float)(alphaN - 1);
    auto alphaAt = [&](const float* p) {  // bilinear; the dab square [-r, r]^2 in the alpha frame maps to the image
      float d[3];
      sub3(p, c, d);
      float x = (dot3(d, aRight) * ir + 1) * 0.5f * an1, y = (1 - dot3(d, aUp) * ir) * 0.5f * an1;
      if (x < 0 || y < 0 || x > an1 || y > an1) return 0.f;
      int x0 = std::min((int)x, alphaN - 2), y0 = std::min((int)y, alphaN - 2);
      float fx = x - x0, fy = y - y0;
      const float* a = &alpha[(size_t)y0 * alphaN + x0];
      return (a[0] * (1 - fx) + a[1] * fx) * (1 - fy) + (a[alphaN] * (1 - fx) + a[alphaN + 1] * fx) * fy;
    };
    pfor(chunks, 1, [&](size_t cb, size_t ce) {
      const float* M = mask.data();
      const float* NR = nrm.data();
      const float* SD = seld.data();
      float* W = w.data();
      for (size_t ch = cb; ch < ce; ch++) {
        float a0 = 0, a1 = 0, a2 = 0, a3 = 0, a4 = 0, a5 = 0, a6 = 0;  // locals: no aliasing with W stores
        for (size_t i = ch * G, e = std::min(n, i + G); i < e; i++) {
          uint32_t v = S[i];
          float f = lut[(int)(SD[i] * 1023.f)];
          W[i] = useMask ? f * (1 - M[v]) : f;
          if (useAlpha) W[i] *= alphaAt(P + 3 * v);
          const float *nn = NR + 3 * v, *p = P + 3 * v;
          a0 += nn[0] * f; a1 += nn[1] * f; a2 += nn[2] * f;
          a3 += p[0] * f; a4 += p[1] * f; a5 += p[2] * f; a6 += f;
        }
        float* acc = &part[ch * 7];
        acc[0] = a0; acc[1] = a1; acc[2] = a2; acc[3] = a3; acc[4] = a4; acc[5] = a5; acc[6] = a6;
      }
    });
    float an[3] = {0, 0, 0}, ac[3] = {0, 0, 0}, wsum = 0;
    for (size_t ch = 0; ch < chunks; ch++) {
      for (int k = 0; k < 3; k++) { an[k] += part[ch * 7 + k]; ac[k] += part[ch * 7 + 3 + k]; }
      wsum += part[ch * 7 + 6];
    }
    float al = std::sqrt(dot3(an, an));
    if (wsum > 0 && al > 0) {
      for (int k = 0; k < 3; k++) { ac[k] /= wsum; an[k] /= al; }
      for (size_t i = 0; i < n; i++) if (w[i] > 0) rec(S[i]);

      if (brush == B_MASK || brush == B_PAINT) {
        for (size_t i = 0; i < n; i++) {
          uint32_t v = S[i];
          if (brush == B_MASK) mask[v] = clampf(mask[v] + w[i] * s * sign, 0, 1);
          else {
            float k = std::min(1.f, w[i] * s);
            for (int q = 0; q < 3; q++) paint[3 * v + q] += (rgb[q] - paint[3 * v + q]) * k;
          }
          packColor(v);
          markColor(v);
        }
      } else {
        if (brush == B_SMOOTH) {  // Jacobi: neighbors read before any write
          tmp.resize(n * 3);
          const float k = std::min(1.f, s * 1.2f);
          pfor(n, G, [&](size_t b, size_t e) {
            for (size_t i = b; i < e; i++) {
              uint32_t v = S[i];
              const float* p = &P[3 * v];
              float* o = &tmp[3 * i];
              o[0] = p[0]; o[1] = p[1]; o[2] = p[2];
              uint32_t s0 = nbStart[v], s1 = nbStart[v + 1];
              float wt = w[i] * k;
              if (s1 == s0 || wt <= 0) continue;
              float sx = 0, sy = 0, sz = 0;
              for (uint32_t j = s0; j < s1; j++) { const float* q = &P[3 * nbList[j]]; sx += q[0]; sy += q[1]; sz += q[2]; }
              float inv = 1.f / (s1 - s0);
              o[0] += (sx * inv - p[0]) * wt; o[1] += (sy * inv - p[1]) * wt; o[2] += (sz * inv - p[2]) * wt;
            }
          });
          pfor(n, G, [&](size_t b, size_t e) { for (size_t i = b; i < e; i++) memcpy(&P[3 * S[i]], &tmp[3 * i], 12); });
        } else {
          float pn[3] = {an[0] * sign, an[1] * sign, an[2] * sign}, q[3] = {ac[0], ac[1], ac[2]};
          if (brush == B_CLAY || brush == B_CLAYBUILD) {
            float off = r * (brush == B_CLAY ? 0.08f : 0.14f) * s;
            for (int k = 0; k < 3; k++) q[k] += pn[k] * off;
          }
          const float layerH = r * 0.12f * s * sign;
          const float* origin = cur.pos.data();
          pfor(n, G, [&](size_t b, size_t e) {
            for (size_t i = b; i < e; i++) {
              float wi = w[i];
              if (wi <= 0) continue;
              uint32_t v = S[i];
              float* p = &P[3 * v];
              switch (brush) {
                case B_STANDARD: { float a = r * 0.05f * s * sign * wi; for (int k = 0; k < 3; k++) p[k] += an[k] * a; break; }
                case B_INFLATE: { float a = r * 0.04f * s * sign * wi; for (int k = 0; k < 3; k++) p[k] += nrm[3 * v + k] * a; break; }
                case B_CLAY: case B_CLAYBUILD: {
                  float d = (p[0] - q[0]) * pn[0] + (p[1] - q[1]) * pn[1] + (p[2] - q[2]) * pn[2];
                  if (d < 0) { float a = d * std::min(1.f, wi * (brush == B_CLAY ? 0.5f : 0.8f)); for (int k = 0; k < 3; k++) p[k] -= pn[k] * a; }
                  break;
                }
                case B_FLATTEN: case B_POLISH: {
                  float d = (p[0] - ac[0]) * an[0] + (p[1] - ac[1]) * an[1] + (p[2] - ac[2]) * an[2];
                  if (brush == B_POLISH && d * sign < 0) break;  // polish trims peaks (fills valleys inverted)
                  float a = d * std::min(1.f, wi * s * 0.6f);
                  for (int k = 0; k < 3; k++) p[k] -= an[k] * a;
                  break;
                }
                case B_PINCH: case B_CREASE: {
                  float t[3] = {c[0] - p[0], c[1] - p[1], c[2] - p[2]};
                  float dn = dot3(t, an);
                  float k = (brush == B_PINCH ? 0.25f * sign : 0.3f) * s * wi;
                  for (int j = 0; j < 3; j++) p[j] += (t[j] - an[j] * dn) * k;
                  if (brush == B_CREASE) { float a = -r * 0.05f * s * sign * wi * wi; for (int j = 0; j < 3; j++) p[j] += an[j] * a; }
                  break;
                }
                case B_LAYER: {  // raise to a fixed height above the stroke-start surface
                  const float* o = origin + 3 * (size_t)recIdx[v];
                  float cd = (p[0] - o[0]) * an[0] + (p[1] - o[1]) * an[1] + (p[2] - o[2]) * an[2];
                  float want = layerH * wi;
                  if (sign > 0 ? want > cd : want < cd) for (int k = 0; k < 3; k++) p[k] += an[k] * (want - cd);
                  break;
                }
              }
            }
          });
        }
        afterMove(S, n, touchedLeaves);
      }
    }
  }
  if (own) strokeEnd();
}

int Sculptor::grabBegin(const float c[3], float r, float focal) {
  if (!nt) return -1;
  gather(c, r);
  setFalloff(focal);
  Grab g;
  for (size_t i = 0; i < sel.size(); i++) {
    uint32_t v = sel[i];
    float wt = lut[(int)(seld[i] * 1023.f)] * (1 - mask[v]);
    if (wt <= 0) continue;
    rec(v);
    g.v.push_back(v); g.w.push_back(wt);
    g.orig.insert(g.orig.end(), &pos[3 * v], &pos[3 * v] + 3);
  }
  g.leaves = touchedLeaves;
  grabs.push_back(std::move(g));
  return (int)grabs.size() - 1;
}

void Sculptor::grabMove(int gi, const float d[3]) {
  if (gi < 0 || gi >= (int)grabs.size()) return;
  Grab& g = grabs[gi];
  for (size_t i = 0; i < g.v.size(); i++)
    for (int k = 0; k < 3; k++) pos[3 * g.v[i] + k] = g.orig[3 * i + k] + d[k] * g.w[i];
  afterMove(g.v.data(), g.v.size(), g.leaves);
}

void Sculptor::snake(const float c[3], float r, float focal, const float d[3]) {
  if (!nt) return;
  gather(c, r);
  setFalloff(focal);
  for (size_t i = 0; i < sel.size(); i++) {
    uint32_t v = sel[i];
    float wt = lut[(int)(seld[i] * 1023.f)] * (1 - mask[v]);
    if (wt <= 0) continue;
    rec(v);
    for (int k = 0; k < 3; k++) pos[3 * v + k] += d[k] * wt;
  }
  afterMove(sel.data(), sel.size(), touchedLeaves);
}

int Sculptor::pickVertex(const float p[3], float maxDist) const {
  if (nodes.empty()) return -1;
  float best = maxDist * maxDist;
  int bv = -1, stack[128], sp = 0;
  stack[sp++] = 0;
  while (sp) {
    const Node& n = nodes[stack[--sp]];
    if (boxDist2(n, p) > best) continue;
    if (!n.leaf()) { stack[sp++] = n.left; stack[sp++] = n.right; continue; }
    for (uint32_t v = n.vStart; v < n.vStart + n.vCount; v++) {
      float d[3];
      sub3(&pos[3 * v], p, d);
      float d2 = dot3(d, d);
      if (d2 <= best) { best = d2; bv = (int)v; }
    }
  }
  return bv;
}

int Sculptor::grabVertex(int v) {
  if (v < 0 || v >= (int)nv || mask[v] >= 1) return -1;
  Grab g;
  rec((uint32_t)v);
  g.v.push_back((uint32_t)v); g.w.push_back(1 - mask[v]);
  g.orig.insert(g.orig.end(), &pos[3 * v], &pos[3 * v] + 3);
  for (uint32_t q = vfStart[v]; q < vfStart[v + 1]; q++) {  // every leaf with a triangle on v
    uint32_t l = faceLeaf[vfList[q]];
    if (std::find(g.leaves.begin(), g.leaves.end(), l) == g.leaves.end()) g.leaves.push_back(l);
  }
  grabs.push_back(std::move(g));
  return (int)grabs.size() - 1;
}

// ---------------------------------------------------------------- alpha
void Sculptor::setAlpha(const float* img, int size) {
  alphaN = img && size > 1 ? size : 0;
  alpha.assign(img, img + (size_t)alphaN * alphaN);
}
void Sculptor::setAlphaFrame(const float right[3], const float up[3]) { memcpy(aRight, right, 12); memcpy(aUp, up, 12); }

// ---------------------------------------------------------------- transform
void Sculptor::transformBegin() {
  if (!nt || inStroke || inTransform) return;
  inTransform = true;
  if (layers.empty()) {  // stroke-style undo of every vertex; cur.pos[3v] is vertex v's start position
    strokeBegin();
    for (uint32_t v = 0; v < nv; v++) rec(v);
  } else {               // with layers the base and every layer move: snapshot undo, keep the start values
    pushTopo();
    tBase = base;
    tLayers.clear();
    for (const Layer& l : layers) tLayers.push_back(l.d);
  }
}

void Sculptor::transformApply(const float m[12]) {
  if (!inTransform) return;
  const bool lay = !layers.empty();
  pfor(nv, 16384, [&](size_t b, size_t e) {
    for (size_t v = b; v < e; v++) {
      float w = 1 - mask[v];
      auto affine = [&](const float* o, float* out, bool linearOnly) {
        for (int r = 0; r < 3; r++) {
          float t = m[4 * r] * o[0] + m[4 * r + 1] * o[1] + m[4 * r + 2] * o[2] + (linearOnly ? 0.f : m[4 * r + 3]);
          out[r] = o[r] + (t - o[r]) * w;
        }
      };
      if (!lay) { affine(&cur.pos[3 * v], &pos[3 * v], false); continue; }
      affine(&tBase[3 * v], &base[3 * v], false);
      for (size_t i = 0; i < layers.size(); i++) affine(&tLayers[i][3 * v], &layers[i].d[3 * v], true);
      sourcesToPos((uint32_t)v);
    }
  });
  markAllGeom();
  refitAll();
}

void Sculptor::transformEnd() {
  if (!inTransform) return;
  inTransform = false;
  if (layers.empty()) strokeEnd();
  else { std::vector<float>().swap(tBase); tLayers.clear(); changes++; }
}

void Sculptor::pivot(float out[3]) const {
  float mn[3] = {1e30f, 1e30f, 1e30f}, mx[3] = {-1e30f, -1e30f, -1e30f};
  for (uint32_t v = 0; v < nv; v++) {
    if (mask[v] >= 0.5f) continue;
    for (int k = 0; k < 3; k++) { mn[k] = std::min(mn[k], pos[3 * v + k]); mx[k] = std::max(mx[k], pos[3 * v + k]); }
  }
  if (mn[0] > mx[0]) { float b[4]; bounds(b); memcpy(out, b, 12); return; }
  for (int k = 0; k < 3; k++) out[k] = (mn[k] + mx[k]) / 2;
}

// ---------------------------------------------------------------- dynamic topology
// Red-green refinement: every long edge near the dabs gets a midpoint, and each triangle is split by how many of
// its edges were split (1 -> 2, 2 -> 3, 3 -> 4), which keeps the mesh conforming. Several passes run on plain
// arrays (only the children of split triangles are checked again), then the mesh is rebuilt once.
// shortcut: split only, no edge collapse; triangles do not get coarser again (smooth or remesh for that).
bool Sculptor::refine(const float* C, size_t count, float r, float maxEdge, uint32_t maxTris) {
  if (!nt || !count || maxEdge <= 0 || r <= 0) return false;
  const float r2 = r * r, e2 = maxEdge * maxEdge;
  std::vector<uint32_t> cand;  // triangles to check for long edges
  {
    std::vector<uint8_t> inReg(nt, 0);
    for (size_t ci = 0; ci < count; ci++) {
      const float* cc = C + 3 * ci;
      int stack[128], sp = 0;
      stack[sp++] = 0;
      while (sp) {
        const Node& n = nodes[stack[--sp]];
        if (boxDist2(n, cc) > r2) continue;
        if (!n.leaf()) { stack[sp++] = n.left; stack[sp++] = n.right; continue; }
        for (uint32_t t = n.tStart; t < n.tStart + n.tCount; t++) {
          if (inReg[t]) continue;
          for (int k = 0; k < 3; k++) {
            float d[3];
            sub3(&pos[3 * idx[3 * t + k]], cc, d);
            if (dot3(d, d) < r2) { inReg[t] = 1; cand.push_back(t); break; }
          }
        }
      }
    }
  }
  std::vector<float> P, PA, M;
  std::vector<uint32_t> I;
  std::vector<std::vector<float>> extra;
  bool copied = false;
  uint32_t n = nv, T = nt;
  auto key = [](uint32_t a, uint32_t b) { if (a > b) std::swap(a, b); return ((uint64_t)a << 32) | b; };
  for (int pass = 0; pass < 6 && !cand.empty(); pass++) {
    const float* PP = copied ? P.data() : pos.data();
    const uint32_t* II = copied ? I.data() : idx.data();
    std::unordered_map<uint64_t, uint32_t> mid;
    std::vector<uint8_t> endp(n, 0);
    uint32_t nn = n;
    for (uint32_t t : cand)
      for (int k = 0; k < 3; k++) {
        uint32_t a = II[3 * t + k], b = II[3 * t + (k + 1) % 3];
        float d[3];
        sub3(PP + 3 * a, PP + 3 * b, d);
        if (dot3(d, d) > e2 && mid.emplace(key(a, b), nn).second) { nn++; endp[a] = endp[b] = 1; }
      }
    if (mid.empty() || (uint64_t)T + 3 * mid.size() > maxTris) break;
    if (!copied) {
      commitStroke();  // layer sources must hold the stroke so far before the arrays are rebuilt
      P = pos; PA = paint; M = mask; I = idx;
      if (!layers.empty()) { extra.push_back(base); for (const Layer& l : layers) extra.push_back(l.d); }
      copied = true;
    }
    P.resize((size_t)nn * 3); PA.resize((size_t)nn * 3); M.resize(nn);
    for (auto& x : extra) x.resize((size_t)nn * 3);
    for (const auto& [k, m] : mid) {
      uint32_t a = (uint32_t)(k >> 32), b = (uint32_t)k;
      for (int c = 0; c < 3; c++) {
        P[3 * m + c] = 0.5f * (P[3 * a + c] + P[3 * b + c]);
        PA[3 * m + c] = 0.5f * (PA[3 * a + c] + PA[3 * b + c]);
        for (auto& x : extra) x[3 * m + c] = 0.5f * (x[3 * a + c] + x[3 * b + c]);
      }
      M[m] = 0.5f * (M[a] + M[b]);
    }
    std::vector<uint32_t> J, kids;
    J.reserve(I.size() + mid.size() * 9);
    auto emit = [&](uint32_t x, uint32_t y, uint32_t z) { kids.push_back((uint32_t)(J.size() / 3)); J.push_back(x); J.push_back(y); J.push_back(z); };
    auto d2 = [&](uint32_t x, uint32_t y) { float d[3]; sub3(&P[3 * x], &P[3 * y], d); return dot3(d, d); };
    for (uint32_t t = 0; t < T; t++) {
      const uint32_t* tv = &I[3 * t];
      uint32_t ms[3] = {NONE, NONE, NONE};
      int ns = 0;
      if (endp[tv[0]] + endp[tv[1]] + endp[tv[2]] >= 2)
        for (int k = 0; k < 3; k++) {
          auto it = mid.find(key(tv[k], tv[(k + 1) % 3]));
          if (it != mid.end()) { ms[k] = it->second; ns++; }
        }
      if (ns == 0) { J.insert(J.end(), tv, tv + 3); continue; }
      if (ns == 3) {
        emit(tv[0], ms[0], ms[2]); emit(ms[0], tv[1], ms[1]); emit(ms[2], ms[1], tv[2]); emit(ms[0], ms[1], ms[2]);
      } else if (ns == 1) {
        int k = ms[0] != NONE ? 0 : ms[1] != NONE ? 1 : 2;
        uint32_t x = tv[k], y = tv[(k + 1) % 3], z = tv[(k + 2) % 3], m = ms[k];
        emit(x, m, z); emit(m, y, z);
      } else {  // two splits: rotate so the unsplit edge is z -> x
        int k = ms[0] == NONE ? 0 : ms[1] == NONE ? 1 : 2;
        uint32_t x = tv[(k + 1) % 3], y = tv[(k + 2) % 3], z = tv[k], m1 = ms[(k + 1) % 3], m2 = ms[(k + 2) % 3];
        emit(m1, y, m2);
        if (d2(x, m2) <= d2(m1, z)) { emit(x, m1, m2); emit(x, m2, z); }
        else { emit(x, m1, z); emit(m1, m2, z); }
      }
    }
    I.swap(J);
    T = (uint32_t)(I.size() / 3);
    n = nn;
    cand.clear();  // next pass: the new triangles that are still near a dab
    for (uint32_t t : kids)
      for (int k = 0; k < 3; k++) {
        const float* q = &P[3 * I[3 * t + k]];
        bool nearDab = false;
        for (size_t ci = 0; ci < count && !nearDab; ci++) { float d[3]; sub3(q, C + 3 * ci, d); nearDab = dot3(d, d) < r2; }
        if (nearDab) { cand.push_back(t); break; }
      }
  }
  if (!copied) return false;
  Level lv;
  lv.n = n;
  lv.idx = std::make_shared<const std::vector<uint32_t>>(I);
  levels = {lv};
  L = 0;
  std::vector<std::vector<float>*> at;
  for (auto& x : extra) at.push_back(&x);
  build(std::move(P), std::move(I), std::move(PA), std::move(M), at);
  if (!layers.empty()) {
    base = std::move(extra[0]);
    for (size_t i = 0; i < layers.size(); i++) layers[i].d = std::move(extra[i + 1]);
  }
  return true;
}

// Moved vertices: grow their owner leaf boxes (so gather() stays exact) and queue the touched leaves.
// Every triangle that contains a moved vertex lies in a touched leaf. Boxes are refit exactly in update().
void Sculptor::afterMove(const uint32_t* vs, size_t n, const std::vector<uint32_t>& leaves) {
  if (!n) return;
  // vertices arrive grouped by owner leaf (gather scans leaf ranges): grow one box per run
  const float* P = pos.data();
  size_t i = 0;
  while (i < n) {
    uint32_t l = vleaf[vs[i]];
    float x0 = 1e30f, y0 = 1e30f, z0 = 1e30f, x1 = -1e30f, y1 = -1e30f, z1 = -1e30f;
    for (; i < n && vleaf[vs[i]] == l; i++) {
      const float* p = P + 3 * vs[i];
      x0 = std::min(x0, p[0]); y0 = std::min(y0, p[1]); z0 = std::min(z0, p[2]);
      x1 = std::max(x1, p[0]); y1 = std::max(y1, p[1]); z1 = std::max(z1, p[2]);
    }
    Node& nd = nodes[l];
    nd.mn[0] = std::min(nd.mn[0], x0); nd.mn[1] = std::min(nd.mn[1], y0); nd.mn[2] = std::min(nd.mn[2], z0);
    nd.mx[0] = std::max(nd.mx[0], x1); nd.mx[1] = std::max(nd.mx[1], y1); nd.mx[2] = std::max(nd.mx[2], z1);
  }
  for (uint32_t l : leaves) {
    markGeom(l);
    if (leafStrokeStamp[l] != strokeId) { leafStrokeStamp[l] = strokeId; strokeLeaves.push_back(l); }
    growUp(l);
  }
}

// Propagate a leaf's grown box to its ancestors (stops once an ancestor already contains it).
void Sculptor::growUp(uint32_t l) {
  const Node& c = nodes[l];
  for (int i = c.parent; i >= 0; i = nodes[i].parent) {
    Node& nd = nodes[i];
    bool grew = false;
    for (int k = 0; k < 3; k++) {
      if (c.mn[k] < nd.mn[k]) { nd.mn[k] = c.mn[k]; grew = true; }
      if (c.mx[k] > nd.mx[k]) { nd.mx[k] = c.mx[k]; grew = true; }
    }
    if (!grew) break;
  }
}

void Sculptor::vertexNormal(uint32_t v) {
  float s[3] = {0, 0, 0};
  for (uint32_t q = vfStart[v]; q < vfStart[v + 1]; q++) { const float* f = &fn[3 * vfList[q]]; s[0] += f[0]; s[1] += f[1]; s[2] += f[2]; }
  float l = std::sqrt(dot3(s, s));
  if (l == 0) l = 1;
  nrm[3 * v] = s[0] / l; nrm[3 * v + 1] = s[1] / l; nrm[3 * v + 2] = s[2] / l;
}

// Once per frame: for each changed leaf, stream its triangles (face normals + exact box) and its own vertices
// (normals); then fix border vertices owned by unchanged leaves. Returns merged upload ranges.
size_t Sculptor::update() {
  ranges.clear();
  statLeaves = (uint32_t)geomLeaves.size();
  if (geomLeaves.empty() && colorLeaves.empty()) return 0;
  uploadLeaves.clear();
  if (!geomLeaves.empty()) {
    const size_t grain = std::max<size_t>(1, 2048 / LEAF_TRIS);
    pfor(geomLeaves.size(), grain, [&](size_t b, size_t e) {
      for (size_t i = b; i < e; i++) {
        Node& n = nodes[geomLeaves[i]];
        float mn[3] = {1e30f, 1e30f, 1e30f}, mx[3] = {-1e30f, -1e30f, -1e30f};
        for (uint32_t t = n.tStart; t < n.tStart + n.tCount; t++) {
          faceNormal(pos.data(), &idx[3 * t], &fn[3 * t]);
          for (int k = 0; k < 3; k++) {
            const float* p = &pos[3 * idx[3 * t + k]];
            for (int j = 0; j < 3; j++) { mn[j] = std::min(mn[j], p[j]); mx[j] = std::max(mx[j], p[j]); }
          }
        }
        memcpy(n.mn, mn, 12); memcpy(n.mx, mx, 12);
      }
    });
    pfor(geomLeaves.size(), grain, [&](size_t b, size_t e) {
      for (size_t i = b; i < e; i++) {
        const Node& n = nodes[geomLeaves[i]];
        for (uint32_t v = n.vStart; v < n.vStart + n.vCount; v++) vertexNormal(v);
      }
    });
    for (uint32_t l : geomLeaves) {
      leafStamp[l] = gen; uploadLeaves.push_back(l);
      for (int p = nodes[l].parent; p >= 0; p = nodes[p].parent) fitInner(nodes, p);
    }
    for (uint32_t l : geomLeaves)
      for (uint32_t q = foreignStart[l]; q < foreignStart[l + 1]; q++) {
        uint32_t u = foreignList[q], ol = vleaf[u];
        if (leafGeomStamp[ol] == gen || vstamp[u] == gen) continue;  // owner already recomputed, or done
        vstamp[u] = gen;
        vertexNormal(u);
        if (leafStamp[ol] != gen) { leafStamp[ol] = gen; uploadLeaves.push_back(ol); }
      }
  }
  for (uint32_t l : colorLeaves) if (leafStamp[l] != gen) { leafStamp[l] = gen; uploadLeaves.push_back(l); }
  geomLeaves.clear(); colorLeaves.clear();
  gen++;
  std::sort(uploadLeaves.begin(), uploadLeaves.end(), [&](uint32_t a, uint32_t b) { return nodes[a].vStart < nodes[b].vStart; });
  for (uint32_t l : uploadLeaves) {
    uint32_t s = nodes[l].vStart, e = s + nodes[l].vCount;
    if (!ranges.empty() && s <= ranges[ranges.size() - 2] + ranges.back() + 2048) {  // merge close ranges: fewer GPU calls
      uint32_t rs = ranges[ranges.size() - 2];
      ranges.back() = std::max(rs + ranges.back(), e) - rs;
    } else { ranges.push_back(s); ranges.push_back(e - s); }
  }
  return ranges.size() / 2;
}

// ---------------------------------------------------------------- undo
size_t Snapshot::bytes() const {
  size_t b = (pos.size() + paint.size() + mask.size() + base.size()) * 4;
  for (const Layer& l : layers) b += l.d.size() * 4;
  for (const Level& lv : levels) {  // shared between snapshots: counted for each, which errs on the safe side
    if (lv.idx) b += lv.idx->size() * 4;
    for (auto* a : {&lv.detail, &lv.paint, &lv.mask}) if (*a) b += (*a)->size() * 4;
  }
  return b;
}

std::unique_ptr<Snapshot> Sculptor::capture() const {
  auto s = std::make_unique<Snapshot>();
  s->pos = canon(pos, 3); s->paint = canon(paint, 3); s->mask = canon(mask, 1);
  s->levels = levels; s->L = L;
  if (!layers.empty()) {
    s->base = canon(base, 3);
    s->layers = layers;
    for (Layer& l : s->layers) l.d = canon(l.d, 3);
    s->active = active;
  }
  return s;
}

void Sculptor::restore(const Snapshot& s) {
  levels = s.levels; L = s.L;
  layers = s.layers; base = s.base; active = s.active;
  build(std::vector<float>(s.pos), std::vector<uint32_t>(*levels[L].idx), std::vector<float>(s.paint), std::vector<float>(s.mask), layerAttrs());
}

void Sculptor::pushUndo(UndoEntry&& e) {
  undos.push_back(std::move(e));
  redos.clear();
  changes++;
  for (;;) {
    size_t bytes = 0;
    for (auto& u : undos)
      bytes += u.topo ? u.topo->bytes() : (u.v.size() + u.pos.size() + u.paint.size() + u.mask.size() + u.src.size()) * 4;
    if (undos.size() <= 1 || (undos.size() <= MAX_UNDO && bytes <= MAX_TOPO_BYTES)) break;
    undos.erase(undos.begin());
  }
}

void Sculptor::pushTopo() {
  if (!nt) return;
  UndoEntry e;
  e.topo = capture();
  pushUndo(std::move(e));
}

bool Sculptor::moveEntry(std::vector<UndoEntry>& from, std::vector<UndoEntry>& to) {
  if (busy() || from.empty()) return false;
  UndoEntry e = std::move(from.back());
  from.pop_back();
  if (e.topo) {
    auto now = capture();
    restore(*e.topo);
    e.topo = std::move(now);
  } else {
    // with layers the stroke's source values are swapped and the shown position is rebuilt from them, so the
    // result stays right even if a layer's strength changed since the stroke
    std::vector<float>* src = nullptr;
    if (e.layer >= -1 && !layers.empty()) src = e.layer >= 0 && e.layer < (int)layers.size() ? &layers[e.layer].d : &base;
    for (size_t i = 0; i < e.v.size(); i++) {
      uint32_t v = iperm[e.v[i]];
      for (int k = 0; k < 3; k++) { std::swap(pos[3 * v + k], e.pos[3 * i + k]); std::swap(paint[3 * v + k], e.paint[3 * i + k]); }
      std::swap(mask[v], e.mask[i]);
      if (src && e.src.size() == e.v.size() * 3) {
        for (int k = 0; k < 3; k++) std::swap((*src)[3 * v + k], e.src[3 * i + k]);
        sourcesToPos(v);
      }
      packColor(v);
      markColor(v);
      for (uint32_t q = vfStart[v]; q < vfStart[v + 1]; q++) markGeom(faceLeaf[vfList[q]]);
    }
    refitAll();
  }
  to.push_back(std::move(e));
  changes++;
  return true;
}

bool Sculptor::undo() { return moveEntry(undos, redos); }
bool Sculptor::redo() { return moveEntry(redos, undos); }

// ---------------------------------------------------------------- topology ops
void Sculptor::primitive(int kind) {
  if (busy()) return;
  std::vector<float> P;
  std::vector<uint32_t> I;
  makePrimitive(kind, P, I);
  pushTopo();
  bakeLayers();
  setMesh(std::move(P), std::move(I));
}

bool Sculptor::divide(uint32_t maxTris) {
  if (busy() || L != (int)levels.size() - 1 || (uint64_t)nt * 4 > maxTris) return false;
  pushTopo();
  bakeLayers();
  std::vector<float> cp = canon(pos, 3), cpaint = canon(paint, 3), cmask = canon(mask, 1);
  SubRes r = loopSubdivide(cp.data(), nv, *levels[L].idx, cpaint.data(), cmask.data());
  Level lv;
  lv.n = (uint32_t)r.pos.size() / 3;
  lv.idx = std::make_shared<const std::vector<uint32_t>>(r.idx);
  levels.push_back(lv);
  L++;
  build(std::move(r.pos), std::move(r.idx), std::move(r.paint), std::move(r.mask));
  return true;
}

bool Sculptor::levelDown() {
  if (busy() || L == 0) return false;
  pushTopo();
  bakeLayers();
  Level &hi = levels[L], &lo = levels[L - 1];
  std::vector<float> cp = canon(pos, 3);
  std::vector<float> low(cp.begin(), cp.begin() + (size_t)lo.n * 3);
  SubRes base = loopSubdivide(low.data(), lo.n, *lo.idx, nullptr, nullptr);
  hi.detail = std::make_shared<const std::vector<float>>(encodeDetail(cp, base.pos, *hi.idx));
  auto cpaint = std::make_shared<const std::vector<float>>(canon(paint, 3));
  auto cmask = std::make_shared<const std::vector<float>>(canon(mask, 1));
  hi.paint = cpaint; hi.mask = cmask;
  L--;
  build(std::move(low), std::vector<uint32_t>(*lo.idx), std::vector<float>(cpaint->begin(), cpaint->begin() + (size_t)lo.n * 3),
        std::vector<float>(cmask->begin(), cmask->begin() + lo.n));
  return true;
}

bool Sculptor::levelUp() {
  if (busy() || L >= (int)levels.size() - 1) return false;
  pushTopo();
  bakeLayers();
  Level &lo = levels[L], &hi = levels[L + 1];
  std::vector<float> cp = canon(pos, 3);
  SubRes base = loopSubdivide(cp.data(), lo.n, *lo.idx, nullptr, nullptr);
  std::vector<float> p = decodeDetail(base.pos, *hi.detail, *hi.idx);
  L++;
  build(std::move(p), std::vector<uint32_t>(*hi.idx), std::vector<float>(*hi.paint), std::vector<float>(*hi.mask));
  return true;
}

bool Sculptor::deleteHigher() {
  if (busy() || L >= (int)levels.size() - 1) return false;
  pushTopo();
  levels.resize(L + 1);
  return true;
}

// Voxelize (ray parity along X), surface nets, Taubin, project back onto the old surface.
bool Sculptor::remesh(int res) {
  if (!nt || busy()) return false;
  const float* P = pos.data();
  float mn[3] = {nodes[0].mn[0], nodes[0].mn[1], nodes[0].mn[2]};
  float sz[3] = {nodes[0].mx[0] - mn[0], nodes[0].mx[1] - mn[1], nodes[0].mx[2] - mn[2]};
  const float h = std::max({sz[0], sz[1], sz[2]}) / (float)res;
  const int pad = 2;
  const float ox = mn[0] - pad * h, oy = mn[1] - pad * h, oz = mn[2] - pad * h;
  const int nx = (int)std::ceil(sz[0] / h) + 2 * pad + 1, ny = (int)std::ceil(sz[1] / h) + 2 * pad + 1, nz = (int)std::ceil(sz[2] / h) + 2 * pad + 1;
  if ((double)nx * ny * nz > 4e7) return false;  // memory cap (~200 MB of grids)
  const float jy = h * 1.234e-4f, jz = h * 2.345e-4f;  // keep column centers off exact edges

  std::vector<uint32_t> colStart((size_t)ny * nz + 1, 0);
  std::vector<float> xs;
  auto pass = [&](bool fill, std::vector<uint32_t>& at) {
    for (uint32_t t = 0; t < nt; t++) {
      const float *a = P + 3 * idx[3 * t], *b = P + 3 * idx[3 * t + 1], *c = P + 3 * idx[3 * t + 2];
      float det = (b[1] - a[1]) * (c[2] - a[2]) - (c[1] - a[1]) * (b[2] - a[2]);
      if (det == 0) continue;
      int j0 = std::max(0, (int)std::ceil((std::min({a[1], b[1], c[1]}) - oy - jy) / h - 0.5f));
      int j1 = std::min(ny - 1, (int)std::floor((std::max({a[1], b[1], c[1]}) - oy - jy) / h - 0.5f));
      int k0 = std::max(0, (int)std::ceil((std::min({a[2], b[2], c[2]}) - oz - jz) / h - 0.5f));
      int k1 = std::min(nz - 1, (int)std::floor((std::max({a[2], b[2], c[2]}) - oz - jz) / h - 0.5f));
      for (int k = k0; k <= k1; k++) {
        float pz = oz + (k + 0.5f) * h + jz;
        for (int j = j0; j <= j1; j++) {
          float py = oy + (j + 0.5f) * h + jy;
          float u = ((py - a[1]) * (c[2] - a[2]) - (c[1] - a[1]) * (pz - a[2])) / det;
          float v = ((b[1] - a[1]) * (pz - a[2]) - (py - a[1]) * (b[2] - a[2])) / det;
          if (u < 0 || v < 0 || u + v > 1) continue;
          size_t col = (size_t)j + (size_t)ny * k;
          if (fill) xs[at[col]++] = a[0] + u * (b[0] - a[0]) + v * (c[0] - a[0]);
          else colStart[col + 1]++;
        }
      }
    }
  };
  std::vector<uint32_t> dummy;
  pass(false, dummy);
  for (size_t i = 0; i < (size_t)ny * nz; i++) colStart[i + 1] += colStart[i];
  xs.resize(colStart.back());
  std::vector<uint32_t> at(colStart.begin(), colStart.end() - 1);
  pass(true, at);

  auto I3 = [&](int i, int j, int k) { return (size_t)i + (size_t)nx * ((size_t)j + (size_t)ny * k); };
  std::vector<uint8_t> occ((size_t)nx * ny * nz, 0);
  pfor((size_t)ny * nz, 256, [&](size_t b, size_t e) {
    for (size_t col = b; col < e; col++) {
      uint32_t s0 = colStart[col], s1 = colStart[col + 1];
      if (s1 - s0 < 2) continue;
      std::sort(xs.begin() + s0, xs.begin() + s1);
      int j = (int)(col % ny), k = (int)(col / ny);
      uint32_t q = s0;
      bool inside = false;
      for (int i = 0; i < nx; i++) {
        float cx = ox + (i + 0.5f) * h;
        while (q < s1 && xs[q] < cx) { inside = !inside; q++; }
        if (inside) occ[I3(i, j, k)] = 1;
      }
    }
  });

  static const int CE[12][2] = {{0, 1}, {2, 3}, {4, 5}, {6, 7}, {0, 2}, {1, 3}, {4, 6}, {5, 7}, {0, 4}, {1, 5}, {2, 6}, {3, 7}};
  std::vector<int32_t> cellVert((size_t)nx * ny * nz, -1);
  std::vector<float> np;
  for (int k = 0; k < nz - 1; k++)
    for (int j = 0; j < ny - 1; j++)
      for (int i = 0; i < nx - 1; i++) {
        int m = 0;
        for (int c = 0; c < 8; c++) if (occ[I3(i + (c & 1), j + ((c >> 1) & 1), k + ((c >> 2) & 1))]) m |= 1 << c;
        if (m == 0 || m == 255) continue;
        float s[3] = {0, 0, 0};
        int cnt = 0;
        for (auto& e : CE) {
          if (((m >> e[0]) & 1) == ((m >> e[1]) & 1)) continue;
          s[0] += ((e[0] & 1) + (e[1] & 1)) * 0.5f;
          s[1] += (((e[0] >> 1) & 1) + ((e[1] >> 1) & 1)) * 0.5f;
          s[2] += (((e[0] >> 2) & 1) + ((e[1] >> 2) & 1)) * 0.5f;
          cnt++;
        }
        cellVert[I3(i, j, k)] = (int32_t)(np.size() / 3);
        np.push_back(ox + (i + 0.5f + s[0] / cnt) * h);
        np.push_back(oy + (j + 0.5f + s[1] / cnt) * h);
        np.push_back(oz + (k + 0.5f + s[2] / cnt) * h);
      }
  std::vector<uint32_t> ni;
  auto quad = [&](int32_t a, int32_t b, int32_t c, int32_t d, bool flip) {
    if (a < 0 || b < 0 || c < 0 || d < 0) return;
    uint32_t t[6] = {(uint32_t)a, (uint32_t)b, (uint32_t)c, (uint32_t)a, (uint32_t)c, (uint32_t)d};
    if (flip) { std::swap(t[1], t[2]); std::swap(t[4], t[5]); }
    ni.insert(ni.end(), t, t + 6);
  };
  for (int k = 1; k < nz - 1; k++)
    for (int j = 1; j < ny - 1; j++)
      for (int i = 1; i < nx - 1; i++) {
        uint8_t o = occ[I3(i, j, k)];
        if (o != occ[I3(i + 1, j, k)])  // +x edge: u=y, v=z
          quad(cellVert[I3(i, j - 1, k - 1)], cellVert[I3(i, j, k - 1)], cellVert[I3(i, j, k)], cellVert[I3(i, j - 1, k)], !o);
        if (o != occ[I3(i, j + 1, k)])  // +y edge: u=z, v=x
          quad(cellVert[I3(i - 1, j, k - 1)], cellVert[I3(i - 1, j, k)], cellVert[I3(i, j, k)], cellVert[I3(i, j, k - 1)], !o);
        if (o != occ[I3(i, j, k + 1)])  // +z edge: u=x, v=y
          quad(cellVert[I3(i - 1, j - 1, k)], cellVert[I3(i, j - 1, k)], cellVert[I3(i, j, k)], cellVert[I3(i - 1, j, k)], !o);
      }
  if (ni.empty()) return false;
  { std::vector<int32_t>().swap(cellVert); std::vector<uint8_t>().swap(occ); }
  const uint32_t n = (uint32_t)np.size() / 3;
  Adj a = buildAdj(n, ni);
  taubin(np, a, 3);

  // Project onto the old surface through a fine BVH, carrying paint and mask.
  std::vector<uint32_t> order;
  std::vector<Node> fine = buildBVH(P, idx.data(), nt, 4, order);
  std::vector<uint32_t> fidx((size_t)nt * 3);
  for (uint32_t t = 0; t < nt; t++) memcpy(&fidx[3 * t], &idx[3 * order[t]], 12);
  for (int i = (int)fine.size() - 1; i >= 0; i--) { if (fine[i].leaf()) fitLeaf(fine[i], P, fidx.data()); else fitInner(fine, i); }
  std::vector<float> npaint((size_t)n * 3, 1.f), nmask(n, 0.f);
  const float maxD2 = (1.5f * h) * (1.5f * h);
  pfor(n, 1024, [&](size_t b, size_t e) {
    int stack[128];
    for (size_t v = b; v < e; v++) {
      float* p = &np[3 * v];
      float best = maxD2, bp[3] = {0, 0, 0}, bb[3] = {0, 0, 0};
      uint32_t bt = NONE;
      int sp = 0;
      stack[sp++] = 0;
      while (sp) {
        const Node& nd = fine[stack[--sp]];
        if (boxDist2(nd, p) >= best) continue;
        if (nd.leaf()) {
          for (uint32_t t = nd.tStart; t < nd.tStart + nd.tCount; t++) {
            float q[3], bary[3], d[3];
            closestPtTri(p, P + 3 * fidx[3 * t], P + 3 * fidx[3 * t + 1], P + 3 * fidx[3 * t + 2], q, bary);
            sub3(q, p, d);
            float d2 = dot3(d, d);
            if (d2 < best) { best = d2; bt = t; memcpy(bp, q, 12); memcpy(bb, bary, 12); }
          }
          continue;
        }
        float dl = boxDist2(fine[nd.left], p), dr = boxDist2(fine[nd.right], p);
        if (dl < dr) { stack[sp++] = nd.right; stack[sp++] = nd.left; }
        else { stack[sp++] = nd.left; stack[sp++] = nd.right; }
      }
      if (bt == NONE) continue;
      memcpy(p, bp, 12);
      const uint32_t* tv = &fidx[3 * bt];
      for (int k = 0; k < 3; k++) npaint[3 * v + k] = paint[3 * tv[0] + k] * bb[0] + paint[3 * tv[1] + k] * bb[1] + paint[3 * tv[2] + k] * bb[2];
      nmask[v] = mask[tv[0]] * bb[0] + mask[tv[1]] * bb[1] + mask[tv[2]] * bb[2];
    }
  });
  pushTopo();
  bakeLayers();
  setMesh(std::move(np), std::move(ni), std::move(npaint), std::move(nmask));
  return true;
}

void Sculptor::maskOp(int op) {
  if (!nt || busy()) return;
  strokeBegin();
  for (uint32_t v = 0; v < nv; v++) rec(v);
  if (op == MASK_INVERT) for (float& m : mask) m = 1 - m;
  else if (op == MASK_CLEAR) std::fill(mask.begin(), mask.end(), 0.f);
  else if (op == MASK_SHARPEN) for (float& m : mask) m = clampf((m - 0.5f) * 2 + 0.5f, 0, 1);
  else if (op == MASK_BLUR)
    for (int it = 0; it < 2; it++) {
      std::vector<float> src = mask;
      for (uint32_t v = 0; v < nv; v++) {
        float s = src[v];
        for (uint32_t q = nbStart[v]; q < nbStart[v + 1]; q++) s += src[nbList[q]];
        mask[v] = s / (1 + nbStart[v + 1] - nbStart[v]);
      }
    }
  for (uint32_t v = 0; v < nv; v++) { packColor(v); markColor(v); }
  strokeEnd();
}

// ---------------------------------------------------------------- OBJ
bool Sculptor::loadOBJ(const char* s, size_t len) {
  if (busy()) return false;
  std::vector<float> P, C;
  std::vector<uint32_t> I;
  bool hasColor = false;
  const char* end = s + len;
  std::vector<int64_t> face;
  while (s < end) {
    const char* le = (const char*)memchr(s, '\n', end - s);
    if (!le) le = end;
    if (le - s > 2 && s[0] == 'v' && s[1] == ' ') {
      char* p = (char*)s + 2;
      float v[6];
      int c = 0;
      while (c < 6 && p < le) {
        char* q;
        float x = std::strtof(p, &q);
        if (q == p) break;
        v[c++] = x; p = q;
      }
      P.insert(P.end(), v, v + 3);
      if (c >= 6) { C.insert(C.end(), v + 3, v + 6); hasColor = true; } else C.insert(C.end(), {1.f, 1.f, 1.f});
    } else if (le - s > 2 && s[0] == 'f' && s[1] == ' ') {
      face.clear();
      const char* p = s + 2;
      while (p < le) {
        while (p < le && (*p == ' ' || *p == '\t' || *p == '\r')) p++;
        if (p >= le) break;
        char* q;
        long long i = std::strtoll(p, &q, 10);
        if (q == p) break;
        face.push_back(i < 0 ? (int64_t)(P.size() / 3) + i : i - 1);
        p = q;
        while (p < le && *p != ' ' && *p != '\t') p++;  // skip /vt/vn
      }
      for (size_t k = 1; k + 1 < face.size(); k++) { I.push_back((uint32_t)face[0]); I.push_back((uint32_t)face[k]); I.push_back((uint32_t)face[k + 1]); }
    }
    s = le + 1;
  }
  const size_t n = P.size() / 3;
  if (!n || I.empty()) return false;
  for (uint32_t i : I) if (i >= n) return false;
  weld(P, I, hasColor ? &C : nullptr);
  if (I.empty()) return false;
  normalizeMesh(P);
  pushTopo();
  bakeLayers();
  setMesh(std::move(P), std::move(I), hasColor ? std::move(C) : std::vector<float>());
  return true;
}

std::string Sculptor::saveOBJ() const {
  std::string out = "# Argile sculpt export\n";
  out.reserve((size_t)nv * 60 + (size_t)nt * 30);
  bool colored = false;
  for (float x : paint) if (x < 0.999f) { colored = true; break; }
  char buf[160];
  for (uint32_t v = 0; v < nv; v++) {
    const float* p = &pos[3 * v];
    int k = colored ? snprintf(buf, sizeof buf, "v %.6f %.6f %.6f %.4f %.4f %.4f\n", p[0], p[1], p[2], paint[3 * v], paint[3 * v + 1], paint[3 * v + 2])
                    : snprintf(buf, sizeof buf, "v %.6f %.6f %.6f\n", p[0], p[1], p[2]);
    out.append(buf, k);
  }
  for (uint32_t t = 0; t < nt; t++) out.append(buf, snprintf(buf, sizeof buf, "f %u %u %u\n", idx[3 * t] + 1, idx[3 * t + 1] + 1, idx[3 * t + 2] + 1));
  return out;
}

std::string Sculptor::saveSTL() const {
  std::string out(80, '\0');
  memcpy(&out[0], "Argile sculpt export", 20);
  out.reserve(84 + (size_t)nt * 50);
  uint32_t n = nt;
  out.append((const char*)&n, 4);
  for (uint32_t t = 0; t < nt; t++) {
    float rec[12];
    faceNormal(pos.data(), &idx[3 * t], rec);
    float l = std::sqrt(dot3(rec, rec));
    for (int k = 0; k < 3; k++) rec[k] = l > 0 ? rec[k] / l : 0;
    for (int c = 0; c < 3; c++) memcpy(&rec[3 + 3 * c], &pos[3 * idx[3 * t + c]], 12);
    out.append((const char*)rec, 48);
    out.append(2, '\0');
  }
  return out;
}

// ---------------------------------------------------------------- project (.argile)
// Little-endian binary: magic, then the Snapshot (canonical order) and layer settings. Arrays are length-prefixed.
static const char MAGIC[8] = {'A', 'R', 'G', 'I', 'L', 'E', '0', '1'};

namespace {
struct Out {
  std::string s;
  void u32(uint32_t v) { s.append((const char*)&v, 4); }
  void f32(float v) { s.append((const char*)&v, 4); }
  template <class T> void arr(const std::vector<T>& a) { u32((uint32_t)a.size()); s.append((const char*)a.data(), a.size() * sizeof(T)); }
};
struct In {
  const char *p, *e;
  bool ok = true;
  uint32_t u32() { uint32_t v = 0; if (e - p < 4) { ok = false; return 0; } memcpy(&v, p, 4); p += 4; return v; }
  uint32_t peek() const { uint32_t v = 0; if (e - p >= 4) memcpy(&v, p, 4); return v; }
  float f32() { uint32_t v = u32(); float f; memcpy(&f, &v, 4); return f; }
  template <class T> bool arr(std::vector<T>& a, size_t want) {  // want: the exact element count expected
    uint32_t n = u32();
    if (!ok || n != want || (size_t)(e - p) / sizeof(T) < n) return ok = false;
    a.resize(n);
    if (n) memcpy(a.data(), p, (size_t)n * sizeof(T));
    p += (size_t)n * sizeof(T);
    return true;
  }
};
}  // namespace

std::string Sculptor::saveProject() const {
  auto snap = capture();
  Out o;
  o.s.reserve(snap->bytes() + 256);
  o.s.append(MAGIC, 8);
  o.u32((uint32_t)snap->L); o.u32((uint32_t)snap->levels.size());
  for (const Level& lv : snap->levels) {
    o.u32(lv.n);
    o.arr(*lv.idx);
    o.u32((lv.detail ? 1u : 0u) | (lv.paint ? 2u : 0u) | (lv.mask ? 4u : 0u));
    if (lv.detail) o.arr(*lv.detail);
    if (lv.paint) o.arr(*lv.paint);
    if (lv.mask) o.arr(*lv.mask);
  }
  o.arr(snap->pos); o.arr(snap->paint); o.arr(snap->mask);
  o.u32((uint32_t)snap->layers.size()); o.u32((uint32_t)snap->active);
  if (!snap->layers.empty()) o.arr(snap->base);
  for (const Layer& l : snap->layers) {
    o.u32((uint32_t)l.name.size()); o.s += l.name;
    o.f32(l.strength); o.u32(l.visible ? 1 : 0);
    o.arr(l.d);
  }
  return std::move(o.s);
}

// Files come from disk: every count and index is checked before anything changes.
bool Sculptor::loadProject(const char* data, size_t len) {
  if (inStroke || inTransform || len < 8 || memcmp(data, MAGIC, 8)) return false;
  In in{data + 8, data + len};
  Snapshot s;
  s.L = (int)in.u32();
  uint32_t nl = in.u32();
  if (!in.ok || nl < 1 || nl > 16 || s.L < 0 || s.L >= (int)nl) return false;
  for (uint32_t i = 0; i < nl; i++) {
    Level lv;
    lv.n = in.u32();
    uint32_t ni = in.peek();
    std::vector<uint32_t> I;
    // every level has at most the vertices of a level whose positions (12 bytes each) are in the file
    if (!in.ok || lv.n == 0 || lv.n > len / 12 || ni == 0 || ni % 3 || !in.arr(I, ni)) return false;
    for (uint32_t x : I) if (x >= lv.n) return false;
    for (size_t t = 0; t < I.size(); t += 3)
      if (I[t] == I[t + 1] || I[t + 1] == I[t + 2] || I[t] == I[t + 2]) return false;  // subdivision assumes real triangles
    if (i > 0) {  // each level is the Loop subdivision of the one below: 4x the triangles, one new vertex per edge
      const Level& lo = s.levels[i - 1];
      Adj a = buildAdj(lo.n, *lo.idx);
      if (I.size() != lo.idx->size() * 4 || (size_t)lv.n != lo.n + a.nbList.size() / 2) return false;
    }
    lv.idx = std::make_shared<const std::vector<uint32_t>>(std::move(I));
    uint32_t flags = in.u32();
    std::vector<float> det, pa, ma;
    if ((flags & 1) && !in.arr(det, (size_t)lv.n * 3)) return false;
    if ((flags & 2) && !in.arr(pa, (size_t)lv.n * 3)) return false;
    if ((flags & 4) && !in.arr(ma, lv.n)) return false;
    if ((int)i > s.L && flags != 7) return false;  // levels above the current one are rebuilt from these
    if (flags & 1) lv.detail = std::make_shared<const std::vector<float>>(std::move(det));
    if (flags & 2) lv.paint = std::make_shared<const std::vector<float>>(std::move(pa));
    if (flags & 4) lv.mask = std::make_shared<const std::vector<float>>(std::move(ma));
    s.levels.push_back(lv);
  }
  const uint32_t n = s.levels[s.L].n;
  if (!in.arr(s.pos, (size_t)n * 3) || !in.arr(s.paint, (size_t)n * 3) || !in.arr(s.mask, n)) return false;
  uint32_t nlay = in.u32();
  s.active = (int)in.u32();
  if (!in.ok || nlay > MAX_LAYERS || s.active < -1 || s.active >= (int)nlay) return false;
  if (nlay && !in.arr(s.base, (size_t)n * 3)) return false;
  for (uint32_t i = 0; i < nlay; i++) {
    Layer l;
    uint32_t nameLen = in.u32();
    if (!in.ok || nameLen > 256 || (size_t)(in.e - in.p) < nameLen) return false;
    l.name.assign(in.p, nameLen);
    in.p += nameLen;
    float st = in.f32();
    l.strength = finite(st) ? clampf(st, 0, 2) : 1.f;
    l.visible = in.u32() != 0;
    if (!in.arr(l.d, (size_t)n * 3)) return false;
    s.layers.push_back(std::move(l));
  }
  if (!in.ok) return false;
  for (float x : s.pos) if (!finite(x)) return false;
  pushTopo();
  restore(s);
  return true;
}

}  // namespace argile
