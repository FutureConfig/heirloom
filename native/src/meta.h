#pragma once
// Reads the metadata iPhones write: EXIF (camera, lens, exposure, GPS), Apple's maker note
// (Live Photo content id, burst id), XMP and IPTC (captions, keywords, panorama flags), the
// HEIF container around them, and QuickTime atoms for videos. Read-only: files are never changed.
#include "util.h"

namespace cr {

struct Meta {
  Wall taken = 0;
  int width = 0, height = 0;
  std::string make, model, lens, software;
  double fnumber = 0;      // 0 = unknown
  std::string exposure;    // "1/1374s"
  int iso = 0;
  double focal = 0;
  bool hasLocation = false;
  double lat = 0, lon = 0;
  bool hasAltitude = false;
  double altitude = 0;
  double duration = 0;     // seconds, videos
  std::string caption, keywords, userComment, contentId, burstId;
  bool panorama = false;
  bool complete = false;   // the file itself was read (not just what the source reported)
  // From a Mac's Photos library:
  std::string title;
  std::vector<std::string> albums, people;
  bool favorite = false;
  // From the Photos database (an iPhone's or a Mac's):
  std::string place;        // "Navy Pier, Chicago, Illinois"
  uint32_t apple = 0;       // AppleFlag bits (photos.h)
  std::string words;        // what Photos' search knows: labels, text in the photo, places, ...
  std::string labels;       // what Photos sees in it: "Beach, Dog, Sunset"
  std::string importedBy;   // the app that saved it ("Messages")
};

struct Tag {
  std::string group, name, value;
};

struct MetaResult {
  Meta meta;
  int orientation = 1;     // EXIF 1..8
  std::vector<Tag> tags;   // everything found, for the "all metadata" view
};

/** Random-access bytes: a buffer in memory or a file on disk. */
class ByteSource {
 public:
  virtual ~ByteSource() = default;
  virtual uint64_t size() const = 0;
  /** Reads exactly n bytes at off; false if that runs past the end or fails. */
  virtual bool read(uint64_t off, void* dst, size_t n) = 0;
};
class MemSource : public ByteSource {
 public:
  MemSource(const uint8_t* p, size_t n) : p_(p), n_(n) {}
  uint64_t size() const override { return n_; }
  bool read(uint64_t off, void* dst, size_t n) override;

 private:
  const uint8_t* p_;
  size_t n_;
};
class FileSource : public ByteSource {
 public:
  explicit FileSource(const std::wstring& path);
  ~FileSource() override;
  bool ok() const { return h_ != INVALID_HANDLE_VALUE; }
  uint64_t size() const override { return size_; }
  bool read(uint64_t off, void* dst, size_t n) override;

 private:
  HANDLE h_;
  uint64_t size_ = 0;
};

/** `ext` is the upper-case extension ("HEIC"); the content decides when they disagree. */
MetaResult readMeta(ByteSource& src, const std::string& ext, bool wantTags);

std::string exposureText(double seconds);
bool parseIso6709(std::string_view s, double& lat, double& lon, double* alt);

}  // namespace cr
