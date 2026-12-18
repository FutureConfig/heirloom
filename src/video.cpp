#include "video.h"

#include <mfapi.h>

using Microsoft::WRL::ComPtr;

extern void (*g_videoWake)();
void (*g_videoWake)() = nullptr;

void videoStartup() { MFStartup(MF_VERSION); }

class VideoPlayer::Notify : public IMFMediaEngineNotify {
 public:
  std::atomic<bool> error{false}, ended{false}, loaded{false};
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID r, void** p) override {
    if (r == IID_IUnknown || r == __uuidof(IMFMediaEngineNotify)) {
      *p = static_cast<IMFMediaEngineNotify*>(this);
      AddRef();
      return S_OK;
    }
    *p = nullptr;
    return E_NOINTERFACE;
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
  ULONG STDMETHODCALLTYPE Release() override {
    ULONG r = --refs_;
    if (!r) delete this;
    return r;
  }
  HRESULT STDMETHODCALLTYPE EventNotify(DWORD event, DWORD_PTR, DWORD) override {
    switch (event) {
      case MF_MEDIA_ENGINE_EVENT_ERROR: error = true; break;
      case MF_MEDIA_ENGINE_EVENT_ENDED: ended = true; break;
      case MF_MEDIA_ENGINE_EVENT_LOADEDMETADATA: loaded = true; break;
      case MF_MEDIA_ENGINE_EVENT_PLAYING: ended = false; break;
    }
    if (g_videoWake) g_videoWake();
    return S_OK;
  }

 private:
  std::atomic<ULONG> refs_{1};
};

bool VideoPlayer::open(const std::wstring& path, bool loop, bool muted) {
  close();
  error_ = false;
  if (!ui::G.d3d) return false;
  UINT token = 0;
  if (FAILED(MFCreateDXGIDeviceManager(&token, &mgr_)) || FAILED(mgr_->ResetDevice(ui::G.d3d.Get(), token))) return false;
  ComPtr<IMFAttributes> attr;
  MFCreateAttributes(&attr, 3);
  notify_ = new Notify();
  attr->SetUnknown(MF_MEDIA_ENGINE_DXGI_MANAGER, mgr_.Get());
  attr->SetUnknown(MF_MEDIA_ENGINE_CALLBACK, notify_);
  attr->SetUINT32(MF_MEDIA_ENGINE_VIDEO_OUTPUT_FORMAT, DXGI_FORMAT_B8G8R8A8_UNORM);
  ComPtr<IMFMediaEngineClassFactory> f;
  if (FAILED(CoCreateInstance(CLSID_MFMediaEngineClassFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f))) ||
      FAILED(f->CreateInstance(0, attr.Get(), &engine_))) {
    close();
    error_ = true;
    return false;
  }
  engine_->SetLoop(loop);
  engine_->SetMuted(muted);
  engine_->SetAutoPlay(TRUE);
  BSTR url = SysAllocString(path.c_str());
  HRESULT hr = engine_->SetSource(url);
  SysFreeString(url);
  if (FAILED(hr)) {
    close();
    error_ = true;
    return false;
  }
  engine_->Play();
  return true;
}

void VideoPlayer::close() {
  if (engine_) {
    engine_->Shutdown();
    engine_.Reset();
  }
  if (notify_) {
    notify_->Release();
    notify_ = nullptr;
  }
  bmp_.Reset();
  tex_.Reset();
  mgr_.Reset();
  w_ = h_ = 0;
  rotation_ = 0;
}

ID2D1Bitmap* VideoPlayer::frame() {
  if (!engine_) return nullptr;
  if (notify_ && notify_->error) error_ = true;
  if (gen_ != ui::g_deviceGen) {
    bmp_.Reset();
    tex_.Reset();
    gen_ = ui::g_deviceGen;
  }
  LONGLONG pts;
  if (engine_->OnVideoStreamTick(&pts) == S_OK) {
    DWORD w = 0, h = 0;
    engine_->GetNativeVideoSize(&w, &h);
    if (w && h && (!tex_ || static_cast<int>(w) != w_ || static_cast<int>(h) != h_)) {
      bmp_.Reset();
      tex_.Reset();
      D3D11_TEXTURE2D_DESC d{};
      d.Width = w;
      d.Height = h;
      d.MipLevels = 1;
      d.ArraySize = 1;
      d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
      d.SampleDesc.Count = 1;
      d.Usage = D3D11_USAGE_DEFAULT;
      d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
      if (FAILED(ui::G.d3d->CreateTexture2D(&d, nullptr, &tex_))) return nullptr;
      ComPtr<IDXGISurface> surf;
      tex_.As(&surf);
      auto bp = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_NONE,
                                        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
      if (FAILED(ui::G.dc->CreateBitmapFromDxgiSurface(surf.Get(), &bp, &bmp_))) {
        tex_.Reset();
        return nullptr;
      }
      w_ = static_cast<int>(w);
      h_ = static_cast<int>(h);
      ComPtr<IMFMediaEngineEx> ex;
      if (SUCCEEDED(engine_.As(&ex))) {
        // The first video stream's rotation, when the source reports it.
        DWORD streams = 0;
        ex->GetNumberOfStreams(&streams);
        for (DWORD i = 0; i < streams; i++) {
          PROPVARIANT v;
          PropVariantInit(&v);
          if (SUCCEEDED(ex->GetStreamAttribute(i, MF_MT_VIDEO_ROTATION, &v)) && v.vt == VT_UI4) {
            rotation_ = static_cast<int>(v.ulVal);
            PropVariantClear(&v);
            break;
          }
          PropVariantClear(&v);
        }
      }
    }
    if (tex_) {
      RECT dst{0, 0, w_, h_};
      MFARGB border{0, 0, 0, 255};
      engine_->TransferVideoFrame(tex_.Get(), nullptr, &dst, &border);
    }
  }
  return bmp_.Get();
}

void VideoPlayer::play() {
  if (!engine_) return;
  if (ended()) engine_->SetCurrentTime(0);
  engine_->Play();
}
void VideoPlayer::pause() {
  if (engine_) engine_->Pause();
}
bool VideoPlayer::paused() const { return !engine_ || engine_->IsPaused(); }
void VideoPlayer::seek(double s) {
  if (engine_) engine_->SetCurrentTime(s);
}
double VideoPlayer::position() const { return engine_ ? engine_->GetCurrentTime() : 0; }
double VideoPlayer::duration() const {
  if (!engine_) return 0;
  double d = engine_->GetDuration();
  return d != d || d > 1e9 ? 0 : d;
}
void VideoPlayer::setMuted(bool m) {
  if (engine_) engine_->SetMuted(m);
}
bool VideoPlayer::muted() const { return engine_ && engine_->GetMuted(); }
bool VideoPlayer::ended() const { return engine_ && engine_->IsEnded(); }
