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
}

int main(int argc, char** argv) {
  double t0 = now();
  tests();
  printf("%s (%d failures, %.0f ms)\n", fails ? "TESTS FAILED" : "tests ok", fails, (now() - t0) / 1000);
  if (argc > 1 && !strcmp(argv[1], "--bench")) bench();
  return fails ? 1 : 0;
}
