// Argile sculpt core: chunked (PBVH-style) triangle mesh, brushes, undo, subdivision levels, voxel remesh.
// Data is kept in "node order": vertices are grouped by the BVH leaf that owns them, so a brush touches a few
// contiguous ranges and the GPU upload per frame is a few small buffer ranges.
#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace argile {

enum Brush { B_STANDARD, B_CLAY, B_CLAYBUILD, B_CREASE, B_INFLATE, B_PINCH, B_FLATTEN, B_POLISH, B_LAYER, B_SMOOTH, B_MASK, B_PAINT, B_MOVE, B_SNAKE, B_COUNT };
enum MaskOp { MASK_INVERT, MASK_CLEAR, MASK_BLUR, MASK_SHARPEN };
enum Prim { P_SPHERE, P_CUBE, P_CYLINDER, P_TORUS, P_PLANE, P_COUNT };

struct Node {
  float mn[3], mx[3];
  int32_t left = -1, right = -1, parent = -1;
  uint32_t tStart = 0, tCount = 0, vStart = 0, vCount = 0;
  bool leaf() const { return left < 0; }
};

// One subdivision level, in canonical (subdivision) vertex order. Arrays are shared, never mutated.
struct Level {
  uint32_t n = 0;
  std::shared_ptr<const std::vector<uint32_t>> idx;
  std::shared_ptr<const std::vector<float>> detail, paint, mask;
};

struct Snapshot { std::vector<float> pos, paint, mask; std::vector<Level> levels; int L = 0; };

struct UndoEntry {
  std::unique_ptr<Snapshot> topo;           // topology change
  std::vector<uint32_t> v;                  // or: stroke, old values of touched vertices
  std::vector<float> pos, paint, mask;
};

struct Hit { float p[3]; float t; };

class Sculptor {
public:
  // Render data, node order. paint is sRGB 0..1; col = RGBA8 of paint with mask in alpha.
  std::vector<float> pos, nrm, paint, mask;
  std::vector<uint32_t> col, idx;
  uint32_t nv = 0, nt = 0;
  uint32_t topoVersion = 0;            // bumps when topology (and so all buffers) changed
  std::vector<uint32_t> ranges;        // (vStart, vCount) pairs to upload, filled by update()
  uint32_t statLeaves = 0;             // leaves refreshed by the last update()

  void primitive(int kind);
  bool loadOBJ(const char* text, size_t len);
  std::string saveOBJ() const;

  bool raycast(const float o[3], const float d[3], Hit& hit) const;
  void strokeBegin();
  void strokeEnd();
  void dab(int brush, const float c[3], float r, float strength, float sign, float focal, const float rgb[3]);
  int grabBegin(const float c[3], float r, float focal);
  void grabMove(int g, const float d[3]);
  void snake(const float c[3], float r, float focal, const float d[3]);
  size_t update();                     // once per frame: normals + upload ranges for what changed

  bool undo();
  bool redo();
  bool canUndo() const { return !undos.empty(); }
  bool canRedo() const { return !redos.empty(); }

  bool divide(uint32_t maxTris);
  bool levelDown();
  bool levelUp();
  bool deleteHigher();
  int level() const { return L; }
  int levelCount() const { return (int)levels.size(); }
  bool remesh(int res);
  void maskOp(int op);
  void bounds(float out[4]) const;     // center xyz, radius

private:
  std::vector<Node> nodes;
  std::vector<uint32_t> perm, vleaf, faceLeaf;  // node-order vertex -> canonical vertex; owner leaf; leaf of each triangle
  std::vector<uint32_t> vfStart, vfList, nbStart, nbList;
  std::vector<float> fn;               // face normals (area weighted)
  // per-frame change tracking by leaf (stamps compare against gen, which bumps every update())
  std::vector<uint32_t> geomLeaves, colorLeaves, uploadLeaves, strokeLeaves;
  std::vector<uint32_t> leafGeomStamp, leafColorStamp, leafStamp, leafStrokeStamp, vstamp;
  std::vector<uint32_t> foreignStart, foreignList;  // per leaf: vertices its triangles use but other leaves own
  uint32_t gen = 1;
  // brush scratch
  std::vector<uint32_t> sel, touchedLeaves;
  std::vector<float> seld, w, tmp;
  float lut[1024]; float lutFocal = 1e9f;
  // undo
  std::vector<uint32_t> touchStamp; std::vector<int32_t> recIdx; uint32_t strokeId = 0;
  UndoEntry cur; bool inStroke = false;
  std::vector<UndoEntry> undos, redos;
  // multires
  std::vector<Level> levels; int L = 0;
  struct Grab { std::vector<uint32_t> v, leaves; std::vector<float> w, orig; };
  std::vector<Grab> grabs;

  void setMesh(std::vector<float> cpos, std::vector<uint32_t> cidx, std::vector<float> cpaint = {}, std::vector<float> cmask = {});
  void build(std::vector<float>&& cpos, std::vector<uint32_t>&& cidx, std::vector<float>&& cpaint, std::vector<float>&& cmask);
  std::vector<float> canon(const std::vector<float>& a, int comps) const;
  void gather(const float c[3], float r);
  void setFalloff(float focal);
  void rec(uint32_t v);
  void markGeom(uint32_t l) { if (leafGeomStamp[l] != gen) { leafGeomStamp[l] = gen; geomLeaves.push_back(l); } }
  void markColor(uint32_t v) { uint32_t l = vleaf[v]; if (leafColorStamp[l] != gen) { leafColorStamp[l] = gen; colorLeaves.push_back(l); } }
  void vertexNormal(uint32_t v);
  void afterMove(const uint32_t* vs, size_t n, const std::vector<uint32_t>& leaves);
  void growUp(uint32_t leaf);
  void refitLeaf(uint32_t leaf);
  void refitUp(const std::vector<uint32_t>& leaves);
  void refitAll();
  void computeAllNormals();
  void packColor(uint32_t v);
  std::unique_ptr<Snapshot> capture() const;
  void restore(const Snapshot& s);
  void pushUndo(UndoEntry&& e);
  void pushTopo();
  bool moveEntry(std::vector<UndoEntry>& from, std::vector<UndoEntry>& to);
};

}  // namespace argile
