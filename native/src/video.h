#pragma once
// Video through Media Foundation's Media Engine, rendered into a D3D texture that Direct2D
// draws, so it composes with the rest of the UI. HEVC needs the Store's HEVC extension.
#include "ui.h"

#include <mfmediaengine.h>

class VideoPlayer {
 public:
  ~VideoPlayer() { close(); }
  bool open(const std::wstring& path, bool loop, bool muted);
  void close();
  bool isOpen() const { return engine_ != nullptr; }
  /** The newest frame (updated when the engine has one); null before the first. */
  ID2D1Bitmap* frame();
  void play();
  void pause();
  bool paused() const;
  void toggle() { paused() ? play() : pause(); }
  void seek(double seconds);
  double position() const;
  double duration() const;
  void setMuted(bool m);
  bool muted() const;
  bool ended() const;
  bool failed() const { return error_; }
  int width() const { return w_; }
  int height() const { return h_; }
  /** Clockwise rotation the file asks for (0, 90, 180, 270). */
  int rotation() const { return rotation_; }

 private:
  class Notify;
  Microsoft::WRL::ComPtr<IMFMediaEngine> engine_;
  Microsoft::WRL::ComPtr<IMFDXGIDeviceManager> mgr_;
  Microsoft::WRL::ComPtr<ID3D11Texture2D> tex_;
  Microsoft::WRL::ComPtr<ID2D1Bitmap1> bmp_;
  Notify* notify_ = nullptr;
  int w_ = 0, h_ = 0, rotation_ = 0;
  bool error_ = false;
  uint32_t gen_ = 0;
};

/** Once per process. */
void videoStartup();
