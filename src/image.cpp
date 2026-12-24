#include "image.h"

#include "newest.h"

#include <shlobj.h>
#include <shlwapi.h>
#include <shobjidl.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <cmath>

using Microsoft::WRL::ComPtr;

namespace cr {

static IWICImagingFactory* wic() {
  // One factory per thread: WIC factories are free-threaded, but creating one is cheap
  // and this avoids any question of apartment.
  thread_local ComPtr<IWICImagingFactory> f;
  if (!f)
    newest<IWICImagingFactory3, IWICImagingFactory2>(f, [](REFIID id, void** p) {
      return CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, id, p);
    });
  return f.Get();
}

bool needsExifRotation(const std::string& ext) {
  return !(ext == "HEIC" || ext == "HEIF" || ext == "AVIF" || ext == "HIF");
}

static WICBitmapTransformOptions transformFor(int o) {
  switch (o) {
    case 2: return WICBitmapTransformFlipHorizontal;
    case 3: return WICBitmapTransformRotate180;
    case 4: return WICBitmapTransformFlipVertical;
    case 5: return static_cast<WICBitmapTransformOptions>(WICBitmapTransformRotate90 | WICBitmapTransformFlipHorizontal);
    case 6: return WICBitmapTransformRotate90;
    case 7: return static_cast<WICBitmapTransformOptions>(WICBitmapTransformRotate270 | WICBitmapTransformFlipHorizontal);
    case 8: return WICBitmapTransformRotate270;
    default: return WICBitmapTransformRotate0;
  }
}

static bool fromFrame(IWICBitmapFrameDecode* frame, const DecodeOpts& o, Pixels& out, int* fullW, int* fullH) {
  IWICImagingFactory* f = wic();
  UINT w = 0, h = 0;
  if (FAILED(frame->GetSize(&w, &h)) || !w || !h) return false;
  ComPtr<IWICBitmapSource> src = frame;
  bool swap = o.orientation >= 5 && o.orientation <= 8;
  if (fullW) *fullW = static_cast<int>(swap ? h : w);
  if (fullH) *fullH = static_cast<int>(swap ? w : h);

  double scale = 1;
  UINT se = std::min(w, h), le = std::max(w, h);
  if (o.shortEdge > 0 && se > static_cast<UINT>(o.shortEdge)) scale = std::min(scale, double(o.shortEdge) / se);
  if (o.longEdge > 0 && le > static_cast<UINT>(o.longEdge)) scale = std::min(scale, double(o.longEdge) / le);
  if (scale < 1) {
    UINT sw = std::max(1u, static_cast<UINT>(std::lround(w * scale)));
    UINT sh = std::max(1u, static_cast<UINT>(std::lround(h * scale)));
    ComPtr<IWICBitmapScaler> sc;
    if (FAILED(f->CreateBitmapScaler(&sc)) ||
        FAILED(sc->Initialize(src.Get(), sw, sh, WICBitmapInterpolationModeHighQualityCubic)))
      return false;
    src = sc;
    w = sw;
    h = sh;
  }
  ComPtr<IWICFormatConverter> cv;
  if (FAILED(f->CreateFormatConverter(&cv)) ||
      FAILED(cv->Initialize(src.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0,
                            WICBitmapPaletteTypeCustom)))
    return false;
  src = cv;
  if (o.orientation > 1 && o.orientation <= 8) {
    ComPtr<IWICBitmapFlipRotator> rot;
    if (SUCCEEDED(f->CreateBitmapFlipRotator(&rot)) &&
        SUCCEEDED(rot->Initialize(src.Get(), transformFor(o.orientation)))) {
      src = rot;
      if (swap) std::swap(w, h);
    }
  }
  out.w = static_cast<int>(w);
  out.h = static_cast<int>(h);
  out.px.resize(size_t(w) * h * 4);
  if (FAILED(src->CopyPixels(nullptr, w * 4, static_cast<UINT>(out.px.size()), out.px.data()))) {
    out = {};
    return false;
  }
  return true;
}

bool decodeImage(const uint8_t* data, size_t size, const DecodeOpts& o, Pixels& out, int* fullW, int* fullH) {
  IWICImagingFactory* f = wic();
  if (!f || !size) return false;
  ComPtr<IStream> s;
  s.Attach(SHCreateMemStream(data, static_cast<UINT>(size)));
  if (!s) return false;
  ComPtr<IWICBitmapDecoder> dec;
  if (FAILED(f->CreateDecoderFromStream(s.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &dec))) return false;
  ComPtr<IWICBitmapFrameDecode> frame;
  if (FAILED(dec->GetFrame(0, &frame))) return false;
  return fromFrame(frame.Get(), o, out, fullW, fullH);
}

bool decodeImageFile(const std::wstring& path, const DecodeOpts& o, Pixels& out, int* fullW, int* fullH) {
  IWICImagingFactory* f = wic();
  if (!f) return false;
  ComPtr<IWICBitmapDecoder> dec;
  if (FAILED(f->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec)))
    return false;
  ComPtr<IWICBitmapFrameDecode> frame;
  if (FAILED(dec->GetFrame(0, &frame))) return false;
  return fromFrame(frame.Get(), o, out, fullW, fullH);
}

