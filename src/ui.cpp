#include "ui.h"

#include "newest.h"

#include <mutex>

#include <d2d1_1helper.h>
#include <dcomp.h>
#include <dxgi1_3.h>

#include <cmath>
#include <unordered_map>

namespace ui {

Gfx G;
Input in;
uint32_t g_deviceGen = 1;

Color col(uint32_t rgb, float a) {
  return {((rgb >> 16) & 255) / 255.f, ((rgb >> 8) & 255) / 255.f, (rgb & 255) / 255.f, a};
}
Color mix(const Color& a, const Color& b, float t) {
  return {a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t, a.a + (b.a - a.a) * t};
}
Color alpha(Color c, float a) {
  c.a *= a;
  return c;
}

// ---- device -------------------------------------------------------------------------------
namespace {
HWND g_hwnd;
ComPtr<IDXGISwapChain1> g_sc;
ComPtr<ID2D1Bitmap1> g_target;
ComPtr<IDCompositionDesktopDevice> g_dcomp;
ComPtr<IDCompositionTarget> g_dtarget;
ComPtr<IDCompositionVisual2> g_visual;
std::atomic<uint32_t> g_pending{0};
ComPtr<IDWriteTextFormat> g_fonts[F_COUNT];
std::wstring g_iconFamily = L"Segoe Fluent Icons";
std::unordered_map<int, ComPtr<IDWriteTextFormat>> g_iconFonts;

float dpiScale() { return GetDpiForWindow(g_hwnd) / 96.f; }

bool createTarget() {
  ComPtr<IDXGISurface> surf;
  if (FAILED(g_sc->GetBuffer(0, IID_PPV_ARGS(&surf)))) return false;
  float dpi = 96.f * G.scale;
  auto bp = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
                                    D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), dpi, dpi);
  if (FAILED(G.dc->CreateBitmapFromDxgiSurface(surf.Get(), &bp, &g_target))) return false;
  G.dc->SetTarget(g_target.Get());
  G.dc->SetDpi(dpi, dpi);
  G.W = G.pw / G.scale;
  G.H = G.ph / G.scale;
  return true;
}

bool createFonts() {
  struct Spec { const wchar_t* family; float size; DWRITE_FONT_WEIGHT weight; };
  const wchar_t* const text = L"Segoe UI";
  const Spec specs[F_COUNT] = {
      {text, 12.f, DWRITE_FONT_WEIGHT_NORMAL},              // F_SMALL
      {text, 13.5f, DWRITE_FONT_WEIGHT_NORMAL},             // F_BODY
      {text, 13.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD},          // F_BOLD
      {text, 12.5f, DWRITE_FONT_WEIGHT_NORMAL},             // F_SUB
      {text, 16.f, DWRITE_FONT_WEIGHT_SEMI_BOLD},           // F_H2
      {text, 24.f, DWRITE_FONT_WEIGHT_SEMI_BOLD},           // F_TITLE
      {text, 30.f, DWRITE_FONT_WEIGHT_SEMI_LIGHT},          // F_HUGE
      {text, 11.f, DWRITE_FONT_WEIGHT_SEMI_BOLD},           // F_CAPS
      {L"Cascadia Mono", 12.f, DWRITE_FONT_WEIGHT_NORMAL},  // F_MONO
  };
  // Windows 11 has one Segoe UI with different drawings for small and large letters: DirectWrite picks the one that
  // suits each size. Before that there is the plain Segoe UI.
  ComPtr<IDWriteFactory6> dw6;
  ComPtr<IDWriteFontCollection2> families;
  UINT32 at = 0;
  BOOL variable = FALSE;
  if (SUCCEEDED(G.dw.As(&dw6)) &&
      SUCCEEDED(dw6->GetSystemFontCollection(FALSE, DWRITE_FONT_FAMILY_MODEL_TYPOGRAPHIC, &families)))
    families->FindFamilyName(L"Segoe UI Variable", &at, &variable);
  for (int i = 0; i < F_COUNT; i++) {
    const DWRITE_FONT_AXIS_VALUE weight{DWRITE_FONT_AXIS_TAG_WEIGHT, static_cast<float>(specs[i].weight)};
    ComPtr<IDWriteTextFormat3> sized;
    if (variable && specs[i].family == text &&
        SUCCEEDED(dw6->CreateTextFormat(L"Segoe UI Variable", families.Get(), &weight, 1, specs[i].size, L"en-us",
                                        &sized)) &&
        SUCCEEDED(sized->SetAutomaticFontAxes(DWRITE_AUTOMATIC_FONT_AXES_OPTICAL_SIZE)))
      sized.As(&g_fonts[i]);
    if (!g_fonts[i] && FAILED(G.dw->CreateTextFormat(specs[i].family, nullptr, specs[i].weight, DWRITE_FONT_STYLE_NORMAL,
                                                     DWRITE_FONT_STRETCH_NORMAL, specs[i].size, L"en-us", &g_fonts[i])))
      return false;
    g_fonts[i]->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
  }
  ComPtr<IDWriteFontCollection> sys;
  G.dw->GetSystemFontCollection(&sys);
  UINT32 idx;
  BOOL exists = FALSE;
  if (sys && SUCCEEDED(sys->FindFamilyName(L"Segoe Fluent Icons", &idx, &exists)) && !exists)
    g_iconFamily = L"Segoe MDL2 Assets";
  return true;
}

