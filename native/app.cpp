// Argile desktop app (Windows 10/11, x64 + ARM64).
// D3D11 viewport, Direct2D/DirectWrite touch UI, WM_POINTER input (pen pressure, barrel button, eraser, multi-touch).
#define _CRT_SECURE_NO_WARNINGS
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <windowsx.h>
#include <commdlg.h>
#include <shellapi.h>
#include <shlobj.h>
#include <winhttp.h>
#include <d2d1.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dwrite.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <cctype>
#include <cwchar>
#include <cmath>
#include <cstdio>
#include <functional>
#include <map>
#include <string>
#include <thread>
#include <vector>

#include "argile.h"
#include "version.h"
#define WIDEN2(x) L##x
#define WIDEN(x) WIDEN2(x)
static const wchar_t* VERSION_W = WIDEN(ARGILE_VERSION);

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "d3dcompiler.lib")
#pragma comment(lib, "d2d1.lib")
#pragma comment(lib, "dwrite.lib")
#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "comdlg32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "winhttp.lib")

using Microsoft::WRL::ComPtr;
using namespace argile;

// ================================================================ math
struct V3 {
  float x = 0, y = 0, z = 0;
  V3() = default;
  V3(float a, float b, float c) : x(a), y(b), z(c) {}
  V3 operator+(V3 o) const { return {x + o.x, y + o.y, z + o.z}; }
  V3 operator-(V3 o) const { return {x - o.x, y - o.y, z - o.z}; }
  V3 operator*(float s) const { return {x * s, y * s, z * s}; }
  float dot(V3 o) const { return x * o.x + y * o.y + z * o.z; }
  float len() const { return std::sqrt(dot(*this)); }
  V3 norm() const { float l = len(); return l > 0 ? *this * (1 / l) : *this; }
};
struct Quat {
  float x = 0, y = 0, z = 0, w = 1;
  static Quat axis(V3 a, float ang) { a = a.norm(); float s = std::sin(ang / 2); return {a.x * s, a.y * s, a.z * s, std::cos(ang / 2)}; }
  Quat operator*(Quat b) const {
    return {w * b.x + x * b.w + y * b.z - z * b.y, w * b.y - x * b.z + y * b.w + z * b.x,
            w * b.z + x * b.y - y * b.x + z * b.w, w * b.w - x * b.x - y * b.y - z * b.z};
  }
  V3 rot(V3 v) const {  // v + 2w(q x v) + 2 q x (q x v)
    V3 q{x, y, z};
    V3 t{2 * (q.y * v.z - q.z * v.y), 2 * (q.z * v.x - q.x * v.z), 2 * (q.x * v.y - q.y * v.x)};
    return v + t * w + V3{q.y * t.z - q.z * t.y, q.z * t.x - q.x * t.z, q.x * t.y - q.y * t.x};
  }
  Quat normed() const { float l = std::sqrt(x * x + y * y + z * z + w * w); return {x / l, y / l, z / l, w / l}; }
};
struct M3 { float m[9]; V3 apply(V3 v) const { return {m[0] * v.x + m[1] * v.y + m[2] * v.z, m[3] * v.x + m[4] * v.y + m[5] * v.z, m[6] * v.x + m[7] * v.y + m[8] * v.z}; } };

// ================================================================ state
// The shelf: the core brushes, then app-side tools.
static const int TOOL_VERTEX = B_COUNT, SHELF_COUNT = B_COUNT + 1;
static const wchar_t* BRUSH_NAMES[] = {L"Standard", L"Clay", L"Clay Build", L"Crease", L"Inflate", L"Pinch", L"Flatten",
                                       L"Polish", L"Layer", L"Smooth", L"Mask", L"Paint", L"Move", L"Snake Hook", L"Vertex"};
static const char BRUSH_KEYS[] = "1234567890\0\0g\0v";
enum GizmoMode { GZ_MOVE, GZ_ROTATE, GZ_SCALE };
struct Settings {
  int brush = B_STANDARD;
  float size = 70, intensity = 0.5f, focal = 0, lazy = 0, spacing = 0.12f, radial = 1, res = 128;
  bool sub = false, smooth = false, mask = false, symX = true, symY = false, symZ = false;
  bool pSize = true, pInt = true, wire = false, flat = false, panel = true;
  int matcap = 0;
  float color[3] = {0.69f, 0.25f, 0.16f};
  int alpha = 0;                       // 0 off, else ALPHAS index (custom image is the last)
  bool dyntopo = false;
  float edge = 15;                     // dynamic topology: target edge length, % of the brush radius
  bool gizmo = false;
  int gizmoMode = GZ_MOVE;
  bool refFront = false;
  float refOpacity = 0.5f, refScale = 1, refX = 0, refY = 0;
  bool checkUpdates = true;            // ask GitHub for a newer release at startup
} S;

static Sculptor sc;
static HWND hwnd;
static float dpi = 1;  // UI scale
static int W = 1280, H = 800;
static bool needsRender = true;
static std::wstring toast;
static ULONGLONG toastUntil = 0;
static std::function<void()> pendingOp;  // long op: runs after a frame showing the toast
static double sculptMs = 0, lastSculptMs = 0;  // CPU time in brushes + mesh update for the last frame
static double nowMs() { LARGE_INTEGER f, c; QueryPerformanceFrequency(&f); QueryPerformanceCounter(&c); return c.QuadPart * 1000.0 / f.QuadPart; }

// camera
static V3 camPos{0, 0, 4.5f}, target{0, 0, 0};
static Quat camRot;
static const float FOV = 30.f * 3.14159265f / 180.f;

static void say(const std::wstring& m, int ms = 1800) { toast = m; toastUntil = GetTickCount64() + ms; needsRender = true; }

// ================================================================ files, settings, document
static std::wstring appDataDir(REFKNOWNFOLDERID id) {  // %APPDATA%\Argile or %LOCALAPPDATA%\Argile, created
  PWSTR p = nullptr;
  std::wstring d = SUCCEEDED(SHGetKnownFolderPath(id, KF_FLAG_CREATE, nullptr, &p)) ? std::wstring(p) + L"\\Argile" : L"";
  CoTaskMemFree(p);
  if (!d.empty()) CreateDirectoryW(d.c_str(), nullptr);
  return d;
}
static bool readFile(const std::wstring& path, std::string& out) {
  FILE* f = _wfopen(path.c_str(), L"rb");
  if (!f) return false;
  out.clear();
  char buf[1 << 16];
  size_t n;
  while ((n = fread(buf, 1, sizeof buf, f)) > 0) out.append(buf, n);
  bool ok = !ferror(f);
  fclose(f);
  return ok;
}
// Write next to the target, then swap it in: a failed or interrupted save never destroys the previous file.
static bool writeFileSafe(const std::wstring& path, const std::string& data) {
  std::wstring tmp = path + L".tmp";
  FILE* f = _wfopen(tmp.c_str(), L"wb");
  if (!f) return false;
  bool ok = fwrite(data.data(), 1, data.size(), f) == data.size();
  ok = (fflush(f) == 0) && ok;
  fclose(f);
  if (ok) ok = MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
  if (!ok) DeleteFileW(tmp.c_str());
  return ok;
}
static std::wstring lowerExt(const std::wstring& p) {
  size_t d = p.find_last_of(L'.'), sl = p.find_last_of(L"\\/");
  std::wstring e = d == std::wstring::npos || (sl != std::wstring::npos && d < sl) ? L"" : p.substr(d);
  for (auto& c : e) c = (wchar_t)towlower(c);
  return e;
}
static std::wstring baseName(const std::wstring& p) { size_t sl = p.find_last_of(L"\\/"); return sl == std::wstring::npos ? p : p.substr(sl + 1); }

// Settings: key=value lines in %APPDATA%\Argile\settings.ini, read at start and written at exit.
struct SettingRef { const char* key; float* f; bool* b; int* i; };
static std::vector<SettingRef> settingRefs() {
  return {{"brush", nullptr, nullptr, &S.brush}, {"size", &S.size}, {"intensity", &S.intensity}, {"focal", &S.focal},
          {"lazy", &S.lazy}, {"spacing", &S.spacing}, {"radial", &S.radial}, {"remesh_res", &S.res},
          {"sym_x", nullptr, &S.symX}, {"sym_y", nullptr, &S.symY}, {"sym_z", nullptr, &S.symZ},
          {"pressure_size", nullptr, &S.pSize}, {"pressure_intensity", nullptr, &S.pInt}, {"wire", nullptr, &S.wire},
          {"flat", nullptr, &S.flat}, {"panel", nullptr, &S.panel}, {"matcap", nullptr, nullptr, &S.matcap},
          {"color_r", &S.color[0]}, {"color_g", &S.color[1]}, {"color_b", &S.color[2]}, {"alpha", nullptr, nullptr, &S.alpha},
          {"dyntopo", nullptr, &S.dyntopo}, {"dyntopo_edge", &S.edge}, {"gizmo_mode", nullptr, nullptr, &S.gizmoMode},
          {"ref_front", nullptr, &S.refFront}, {"ref_opacity", &S.refOpacity}, {"ref_scale", &S.refScale},
          {"ref_x", &S.refX}, {"ref_y", &S.refY}, {"check_updates", nullptr, &S.checkUpdates}};
}
static std::wstring settingsPath() { std::wstring d = appDataDir(FOLDERID_RoamingAppData); return d.empty() ? d : d + L"\\settings.ini"; }
static void saveSettings() {
  std::string out = "# Argile settings\n";
  char buf[128];
  for (auto& r : settingRefs()) {
    if (r.f) snprintf(buf, sizeof buf, "%s=%g\n", r.key, *r.f);
    else if (r.b) snprintf(buf, sizeof buf, "%s=%d\n", r.key, *r.b ? 1 : 0);
    else snprintf(buf, sizeof buf, "%s=%d\n", r.key, *r.i);
    out += buf;
  }
  std::wstring p = settingsPath();
  if (!p.empty()) writeFileSafe(p, out);
}
static void loadSettings() {
  std::string text;
  std::wstring p = settingsPath();
  if (p.empty() || !readFile(p, text)) return;
  auto refs = settingRefs();
  size_t at = 0;
  while (at < text.size()) {
    size_t e = text.find('\n', at);
    if (e == std::string::npos) e = text.size();
    std::string line = text.substr(at, e - at);
    at = e + 1;
    size_t eq = line.find('=');
    if (eq == std::string::npos) continue;
    std::string k = line.substr(0, eq);
    double v = atof(line.c_str() + eq + 1);
    if (!std::isfinite(v)) continue;
    for (auto& r : refs)
      if (k == r.key) { if (r.f) *r.f = (float)v; else if (r.b) *r.b = v != 0; else *r.i = (int)v; }
  }
  // the file is user-editable: keep every value in the range the UI allows
  auto cl = [](float& x, float lo, float hi) { x = std::min(hi, std::max(lo, x)); };
  cl(S.size, 5, 300); cl(S.intensity, 0.01f, 1); cl(S.focal, -1, 1); cl(S.lazy, 0, 80); cl(S.spacing, 0.03f, 0.5f);
  cl(S.radial, 1, 16); cl(S.res, 32, 256); cl(S.edge, 3, 50); cl(S.refOpacity, 0.05f, 1); cl(S.refScale, 0.1f, 4);
  cl(S.refX, -1, 1); cl(S.refY, -1, 1);
  for (float& c : S.color) cl(c, 0, 1);
  if (S.brush < 0 || S.brush >= SHELF_COUNT) S.brush = B_STANDARD;
  if (S.gizmoMode < GZ_MOVE || S.gizmoMode > GZ_SCALE) S.gizmoMode = GZ_MOVE;
}

// Document: the open .argile file (empty when untitled) and the edit count it was saved at.
static std::wstring docPath, docName = L"Untitled";
static uint64_t savedChanges = 0, autosavedChanges = 0;
static bool selfTest = false;  // --shot: never touch the user's autosave
static std::thread autosaveThread;
static bool docDirty() { return sc.changeCount() != savedChanges; }
// Each running Argile autosaves to its own file and holds a named mutex while alive, so a second window never
// mistakes the first one's autosave for a crash. A file whose mutex is gone was left by a crash.
static std::wstring autosaveName(DWORD pid) { return L"autosave-" + std::to_wstring(pid) + L".argile"; }
static std::wstring aliveMutexName(DWORD pid) { return L"Local\\Argile-alive-" + std::to_wstring(pid); }
static std::wstring autosavePath() { std::wstring d = appDataDir(FOLDERID_LocalAppData); return d.empty() ? d : d + L"\\" + autosaveName(GetCurrentProcessId()); }
// Autosaves of sessions that are no longer running, newest first.
static std::vector<std::wstring> orphanAutosaves() {
  std::vector<std::pair<FILETIME, std::wstring>> found;
  std::wstring d = appDataDir(FOLDERID_LocalAppData);
  WIN32_FIND_DATAW fd;
  HANDLE f = d.empty() ? INVALID_HANDLE_VALUE : FindFirstFileW((d + L"\\autosave-*.argile").c_str(), &fd);
  if (f == INVALID_HANDLE_VALUE) return {};
  do {
    DWORD pid = (DWORD)wcstoul(fd.cFileName + 9, nullptr, 10);
    if (pid == GetCurrentProcessId()) continue;
    if (HANDLE m = OpenMutexW(SYNCHRONIZE, FALSE, aliveMutexName(pid).c_str())) { CloseHandle(m); continue; }  // still running
    found.push_back({fd.ftLastWriteTime, d + L"\\" + fd.cFileName});
  } while (FindNextFileW(f, &fd));
  FindClose(f);
  std::sort(found.begin(), found.end(), [](auto& a, auto& b) { return CompareFileTime(&a.first, &b.first) > 0; });
  std::vector<std::wstring> out;
  for (auto& x : found) out.push_back(x.second);
  return out;
}
static void waitAutosave() { if (autosaveThread.joinable()) autosaveThread.join(); }
static void updateTitle() {
  static std::wstring shown;
  std::wstring t = docName + (docDirty() ? L"*" : L"") + L" \x2014 Argile " + VERSION_W;
  if (t != shown) { shown = t; SetWindowTextW(hwnd, t.c_str()); }
}

// ================================================================ alphas (brush stamps)
static const int ALPHA_N = 128;
static const wchar_t* ALPHA_NAMES[] = {L"Off", L"Pores", L"Scales", L"Weave", L"Cracks", L"Square", L"Custom"};
static const int ALPHA_COUNT = 7, ALPHA_CUSTOM = 6;
static std::vector<std::vector<float>> alphaImgs(ALPHA_COUNT);  // [0] and an unloaded custom slot stay empty

