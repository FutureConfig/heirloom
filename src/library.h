#pragma once
// One open source and everything known about it: the files, their metadata (persisted in
// index.json, the same file the .NET build wrote), cached thumbnails, and the workers that
// fill them in, on-screen items first.
//
// Threading: a Library belongs to the UI thread. Workers never touch an Item; they get copies
// of what they need and post results back, which pump() applies on the UI thread.
#include "image.h"
#include "source.h"

#include <condition_variable>
#include <deque>
#include <thread>
#include <unordered_map>
#include <unordered_set>

namespace cr {

/** Called from any thread when a library (or an export) has something for the UI. */
extern void (*g_libraryWake)();

enum ItemFlag : uint32_t {
  F_VIDEO = 1, F_LIVE = 2, F_SELFIE = 4, F_SCREENSHOT = 8, F_PANO = 16, F_EDITED = 32, F_RAW = 64,
  F_BURST = 128, F_LOCATION = 256, F_FAVORITE = 512,
  // From a Photos library (iPhone, Mac):
  F_PORTRAIT = 1u << 10, F_SLOMO = 1u << 11, F_TIMELAPSE = 1u << 12, F_SCREENREC = 1u << 13, F_SPATIAL = 1u << 14,
  F_DUPLICATE = 1u << 15, F_HIDDEN = 1u << 16, F_TRASHED = 1u << 17, F_SHARED = 1u << 18,  // last three: not in the library view
};
constexpr uint32_t F_SET_ASIDE = F_HIDDEN | F_TRASHED | F_SHARED;

struct Item {
  SourceFile f;
  std::string ext, folder, number;
  MediaKind kind = MediaKind::Other;
  bool editedRender = false;
  std::shared_ptr<const Meta> meta;
  // arrangement
  Item* live = nullptr;        // the motion half of a Live Photo
  Item* liveParent = nullptr;  // set on that motion half
  Item* aae = nullptr;         // edit sidecar
  bool hasEdit = false;
  bool gone = false;           // missing from the latest full listing
  bool thumbOnDisk = false;
  // derived from the above (refresh())
  uint32_t flags = 0;
  Wall taken = 0;
  // UI state, owned by the UI
  int thumbEdge = 0;           // short edge of the thumbnail the UI holds (0 = none)
  std::atomic<bool> thumbWanted{false};  // read by workers
  double thumbAt = 0;          // when it arrived, for the fade-in
  bool selected = false;

  bool isVideo() const { return kind == MediaKind::Video; }
  void refresh();
  const std::string& searchText();
  std::string durationText() const;
  std::vector<std::string> tagWords() const;

 private:
  std::string search_;
  bool searchDirty_ = true;
};

struct ThumbEvent { Item* item; Pixels px; };
struct FullEvent { Item* item; Pixels px; int fullW, fullH; bool failed; };
struct LocalEvent { Item* item; std::wstring path; bool failed; };
struct TagsEvent { Item* item; std::vector<Tag> tags; };
struct CropEvent { std::string key; Pixels px; };

struct Events {
  std::vector<ThumbEvent> thumbs;
  std::vector<FullEvent> full;
  std::vector<LocalEvent> local;
  std::vector<TagsEvent> tags;
  std::vector<CropEvent> crops;
  bool changed = false;  // items or metadata changed: rebuild the view
};

class Library {
 public:
  explicit Library(std::shared_ptr<Source> src);
  ~Library();
  Library(const Library&) = delete;

  std::shared_ptr<Source> source;
  std::shared_ptr<const PhotosModel> photos;   // what the source's Photos library knows (Item::f.asset indexes it)
  std::vector<std::unique_ptr<Item>> items;  // every file, companions included
  std::vector<Item*> shown;                  // what the grid can show (companions folded in)
  std::unordered_map<std::string, Item*> byPath;

  // status
  bool listing = false;
  bool listedOnce = false;
  int listedCount = 0;
  std::string error;
  int indexDone = 0, indexTotal = 0;  // background indexing progress
  int64_t revision = 0;

