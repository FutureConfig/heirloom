#pragma once
// Decoding and encoding through WIC (and the shell for video thumbnails). HEIC needs the
// HEIF and HEVC extensions from the Store, as the Photos app does.
#include "util.h"

namespace cr {

/** Premultiplied BGRA, tightly packed. */
struct Pixels {
  int w = 0, h = 0;
  std::vector<uint8_t> px;
  bool empty() const { return w <= 0 || h <= 0 || px.empty(); }
  size_t bytes() const { return px.size(); }
};

struct DecodeOpts {
  int shortEdge = 0;     // scale so the short edge is at most this (0 = no limit)
  int longEdge = 0;      // and the long edge at most this (0 = no limit)
  int orientation = 1;   // EXIF orientation to apply (1 = none)
};

/** True when WIC's decoder for this format does not rotate by itself (HEIF does, from irot). */
bool needsExifRotation(const std::string& ext);

bool decodeImage(const uint8_t* data, size_t size, const DecodeOpts& o, Pixels& out, int* fullW = nullptr,
                 int* fullH = nullptr);
bool decodeImageFile(const std::wstring& path, const DecodeOpts& o, Pixels& out, int* fullW = nullptr,
                     int* fullH = nullptr);
bool encodeJpeg(const Pixels& p, float quality, Bytes& out);
/** The shell's thumbnail for a local file (videos), at most `size` on the long edge. */
bool shellThumbnail(const std::wstring& path, int size, Pixels& out);
/** Shrink so the short edge is at most `edge`, high quality. */
Pixels scaled(const Pixels& p, int shortEdge);

}  // namespace cr