static float hash2(int x, int y, int seed) {
  uint32_t h = (uint32_t)x * 374761393u + (uint32_t)y * 668265263u + (uint32_t)seed * 2246822519u;
  h = (h ^ (h >> 13)) * 1274126177u;
  return ((h ^ (h >> 16)) & 0xffffff) / 16777215.f;
}
static float valueNoise(float x, float y, int seed) {
  int xi = (int)std::floor(x), yi = (int)std::floor(y);
  float fx = x - xi, fy = y - yi, ux = fx * fx * (3 - 2 * fx), uy = fy * fy * (3 - 2 * fy);
  float a = hash2(xi, yi, seed), b = hash2(xi + 1, yi, seed), c = hash2(xi, yi + 1, seed), d = hash2(xi + 1, yi + 1, seed);
  return (a + (b - a) * ux) * (1 - uy) + (c + (d - c) * ux) * uy;
}
static void makeAlphas() {
  const int N = ALPHA_N;
  for (int k = 1; k < ALPHA_CUSTOM; k++) alphaImgs[k].assign((size_t)N * N, 0.f);
  for (int i = 0; i < 70; i++) {  // pores: soft round pits of random size
    float cx = hash2(i, 1, 7) * N, cy = hash2(i, 2, 7) * N, r = 2.5f + hash2(i, 3, 7) * 4.5f;
    for (int y = 0; y < N; y++)
      for (int x = 0; x < N; x++) {
        float d = std::hypot(x - cx, y - cy) / r;
        if (d < 1) { float& a = alphaImgs[1][(size_t)y * N + x]; a = std::max(a, (1 - d * d) * (1 - d * d)); }
      }
  }
  const int G = 7;  // scales: raised cells with grooves (Worley F2 - F1)
  for (int y = 0; y < N; y++)
    for (int x = 0; x < N; x++) {
      float px = (float)x / N * G, py = (float)y / N * G, f1 = 9, f2 = 9;
      for (int j = -1; j <= G; j++)
        for (int i = -1; i <= G; i++) {
          float cx = i + 0.15f + 0.7f * hash2(i, j, 3) + (j & 1) * 0.5f, cy = j + 0.15f + 0.7f * hash2(i, j, 4);
          float d = std::hypot(px - cx, py - cy);
          if (d < f1) { f2 = f1; f1 = d; } else if (d < f2) f2 = d;
        }
      alphaImgs[2][(size_t)y * N + x] = std::min(1.f, (f2 - f1) * 3.f) * (1 - 0.35f * f1);
    }
  for (int y = 0; y < N; y++)  // weave: blocks of threads, alternating direction
    for (int x = 0; x < N; x++) {
      int cell = (x / 16 + y / 16) & 1;
      float t = cell ? (float)y : (float)x;
      float thread = 0.5f + 0.5f * std::cos(t / 16.f * 3 * 6.2831853f);
      float bulge = std::sin(((cell ? x : y) % 16) / 16.f * 3.14159265f);
      alphaImgs[3][(size_t)y * N + x] = thread * (0.4f + 0.6f * bulge);
    }
  for (int y = 0; y < N; y++)  // cracks: ridges of layered noise, inverted so the cracks cut in when used with Sub
    for (int x = 0; x < N; x++) {
      float n = 0, amp = 0.5f, fr = 4.f / N;
      for (int o = 0; o < 4; o++) { n += (valueNoise(x * fr, y * fr, 11 + o) - 0.5f) * amp; amp *= 0.5f; fr *= 2; }
      alphaImgs[4][(size_t)y * N + x] = std::pow(std::max(0.f, 1 - std::fabs(n) * 9.f), 3.f);
    }
  for (int y = 0; y < N; y++)  // square stamp with a soft edge
    for (int x = 0; x < N; x++) {
      float u = std::fabs((x + 0.5f) / N * 2 - 1), v = std::fabs((y + 0.5f) / N * 2 - 1), m = std::max(u, v);
      alphaImgs[5][(size_t)y * N + x] = std::min(1.f, std::max(0.f, (0.7f - m) / 0.06f));
    }
}
static void applyAlpha() {
  if (S.alpha <= 0 || S.alpha >= ALPHA_COUNT || alphaImgs[S.alpha].empty()) { S.alpha = 0; sc.setAlpha(nullptr, 0); return; }
  int n = (int)std::lround(std::sqrt((double)alphaImgs[S.alpha].size()));
  sc.setAlpha(alphaImgs[S.alpha].data(), n);
}

// ================================================================ D3D / D2D
static ComPtr<ID3D11Device> dev;
static ComPtr<ID3D11DeviceContext> ctx;
static ComPtr<IDXGISwapChain> swap;
static ComPtr<ID3D11RenderTargetView> rtvMS;
static ComPtr<ID3D11Texture2D> colorMS, depthTex;
static ComPtr<ID3D11DepthStencilView> dsv;
static ComPtr<ID3D11VertexShader> vs;
static ComPtr<ID3D11PixelShader> ps, psWire;
static ComPtr<ID3D11InputLayout> layout;
static ComPtr<ID3D11Buffer> vbPos, vbNrm, vbCol, ib, cb;
static ComPtr<ID3D11RasterizerState> rsSolid, rsWire;
static ComPtr<ID3D11BlendState> bsAlpha;
static ComPtr<ID3D11SamplerState> sampler;
static std::vector<ComPtr<ID3D11ShaderResourceView>> matcapSRV;
static uint32_t gpuTopo = 0;
static UINT msaa = 4;
static ComPtr<ID3D11VertexShader> vsQuad;
static ComPtr<ID3D11PixelShader> psQuad;
static ComPtr<ID3D11Buffer> cbQuad;
static ComPtr<ID3D11DepthStencilState> dssOff;
static ComPtr<ID3D11ShaderResourceView> refSRV;  // reference image, null when none
static UINT refW = 0, refH = 0;

static ComPtr<ID2D1Factory> d2f;
static ComPtr<ID2D1RenderTarget> d2;
static ComPtr<ID2D1SolidColorBrush> brush;
static ComPtr<IDWriteFactory> dwf;
static ComPtr<IDWriteTextFormat> tfUI, tfSmall, tfTitle;
static std::vector<ComPtr<ID2D1Bitmap>> matcapBmp, alphaBmp;
static std::vector<std::vector<uint32_t>> matcapPixels;

struct Matcap { const wchar_t* name; float base[3], spec, shine, rim; bool metal; };
static const Matcap MATCAPS[] = {
    {L"Red Clay", {0.78f, 0.3f, 0.22f}, 0.25f, 30, 0.25f, false}, {L"Grey Clay", {0.66f, 0.64f, 0.61f}, 0.15f, 20, 0.2f, false},
    {L"Skin", {0.88f, 0.64f, 0.54f}, 0.2f, 25, 0.4f, false},      {L"Porcelain", {0.92f, 0.92f, 0.94f}, 0.5f, 60, 0.1f, false},
    {L"Jade", {0.32f, 0.62f, 0.48f}, 0.45f, 50, 0.35f, false},    {L"Metal", {0.5f, 0.52f, 0.56f}, 0.9f, 12, 0.6f, true},
};

static std::vector<uint32_t> makeMatcap(const Matcap& m, int size) {  // RGBA8, same model as the web version
  std::vector<uint32_t> px((size_t)size * size);
  V3 L = V3(-0.45f, 0.6f, 0.66f).norm(), F = V3(0.6f, -0.4f, 0.5f).norm(), Hh = (L + V3(0, 0, 1)).norm();
  for (int y = 0; y < size; y++)
    for (int x = 0; x < size; x++) {
      float nx = (x + 0.5f) / size * 2 - 1, ny = 1 - (y + 0.5f) / size * 2, r = std::hypot(nx, ny);
      if (r > 1) { nx /= r; ny /= r; }
      float nz = std::sqrt(std::max(0.f, 1 - nx * nx - ny * ny));
      V3 n{nx, ny, nz};
      float diff = std::max(0.f, (n.dot(L) + 0.25f) / 1.25f), df = std::max(0.f, n.dot(F));
      float spec = std::pow(std::max(0.f, n.dot(Hh)), m.shine) * m.spec, rim = std::pow(1 - nz, 3.f) * m.rim;
      float t = std::min(1.f, std::max(0.f, (ny * 0.8f + 0.2f + 0.1f) / 0.4f)), env = m.metal ? 0.35f + 0.65f * t * t * (3 - 2 * t) : 0;
      uint32_t c = 0xff000000u;
      for (int k = 0; k < 3; k++) {
        float b = m.base[k];
        float v = m.metal ? b * (0.15f + 0.7f * diff) * env + spec + rim * 0.5f : b * (0.14f + 0.8f * diff + 0.12f * df) + spec + rim * (0.5f + 0.5f * b);
        c |= (uint32_t)(std::min(1.f, v) * 255) << (8 * k);
      }
      px[(size_t)y * size + x] = c;
    }
  return px;
}

static const char* SHADER = R"(
cbuffer C : register(b0) { float4x4 viewProj; float4x4 view; float4 flags; };
struct VI { float3 p : POSITION; float3 n : NORMAL; float4 c : COLOR; };
struct VO { float4 pos : SV_Position; float3 vn : NORMAL; float3 vp : TEXCOORD0; float4 c : COLOR; };
VO vs(VI i) {
  VO o;
  o.pos = mul(viewProj, float4(i.p, 1));
  o.vn = mul((float3x3)view, i.n);
  o.vp = mul(view, float4(i.p, 1)).xyz;
  o.c = i.c;
  return o;
}
Texture2D mc : register(t0);
SamplerState ss : register(s0);
float4 ps(VO i, bool front : SV_IsFrontFace) : SV_Target {
  float3 n = flags.x > 0.5 ? normalize(cross(ddy(i.vp), ddx(i.vp))) : normalize(i.vn);
  if (!front && flags.x < 0.5) n = -n;
  float3 m = mc.Sample(ss, n.xy * float2(0.495, -0.495) + 0.5).rgb;
  return float4(m * i.c.rgb * (1 - 0.65 * i.c.a), 1);
}
float4 psWire(VO i) : SV_Target { return float4(0, 0, 0, 0.22); }
// reference image: a screen rectangle (NDC) from the vertex id, no vertex buffer
cbuffer Q : register(b1) { float4 rect; float4 qp; };
Texture2D img : register(t1);
struct QO { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
QO vsQuad(uint id : SV_VertexID) {
  float2 t = float2(id & 1, id >> 1);
  QO o;
  o.pos = float4(lerp(rect.xy, rect.zw, t), 0.5, 1);
  o.uv = float2(t.x, 1 - t.y);
  return o;
}
float4 psQuad(QO i) : SV_Target { float4 c = img.Sample(ss, i.uv); return float4(c.rgb, c.a * qp.x); }
)";

static void check(HRESULT hr, const char* what) {
  if (SUCCEEDED(hr)) return;
  char msg[256];
  snprintf(msg, sizeof msg, "%s failed (0x%08lx)", what, (unsigned long)hr);
  MessageBoxA(nullptr, msg, "Argile", MB_ICONERROR);
  ExitProcess(1);
}

static void createTargets() {
  rtvMS.Reset(); colorMS.Reset(); depthTex.Reset(); dsv.Reset(); d2.Reset(); brush.Reset();
  matcapBmp.clear();
  check(swap->ResizeBuffers(0, W, H, DXGI_FORMAT_UNKNOWN, 0), "ResizeBuffers");
  D3D11_TEXTURE2D_DESC td{};
  td.Width = W; td.Height = H; td.MipLevels = 1; td.ArraySize = 1; td.SampleDesc.Count = msaa;
  td.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td.BindFlags = D3D11_BIND_RENDER_TARGET;
  check(dev->CreateTexture2D(&td, nullptr, &colorMS), "color target");
  check(dev->CreateRenderTargetView(colorMS.Get(), nullptr, &rtvMS), "rtv");
  td.Format = DXGI_FORMAT_D32_FLOAT; td.BindFlags = D3D11_BIND_DEPTH_STENCIL;
  check(dev->CreateTexture2D(&td, nullptr, &depthTex), "depth");
  check(dev->CreateDepthStencilView(depthTex.Get(), nullptr, &dsv), "dsv");
  ComPtr<IDXGISurface> surf;
  check(swap->GetBuffer(0, IID_PPV_ARGS(&surf)), "backbuffer");
  auto props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_DEFAULT, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96, 96);
  check(d2f->CreateDxgiSurfaceRenderTarget(surf.Get(), &props, &d2), "D2D target");
  d2->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
  d2->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1), &brush);
  for (auto& px : matcapPixels) {  // swatches: RGBA -> BGRA
    std::vector<uint32_t> bgra(px.size());
    for (size_t i = 0; i < px.size(); i++) { uint32_t c = px[i]; bgra[i] = (c & 0xff00ff00u) | ((c & 0xff) << 16) | ((c >> 16) & 0xff); }
    ComPtr<ID2D1Bitmap> bmp;
    d2->CreateBitmap(D2D1::SizeU(64, 64), bgra.data(), 64 * 4, D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED)), &bmp);
    matcapBmp.push_back(bmp);
  }
  alphaBmp.assign(ALPHA_COUNT, nullptr);
  for (int k = 1; k < ALPHA_COUNT; k++) {
    const auto& a = alphaImgs[k];
    if (a.empty()) continue;
    int n = (int)std::lround(std::sqrt((double)a.size()));
    std::vector<uint32_t> bgra(64 * 64);
    for (int y = 0; y < 64; y++)
      for (int x = 0; x < 64; x++) {
        uint32_t g = (uint32_t)(std::min(1.f, std::max(0.f, a[(size_t)(y * n / 64) * n + x * n / 64])) * 255);
        bgra[y * 64 + x] = 0xff000000u | g << 16 | g << 8 | g;
      }
    d2->CreateBitmap(D2D1::SizeU(64, 64), bgra.data(), 64 * 4, D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED)), &alphaBmp[k]);
  }
}

static void createTextFormats() {
  tfUI.Reset(); tfSmall.Reset(); tfTitle.Reset();
  dwf->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 15 * dpi, L"", &tfUI);
  dwf->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 12.5f * dpi, L"", &tfSmall);
  dwf->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 12 * dpi, L"", &tfTitle);
  for (auto* f : {tfUI.Get(), tfSmall.Get(), tfTitle.Get()}) {
    f->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    f->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
  }
}

static void initGraphics() {
  RECT rc;
  GetClientRect(hwnd, &rc);
  W = std::max<int>(1, rc.right); H = std::max<int>(1, rc.bottom);
  DXGI_SWAP_CHAIN_DESC sd{};
  sd.BufferCount = 2; sd.BufferDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM; sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
  sd.OutputWindow = hwnd; sd.SampleDesc.Count = 1; sd.Windowed = TRUE; sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
  sd.BufferDesc.Width = W; sd.BufferDesc.Height = H;
  check(D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION,
                                      &sd, &swap, &dev, nullptr, &ctx), "D3D11 device");
  UINT q = 0;
  dev->CheckMultisampleQualityLevels(DXGI_FORMAT_B8G8R8A8_UNORM, msaa, &q);
  if (!q) msaa = 1;

  ComPtr<ID3DBlob> vsb, psb, pwb, err;
  auto compile = [&](const char* entry, const char* target, ComPtr<ID3DBlob>& out) {
    if (FAILED(D3DCompile(SHADER, strlen(SHADER), "argile", nullptr, nullptr, entry, target, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &out, &err))) {
      MessageBoxA(nullptr, err ? (const char*)err->GetBufferPointer() : "shader", "Argile shader", MB_ICONERROR);
      ExitProcess(1);
    }
  };
  compile("vs", "vs_5_0", vsb); compile("ps", "ps_5_0", psb); compile("psWire", "ps_5_0", pwb);
  ComPtr<ID3DBlob> qvb, qpb;
  compile("vsQuad", "vs_5_0", qvb); compile("psQuad", "ps_5_0", qpb);
  dev->CreateVertexShader(qvb->GetBufferPointer(), qvb->GetBufferSize(), nullptr, &vsQuad);
  dev->CreatePixelShader(qpb->GetBufferPointer(), qpb->GetBufferSize(), nullptr, &psQuad);
  dev->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &vs);
  dev->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &ps);
  dev->CreatePixelShader(pwb->GetBufferPointer(), pwb->GetBufferSize(), nullptr, &psWire);
  D3D11_INPUT_ELEMENT_DESC il[] = {
      {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
      {"NORMAL", 0, DXGI_FORMAT_R32G32B32_FLOAT, 1, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
      {"COLOR", 0, DXGI_FORMAT_R8G8B8A8_UNORM, 2, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
  };
  check(dev->CreateInputLayout(il, 3, vsb->GetBufferPointer(), vsb->GetBufferSize(), &layout), "input layout");
  D3D11_BUFFER_DESC bd{};
  bd.ByteWidth = 144; bd.Usage = D3D11_USAGE_DEFAULT; bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
  dev->CreateBuffer(&bd, nullptr, &cb);
  D3D11_RASTERIZER_DESC rd{};
  rd.FillMode = D3D11_FILL_SOLID; rd.CullMode = D3D11_CULL_NONE; rd.DepthClipEnable = TRUE; rd.MultisampleEnable = TRUE;
  dev->CreateRasterizerState(&rd, &rsSolid);
  rd.FillMode = D3D11_FILL_WIREFRAME; rd.DepthBias = -200; rd.SlopeScaledDepthBias = -1.f; rd.AntialiasedLineEnable = TRUE;
  dev->CreateRasterizerState(&rd, &rsWire);
  D3D11_BLEND_DESC bl{};
  bl.RenderTarget[0].BlendEnable = TRUE;
  bl.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA; bl.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA; bl.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
  bl.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ZERO; bl.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE; bl.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;  // frame stays opaque (F12 PNGs)
  bl.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
  dev->CreateBlendState(&bl, &bsAlpha);
  D3D11_SAMPLER_DESC smp{};
  smp.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR; smp.AddressU = smp.AddressV = smp.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP; smp.MaxLOD = D3D11_FLOAT32_MAX;
  dev->CreateSamplerState(&smp, &sampler);
  bd.ByteWidth = 32;
  dev->CreateBuffer(&bd, nullptr, &cbQuad);
  D3D11_DEPTH_STENCIL_DESC dsd{};
  dsd.DepthEnable = FALSE;
  dev->CreateDepthStencilState(&dsd, &dssOff);

  for (const Matcap& m : MATCAPS) {
    auto px = makeMatcap(m, 256);
    D3D11_TEXTURE2D_DESC td{};
    td.Width = td.Height = 256; td.MipLevels = 1; td.ArraySize = 1; td.SampleDesc.Count = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.BindFlags = D3D11_BIND_SHADER_RESOURCE; td.Usage = D3D11_USAGE_IMMUTABLE;
    D3D11_SUBRESOURCE_DATA sdat{px.data(), 256 * 4, 0};
    ComPtr<ID3D11Texture2D> tex;
    ComPtr<ID3D11ShaderResourceView> srv;
    dev->CreateTexture2D(&td, &sdat, &tex);
    dev->CreateShaderResourceView(tex.Get(), nullptr, &srv);
    matcapSRV.push_back(srv);
    matcapPixels.push_back(makeMatcap(m, 64));
  }
  check(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, d2f.GetAddressOf()), "D2D factory");
  check(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), (IUnknown**)dwf.GetAddressOf()), "DirectWrite");
  createTextFormats();
  createTargets();
}

