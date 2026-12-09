// Argile desktop app (Windows 10/11, x64 + ARM64).
// D3D11 viewport, Direct2D/DirectWrite touch UI, WM_POINTER input (pen pressure, barrel button, eraser, multi-touch).
#define _CRT_SECURE_NO_WARNINGS
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <windowsx.h>
#include <commdlg.h>
#include <shellapi.h>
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
#include <vector>

#include "argile.h"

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
static const wchar_t* BRUSH_NAMES[] = {L"Standard", L"Clay", L"Clay Build", L"Crease", L"Inflate", L"Pinch", L"Flatten",
                                       L"Polish", L"Layer", L"Smooth", L"Mask", L"Paint", L"Move", L"Snake Hook"};
static const char BRUSH_KEYS[] = "1234567890\0\0g\0";
struct Settings {
  int brush = B_STANDARD;
  float size = 70, intensity = 0.5f, focal = 0, lazy = 0, spacing = 0.12f, radial = 1, res = 128;
  bool sub = false, smooth = false, mask = false, symX = true, symY = false, symZ = false;
  bool pSize = true, pInt = true, wire = false, flat = false, panel = true;
  int matcap = 0;
  float color[3] = {0.69f, 0.25f, 0.16f};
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

static ComPtr<ID2D1Factory> d2f;
static ComPtr<ID2D1RenderTarget> d2;
static ComPtr<ID2D1SolidColorBrush> brush;
static ComPtr<IDWriteFactory> dwf;
static ComPtr<IDWriteTextFormat> tfUI, tfSmall, tfTitle;
static std::vector<ComPtr<ID2D1Bitmap>> matcapBmp;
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
  bl.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE; bl.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ZERO; bl.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
  bl.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
  dev->CreateBlendState(&bl, &bsAlpha);
  D3D11_SAMPLER_DESC smp{};
  smp.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR; smp.AddressU = smp.AddressV = smp.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP; smp.MaxLOD = D3D11_FLOAT32_MAX;
  dev->CreateSamplerState(&smp, &sampler);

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
static void rayAt(float x, float y, float o[3], float d[3]) {
  float t = std::tan(FOV / 2), ax = (2 * x / W - 1) * t * W / H, ay = (1 - 2 * y / H) * t;
  V3 dir = (fwd() + rightv() * ax + upv() * ay).norm();
  o[0] = camPos.x; o[1] = camPos.y; o[2] = camPos.z;
  d[0] = dir.x; d[1] = dir.y; d[2] = dir.z;
}

// ================================================================ strokes
struct Stroke {
  bool on = false;
  uint32_t id = 0;
  int brush = 0;
  float sign = 1, x = 0, y = 0, lx = 0, ly = 0, R = 0;
  std::vector<M3> T;
  std::vector<int> grabs;
  V3 anchor, planeN;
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
    sc.dab(st.brush, cc, r, s, st.sign, S.focal, S.color);
  }
}

static void beginStroke(uint32_t id, float x, float y, float p, V3 hit, bool barrel, bool eraser) {
  st = Stroke();
  st.on = true; st.id = id; st.x = st.lx = x; st.y = st.ly = y;
  st.brush = S.brush;
  if (S.mask || modCtrl) st.brush = B_MASK;
  else if (S.smooth || modShift || eraser) st.brush = B_SMOOTH;
  st.sign = (S.sub != (modAlt || barrel)) ? -1.f : 1.f;
  st.T = symTransforms();
  sc.strokeBegin();
  if (st.brush == B_MOVE || st.brush == B_SNAKE) {
    st.R = pxRadius(p) * worldPerPx(hit);
    st.anchor = hit; st.planeN = fwd();
    if (st.brush == B_MOVE)
      for (const M3& M : st.T) { V3 c = M.apply(hit); float cc[3] = {c.x, c.y, c.z}; st.grabs.push_back(sc.grabBegin(cc, st.R, S.focal)); }
  } else {
    dabAt(x, y, p);
  }
  needsRender = true;
}

