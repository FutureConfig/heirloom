#pragma once
// Where photos come from: an iPhone over USB (Windows Portable Devices), a folder, or a Mac
// on the network (see mac.h). Every source lists files and hands over their bytes.
#include "meta.h"

namespace cr {

struct PhotosModel;

enum class MediaKind { Photo, Video, Sidecar, Other };
MediaKind kindOf(const std::string& ext);

struct SourceFile {
  std::string path;     // unique within the source; also the cache key with size
  std::string name;     // what the user knows it as: "IMG_1234.HEIC"
  int64_t size = 0;
  Wall modified = 0;
  // Optional extras a source may know up front:
  std::shared_ptr<Meta> meta;  // metadata (Mac: from the Photos library)
  std::string group;           // files that belong together (Live Photo halves); empty = infer from names
  bool editedRender = false;   // a rendered edit of another file in the group
  std::string thumbRef;        // a small preview the source keeps (Mac: a Photos derivative)
  std::string renderRef;       // the edited version to show (Mac: a Photos render)
  int asset = -1;              // index into the source's PhotosModel (not saved)
};

class Source {
 public:
  enum class Kind { Device, Folder, Mac };
  virtual ~Source() = default;

  std::string id;    // "dev-…", "dir-…", "mac-…": names the cache folder
  std::string name;  // shown to the user
  Kind kind = Kind::Folder;

  using Batch = std::function<void(std::vector<SourceFile>&&)>;
  /** Lists everything, newest folders first where that is cheap; batches arrive as found. */
  virtual bool enumerate(const Batch& batch, const std::atomic<bool>& cancel, std::string& error) = 0;
  /** The whole file, into memory. `ref` overrides f.path (thumbRef / renderRef). */
  virtual bool read(const SourceFile& f, Bytes& out, const std::string& ref = {}) = 0;
  /** Streams the file to `dest` (written via a .part file). `progress` gets bytes so far; false cancels. */
  virtual bool copyTo(const SourceFile& f, const std::wstring& dest, const std::function<bool(int64_t)>& progress,
                      const std::string& ref = {});
  /** A small preview the source keeps for the file, if it has one (fast). */
  virtual bool quickThumb(const SourceFile&, Bytes&) { return false; }
  /** A local path for the file, when it already is on this PC. */
  virtual std::wstring localPath(const SourceFile&) { return {}; }
  /** Still reachable? */
  virtual bool alive() { return true; }
  /** Reads are slow enough that prefetching neighbours pays off. */
  virtual bool remote() const { return kind != Kind::Folder; }
  /** What the source's Photos library knows (iPhone, Mac), once listed; SourceFile::asset indexes it. */
  virtual std::shared_ptr<const PhotosModel> photos() { return nullptr; }
  /** What a long listing is doing, for the status bar ("Reading the Photos library… 40%"). */
  virtual std::string status() { return {}; }
};

// ---- folder ------------------------------------------------------------------------------
std::shared_ptr<Source> openFolder(const std::wstring& root);

// ---- iPhone and other portable devices -----------------------------------------------------
struct DeviceInfo {
  std::wstring pnpId;
  std::string name, manufacturer;
  bool apple = false;
};
std::vector<DeviceInfo> listDevices();
std::shared_ptr<Source> openDevice(const DeviceInfo& d, std::string& error);

}  // namespace cr