// Any image Windows can decode, scaled to fit maxSide (or to exactly maxSide square when square), as RGBA8 or 8-bit gray.
static bool loadImage(const std::wstring& path, UINT maxSide, bool square, bool gray, std::vector<uint8_t>& px, UINT& w, UINT& h) {
  ComPtr<IWICImagingFactory> wic;
  ComPtr<IWICBitmapDecoder> dec;
  ComPtr<IWICBitmapFrameDecode> frame;
  if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) ||
      FAILED(wic->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec)) ||
      FAILED(dec->GetFrame(0, &frame)) || FAILED(frame->GetSize(&w, &h)) || !w || !h)
    return false;
  ComPtr<IWICBitmapSource> src = frame;
  UINT tw = w, th = h;
  if (square) tw = th = maxSide;
  else if (std::max(w, h) > maxSide) { double k = (double)maxSide / std::max(w, h); tw = std::max(1u, (UINT)(w * k)); th = std::max(1u, (UINT)(h * k)); }
  if (tw != w || th != h) {
    ComPtr<IWICBitmapScaler> sc2;
    if (FAILED(wic->CreateBitmapScaler(&sc2)) || FAILED(sc2->Initialize(src.Get(), tw, th, WICBitmapInterpolationModeFant))) return false;
    src = sc2;
  }
  ComPtr<IWICFormatConverter> conv;
  if (FAILED(wic->CreateFormatConverter(&conv)) ||
      FAILED(conv->Initialize(src.Get(), gray ? GUID_WICPixelFormat8bppGray : GUID_WICPixelFormat32bppRGBA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom)))
    return false;
  w = tw; h = th;
  UINT bpp = gray ? 1 : 4;
  px.resize((size_t)w * h * bpp);
  return SUCCEEDED(conv->CopyPixels(nullptr, w * bpp, (UINT)px.size(), px.data()));
}

static bool loadReference(const std::wstring& path) {
  std::vector<uint8_t> px;
  UINT w, h;
  if (!loadImage(path, 4096, false, false, px, w, h)) return false;
  D3D11_TEXTURE2D_DESC td{};
  td.Width = w; td.Height = h; td.MipLevels = 1; td.ArraySize = 1; td.SampleDesc.Count = 1;
  td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.BindFlags = D3D11_BIND_SHADER_RESOURCE; td.Usage = D3D11_USAGE_IMMUTABLE;
  D3D11_SUBRESOURCE_DATA sd{px.data(), w * 4, 0};
  ComPtr<ID3D11Texture2D> tex;
  if (FAILED(dev->CreateTexture2D(&td, &sd, &tex))) return false;
  refSRV.Reset();
  dev->CreateShaderResourceView(tex.Get(), nullptr, &refSRV);
  refW = w; refH = h;
  return refSRV != nullptr;
}

static void drawReference() {
  if (!refSRV) return;
  float ih = 2 * S.refScale, iw = ih * ((float)refW / refH) * ((float)H / W);  // fit the viewport height, keep the aspect
  float cx = S.refX * 2, cy = S.refY * 2;
  float q[8] = {cx - iw / 2, cy - ih / 2, cx + iw / 2, cy + ih / 2, S.refOpacity, 0, 0, 0};
  ctx->UpdateSubresource(cbQuad.Get(), 0, nullptr, q, 0, 0);
  ctx->IASetInputLayout(nullptr);
  ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
  ctx->VSSetShader(vsQuad.Get(), nullptr, 0);
  ctx->PSSetShader(psQuad.Get(), nullptr, 0);
  ctx->VSSetConstantBuffers(1, 1, cbQuad.GetAddressOf());
  ctx->PSSetConstantBuffers(1, 1, cbQuad.GetAddressOf());
  ctx->PSSetShaderResources(1, 1, refSRV.GetAddressOf());
  ctx->PSSetSamplers(0, 1, sampler.GetAddressOf());
  ctx->RSSetState(rsSolid.Get());
  ctx->OMSetBlendState(bsAlpha.Get(), nullptr, 0xffffffff);
  ctx->OMSetDepthStencilState(dssOff.Get(), 0);
  ctx->Draw(4, 0);
  ctx->OMSetDepthStencilState(nullptr, 0);
}

// Mesh buffers: rebuilt when topology changes, otherwise only the ranges update() reports are uploaded.
static void syncMesh() {
  if (gpuTopo != sc.topoVersion) {
    gpuTopo = sc.topoVersion;
    sc.update();
    auto make = [&](ComPtr<ID3D11Buffer>& b, const void* data, UINT bytes, UINT bind) {
      b.Reset();
      if (!bytes) return;
      D3D11_BUFFER_DESC bd{};
      bd.ByteWidth = bytes; bd.Usage = D3D11_USAGE_DEFAULT; bd.BindFlags = bind;
      D3D11_SUBRESOURCE_DATA sd{data, 0, 0};
      check(dev->CreateBuffer(&bd, &sd, &b), "mesh buffer (out of GPU memory?)");
    };
    make(vbPos, sc.pos.data(), sc.nv * 12, D3D11_BIND_VERTEX_BUFFER);
    make(vbNrm, sc.nrm.data(), sc.nv * 12, D3D11_BIND_VERTEX_BUFFER);
    make(vbCol, sc.col.data(), sc.nv * 4, D3D11_BIND_VERTEX_BUFFER);
    make(ib, sc.idx.data(), sc.nt * 12, D3D11_BIND_INDEX_BUFFER);
    return;
  }
  size_t n = sc.update();
  for (size_t i = 0; i < n; i++) {
    UINT s = sc.ranges[2 * i], c = sc.ranges[2 * i + 1];
    D3D11_BOX b{s * 12, 0, 0, (s + c) * 12, 1, 1};
    ctx->UpdateSubresource(vbPos.Get(), 0, &b, &sc.pos[3 * (size_t)s], 0, 0);
    ctx->UpdateSubresource(vbNrm.Get(), 0, &b, &sc.nrm[3 * (size_t)s], 0, 0);
    D3D11_BOX bc{s * 4, 0, 0, (s + c) * 4, 1, 1};
    ctx->UpdateSubresource(vbCol.Get(), 0, &bc, &sc.col[s], 0, 0);
  }
  if (n) needsRender = true;
}

// ================================================================ camera
static V3 fwd() { return camRot.rot({0, 0, -1}); }
static V3 upv() { return camRot.rot({0, 1, 0}); }
static V3 rightv() { return camRot.rot({1, 0, 0}); }
static float worldPerPx(V3 p) { return 2 * (p - camPos).dot(fwd()) * std::tan(FOV / 2) / H; }
static void orbit(float dx, float dy) {
  Quat q = (Quat::axis(upv(), -dx * 0.006f) * Quat::axis(rightv(), -dy * 0.006f)).normed();
  camPos = target + q.rot(camPos - target);
  camRot = (q * camRot).normed();
  needsRender = true;
}
static void pan(float dx, float dy) {
  float s = worldPerPx(target);
  V3 m = rightv() * (-dx * s) + upv() * (dy * s);
  camPos = camPos + m; target = target + m;
  needsRender = true;
}
static void zoom(float f) {
  V3 off = camPos - target;
  float l = std::min(60.f, std::max(0.05f, off.len() * f));
  camPos = target + off.norm() * l;
  needsRender = true;
}
static void frameMesh() {
  float b[4];
  sc.bounds(b);
  target = {b[0], b[1], b[2]};
  camPos = target - fwd() * (b[3] / std::sin(FOV / 2) * 1.15f);
  needsRender = true;
}
enum View { VIEW_FRONT, VIEW_BACK, VIEW_RIGHT, VIEW_LEFT, VIEW_TOP, VIEW_BOTTOM };
static void setView(int v) {
  const float q = 1.5707963f;
  static const V3 Y{0, 1, 0}, X{1, 0, 0};
  camRot = v == VIEW_BACK ? Quat::axis(Y, 2 * q) : v == VIEW_RIGHT ? Quat::axis(Y, q) : v == VIEW_LEFT ? Quat::axis(Y, -q)
         : v == VIEW_TOP ? Quat::axis(X, -q) : v == VIEW_BOTTOM ? Quat::axis(X, q) : Quat();
  frameMesh();
}
static bool project(V3 p, float& x, float& y) {  // world -> window pixels; false behind the camera
  V3 d = p - camPos;
  float z = d.dot(fwd());
  if (z < 1e-4f) return false;
  float f = 1 / std::tan(FOV / 2);
  x = (d.dot(rightv()) / z * f * H / W + 1) * 0.5f * W;
  y = (1 - d.dot(upv()) / z * f) * 0.5f * H;
  return true;
}
static void rayAt(float x, float y, float o[3], float d[3]) {
  float t = std::tan(FOV / 2), ax = (2 * x / W - 1) * t * W / H, ay = (1 - 2 * y / H) * t;
  V3 dir = (fwd() + rightv() * ax + upv() * ay).norm();
  o[0] = camPos.x; o[1] = camPos.y; o[2] = camPos.z;
  d[0] = dir.x; d[1] = dir.y; d[2] = dir.z;
}

// ================================================================ strokes
static const uint32_t MAX_TRIS_DYN = 3000000;  // shortcut: dynamic topology rebuilds the mesh each frame; past this it gets too slow on a tablet
struct Stroke {
  bool on = false;
  uint32_t id = 0;
  int brush = 0;
  float sign = 1, x = 0, y = 0, lx = 0, ly = 0, R = 0;
  std::vector<M3> T, grabT;            // grabT: the symmetry transform of each grab
  std::vector<int> grabs;
  V3 anchor, planeN;
  bool topo = false;                   // dynamic topology: refine() around these dab centers once per frame
  std::vector<float> refC;
  float refR = 0;
} st;
static bool modAlt, modShift, modCtrl;

static float pxRadius(float p) { return S.size * dpi * (S.pSize ? 0.15f + 0.85f * p : 1.f); }

static std::vector<M3> symTransforms() {
  std::vector<M3> out;
  for (int sx : {1, -1}) for (int sy : {1, -1}) for (int sz : {1, -1}) {
    if ((sx < 0 && !S.symX) || (sy < 0 && !S.symY) || (sz < 0 && !S.symZ)) continue;
    int R = std::max(1, (int)S.radial);
    for (int r = 0; r < R; r++) {
      float a = 6.2831853f * r / R, c = std::cos(a), s = std::sin(a);
      out.push_back(M3{{c * sx, 0, s * sz, 0, (float)sy, 0, -s * sx, 0, c * sz}});
    }
  }
  return out;
}

static bool pickAt(float x, float y, V3& p) {
  float o[3], d[3];
  rayAt(x, y, o, d);
  Hit h;
  if (!sc.raycast(o, d, h)) return false;
  p = {h.p[0], h.p[1], h.p[2]};
  return true;
}
static bool planeHit(float x, float y, V3 pp, V3 pn, V3& out) {
  float o[3], d[3];
  rayAt(x, y, o, d);
  V3 O{o[0], o[1], o[2]}, D{d[0], d[1], d[2]};
  float den = D.dot(pn);
  if (std::fabs(den) < 1e-6f) return false;
  out = O + D * ((pp - O).dot(pn) / den);
  return true;
}

static void dabAt(float x, float y, float p) {
  V3 hp;
  if (!pickAt(x, y, hp)) return;
  float r = pxRadius(p) * worldPerPx(hp), s = S.intensity * (S.pInt ? p : 1);
  std::vector<V3> done;
  for (const M3& M : st.T) {
    V3 c = M.apply(hp);
    bool dup = false;
    for (V3& q : done) dup |= (q - c).len() < r * 0.25f;  // dab on a symmetry plane: apply once
    if (dup) continue;
    done.push_back(c);
    float cc[3] = {c.x, c.y, c.z};
    if (S.alpha) {  // the stamp faces the screen; mirrored dabs get the mirrored frame
      V3 ar = M.apply(rightv()), au = M.apply(upv());
      float a1[3] = {ar.x, ar.y, ar.z}, a2[3] = {au.x, au.y, au.z};
      sc.setAlphaFrame(a1, a2);
    }
    sc.dab(st.brush, cc, r, s, st.sign, S.focal, S.color);
    if (st.topo) { st.refC.insert(st.refC.end(), cc, cc + 3); st.refR = std::max(st.refR, r); }
  }
}