bool createDevice() {
  // Without a list, Direct3D stops at feature level 11.0 whatever the graphics chip can do.
  const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_12_1, D3D_FEATURE_LEVEL_12_0, D3D_FEATURE_LEVEL_11_1,
                                      D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0,
                                      D3D_FEATURE_LEVEL_9_3,  D3D_FEATURE_LEVEL_9_2,  D3D_FEATURE_LEVEL_9_1};
  auto make = [&](D3D_DRIVER_TYPE type, UINT flags) {
    HRESULT hr = D3D11CreateDevice(nullptr, type, nullptr, flags, levels, ARRAYSIZE(levels), D3D11_SDK_VERSION, &G.d3d,
                                   nullptr, &G.d3dCtx);
    if (hr == E_INVALIDARG)  // a Windows that doesn't know one of the levels turns down the whole list
      hr = D3D11CreateDevice(nullptr, type, nullptr, flags, nullptr, 0, D3D11_SDK_VERSION, &G.d3d, nullptr, &G.d3dCtx);
    return hr;
  };
  if (FAILED(make(D3D_DRIVER_TYPE_HARDWARE, D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT)) &&
      FAILED(make(D3D_DRIVER_TYPE_WARP, D3D11_CREATE_DEVICE_BGRA_SUPPORT)))
    return false;
  // Media Foundation decodes video on its own threads with this device.
  ComPtr<ID3D11Multithread> mt;
  ComPtr<ID3D10Multithread> older;
  if (SUCCEEDED(G.d3dCtx.As(&mt))) mt->SetMultithreadProtected(TRUE);
  else if (SUCCEEDED(G.d3d.As(&older))) older->SetMultithreadProtected(TRUE);

  ComPtr<IDXGIDevice1> dxgiDev;
  ComPtr<IDXGIAdapter> adapter;
  ComPtr<IDXGIFactory2> factory;
  if (FAILED(G.d3d.As(&dxgiDev)) || FAILED(dxgiDev->GetAdapter(&adapter)) ||
      FAILED(adapter->GetParent(IID_PPV_ARGS(&factory))))
    return false;
  dxgiDev->SetMaximumFrameLatency(1);

  RECT rc{};
  GetClientRect(g_hwnd, &rc);
  G.pw = std::max<LONG>(8, rc.right);
  G.ph = std::max<LONG>(8, rc.bottom);
  G.scale = dpiScale();

  DXGI_SWAP_CHAIN_DESC1 d{};
  d.Width = G.pw;
  d.Height = G.ph;
  d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  d.SampleDesc.Count = 1;
  d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
  d.BufferCount = 2;
  d.Scaling = DXGI_SCALING_STRETCH;
  d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
  d.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;
  if (FAILED(factory->CreateSwapChainForComposition(G.d3d.Get(), &d, nullptr, &g_sc))) return false;
  if (FAILED(DCompositionCreateDevice3(dxgiDev.Get(), IID_PPV_ARGS(&g_dcomp))) ||
      FAILED(g_dcomp->CreateTargetForHwnd(g_hwnd, TRUE, &g_dtarget)) || FAILED(g_dcomp->CreateVisual(&g_visual)) ||
      FAILED(g_visual->SetContent(g_sc.Get())) || FAILED(g_dtarget->SetRoot(g_visual.Get())) ||
      FAILED(g_dcomp->Commit()))
    return false;

  D2D1_FACTORY_OPTIONS opts{};
  if (!G.factory && !newest<ID2D1Factory8, ID2D1Factory7>(G.factory, [&](REFIID id, void** p) {
        return D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, id, &opts, p);
      }))
    return false;
  if (FAILED(G.factory->CreateDevice(dxgiDev.Get(), &G.dev)) ||
      FAILED(G.dev->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &G.dc)))
    return false;
  if (FAILED(G.dc->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), &G.brush))) return false;
  if (!G.dw) {
    if (!newest<IDWriteFactory8, IDWriteFactory7, IDWriteFactory6>(G.dw, [](REFIID id, void** p) {
          return DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, id, reinterpret_cast<IUnknown**>(p));
        }))
      return false;
    if (!createFonts()) return false;
  }
  // Letters smoothed in both directions, and light ones on the dark page mixed close to how light really adds up:
  // gamma 2.2 rather than Windows' usual 1.8, which leaves their edges a little dark.
  ComPtr<IDWriteRenderingParams3> smooth;
  if (SUCCEEDED(G.dw->CreateCustomRenderingParams(2.2f, 0.5f, 1.f, 0.f, DWRITE_PIXEL_GEOMETRY_FLAT,
                                                  DWRITE_RENDERING_MODE1_NATURAL_SYMMETRIC, DWRITE_GRID_FIT_MODE_DEFAULT,
                                                  &smooth)))
    G.dc->SetTextRenderingParams(smooth.Get());
  G.dc->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
  return createTarget();
}

void dropDevice() {
  g_target.Reset();
  G.brush.Reset();
  G.dc.Reset();
  G.dev.Reset();
  g_visual.Reset();
  g_dtarget.Reset();
  g_dcomp.Reset();
  g_sc.Reset();
  G.d3dCtx.Reset();
  G.d3d.Reset();
}
}  // namespace

bool init(HWND hwnd) {
  g_hwnd = hwnd;
  return createDevice();
}
void shutdown() { dropDevice(); }

void requestResize(UINT w, UINT h) { g_pending = (std::min<UINT>(w, 0xFFFF) << 16) | std::min<UINT>(h, 0xFFFF); }

static ComPtr<ID2D1Layer> g_unused;
static int g_clipDepth = 0, g_layerDepth = 0;

bool begin() {
  if (!G.dc) {
    if (!createDevice()) return false;
    g_deviceGen++;
  }
  uint32_t p = g_pending.exchange(0);
  float sc = dpiScale();
  UINT w = p >> 16, h = p & 0xFFFF;
  if (p && w && h && (w != G.pw || h != G.ph || sc != G.scale)) {
    G.dc->SetTarget(nullptr);
    g_target.Reset();
    G.pw = w;
    G.ph = h;
    G.scale = sc;
    if (FAILED(g_sc->ResizeBuffers(2, w, h, DXGI_FORMAT_UNKNOWN, 0)) || !createTarget()) return false;
  } else if (sc != G.scale) {
    G.dc->SetTarget(nullptr);
    g_target.Reset();
    G.scale = sc;
    if (!createTarget()) return false;
  }
  G.frame++;
  G.dc->BeginDraw();
  G.dc->SetTransform(D2D1::Matrix3x2F::Identity());
  g_clipDepth = g_layerDepth = 0;
  return true;
}