  /** Start (or restart) the listing. */
  void refresh();
  /** Apply what the workers produced. Call once a frame. */
  void pump(Events& ev);
  /** Thumbnails the grid needs, most important first, each with the short edge in pixels. */
  void wantThumbs(const std::vector<std::pair<Item*, int>>& want);
  /** The UI dropped a thumbnail (memory budget): it may ask again later. */
  void forgetThumb(Item* it) { it->thumbEdge = 0; it->thumbWanted = false; }
  /** Full-size image for the viewer, long edge capped. */
  void wantFull(Item* it, int longEdge);
  /** Bring the file to this PC (videos, Open in Photos). */
  void wantLocal(Item* it);
  /** Every metadata tag in the file. */
  void wantTags(Item* it);
  /** A sharp crop of the displayed photo (x, y, w, h: 0..1), `edge` pixels square-ish; cached on disk by `key`. */
  void wantCrop(Item* it, float x, float y, float w, float h, int edge, const std::string& key);
  /** Read ahead into memory (remote sources), for quick next/previous in the viewer. */
  void prefetch(Item* it);
  void setBackground(bool on);
  /** Save the index if it changed (called every few seconds and on close). */
  void save(bool force = false);
  bool busy() const;

  std::wstring dir() const { return dir_; }
  std::wstring thumbPath(const SourceFile& f) const;
  std::wstring localCachePath(const SourceFile& f) const;

  /** Arrange companions (Live Photo halves, AAE sidecars, edited renders) into their owners. */
  static void arrange(std::vector<std::unique_ptr<Item>>& all, std::vector<Item*>& shown);

 private:
  enum class JobType { Thumb, Full, Local, Tags, Prefetch, Index, Crop };
  struct Job {
    JobType type;
    Item* item;
    SourceFile f;
    std::shared_ptr<const Meta> meta;
    bool thumbOnDisk;
    bool needIndex;
    int edge;
    std::string ext;
    float crop[4] = {0, 0, 0, 0};
    std::string key;
  };
  struct Result {
    enum { Files, ListDone, Meta, Thumb, Full, Local, Tags, ThumbSaved, Done, Crop } kind;
    uint64_t gen = 0;
    Item* item = nullptr;
    std::vector<SourceFile> files;
    std::shared_ptr<const cr::Meta> meta;
    Pixels px;
    int fullW = 0, fullH = 0;
    bool ok = true;
    std::wstring path;
    std::vector<Tag> tags;
    std::string error;
    std::string key;
  };

  void loadIndex();
  void addFiles(std::vector<SourceFile>&& files);
  void finishListing(bool ok, const std::string& err);
  bool needsIndex(const Item* it) const;
  void rebuildBackground();
  Job jobFor(JobType t, Item* it, int edge);
  void post(Result&& r);
  void worker(int n);
  void run(Job& j);
  void doThumb(Job& j);
  void doCrop(Job& j);
  bool indexFile(Job& j, Pixels* thumbOut);
  bool readBytes(const SourceFile& f, Bytes& out, const std::string& ref = {});
  void trimFileCache();
  void stopThreads();

  std::wstring dir_, thumbDir_, fileDir_;
  std::unordered_set<std::string> thumbsOnDisk_;  // hash names present at open
  bool dirty_ = false;
  double lastSave_ = 0;
  int64_t lastRev_ = -1;
  bool rearrange_ = false;
  double lastArrange_ = 0;
  std::unordered_set<std::string> seen_;  // paths in the listing under way

  // shared with workers
  mutable std::mutex mu_;
  std::condition_variable cv_;
  std::deque<Job> urgent_;
  std::vector<Job> visible_;
  std::deque<Job> background_;
  std::unordered_set<Item*> inFlight_;
  std::vector<Result> inbox_;
  std::atomic<bool> stop_{false}, cancelList_{false};
  bool backgroundOn_ = true;
  uint64_t gen_ = 1;
  std::vector<std::thread> threads_;
  std::thread lister_, saver_;
  std::condition_variable saveCv_;
  std::string saveText_;
  bool saveQueued_ = false;
  // read-ahead (remote sources)
  std::mutex preMu_;
  std::deque<std::pair<std::string, std::shared_ptr<Bytes>>> pre_;
  size_t preBytes_ = 0;
};

/** Lower-case words describing a date, for search. */
std::string dateWords(Wall w);

}  // namespace cr