static void strokeToImpl(float x, float y, float p);
static void strokeTo(float x, float y, float p) { double t = nowMs(); strokeToImpl(x, y, p); sculptMs += nowMs() - t; }
static void strokeToImpl(float x, float y, float p) {
  if (st.brush == B_MOVE || st.brush == B_SNAKE) {
    V3 q;
    if (!planeHit(x, y, st.anchor, st.planeN, q)) return;
    V3 delta = q - st.anchor;
    if (st.brush == B_MOVE) {
      for (size_t i = 0; i < st.T.size(); i++) { V3 d = st.T[i].apply(delta); float dd[3] = {d.x, d.y, d.z}; sc.grabMove(st.grabs[i], dd); }
    } else {
      if (delta.len() < st.R * S.spacing) return;
      for (const M3& M : st.T) {
        V3 c = M.apply(st.anchor), d = M.apply(delta);
        float cc[3] = {c.x, c.y, c.z}, dd[3] = {d.x, d.y, d.z};
        sc.snake(cc, st.R, S.focal, dd);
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

static void endStroke() {
  if (!st.on) return;
  sc.strokeEnd();
  st.on = false;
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
  Rc tr{r.x + labelW, r.y, r.w - labelW - 46 * dpi, r.h};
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
  text({tr.x + tr.w + 6 * dpi, r.y, 40 * dpi, r.h}, buf, C_TXT, tfSmall.Get(), DWRITE_TEXT_ALIGNMENT_LEADING);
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
static void runBusy(const wchar_t* label, std::function<void()> fn) { say(std::wstring(label) + L"\x2026", 60000); pendingOp = [fn] { fn(); toast.clear(); }; }
static void doUndo() { if (!st.on && sc.undo()) needsRender = true; }
static void doRedo() { if (!st.on && sc.redo()) needsRender = true; }

static std::wstring fileDialog(bool save) {
  wchar_t path[MAX_PATH] = L"";
  if (save) wcscpy_s(path, L"argile.obj");
  OPENFILENAMEW of{sizeof of};
  of.hwndOwner = hwnd; of.lpstrFilter = L"OBJ mesh\0*.obj\0All files\0*.*\0"; of.lpstrFile = path; of.nMaxFile = MAX_PATH; of.lpstrDefExt = L"obj";
  of.Flags = save ? OFN_OVERWRITEPROMPT : OFN_FILEMUSTEXIST;
  BOOL ok = save ? GetSaveFileNameW(&of) : GetOpenFileNameW(&of);
  return ok ? path : L"";
}
static void importObj() {
  std::wstring p = fileDialog(false);
  if (p.empty()) return;
  FILE* f = _wfopen(p.c_str(), L"rb");
  if (!f) return say(L"Cannot open file");
  std::string data;
  char buf[1 << 16];
  size_t n;
  while ((n = fread(buf, 1, sizeof buf, f)) > 0) data.append(buf, n);
  fclose(f);
  runBusy(L"Importing", [data] { if (sc.loadOBJ(data.data(), data.size())) frameMesh(); else say(L"No mesh found in that OBJ", 4000); });
}
static void exportObj() {
  std::wstring p = fileDialog(true);
  if (p.empty()) return;
  std::string s = sc.saveOBJ();
  FILE* f = _wfopen(p.c_str(), L"wb");
  if (!f || fwrite(s.data(), 1, s.size(), f) != s.size()) say(L"Export failed", 4000); else say(L"Exported");
  if (f) fclose(f);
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
  runBusy(L"Dividing", [] { sc.divide(MAX_TRIS); });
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
  if (button({W - 52 * s, y, 44 * s, bh}, L"\x2630", S.panel)) S.panel = !S.panel;
  const float LEFT = 104 * s;
  if (ui.drawing) {
    wchar_t buf[96];
    swprintf(buf, 96, L"%u verts \x00B7 %u tris \x00B7 sculpt %.2f ms/frame", sc.nv, sc.nt, lastSculptMs);
    text({LEFT + 110 * s, H - 36 * s, 520 * s, 28 * s}, buf, C_DIM, tfSmall.Get(), DWRITE_TEXT_ALIGNMENT_LEADING);
  }

  // brush shelf
  panel({0, TOP, LEFT, H - TOP});  // brush shelf
  y = TOP + pad;
  for (int b = 0; b < B_COUNT; b++) {
    if (button({pad, y, LEFT - 2 * pad, 44 * s}, BRUSH_NAMES[b], S.brush == b)) S.brush = b;
    y += 50 * s;
  }

  // modifier buttons
  float my = H - 3 * 86 * s;
  modButton({LEFT + 14 * s, my, 76 * s, 76 * s}, L"Sub", S.sub);
  modButton({LEFT + 14 * s, my + 86 * s, 76 * s, 76 * s}, L"Smooth", S.smooth);
  modButton({LEFT + 14 * s, my + 172 * s, 76 * s, 76 * s}, L"Mask", S.mask);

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
    section(px, y, pw, L"NEW");
    const wchar_t* prims[] = {L"Sphere", L"Cube", L"Cylinder", L"Torus", L"Plane"};
    for (int i = 0; i < P_COUNT; i++) if (button(grid3(i), prims[i])) runBusy(prims[i], [i] { sc.primitive(i); frameMesh(); });
    y += 2 * (bh + 6 * s);
    section(px, y, pw, L"FILE");
    if (button(grid2(0), L"Import OBJ")) importObj();
    if (button(grid2(1), L"Export OBJ")) exportObj();
    y += bh + 6 * s;
    wchar_t lv[64];
    swprintf(lv, 64, L"SUBDIVISION  %d / %d", sc.level() + 1, sc.levelCount());
    section(px, y, pw, lv);
    if (button(grid2(0), L"Divide")) divide();
    if (button(grid2(1), L"Del Higher", false, sc.level() < sc.levelCount() - 1)) sc.deleteHigher();
    if (button(grid2(2), L"Lower", false, sc.level() > 0)) runBusy(L"Lower level", [] { sc.levelDown(); });
    if (button(grid2(3), L"Higher", false, sc.level() < sc.levelCount() - 1)) runBusy(L"Higher level", [] { sc.levelUp(); });
    y += 2 * (bh + 6 * s);
    section(px, y, pw, L"VOXEL REMESH");
    slider({px, y, pw * 0.64f, bh}, L"Res", S.res, 32, 256, L"%.0f", 34 * s);
    if (button({px + pw * 0.67f, y, pw * 0.33f, bh}, L"Remesh")) runBusy(L"Remeshing", [] { if (!sc.remesh((int)S.res)) say(L"Remesh failed (resolution too high?)", 4000); });
    y += bh + 6 * s;
    section(px, y, pw, L"MASK");
    if (button(grid2(0), L"Invert")) sc.maskOp(MASK_INVERT);
    if (button(grid2(1), L"Clear")) sc.maskOp(MASK_CLEAR);
    if (button(grid2(2), L"Blur")) sc.maskOp(MASK_BLUR);
    if (button(grid2(3), L"Sharpen")) sc.maskOp(MASK_SHARPEN);
    y += 2 * (bh + 6 * s);
    section(px, y, pw, L"SYMMETRY");
    slider({px, y, pw, bh}, L"Radial (Y)", S.radial, 1, 16, L"%.0f", 74 * s);
    y += bh + 6 * s;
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
    y += bh + 6 * s;
    section(px, y, pw, L"PEN");
    if (button(grid2(0), L"Pressure\x2192Size", S.pSize)) S.pSize = !S.pSize;
    if (button(grid2(1), L"Pressure\x2192Int.", S.pInt)) S.pInt = !S.pInt;
    y += bh + 6 * s;
    slider({px, y, pw, bh}, L"Lazy", S.lazy, 0, 80, L"%.0f", 60 * s); y += bh + 6 * s;
    slider({px, y, pw, bh}, L"Spacing", S.spacing, 0.03f, 0.5f, L"%.2f", 60 * s); y += bh + 6 * s;
    section(px, y, pw, L"CONTROLS");
    const wchar_t* help[] = {L"Pen on model: sculpt \x00B7 on background: rotate", L"1 finger rotate \x00B7 2 fingers pan + zoom",
                             L"2-finger tap undo \x00B7 3-finger tap redo", L"Barrel button: invert \x00B7 eraser: smooth",
                             L"Alt invert \x00B7 Shift smooth \x00B7 Ctrl mask", L"[ ] size \x00B7 F frame \x00B7 F11 full screen"};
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
static void render() {
  double t0 = nowMs();
  syncMesh();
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
  ComPtr<ID3D11Texture2D> back;
  swap->GetBuffer(0, IID_PPV_ARGS(&back));
  if (msaa > 1) ctx->ResolveSubresource(back.Get(), 0, colorMS.Get(), 0, DXGI_FORMAT_B8G8R8A8_UNORM);
  else ctx->CopyResource(back.Get(), colorMS.Get());
  ctx->OMSetRenderTargets(0, nullptr, nullptr);

  d2->BeginDraw();
  ui.drawing = true;
  layoutUI();
  if (cursorVisible && !overUI(mouseX, mouseY)) {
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
  if (msg == WM_POINTERDOWN && !uiPointer && !st.on && !dragPointer && overUI(x, y)) {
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
    if (st.on || dragPointer) return;
    if (type == PT_MOUSE) SetCapture(hwnd);
    bool right = (pi.pointerFlags & POINTER_FLAG_SECONDBUTTON) && type == PT_MOUSE, middle = (pi.pointerFlags & POINTER_FLAG_THIRDBUTTON) != 0;
    V3 h;
    if (!right && !middle && pickAt(x, y, h)) { beginStroke(id, x, y, pressure, h, barrel && type == PT_PEN, eraser); return; }
    dragPointer = id; dragX = x; dragY = y;
    dragMode = (middle || (modAlt && !right)) ? DRAG_PAN : DRAG_ORBIT;
    return;
  }
  if (msg == WM_POINTERUPDATE) {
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
  if (!down) return;
  if (modCtrl) {
    if (k == 'Z') modShift ? doRedo() : doUndo();
    else if (k == 'Y') doRedo();
    else if (k == 'D') divide();
    return;
  }
  if (k == VK_OEM_4 || k == VK_OEM_6) S.size = std::min(300.f, std::max(5.f, std::round(S.size * (k == VK_OEM_6 ? 1.15f : 1 / 1.15f))));
  else if (k == 'D') { if (modShift) runBusy(L"Lower level", [] { sc.levelDown(); }); else runBusy(L"Higher level", [] { sc.levelUp(); }); }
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
    for (int b = 0; b < B_COUNT; b++)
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
      if (st.on && id == st.id) endStroke();
      if (id == dragPointer) dragPointer = 0;
      if (id == uiPointer) { uiEvent(EV_UP, -1e6f, -1e6f); uiPointer = 0; }
      touches.erase(id);
      return 0;
    }
    case WM_POINTERWHEEL:
      zoom(std::exp(-GET_WHEEL_DELTA_WPARAM(wp) * 0.0015f));
      return 0;
    case WM_KEYDOWN: case WM_SYSKEYDOWN: onKey(wp, true); return 0;  // swallow Alt so it doesn't open the system menu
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
    render();
    render();
    int rc = savePNG(shot) ? 0 : 1;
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