namespace {
std::mutex g_capMu;
std::wstring g_capPath;
std::atomic<bool>* g_capDone = nullptr;

void captureBackBuffer(const std::wstring& path) {
  ComPtr<ID3D11Texture2D> back, staging;
  if (FAILED(g_sc->GetBuffer(0, IID_PPV_ARGS(&back)))) return;
  D3D11_TEXTURE2D_DESC d;
  back->GetDesc(&d);
  d.Usage = D3D11_USAGE_STAGING;
  d.BindFlags = 0;
  d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  d.MiscFlags = 0;
  if (FAILED(G.d3d->CreateTexture2D(&d, nullptr, &staging))) return;
  G.d3dCtx->CopyResource(staging.Get(), back.Get());
  D3D11_MAPPED_SUBRESOURCE m;
  if (FAILED(G.d3dCtx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m))) return;
  std::string out;
  BITMAPFILEHEADER fh{};
  BITMAPINFOHEADER ih{};
  ih.biSize = sizeof ih;
  ih.biWidth = static_cast<LONG>(d.Width);
  ih.biHeight = -static_cast<LONG>(d.Height);  // top-down
  ih.biPlanes = 1;
  ih.biBitCount = 32;
  ih.biCompression = BI_RGB;
  size_t rowBytes = static_cast<size_t>(d.Width) * 4;
  fh.bfType = 0x4D42;
  fh.bfOffBits = sizeof fh + sizeof ih;
  fh.bfSize = static_cast<DWORD>(fh.bfOffBits + rowBytes * d.Height);
  out.append(reinterpret_cast<const char*>(&fh), sizeof fh);
  out.append(reinterpret_cast<const char*>(&ih), sizeof ih);
  for (UINT y = 0; y < d.Height; y++) out.append(static_cast<const char*>(m.pData) + static_cast<size_t>(y) * m.RowPitch, rowBytes);
  G.d3dCtx->Unmap(staging.Get(), 0);
  HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (f == INVALID_HANDLE_VALUE) return;
  DWORD wrote = 0;
  WriteFile(f, out.data(), static_cast<DWORD>(out.size()), &wrote, nullptr);
  CloseHandle(f);
}
}  // namespace

void captureNextFrame(const std::wstring& path, std::atomic<bool>* done) {
  std::lock_guard<std::mutex> lk(g_capMu);
  g_capPath = path;
  g_capDone = done;
}

bool end() {
  while (g_layerDepth > 0) popOpacity();
  while (g_clipDepth > 0) popClip();
  HRESULT hr = G.dc->EndDraw();
  {
    std::lock_guard<std::mutex> lk(g_capMu);
    if (SUCCEEDED(hr) && !g_capPath.empty()) {
      captureBackBuffer(g_capPath);
      g_capPath.clear();
      if (g_capDone) *g_capDone = true;
      g_capDone = nullptr;
    }
  }
  if (SUCCEEDED(hr)) hr = g_sc->Present(1, 0);
  if (hr == D2DERR_RECREATE_TARGET || hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) {
    dropDevice();
    return false;
  }
  return true;
}

// ---- drawing -------------------------------------------------------------------------------
void clear(const Color& c) { G.dc->Clear(c); }
void fill(const R& r, const Color& c) {
  if (c.a <= 0) return;
  G.brush->SetColor(c);
  G.dc->FillRectangle(r.d2d(), G.brush.Get());
}
void rfill(const R& r, float rad, const Color& c) {
  if (c.a <= 0) return;
  G.brush->SetColor(c);
  G.dc->FillRoundedRectangle(D2D1::RoundedRect(r.d2d(), rad, rad), G.brush.Get());
}
void rstroke(const R& r, float rad, const Color& c, float w) {
  if (c.a <= 0) return;
  G.brush->SetColor(c);
  R i{r.x + w * 0.5f, r.y + w * 0.5f, r.w - w, r.h - w};
  G.dc->DrawRoundedRectangle(D2D1::RoundedRect(i.d2d(), rad, rad), G.brush.Get(), w);
}
void line(float x1, float y1, float x2, float y2, const Color& c, float w) {
  G.brush->SetColor(c);
  G.dc->DrawLine({x1, y1}, {x2, y2}, G.brush.Get(), w);
}
void circle(float cx, float cy, float rad, const Color& c) {
  G.brush->SetColor(c);
  G.dc->FillEllipse(D2D1::Ellipse({cx, cy}, rad, rad), G.brush.Get());
}
void ring(float cx, float cy, float rad, const Color& c, float w) {
  G.brush->SetColor(c);
  G.dc->DrawEllipse(D2D1::Ellipse({cx, cy}, rad, rad), G.brush.Get(), w);
}
void vgrad(const R& r, const Color& top, const Color& bottom) {
  D2D1_GRADIENT_STOP stops[2] = {{0, top}, {1, bottom}};
  ComPtr<ID2D1GradientStopCollection> sc;
  if (FAILED(G.dc->CreateGradientStopCollection(stops, 2, &sc))) return;
  ComPtr<ID2D1LinearGradientBrush> b;
  if (FAILED(G.dc->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties({r.x, r.y}, {r.x, r.b()}), sc.Get(), &b)))
    return;
  G.dc->FillRectangle(r.d2d(), b.Get());
}
void pushClip(const R& r) {
  G.dc->PushAxisAlignedClip(r.d2d(), D2D1_ANTIALIAS_MODE_ALIASED);
  g_clipDepth++;
}
void popClip() {
  if (g_clipDepth <= 0) return;
  G.dc->PopAxisAlignedClip();
  g_clipDepth--;
}
void pushOpacity(float o) {
  G.dc->PushLayer(D2D1::LayerParameters1(D2D1::InfiniteRect(), nullptr, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE,
                                         D2D1::IdentityMatrix(), std::clamp(o, 0.f, 1.f)),
                  nullptr);
  g_layerDepth++;
}
void popOpacity() {
  if (g_layerDepth <= 0) return;
  G.dc->PopLayer();
  g_layerDepth--;
}

// CR_PLACEHOLDERS=1: grey boxes instead of photos, for checking layout without looking at anyone's pictures.
static bool placeholders() {
  static bool on = GetEnvironmentVariableW(L"CR_PLACEHOLDERS", nullptr, 0) > 0;
  return on;
}
static bool placeholder(const R& r, float rad, float opacity) {
  if (!placeholders()) return false;
  if (rad > 0) rfill(r, rad, col(0x5A6478, opacity));
  else fill(r, col(0x5A6478, opacity));
  return true;
}