static void beginStroke(uint32_t id, float x, float y, float p, V3 hit, bool barrel, bool eraser) {
  st = Stroke();
  st.brush = S.brush;
  if (S.mask || modCtrl) st.brush = B_MASK;
  else if (S.smooth || modShift || eraser) st.brush = B_SMOOTH;
  bool shapes = st.brush != B_MASK && st.brush != B_PAINT;
  int al = sc.activeLayer();
  if (shapes && al >= 0 && sc.layer(al).effective() < 0.01f) { say(L"This layer is hidden or at 0%: show it or pick another", 3000); return; }
  st.on = true; st.id = id; st.x = st.lx = x; st.y = st.ly = y;
  st.sign = (S.sub != (modAlt || barrel)) ? -1.f : 1.f;
  st.T = symTransforms();
  st.topo = S.dyntopo && shapes && st.brush != B_MOVE && st.brush != TOOL_VERTEX;
  if (st.topo && sc.levelCount() > 1) say(L"Dynamic topology works on one level: subdivision levels removed (undo brings them back)", 4000);
  sc.strokeBegin(st.topo);
  st.R = pxRadius(p) * worldPerPx(hit);
  if (st.brush == B_MOVE || st.brush == B_SNAKE) {
    st.anchor = hit; st.planeN = fwd();
    if (st.brush == B_MOVE)
      for (const M3& M : st.T) {
        V3 c = M.apply(hit);
        float cc[3] = {c.x, c.y, c.z};
        st.grabs.push_back(sc.grabBegin(cc, st.R, S.focal));
        st.grabT.push_back(M);
      }
  } else if (st.brush == TOOL_VERTEX) {  // the vertex nearest the pen, and its mirror images
    float hc[3] = {hit.x, hit.y, hit.z};
    int v0 = sc.pickVertex(hc, st.R);
    if (v0 >= 0) {
      V3 vp{sc.pos[3 * v0], sc.pos[3 * v0 + 1], sc.pos[3 * v0 + 2]};
      st.anchor = vp; st.planeN = fwd();
      std::vector<int> used;
      for (const M3& M : st.T) {
        V3 c = M.apply(vp);
        float cc[3] = {c.x, c.y, c.z};
        int v = sc.pickVertex(cc, st.R);
        if (v < 0 || std::find(used.begin(), used.end(), v) != used.end()) continue;
        used.push_back(v);
        int g = sc.grabVertex(v);
        if (g >= 0) { st.grabs.push_back(g); st.grabT.push_back(M); }
      }
    }
  } else {
    dabAt(x, y, p);
  }
  needsRender = true;
}

static void strokeToImpl(float x, float y, float p);
static void strokeTo(float x, float y, float p) { double t = nowMs(); strokeToImpl(x, y, p); sculptMs += nowMs() - t; }
static void strokeToImpl(float x, float y, float p) {
  if (st.brush == B_MOVE || st.brush == B_SNAKE || st.brush == TOOL_VERTEX) {
    if (st.brush == TOOL_VERTEX && st.grabs.empty()) return;
    V3 q;
    if (!planeHit(x, y, st.anchor, st.planeN, q)) return;
    V3 delta = q - st.anchor;
    if (st.brush != B_SNAKE) {
      for (size_t i = 0; i < st.grabs.size(); i++) { V3 d = st.grabT[i].apply(delta); float dd[3] = {d.x, d.y, d.z}; sc.grabMove(st.grabs[i], dd); }
    } else {
      if (delta.len() < st.R * S.spacing) return;
      for (const M3& M : st.T) {
        V3 c = M.apply(st.anchor), d = M.apply(delta);
        float cc[3] = {c.x, c.y, c.z}, dd[3] = {d.x, d.y, d.z};
        sc.snake(cc, st.R, S.focal, dd);
        if (st.topo) { st.refC.insert(st.refC.end(), cc, cc + 3); st.refR = std::max(st.refR, st.R); }
      }
      st.anchor = q;
    }
    needsRender = true;
    return;
  }
  float tx = x, ty = y;
  if (S.lazy > 0) {
    float dx = x - st.lx, dy = y - st.ly, d = std::hypot(dx, dy), L = S.lazy * dpi;
    if (d <= L) return;
    st.lx += dx * (d - L) / d; st.ly += dy * (d - L) / d;
    tx = st.lx; ty = st.ly;
  }
  float dx = tx - st.x, dy = ty - st.y, dist = std::hypot(dx, dy);
  float step = std::max(1.5f, pxRadius(p) * S.spacing);
  for (float t = step; t <= dist; t += step) {
    st.x += dx / dist * step; st.y += dy / dist * step;
    dabAt(st.x, st.y, p);
  }
  needsRender = true;
}

// Dynamic topology, once per frame: split long edges around the dabs since the last call.
static void refineStroke() {
  if (!st.on || !st.topo || st.refC.empty()) return;
  double t = nowMs();
  sc.refine(st.refC.data(), st.refC.size() / 3, st.refR, st.refR * S.edge / 100.f, MAX_TRIS_DYN);
  st.refC.clear(); st.refR = 0;
  sculptMs += nowMs() - t;
}

static void endStroke() {
  if (!st.on) return;
  refineStroke();
  sc.strokeEnd();
  st.on = false;
  needsRender = true;
}

// ================================================================ gizmo (move / rotate / scale the unmasked part)
static const V3 AXES[3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}};
static const uint32_t AXIS_COL[3] = {0xe5534b, 0x6cc04a, 0x4a90e2}, C_HOT = 0xffd24a;
static struct {
  int hot = -1, drag = -1;             // handle under the cursor / being dragged: 0-2 axes, 3 center
  uint32_t id = 0;
  V3 pivot, startPivot, startHit;
  float startS = 0, startX = 0, startY = 0, lenW = 1;
  uint64_t key = ~0ull;
} gz;

static V3 gizmoPivot() {
  uint64_t key = sc.changeCount() * 1000003ull + sc.topoVersion;
  if (gz.drag < 0 && key != gz.key) { float p[3]; sc.pivot(p); gz.pivot = {p[0], p[1], p[2]}; gz.key = key; }
  return gz.pivot;
}
static float gizmoLen() { return 110 * dpi * worldPerPx(gizmoPivot()); }
static V3 ringPoint(V3 P, int k, float L, int i) {
  float a = 6.2831853f * i / 64;
  return P + AXES[(k + 1) % 3] * (L * std::cos(a)) + AXES[(k + 2) % 3] * (L * std::sin(a));
}
static float segDist(float px, float py, float ax, float ay, float bx, float by, float* t = nullptr) {
  float dx = bx - ax, dy = by - ay, l2 = dx * dx + dy * dy;
  float u = l2 > 0 ? std::min(1.f, std::max(0.f, ((px - ax) * dx + (py - ay) * dy) / l2)) : 0;
  if (t) *t = u;
  return std::hypot(px - ax - u * dx, py - ay - u * dy);
}
static int gizmoHit(float mx, float my) {
  if (!sc.nt) return -1;
  V3 P = gizmoPivot();
  float L = gizmoLen(), px, py;
  if (!project(P, px, py)) return -1;
  if (S.gizmoMode != GZ_ROTATE && std::hypot(mx - px, my - py) < 12 * dpi) return 3;
  int best = -1;
  float bd = 11 * dpi;
  for (int k = 0; k < 3; k++) {
    if (S.gizmoMode == GZ_ROTATE) {
      float ax = 0, ay = 0;
      bool have = false;
      for (int i = 0; i <= 64; i++) {
        float bx, by;
        if (!project(ringPoint(P, k, L, i), bx, by)) { have = false; continue; }
        if (have) { float d = segDist(mx, my, ax, ay, bx, by); if (d < bd) { bd = d; best = k; } }
        ax = bx; ay = by; have = true;
      }
    } else {
      float ex, ey, t;
      if (!project(P + AXES[k] * L, ex, ey)) continue;
      float d = segDist(mx, my, px, py, ex, ey, &t);
      if (t > 0.2f && d < bd) { bd = d; best = k; }
    }
  }
  return best;
}
static float axisParam(int k, float x, float y) {  // where the mouse ray passes closest to axis k, measured from the pivot
  float o[3], d[3];
  rayAt(x, y, o, d);
  V3 O{o[0], o[1], o[2]}, D{d[0], d[1], d[2]}, A = AXES[k], w0 = gz.startPivot - O;
  float b = A.dot(D), den = 1 - b * b;
  if (std::fabs(den) < 1e-5f) return gz.startS;  // axis points at the camera
  return (b * D.dot(w0) - A.dot(w0)) / den;
}
static bool gizmoBegin(uint32_t id, float x, float y) {
  int h = gizmoHit(x, y);
  if (h < 0) return false;
  gz.drag = h; gz.id = id; gz.startX = x; gz.startY = y;
  gz.startPivot = gizmoPivot(); gz.lenW = gizmoLen();
  if (h < 3) gz.startS = axisParam(h, x, y);
  else planeHit(x, y, gz.startPivot, fwd(), gz.startHit);
  sc.transformBegin();
  return true;
}
static void gizmoMove(float x, float y) {
  if (gz.drag < 0) return;
  const V3 P = gz.startPivot;
  const int k = gz.drag;
  float Lm[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};  // linear part about the pivot
  V3 t{0, 0, 0};
  if (S.gizmoMode == GZ_MOVE) {
    if (k < 3) t = AXES[k] * (axisParam(k, x, y) - gz.startS);
    else { V3 hp; if (!planeHit(x, y, P, fwd(), hp)) return; t = hp - gz.startHit; }
    gz.pivot = P + t;
  } else if (S.gizmoMode == GZ_ROTATE) {
    float px, py;
    if (!project(P, px, py)) return;
    float ang = std::atan2(py - y, x - px) - std::atan2(py - gz.startY, gz.startX - px);  // counterclockwise on screen
    if (AXES[k].dot(camPos - P) < 0) ang = -ang;
    if (modShift) ang = std::round(ang / 0.2617994f) * 0.2617994f;  // 15 degree steps
    Quat q = Quat::axis(AXES[k], ang);
    V3 c0 = q.rot({1, 0, 0}), c1 = q.rot({0, 1, 0}), c2 = q.rot({0, 0, 1});
    float R[9] = {c0.x, c1.x, c2.x, c0.y, c1.y, c2.y, c0.z, c1.z, c2.z};
    memcpy(Lm, R, sizeof R);
  } else {
    float f = 1;
    if (k < 3) { float s1 = axisParam(k, x, y); if (std::fabs(gz.startS) > 1e-6f) f = s1 / gz.startS; }
    else {
      float px, py;
      if (!project(P, px, py)) return;
      float d0 = std::hypot(gz.startX - px, gz.startY - py);
      if (d0 > 1) f = std::hypot(x - px, y - py) / d0;
    }
    f = std::min(50.f, std::max(0.02f, f));
    if (k < 3) { const float* a = &AXES[k].x; for (int r = 0; r < 3; r++) for (int c = 0; c < 3; c++) Lm[3 * r + c] += (f - 1) * a[r] * a[c]; }
    else for (int r = 0; r < 3; r++) Lm[4 * r] = f;
  }
  // p' = Lm (p - P) + P + t
  float m[12];
  const float* pv = &P.x;
  for (int r = 0; r < 3; r++) {
    float lp = Lm[3 * r] * pv[0] + Lm[3 * r + 1] * pv[1] + Lm[3 * r + 2] * pv[2];
    m[4 * r] = Lm[3 * r]; m[4 * r + 1] = Lm[3 * r + 1]; m[4 * r + 2] = Lm[3 * r + 2];
    m[4 * r + 3] = pv[r] - lp + (&t.x)[r];
  }
  sc.transformApply(m);
  needsRender = true;
}
static void gizmoEnd() {
  if (gz.drag < 0) return;
  sc.transformEnd();
  gz.drag = -1; gz.key = ~0ull;
  needsRender = true;
}

// ================================================================ immediate-mode UI (layout runs per event and per frame)
struct Rc { float x, y, w, h; bool in(float px, float py) const { return px >= x && py >= y && px < x + w && py < y + h; } };
enum Ev { EV_NONE, EV_DOWN, EV_MOVE, EV_UP };
struct UI {
  bool drawing = false;
  Ev ev = EV_NONE;
  float ex = 0, ey = 0;
  int idc = 0, active = 0;
  bool claimed = false;
  std::vector<Rc> panels;
  Rc clip{-1e9f, -1e9f, 2e9f, 2e9f};
  float scroll = 0, scrollMax = 0;
  ULONGLONG downAt = 0;
  bool modPrev = false;
} ui;
static const int SCROLL_ID = 1 << 30;
static float mouseX = -1, mouseY = -1, hoverP = 1;
static bool cursorVisible = false;

static D2D1_COLOR_F col(uint32_t rgb, float a = 1) { return D2D1::ColorF(rgb, a); }
static const uint32_t C_PANEL = 0x1e1f23, C_BTN = 0x2c2e33, C_HI = 0x3a3d44, C_ACC = 0xe8913a, C_TXT = 0xd9dade, C_DIM = 0x8d9097;

