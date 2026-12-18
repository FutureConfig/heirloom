// An iPhone's camera roll over Apple's own service (see ios.h): its Photos database is copied to
// this PC (and kept, so the next open only fetches what changed), and every photo is listed with
// what Photos knows about it. Files, the phone's own thumbnails and edited versions are read over AFC.
#include "ios.h"
#include "photos.h"

#include <condition_variable>
#include <mutex>
#include <unordered_set>

namespace cr {

namespace {

const char* kDb = "/PhotoData/Photos.sqlite";

class IphoneSource : public Source {
 public:
  IphoneSource(IosDevice d, std::unique_ptr<IosSession> s) : dev_(std::move(d)), session_(std::move(s)) {
    kind = Kind::Device;
    id = "ios-" + hash16(dev_.udid);
    name = session_->device().name.empty() ? "iPhone" : session_->device().name;
  }

  bool enumerate(const Batch& batch, const std::atomic<bool>& cancel, std::string& error) override;

  bool read(const SourceFile& f, Bytes& out, const std::string& ref) override {
    out.clear();
    if (f.size > 0 && ref.empty()) out.reserve(static_cast<size_t>(f.size));
    return withAfc([&](IosSession::Afc& a) {
      out.clear();
      return a.read(ref.empty() ? f.path : ref, [&](const char* p, size_t n) {
        out.insert(out.end(), p, p + n);
        return true;
      });
    });
  }