static void drawRegion(ID2D1Bitmap* bmp, D2D1_RECT_F src, const R& r, float rad, float opacity) {
  if (placeholder(r, rad, opacity)) return;
  D2D1_SIZE_F s = bmp->GetSize();
  float shrink = r.w * G.scale / ((src.right - src.left) * (bmp->GetPixelSize().width / std::max(1.f, s.width)));
  auto mode = shrink < 0.8f ? D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC : D2D1_INTERPOLATION_MODE_LINEAR;
  if (rad <= 0) {
    G.dc->DrawBitmap(bmp, r.d2d(), opacity, mode, &src);
    return;
  }
  ComPtr<ID2D1BitmapBrush1> b;
  auto bp = D2D1::BitmapBrushProperties1(D2D1_EXTEND_MODE_CLAMP, D2D1_EXTEND_MODE_CLAMP, mode);
  ComPtr<ID2D1Bitmap1> b1;
  ComPtr<ID2D1Bitmap> keep = bmp;
  if (FAILED(keep.As(&b1)) || FAILED(G.dc->CreateBitmapBrush(b1.Get(), bp, D2D1::BrushProperties(opacity), &b))) {
    G.dc->DrawBitmap(bmp, r.d2d(), opacity, mode, &src);
    return;
  }
  float sx = r.w / (src.right - src.left), sy = r.h / (src.bottom - src.top);
  b->SetTransform(D2D1::Matrix3x2F::Translation(-src.left, -src.top) * D2D1::Matrix3x2F::Scale(sx, sy) *
                  D2D1::Matrix3x2F::Translation(r.x, r.y));
  G.dc->FillRoundedRectangle(D2D1::RoundedRect(r.d2d(), rad, rad), b.Get());
}

void imageCover(ID2D1Bitmap* bmp, const R& r, float rad, float opacity) {
  if (!bmp || opacity <= 0 || r.w <= 0 || r.h <= 0) return;
  D2D1_SIZE_F s = bmp->GetSize();
  if (s.width <= 0 || s.height <= 0) return;
  // Crop the source to the destination's aspect ratio, centred.
  float ra = r.w / r.h, sa = s.width / s.height;
  D2D1_RECT_F src;
  if (sa > ra) {
    float w = s.height * ra;
    src = D2D1::RectF((s.width - w) / 2, 0, (s.width + w) / 2, s.height);
  } else {
    float h = s.width / ra;
    src = D2D1::RectF(0, (s.height - h) / 2, s.width, (s.height + h) / 2);
  }
  drawRegion(bmp, src, r, rad, opacity);
}

void imageRegion(ID2D1Bitmap* bmp, float sx, float sy, float sw, float sh, const R& r, float rad, float opacity) {
  if (!bmp || opacity <= 0 || r.w <= 0 || r.h <= 0 || sw <= 0 || sh <= 0) return;
  D2D1_SIZE_F s = bmp->GetSize();
  float x0 = std::clamp(sx, 0.f, 1.f), y0 = std::clamp(sy, 0.f, 1.f);
  float x1 = std::clamp(sx + sw, 0.f, 1.f), y1 = std::clamp(sy + sh, 0.f, 1.f);
  if (x1 <= x0 || y1 <= y0) return;
  drawRegion(bmp, D2D1::RectF(x0 * s.width, y0 * s.height, x1 * s.width, y1 * s.height), r, rad, opacity);
}

void image(ID2D1Bitmap* bmp, const R& dest, float opacity, bool smooth) {
  if (bmp && placeholder(dest, 0, opacity)) return;
  if (!bmp || opacity <= 0) return;
  D2D1_SIZE_U px = bmp->GetPixelSize();
  float shrink = dest.w * G.scale / std::max(1u, px.width);
  auto mode = !smooth ? D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR
                      : shrink < 0.8f ? D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC : D2D1_INTERPOLATION_MODE_LINEAR;
  G.dc->DrawBitmap(bmp, dest.d2d(), opacity, mode, nullptr);
}

void shadow(const R& r, float rad, float spread, float strength) {
  const int steps = 6;
  for (int i = steps; i >= 1; i--) {
    float t = float(i) / steps;
    float d = spread * t;
    rfill({r.x - d, r.y - d + spread * 0.35f, r.w + 2 * d, r.h + 2 * d}, rad + d, col(0x000000, strength * (1 - t) * 0.5f));
  }
}

// ---- text ------------------------------------------------------------------------------------
namespace {
struct TextEntry {
  ComPtr<IDWriteTextLayout> layout;
  float w = 0, h = 0;
  uint32_t used = 0;
};
std::unordered_map<std::wstring, TextEntry> g_text;
std::unordered_map<std::wstring, std::string> g_fitCache;

TextEntry& layoutOf(int font, const std::string& s) {
  std::wstring key;
  key.push_back(static_cast<wchar_t>(font + 1));
  key += cr::wide(s);
  auto it = g_text.find(key);
  if (it == g_text.end()) {
    if (g_text.size() > 6000) {
      for (auto i = g_text.begin(); i != g_text.end();)
        i = G.frame - i->second.used > 300 ? g_text.erase(i) : std::next(i);
    }
    TextEntry e;
    if (SUCCEEDED(G.dw->CreateTextLayout(key.c_str() + 1, static_cast<UINT32>(key.size() - 1), g_fonts[font].Get(),
                                         8192.f, 512.f, &e.layout))) {
      DWRITE_TEXT_METRICS m{};
      e.layout->GetMetrics(&m);
      e.w = m.widthIncludingTrailingWhitespace;
      e.h = m.height;
    }
    it = g_text.emplace(std::move(key), std::move(e)).first;
  }
  it->second.used = G.frame;
  return it->second;
}
}  // namespace

