#include "library.h"

#include "photos.h"

#include <cmath>

namespace cr {

void (*g_libraryWake)() = nullptr;

static constexpr int kThumbCacheEdge = 420;  // short edge of the JPEGs in thumbs\ (as the .NET build)

// ---- Item -------------------------------------------------------------------------------
static bool parseIphoneName(const std::string& stem, std::string& number, bool& edited) {
  // ^IMG_([EO]?)(\d{4,})$
  if (stem.size() < 8 || !iequals(stem.substr(0, 4), "IMG_")) return false;
  size_t p = 4;
  char pre = static_cast<char>(toupper(static_cast<unsigned char>(stem[p])));
  if (pre == 'E' || pre == 'O') p++;
  size_t digits = stem.size() - p;
  if (digits < 4) return false;
  for (size_t i = p; i < stem.size(); i++)
    if (!isdigit(static_cast<unsigned char>(stem[i]))) return false;
  number = stem.substr(p);
  edited = pre == 'E';
  return true;
}

void Item::refresh() {
  const Meta* m = meta.get();
  taken = m && m->taken ? m->taken : f.modified;
  uint32_t fl = 0;
  if (m && (m->apple & AF_FROM_PHOTOS)) {
    // Photos already decided what everything is.
    uint32_t a = m->apple;
    if (isVideo()) fl |= F_VIDEO;
    if ((a & AF_LIVE) || live) fl |= F_LIVE;
    if (a & AF_SELFIE) fl |= F_SELFIE;
    if (a & AF_SCREENSHOT) fl |= F_SCREENSHOT;
    if (a & AF_PANO) fl |= F_PANO;
    if ((a & AF_EDITED) || !f.renderRef.empty()) fl |= F_EDITED;
    if (a & AF_RAW) fl |= F_RAW;
    if (a & AF_BURST) fl |= F_BURST;
    if (m->hasLocation) fl |= F_LOCATION;
    if (a & AF_FAVORITE) fl |= F_FAVORITE;
    if (a & AF_PORTRAIT) fl |= F_PORTRAIT;
    if (a & AF_SLOMO) fl |= F_SLOMO;
    if (a & AF_TIMELAPSE) fl |= F_TIMELAPSE;
    if (a & AF_SCREENREC) fl |= F_SCREENREC;
    if (a & AF_SPATIAL) fl |= F_SPATIAL;
    if (a & AF_DUPLICATE) fl |= F_DUPLICATE;
    if (a & AF_HIDDEN) fl |= F_HIDDEN;
    if (a & AF_TRASHED) fl |= F_TRASHED;
    if (a & AF_SHARED) fl |= F_SHARED;
    flags = fl;
    searchDirty_ = true;
    return;
  }
  if (isVideo()) fl |= F_VIDEO;
  if (live) fl |= F_LIVE;
  if (m && icontains(m->lens, "front")) fl |= F_SELFIE;
  bool shot = (m && icontains(m->userComment, "Screenshot")) || (ext == "PNG" && (!m || m->make.empty()));
  if (shot) fl |= F_SCREENSHOT;
  if (m && !shot && !isVideo()) {
    if (m->panorama) fl |= F_PANO;
    else if (m->width > 0 && m->height > 0 &&
             double(std::max(m->width, m->height)) / std::min(m->width, m->height) >= 2.4)
      fl |= F_PANO;
  }
  if (editedRender || hasEdit || aae || f.editedRender || !f.renderRef.empty()) fl |= F_EDITED;
  if (ext == "DNG") fl |= F_RAW;
  if (m && !m->burstId.empty()) fl |= F_BURST;
  if (m && m->hasLocation) fl |= F_LOCATION;
  if (m && m->favorite) fl |= F_FAVORITE;
  flags = fl;
  searchDirty_ = true;
}

std::vector<std::string> Item::tagWords() const {
  std::vector<std::string> t;
  t.push_back(isVideo() ? "Video" : "Photo");
  if (flags & F_LIVE) t.push_back("Live");
  if (flags & F_SELFIE) t.push_back("Selfie");
  if (flags & F_SCREENSHOT) t.push_back("Screenshot");
  if (flags & F_PANO) t.push_back("Panorama");
  if (flags & F_EDITED) t.push_back("Edited");
  if (flags & F_RAW) t.push_back("RAW");
  if (flags & F_BURST) t.push_back("Burst");
  if (flags & F_LOCATION) t.push_back("Location");
  if (flags & F_FAVORITE) t.push_back("Favourite");
  if (flags & F_PORTRAIT) t.push_back("Portrait");
  if (flags & F_SLOMO) t.push_back("Slo-mo");
  if (flags & F_TIMELAPSE) t.push_back("Time-lapse");
  if (flags & F_SCREENREC) t.push_back("Screen recording");
  if (flags & F_SPATIAL) t.push_back("Spatial");
  if (flags & F_DUPLICATE) t.push_back("Duplicate");
  if (flags & F_HIDDEN) t.push_back("Hidden");
  if (flags & F_TRASHED) t.push_back("Recently deleted");
  if (flags & F_SHARED) t.push_back("Shared album");
  return t;
}

std::string dateWords(Wall w) {
  if (!w) return {};
  Civil c = civil(w);
  return lower(fmt("%d %s %s %s %04d-%02d-%02d %d", c.y, monthName(c.mo), monthShort(c.mo), dayName(c.wday), c.y,
                   c.mo, c.d, c.d));
}

const std::string& Item::searchText() {
  if (!searchDirty_) return search_;
  searchDirty_ = false;
  std::string s = f.name + " " + folder + " " + ext;
  if (const Meta* m = meta.get()) {
    for (auto* x : {&m->make, &m->model, &m->lens, &m->software, &m->caption, &m->keywords, &m->userComment, &m->title})
      if (!x->empty()) s += " " + *x;
    for (auto& a : m->albums) s += " " + a;
    for (auto& p : m->people) s += " " + p;
    if (!m->place.empty()) s += " " + m->place;
    if (!m->importedBy.empty()) s += " " + m->importedBy;
    if (!m->words.empty()) s += " " + m->words;
  }
  for (auto& t : tagWords()) s += " " + t;
  if (live) s += " " + live->f.name;
  if (aae) s += " " + aae->f.name;
  s += " " + dateWords(taken);
  search_ = lower(s);
  return search_;
}

std::string Item::durationText() const {
  if (!meta || meta->duration <= 0) return {};
  int t = static_cast<int>(std::lround(meta->duration));
  if (t >= 3600) return fmt("%d:%02d:%02d", t / 3600, t / 60 % 60, t % 60);
  return fmt("%d:%02d", t / 60, t % 60);
}

// ---- index persistence (same shape as the .NET build's index.json) -------------------------
static std::shared_ptr<Meta> metaFromJson(const Json& j) {
  if (j.type != Json::Obj) return nullptr;
  auto m = std::make_shared<Meta>();
  m->taken = parseWall(j["Taken"].str());
  m->width = static_cast<int>(j["Width"].i64());
  m->height = static_cast<int>(j["Height"].i64());
  m->make = j["Make"].str();
  m->model = j["Model"].str();
  m->lens = j["Lens"].str();
  m->software = j["Software"].str();
  m->fnumber = j["FNumber"].num();
  m->exposure = j["Exposure"].str();
  m->iso = static_cast<int>(j["Iso"].i64());
  m->focal = j["FocalLength"].num();
  if (!j["Latitude"].isNull() && !j["Longitude"].isNull()) {
    m->hasLocation = true;
    m->lat = j["Latitude"].num();
    m->lon = j["Longitude"].num();
  }
  if (!j["Altitude"].isNull()) { m->hasAltitude = true; m->altitude = j["Altitude"].num(); }
  m->duration = j["DurationSeconds"].num();
  m->caption = j["Caption"].str();
  m->keywords = j["Keywords"].str();
  m->userComment = j["UserComment"].str();
  m->contentId = j["ContentIdentifier"].str();
  m->burstId = j["BurstId"].str();
  m->panorama = j["IsPanorama"].boolean();
  m->complete = j["Complete"].boolean();
  m->title = j["Title"].str();
  for (auto& a : j["Albums"].a) m->albums.push_back(a.str());
  for (auto& p : j["People"].a) m->people.push_back(p.str());
  m->favorite = j["Favorite"].boolean();
  m->place = j["Place"].str();
  m->apple = static_cast<uint32_t>(j["Apple"].i64());
  m->importedBy = j["ImportedBy"].str();
  return m;
}

static void metaToJson(JsonOut& o, const Meta& m) {
  auto optStr = [&](const char* k, const std::string& v) { if (v.empty()) o.key(k).null(); else o.kv(k, v); };
  o.beginObj();
  if (m.taken) o.kv("Taken", isoText(m.taken)); else o.key("Taken").null();
  o.ki("Width", m.width).ki("Height", m.height);
  optStr("Make", m.make);
  optStr("Model", m.model);
  optStr("Lens", m.lens);
  optStr("Software", m.software);
  if (m.fnumber) o.kn("FNumber", m.fnumber); else o.key("FNumber").null();
  optStr("Exposure", m.exposure);
  if (m.iso) o.ki("Iso", m.iso); else o.key("Iso").null();
  if (m.focal) o.kn("FocalLength", m.focal); else o.key("FocalLength").null();
  if (m.hasLocation) o.kn("Latitude", m.lat).kn("Longitude", m.lon);
  else o.key("Latitude").null().key("Longitude").null();
  if (m.hasAltitude) o.kn("Altitude", m.altitude); else o.key("Altitude").null();
  if (m.duration > 0) o.kn("DurationSeconds", m.duration); else o.key("DurationSeconds").null();
  optStr("Caption", m.caption);
  optStr("Keywords", m.keywords);
  optStr("UserComment", m.userComment);
  optStr("ContentIdentifier", m.contentId);
  optStr("BurstId", m.burstId);
  o.kb("IsPanorama", m.panorama).kb("Complete", m.complete);
  if (!m.title.empty()) o.kv("Title", m.title);
  if (!m.albums.empty()) { o.key("Albums").beginArr(); for (auto& a : m.albums) o.str(a); o.endArr(); }
  if (!m.people.empty()) { o.key("People").beginArr(); for (auto& p : m.people) o.str(p); o.endArr(); }
  if (m.favorite) o.kb("Favorite", true);
  if (!m.place.empty()) o.kv("Place", m.place);
  if (m.apple) o.ki("Apple", m.apple);
  if (!m.importedBy.empty()) o.kv("ImportedBy", m.importedBy);
  o.endObj();
}

static std::unique_ptr<Item> makeItem(SourceFile f) {
  auto it = std::make_unique<Item>();
  it->ext = extOf(f.name);
  it->kind = kindOf(it->ext);
  it->folder = baseName(dirName(f.path));
  bool edited = false;
  if (parseIphoneName(stemOf(f.name), it->number, edited)) it->editedRender = edited;
  if (f.editedRender) it->editedRender = true;
  it->meta = f.meta;
  it->f = std::move(f);
  it->f.meta.reset();
  return it;
}

// ---- Library ------------------------------------------------------------------------------
Library::Library(std::shared_ptr<Source> src) : source(std::move(src)) {
  dir_ = appDir() + L"\\" + wide(source->id);
  thumbDir_ = dir_ + L"\\thumbs";
  fileDir_ = appDir() + L"\\files\\" + wide(source->id);
  makeDirs(thumbDir_);
  WIN32_FIND_DATAW fd;
  HANDLE h = FindFirstFileExW((thumbDir_ + L"\\*.jpg").c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr,
                              FIND_FIRST_EX_LARGE_FETCH);
  if (h != INVALID_HANDLE_VALUE) {
    do {
      std::wstring n = fd.cFileName;
      if (n.size() == 20) thumbsOnDisk_.insert(utf8(n.substr(0, 16)));
    } while (FindNextFileW(h, &fd));
    FindClose(h);
  }
  loadIndex();
  int n = source->kind == Source::Kind::Folder ? 4 : source->kind == Source::Kind::Mac ? 3 : 2;
  for (int i = 0; i < n; i++) threads_.emplace_back([this, i] { worker(i); });
  saver_ = std::thread([this] {
    nameThread(L"index saver");
    std::unique_lock<std::mutex> lk(mu_);
    for (;;) {
      saveCv_.wait(lk, [&] { return saveQueued_ || stop_; });
      if (!saveQueued_ && stop_) return;
      std::string text = std::move(saveText_);
      saveQueued_ = false;
      lk.unlock();
      writeFileAtomic(dir_ + L"\\index.json", text);
      lk.lock();
    }
  });
}

Library::~Library() {
  cancelList_ = true;
  if (lister_.joinable()) lister_.join();
  save(true);
  stopThreads();
}

void Library::stopThreads() {
  {
    std::lock_guard<std::mutex> lk(mu_);
    stop_ = true;
  }
  cv_.notify_all();
  saveCv_.notify_all();
  for (auto& t : threads_) t.join();
  threads_.clear();
  if (saver_.joinable()) saver_.join();
}

std::wstring Library::thumbPath(const SourceFile& f) const {
  return thumbDir_ + L"\\" + wide(hash16(f.path + "|" + std::to_string(f.size))) + L".jpg";
}
std::wstring Library::localCachePath(const SourceFile& f) const {
  return fileDir_ + L"\\" + wide(hash16(f.path + "|" + std::to_string(f.size))) + L"." + wide(lower(extOf(f.name)));
}

void Library::loadIndex() {
  std::string text;
  if (!readFile(dir_ + L"\\index.json", text)) return;
  Json j = parseJson(text);
  for (auto& e : j.a) {
    SourceFile f;
    f.path = e["Path"].str();
    f.name = e["Name"].str();
    f.size = e["Size"].i64();
    f.modified = parseWall(e["Modified"].str());
    f.group = e["Group"].str();
    f.editedRender = e["EditedRender"].boolean();
    f.thumbRef = e["ThumbRef"].str();
    f.renderRef = e["RenderRef"].str();
    if (f.path.empty() || byPath.count(f.path)) continue;
    f.meta = metaFromJson(e["Meta"]);
    auto it = makeItem(std::move(f));
    it->thumbOnDisk = thumbsOnDisk_.count(hash16(it->f.path + "|" + std::to_string(it->f.size))) > 0;
    byPath[it->f.path] = it.get();
    items.push_back(std::move(it));
  }
  arrange(items, shown);
  for (auto& it : items) it->refresh();
  revision++;
}

void Library::save(bool force) {
  if (!dirty_) return;
  double now = nowSec();
  if (!force && now - lastSave_ < 4) return;
  lastSave_ = now;
  dirty_ = false;
  JsonOut o;
  o.out.reserve(items.size() * 420);
  o.beginArr();
  for (auto& it : items) {
    if (it->gone) continue;
    o.beginObj();
    o.kv("Path", it->f.path).kv("Name", it->f.name).ki("Size", it->f.size);
    if (it->f.modified) o.kv("Modified", isoText(it->f.modified)); else o.key("Modified").null();
    if (!it->f.group.empty()) o.kv("Group", it->f.group);
    if (it->f.editedRender) o.kb("EditedRender", true);
    if (!it->f.thumbRef.empty()) o.kv("ThumbRef", it->f.thumbRef);
    if (!it->f.renderRef.empty()) o.kv("RenderRef", it->f.renderRef);
    o.key("Meta");
    if (it->meta) metaToJson(o, *it->meta); else o.null();
    o.endObj();
  }
  o.endArr();
  {
    std::lock_guard<std::mutex> lk(mu_);
    saveText_ = std::move(o.out);
    saveQueued_ = true;
  }
  saveCv_.notify_all();
  if (force) {
    // Wait for the write so closing never loses it.
    for (int i = 0; i < 200; i++) {
      {
        std::lock_guard<std::mutex> lk(mu_);
        if (!saveQueued_) break;
      }
      Sleep(10);
    }
  }
}

void Library::refresh() {
  cancelList_ = true;
  if (lister_.joinable()) lister_.join();
  cancelList_ = false;
  listing = true;
  listedCount = 0;
  error.clear();
  uint64_t gen;
  {
    std::lock_guard<std::mutex> lk(mu_);
    gen = ++gen_;
    background_.clear();
  }
  auto src = source;
  lister_ = std::thread([this, src, gen] {
    nameThread(L"lister");
    ComInit com;
    std::string err;
    double t0 = nowSec();
    bool ok = src->enumerate(
        [&](std::vector<SourceFile>&& b) {
          Result r{Result::Files};
          r.gen = gen;
          r.files = std::move(b);
          post(std::move(r));
        },
        cancelList_, err);
    logLine("%s: listing %s in %.1fs %s", src->id.c_str(), ok ? "finished" : "failed", nowSec() - t0, err.c_str());
    Result r{Result::ListDone};
    r.gen = gen;
    r.ok = ok;
    r.error = err;
    post(std::move(r));
  });
}

void Library::post(Result&& r) {
  {
    std::lock_guard<std::mutex> lk(mu_);
    inbox_.push_back(std::move(r));
  }
  // Wake the UI: it drains the inbox on its next frame.
  if (g_libraryWake) g_libraryWake();
}

void Library::addFiles(std::vector<SourceFile>&& files) {
  for (auto& f : files) {
    seen_.insert(f.path);
    listedCount++;
    auto found = byPath.find(f.path);
    if (found != byPath.end()) {
      Item* it = found->second;
      it->gone = false;
      it->f.asset = f.asset;
      bool changed = it->f.size != f.size;
      if (f.meta && (f.meta->apple & AF_FROM_PHOTOS)) {
        // The Photos database is the authority; keep only what reading the file added (altitude).
        auto m = f.meta;
        if (it->meta && it->meta->hasAltitude && !m->hasAltitude) {
          auto merged = std::make_shared<Meta>(*m);
          merged->hasAltitude = true;
          merged->altitude = it->meta->altitude;
          m = merged;
        }
        it->meta = m;
        f.meta.reset();
        it->f = f;
        it->refresh();
        dirty_ = true;
        rearrange_ = true;
        continue;
      }
      // The source may know more now (Mac: the Photos library); keep what it says.
      if (f.meta && (!it->meta || !it->meta->complete || source->kind == Source::Kind::Mac)) {
        auto m = f.meta;
        if (it->meta && it->meta->complete && source->kind == Source::Kind::Mac) {
          // Keep what reading the file found that the library does not say.
          auto merged = std::make_shared<Meta>(*it->meta);
          merged->title = m->title;
          merged->caption = m->caption.empty() ? merged->caption : m->caption;
          merged->keywords = m->keywords.empty() ? merged->keywords : m->keywords;
          merged->albums = m->albums;
          merged->people = m->people;
          merged->favorite = m->favorite;
          if (m->taken) merged->taken = m->taken;
          if (m->hasLocation) { merged->hasLocation = true; merged->lat = m->lat; merged->lon = m->lon; }
          m = merged;
        }
        it->meta = m;
        changed = true;
      }
      if (it->f.thumbRef != f.thumbRef || it->f.renderRef != f.renderRef || it->f.group != f.group) changed = true;
      if (changed) {
        f.meta.reset();
        bool sizeChanged = it->f.size != f.size;
        it->f = f;
        if (sizeChanged) {
          it->thumbOnDisk = thumbsOnDisk_.count(hash16(f.path + "|" + std::to_string(f.size))) > 0;
          it->thumbEdge = 0;
          it->thumbWanted = false;
        }
        it->refresh();
        dirty_ = true;
        rearrange_ = true;
      }
      continue;
    }
    auto it = makeItem(std::move(f));
    it->thumbOnDisk = thumbsOnDisk_.count(hash16(it->f.path + "|" + std::to_string(it->f.size))) > 0;
    it->refresh();
    byPath[it->f.path] = it.get();
    items.push_back(std::move(it));
    dirty_ = true;
    rearrange_ = true;
  }
}

void Library::finishListing(bool ok, const std::string& err) {
  listing = false;
  listedOnce = true;
  if (!ok) {
    error = err;
  } else {
    // Anything the source no longer has is dropped from view (its cache stays until pruned).
    int gone = 0;
    for (auto& it : items) {
      bool g = !seen_.count(it->f.path);
      if (g) it->f.asset = -1;
      if (g != it->gone) { it->gone = g; gone++; }
    }
    if (gone) { rearrange_ = true; dirty_ = true; }
  }
  seen_.clear();
  rebuildBackground();
}

bool Library::needsIndex(const Item* it) const {
  if (it->gone || it->liveParent) return false;
  if (it->flags & F_SHARED) return false;  // shared albums can be large; their thumbnails come when shown
  if (it->kind != MediaKind::Photo && it->kind != MediaKind::Video) return false;
  if (!it->thumbOnDisk) return true;
  if (it->kind == MediaKind::Photo && (!it->meta || !it->meta->complete)) return true;
  return false;
}

void Library::rebuildBackground() {
  std::vector<Item*> todo;
  for (Item* it : shown)
    if (needsIndex(it)) todo.push_back(it);
  std::sort(todo.begin(), todo.end(), [](Item* a, Item* b) { return a->taken > b->taken; });
  std::lock_guard<std::mutex> lk(mu_);
  background_.clear();
  for (Item* it : todo) background_.push_back(jobFor(JobType::Index, it, kThumbCacheEdge));
  indexTotal = static_cast<int>(todo.size());
  indexDone = 0;
  cv_.notify_all();
}

void Library::setBackground(bool on) {
  std::lock_guard<std::mutex> lk(mu_);
  backgroundOn_ = on;
  cv_.notify_all();
}

bool Library::busy() const {
  std::lock_guard<std::mutex> lk(mu_);
  return listing || !urgent_.empty() || !visible_.empty() || (backgroundOn_ && !background_.empty()) ||
         !inFlight_.empty();
}

Library::Job Library::jobFor(JobType t, Item* it, int edge) {
  Job j{t, it, it->f, it->meta, it->thumbOnDisk, needsIndex(it), edge, it->ext};
  return j;
}

void Library::wantThumbs(const std::vector<std::pair<Item*, int>>& want) {
  std::vector<Job> jobs;
  jobs.reserve(want.size());
  for (auto& w : want) {
    w.first->thumbWanted = true;
    jobs.push_back(jobFor(JobType::Thumb, w.first, w.second));
  }
  std::lock_guard<std::mutex> lk(mu_);
  visible_ = std::move(jobs);
  if (!visible_.empty()) cv_.notify_all();
}

void Library::wantFull(Item* it, int longEdge) {
  std::lock_guard<std::mutex> lk(mu_);
  urgent_.push_front(jobFor(JobType::Full, it, longEdge));
  cv_.notify_all();
}
void Library::wantLocal(Item* it) {
  std::lock_guard<std::mutex> lk(mu_);
  urgent_.push_front(jobFor(JobType::Local, it, 0));
  cv_.notify_all();
}
void Library::wantTags(Item* it) {
  std::lock_guard<std::mutex> lk(mu_);
  urgent_.push_back(jobFor(JobType::Tags, it, 0));
  cv_.notify_all();
}
void Library::wantCrop(Item* it, float x, float y, float w, float h, int edge, const std::string& key) {
  Job j = jobFor(JobType::Crop, it, edge);
  j.crop[0] = x; j.crop[1] = y; j.crop[2] = w; j.crop[3] = h;
  j.key = key;
  std::lock_guard<std::mutex> lk(mu_);
  urgent_.push_back(std::move(j));
  cv_.notify_all();
}

void Library::doCrop(Job& j) {
  Result r{Result::Crop};
  r.key = j.key;
  std::wstring cache = dir_ + L"\\faces\\" + wide(hash16(j.key)) + L".jpg";
  Bytes b;
  if (readFile(cache, b) && decodeImage(b.data(), b.size(), DecodeOpts{}, r.px)) {
    post(std::move(r));
    return;
  }
  // The displayed version (an edit if there is one), decoded just big enough for the crop.
  const std::string& ref = j.f.renderRef;
  r.ok = false;
  if (readBytes(j.f, b, ref)) {
    std::string ext = ref.empty() ? j.ext : extOf(ref);
    DecodeOpts o;
    if (needsExifRotation(ext)) {
      MemSource ms(b.data(), b.size());
      o.orientation = readMeta(ms, ext, false).orientation;
    }
    double W = j.meta && j.meta->width > 0 ? j.meta->width : 4032, H = j.meta && j.meta->height > 0 ? j.meta->height : 3024;
    double wantW = j.edge / std::max(0.02, static_cast<double>(j.crop[2])), wantH = j.edge / std::max(0.02, static_cast<double>(j.crop[3]));
    double scale = std::min(1.0, std::max(wantW / W, wantH / H));
    o.longEdge = static_cast<int>(std::ceil(std::max(W, H) * scale));
    Pixels full;
    if (decodeImage(b.data(), b.size(), o, full)) {
      int x0 = std::clamp(static_cast<int>(j.crop[0] * full.w), 0, full.w - 1);
      int y0 = std::clamp(static_cast<int>(j.crop[1] * full.h), 0, full.h - 1);
      int x1 = std::clamp(static_cast<int>(std::ceil((j.crop[0] + j.crop[2]) * full.w)), x0 + 1, full.w);
      int y1 = std::clamp(static_cast<int>(std::ceil((j.crop[1] + j.crop[3]) * full.h)), y0 + 1, full.h);
      Pixels c;
      c.w = x1 - x0;
      c.h = y1 - y0;
      c.px.resize(static_cast<size_t>(c.w) * c.h * 4);
      for (int y = 0; y < c.h; y++)
        memcpy(&c.px[static_cast<size_t>(y) * c.w * 4], &full.px[(static_cast<size_t>(y0 + y) * full.w + x0) * 4], static_cast<size_t>(c.w) * 4);
      if (std::min(c.w, c.h) > j.edge) c = scaled(c, j.edge);
      Bytes jpg;
      makeDirs(dir_ + L"\\faces");
      if (encodeJpeg(c, 0.9f, jpg)) writeFileAtomic(cache, jpg.data(), jpg.size());
      r.px = std::move(c);
      r.ok = true;
    }
  }
  post(std::move(r));
}

void Library::prefetch(Item* it) {
  if (!source->remote() || it->isVideo()) return;
  std::lock_guard<std::mutex> lk(mu_);
  urgent_.push_back(jobFor(JobType::Prefetch, it, 0));
  cv_.notify_all();
}

void Library::pump(Events& ev) {
  std::vector<Result> in;
  {
    std::lock_guard<std::mutex> lk(mu_);
    in.swap(inbox_);
  }
  uint64_t gen;
  {
    std::lock_guard<std::mutex> lk(mu_);
    gen = gen_;
  }
  for (auto& r : in) {
    switch (r.kind) {
      case Result::Files:
        if (r.gen == gen) {
          // A Photos source lists everything in one batch, so the model and the indexes agree.
          if (auto p = source->photos()) photos = p;
          addFiles(std::move(r.files));
        }
        break;
      case Result::ListDone:
        if (r.gen == gen) {
          if (rearrange_) {
            arrange(items, shown);
            for (auto& it : items) it->refresh();
            rearrange_ = false;
            ev.changed = true;
            revision++;
          }
          finishListing(r.ok, r.error);
          ev.changed = true;
        }
        break;
      case Result::Meta:
        if (r.item && r.meta) {
          r.item->meta = r.meta;
          r.item->refresh();
          if (r.item->liveParent) r.item->liveParent->refresh();
          dirty_ = true;
          ev.changed = true;
          revision++;
        }
        break;
      case Result::ThumbSaved:
        if (r.item) {
          r.item->thumbOnDisk = true;
          indexDone++;
          dirty_ = true;
        }
        break;
      case Result::Thumb:
        if (r.item) ev.thumbs.push_back({r.item, std::move(r.px)});
        break;
      case Result::Full:
        ev.full.push_back({r.item, std::move(r.px), r.fullW, r.fullH, !r.ok});
        break;
      case Result::Local:
        ev.local.push_back({r.item, r.path, !r.ok});
        break;
      case Result::Tags:
        ev.tags.push_back({r.item, std::move(r.tags)});
        break;
      case Result::Crop:
        ev.crops.push_back({r.key, std::move(r.px)});
        break;
      case Result::Done: {
        std::lock_guard<std::mutex> lk(mu_);
        inFlight_.erase(r.item);
        break;
      }
    }
  }
  // While listing, fold new files in a few times a second rather than on every batch.
  double now = nowSec();
  if (rearrange_ && now - lastArrange_ > (listing ? 0.6 : 0.0)) {
    lastArrange_ = now;
    rearrange_ = false;
    arrange(items, shown);
    for (auto& it : items) it->refresh();
    ev.changed = true;
    revision++;
  }
  save();
}

// ---- workers ------------------------------------------------------------------------------
void Library::worker(int n) {
  nameThread((L"worker " + std::to_wstring(n)).c_str());
  ComInit com;
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
  for (;;) {
    Job j;
    {
      std::unique_lock<std::mutex> lk(mu_);
      for (;;) {
        if (stop_) return;
        auto take = [&](auto& q, bool front) -> bool {
          while (!q.empty()) {
            Job c = front ? q.front() : q.back();
            if (front) q.erase(q.begin()); else q.pop_back();
            if (c.type == JobType::Thumb || c.type == JobType::Index) {
              if (inFlight_.count(c.item)) continue;  // someone is already on it
              inFlight_.insert(c.item);
            }
            j = std::move(c);
            return true;
          }
          return false;
        };
        if (take(urgent_, true) || take(visible_, true) || (backgroundOn_ && take(background_, true))) break;
        cv_.wait(lk);
      }
    }
    try {
      run(j);
    } catch (...) {
      logLine("worker: exception on %s", j.f.path.c_str());
    }
    if (j.type == JobType::Thumb || j.type == JobType::Index) {
      // Cleared when the UI has applied the results (pump), so it never asks twice.
      Result r{Result::Done};
      r.item = j.item;
      post(std::move(r));
    }
  }
}

bool Library::readBytes(const SourceFile& f, Bytes& out, const std::string& ref) {
  std::string key = ref.empty() ? f.path : ref;
  {
    std::lock_guard<std::mutex> lk(preMu_);
    for (auto& p : pre_)
      if (p.first == key) { out = *p.second; return true; }
  }
  std::wstring local = localCachePath(f);
  if (ref.empty() && fileExists(local) && fileSize(local) == f.size) return readFile(local, out);
  return source->read(f, out, ref);
}

void Library::run(Job& j) {
  switch (j.type) {
    case JobType::Thumb:
    case JobType::Index:
      doThumb(j);
      break;
    case JobType::Crop:
      doCrop(j);
      break;
    case JobType::Prefetch: {
      std::string key = j.f.renderRef.empty() ? j.f.path : j.f.renderRef;
      {
        std::lock_guard<std::mutex> lk(preMu_);
        for (auto& p : pre_)
          if (p.first == key) return;
      }
      auto b = std::make_shared<Bytes>();
      if (!source->read(j.f, *b, j.f.renderRef)) return;
      std::lock_guard<std::mutex> lk(preMu_);
      preBytes_ += b->size();
      pre_.emplace_back(key, b);
      while (pre_.size() > 1 && (pre_.size() > 8 || preBytes_ > 300u * 1024 * 1024)) {
        preBytes_ -= pre_.front().second->size();
        pre_.pop_front();
      }
      break;
    }
    case JobType::Full: {
      Result r{Result::Full};
      r.item = j.item;
      Bytes b;
      std::wstring local = source->localPath(j.f);
      const std::string& ref = j.f.renderRef;
      DecodeOpts o;
      o.longEdge = j.edge;
      bool ok = false;
      if (!local.empty() && ref.empty()) {
        if (needsExifRotation(j.ext)) {
          FileSource fs(local);
          o.orientation = readMeta(fs, j.ext, false).orientation;
        }
        ok = decodeImageFile(local, o, r.px, &r.fullW, &r.fullH);
      } else if (readBytes(j.f, b, ref)) {
        std::string ext = ref.empty() ? j.ext : extOf(ref);
        if (needsExifRotation(ext)) {
          MemSource ms(b.data(), b.size());
          o.orientation = readMeta(ms, ext, false).orientation;
        }
        ok = decodeImage(b.data(), b.size(), o, r.px, &r.fullW, &r.fullH);
      }
      r.ok = ok;
      post(std::move(r));
      break;
    }
    case JobType::Local: {
      Result r{Result::Local};
      r.item = j.item;
      std::wstring local = source->localPath(j.f);
      if (local.empty()) {
        local = localCachePath(j.f);
        if (!(fileExists(local) && fileSize(local) == j.f.size)) {
          makeDirs(fileDir_);
          trimFileCache();
          r.ok = source->copyTo(j.f, local, nullptr);
        }
      }
      r.path = local;
      // Videos from a device are only fully read now: pick up their metadata on the way.
      if (r.ok && (!j.meta || !j.meta->complete)) {
        FileSource fs(local);
        auto m = std::make_shared<Meta>(readMeta(fs, j.ext, false).meta);
        if (!m->taken) m->taken = j.f.modified;
        if (j.meta) {
          m->albums = j.meta->albums;
          m->people = j.meta->people;
          m->favorite = j.meta->favorite;
          m->title = j.meta->title;
        }
        Result mr{Result::Meta};
        mr.item = j.item;
        mr.meta = m;
        post(std::move(mr));
      }
      post(std::move(r));
      break;
    }
    case JobType::Tags: {
      Result r{Result::Tags};
      r.item = j.item;
      std::wstring local = source->localPath(j.f);
      std::wstring cached = localCachePath(j.f);
      if (local.empty() && fileExists(cached) && fileSize(cached) == j.f.size) local = cached;
      if (!local.empty()) {
        FileSource fs(local);
        r.tags = readMeta(fs, j.ext, true).tags;
      } else if (kindOf(j.ext) != MediaKind::Video) {
        Bytes b;
        if (readBytes(j.f, b)) {
          MemSource ms(b.data(), b.size());
          r.tags = readMeta(ms, j.ext, true).tags;
        }
      }
      post(std::move(r));
      break;
    }
  }
}

void Library::doThumb(Job& j) {
  bool show = j.type == JobType::Thumb;
  if (j.thumbOnDisk && !j.needIndex) {
    if (!show) return;
    Pixels p;
    DecodeOpts o;
    o.shortEdge = std::min(j.edge, kThumbCacheEdge);
    if (decodeImageFile(thumbPath(j.f), o, p)) {
      Result r{Result::Thumb};
      r.item = j.item;
      r.px = std::move(p);
      post(std::move(r));
      return;
    }
    // The cached file is unreadable: make it again.
    DeleteFileW(thumbPath(j.f).c_str());
  }
  Pixels thumb;
  bool ok = indexFile(j, &thumb);
  if (show && ok && !thumb.empty()) {
    Result r{Result::Thumb};
    r.item = j.item;
    r.px = std::min(thumb.w, thumb.h) > j.edge * 1.25 ? scaled(thumb, j.edge) : std::move(thumb);
    post(std::move(r));
  } else if (!show && ok && j.item->thumbWanted) {
    // The background indexer got here first and the grid is waiting for it.
    Result r{Result::Thumb};
    r.item = j.item;
    r.px = std::move(thumb);
    post(std::move(r));
  }
}

// Reads the file once for metadata and a thumbnail, and caches both.
bool Library::indexFile(Job& j, Pixels* thumbOut) {
  std::shared_ptr<Meta> meta = j.meta ? std::make_shared<Meta>(*j.meta) : nullptr;
  Pixels thumb;
  bool isVideo = kindOf(j.ext) == MediaKind::Video;
  std::wstring local = source->localPath(j.f);
  bool fromSourceMeta = meta && meta->complete;  // e.g. a Mac's Photos library already said everything

  if (!j.f.thumbRef.empty()) {
    // The source keeps a preview (a Photos derivative): small, already edited and rotated.
    Bytes b;
    if (source->read(j.f, b, j.f.thumbRef)) {
      DecodeOpts o;
      o.shortEdge = kThumbCacheEdge;
      std::string ext = extOf(j.f.thumbRef);
      if (needsExifRotation(ext)) {
        MemSource ms(b.data(), b.size());
        o.orientation = readMeta(ms, ext, false).orientation;
      }
      decodeImage(b.data(), b.size(), o, thumb);
    }
  }
  if (isVideo) {
    if (!local.empty()) {
      if (!fromSourceMeta) {
        FileSource fs(local);
        meta = std::make_shared<Meta>(readMeta(fs, j.ext, false).meta);
      }
      if (thumb.empty()) shellThumbnail(local, kThumbCacheEdge * 2, thumb);
      if (!thumb.empty()) thumb = scaled(thumb, kThumbCacheEdge);
    } else if (thumb.empty()) {
      // A device video: don't pull gigabytes to index it. The phone's own thumbnail will do;
      // the full metadata is read when the video is opened.
      Bytes b;
      if (source->quickThumb(j.f, b)) decodeImage(b.data(), b.size(), DecodeOpts{kThumbCacheEdge, 0, 1}, thumb);
    }
    if (!meta) meta = std::make_shared<Meta>();
    if (!meta->taken) meta->taken = j.f.modified;
  } else if (thumb.empty() || !fromSourceMeta) {
    Bytes b;
    bool haveBytes = false;
    std::unique_ptr<ByteSource> bs;
    if (!local.empty()) {
      auto fs = std::make_unique<FileSource>(local);
      if (fs->ok()) bs = std::move(fs);
    } else {
      haveBytes = readBytes(j.f, b);
      if (haveBytes) bs = std::make_unique<MemSource>(b.data(), b.size());
    }
    if (!bs) return false;
    MetaResult mr = readMeta(*bs, j.ext, false);
    if (!fromSourceMeta) {
      auto keep = meta;
      meta = std::make_shared<Meta>(mr.meta);
      if (keep) {  // whatever the source told us that the file does not
        meta->albums = keep->albums;
        meta->people = keep->people;
        meta->favorite = keep->favorite;
        meta->title = keep->title;
      }
    }
    if (!meta->taken) meta->taken = j.f.modified;
    if (thumb.empty()) {
      DecodeOpts o;
      o.shortEdge = kThumbCacheEdge;
      o.orientation = needsExifRotation(j.ext) ? mr.orientation : 1;
      bool ok = local.empty() ? decodeImage(b.data(), b.size(), o, thumb) : decodeImageFile(local, o, thumb);
      if (!ok && !local.empty()) shellThumbnail(local, kThumbCacheEdge * 2, thumb);
    }
    if (!thumb.empty()) {
      if (meta->width == 0 || meta->height == 0) {
        // Only the aspect ratio is reliable from a scaled decode; keep EXIF numbers when present.
        meta->width = thumb.w;
        meta->height = thumb.h;
      } else if ((thumb.w > thumb.h) != (meta->width > meta->height) && thumb.w != thumb.h) {
        std::swap(meta->width, meta->height);
      }
    }
  }
  if (!thumb.empty()) {
    Bytes jpg;
    if (encodeJpeg(thumb, 0.84f, jpg) && writeFileAtomic(thumbPath(j.f), jpg.data(), jpg.size())) {
      Result r{Result::ThumbSaved};
      r.item = j.item;
      post(std::move(r));
    }
  }
  if (meta) {
    Result r{Result::Meta};
    r.item = j.item;
    r.meta = meta;
    post(std::move(r));
  }
  if (thumbOut) *thumbOut = std::move(thumb);
  return true;
}

void Library::trimFileCache() {
  // Keep the downloaded-file cache (all sources) under 4 GB, oldest first.
  std::wstring root = appDir() + L"\\files";
  struct F { std::wstring path; int64_t size; FILETIME used; };
  std::vector<F> all;
  int64_t total = 0;
  WIN32_FIND_DATAW d;
  HANDLE hd = FindFirstFileW((root + L"\\*").c_str(), &d);
  if (hd == INVALID_HANDLE_VALUE) return;
  do {
    if (!(d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || d.cFileName[0] == L'.') continue;
    std::wstring sub = root + L"\\" + d.cFileName;
    WIN32_FIND_DATAW f;
    HANDLE hf = FindFirstFileW((sub + L"\\*").c_str(), &f);
    if (hf == INVALID_HANDLE_VALUE) continue;
    do {
      if (f.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
      int64_t sz = (int64_t(f.nFileSizeHigh) << 32) | f.nFileSizeLow;
      all.push_back({sub + L"\\" + f.cFileName, sz, f.ftLastWriteTime});
      total += sz;
    } while (FindNextFileW(hf, &f));
    FindClose(hf);
  } while (FindNextFileW(hd, &d));
  FindClose(hd);
  const int64_t budget = 4LL << 30;
  if (total <= budget) return;
  std::sort(all.begin(), all.end(), [](const F& a, const F& b) { return CompareFileTime(&a.used, &b.used) < 0; });
  for (auto& f : all) {
    if (total <= budget * 3 / 4) break;
    if (DeleteFileW(f.path.c_str())) total -= f.size;
  }
}

// ---- pairing -----------------------------------------------------------------------------
void Library::arrange(std::vector<std::unique_ptr<Item>>& all, std::vector<Item*>& shown) {
  for (auto& i : all) {
    i->live = nullptr;
    i->liveParent = nullptr;
    i->aae = nullptr;
    i->hasEdit = false;
  }
  std::unordered_map<std::string, std::vector<Item*>> groups;
  for (auto& up : all) {
    Item* i = up.get();
    if (i->gone) continue;
    std::string key;
    if (!i->f.group.empty()) key = "g|" + i->f.group;
    else if (!i->number.empty()) key = lower(dirName(i->f.path)) + "|" + i->number;
    else continue;
    groups[key].push_back(i);
  }
  for (auto& g : groups) {
    auto& v = g.second;
    Item* photoO = nullptr; Item* videoO = nullptr; Item* photoE = nullptr; Item* videoE = nullptr;
    Item* aae = nullptr;
    bool anyEdit = false;
    for (Item* i : v) {
      bool e = i->editedRender;
      if (i->kind == MediaKind::Sidecar) { if (!aae) aae = i; continue; }
      if (e) anyEdit = true;
      if (i->kind == MediaKind::Photo) { if (e) { if (!photoE) photoE = i; } else if (!photoO) photoO = i; }
      if (i->kind == MediaKind::Video) { if (e) { if (!videoE) videoE = i; } else if (!videoO) videoO = i; }
    }
    if (photoO && videoO) { photoO->live = videoO; videoO->liveParent = photoO; }
    if (photoE && videoE) { photoE->live = videoE; videoE->liveParent = photoE; }
    Item* main = photoO ? photoO : videoO;
    if (main) {
      if (aae) main->aae = aae;
      if (anyEdit) main->hasEdit = true;
    }
  }
  shown.clear();
  for (auto& up : all) {
    Item* i = up.get();
    if (i->gone || i->liveParent) continue;
    if (i->kind == MediaKind::Photo || i->kind == MediaKind::Video) shown.push_back(i);
  }
}

}  // namespace cr