  bool copyTo(const SourceFile& f, const std::wstring& dest, const std::function<bool(int64_t)>& progress,
              const std::string& ref) override {
    std::wstring part = dest + L".part";
    bool ok = withAfc([&](IosSession::Afc& a) {
      HANDLE h = CreateFileW(part.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
      if (h == INVALID_HANDLE_VALUE) return false;
      int64_t done = 0;
      bool good = a.read(ref.empty() ? f.path : ref, [&](const char* p, size_t n) {
        DWORD put = 0;
        if (!WriteFile(h, p, static_cast<DWORD>(n), &put, nullptr) || put != n) return false;
        done += static_cast<int64_t>(n);
        return !progress || progress(done);
      });
      CloseHandle(h);
      return good;
    });
    if (!ok || !MoveFileExW(part.c_str(), dest.c_str(), MOVEFILE_REPLACE_EXISTING)) {
      DeleteFileW(part.c_str());
      return false;
    }
    return true;
  }

  bool quickThumb(const SourceFile& f, Bytes& out) override {
    if (f.thumbRef.empty()) return false;
    return read(f, out, f.thumbRef);
  }

  bool alive() override {
    std::lock_guard<std::mutex> lk(poolMu_);
    for (auto& s : pool_)
      if (s->afc && s->afc->ok()) return true;
    return pool_.empty();
  }

  std::shared_ptr<const PhotosModel> photos() override {
    std::lock_guard<std::mutex> lk(statusMu_);
    return model_;
  }
  std::string status() override {
    std::lock_guard<std::mutex> lk(statusMu_);
    return status_;
  }

 private:
  struct Slot {
    std::mutex mu;
    std::unique_ptr<IosSession::Afc> afc;
  };

  void setStatus(std::string s) {
    std::lock_guard<std::mutex> lk(statusMu_);
    status_ = std::move(s);
  }

  /** Runs `fn` on a free AFC connection (four at most), reconnecting once if one dropped. */
  bool withAfc(const std::function<bool(IosSession::Afc&)>& fn) {
    Slot* slot = nullptr;
    std::unique_lock<std::mutex> held;
    {
      std::lock_guard<std::mutex> lk(poolMu_);
      for (auto& s : pool_) {
        std::unique_lock<std::mutex> l(s->mu, std::try_to_lock);
        if (l.owns_lock()) { slot = s.get(); held = std::move(l); break; }
      }
      if (!slot && pool_.size() < 4) {
        pool_.push_back(std::make_unique<Slot>());
        slot = pool_.back().get();
        held = std::unique_lock<std::mutex>(slot->mu);
      }
      if (!slot) slot = pool_[next_++ % pool_.size()].get();
    }
    if (!held.owns_lock()) held = std::unique_lock<std::mutex>(slot->mu);
    for (int attempt = 0; attempt < 2; attempt++) {
      if (!slot->afc || !slot->afc->ok()) {
        std::string err;
        slot->afc = session_->afc(err);
        if (!slot->afc) {
          logLine("iphone %s: afc failed: %s", dev_.udid.c_str(), err.c_str());
          return false;
        }
      }
      if (fn(*slot->afc)) return true;
      if (slot->afc->ok()) return false;  // a real failure (no such file), not a dropped link
    }
    return false;
  }

  /** Brings the phone's Photos database up to date in the cache folder. */
  bool syncDatabase(const std::wstring& dir, const std::atomic<bool>& cancel, std::string& error);

  IosDevice dev_;
  std::unique_ptr<IosSession> session_;
  std::mutex poolMu_;
  std::vector<std::unique_ptr<Slot>> pool_;
  size_t next_ = 0;
  std::mutex statusMu_;
  std::string status_;
  std::shared_ptr<const PhotosModel> model_;
};

bool IphoneSource::syncDatabase(const std::wstring& dir, const std::atomic<bool>& cancel, std::string& error) {
  std::wstring db = dir + L"\\photos.sqlite", wal = db + L"-wal", shm = db + L"-shm", stampPath = dir + L"\\photos.stamp";
  std::string stamp;
  readFile(stampPath, stamp);
  for (int attempt = 0; attempt < 3; attempt++) {
    AfcInfo main{}, mainAfter{};
    bool okInfo = withAfc([&](IosSession::Afc& a) { return a.info(kDb, main); });
    if (!okInfo || main.size <= 0) {
      error = "The iPhone's Photos library could not be read. Unlock the phone and try again.";
      return false;
    }
    std::string now = fmt("%lld:%lld", static_cast<long long>(main.size), static_cast<long long>(main.mtimeNs));
    bool haveMain = fileSize(db) == main.size && stamp == now;
    if (!haveMain) {
      // The whole database: hundreds of MB, read once and kept.
      std::wstring part = db + L".part";
      HANDLE h = CreateFileW(part.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
      if (h == INVALID_HANDLE_VALUE) { error = "Could not write to the cache folder."; return false; }
      int64_t done = 0;
      double t0 = nowSec();
      bool good = withAfc([&](IosSession::Afc& a) {
        done = 0;
        SetFilePointer(h, 0, nullptr, FILE_BEGIN);
        SetEndOfFile(h);
        return a.read(kDb, [&](const char* p, size_t n) {
          DWORD put = 0;
          if (!WriteFile(h, p, static_cast<DWORD>(n), &put, nullptr) || put != n) return false;
          done += static_cast<int64_t>(n);
          setStatus(fmt("Reading the iPhone's Photos library\xE2\x80\xA6 %d%%", static_cast<int>(done * 100 / std::max<int64_t>(1, main.size))));
          return !cancel.load();
        });
      });
      CloseHandle(h);
      if (!good || cancel) {
        DeleteFileW(part.c_str());
        if (!cancel) error = "Reading the iPhone's Photos library failed. Is it still connected and unlocked?";
        return false;
      }
      logLine("iphone %s: copied Photos.sqlite, %lld bytes in %.1fs", dev_.udid.c_str(), static_cast<long long>(done), nowSec() - t0);
      DeleteFileW(shm.c_str());
      if (!MoveFileExW(part.c_str(), db.c_str(), MOVEFILE_REPLACE_EXISTING)) { error = "Could not write to the cache folder."; return false; }
    }
    // The write-ahead log holds the latest changes; it is small, so it is read every time.
    std::string walData;
    bool walOk = withAfc([&](IosSession::Afc& a) {
      walData.clear();
      return a.read(std::string(kDb) + "-wal", [&](const char* p, size_t n) { walData.append(p, n); return true; });
    });
    withAfc([&](IosSession::Afc& a) { return a.info(kDb, mainAfter); });
    if (mainAfter.size != main.size || mainAfter.mtimeNs != main.mtimeNs) {
      // Photos wrote the log into the database meanwhile; go again.
      stamp.clear();
      continue;
    }
    DeleteFileW(shm.c_str());
    if (walOk && !walData.empty()) writeFileAtomic(wal, walData);
    else DeleteFileW(wal.c_str());
    if (stamp != now) {
      writeFileAtomic(stampPath, now);
      stamp = now;
    }
    return true;
  }
  error = "The iPhone kept changing its Photos library; try again in a moment.";
  return false;
}

bool IphoneSource::enumerate(const Batch& batch, const std::atomic<bool>& cancel, std::string& error) {
  std::wstring dir = appDir() + L"\\" + wide(id);
  makeDirs(dir);
  setStatus("Reading the iPhone's Photos library\xE2\x80\xA6");
  double t0 = nowSec();
  bool synced = syncDatabase(dir, cancel, error);
  if (cancel) { setStatus({}); return false; }
  if (!synced && !fileExists(dir + L"\\photos.sqlite")) { setStatus({}); return false; }
  if (!synced) logLine("iphone %s: using the cached library (%s)", dev_.udid.c_str(), error.c_str()), error.clear();
  setStatus("Reading the iPhone's Photos library\xE2\x80\xA6");
  std::string err;
  auto model = loadPhotos(dir + L"\\photos.sqlite", err);
  if (!model) {
    error = err;
    setStatus({});
    return false;
  }
  logLine("iphone %s: %s", dev_.udid.c_str(), model->summary.c_str());

  // Which Live Photo videos are there: one listing per folder that has Live Photos.
  setStatus("Listing the iPhone's photos\xE2\x80\xA6");
  std::unordered_set<std::string> liveDirs, present;
  for (auto& a : model->assets)
    if (a.live) liveDirs.insert(a.dir);
  for (auto& d : liveDirs) {
    if (cancel) return false;
    std::vector<std::string> names;
    withAfc([&](IosSession::Afc& a) { return a.list("/" + d, names); });
    for (auto& n : names) present.insert(upper(d + "/" + n));
  }

  std::vector<SourceFile> files;
  files.reserve(model->assets.size() + 1200);
  int edits = 0, lives = 0, sized = 0;
  for (int i = 0; i < static_cast<int>(model->assets.size()); i++) {
    if (cancel) return false;
    const PhotoAsset& a = model->assets[i];
    SourceFile f;
    f.path = "/" + a.dir + "/" + a.file;
    f.name = a.file;
    f.size = a.size;
    f.modified = a.meta->taken;
    f.meta = a.meta;
    f.group = a.uuid;
    f.asset = i;
    f.thumbRef = "/PhotoData/Thumbnails/V2/" + a.dir + "/" + a.file + "/5005.JPG";
    if (f.size <= 0 && !(a.meta->apple & AF_SHARED)) {
      AfcInfo inf;
      if (withAfc([&](IosSession::Afc& c) { return c.info(f.path, inf); })) f.size = inf.size;
      sized++;
    }
    if (a.adjusted) {
      // Photos keeps the edited version beside its edit recipe.
      std::string adj = "/PhotoData/Mutations/" + a.dir + "/" + stemOf(a.file) + "/Adjustments";
      std::vector<std::string> names;
      withAfc([&](IosSession::Afc& c) { return c.list(adj, names); });
      std::string pick;
      for (auto& n : names) {
        if (!startsWith(n, "FullSizeRender")) continue;
        std::string ext = extOf(n);
        bool video = ext == "MOV" || ext == "MP4";
        if (video == (a.kind == 1)) pick = adj + "/" + n;
      }
      if (!pick.empty()) { f.renderRef = pick; edits++; }
    }
    files.push_back(f);
    if (a.live) {
      std::string mov = a.dir + "/" + stemOf(a.file) + ".MOV";
      if (present.count(upper(mov))) {
        SourceFile v;
        v.path = "/" + mov;
        v.name = stemOf(a.file) + ".MOV";
        v.modified = a.meta->taken;
        v.group = a.uuid;
        AfcInfo inf;
        if (withAfc([&](IosSession::Afc& c) { return c.info(v.path, inf); })) v.size = inf.size;
        files.push_back(std::move(v));
        lives++;
      }
    }
    if ((i & 255) == 0) setStatus(fmt("Listing the iPhone's photos\xE2\x80\xA6 %d%%", static_cast<int>(i * 100 / model->assets.size())));
  }
  logLine("iphone %s: listed %zu files (%d edits, %d live videos, %d sized) in %.1fs", dev_.udid.c_str(), files.size(), edits, lives, sized,
          nowSec() - t0);
  {
    std::lock_guard<std::mutex> lk(statusMu_);
    model_ = model;
    status_.clear();
  }
  batch(std::move(files));
  return !cancel;
}

}  // namespace

std::shared_ptr<Source> openIphone(const IosDevice& d, std::string& error) {
  auto s = std::make_unique<IosSession>();
  if (!s->open(d, error)) return nullptr;
  return std::make_shared<IphoneSource>(d, std::move(s));
}

}  // namespace cr
