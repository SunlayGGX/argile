// Correctness checks + benchmark for the sculpt core.  argile_test [--bench]
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

#include "argile.h"

using namespace argile;
static int fails = 0;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); fails++; } } while (0)

static double now() { return std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

static double volume(const Sculptor& s) {
  double v = 0;
  for (uint32_t t = 0; t < s.nt; t++) {
    const float *a = &s.pos[3 * s.idx[3 * t]], *b = &s.pos[3 * s.idx[3 * t + 1]], *c = &s.pos[3 * s.idx[3 * t + 2]];
    v += (a[0] * (b[1] * c[2] - b[2] * c[1]) - a[1] * (b[0] * c[2] - b[2] * c[0]) + a[2] * (b[0] * c[1] - b[1] * c[0])) / 6.0;
  }
  return v;
}

static long euler(const Sculptor& s) {
  std::vector<uint64_t> e;
  for (uint32_t t = 0; t < s.nt; t++)
    for (int k = 0; k < 3; k++) {
      uint64_t a = s.idx[3 * t + k], b = s.idx[3 * t + (k + 1) % 3];
      e.push_back(a < b ? a << 32 | b : b << 32 | a);
    }
  std::sort(e.begin(), e.end());
  long E = (long)(std::unique(e.begin(), e.end()) - e.begin());
  return (long)s.nv - E + (long)s.nt;
}

// Distances along fixed rays: a black-box fingerprint of the surface (vertex order may change between builds).
static std::vector<float> probe(const Sculptor& s) {
  std::vector<float> out;
  for (int i = 0; i < 300; i++) {
    float th = i * 2.399963f, z = 1 - 2 * (i + 0.5f) / 300, r = std::sqrt(1 - z * z);
    float o[3] = {4 * r * std::cos(th), 4 * r * std::sin(th), 4 * z}, d[3] = {-o[0] / 4, -o[1] / 4, -o[2] / 4};
    Hit h;
    out.push_back(s.raycast(o, d, h) ? h.t : -1.f);
  }
  return out;
}
static float probeDiff(const std::vector<float>& a, const std::vector<float>& b) {
  float m = 0;
  for (size_t i = 0; i < a.size(); i++) m = std::max(m, std::fabs(a[i] - b[i]));
  return m;
}

static const float WHITE[3] = {1, 1, 1}, RED[3] = {1, 0, 0};

static void tests() {
  Sculptor s;
  const char* names[] = {"sphere", "cube", "cylinder", "torus"};
  for (int k = P_SPHERE; k <= P_TORUS; k++) {
    s.primitive(k);
    long chi = euler(s);
    CHECK(chi == (k == P_TORUS ? 0 : 2), "%s Euler %ld (V %u F %u)", names[k], chi, s.nv, s.nt);
    CHECK(volume(s) > 0, "%s volume %f (faces inward)", names[k], volume(s));
  }
  s.primitive(P_PLANE);
  CHECK(s.nt > 0, "plane");

  s.primitive(P_SPHERE);
  const uint32_t V0 = s.nv;
  float o[3] = {0, 0, 5}, d[3] = {0, 0, -1};
  Hit h;
  CHECK(s.raycast(o, d, h) && std::fabs(h.p[2] - 1) < 0.01f, "raycast front");
  auto before = probe(s);

  s.strokeBegin();
  for (int b = B_STANDARD; b <= B_PAINT; b++) s.dab(b, h.p, 0.3f, 0.8f, 1, 0, RED);
  s.strokeEnd();
  bool masked = false, painted = false;
  for (float m : s.mask) masked |= m > 0;
  for (float p : s.paint) painted |= p < 1;
  CHECK(masked && painted, "mask/paint brushes");
  s.maskOp(MASK_CLEAR);
  s.strokeBegin();
  s.dab(B_STANDARD, h.p, 0.3f, 1, 1, 0, WHITE);
  s.strokeEnd();
  s.update();
  CHECK(!s.ranges.empty(), "update reports ranges");
  Hit h2;
  CHECK(s.raycast(o, d, h2) && h2.p[2] > 1.001f, "bump raised under ray (BVH refit)");
  CHECK(s.undo() && s.undo() && s.undo(), "undo x3");
  CHECK(probeDiff(probe(s), before) < 1e-5f, "undo restores surface");
  CHECK(s.redo() && s.redo() && s.redo(), "redo x3");
  CHECK(s.raycast(o, d, h2) && h2.p[2] > 1.001f, "redo reapplies");

  s.strokeBegin();
  int g = s.grabBegin(h.p, 0.3f, 0);
  float delta[3] = {0, 0, 0.5f};
  s.grabMove(g, delta);
  s.strokeEnd();
  CHECK(s.raycast(o, d, h2) && h2.p[2] > 1.4f, "move pulls (%f)", h2.p[2]);

  // Multires: edit high, go down and back up: surface unchanged.
  CHECK(s.divide(8000000), "divide");
  CHECK(s.nt == 4 * 81920 && s.level() == 1, "divide counts");
  float side[3] = {1, 0, 0};
  s.dab(B_STANDARD, side, 0.1f, 1, 1, 0, WHITE);
  auto high = probe(s);
  CHECK(s.levelDown() && s.nv == V0, "level down");
  CHECK(s.levelUp() && s.level() == 1, "level up");
  CHECK(probeDiff(probe(s), high) < 1e-4f, "multires round trip %g", probeDiff(probe(s), high));
  CHECK(s.undo() && s.undo() && s.nv > V0, "undo level changes");

  // Remesh keeps the shape.
  auto pre = probe(s);
  CHECK(s.remesh(96), "remesh");
  long chi = euler(s);
  CHECK(std::labs(chi - 2) <= 4, "remesh nearly closed genus 0 (chi %ld)", chi);
  CHECK(probeDiff(probe(s), pre) < 0.05f, "remesh shape kept (%f)", probeDiff(probe(s), pre));
  CHECK(s.undo() && probeDiff(probe(s), pre) < 1e-5f, "undo remesh");

  // OBJ round trip.
  std::string obj = s.saveOBJ();
  uint32_t n = s.nv, t = s.nt;
  CHECK(s.loadOBJ(obj.data(), obj.size()) && s.nv == n && s.nt == t, "OBJ round trip %u/%u -> %u/%u", n, t, s.nv, s.nt);
  CHECK(!s.loadOBJ("garbage", 7), "OBJ garbage rejected");
}

static float meanZ(const Sculptor& s) { double z = 0; for (uint32_t v = 0; v < s.nv; v++) z += s.pos[3 * v + 2]; return (float)(z / s.nv); }

static void featureTests() {
  Sculptor s;
  float o[3] = {0, 0, 5}, d[3] = {0, 0, -1}, front[3] = {0, 0, 1};
  Hit h;

  // Project round trip keeps levels, paint and mask; corrupt data is rejected and changes nothing.
  s.primitive(P_SPHERE);
  s.dab(B_PAINT, front, 0.3f, 1, 1, 0, RED);
  float back[3] = {0, 0, -1};
  s.dab(B_MASK, back, 0.2f, 1, 1, 0, WHITE);
  s.divide(8000000);
  s.dab(B_STANDARD, front, 0.1f, 1, 1, 0, WHITE);
  s.levelDown();
  auto low = probe(s);
  std::string proj = s.saveProject();
  s.primitive(P_CUBE);
  CHECK(s.loadProject(proj.data(), proj.size()) && s.levelCount() == 2 && s.level() == 0, "project load (levels %d, at %d)", s.levelCount(), s.level());
  CHECK(probeDiff(probe(s), low) < 1e-5f, "project keeps the surface");
  CHECK(s.levelUp() && s.raycast(o, d, h) && h.p[2] > 1.001f, "project keeps the detail of the higher level");
  bool painted = false, masked = false;
  for (float x : s.paint) painted |= x < 1;
  for (float x : s.mask) masked |= x > 0;
  CHECK(painted && masked, "project keeps paint and mask");
  uint32_t nv = s.nv;
  for (size_t cut : {proj.size() - 1, proj.size() / 2, (size_t)20}) CHECK(!s.loadProject(proj.data(), cut) && s.nv == nv, "truncated project (%zu) rejected", cut);
  std::string bad = proj;
  bad[30] ^= 0x55;
  CHECK(!s.loadProject(bad.data(), bad.size()) || s.nv > 0, "corrupt project does not crash");
  CHECK(!s.loadProject("ARGILE01", 8), "empty project rejected");

  // STL: header, count, 50 bytes per triangle.
  std::string stl = s.saveSTL();
  CHECK(stl.size() == 84 + (size_t)s.nt * 50 && *(const uint32_t*)&stl[80] == s.nt, "STL size");

  // Transform: move the unmasked part, undo restores it; a fully masked vertex stays put.
  s.primitive(P_SPHERE);
  for (int i = 0; i < 3; i++) s.dab(B_MASK, front, 0.4f, 1, 1, 0, WHITE);
  int fixedV = -1;
  for (uint32_t v = 0; v < s.nv; v++) if (s.mask[v] >= 1) { fixedV = (int)v; break; }
  CHECK(fixedV >= 0, "mask reaches 1");
  if (fixedV < 0) return;
  float fixedP[3] = {s.pos[3 * fixedV], s.pos[3 * fixedV + 1], s.pos[3 * fixedV + 2]};
  auto pre = probe(s);
  float z0 = meanZ(s);
  const float shift[12] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0.5f};
  s.transformBegin(); s.transformApply(shift); s.transformApply(shift); s.transformEnd();  // applies replace, not add
  CHECK(meanZ(s) > z0 + 0.3f && meanZ(s) < z0 + 0.5f, "transform moves the unmasked part (%f)", meanZ(s) - z0);
  CHECK(!memcmp(fixedP, &s.pos[3 * fixedV], 12), "transform leaves masked vertices");
  CHECK(s.undo() && probeDiff(probe(s), pre) < 1e-5f, "undo transform");

  // Vertex tool: one vertex moves, its neighbors do not.
  s.maskOp(MASK_CLEAR);
  int v = s.pickVertex(front, 0.05f);
  CHECK(v >= 0 && std::fabs(s.pos[3 * v + 2] - 1) < 0.05f, "pick vertex");
  float before[3] = {s.pos[3 * v], s.pos[3 * v + 1], s.pos[3 * v + 2]};
  int nb = s.pickVertex(before, 0) == v ? -1 : 0;
  std::vector<float> posBefore = s.pos;
  s.strokeBegin();
  int g = s.grabVertex(v);
  float up[3] = {0, 0, 0.3f};
  s.grabMove(g, up);
  s.strokeEnd();
  size_t moved = 0;
  for (uint32_t i = 0; i < s.nv * 3; i++) moved += s.pos[i] != posBefore[i];
  CHECK(nb == -1 && moved == 1 && std::fabs(s.pos[3 * v + 2] - before[2] - 0.3f) < 1e-6f, "vertex tool moves one vertex (%zu coords)", moved);
  CHECK(s.undo() && s.pos == posBefore, "undo vertex move");

  // Layers: sculpt on a layer, its strength scales it, hiding removes it, undo works after a strength change.
  s.primitive(P_SPHERE);
  auto plain = probe(s);
  s.addLayer();
  CHECK(s.layerCount() == 1 && s.activeLayer() == 0, "add layer");
  s.dab(B_STANDARD, front, 0.3f, 1, 1, 0, WHITE);
  s.raycast(o, d, h);
  float full = h.p[2] - 1;
  CHECK(full > 0.005f, "sculpt on layer (%f)", full);
  s.setLayerStrength(0, 0.5f);
  s.raycast(o, d, h);
  CHECK(std::fabs((h.p[2] - 1) - full * 0.5f) < full * 0.05f, "layer strength 0.5 (%f vs %f)", h.p[2] - 1, full);
  s.setLayerVisible(0, false);
  CHECK(probeDiff(probe(s), plain) < 1e-5f, "hidden layer");
  s.setLayerVisible(0, true);
  s.setLayerStrength(0, 1);
  CHECK(s.undo() && probeDiff(probe(s), plain) < 1e-5f, "undo layer stroke after strength changes");
  CHECK(s.redo() && s.raycast(o, d, h) && std::fabs(h.p[2] - 1 - full) < 1e-4f, "redo layer stroke");
  std::string withLayers = s.saveProject();
  s.setActiveLayer(-1);
  s.dab(B_STANDARD, front, 0.3f, 1, 1, 0, WHITE);  // into the base: survives hiding the layer
  s.setLayerVisible(0, false);
  CHECK(s.raycast(o, d, h) && h.p[2] > 1.001f, "base stroke independent of the layer (%f, full %f)", h.p[2], full);
  s.setLayerVisible(0, true);
  CHECK(s.loadProject(withLayers.data(), withLayers.size()) && s.layerCount() == 1 && s.layer(0).name == "Layer 1", "project keeps layers");
  CHECK(s.raycast(o, d, h) && std::fabs(h.p[2] - 1 - full) < 1e-4f, "project keeps layer offsets");
  s.deleteLayer(0);
  CHECK(s.layerCount() == 0 && probeDiff(probe(s), plain) < 1e-5f, "delete layer removes its offsets");
  CHECK(s.undo() && s.layerCount() == 1 && s.raycast(o, d, h) && std::fabs(h.p[2] - 1 - full) < 1e-4f, "undo delete layer");
  s.mergeLayers();
  CHECK(s.layerCount() == 0 && s.raycast(o, d, h) && std::fabs(h.p[2] - 1 - full) < 1e-4f, "merge keeps the surface");

  // Alpha: a half-black image only lets the dab move the side under its white half.
  s.primitive(P_SPHERE);
  std::vector<float> img(64 * 64);
  for (int y = 0; y < 64; y++) for (int x = 0; x < 64; x++) img[y * 64 + x] = x < 32 ? 0.f : 1.f;
  float right[3] = {1, 0, 0}, upv[3] = {0, 1, 0};
  s.setAlpha(img.data(), 64);
  s.setAlphaFrame(right, upv);
  posBefore = s.pos;
  s.dab(B_STANDARD, front, 0.3f, 1, 1, 0, WHITE);
  s.setAlpha(nullptr, 0);
  float leftMove = 0, rightMove = 0;
  for (uint32_t i = 0; i < s.nv; i++) {
    float m = std::fabs(s.pos[3 * i + 2] - posBefore[3 * i + 2]);
    if (s.pos[3 * i] < -0.05f) leftMove = std::max(leftMove, m); else if (s.pos[3 * i] > 0.05f) rightMove = std::max(rightMove, m);
  }
  CHECK(leftMove == 0 && rightMove > 0.002f, "alpha masks the dab (left %f, right %f)", leftMove, rightMove);

  // Dynamic topology: refining adds triangles only near the dab, keeps the surface closed, undo restores.
  s.primitive(P_SPHERE);
  s.divide(8000000);  // levels are dropped by refine
  pre = probe(s);
  uint32_t t0 = s.nt;
  s.strokeBegin(true);
  bool ref = s.refine(front, 1, 0.2f, 0.004f, 8000000);
  s.dab(B_STANDARD, front, 0.2f, 1, 1, 0, WHITE);
  s.strokeEnd();
  CHECK(ref && s.nt > t0 && s.levelCount() == 1, "refine splits (%u -> %u tris)", t0, s.nt);
  CHECK(euler(s) == 2, "refine keeps a closed genus-0 mesh (chi %ld)", euler(s));
  CHECK(volume(s) > 4.1, "refine keeps outward faces (%f)", volume(s));
  float far[3] = {0, 0, -1};
  CHECK(!s.refine(far, 1, 0.01f, 1.f, 8000000), "no split where edges are short enough");
  CHECK(s.undo() && s.nt == t0 && probeDiff(probe(s), pre) < 1e-5f && s.levelCount() == 2, "undo dynamic topology stroke");
  // with a layer: offsets follow the new vertices
  s.addLayer();
  s.dab(B_STANDARD, front, 0.3f, 1, 1, 0, WHITE);
  s.raycast(o, d, h);
  float lay = h.p[2];
  s.strokeBegin(true);
  s.refine(front, 1, 0.2f, 0.004f, 8000000);
  s.strokeEnd();
  CHECK(s.layerCount() == 1 && s.raycast(o, d, h) && std::fabs(h.p[2] - lay) < 1e-3f, "refine keeps layer offsets");
  s.setLayerVisible(0, false);
  CHECK(s.raycast(o, d, h) && std::fabs(h.p[2] - 1) < 2e-3f, "refined layer hides cleanly (%f)", h.p[2]);

  // Regressions from review.
  // A stroke keeps recording after a dynamic-topology rebuild: the Layer brush must not crash, and a layer gets the dabs.
  s.primitive(P_SPHERE);
  s.addLayer();
  s.strokeBegin(true);
  s.dab(B_LAYER, front, 0.2f, 1, 1, 0, WHITE);
  s.refine(front, 1, 0.2f, 0.004f, 8000000);
  s.dab(B_LAYER, front, 0.2f, 1, 1, 0, WHITE);
  s.dab(B_STANDARD, front, 0.2f, 1, 1, 0, WHITE);
  s.strokeEnd();
  s.raycast(o, d, h);
  float onLayer = h.p[2] - 1;
  s.setLayerStrength(0, 0.5f);
  s.raycast(o, d, h);
  CHECK(onLayer > 0.01f && std::fabs((h.p[2] - 1) - onLayer * 0.5f) < onLayer * 0.05f, "dabs after a rebuild go into the layer (%f of %f)", h.p[2] - 1, onLayer);
  // Older strokes undo correctly after a snapshot restore rebuilt the vertex order.
  s.primitive(P_SPHERE);
  auto clean = probe(s);
  s.dab(B_STANDARD, front, 0.3f, 1, 1, 0, WHITE);
  s.addLayer();
  CHECK(s.undo() && s.undo() && probeDiff(probe(s), clean) < 1e-5f, "stroke, add layer, undo, undo (%f)", probeDiff(probe(s), clean));
  s.dab(B_STANDARD, front, 0.3f, 1, 1, 0, WHITE);
  s.divide(8000000);
  CHECK(s.undo() && s.undo() && probeDiff(probe(s), clean) < 1e-5f, "stroke, divide, undo, undo (%f)", probeDiff(probe(s), clean));
  // Mesh-wide operations wait while a transform is in progress.
  s.transformBegin();
  CHECK(!s.divide(8000000) && !s.remesh(64) && !s.undo(), "no topology change or undo during a transform");
  s.maskOp(MASK_INVERT);
  s.addLayer();
  CHECK(s.layerCount() == 0, "no layer added during a transform");
  s.transformApply(shift);
  s.transformEnd();
  CHECK(s.undo() && probeDiff(probe(s), clean) < 1e-5f, "transform still undoes after refused operations");
  // Malformed projects: a huge vertex count and a degenerate triangle are rejected, not crashed on.
  auto u32 = [](std::string& b, uint32_t v) { b.append((const char*)&v, 4); };
  std::string huge("ARGILE01", 8);
  u32(huge, 1); u32(huge, 2);                                  // L=1, two levels
  u32(huge, 0xFFFFFFFFu); u32(huge, 3); u32(huge, 0); u32(huge, 1); u32(huge, 2); u32(huge, 0);
  huge.append(64, '\0');
  CHECK(!s.loadProject(huge.data(), huge.size()), "huge vertex count rejected");
  std::string degen("ARGILE01", 8);
  u32(degen, 0); u32(degen, 1);                                // L=0, one level
  u32(degen, 3); u32(degen, 3); u32(degen, 0); u32(degen, 0); u32(degen, 0); u32(degen, 0);
  u32(degen, 9); degen.append(36, '\0'); u32(degen, 9); degen.append(36, '\0'); u32(degen, 3); degen.append(12, '\0');
  u32(degen, 0); u32(degen, 0xFFFFFFFFu);
  CHECK(!s.loadProject(degen.data(), degen.size()), "degenerate triangle rejected");
}