static void fillR(Rc r, uint32_t c, float a = 1, float rad = 6) {
  brush->SetColor(col(c, a));
  d2->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(r.x, r.y, r.x + r.w, r.y + r.h), rad * dpi, rad * dpi), brush.Get());
}
static void text(Rc r, const std::wstring& s, uint32_t c = C_TXT, IDWriteTextFormat* f = nullptr, DWRITE_TEXT_ALIGNMENT al = DWRITE_TEXT_ALIGNMENT_CENTER) {
  f = f ? f : tfUI.Get();
  f->SetTextAlignment(al);
  brush->SetColor(col(c));
  d2->DrawText(s.c_str(), (UINT32)s.size(), f, D2D1::RectF(r.x, r.y, r.x + r.w, r.y + r.h), brush.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
}
static bool hit(Rc r) { return r.in(ui.ex, ui.ey) && ui.clip.in(ui.ex, ui.ey); }

static void panel(Rc r) {
  ui.panels.push_back(r);
  if (ui.drawing) { brush->SetColor(col(C_PANEL, 0.94f)); d2->FillRectangle(D2D1::RectF(r.x, r.y, r.x + r.w, r.y + r.h), brush.Get()); }
}

static bool button(Rc r, const std::wstring& label, bool on = false, bool enabled = true) {
  int id = ++ui.idc;
  if (!ui.drawing) {
    if (ui.ev == EV_DOWN && enabled && hit(r)) { ui.active = id; ui.claimed = true; }
    else if (ui.ev == EV_UP && ui.active == id) { ui.active = 0; ui.claimed = true; return hit(r); }
    return false;
  }
  fillR(r, on ? C_ACC : (ui.active == id ? C_HI : C_BTN), enabled ? 1 : 0.4f);
  text(r, label, on ? 0x1b1c1f : (enabled ? C_TXT : C_DIM));
  return false;
}

static bool slider(Rc r, const std::wstring& label, float& v, float lo, float hi, const wchar_t* fmt, float labelW) {
  int id = ++ui.idc;
  Rc tr{r.x + labelW, r.y, r.w - labelW - 54 * dpi, r.h};
  if (!ui.drawing) {
    bool changed = false;
    if (ui.ev == EV_DOWN && hit(r)) { ui.active = id; ui.claimed = true; }
    if (ui.active == id && (ui.ev == EV_DOWN || ui.ev == EV_MOVE)) {
      float t = std::min(1.f, std::max(0.f, (ui.ex - tr.x) / tr.w));
      float nvv = lo + (hi - lo) * t;
      if (wcsstr(fmt, L"%.0f")) nvv = std::round(nvv);
      changed = nvv != v; v = nvv; ui.claimed = true;
    }
    if (ui.ev == EV_UP && ui.active == id) { ui.active = 0; ui.claimed = true; }
    return changed;
  }
  text({r.x, r.y, labelW, r.h}, label, C_DIM, tfSmall.Get(), DWRITE_TEXT_ALIGNMENT_LEADING);
  float t = (v - lo) / (hi - lo), cy = r.y + r.h / 2;
  fillR({tr.x, cy - 3 * dpi, tr.w, 6 * dpi}, C_HI, 1, 3);
  fillR({tr.x, cy - 3 * dpi, tr.w * t, 6 * dpi}, C_ACC, 1, 3);
  brush->SetColor(col(ui.active == id ? 0xffffff : C_ACC));
  d2->FillEllipse(D2D1::Ellipse(D2D1::Point2F(tr.x + tr.w * t, cy), 9 * dpi, 9 * dpi), brush.Get());
  wchar_t buf[32];
  swprintf(buf, 32, fmt, v);
  text({tr.x + tr.w + 14 * dpi, r.y, 40 * dpi, r.h}, buf, C_TXT, tfSmall.Get(), DWRITE_TEXT_ALIGNMENT_LEADING);
  return false;
}

// Modifier: quick tap latches, press-and-hold is momentary.
static void modButton(Rc r, const wchar_t* label, bool& flag) {
  int id = ++ui.idc;
  if (!ui.drawing) {
    if (ui.ev == EV_DOWN && hit(r)) { ui.active = id; ui.claimed = true; ui.modPrev = flag; flag = true; ui.downAt = GetTickCount64(); }
    else if (ui.ev == EV_UP && ui.active == id) { ui.active = 0; ui.claimed = true; flag = GetTickCount64() - ui.downAt < 250 ? !ui.modPrev : false; }
    return;
  }
  auto e = D2D1::Ellipse(D2D1::Point2F(r.x + r.w / 2, r.y + r.h / 2), r.w / 2, r.h / 2);
  brush->SetColor(col(flag ? C_ACC : C_BTN, 0.94f));
  d2->FillEllipse(e, brush.Get());
  brush->SetColor(col(flag ? C_ACC : 0x5a5d66));
  d2->DrawEllipse(e, brush.Get(), 1.5f * dpi);
  text(r, label, flag ? 0x1b1c1f : C_TXT);
}

static void section(float x, float& y, float w, const wchar_t* title) {
  if (ui.drawing) {
    brush->SetColor(col(0x3a3c42));
    d2->DrawLine(D2D1::Point2F(x, y), D2D1::Point2F(x + w, y), brush.Get(), 1);
    text({x, y + 4 * dpi, w, 22 * dpi}, title, C_DIM, tfTitle.Get(), DWRITE_TEXT_ALIGNMENT_LEADING);
  }
  y += 28 * dpi;
}

// ---- actions
static const uint32_t MAX_TRIS = 8000000;  // shortcut: hard cap for tablet memory; raise on big desktops
static void runBusy(const wchar_t* label, std::function<void()> fn) { say(std::wstring(label) + L"\x2026", 60000); pendingOp = [fn] { toast.clear(); fn(); }; }
static void doUndo() { if (!st.on && gz.drag < 0 && sc.undo()) needsRender = true; }
static void doRedo() { if (!st.on && gz.drag < 0 && sc.redo()) needsRender = true; }
// Topology changes merge layers into the mesh (undo brings them back): say so when it happens.
static void topoOp(const wchar_t* label, std::function<bool()> fn) {
  runBusy(label, [fn] {
    bool had = sc.layerCount() > 0;
    if (fn() && had && !sc.layerCount()) say(L"Layers were merged into the mesh (undo to get them back)", 3500);
  });
}

static const wchar_t F_OPEN[] = L"Argile project or OBJ\0*.argile;*.obj\0Argile project\0*.argile\0OBJ mesh\0*.obj\0All files\0*.*\0";
static const wchar_t F_PROJECT[] = L"Argile project\0*.argile\0";
static const wchar_t F_OBJ[] = L"OBJ mesh\0*.obj\0";
static const wchar_t F_STL[] = L"STL mesh (3D printing)\0*.stl\0";
static const wchar_t F_IMAGE[] = L"Images\0*.png;*.jpg;*.jpeg;*.bmp;*.tif;*.tiff;*.gif;*.webp\0All files\0*.*\0";

static std::wstring fileDialog(bool save, const wchar_t* filter, const wchar_t* ext, const std::wstring& name = L"") {
  wchar_t path[MAX_PATH] = L"";
  if (save) wcsncpy_s(path, name.c_str(), _TRUNCATE);
  OPENFILENAMEW of{sizeof of};
  of.hwndOwner = hwnd; of.lpstrFilter = filter; of.lpstrFile = path; of.nMaxFile = MAX_PATH; of.lpstrDefExt = ext;
  of.Flags = OFN_NOCHANGEDIR | (save ? OFN_OVERWRITEPROMPT : OFN_FILEMUSTEXIST);
  BOOL ok = save ? GetSaveFileNameW(&of) : GetOpenFileNameW(&of);
  return ok ? path : L"";
}
static std::wstring docStem() { size_t d = docName.find_last_of(L'.'); return d == std::wstring::npos ? docName : docName.substr(0, d); }

static void setDocument(const std::wstring& path, const std::wstring& name) {
  docPath = path; docName = name;
  savedChanges = autosavedChanges = sc.changeCount();
}
static bool saveTo(const std::wstring& p) {
  if (!writeFileSafe(p, sc.saveProject())) {
    MessageBoxW(hwnd, (L"Could not save " + p + L".\nCheck that the folder exists and you can write to it.").c_str(), L"Argile", MB_ICONERROR);
    return false;
  }
  setDocument(p, baseName(p));
  waitAutosave();
  if (!selfTest) DeleteFileW(autosavePath().c_str());
  say(L"Saved " + docName);
  return true;
}
static bool saveAs() { std::wstring p = fileDialog(true, F_PROJECT, L"argile", docStem() + L".argile"); return !p.empty() && saveTo(p); }
static bool saveDoc() { return docPath.empty() ? saveAs() : saveTo(docPath); }
// Before unsaved work would be lost: Save / Don't save / Cancel. False when the user cancels (or the save fails).
static bool confirmDiscard() {
  if (!docDirty()) return true;
  int r = MessageBoxW(hwnd, (L"Save changes to " + docName + L"?").c_str(), L"Argile", MB_YESNOCANCEL | MB_ICONWARNING);
  return r == IDNO || (r == IDYES && saveDoc());
}
static bool openPath(const std::wstring& p) {
  std::string data;
  if (!readFile(p, data)) { say(L"Cannot open " + baseName(p), 4000); return false; }
  bool project = lowerExt(p) == L".argile" || (data.size() >= 8 && !memcmp(data.data(), "ARGILE01", 8));
  bool ok = project ? sc.loadProject(data.data(), data.size()) : sc.loadOBJ(data.data(), data.size());
  if (!ok) { say(project ? L"That file is not a valid Argile project" : L"No mesh found in that file", 4000); return false; }
  frameMesh();
  setDocument(project ? p : L"", baseName(p));  // an imported OBJ saves as a new project
  return true;
}
static void openDialog() {
  if (!confirmDiscard()) return;
  std::wstring p = fileDialog(false, F_OPEN, L"argile");
  if (!p.empty()) runBusy(L"Opening", [p] { openPath(p); });
}
static void newPrimitive(int i) {
  if (!confirmDiscard()) return;
  static const wchar_t* prims[] = {L"Sphere", L"Cube", L"Cylinder", L"Torus", L"Plane"};
  runBusy(prims[i], [i] { sc.primitive(i); frameMesh(); setDocument(L"", L"Untitled"); });
}
static void exportMesh(bool stl) {
  std::wstring p = fileDialog(true, stl ? F_STL : F_OBJ, stl ? L"stl" : L"obj", docStem() + (stl ? L".stl" : L".obj"));
  if (p.empty()) return;
  say(writeFileSafe(p, stl ? sc.saveSTL() : sc.saveOBJ()) ? L"Exported " + baseName(p) : L"Export failed", 3000);
}
static void about() {
  std::wstring m = std::wstring(L"Argile ") + VERSION_W +
                   L"\nDigital sculpting for pen and touch.\n\nCopyright (c) 2026 SunlayGGX.\nFree and open source under the MIT License.\n\n"
                   L"Open the Argile web page (downloads, source code)?";
  if (MessageBoxW(hwnd, m.c_str(), L"About Argile", MB_YESNO | MB_ICONINFORMATION) == IDYES)
    ShellExecuteW(nullptr, L"open", L"https://sunlayggx.github.io/argile/", nullptr, nullptr, SW_SHOWNORMAL);
}
// ---- update check: the latest GitHub release, fetched on a worker; the window gets the tag in WM_UPDATE_RESULT.
// Nothing is downloaded or installed: a newer version only shows a banner with a link to the download page.
static const UINT WM_UPDATE_RESULT = WM_APP + 1;
static const wchar_t* DOWNLOAD_PAGE = L"https://sunlayggx.github.io/argile/";
static std::wstring updateVersion;  // a newer version, shown until dismissed
static bool updateDismissed = false, updateChecking = false;
static bool parseVersion(const std::wstring& s, int out[3]) {  // "v1.2.3" or "1.2.3"
  wchar_t extra;
  return swscanf_s(s.c_str() + (s.size() && (s[0] == L'v' || s[0] == L'V')), L"%d.%d.%d%c", &out[0], &out[1], &out[2], &extra, 1) == 3;
}
static void checkForUpdates(bool manual) {
  if (updateChecking) return;
  updateChecking = true;
  std::thread([manual] {
    std::string body;
    DWORD status = 0;
    HINTERNET ses = WinHttpOpen((std::wstring(L"Argile/") + VERSION_W).c_str(), WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME,
                                WINHTTP_NO_PROXY_BYPASS, 0);
    HINTERNET con = ses ? WinHttpConnect(ses, L"api.github.com", INTERNET_DEFAULT_HTTPS_PORT, 0) : nullptr;
    HINTERNET req = con ? WinHttpOpenRequest(con, L"GET", L"/repos/SunlayGGX/argile/releases/latest", nullptr, WINHTTP_NO_REFERER,
                                             WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE) : nullptr;
    if (req) {
      WinHttpSetTimeouts(req, 5000, 5000, 5000, 5000);
      DWORD sz = sizeof status, avail = 0;
      if (WinHttpSendRequest(req, L"Accept: application/vnd.github+json", (DWORD)-1L, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
          WinHttpReceiveResponse(req, nullptr) &&
          WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &status, &sz, WINHTTP_NO_HEADER_INDEX))
        while (status == 200 && body.size() < (1 << 20) && WinHttpQueryDataAvailable(req, &avail) && avail) {
          std::string chunk(avail, '\0');
          DWORD got = 0;
          if (!WinHttpReadData(req, &chunk[0], avail, &got) || !got) break;
          body.append(chunk.data(), got);
        }
    }
    for (HINTERNET x : {req, con, ses}) if (x) WinHttpCloseHandle(x);
    std::wstring tag;  // "tag_name": "v0.0.3"
    size_t k = status == 200 ? body.find("\"tag_name\"") : std::string::npos;
    size_t a = k == std::string::npos ? k : body.find('"', body.find(':', k) + 1);
    size_t b = a == std::string::npos ? a : body.find('"', a + 1);
    if (b != std::string::npos && b - a < 32) for (size_t i = a + 1; i < b; i++) tag += (wchar_t)(unsigned char)body[i];
    auto* result = new std::wstring(tag);
    if (!PostMessageW(hwnd, WM_UPDATE_RESULT, manual ? 1 : 0, (LPARAM)result)) delete result;
  }).detach();
}
static void onUpdateResult(bool manual, const std::wstring& tag) {
  updateChecking = false;
  int latest[3], mine[3] = {ARGILE_VERSION_MAJOR, ARGILE_VERSION_MINOR, ARGILE_VERSION_PATCH};
  if (!parseVersion(tag, latest)) { if (manual) say(L"Could not check for updates (offline?)", 3000); return; }
  if (std::lexicographical_compare(mine, mine + 3, latest, latest + 3)) {
    updateVersion = std::to_wstring(latest[0]) + L"." + std::to_wstring(latest[1]) + L"." + std::to_wstring(latest[2]);
    updateDismissed = false;
  } else if (manual) say(std::wstring(L"Argile ") + VERSION_W + L" is up to date", 3000);
  needsRender = true;
}

static void pickColor() {
  static COLORREF custom[16];
  CHOOSECOLORW cc{sizeof cc};
  cc.hwndOwner = hwnd; cc.lpCustColors = custom; cc.Flags = CC_FULLOPEN | CC_RGBINIT;
  cc.rgbResult = RGB(S.color[0] * 255, S.color[1] * 255, S.color[2] * 255);
  if (ChooseColorW(&cc)) { S.color[0] = GetRValue(cc.rgbResult) / 255.f; S.color[1] = GetGValue(cc.rgbResult) / 255.f; S.color[2] = GetBValue(cc.rgbResult) / 255.f; }
}
static void divide() {
  if (sc.level() != sc.levelCount() - 1) return say(L"Go to the highest level first");
  if ((uint64_t)sc.nt * 4 > MAX_TRIS) return say(L"Mesh too dense to divide again");
  topoOp(L"Dividing", [] { return sc.divide(MAX_TRIS); });
}
static void loadAlphaImage() {
  std::wstring p = fileDialog(false, F_IMAGE, nullptr);
  if (p.empty()) return;
  std::vector<uint8_t> px;
  UINT w, h;
  if (!loadImage(p, 256, true, true, px, w, h)) return say(L"Cannot read that image", 3000);
  auto& a = alphaImgs[ALPHA_CUSTOM];
  a.resize(px.size());
  for (size_t i = 0; i < px.size(); i++) a[i] = px[i] / 255.f;
  S.alpha = ALPHA_CUSTOM;
  applyAlpha();
  createTargets();  // rebuilds the swatch bitmaps
}
static void loadReferenceDialog() {
  std::wstring p = fileDialog(false, F_IMAGE, nullptr);
  if (!p.empty() && !loadReference(p)) say(L"Cannot read that image", 3000);
}

static void layoutUI() {
  ui.idc = 0;
  ui.panels.clear();
  ui.clip = {-1e9f, -1e9f, 2e9f, 2e9f};
  const float s = dpi, TOP = 56 * s, RIGHT = 300 * s, pad = 8 * s, bh = 40 * s;

  // top bar
  panel({0, 0, (float)W, TOP});
  float x = pad, y = 8 * s;
  if (button({x, y, 64 * s, bh}, L"Undo", false, sc.canUndo())) doUndo();
  x += 70 * s;
  if (button({x, y, 64 * s, bh}, L"Redo", false, sc.canRedo())) doRedo();
  x += 78 * s;
  slider({x, y, 250 * s, bh}, L"Size", S.size, 5, 300, L"%.0f", 40 * s); x += 260 * s;
  slider({x, y, 260 * s, bh}, L"Intensity", S.intensity, 0.01f, 1, L"%.2f", 62 * s); x += 270 * s;
  slider({x, y, 220 * s, bh}, L"Focal", S.focal, -1, 1, L"%.2f", 44 * s); x += 232 * s;
  if (ui.drawing) text({x, y, 34 * s, bh}, L"Sym", C_DIM, tfSmall.Get());
  x += 36 * s;
  if (button({x, y, 40 * s, bh}, L"X", S.symX)) S.symX = !S.symX; x += 44 * s;
  if (button({x, y, 40 * s, bh}, L"Y", S.symY)) S.symY = !S.symY; x += 44 * s;
  if (button({x, y, 40 * s, bh}, L"Z", S.symZ)) S.symZ = !S.symZ; x += 52 * s;
  if (button({x, y, 70 * s, bh}, L"Frame")) frameMesh();
  x += 76 * s;
  if (button({x, y, 76 * s, bh}, L"Gizmo", S.gizmo)) S.gizmo = !S.gizmo;
  if (button({W - 52 * s, y, 44 * s, bh}, L"\x2630", S.panel)) S.panel = !S.panel;
  const float LEFT = 104 * s;
  if (ui.drawing) {
    wchar_t buf[160];
    int al = sc.activeLayer();
    std::wstring lay = al >= 0 ? std::wstring(sc.layer(al).name.begin(), sc.layer(al).name.end()) : L"base mesh";
    swprintf(buf, 160, L"%u verts \x00B7 %u tris \x00B7 sculpting on %s%s \x00B7 sculpt %.2f ms/frame", sc.nv, sc.nt, lay.c_str(),
             S.dyntopo ? L" \x00B7 dynamic topology" : L"", lastSculptMs);
    text({LEFT + 110 * s, H - 36 * s, 760 * s, 28 * s}, buf, C_DIM, tfSmall.Get(), DWRITE_TEXT_ALIGNMENT_LEADING);
  }

  // brush shelf: buttons shrink to stay clear of the modifier circles on short screens
  panel({0, TOP, LEFT, H - TOP});
  y = TOP + pad;
  float step = std::min(50 * s, (H - 3 * 86 * s - 12 * s - y) / SHELF_COUNT), bhS = std::max(24 * s, step - 6 * s);
  for (int b = 0; b < SHELF_COUNT; b++) {
    if (button({pad, y, LEFT - 2 * pad, bhS}, BRUSH_NAMES[b], S.brush == b)) S.brush = b;
    y += std::max(step, bhS + 2 * s);
  }

  // modifier buttons
  float my = H - 3 * 86 * s;
  modButton({LEFT + 14 * s, my, 76 * s, 76 * s}, L"Sub", S.sub);
  modButton({LEFT + 14 * s, my + 86 * s, 76 * s, 76 * s}, L"Smooth", S.smooth);
  modButton({LEFT + 14 * s, my + 172 * s, 76 * s, 76 * s}, L"Mask", S.mask);

  if (!updateVersion.empty() && !updateDismissed) {  // a newer release exists
    Rc b{LEFT + 12 * s, TOP + 10 * s, 480 * s, 52 * s};
    panel(b);
    if (ui.drawing) text({b.x + 14 * s, b.y, 270 * s, b.h}, L"Argile " + updateVersion + L" is available", C_TXT, tfUI.Get(), DWRITE_TEXT_ALIGNMENT_LEADING);
    if (button({b.x + 280 * s, b.y + 7 * s, 116 * s, 38 * s}, L"Download", true)) ShellExecuteW(nullptr, L"open", DOWNLOAD_PAGE, nullptr, nullptr, SW_SHOWNORMAL);
    if (button({b.x + 402 * s, b.y + 7 * s, 70 * s, 38 * s}, L"Later")) updateDismissed = true;
  }

  // tool panel (scrollable)
  if (S.panel) {
    Rc pr{W - RIGHT, TOP, RIGHT, H - TOP};
    panel(pr);
    ui.clip = pr;
    if (ui.drawing) d2->PushAxisAlignedClip(D2D1::RectF(pr.x, pr.y, pr.x + pr.w, pr.y + pr.h), D2D1_ANTIALIAS_MODE_ALIASED);
    float px = pr.x + 12 * s, pw = RIGHT - 24 * s, c3 = (pw - 12 * s) / 3, c2 = (pw - 6 * s) / 2;
    y = TOP + pad - ui.scroll;
    auto grid3 = [&](int i) { return Rc{px + (i % 3) * (c3 + 6 * s), y + (i / 3) * (bh + 6 * s), c3, bh}; };
    auto grid2 = [&](int i) { return Rc{px + (i % 2) * (c2 + 6 * s), y + (i / 2) * (bh + 6 * s), c2, bh}; };
    auto rows = [&](int n) { y += n * (bh + 6 * s); };

    section(px, y, pw, L"FILE");
    if (button(grid2(0), L"Open\x2026")) openDialog();
    if (button(grid2(1), L"Save")) saveDoc();
    if (button(grid2(2), L"Save As\x2026")) saveAs();
    if (button(grid2(3), L"About")) about();
    if (button(grid2(4), L"Export OBJ")) exportMesh(false);
    if (button(grid2(5), L"Export STL")) exportMesh(true);
    rows(3);
    section(px, y, pw, L"NEW");
    const wchar_t* prims[] = {L"Sphere", L"Cube", L"Cylinder", L"Torus", L"Plane"};
    for (int i = 0; i < P_COUNT; i++) if (button(grid3(i), prims[i])) newPrimitive(i);
    rows(2);
    wchar_t lv[64];
    swprintf(lv, 64, L"SUBDIVISION  %d / %d", sc.level() + 1, sc.levelCount());
    section(px, y, pw, lv);
    if (button(grid2(0), L"Divide")) divide();
    if (button(grid2(1), L"Del Higher", false, sc.level() < sc.levelCount() - 1)) sc.deleteHigher();
    if (button(grid2(2), L"Lower", false, sc.level() > 0)) topoOp(L"Lower level", [] { return sc.levelDown(); });
    if (button(grid2(3), L"Higher", false, sc.level() < sc.levelCount() - 1)) topoOp(L"Higher level", [] { return sc.levelUp(); });
    rows(2);
    section(px, y, pw, L"DYNAMIC TOPOLOGY");
    if (button({px, y, pw * 0.3f, bh}, S.dyntopo ? L"On" : L"Off", S.dyntopo)) S.dyntopo = !S.dyntopo;
    slider({px + pw * 0.34f, y, pw * 0.66f, bh}, L"Edge %", S.edge, 3, 50, L"%.0f", 50 * s);
    rows(1);
    section(px, y, pw, L"VOXEL REMESH");
    slider({px, y, pw * 0.64f, bh}, L"Res", S.res, 32, 256, L"%.0f", 34 * s);
    if (button({px + pw * 0.67f, y, pw * 0.33f, bh}, L"Remesh"))
      topoOp(L"Remeshing", [] { bool ok = sc.remesh((int)S.res); if (!ok) say(L"Remesh failed (resolution too high?)", 4000); return ok; });
    rows(1);

    section(px, y, pw, L"LAYERS");
    if (button({px, y, pw, bh}, L"Base mesh", sc.activeLayer() < 0)) sc.setActiveLayer(-1);
    rows(1);
    for (int i = 0; i < sc.layerCount(); i++) {
      const Layer& l = sc.layer(i);
      if (button({px, y, pw * 0.72f, bh}, std::wstring(l.name.begin(), l.name.end()), sc.activeLayer() == i)) sc.setActiveLayer(i);
      if (button({px + pw * 0.75f, y, pw * 0.25f, bh}, l.visible ? L"Shown" : L"Hidden", false)) sc.setLayerVisible(i, !l.visible);
      rows(1);
      float v = l.strength;
      if (slider({px, y, pw, bh}, L"Strength", v, 0, 1, L"%.2f", 62 * s)) sc.setLayerStrength(i, v);
      rows(1);
    }
    if (button(grid3(0), L"+ Layer", false, sc.layerCount() < (int)Sculptor::MAX_LAYERS)) sc.addLayer();
    if (button(grid3(1), L"Delete", false, sc.activeLayer() >= 0)) sc.deleteLayer(sc.activeLayer());
    if (button(grid3(2), L"Merge", false, sc.layerCount() > 0)) sc.mergeLayers();
    rows(1);

    section(px, y, pw, L"MASK");
    if (button(grid2(0), L"Invert")) sc.maskOp(MASK_INVERT);
    if (button(grid2(1), L"Clear")) sc.maskOp(MASK_CLEAR);
    if (button(grid2(2), L"Blur")) sc.maskOp(MASK_BLUR);
    if (button(grid2(3), L"Sharpen")) sc.maskOp(MASK_SHARPEN);
    rows(2);

    section(px, y, pw, L"ALPHA (BRUSH STAMP)");
    for (int i = 0; i < ALPHA_COUNT; i++) {
      Rc r = grid3(i);
      r.h = 48 * s;
      r.y = y + (i / 3) * (r.h + 6 * s);
      bool loaded = i == 0 || !alphaImgs[i].empty();
      int id = ++ui.idc;
      if (!ui.drawing) {
        if (ui.ev == EV_DOWN && hit(r)) { ui.active = id; ui.claimed = true; }
        else if (ui.ev == EV_UP && ui.active == id) {
          ui.active = 0; ui.claimed = true;
          if (hit(r)) { if (loaded) { S.alpha = i; applyAlpha(); } else loadAlphaImage(); }
        }
      } else {
        fillR(r, C_BTN);
        if (i > 0 && loaded && alphaBmp.size() > (size_t)i && alphaBmp[i]) d2->DrawBitmap(alphaBmp[i].Get(), D2D1::RectF(r.x, r.y, r.x + r.w, r.y + r.h), 0.85f);
        Rc band{r.x, r.y + r.h - 18 * s, r.w, 18 * s};
        if (i > 0 && loaded) { brush->SetColor(col(0x000000, 0.6f)); d2->FillRectangle(D2D1::RectF(band.x, band.y, band.x + band.w, band.y + band.h), brush.Get()); }
        text(i > 0 && loaded ? band : r, loaded ? ALPHA_NAMES[i] : L"Load\x2026", C_TXT, tfSmall.Get());
        if (S.alpha == i) { brush->SetColor(col(C_ACC)); d2->DrawRectangle(D2D1::RectF(r.x, r.y, r.x + r.w, r.y + r.h), brush.Get(), 3 * s); }
      }
    }
    y += 3 * (48 * s + 6 * s);
    if (button({px, y, pw, bh}, L"Load alpha image\x2026")) loadAlphaImage();
    rows(1);

    section(px, y, pw, L"GIZMO (T)");
    if (button(grid3(0), L"Move", S.gizmo && S.gizmoMode == GZ_MOVE)) { S.gizmo = true; S.gizmoMode = GZ_MOVE; }
    if (button(grid3(1), L"Rotate", S.gizmo && S.gizmoMode == GZ_ROTATE)) { S.gizmo = true; S.gizmoMode = GZ_ROTATE; }
    if (button(grid3(2), L"Scale", S.gizmo && S.gizmoMode == GZ_SCALE)) { S.gizmo = true; S.gizmoMode = GZ_SCALE; }
    rows(1);
    if (ui.drawing) text({px, y, pw, 20 * s}, L"Moves the unmasked part \x00B7 Shift snaps rotation", C_DIM, tfSmall.Get(), DWRITE_TEXT_ALIGNMENT_LEADING);
    y += 24 * s;

    section(px, y, pw, L"SYMMETRY");
    slider({px, y, pw, bh}, L"Radial (Y)", S.radial, 1, 16, L"%.0f", 74 * s);
    rows(1);
    section(px, y, pw, L"VIEW");
    const wchar_t* views[] = {L"Front", L"Back", L"Right", L"Left", L"Top", L"Bottom"};
    for (int i = 0; i < 6; i++) if (button(grid3(i), views[i])) setView(i);
    rows(2);

    section(px, y, pw, L"REFERENCE IMAGE");
    if (button(grid3(0), L"Load\x2026")) loadReferenceDialog();
    if (button(grid3(1), L"Clear", false, refSRV != nullptr)) refSRV.Reset();
    if (button(grid3(2), S.refFront ? L"In front" : L"Behind", false)) S.refFront = !S.refFront;
    rows(1);
    slider({px, y, pw, bh}, L"Opacity", S.refOpacity, 0.05f, 1, L"%.2f", 60 * s); rows(1);
    slider({px, y, pw, bh}, L"Scale", S.refScale, 0.1f, 4, L"%.2f", 60 * s); rows(1);
    slider({px, y, pw, bh}, L"Move X", S.refX, -1, 1, L"%.2f", 60 * s); rows(1);
    slider({px, y, pw, bh}, L"Move Y", S.refY, -1, 1, L"%.2f", 60 * s); rows(1);

    section(px, y, pw, L"MATERIAL");
    for (int i = 0; i < (int)matcapSRV.size(); i++) {
      Rc r = grid3(i);
      r.h = 48 * s;
      r.y = y + (i / 3) * (r.h + 6 * s);
      int id = ++ui.idc;
      if (!ui.drawing) {
        if (ui.ev == EV_DOWN && hit(r)) { ui.active = id; ui.claimed = true; }
        else if (ui.ev == EV_UP && ui.active == id) { ui.active = 0; ui.claimed = true; if (hit(r)) S.matcap = i; }
      } else {
        d2->DrawBitmap(matcapBmp[i].Get(), D2D1::RectF(r.x, r.y, r.x + r.w, r.y + r.h));
        text(r, MATCAPS[i].name, 0xffffff, tfSmall.Get());
        if (S.matcap == i) { brush->SetColor(col(C_ACC)); d2->DrawRectangle(D2D1::RectF(r.x, r.y, r.x + r.w, r.y + r.h), brush.Get(), 3 * s); }
      }
    }
    y += 2 * (48 * s + 6 * s);
    {
      Rc r = grid3(0);
      if (button(r, L"Color")) pickColor();
      if (ui.drawing) { brush->SetColor(D2D1::ColorF(S.color[0], S.color[1], S.color[2])); d2->FillRectangle(D2D1::RectF(r.x + 6 * s, r.y + r.h - 8 * s, r.x + r.w - 6 * s, r.y + r.h - 4 * s), brush.Get()); }
      if (button(grid3(1), L"Wire", S.wire)) S.wire = !S.wire;
      if (button(grid3(2), L"Flat", S.flat)) S.flat = !S.flat;
    }
    rows(1);
    section(px, y, pw, L"PEN");
    if (button(grid2(0), L"Pressure\x2192Size", S.pSize)) S.pSize = !S.pSize;
    if (button(grid2(1), L"Pressure\x2192Int.", S.pInt)) S.pInt = !S.pInt;
    rows(1);
    slider({px, y, pw, bh}, L"Lazy", S.lazy, 0, 80, L"%.0f", 60 * s); rows(1);
    slider({px, y, pw, bh}, L"Spacing", S.spacing, 0.03f, 0.5f, L"%.2f", 60 * s); rows(1);
    section(px, y, pw, L"UPDATES");
    if (button(grid2(0), S.checkUpdates ? L"Check at start: On" : L"Check at start: Off", S.checkUpdates)) S.checkUpdates = !S.checkUpdates;
    if (button(grid2(1), updateChecking ? L"Checking\x2026" : L"Check now", false, !updateChecking)) checkForUpdates(true);
    rows(1);
    section(px, y, pw, L"CONTROLS");
    const wchar_t* help[] = {L"Pen on model: sculpt \x00B7 on background: rotate", L"1 finger rotate \x00B7 2 fingers pan + zoom",
                             L"2-finger tap undo \x00B7 3-finger tap redo", L"Barrel button: invert \x00B7 eraser: smooth",
                             L"Alt invert \x00B7 Shift smooth \x00B7 Ctrl mask", L"[ ] size \x00B7 F frame \x00B7 F11 full screen",
                             L"V vertex \x00B7 T gizmo \x00B7 Numpad 1 3 7 views", L"Ctrl+S save \x00B7 Ctrl+O open \x00B7 drop files here"};
    for (auto* h : help) { if (ui.drawing) text({px, y, pw, 20 * s}, h, C_DIM, tfSmall.Get(), DWRITE_TEXT_ALIGNMENT_LEADING); y += 21 * s; }
    y += 20 * s;
    ui.scrollMax = std::max(0.f, y + ui.scroll - H);
    if (ui.drawing) d2->PopAxisAlignedClip();
    // drag on empty panel space scrolls
    if (!ui.drawing) {
      if (ui.ev == EV_DOWN && !ui.claimed && pr.in(ui.ex, ui.ey)) { ui.active = SCROLL_ID; ui.claimed = true; }
      else if (ui.active == SCROLL_ID && ui.ev == EV_UP) { ui.active = 0; ui.claimed = true; }
    }
    ui.clip = {-1e9f, -1e9f, 2e9f, 2e9f};
  }
}

static float lastUIx, lastUIy;
static void uiEvent(Ev e, float x, float y) {
  if (ui.active == SCROLL_ID && e == EV_MOVE) {
    ui.scroll = std::min(ui.scrollMax, std::max(0.f, ui.scroll - (y - lastUIy)));
  }
  lastUIx = x; lastUIy = y;
  ui.drawing = false; ui.ev = e; ui.ex = x; ui.ey = y; ui.claimed = false;
  layoutUI();
  needsRender = true;
}
static bool overUI(float x, float y) {
  for (const Rc& r : ui.panels) if (r.in(x, y)) return true;
  // modifier circles are not panels
  float s = dpi, my = H - 3 * 86 * s, LEFT = 104 * s;
  return x >= LEFT + 14 * s && x < LEFT + 90 * s && y >= my && y < my + 3 * 86 * s;
}

// ================================================================ render
static void drawGizmo() {
  if (!S.gizmo || !sc.nt) return;
  bool dragging = gz.drag >= 0;
  V3 P = dragging ? gz.pivot : gizmoPivot();
  float L = dragging ? gz.lenW : gizmoLen(), px, py;
  if (!project(P, px, py)) return;
  int hot = dragging ? gz.drag : gz.hot;
  for (int k = 0; k < 3; k++) {
    brush->SetColor(col(k == hot ? C_HOT : AXIS_COL[k]));
    if (S.gizmoMode == GZ_ROTATE) {
      float ax = 0, ay = 0;
      bool have = false;
      for (int i = 0; i <= 64; i++) {
        float bx, by;
        if (!project(ringPoint(P, k, L, i), bx, by)) { have = false; continue; }
        if (have) d2->DrawLine(D2D1::Point2F(ax, ay), D2D1::Point2F(bx, by), brush.Get(), 2.5f * dpi);
        ax = bx; ay = by; have = true;
      }
      continue;
    }
    float ex, ey;
    if (!project(P + AXES[k] * L, ex, ey)) continue;
    d2->DrawLine(D2D1::Point2F(px, py), D2D1::Point2F(ex, ey), brush.Get(), 3 * dpi);
    float dx = ex - px, dy = ey - py, l = std::hypot(dx, dy);
    if (l < 1) continue;
    dx /= l; dy /= l;
    if (S.gizmoMode == GZ_MOVE) {  // arrow head
      float hl = 14 * dpi, hw = 6 * dpi;
      D2D1_POINT_2F a = D2D1::Point2F(ex - dx * hl - dy * hw, ey - dy * hl + dx * hw), b = D2D1::Point2F(ex - dx * hl + dy * hw, ey - dy * hl - dx * hw);
      d2->DrawLine(D2D1::Point2F(ex, ey), a, brush.Get(), 3 * dpi);
      d2->DrawLine(D2D1::Point2F(ex, ey), b, brush.Get(), 3 * dpi);
    } else {
      float h = 6 * dpi;
      d2->FillRectangle(D2D1::RectF(ex - h, ey - h, ex + h, ey + h), brush.Get());
    }
  }
  if (S.gizmoMode != GZ_ROTATE) {
    brush->SetColor(col(hot == 3 ? C_HOT : 0xffffff));
    d2->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(px, py), 9 * dpi, 9 * dpi), brush.Get(), 2.5f * dpi);
  }
}