bool encodeJpeg(const Pixels& p, float quality, Bytes& out) {
  IWICImagingFactory* f = wic();
  if (!f || p.empty()) return false;
  ComPtr<IStream> s;
  s.Attach(SHCreateMemStream(nullptr, 0));
  ComPtr<IWICBitmapEncoder> enc;
  if (FAILED(f->CreateEncoder(GUID_ContainerFormatJpeg, nullptr, &enc)) ||
      FAILED(enc->Initialize(s.Get(), WICBitmapEncoderNoCache)))
    return false;
  ComPtr<IWICBitmapFrameEncode> frame;
  ComPtr<IPropertyBag2> props;
  if (FAILED(enc->CreateNewFrame(&frame, &props))) return false;
  PROPBAG2 opt{};
  opt.pstrName = const_cast<LPOLESTR>(L"ImageQuality");
  VARIANT v;
  VariantInit(&v);
  v.vt = VT_R4;
  v.fltVal = quality;
  props->Write(1, &opt, &v);
  if (FAILED(frame->Initialize(props.Get()))) return false;
  frame->SetSize(p.w, p.h);
  // JPEG has no alpha: hand WIC opaque BGR via a converter from our PBGRA.
  ComPtr<IWICBitmap> bmp;
  if (FAILED(f->CreateBitmapFromMemory(p.w, p.h, GUID_WICPixelFormat32bppPBGRA, p.w * 4,
                                       static_cast<UINT>(p.px.size()), const_cast<BYTE*>(p.px.data()), &bmp)))
    return false;
  ComPtr<IWICFormatConverter> cv;
  if (FAILED(f->CreateFormatConverter(&cv)) ||
      FAILED(cv->Initialize(bmp.Get(), GUID_WICPixelFormat24bppBGR, WICBitmapDitherTypeNone, nullptr, 0,
                            WICBitmapPaletteTypeCustom)))
    return false;
  WICPixelFormatGUID fmtId = GUID_WICPixelFormat24bppBGR;
  frame->SetPixelFormat(&fmtId);
  if (FAILED(frame->WriteSource(cv.Get(), nullptr)) || FAILED(frame->Commit()) || FAILED(enc->Commit())) return false;
  STATSTG st{};
  s->Stat(&st, STATFLAG_NONAME);
  out.resize(static_cast<size_t>(st.cbSize.QuadPart));
  LARGE_INTEGER zero{};
  s->Seek(zero, STREAM_SEEK_SET, nullptr);
  ULONG got = 0;
  return SUCCEEDED(s->Read(out.data(), static_cast<ULONG>(out.size()), &got)) && got == out.size();
}

bool shellThumbnail(const std::wstring& path, int size, Pixels& out) {
  ComPtr<IShellItemImageFactory> fac;
  if (FAILED(SHCreateItemFromParsingName(path.c_str(), nullptr, IID_PPV_ARGS(&fac)))) return false;
  HBITMAP hb = nullptr;
  if (FAILED(fac->GetImage({size, size}, SIIGBF_THUMBNAILONLY | SIIGBF_BIGGERSIZEOK, &hb)) || !hb) return false;
  BITMAP bm{};
  GetObjectW(hb, sizeof bm, &bm);
  bool ok = false;
  if (bm.bmWidth > 0 && bm.bmHeight != 0) {
    int w = bm.bmWidth, h = std::abs(bm.bmHeight);
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof bi.bmiHeader;
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    out.w = w;
    out.h = h;
    out.px.resize(size_t(w) * h * 4);
    HDC dc = GetDC(nullptr);
    ok = GetDIBits(dc, hb, 0, h, out.px.data(), &bi, DIB_RGB_COLORS) == h;
    ReleaseDC(nullptr, dc);
    // Shell thumbnails of videos come without alpha; make them opaque.
    bool anyAlpha = false;
    for (size_t i = 3; i < out.px.size(); i += 4)
      if (out.px[i]) { anyAlpha = true; break; }
    if (!anyAlpha)
      for (size_t i = 3; i < out.px.size(); i += 4) out.px[i] = 255;
  }
  DeleteObject(hb);
  if (!ok) out = {};
  return ok;
}

Pixels scaled(const Pixels& p, int shortEdge) {
  int se = std::min(p.w, p.h);
  if (se <= shortEdge || p.empty()) return p;
  IWICImagingFactory* f = wic();
  ComPtr<IWICBitmap> bmp;
  if (!f || FAILED(f->CreateBitmapFromMemory(p.w, p.h, GUID_WICPixelFormat32bppPBGRA, p.w * 4,
                                             static_cast<UINT>(p.px.size()), const_cast<BYTE*>(p.px.data()), &bmp)))
    return p;
  double s = double(shortEdge) / se;
  UINT w = std::max(1, static_cast<int>(std::lround(p.w * s))), h = std::max(1, static_cast<int>(std::lround(p.h * s)));
  ComPtr<IWICBitmapScaler> sc;
  if (FAILED(f->CreateBitmapScaler(&sc)) ||
      FAILED(sc->Initialize(bmp.Get(), w, h, WICBitmapInterpolationModeHighQualityCubic)))
    return p;
  Pixels o;
  o.w = static_cast<int>(w);
  o.h = static_cast<int>(h);
  o.px.resize(size_t(w) * h * 4);
  if (FAILED(sc->CopyPixels(nullptr, w * 4, static_cast<UINT>(o.px.size()), o.px.data()))) return p;
  return o;
}

}  // namespace cr