static void bench() {
  printf("\nbench (radius 0.15 = ~70px at default zoom, X symmetry, 4 dabs per frame)\n");
  Sculptor s;
  s.primitive(P_SPHERE);
  for (int lvl = 0; lvl < 3; lvl++) {
    double t0 = now();
    s.divide(20000000);
    double tDiv = now() - t0;
    if (lvl == 0) continue;
    const int brushes[] = {B_STANDARD, B_CLAY, B_SMOOTH, B_INFLATE};
    const char* bn[] = {"standard", "clay", "smooth", "inflate"};
    for (float rad : {0.15f, 0.5f}) {
      for (int bi = 0; bi < 4; bi++) {
        double tDab = 0, tUpd = 0, tRay = 0, mv = 0, fc = 0, sl = 0;
        int dabs = 0, frames = 0;
        size_t verts = 0;
        s.strokeBegin();
        for (int i = 0; i < 400; i++) {
          float a = -0.6f + 1.2f * i / 400;
          float o[3] = {0, 0, 4}, d[3] = {std::sin(a) * 0.25f, 0.1f, -1};
          float l = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
          for (float& x : d) x /= l;
          Hit h;
          double t1 = now();
          bool ok = s.raycast(o, d, h);
          tRay += now() - t1;
          if (!ok) continue;
          float m[3] = {-h.p[0], h.p[1], h.p[2]};
          t1 = now();
          s.dab(brushes[bi], h.p, rad, 0.5f, 1, 0, WHITE);
          s.dab(brushes[bi], m, rad, 0.5f, 1, 0, WHITE);
          tDab += now() - t1;
          dabs += 2;
          (void)sl;
          if (i % 4 == 3) { t1 = now(); s.update(); tUpd += now() - t1; frames++; mv += s.statLeaves; }
        }
        s.strokeEnd();
        s.undo();
        s.update();
        (void)verts;
        printf("  %8u verts  r=%.2f %-9s  dab %6.1f us   raycast %5.1f us   frame update %6.1f us (%5.0f leaves)   frame total %6.1f us\n",
               s.nv, rad, bn[bi], tDab / dabs, tRay / (dabs / 2), tUpd / frames, mv / frames, (tDab + tRay + tUpd) / frames);
      }
    }
    printf("  divide to %u verts: %.0f ms\n", s.nv, tDiv / 1000);
  }
  double t0 = now();
  s.levelDown();
  printf("  level down: %.0f ms\n", (now() - t0) / 1000);
  t0 = now();
  s.levelUp();
  printf("  level up: %.0f ms\n", (now() - t0) / 1000);
  for (int res : {128, 256}) {
    t0 = now();
    s.remesh(res);
    printf("  remesh %d: %.0f ms -> %u verts\n", res, (now() - t0) / 1000, s.nv);
    s.undo();
  }
  // Dynamic topology: one frame's refine along a stroke, on a fresh sphere and on a 4x denser one.
  for (int dense = 0; dense < 2; dense++) {
    Sculptor d;
    d.primitive(P_SPHERE);
    if (dense) d.divide(8000000);
    d.strokeBegin(true);
    double tr = 0;
    int frames = 0;
    for (int i = 0; i < 40; i++) {
      float a = -0.6f + i * 0.03f, c[6] = {std::sin(a), 0.1f, std::cos(a), std::sin(a + 0.015f), 0.1f, std::cos(a + 0.015f)};
      t0 = now();
      if (d.refine(c, 2, 0.15f, 0.15f * 0.04f, 8000000)) frames++;
      tr += now() - t0;
    }
    d.strokeEnd();
  }
}

int main(int argc, char** argv) {
  double t0 = now();
  tests();
  featureTests();
  printf("%s (%d failures, %.0f ms)\n", fails ? "TESTS FAILED" : "tests ok", fails, (now() - t0) / 1000);
  if (argc > 1 && !strcmp(argv[1], "--bench")) bench();
  return fails ? 1 : 0;
}