static void render() {
  double t0 = nowMs();
  refineStroke();
  syncMesh();
  updateTitle();
  if (sculptMs > 0) { lastSculptMs = sculptMs + nowMs() - t0; sculptMs = 0; }
  float aspect = (float)W / H, f = 1 / std::tan(FOV / 2), zn = 0.01f, zf = 200.f;
  V3 r = rightv(), u = upv(), b = fwd() * -1;
  float view[16] = {r.x, u.x, b.x, 0, r.y, u.y, b.y, 0, r.z, u.z, b.z, 0, -r.dot(camPos), -u.dot(camPos), -b.dot(camPos), 1};
  float proj[16] = {f / aspect, 0, 0, 0, 0, f, 0, 0, 0, 0, zf / (zn - zf), -1, 0, 0, zn * zf / (zn - zf), 0};
  struct { float vp[16], v[16], flags[4]; } cbd;
  for (int c = 0; c < 4; c++)
    for (int rr = 0; rr < 4; rr++) {
      float sum = 0;
      for (int k = 0; k < 4; k++) sum += proj[k * 4 + rr] * view[c * 4 + k];
      cbd.vp[c * 4 + rr] = sum;
    }
  memcpy(cbd.v, view, sizeof view);
  cbd.flags[0] = S.flat ? 1.f : 0.f; cbd.flags[1] = cbd.flags[2] = cbd.flags[3] = 0;
  ctx->UpdateSubresource(cb.Get(), 0, nullptr, &cbd, 0, 0);

  const float bg[4] = {0.17f, 0.176f, 0.19f, 1};
  ctx->ClearRenderTargetView(rtvMS.Get(), bg);
  ctx->ClearDepthStencilView(dsv.Get(), D3D11_CLEAR_DEPTH, 1, 0);
  ctx->OMSetRenderTargets(1, rtvMS.GetAddressOf(), dsv.Get());
  D3D11_VIEWPORT vp{0, 0, (float)W, (float)H, 0, 1};
  ctx->RSSetViewports(1, &vp);
  if (!S.refFront) drawReference();
  if (sc.nt && vbPos) {
    ID3D11Buffer* vbs[3] = {vbPos.Get(), vbNrm.Get(), vbCol.Get()};
    UINT strides[3] = {12, 12, 4}, offs[3] = {0, 0, 0};
    ctx->IASetVertexBuffers(0, 3, vbs, strides, offs);
    ctx->IASetIndexBuffer(ib.Get(), DXGI_FORMAT_R32_UINT, 0);
    ctx->IASetInputLayout(layout.Get());
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->VSSetShader(vs.Get(), nullptr, 0);
    ctx->VSSetConstantBuffers(0, 1, cb.GetAddressOf());
    ctx->PSSetConstantBuffers(0, 1, cb.GetAddressOf());
    ctx->PSSetShader(ps.Get(), nullptr, 0);
    ctx->PSSetShaderResources(0, 1, matcapSRV[S.matcap].GetAddressOf());
    ctx->PSSetSamplers(0, 1, sampler.GetAddressOf());
    ctx->RSSetState(rsSolid.Get());
    ctx->OMSetBlendState(nullptr, nullptr, 0xffffffff);
    ctx->DrawIndexed(sc.nt * 3, 0, 0);
    if (S.wire) {
      ctx->RSSetState(rsWire.Get());
      ctx->PSSetShader(psWire.Get(), nullptr, 0);
      ctx->OMSetBlendState(bsAlpha.Get(), nullptr, 0xffffffff);
      ctx->DrawIndexed(sc.nt * 3, 0, 0);
    }
  }
  if (S.refFront) drawReference();
  ComPtr<ID3D11Texture2D> back;
  swap->GetBuffer(0, IID_PPV_ARGS(&back));
  if (msaa > 1) ctx->ResolveSubresource(back.Get(), 0, colorMS.Get(), 0, DXGI_FORMAT_B8G8R8A8_UNORM);
  else ctx->CopyResource(back.Get(), colorMS.Get());
  ctx->OMSetRenderTargets(0, nullptr, nullptr);

  d2->BeginDraw();
  if (S.gizmo && gz.drag < 0) gz.hot = cursorVisible && !overUI(mouseX, mouseY) ? gizmoHit(mouseX, mouseY) : -1;
  drawGizmo();
  if (S.brush == TOOL_VERTEX && !S.gizmo && !st.on && cursorVisible && !overUI(mouseX, mouseY)) {  // the vertex a press would grab
    V3 hp;
    if (pickAt(mouseX, mouseY, hp)) {
      float hc[3] = {hp.x, hp.y, hp.z}, vx, vy;
      int v = sc.pickVertex(hc, pxRadius(1) * worldPerPx(hp));
      if (v >= 0 && project({sc.pos[3 * v], sc.pos[3 * v + 1], sc.pos[3 * v + 2]}, vx, vy)) {
        brush->SetColor(col(C_HOT));
        d2->FillEllipse(D2D1::Ellipse(D2D1::Point2F(vx, vy), 5 * dpi, 5 * dpi), brush.Get());
      }
    }
  }
  ui.drawing = true;
  layoutUI();
  if (cursorVisible && !overUI(mouseX, mouseY) && !S.gizmo) {
    float rr = pxRadius(st.on ? hoverP : 1);
    uint32_t cc = (S.mask || modCtrl) ? 0xc8c8c8 : (S.smooth || modShift) ? 0xffffff : (S.sub != modAlt) ? 0x8cbeff : 0xffd2a0;
    brush->SetColor(col(0x000000, 0.35f));
    d2->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(mouseX, mouseY), rr + 1, rr + 1), brush.Get(), 1.f * dpi);
    brush->SetColor(col(cc, 0.95f));
    d2->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(mouseX, mouseY), rr, rr), brush.Get(), 1.5f * dpi);
  }
  if (!toast.empty() && GetTickCount64() < toastUntil) {
    float tw = 360 * dpi, th = 44 * dpi;
    Rc r{(W - tw) / 2, H - th - 24 * dpi, tw, th};
    fillR(r, C_PANEL, 0.95f);
    text(r, toast);
  } else toast.clear();
  if (d2->EndDraw() == D2DERR_RECREATE_TARGET) createTargets();
  swap->Present(1, 0);
}