float text(float x, float y, int font, const Color& c, const std::string& s, int align) {
  if (s.empty()) return 0;
  TextEntry& e = layoutOf(font, s);
  if (!e.layout) return 0;
  if (align == 1) x -= e.w * 0.5f;
  else if (align == 2) x -= e.w;
  G.brush->SetColor(c);
  G.dc->DrawTextLayout({x, y}, e.layout.Get(), G.brush.Get(), D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
  return e.w;
}
float textW(int font, const std::string& s) { return s.empty() ? 0 : layoutOf(font, s).w; }
float lineH(int font) { return layoutOf(font, "Ag").h; }

const std::string& fit(int font, const std::string& s, float maxW) {
  if (textW(font, s) <= maxW) return s;
  std::wstring key;
  key.push_back(static_cast<wchar_t>(font + 1));
  key.push_back(static_cast<wchar_t>(std::clamp(static_cast<int>(maxW), 1, 60000)));
  key += cr::wide(s);
  auto it = g_fitCache.find(key);
  if (it != g_fitCache.end()) return it->second;
  if (g_fitCache.size() > 4000) g_fitCache.clear();
  std::wstring w = cr::wide(s);
  size_t lo = 0, hi = w.size();
  while (lo < hi) {
    size_t mid = (lo + hi + 1) / 2;
    if (textW(font, cr::utf8(w.substr(0, mid)) + "\xE2\x80\xA6") <= maxW) lo = mid; else hi = mid - 1;
  }
  std::wstring out = w.substr(0, lo);
  while (!out.empty() && out.back() == L' ') out.pop_back();
  return g_fitCache.emplace(std::move(key), lo ? cr::utf8(out) + "\xE2\x80\xA6" : std::string()).first->second;
}

float para(const R& r, int font, const Color& c, const std::string& s, bool draw) {
  if (s.empty()) return 0;
  std::wstring w = cr::wide(s);
  ComPtr<IDWriteTextLayout> l;
  if (FAILED(G.dw->CreateTextLayout(w.c_str(), static_cast<UINT32>(w.size()), g_fonts[font].Get(), std::max(1.f, r.w),
                                    10000.f, &l)))
    return 0;
  l->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
  DWRITE_TEXT_METRICS m{};
  l->GetMetrics(&m);
  if (draw) {
    G.brush->SetColor(c);
    G.dc->DrawTextLayout({r.x, r.y}, l.Get(), G.brush.Get());
  }
  return m.height;
}

void icon(float cx, float cy, wchar_t glyph, float size, const Color& c) {
  int key = static_cast<int>(size * 4);
  auto& f = g_iconFonts[key];
  if (!f) {
    G.dw->CreateTextFormat(g_iconFamily.c_str(), nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
                           DWRITE_FONT_STRETCH_NORMAL, size, L"en-us", &f);
    if (!f) return;
    f->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    f->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
  }
  G.brush->SetColor(c);
  wchar_t s[2] = {glyph, 0};
  float b = size * 1.5f;
  G.dc->DrawTextW(s, 1, f.Get(), D2D1::RectF(cx - b, cy - b, cx + b, cy + b), G.brush.Get());
}

// ---- input ------------------------------------------------------------------------------------
namespace {
std::mutex g_inMu;
struct Raw {
  float mx = -1e5f, my = -1e5f, wheel = 0;
  bool down = false;
  float downX = 0, downY = 0;
  bool pressed = false, moved = false;
  std::vector<Click> clicks;
  std::vector<int> keys;
  std::wstring chars;
} g_raw;
int g_top = 0, g_layer = 0;
LPCWSTR g_cursorWanted = IDC_ARROW;
std::string g_tip, g_tipShown;
double g_tipSince = 0;
float g_tipX = 0, g_tipY = 0;
}  // namespace

void onMouseMove(float x, float y) {
  std::lock_guard<std::mutex> lk(g_inMu);
  g_raw.mx = x;
  g_raw.my = y;
  g_raw.moved = true;
}
void onButton(int button, bool down, bool dbl, float x, float y) {
  std::lock_guard<std::mutex> lk(g_inMu);
  g_raw.mx = x;
  g_raw.my = y;
  bool shift = GetKeyState(VK_SHIFT) < 0, ctrl = GetKeyState(VK_CONTROL) < 0;
  if (button == 0) {
    if (down) {
      g_raw.down = true;
      g_raw.downX = x;
      g_raw.downY = y;
      g_raw.pressed = true;
      if (dbl) g_raw.clicks.push_back({x, y, x, y, 0, true, shift, ctrl});
    } else if (g_raw.down) {
      g_raw.down = false;
      g_raw.clicks.push_back({x, y, g_raw.downX, g_raw.downY, 0, false, shift, ctrl});
    }
  } else if (button == 1 && !down) {
    g_raw.clicks.push_back({x, y, x, y, 1, false, shift, ctrl});
  }
}
void onWheel(float n) {
  std::lock_guard<std::mutex> lk(g_inMu);
  g_raw.wheel += n;
}
void onKey(int vk) {
  std::lock_guard<std::mutex> lk(g_inMu);
  g_raw.keys.push_back(vk);
}
void onChar(wchar_t c) {
  std::lock_guard<std::mutex> lk(g_inMu);
  if (g_raw.chars.size() < 512) g_raw.chars += c;
}
void onLeave() {
  std::lock_guard<std::mutex> lk(g_inMu);
  if (!g_raw.down) g_raw.mx = g_raw.my = -1e5f;
  g_raw.moved = true;
}

static double g_now = 0, g_last = 0;
static float g_dt = 0;
static bool g_animating = false;

void takeInput() {
  std::lock_guard<std::mutex> lk(g_inMu);
  float s = G.scale > 0 ? G.scale : 1;
  in.mx = g_raw.mx / s;
  in.my = g_raw.my / s;
  in.down = g_raw.down;
  in.downX = g_raw.downX / s;
  in.downY = g_raw.downY / s;
  in.pressedNow = g_raw.pressed;
  in.moved = g_raw.moved;
  in.wheel = g_raw.wheel;
  in.clicks = std::move(g_raw.clicks);
  for (auto& c : in.clicks) { c.x /= s; c.y /= s; c.px /= s; c.py /= s; }
  in.keys = std::move(g_raw.keys);
  in.chars = std::move(g_raw.chars);
  in.shift = GetKeyState(VK_SHIFT) < 0;
  in.ctrl = GetKeyState(VK_CONTROL) < 0;
  in.alt = GetKeyState(VK_MENU) < 0;
  g_raw.clicks.clear();
  g_raw.keys.clear();
  g_raw.chars.clear();
  g_raw.wheel = 0;
  g_raw.pressed = false;
  g_raw.moved = false;
  g_now = cr::nowSec();
  g_dt = g_last ? static_cast<float>(std::clamp(g_now - g_last, 0.0, 0.1)) : 1 / 60.f;
  g_last = g_now;
  g_animating = false;
  g_tip.clear();
  g_cursorWanted = IDC_ARROW;
}
void cursor(LPCWSTR shape) { g_cursorWanted = shape; }
LPCWSTR cursorWanted() { return g_cursorWanted; }

void setTopLayer(int l) { g_top = l; }
void setLayer(int l) { g_layer = l; }
int layer() { return g_layer; }
bool active() { return g_layer >= g_top; }
bool hover(const R& r) { return active() && r.has(in.mx, in.my); }
bool clicked(const R& r, Click* out) {
  if (!active()) return false;
  for (auto it = in.clicks.begin(); it != in.clicks.end(); ++it) {
    if (it->button == 0 && !it->dbl && r.has(it->x, it->y) && r.has(it->px, it->py)) {
      if (out) *out = *it;
      in.clicks.erase(it);
      return true;
    }
  }
  return false;
}
bool rightClicked(const R& r, Click* out) {
  if (!active()) return false;
  for (auto it = in.clicks.begin(); it != in.clicks.end(); ++it) {
    if (it->button == 1 && r.has(it->x, it->y)) {
      if (out) *out = *it;
      in.clicks.erase(it);
      return true;
    }
  }
  return false;
}
bool dragging(const R& r) { return active() && in.down && r.has(in.downX, in.downY); }
bool keyPressed(int vk) {
  if (!active()) return false;
  for (auto it = in.keys.begin(); it != in.keys.end(); ++it)
    if (*it == vk) { in.keys.erase(it); return true; }
  return false;
}
bool anyClickOutside(const R& r) {
  for (auto& c : in.clicks)
    if (!r.has(c.x, c.y)) return true;
  return false;
}

// ---- animation ------------------------------------------------------------------------------------
static std::unordered_map<uint64_t, float> g_anim;
float anim(uint64_t id, float target, float rate, float eps) {
  auto it = g_anim.find(id);
  if (it == g_anim.end()) { g_anim[id] = target; return target; }
  float& v = it->second;
  float k = 1.f - std::exp(-rate * g_dt);
  v += (target - v) * k;
  if (std::fabs(target - v) <= eps) v = target;
  else g_animating = true;
  return v;
}
void animSet(uint64_t id, float value) { g_anim[id] = value; }
float dt() { return g_dt; }
double now() { return g_now; }
void keepAnimating() { g_animating = true; }
bool animating() { return g_animating; }
uint64_t hid(const char* s, uint64_t salt) { return cr::fnv64(s) ^ (salt * 0x9E3779B97F4A7C15ull); }
uint64_t hidp(const void* p, uint64_t salt) {
  return (reinterpret_cast<uint64_t>(p) * 0x9E3779B97F4A7C15ull) ^ (salt * 0xC2B2AE3D27D4EB4Full + 0x165667B1);
}

// ---- widgets -------------------------------------------------------------------------------------
bool button(const R& r, const std::string& label, int style, wchar_t glyph, bool enabled) {
  bool hov = enabled && hover(r);
  float h = anim(hid(label.c_str(), static_cast<uint64_t>(r.x * 7 + r.y * 13)), hov ? 1.f : 0.f, 20.f);
  Color bgc, ink, line;
  switch (style) {
    case B_PRIMARY:
      bgc = mix(col(pal::accent), col(0xFF9560), h);
      ink = col(0x1A0D05);
      line = col(0, 0);
      break;
    case B_DANGER:
      bgc = mix(col(pal::bad, 0.16f), col(pal::bad, 0.28f), h);
      ink = col(0xFFD5DA);
      line = col(pal::bad, 0.5f);
      break;
    case B_GHOST:
      bgc = col(0xFFFFFF, 0.07f * h);
      ink = mix(col(pal::ink2), col(pal::ink), h);
      line = col(0, 0);
      break;
    default:
      bgc = mix(col(pal::surface2), col(pal::surface3), h);
      ink = col(pal::ink);
      line = col(0xFFFFFF, 0.06f + 0.05f * h);
  }
  if (!enabled) { ink = alpha(ink, 0.4f); bgc = alpha(bgc, 0.5f); }
  rfill(r, 6, bgc);
  if (line.a > 0) rstroke(r, 6, line);
  float tw = textW(style == B_PRIMARY ? F_BOLD : F_BODY, label);
  float gw = glyph ? 16.f + (label.empty() ? 0 : 8.f) : 0;
  float x = r.cx() - (tw + gw) / 2;
  if (glyph) icon(x + 8, r.cy(), glyph, 14, ink);
  text(x + gw, r.cy() - lineH(F_BODY) / 2, style == B_PRIMARY ? F_BOLD : F_BODY, ink, label);
  if (hov && enabled) cursor(IDC_HAND);
  return enabled && clicked(r);
}

bool iconButton(const R& r, wchar_t glyph, const std::string& tip, bool on, float size) {
  bool hov = hover(r);
  float h = anim(hid("iconbtn", static_cast<uint64_t>(r.x * 31 + r.y * 17 + glyph)), hov ? 1.f : 0.f, 20.f);
  if (on) rfill(r, 6, col(pal::accent, 0.16f + 0.06f * h));
  else rfill(r, 6, col(0xFFFFFF, 0.08f * h));
  icon(r.cx(), r.cy(), glyph, size, on ? col(pal::accent) : mix(col(pal::ink2), col(pal::ink), h));
  if (hov && !tip.empty()) tooltip(tip);
  return clicked(r);
}

int segmented(const R& r, const std::vector<std::string>& items, int cur) {
  rfill(r, 7, col(0x000000, 0.25f));
  rstroke(r, 7, col(0xFFFFFF, 0.06f));
  int n = static_cast<int>(items.size());
  float w = r.w / n;
  uint64_t id = hid(items.empty() ? "" : items[0].c_str(), static_cast<uint64_t>(r.x + r.y * 3));
  float pos = anim(id, static_cast<float>(cur), 18.f);
  rfill({r.x + 2 + pos * w, r.y + 2, w - 4, r.h - 4}, 5, col(pal::surface3));
  int hit = -1;
  for (int i = 0; i < n; i++) {
    R c{r.x + i * w, r.y, w, r.h};
    bool hv = hover(c);
    text(c.cx(), c.cy() - lineH(F_SUB) / 2, F_SUB, i == cur ? col(pal::ink) : hv ? col(pal::ink) : col(pal::ink2), items[i], 1);
    if (clicked(c)) hit = i;
  }
  return hit;
}

bool checkbox(const R& r, const std::string& label, bool& v) {
  bool hov = hover(r);
  R box{r.x, r.cy() - 9, 18, 18};
  float t = anim(hidp(&v), v ? 1.f : 0.f, 22.f);
  rfill(box, 4, mix(col(0xFFFFFF, hov ? 0.10f : 0.06f), col(pal::accent), t));
  if (t < 0.5f) rstroke(box, 4, col(0xFFFFFF, 0.25f));
  if (t > 0.05f) icon(box.cx(), box.cy(), ic::check, 12, col(0x1A0D05, t));
  text(r.x + 28, r.cy() - lineH(F_BODY) / 2, F_BODY, col(pal::ink), label);
  if (clicked(r)) { v = !v; return true; }
  return false;
}

bool radio(const R& r, const std::string& label, bool on) {
  bool hov = hover(r);
  float cx = r.x + 9, cy = r.cy();
  ring(cx, cy, 8.5f, on ? col(pal::accent) : col(0xFFFFFF, hov ? 0.45f : 0.3f), 1.5f);
  float t = anim(hid(label.c_str(), static_cast<uint64_t>(r.y)), on ? 1.f : 0.f, 22.f);
  if (t > 0.01f) circle(cx, cy, 4.5f * t, col(pal::accent));
  text(r.x + 28, cy - lineH(F_BODY) / 2, F_BODY, col(pal::ink), label);
  return clicked(r);
}

void spinner(float cx, float cy, float rad, const Color& c) {
  keepAnimating();
  double t = now();
  ring(cx, cy, rad, alpha(c, 0.18f), 2.f);
  float a0 = static_cast<float>(fmod(t * 5.2, 6.2831853));
  ComPtr<ID2D1PathGeometry> g;
  G.factory->CreatePathGeometry(&g);
  ComPtr<ID2D1GeometrySink> s;
  if (!g || FAILED(g->Open(&s))) return;
  float a1 = a0 + 1.7f;
  s->BeginFigure({cx + rad * cosf(a0), cy + rad * sinf(a0)}, D2D1_FIGURE_BEGIN_HOLLOW);
  s->AddArc(D2D1::ArcSegment({cx + rad * cosf(a1), cy + rad * sinf(a1)}, {rad, rad}, 0, D2D1_SWEEP_DIRECTION_CLOCKWISE,
                             D2D1_ARC_SIZE_SMALL));
  s->EndFigure(D2D1_FIGURE_END_OPEN);
  s->Close();
  G.brush->SetColor(c);
  G.dc->DrawGeometry(g.Get(), G.brush.Get(), 2.f);
}

void progressBar(const R& r, float frac, const Color& c) {
  rfill(r, r.h / 2, col(0xFFFFFF, 0.08f));
  if (frac < 0) {
    // indeterminate: a sliding segment
    keepAnimating();
    float t = static_cast<float>(fmod(now() * 0.7, 1.0));
    float w = r.w * 0.3f, x = r.x + (r.w + w) * t - w;
    pushClip(r);
    rfill({x, r.y, w, r.h}, r.h / 2, c);
    popClip();
    return;
  }
  frac = std::clamp(frac, 0.f, 1.f);
  if (frac > 0) rfill({r.x, r.y, std::max(r.h, r.w * frac), r.h}, r.h / 2, c);
}

void tooltip(const std::string& s) {
  if (s != g_tipShown) {
    g_tipShown = s;
    g_tipSince = now();
    g_tipX = in.mx;
    g_tipY = in.my;
  }
  g_tip = s;
}
void drawTooltip() {
  if (g_tip.empty()) { g_tipShown.clear(); return; }
  if (now() - g_tipSince < 0.45) { keepAnimating(); return; }
  float a = anim(hid("tooltip-fade"), 1.f, 14.f);
  float w = textW(F_SMALL, g_tip) + 16, h = 26;
  float x = std::clamp(g_tipX + 12, 4.f, G.W - w - 4), y = g_tipY + 22;
  if (y + h > G.H - 4) y = g_tipY - h - 8;
  R r{x, y, w, h};
  shadow(r, 6, 8, 0.5f * a);
  rfill(r, 6, col(0x22283A, 0.98f * a));
  rstroke(r, 6, col(0xFFFFFF, 0.08f * a));
  text(x + 8, y + (h - lineH(F_SMALL)) / 2, F_SMALL, col(pal::ink, a), g_tip);
}

// ---- text field ----------------------------------------------------------------------------------------
bool textField(TextField& f, const R& r, const std::string& placeholder, wchar_t glyph) {
  bool changed = false;
  bool hov = hover(r);
  if (hov) cursor(IDC_IBEAM);
  Click c;
  float padL = glyph ? 34.f : 12.f;
  if (clicked(r, &c)) {
    if (!f.focused) f.all = false;
    f.focused = true;
    f.blink = now();
    // place the caret
    std::wstring shown = f.password ? std::wstring(f.w.size(), L'\x2022') : f.w;
    float want = c.x - (r.x + padL), best = 1e9f;
    for (size_t i = 0; i <= shown.size(); i++) {
      float d = std::fabs(textW(F_BODY, cr::utf8(shown.substr(0, i))) - want);
      if (d < best) { best = d; f.caret = i; }
    }
    f.all = false;
  } else if (f.focused && active() && anyClickOutside(r) && !in.clicks.empty()) {
    f.focused = false;
  }
  if (f.focused && active()) {
    for (auto it = in.keys.begin(); it != in.keys.end();) {
      int k = *it;
      bool used = true;
      if (k == VK_BACK) {
        if (f.all) { f.w.clear(); f.caret = 0; changed = true; }
        else if (f.caret > 0) {
          if (in.ctrl) {
            size_t p = f.caret;
            while (p > 0 && f.w[p - 1] == L' ') p--;
            while (p > 0 && f.w[p - 1] != L' ') p--;
            f.w.erase(p, f.caret - p);
            f.caret = p;
          } else {
            f.w.erase(--f.caret, 1);
          }
          changed = true;
        }
      } else if (k == VK_DELETE) {
        if (f.all) { f.w.clear(); f.caret = 0; changed = true; }
        else if (f.caret < f.w.size()) { f.w.erase(f.caret, 1); changed = true; }
      } else if (k == VK_LEFT) {
        if (f.all) f.caret = 0; else if (f.caret > 0) f.caret--;
      } else if (k == VK_RIGHT) {
        if (f.all) f.caret = f.w.size(); else if (f.caret < f.w.size()) f.caret++;
      } else if (k == VK_HOME) {
        f.caret = 0;
      } else if (k == VK_END) {
        f.caret = f.w.size();
      } else {
        used = false;
      }
      if (used) { f.all = false; f.blink = now(); it = in.keys.erase(it); } else ++it;
    }
    for (wchar_t ch : in.chars) {
      if (ch == 1) { f.all = !f.w.empty(); continue; }  // Ctrl+A
      if (ch == 0x16) {                                  // Ctrl+V
        if (OpenClipboard(nullptr)) {
          if (HANDLE d = GetClipboardData(CF_UNICODETEXT)) {
            if (auto* p = static_cast<const wchar_t*>(GlobalLock(d))) {
              std::wstring add;
              for (; *p && add.size() < 300; p++) if (*p >= 32) add += *p;
              if (f.all) { f.w.clear(); f.caret = 0; f.all = false; }
              f.w.insert(f.caret, add);
              f.caret += add.size();
              changed = true;
              GlobalUnlock(d);
            }
          }
          CloseClipboard();
        }
        continue;
      }
      if (ch < 32 || ch == 127) continue;
      if (f.all) { f.w.clear(); f.caret = 0; f.all = false; }
      if (f.w.size() < 300) { f.w.insert(f.caret++, 1, ch); changed = true; }
      f.blink = now();
    }
    in.chars.clear();
  }
  float fo = anim(hidp(&f), f.focused ? 1.f : 0.f, 20.f);
  rfill(r, 7, mix(col(0x000000, hov ? 0.32f : 0.25f), col(0x000000, 0.4f), fo));
  rstroke(r, 7, mix(col(0xFFFFFF, 0.08f), col(pal::accent, 0.85f), fo), 1.f + fo * 0.5f);
  if (glyph) icon(r.x + 18, r.cy(), glyph, 13, col(pal::ink3));
  float ty = r.cy() - lineH(F_BODY) / 2;
  pushClip({r.x + padL - 2, r.y, r.w - padL - 6, r.h});
  std::wstring shown = f.password ? std::wstring(f.w.size(), L'\x2022') : f.w;
  std::string s8 = cr::utf8(shown);
  if (shown.empty()) {
    text(r.x + padL, ty, F_BODY, col(pal::ink3), placeholder);
  } else {
    if (f.all && f.focused) fill({r.x + padL - 1, r.y + 6, textW(F_BODY, s8) + 2, r.h - 12}, col(pal::accent, 0.35f));
    text(r.x + padL, ty, F_BODY, col(pal::ink), s8);
  }
  if (f.focused && !f.all) {
    double ph = fmod(now() - f.blink, 1.1);
    if (ph < 0.6) {
      float cx = r.x + padL + textW(F_BODY, cr::utf8(shown.substr(0, f.caret)));
      fill({cx, r.y + 8, 1.2f, r.h - 16}, col(pal::ink));
    }
    keepAnimating();
  }
  popClip();
  return changed;
}

// ---- menu --------------------------------------------------------------------------------------------
int menu(const R& anchor, const std::vector<std::string>& items, int checked, float width) {
  float ih = 32, pad = 5;
  float h = items.size() * ih + pad * 2;
  float x = std::clamp(anchor.x, 6.f, G.W - width - 6), y = anchor.b() + 4;
  if (y + h > G.H - 6) y = std::max(6.f, anchor.y - h - 4);
  float t = anim(hid("menu-open", static_cast<uint64_t>(anchor.x * 3 + anchor.y)), 1.f, 24.f);
  R box{x, y - (1 - t) * 6, width, h};
  pushOpacity(t);
  shadow(box, 8, 14, 0.7f);
  rfill(box, 8, col(0x1F2433, 0.985f));
  rstroke(box, 8, col(0xFFFFFF, 0.09f));
  int hit = -1;
  for (size_t i = 0; i < items.size(); i++) {
    R row{box.x + pad, box.y + pad + i * ih, box.w - pad * 2, ih};
    bool hv = hover(row);
    if (hv) rfill(row, 5, col(0xFFFFFF, 0.08f));
    if (static_cast<int>(i) == checked) icon(row.x + 14, row.cy(), ic::check, 11, col(pal::accent));
    text(row.x + 30, row.cy() - lineH(F_BODY) / 2, F_BODY, col(pal::ink), items[i]);
    if (clicked(row)) hit = static_cast<int>(i);
  }
  popOpacity();
  if (hit >= 0) return hit;
  if (keyPressed(VK_ESCAPE)) return -2;
  if (active()) {
    for (auto it = in.clicks.begin(); it != in.clicks.end(); ++it)
      if (!box.has(it->x, it->y)) { in.clicks.erase(it); return -2; }
  }
  return -1;
}

}  // namespace ui
