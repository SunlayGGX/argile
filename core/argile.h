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

// Sculpt layer: per-vertex offsets (node order in Sculptor, canonical order in a Snapshot).
// The shown surface is base + sum of strength * d over visible layers.
struct Layer {
  std::string name;
  float strength = 1;
  bool visible = true;
  std::vector<float> d;
  float effective() const { return visible ? strength : 0.f; }
};

struct Snapshot {
  std::vector<float> pos, paint, mask; std::vector<Level> levels; int L = 0;
  std::vector<float> base; std::vector<Layer> layers; int active = -1;  // layers (base only when there are layers)
  size_t bytes() const;
};

struct UndoEntry {
  std::unique_ptr<Snapshot> topo;           // topology change
  std::vector<uint32_t> v;                  // or: stroke, old values of touched vertices (canonical ids: node order changes on rebuild)
  std::vector<float> pos, paint, mask;
  int layer = -2;                           // with layers: the source the stroke wrote (-1 base, else layer), old values in src
  std::vector<float> src;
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
  std::string saveSTL() const;                   // binary STL of the shown surface
  std::string saveProject() const;               // .argile: everything, including levels and layers
  bool loadProject(const char* data, size_t len); // false (and nothing changed) if the data is not a valid project
  uint64_t changeCount() const { return changes; }  // bumps on every edit, undo and redo

  bool raycast(const float o[3], const float d[3], Hit& hit) const;
  void strokeBegin(bool topology = false);     // topology: the stroke may refine() (dynamic topology); undo snapshots the mesh
  void strokeEnd();
  void dab(int brush, const float c[3], float r, float strength, float sign, float focal, const float rgb[3]);
  int grabBegin(const float c[3], float r, float focal);
  void grabMove(int g, const float d[3]);
  void snake(const float c[3], float r, float focal, const float d[3]);
  int pickVertex(const float p[3], float maxDist) const;  // nearest vertex to p within maxDist, or -1
  int grabVertex(int v);                                  // grab handle that moves only vertex v (use grabMove)
  // Dynamic topology: split edges longer than maxEdge in triangles near the given dab centers. Rebuilds the mesh
  // (drops subdivision levels) and returns true if anything was split. Call inside a strokeBegin(true) stroke.
  bool refine(const float* centers, size_t count, float r, float maxEdge, uint32_t maxTris);

  // Alpha: grayscale size x size image (0..1) that shapes dabs, oriented by the frame (unit right, up vectors).
  void setAlpha(const float* img, int size);   // size 0 turns it off
  void setAlphaFrame(const float right[3], const float up[3]);

  // Transform the unmasked part (mask weights it). m is a row-major 3x4 affine matrix applied to the
  // positions at transformBegin, so each call replaces the previous one. One undo step per begin/end.
  void transformBegin();
  void transformApply(const float m[12]);
  void transformEnd();
  void pivot(float out[3]) const;              // center of the unmasked part (all of it if fully masked)

  // Layers. Adding, deleting and merging are undoable; strength and visibility are not (like a slider).
  static constexpr size_t MAX_LAYERS = 64;
  int layerCount() const { return (int)layers.size(); }
  const Layer& layer(int i) const { return layers[i]; }
  int activeLayer() const { return active; }   // -1: sculpting goes to the base mesh
  void setActiveLayer(int i) { active = (i >= -1 && i < (int)layers.size()) ? i : -1; }
  void addLayer();
  void deleteLayer(int i);
  void mergeLayers();                          // bake every layer into the base mesh
  void setLayerStrength(int i, float s);
  void setLayerVisible(int i, bool v);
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
  std::vector<uint32_t> perm, iperm, vleaf, faceLeaf;  // node-order -> canonical vertex and back; owner leaf; leaf of each triangle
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
  UndoEntry cur; bool inStroke = false, strokeTopo = false, inTransform = false;
  bool busy() const { return inStroke || inTransform; }  // mesh-wide edits wait until the stroke or transform ends
  std::vector<UndoEntry> undos, redos;
  uint64_t changes = 0;
  // layers (node order); base is the mesh without layers, kept only while there are layers
  std::vector<Layer> layers; std::vector<float> base; int active = -1;
  std::vector<float> tBase; std::vector<std::vector<float>> tLayers;  // transform start values, with layers
  // alpha
  std::vector<float> alpha; int alphaN = 0; float aRight[3] = {1, 0, 0}, aUp[3] = {0, 1, 0};
  // multires
  std::vector<Level> levels; int L = 0;
  struct Grab { std::vector<uint32_t> v, leaves; std::vector<float> w, orig; };
  std::vector<Grab> grabs;

  void setMesh(std::vector<float> cpos, std::vector<uint32_t> cidx, std::vector<float> cpaint = {}, std::vector<float> cmask = {});
  // attrs: extra 3-float-per-vertex arrays in the same (canonical) order as cpos, permuted to node order in place
  void build(std::vector<float>&& cpos, std::vector<uint32_t>&& cidx, std::vector<float>&& cpaint, std::vector<float>&& cmask,
             const std::vector<std::vector<float>*>& attrs = {});
  std::vector<std::vector<float>*> layerAttrs();
  void commitStroke();                 // with layers: move what the current stroke changed into the active source
  void sourcesToPos(uint32_t v);       // pos = base + layers, for one vertex
  void allSourcesToPos();
  void bakeLayers();                   // drop layer data, keeping the shown surface as the mesh
  void markAllGeom();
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