// ================================================================ input
struct Touch { float x, y; };
static std::map<uint32_t, Touch> touches;
static struct { ULONGLONG t = 0; int max = 0; float moved = 0; bool on = false; } tap;
static bool multi = false;
static uint32_t uiPointer = 0, dragPointer = 0;
static enum { DRAG_NONE, DRAG_ORBIT, DRAG_PAN } dragMode = DRAG_NONE;
static float dragX, dragY;

static void touchInfo(float& cx, float& cy, float& d) {
  cx = cy = d = 0;
  for (auto& [k, t] : touches) { cx += t.x; cy += t.y; }
  cx /= touches.size(); cy /= touches.size();
  for (auto& [k, t] : touches) d += std::hypot(t.x - cx, t.y - cy);
  d /= touches.size();
}

static void onPointer(UINT msg, WPARAM wp) {
  uint32_t id = GET_POINTERID_WPARAM(wp);
  POINTER_INPUT_TYPE type = PT_POINTER;
  GetPointerType(id, &type);
  POINTER_INFO pi{};
  POINTER_PEN_INFO pen{};
  float pressure = 1;
  bool barrel = false, eraser = false;
  if (type == PT_PEN && GetPointerPenInfo(id, &pen)) {
    pi = pen.pointerInfo;
    pressure = std::max(0.02f, pen.pressure / 1024.f);
    barrel = (pen.penFlags & PEN_FLAG_BARREL) != 0;
    eraser = (pen.penFlags & (PEN_FLAG_ERASER | PEN_FLAG_INVERTED)) != 0;
  } else if (!GetPointerInfo(id, &pi)) return;
  POINT pt = pi.ptPixelLocation;
  ScreenToClient(hwnd, &pt);
  float x = (float)pt.x, y = (float)pt.y;
  const bool contact = (pi.pointerFlags & POINTER_FLAG_INCONTACT) != 0;

  if (type != PT_TOUCH) { mouseX = x; mouseY = y; cursorVisible = true; hoverP = contact ? pressure : 1; needsRender = true; }

  // UI gets pointers that start on it
  if (msg == WM_POINTERDOWN && !uiPointer && !st.on && !dragPointer && gz.drag < 0 && overUI(x, y)) {
    uiPointer = id;
    if (type == PT_MOUSE) SetCapture(hwnd);
    uiEvent(EV_DOWN, x, y);
    return;
  }
  if (id == uiPointer) {
    if (msg == WM_POINTERUPDATE) uiEvent(EV_MOVE, x, y);
    if (msg == WM_POINTERUP) { uiEvent(EV_UP, x, y); uiPointer = 0; if (type == PT_MOUSE) ReleaseCapture(); }
    return;
  }

  if (type == PT_TOUCH) {
    if (st.on) return;  // palm while the pen sculpts
    if (msg == WM_POINTERDOWN) {
      touches[id] = {x, y};
      if (touches.size() == 1) tap = {GetTickCount64(), 1, 0, true};
      else tap.max = std::max<int>(tap.max, (int)touches.size());
      if (touches.size() > 1) multi = true;
    } else if (msg == WM_POINTERUPDATE) {
      auto it = touches.find(id);
      if (it == touches.end()) return;
      float ax, ay, ad, bx, by, bd;
      touchInfo(ax, ay, ad);
      tap.moved += std::hypot(x - it->second.x, y - it->second.y);
      it->second = {x, y};
      touchInfo(bx, by, bd);
      if (touches.size() == 1) { if (!multi) orbit(bx - ax, by - ay); }
      else { pan(bx - ax, by - ay); if (ad > 0 && bd > 0) zoom(ad / bd); }
    } else if (msg == WM_POINTERUP) {
      if (!touches.erase(id) || !touches.empty()) return;
      if (tap.on && GetTickCount64() - tap.t < 350 && tap.moved < 25 * dpi) {
        if (tap.max == 2) doUndo();
        else if (tap.max == 3) doRedo();
      }
      tap.on = false; multi = false;
    }
    return;
  }

  // pen / mouse in the viewport
  if (msg == WM_POINTERDOWN) {
    if (st.on || dragPointer || gz.drag >= 0) return;
    if (type == PT_MOUSE) SetCapture(hwnd);
    bool right = (pi.pointerFlags & POINTER_FLAG_SECONDBUTTON) && type == PT_MOUSE, middle = (pi.pointerFlags & POINTER_FLAG_THIRDBUTTON) != 0;
    V3 h;
    if (S.gizmo && !right && !middle && gizmoBegin(id, x, y)) return;  // with the gizmo on, the model is not sculpted
    if (!S.gizmo && !right && !middle && pickAt(x, y, h)) { beginStroke(id, x, y, pressure, h, barrel && type == PT_PEN, eraser); return; }
    dragPointer = id; dragX = x; dragY = y;
    dragMode = (middle || (modAlt && !right)) ? DRAG_PAN : DRAG_ORBIT;
    return;
  }
  if (msg == WM_POINTERUPDATE) {
    if (gz.drag >= 0 && id == gz.id) { gizmoMove(x, y); return; }
    if (st.on && id == st.id) {
      UINT32 count = pi.historyCount;
      if (type == PT_PEN && count > 1) {  // all pen samples since the last message, oldest first
        std::vector<POINTER_PEN_INFO> hist(count);
        if (GetPointerPenInfoHistory(id, &count, hist.data())) {
          for (int i = (int)count - 1; i >= 0; i--) {
            POINT hp = hist[i].pointerInfo.ptPixelLocation;
            ScreenToClient(hwnd, &hp);
            strokeTo((float)hp.x, (float)hp.y, std::max(0.02f, hist[i].pressure / 1024.f));
          }
          return;
        }
      }
      strokeTo(x, y, pressure);
    } else if (id == dragPointer) {
      float dx = x - dragX, dy = y - dragY;
      dragX = x; dragY = y;
      if (dragMode == DRAG_ORBIT) orbit(dx, dy); else pan(dx, dy);
    }
    return;
  }
  if (msg == WM_POINTERUP) {
    if (gz.drag >= 0 && id == gz.id) gizmoEnd();
    if (st.on && id == st.id) endStroke();
    if (id == dragPointer) { dragPointer = 0; dragMode = DRAG_NONE; }
    if (type == PT_MOUSE) ReleaseCapture();
  }
}

static void toggleFullscreen() {
  static WINDOWPLACEMENT wp{sizeof wp};
  DWORD style = GetWindowLong(hwnd, GWL_STYLE);
  if (style & WS_OVERLAPPEDWINDOW) {
    MONITORINFO mi{sizeof mi};
    GetWindowPlacement(hwnd, &wp);
    GetMonitorInfo(MonitorFromWindow(hwnd, MONITOR_DEFAULTTOPRIMARY), &mi);
    SetWindowLong(hwnd, GWL_STYLE, style & ~WS_OVERLAPPEDWINDOW);
    SetWindowPos(hwnd, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right - mi.rcMonitor.left, mi.rcMonitor.bottom - mi.rcMonitor.top,
                 SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
  } else {
    SetWindowLong(hwnd, GWL_STYLE, style | WS_OVERLAPPEDWINDOW);
    SetWindowPlacement(hwnd, &wp);
    SetWindowPos(hwnd, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
  }
}

static bool savePNG(const wchar_t* path);
static void onKey(WPARAM k, bool down) {
  modAlt = GetKeyState(VK_MENU) < 0; modShift = GetKeyState(VK_SHIFT) < 0; modCtrl = GetKeyState(VK_CONTROL) < 0;
  needsRender = true;
  if (!down || st.on || gz.drag >= 0) return;
  if (modCtrl) {
    if (k == 'Z') modShift ? doRedo() : doUndo();
    else if (k == 'Y') doRedo();
    else if (k == 'D') divide();
    else if (k == 'S') modShift ? saveAs() : saveDoc();
    else if (k == 'O') openDialog();
    else if (k == VK_NUMPAD1) setView(VIEW_BACK);
    else if (k == VK_NUMPAD3) setView(VIEW_LEFT);
    else if (k == VK_NUMPAD7) setView(VIEW_BOTTOM);
    return;
  }
  if (k == VK_NUMPAD1) setView(VIEW_FRONT);
  else if (k == VK_NUMPAD3) setView(VIEW_RIGHT);
  else if (k == VK_NUMPAD7) setView(VIEW_TOP);
  else if (k == 'T') S.gizmo = !S.gizmo;
  else if (k == VK_OEM_4 || k == VK_OEM_6) S.size = std::min(300.f, std::max(5.f, std::round(S.size * (k == VK_OEM_6 ? 1.15f : 1 / 1.15f))));
  else if (k == 'D') { if (modShift) topoOp(L"Lower level", [] { return sc.levelDown(); }); else topoOp(L"Higher level", [] { return sc.levelUp(); }); }
  else if (k == 'X') S.symX = !S.symX;
  else if (k == 'W') S.wire = !S.wire;
  else if (k == 'F') frameMesh();
  else if (k == VK_F11) toggleFullscreen();
  else if (k == VK_F12) {  // screenshot next to the exe
    render();
    wchar_t p[MAX_PATH];
    GetModuleFileNameW(nullptr, p, MAX_PATH);
    *wcsrchr(p, L'\\') = 0;
    wcscat_s(p, L"\\argile-screenshot.png");
    say(savePNG(p) ? L"Saved argile-screenshot.png" : L"Screenshot failed");
  }
  else
    for (int b = 0; b < SHELF_COUNT; b++)
      if (BRUSH_KEYS[b] && (WPARAM)toupper(BRUSH_KEYS[b]) == k) S.brush = b;
}

static LRESULT CALLBACK wndProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
  switch (msg) {
    case WM_POINTERDOWN: case WM_POINTERUPDATE: case WM_POINTERUP:
      onPointer(msg, wp);
      return 0;
    case WM_POINTERLEAVE:
      cursorVisible = false;
      needsRender = true;
      return 0;
    case WM_POINTERCAPTURECHANGED: {  // pointer taken away mid-gesture: finish cleanly
      uint32_t id = GET_POINTERID_WPARAM(wp);
      if (gz.drag >= 0 && id == gz.id) gizmoEnd();
      if (st.on && id == st.id) endStroke();
      if (id == dragPointer) dragPointer = 0;
      if (id == uiPointer) { uiEvent(EV_UP, -1e6f, -1e6f); uiPointer = 0; }
      touches.erase(id);
      return 0;
    }
    case WM_POINTERWHEEL: {
      POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
      ScreenToClient(h, &pt);
      if (S.panel && pt.x >= W - 300 * dpi && pt.y >= 56 * dpi) {  // over the tool panel: scroll it
        ui.scroll = std::min(ui.scrollMax, std::max(0.f, ui.scroll - GET_WHEEL_DELTA_WPARAM(wp) * 0.6f * dpi));
        needsRender = true;
      } else zoom(std::exp(-GET_WHEEL_DELTA_WPARAM(wp) * 0.0015f));
      return 0;
    }
    case WM_DROPFILES: {
      wchar_t path[MAX_PATH];
      bool got = DragQueryFileW((HDROP)wp, 0, path, MAX_PATH) > 0;
      DragFinish((HDROP)wp);
      if (got && !st.on && gz.drag < 0) {
        std::wstring p = path, e = lowerExt(p);
        if (e == L".png" || e == L".jpg" || e == L".jpeg" || e == L".bmp" || e == L".tif" || e == L".tiff" || e == L".gif" || e == L".webp") {
          if (!loadReference(p)) say(L"Cannot read that image", 3000);
        } else if (confirmDiscard()) runBusy(L"Opening", [p] { openPath(p); });
      }
      needsRender = true;
      return 0;
    }
    case WM_TIMER:  // autosave: serialize here, write on a worker so a big mesh does not freeze the pen
      if (wp == 1) saveSettings();
      if (wp == 1 && docDirty() && sc.changeCount() != autosavedChanges && !st.on && gz.drag < 0) {
        std::wstring path = autosavePath();
        if (!path.empty()) {
          waitAutosave();
          autosavedChanges = sc.changeCount();
          autosaveThread = std::thread([path, data = sc.saveProject()] { writeFileSafe(path, data); });
        }
      }
      return 0;
    case WM_CLOSE:
      if (st.on) endStroke();
      gizmoEnd();
      if (!confirmDiscard()) return 0;
      saveSettings();
      waitAutosave();
      DeleteFileW(autosavePath().c_str());  // a clean exit: nothing to recover
      DestroyWindow(h);
      return 0;
    case WM_KEYDOWN: case WM_SYSKEYDOWN: {
      if (msg == WM_SYSKEYDOWN && wp == VK_F4) break;  // Alt+F4: let Windows close the window (through WM_CLOSE)
      WPARAM k = wp;
      if (!(HIWORD(lp) & KF_EXTENDED)) {  // numpad 1/3/7 with Num Lock off arrive as End/PgDn/Home: still views
        if (k == VK_END) k = VK_NUMPAD1;
        else if (k == VK_NEXT) k = VK_NUMPAD3;
        else if (k == VK_HOME) k = VK_NUMPAD7;
      }
      onKey(k, true);
      return 0;  // other Alt keys are swallowed so Alt doesn't open the system menu
    }
    case WM_UPDATE_RESULT: {
      std::unique_ptr<std::wstring> tag((std::wstring*)lp);
      onUpdateResult(wp != 0, *tag);
      return 0;
    }
    case WM_KEYUP: case WM_SYSKEYUP: onKey(wp, false); return 0;
    case WM_SIZE:
      if (swap && wp != SIZE_MINIMIZED) { W = std::max<int>(1, LOWORD(lp)); H = std::max<int>(1, HIWORD(lp)); createTargets(); needsRender = true; }
      return 0;
    case WM_DPICHANGED: {
      dpi = HIWORD(wp) / 96.f;
      createTextFormats();
      RECT* r = (RECT*)lp;
      SetWindowPos(h, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
      return 0;
    }
    case WM_ACTIVATE: modAlt = modShift = modCtrl = false; return 0;
    case WM_DESTROY: PostQuitMessage(0); return 0;
  }
  return DefWindowProcW(h, msg, wp, lp);
}

// ================================================================ self-test screenshot (argile --shot out.png)
static bool savePNG(const wchar_t* path) {
  ComPtr<ID3D11Texture2D> back, stg;
  swap->GetBuffer(0, IID_PPV_ARGS(&back));
  D3D11_TEXTURE2D_DESC td;
  back->GetDesc(&td);
  td.Usage = D3D11_USAGE_STAGING; td.BindFlags = 0; td.CPUAccessFlags = D3D11_CPU_ACCESS_READ; td.MiscFlags = 0;
  if (FAILED(dev->CreateTexture2D(&td, nullptr, &stg))) return false;
  ctx->CopyResource(stg.Get(), back.Get());
  D3D11_MAPPED_SUBRESOURCE m;
  if (FAILED(ctx->Map(stg.Get(), 0, D3D11_MAP_READ, 0, &m))) return false;
  ComPtr<IWICImagingFactory> wic;
  ComPtr<IWICBitmapEncoder> enc;
  ComPtr<IWICBitmapFrameEncode> frame;
  ComPtr<IWICStream> stream;
  bool ok = SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) &&
            SUCCEEDED(wic->CreateStream(&stream)) && SUCCEEDED(stream->InitializeFromFilename(path, GENERIC_WRITE)) &&
            SUCCEEDED(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc)) && SUCCEEDED(enc->Initialize(stream.Get(), WICBitmapEncoderNoCache)) &&
            SUCCEEDED(enc->CreateNewFrame(&frame, nullptr)) && SUCCEEDED(frame->Initialize(nullptr)) && SUCCEEDED(frame->SetSize(td.Width, td.Height));
  if (ok) {
    WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
    ok = SUCCEEDED(frame->SetPixelFormat(&fmt)) && SUCCEEDED(frame->WritePixels(td.Height, m.RowPitch, m.RowPitch * td.Height, (BYTE*)m.pData)) &&
         SUCCEEDED(frame->Commit()) && SUCCEEDED(enc->Commit());
  }
  ctx->Unmap(stg.Get(), 0);
  return ok;
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int show) {
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  EnableMouseInPointer(TRUE);
  CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
  int argc = 0;
  wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
  const wchar_t* shot = (argc >= 3 && !wcscmp(argv[1], L"--shot")) ? argv[2] : nullptr;
  const wchar_t* openArg = (!shot && argc >= 2) ? argv[1] : nullptr;  // "Open with", double-clicked .argile
  if (!shot) loadSettings();
  selfTest = shot != nullptr;
  makeAlphas();

  WNDCLASSEXW wc{sizeof wc};
  wc.style = CS_HREDRAW | CS_VREDRAW; wc.lpfnWndProc = wndProc; wc.hInstance = inst;
  wc.hCursor = LoadCursor(nullptr, IDC_ARROW); wc.lpszClassName = L"ArgileWnd";
  wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));  // native/app.rc; the small icon comes from the same resource
  RegisterClassExW(&wc);
  hwnd = CreateWindowExW(0, wc.lpszClassName, L"Argile", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, 1600, 1000, nullptr, nullptr, inst, nullptr);
  dpi = GetDpiForWindow(hwnd) / 96.f;
  // no press-and-hold rings, tap visuals or flicks on the canvas: pen and touch go straight to the app
  BOOL off = FALSE;
  for (FEEDBACK_TYPE f : {FEEDBACK_TOUCH_CONTACTVISUALIZATION, FEEDBACK_PEN_BARRELVISUALIZATION, FEEDBACK_PEN_TAP, FEEDBACK_PEN_DOUBLETAP,
                          FEEDBACK_PEN_PRESSANDHOLD, FEEDBACK_PEN_RIGHTTAP, FEEDBACK_TOUCH_TAP, FEEDBACK_TOUCH_DOUBLETAP,
                          FEEDBACK_TOUCH_PRESSANDHOLD, FEEDBACK_TOUCH_RIGHTTAP, FEEDBACK_GESTURE_PRESSANDTAP})
    SetWindowFeedbackSetting(hwnd, f, 0, sizeof off, &off);
  ShowWindow(hwnd, shot ? SW_SHOWNORMAL : SW_SHOWMAXIMIZED);
  initGraphics();
  sc.primitive(P_SPHERE);
  frameMesh();
  if (S.matcap < 0 || S.matcap >= (int)matcapSRV.size()) S.matcap = 0;  // settings.ini is user-editable
  applyAlpha();
  setDocument(L"", L"Untitled");
  DragAcceptFiles(hwnd, TRUE);
  if (!shot) {
    CreateMutexW(nullptr, TRUE, aliveMutexName(GetCurrentProcessId()).c_str());  // held until the process ends
    render();  // the app behind the questions below, not a blank window
    for (const std::wstring& rec : orphanAutosaves()) {  // sessions that did not close cleanly
      std::string data;
      if (!readFile(rec, data)) continue;
      if (MessageBoxW(hwnd, L"Argile did not close normally last time.\nRecover the unsaved work from that session?", L"Argile",
                      MB_YESNO | MB_ICONQUESTION) == IDYES && sc.loadProject(data.data(), data.size())) {
        frameMesh();
        setDocument(L"", L"Recovered");
        savedChanges = ~0ull;  // unsaved until the user saves it somewhere
        MoveFileExW(rec.c_str(), autosavePath().c_str(), MOVEFILE_REPLACE_EXISTING);  // now this session's autosave: a new crash keeps it
        break;  // any older ones are offered next time
      }
      DeleteFileW(rec.c_str());
    }
    if (openArg && confirmDiscard() && !openPath(openArg))  // after a recovery, ask before the file replaces it
      MessageBoxW(hwnd, (std::wstring(L"Could not open ") + openArg).c_str(), L"Argile", MB_ICONWARNING);
    SetTimer(hwnd, 1, 120000, nullptr);
    if (S.checkUpdates) checkForUpdates(false);
  }

  if (shot) {  // scripted strokes, one frame, save, exit
    S.brush = B_CLAY;
    st.T = symTransforms(); st.brush = B_CLAY; st.sign = 1;
    sc.strokeBegin();
    for (int i = 0; i < 40; i++) dabAt(W * 0.42f + i * 4.f, H * 0.4f, 1);
    sc.strokeEnd();
    st.brush = B_PAINT;
    sc.strokeBegin();
    for (int i = 0; i < 30; i++) dabAt(W * 0.45f + i * 3.f, H * 0.62f, 1);
    sc.strokeEnd();
    S.alpha = 2; applyAlpha();  // scales stamp, on a layer
    sc.addLayer();
    st.brush = B_STANDARD;
    sc.strokeBegin();
    for (int i = 0; i < 12; i++) dabAt(W * 0.36f + i * 6.f, H * 0.52f, 1);
    sc.strokeEnd();
    S.alpha = 0; applyAlpha();
    S.edge = 4;
    uint32_t trisBefore = sc.nt;
    st.on = true; st.topo = true; st.brush = B_INFLATE;  // dynamic topology stroke
    sc.strokeBegin(true);
    for (int i = 0; i < 6; i++) { dabAt(W * 0.5f, H * 0.32f + i * 4.f, 1); refineStroke(); }
    sc.strokeEnd();
    st.on = false;
    int rc = sc.nt > trisBefore ? 0 : 2;  // exit codes: 2 no refinement, 3 save/open round trip, 4 reference image, 1 screenshot
    std::wstring tmp = std::wstring(shot) + L".argile";  // save and reopen through the app's file code
    uint32_t nvBefore = sc.nv;
    if (!saveTo(tmp) || !openPath(tmp) || sc.nv != nvBefore || sc.layerCount() != 1 || docDirty()) rc = rc ? rc : 3;
    DeleteFileW(tmp.c_str());
    if (argc >= 6 && !loadReference(argv[5])) rc = rc ? rc : 4;  // --shot out.png [gizmo mode] [panel scroll] [reference image]
    S.gizmo = true; S.gizmoMode = argc >= 4 ? _wtoi(argv[3]) % 3 : GZ_MOVE;
    if (argc >= 5) ui.scroll = (float)_wtof(argv[4]);
    orbit(70, 45);
    toast.clear();
    render();
    render();
    if (!savePNG(shot)) rc = 1;
    return rc;
  }

  MSG msg;
  for (;;) {
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
      if (msg.message == WM_QUIT) return 0;
      TranslateMessage(&msg);
      DispatchMessageW(&msg);
    }
    if (pendingOp) {  // the toast for it has been shown: run it now
      render();
      auto op = std::move(pendingOp);
      pendingOp = nullptr;
      op();
      needsRender = true;
    }
    if (!toast.empty() && GetTickCount64() >= toastUntil) needsRender = true;
    if (needsRender) { needsRender = false; render(); }
    else WaitMessage();
  }
}
