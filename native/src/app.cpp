// Camera Roll, native: a Win32 window drawn with Direct2D on its own render thread.
// The window thread only gathers input and runs the few things that need it (file dialogs,
// device notifications); everything else, the photo library included, lives on the render
// thread, which draws whenever something changed and every refresh while anything moves.
#include "exporter.h"
#include "library.h"
#include "mac.h"
#include "ui.h"
#include "video.h"

#include <dbt.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <windowsx.h>

#include <cmath>
#include <map>
#include <set>
#include <thread>

using namespace cr;
using namespace ui;

static const char* kVersion = "1.0.0";

// ---- cross-thread plumbing ---------------------------------------------------------------------
static HWND g_hwnd;
static HANDLE g_wakeEvent;
static std::atomic<bool> g_quit{false};
static std::atomic<bool> g_devicesChanged{true};
static std::atomic<LPCWSTR> g_cursor{IDC_ARROW};
constexpr UINT WM_APP_REQ = WM_APP + 1;
constexpr UINT WM_APP_CURSOR = WM_APP + 2;

static void wake() { SetEvent(g_wakeEvent); }
static std::wstring g_argFolder;  // a folder named on the command line

static std::mutex g_postMu;
static std::vector<std::function<void()>> g_posted;
/** Run on the render thread at the start of the next frame (any thread may call). */
static void onUi(std::function<void()> fn) {
  {
    std::lock_guard<std::mutex> lk(g_postMu);
    g_posted.push_back(std::move(fn));
  }
  wake();
}
/** Run on a background thread with COM. */
static void background(std::function<void()> fn) {
  std::thread([fn = std::move(fn)] {
    ComInit com;
    fn();
  }).detach();
}

// Window-thread requests (dialogs need the window's thread).
enum ReqKind { RQ_PICK_FOLDER = 1, RQ_PICK_EXPORT, RQ_SHELL_OPEN, RQ_REVEAL };
struct Req {
  int kind;
  std::wstring arg;
};
static void request(int kind, std::wstring arg = {}) {
  auto* r = new Req{kind, std::move(arg)};
  if (!PostMessageW(g_hwnd, WM_APP_REQ, 0, reinterpret_cast<LPARAM>(r))) delete r;
}

// ---- settings ----------------------------------------------------------------------------------
struct Settings {
  int size = 1;  // 0 S, 1 M, 2 L, 3 XL
  int sort = 0;  // newest, oldest, name, largest
  int group = 0; // month, day, year, folder, none
  bool details = true;
  std::vector<std::wstring> recent;
  std::vector<MacHost> macs;
  std::wstring exportDir;
  int naming = 1, layout = 2;
  bool companions = true;
  std::string lastSource;
  WINDOWPLACEMENT place{};
  bool havePlace = false;
};
static Settings S;

static std::wstring settingsPath() { return appDir() + L"\\native-settings.json"; }
static void loadSettings() {
  std::string t;
  if (!readFile(settingsPath(), t)) return;
  Json j = parseJson(t);
  S.size = std::clamp(static_cast<int>(j["size"].i64(1)), 0, 3);
  S.sort = std::clamp(static_cast<int>(j["sort"].i64(0)), 0, 3);
  S.group = std::clamp(static_cast<int>(j["group"].i64(0)), 0, 4);
  S.details = j["details"].boolean(true);
  for (auto& r : j["recent"].a) S.recent.push_back(wide(r.str()));
  for (auto& m : j["macs"].a) {
    MacHost h;
    h.name = m["name"].str();
    h.host = m["host"].str();
    h.port = static_cast<int>(m["port"].i64(22));
    h.user = m["user"].str();
    h.address = m["address"].str();
    h.model = m["model"].str();
    if (!h.host.empty()) S.macs.push_back(h);
  }
  S.exportDir = wide(j["exportDir"].str());
  S.naming = static_cast<int>(j["naming"].i64(1));
  S.layout = static_cast<int>(j["layout"].i64(2));
  S.companions = j["companions"].boolean(true);
  S.lastSource = j["lastSource"].str();
  const Json& p = j["window"];
  if (p.type == Json::Obj) {
    S.place.length = sizeof S.place;
    S.place.showCmd = p["max"].boolean() ? SW_SHOWMAXIMIZED : SW_SHOWNORMAL;
    S.place.rcNormalPosition = {static_cast<LONG>(p["l"].i64()), static_cast<LONG>(p["t"].i64()),
                                static_cast<LONG>(p["r"].i64()), static_cast<LONG>(p["b"].i64())};
    S.havePlace = S.place.rcNormalPosition.right > S.place.rcNormalPosition.left;
  }
}
static void saveSettings() {
  JsonOut o;
  o.beginObj();
  o.ki("size", S.size).ki("sort", S.sort).ki("group", S.group).kb("details", S.details);
  o.key("recent").beginArr();
  for (auto& r : S.recent) o.str(utf8(r));
  o.endArr();
  o.key("macs").beginArr();
  for (auto& m : S.macs) {
    o.beginObj();
    o.kv("name", m.name).kv("host", m.host).ki("port", m.port).kv("user", m.user).kv("address", m.address).kv("model", m.model);
    o.endObj();
  }
  o.endArr();
  o.kv("exportDir", utf8(S.exportDir)).ki("naming", S.naming).ki("layout", S.layout).kb("companions", S.companions);
  o.kv("lastSource", S.lastSource);
  if (S.havePlace) {
    auto& r = S.place.rcNormalPosition;
    o.key("window").beginObj();
    o.ki("l", r.left).ki("t", r.top).ki("r", r.right).ki("b", r.bottom).kb("max", S.place.showCmd == SW_SHOWMAXIMIZED);
    o.endObj();
  }
  o.endObj();
  writeFileAtomic(settingsPath(), o.out);
}

// ---- sources ---------------------------------------------------------------------------------------
struct SourceEntry {
  enum Kind { Device, Mac, Folder } kind;
  std::string id, name, sub;
  DeviceInfo dev;
  MacHost mac;
  std::wstring folder;
  bool present = true;
};
static std::vector<DeviceInfo> g_devices;
static std::vector<SourceEntry> g_sources;
static std::string g_currentId;
static std::unique_ptr<Library> g_lib;
static bool g_opening = false;
static std::string g_openError;
static std::string g_openingName;

static void rebuildSources() {
  g_sources.clear();
  for (auto& d : g_devices) {
    SourceEntry e{SourceEntry::Device};
    e.name = d.name.empty() ? "Device" : d.name;
    e.sub = d.apple ? "Connected by USB" : d.manufacturer;
    e.dev = d;
    e.id = "pnp:" + utf8(d.pnpId);
    g_sources.push_back(e);
  }
  for (auto& m : S.macs) {
    SourceEntry e{SourceEntry::Mac};
    e.name = m.name.empty() ? m.host : m.name;
    e.sub = m.host;
    e.mac = m;
    e.id = m.id();
    g_sources.push_back(e);
  }
  if (!g_argFolder.empty() &&
      std::none_of(S.recent.begin(), S.recent.end(), [](const std::wstring& f) { return _wcsicmp(f.c_str(), g_argFolder.c_str()) == 0; })) {
    SourceEntry e{SourceEntry::Folder};
    e.folder = g_argFolder;
    e.name = baseName(utf8(g_argFolder));
    e.sub = utf8(g_argFolder);
    e.id = "dir:" + lower(utf8(g_argFolder));
    g_sources.push_back(e);
  }
  for (auto& f : S.recent) {
    SourceEntry e{SourceEntry::Folder};
    e.folder = f;
    e.name = baseName(utf8(f));
    if (e.name.empty()) e.name = utf8(f);
    e.sub = utf8(f);
    e.id = "dir:" + lower(utf8(f));
    e.present = dirExists(f);
    g_sources.push_back(e);
  }
}

// ---- the view: what the grid shows -------------------------------------------------------------------
enum Filter { FL_ALL, FL_PHOTOS, FL_VIDEOS, FL_LIVE, FL_SELFIES, FL_SCREENSHOTS, FL_PANOS, FL_EDITED, FL_BURSTS, FL_RAW,
              FL_PLACES, FL_FAVS, FL_ALBUM, FL_PERSON, FL_COUNT };
static const char* kFilterName[] = {"All items", "Photos", "Videos", "Live Photos", "Selfies", "Screenshots",
                                    "Panoramas", "Edited", "Bursts", "RAW", "Places", "Favourites", "", ""};
static const wchar_t kFilterIcon[] = {ic::all, ic::photo, ic::video, ic::liveRing, ic::selfie, ic::screenshot,
                                      ic::pano, ic::edit, ic::burst, ic::raw, ic::pin, ic::heart, ic::album, ic::person};
static int g_filter = FL_ALL;
static std::string g_filterArg;  // album / person
static TextField g_search;
static std::vector<Item*> g_view;
struct Group { std::string title, sub; int start = 0, count = 0; };
static std::vector<Group> g_groups;
static int g_counts[FL_COUNT] = {};
static std::vector<std::pair<std::string, int>> g_albums, g_people;
static int64_t g_viewRev = -1;
static bool g_viewDirty = true;
static double g_viewBuiltAt = 0;

static bool passes(Item* i, int f) {
  uint32_t fl = i->flags;
  switch (f) {
    case FL_ALL: return true;
    case FL_PHOTOS: return !(fl & F_VIDEO);
    case FL_VIDEOS: return fl & F_VIDEO;
    case FL_LIVE: return fl & F_LIVE;
    case FL_SELFIES: return fl & F_SELFIE;
    case FL_SCREENSHOTS: return fl & F_SCREENSHOT;
    case FL_PANOS: return fl & F_PANO;
    case FL_EDITED: return fl & F_EDITED;
    case FL_BURSTS: return fl & F_BURST;
    case FL_RAW: return fl & F_RAW;
    case FL_PLACES: return fl & F_LOCATION;
    case FL_FAVS: return fl & F_FAVORITE;
    case FL_ALBUM: return i->meta && std::find(i->meta->albums.begin(), i->meta->albums.end(), g_filterArg) != i->meta->albums.end();
    case FL_PERSON: return i->meta && std::find(i->meta->people.begin(), i->meta->people.end(), g_filterArg) != i->meta->people.end();
  }
  return true;
}

static std::string groupKey(Item* i, int mode) {
  if (mode == 3) return i->folder;
  if (!i->taken) return "~";
  Civil c = civil(i->taken);
  if (mode == 0) return fmt("%04d-%02d", c.y, c.mo);
  if (mode == 1) return fmt("%04d-%02d-%02d", c.y, c.mo, c.d);
  if (mode == 2) return fmt("%04d", c.y);
  return "";
}
static std::string groupTitle(Item* i, int mode) {
  if (mode == 3) return i->folder.empty() ? "(top level)" : i->folder;
  if (!i->taken) return "Unknown date";
  Civil c = civil(i->taken);
  if (mode == 0) return fmt("%s %d", monthName(c.mo), c.y);
  if (mode == 1) return fmt("%s %d %s %d", dayName(c.wday), c.d, monthName(c.mo), c.y);
  if (mode == 2) return fmt("%d", c.y);
  return "";
}

static void rebuildView() {
  g_viewDirty = false;
  g_viewBuiltAt = nowSec();
  g_view.clear();
  g_groups.clear();
  for (auto& c : g_counts) c = 0;
  g_albums.clear();
  g_people.clear();
  if (!g_lib) return;
  g_viewRev = g_lib->revision;
  std::vector<std::string> terms;
  for (auto& t : split(lower(trim(g_search.value())), ' '))
    if (!t.empty()) terms.push_back(t);
  std::map<std::string, int> albums, people;
  for (Item* i : g_lib->shown) {
    for (int f = 0; f < FL_ALBUM; f++)
      if (passes(i, f)) g_counts[f]++;
    if (i->meta) {
      for (auto& a : i->meta->albums) albums[a]++;
      for (auto& p : i->meta->people) people[p]++;
    }
    if (!passes(i, g_filter)) continue;
    bool ok = true;
    if (!terms.empty()) {
      const std::string& st = i->searchText();
      for (auto& t : terms)
        if (st.find(t) == std::string::npos) { ok = false; break; }
    }
    if (ok) g_view.push_back(i);
  }
  for (auto& a : albums) g_albums.push_back(a);
  for (auto& p : people) g_people.push_back(p);
  std::sort(g_people.begin(), g_people.end(), [](auto& a, auto& b) { return a.second > b.second || (a.second == b.second && a.first < b.first); });
  auto byTaken = [](Item* a, Item* b) { return a->taken != b->taken ? a->taken > b->taken : a->f.name > b->f.name; };
  switch (S.sort) {
    case 0: std::stable_sort(g_view.begin(), g_view.end(), byTaken); break;
    case 1: std::stable_sort(g_view.begin(), g_view.end(), [&](Item* a, Item* b) { return byTaken(b, a); }); break;
    case 2: std::stable_sort(g_view.begin(), g_view.end(), [](Item* a, Item* b) { return a->f.name < b->f.name; }); break;
    case 3: std::stable_sort(g_view.begin(), g_view.end(), [](Item* a, Item* b) { return a->f.size > b->f.size; }); break;
  }
  int mode = (S.sort >= 2 && S.group <= 2) ? 4 : S.group;  // date groups only make sense sorted by date
  if (mode == 4) {
    if (!g_view.empty()) g_groups.push_back({"", "", 0, static_cast<int>(g_view.size())});
  } else {
    std::string last = "\x01";
    for (int i = 0; i < static_cast<int>(g_view.size()); i++) {
      std::string k = groupKey(g_view[i], mode);
      if (k != last || g_groups.empty()) {
        g_groups.push_back({groupTitle(g_view[i], mode), "", i, 0});
        last = k;
      }
      g_groups.back().count++;
    }
  }
  for (auto& g : g_groups) {
    int v = 0;
    for (int i = g.start; i < g.start + g.count; i++) v += g_view[i]->isVideo();
    int p = g.count - v;
    if (v && p) g.sub = plural(p, "photo", "photos") + ", " + plural(v, "video", "videos");
    else if (v) g.sub = plural(v, "video", "videos");
    else g.sub = plural(p, "photo", "photos");
  }
}

// ---- grid layout ------------------------------------------------------------------------------------
static const float kCell[] = {104, 160, 236, 340};
struct Row {
  float y, h;
  int group;
  int first, count;
  bool header;
};
static std::vector<Row> g_rows;
static float g_contentH = 0, g_layoutW = -1, g_layoutCell = -1;
static int g_cols = 1;
static float g_cellW = 160;
static int64_t g_layoutViewStamp = -1;
static int64_t g_viewStamp = 0;
static float g_scroll = 0, g_scrollTarget = 0;
static double g_scrolledAt = 0;
constexpr float kGap = 3, kPad = 18, kHeaderH = 50;

static void layoutGrid(float width, float cell) {
  g_layoutW = width;
  g_layoutCell = cell;
  g_layoutViewStamp = g_viewStamp;
  g_rows.clear();
  float avail = width - kPad * 2;
  g_cols = std::max(1, static_cast<int>((avail + kGap) / (cell + kGap)));
  g_cellW = (avail - (g_cols - 1) * kGap) / g_cols;
  float y = 6;
  bool headers = !(g_groups.size() == 1 && g_groups[0].title.empty());
  for (int gi = 0; gi < static_cast<int>(g_groups.size()); gi++) {
    auto& g = g_groups[gi];
    if (headers) {
      g_rows.push_back({y, kHeaderH, gi, g.start, 0, true});
      y += kHeaderH;
    }
    for (int i = 0; i < g.count; i += g_cols) {
      int n = std::min(g_cols, g.count - i);
      g_rows.push_back({y, g_cellW + kGap, gi, g.start + i, n, false});
      y += g_cellW + kGap;
    }
    y += 10;
  }
  g_contentH = y + 30;
}

// ---- thumbnails on the GPU ----------------------------------------------------------------------------
struct Tex {
  ComPtr<ID2D1Bitmap> bmp;
  size_t bytes = 0;
  uint32_t used = 0;
};
static std::unordered_map<Item*, Tex> g_tex;
static size_t g_texBytes = 0;
static uint32_t g_texGen = 0;
static const size_t kTexBudget = 640ull << 20;

static ComPtr<ID2D1Bitmap> upload(const Pixels& p) {
  ComPtr<ID2D1Bitmap> b;
  if (p.empty() || !G.dc) return b;
  auto props = D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
  G.dc->CreateBitmap(D2D1::SizeU(p.w, p.h), p.px.data(), p.w * 4, props, &b);
  return b;
}
static ID2D1Bitmap* thumbOf(Item* it) {
  auto t = g_tex.find(it);
  if (t == g_tex.end()) return nullptr;
  t->second.used = G.frame;
  return t->second.bmp.Get();
}
static void dropAllTextures() {
  for (auto& t : g_tex) if (g_lib) g_lib->forgetThumb(t.first);
  g_tex.clear();
  g_texBytes = 0;
}
static void trimTextures() {
  if (g_texBytes <= kTexBudget) return;
  std::vector<std::pair<uint32_t, Item*>> lru;
  for (auto& t : g_tex)
    if (t.second.used + 2 < G.frame) lru.push_back({t.second.used, t.first});
  std::sort(lru.begin(), lru.end());
  for (auto& l : lru) {
    if (g_texBytes <= kTexBudget * 3 / 4) break;
    auto it = g_tex.find(l.second);
    g_texBytes -= it->second.bytes;
    g_tex.erase(it);
    if (g_lib) g_lib->forgetThumb(l.second);
  }
}

// ---- selection ------------------------------------------------------------------------------------------
static int g_focus = -1, g_anchor = -1;
static void clearSelection() {
  if (!g_lib) return;
  for (Item* i : g_lib->shown) i->selected = false;
}
static int selectedCount(int64_t* bytes = nullptr) {
  int n = 0;
  int64_t b = 0;
  for (Item* i : g_view)
    if (i->selected) { n++; b += i->f.size; }
  if (bytes) *bytes = b;
  return n;
}
static std::vector<Item*> selectedItems() {
  std::vector<Item*> v;
  for (Item* i : g_view)
    if (i->selected) v.push_back(i);
  return v;
}

// ---- viewer ---------------------------------------------------------------------------------------------------
struct Viewer {
  bool open = false;
  int index = -1;
  Item* item = nullptr;
  float t = 0;           // open/close animation
  bool closing = false;
  R from;                // tile it opened from
  float zoom = 1, zoomTarget = 1;
  float panX = 0, panY = 0;
  bool info = false;
  double lastMove = 0;
  float slide = 0;       // -1..1, eases to 0 when stepping
  std::map<Item*, ComPtr<ID2D1Bitmap>> full;  // decoded full images (a few)
  std::vector<Item*> fullOrder;
  std::set<Item*> fullWanted;
  std::map<Item*, std::pair<int, int>> fullSize;
  std::set<Item*> fullFailed;
  VideoPlayer player;
  Item* playerFor = nullptr;
  bool playingLive = false;
  bool wantLocal = false;
  std::map<Item*, std::wstring> localPath;
  std::set<Item*> localFailed;
  std::map<Item*, std::vector<Tag>> tags;
  std::set<Item*> tagsWanted;
  float scrubDrag = -1;
} V;

// ---- dialogs and status ----------------------------------------------------------------------------------------
enum Dialog { DLG_NONE, DLG_EXPORT, DLG_ADD_MAC };
static int g_dialog = DLG_NONE;
static int g_menu = 0;  // 1 sort, 2 group, 3 source context
static R g_menuAnchor;
static std::string g_toast;
static double g_toastAt = -100;
static std::shared_ptr<ExportState> g_export;
static std::wstring g_exportDest;
static std::vector<Item*> g_exportItems;

static void toast(const std::string& s) {
  g_toast = s;
  g_toastAt = nowSec();
}

struct AddMacState {
  std::vector<MacHost> found;
  bool discovering = false;
  int pick = -1;
  TextField host, user, password;
  int stage = 0;  // 0 choose, 1 checking, 2 needs key, 3 installing, 4 message
  std::string message;
  bool messageBad = false;
  MacHost target;
  int gen = 0;  // bumped when a pending check is abandoned
} g_add;

// ---- opening sources ------------------------------------------------------------------------------------------
static void closeViewer();
static void openSource(const SourceEntry& e) {
  if (g_currentId == e.id && g_lib) return;
  closeViewer();
  dropAllTextures();
  g_lib.reset();
  g_view.clear();
  g_groups.clear();
  g_rows.clear();
  g_layoutW = -1;
  g_scroll = g_scrollTarget = 0;
  g_focus = g_anchor = -1;
  g_filter = FL_ALL;
  g_openError.clear();
  g_currentId = e.id;
  g_openingName = e.name;
  S.lastSource = e.id;
  g_opening = true;
  g_viewDirty = true;
  std::string id = e.id;
  if (e.kind == SourceEntry::Folder) {
    g_lib = std::make_unique<Library>(openFolder(e.folder));
    g_lib->refresh();
    g_opening = false;
    return;
  }
  if (e.kind == SourceEntry::Mac) {
    g_lib = std::make_unique<Library>(openMac(e.mac));
    g_lib->refresh();
    g_opening = false;
    return;
  }
  DeviceInfo d = e.dev;
  background([d, id] {
    std::string err;
    auto src = openDevice(d, err);
    onUi([src, err, id] {
      if (g_currentId != id) return;
      g_opening = false;
      if (!src) { g_openError = err; return; }
      g_lib = std::make_unique<Library>(src);
      g_lib->refresh();
      g_viewDirty = true;
    });
  });
}

static void addRecentFolder(const std::wstring& f) {
  auto it = std::find_if(S.recent.begin(), S.recent.end(), [&](const std::wstring& x) { return _wcsicmp(x.c_str(), f.c_str()) == 0; });
  if (it != S.recent.end()) S.recent.erase(it);
  S.recent.insert(S.recent.begin(), f);
  if (S.recent.size() > 6) S.recent.resize(6);
  rebuildSources();
  saveSettings();
}

static void scanDevices() {
  background([] {
    auto all = listDevices();
    std::vector<DeviceInfo> keep;
    for (auto& d : all) {
      // Drives already have a letter; only phones and cameras belong here.
      std::wstring l = lowerW(d.pnpId);
      if (l.find(L"usbstor") != std::wstring::npos || l.find(L"scsi") != std::wstring::npos) continue;
      if (d.name.size() == 3 && d.name[1] == ':') continue;
      keep.push_back(d);
    }
    onUi([keep] {
      bool hadCurrent = false;
      for (auto& d : g_devices)
        if ("pnp:" + utf8(d.pnpId) == g_currentId) hadCurrent = true;
      g_devices = keep;
      rebuildSources();
      bool stillThere = false;
      for (auto& d : g_devices)
        if ("pnp:" + utf8(d.pnpId) == g_currentId) stillThere = true;
      if (hadCurrent && !stillThere) {
        // The phone went away: keep what was cached on screen; reads will fail gracefully.
        toast("The phone was disconnected.");
      }
      // A phone just plugged in, and nothing else open (or it was last used): open it.
      for (auto& e : g_sources) {
        if (e.kind != SourceEntry::Device || !e.dev.apple) continue;
        if (!g_lib && !g_opening) { openSource(e); break; }
      }
    });
  });
}

// ---- viewer logic ---------------------------------------------------------------------------------------------------------
static R tileRect(int index);
static void ensureVisible(int index);

static void requestFullFor(Item* it, bool priority) {
  if (!it || it->isVideo() || V.full.count(it) || V.fullWanted.count(it) || V.fullFailed.count(it) || !g_lib) return;
  V.fullWanted.insert(it);
  g_lib->wantFull(it, priority ? 8192 : 4096);
}

static void viewerShow(int index) {
  if (index < 0 || index >= static_cast<int>(g_view.size())) return;
  int prev = V.index;
  V.index = index;
  V.item = g_view[index];
  V.zoom = V.zoomTarget = 1;
  V.panX = V.panY = 0;
  if (prev >= 0 && prev != index) V.slide = index > prev ? 1.f : -1.f;
  V.player.close();
  V.playerFor = nullptr;
  V.playingLive = false;
  g_focus = g_anchor = index;
  Item* it = V.item;
  if (it->isVideo()) {
    if (!V.localPath.count(it) && !V.localFailed.count(it)) g_lib->wantLocal(it);
  } else {
    requestFullFor(it, true);
  }
  for (int d : {1, -1, 2}) {
    int n = index + d;
    if (n < 0 || n >= static_cast<int>(g_view.size())) continue;
    Item* nb = g_view[n];
    if (g_lib->source->remote()) g_lib->prefetch(nb);
    else if (d != 2) requestFullFor(nb, false);
  }
  if (V.info && !V.tags.count(it) && !V.tagsWanted.count(it)) {
    V.tagsWanted.insert(it);
    g_lib->wantTags(it);
  }
}

static void openViewer(int index) {
  if (index < 0 || index >= static_cast<int>(g_view.size())) return;
  ensureVisible(index);
  V.from = tileRect(index);
  V.open = true;
  V.closing = false;
  V.index = -1;
  animSet(hid("viewer-t"), 0);
  V.lastMove = now();
  viewerShow(index);
}
static void closeViewer() {
  V.player.close();
  V.playerFor = nullptr;
  V.open = false;
  V.closing = false;
  V.item = nullptr;
  V.index = -1;
  V.full.clear();
  V.fullOrder.clear();
  V.fullWanted.clear();
  V.fullFailed.clear();
  V.fullSize.clear();
  V.tags.clear();
  V.tagsWanted.clear();
}
static void startCloseViewer() {
  if (!V.open) return;
  if (V.index >= 0) ensureVisible(V.index);
  V.closing = true;
  V.player.pause();
}

// ---- export ---------------------------------------------------------------------------------------------------------------
static void openExport(std::vector<Item*> items) {
  if (items.empty()) return;
  g_exportItems = std::move(items);
  g_exportDest = S.exportDir;
  if (g_exportDest.empty()) {
    PWSTR p = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Pictures, 0, nullptr, &p))) g_exportDest = std::wstring(p) + L"\\Camera Roll";
    CoTaskMemFree(p);
  }
  g_dialog = DLG_EXPORT;
}
static void startExportNow() {
  ExportOptions o;
  o.dest = g_exportDest;
  o.naming = S.naming;
  o.layout = S.layout;
  o.companions = S.companions;
  S.exportDir = g_exportDest;
  saveSettings();
  g_export = std::make_shared<ExportState>();
  startExport(g_lib->source, exportList(g_exportItems, o), o, g_export);
  g_dialog = DLG_NONE;
}

// ---- drawing helpers --------------------------------------------------------------------------------------------------------
static float g_sidebarW = 252, g_detailsW = 0;
constexpr float kHeaderTop = 64, kStatusH = 36;
static R g_gridR;

static void sectionLabel(float x, float y, const std::string& s) { text(x, y, F_CAPS, col(pal::ink3), upper(s)); }

static void liveGlyph(float cx, float cy, float r, const Color& c) {
  ring(cx, cy, r, c, 1.2f);
  ring(cx, cy, r * 0.62f, c, 1.2f);
  circle(cx, cy, r * 0.28f, c);
}

static bool navRow(const R& r, wchar_t glyph, const std::string& label, const std::string& right, bool sel, bool dim = false,
                   uint64_t salt = 0) {
  bool hv = hover(r);
  float h = anim(hid(label.c_str(), salt + static_cast<uint64_t>(r.y * 3)), hv ? 1.f : 0.f, 22.f);
  float s = anim(hid(label.c_str(), salt + 77 + static_cast<uint64_t>(r.y * 3)), sel ? 1.f : 0.f, 18.f);
  rfill(r, 6, mix(col(0xFFFFFF, 0.055f * h), col(0xFFFFFF, 0.10f), s));
  if (s > 0.01f) rfill({r.x + 1, r.cy() - 8 * s, 3, 16 * s}, 1.5f, col(pal::accent, s));
  Color ink = dim ? col(pal::ink3) : mix(col(pal::ink2), col(pal::ink), std::max(h, s));
  if (glyph == ic::liveRing) liveGlyph(r.x + 20, r.cy(), 7, sel ? col(pal::accent) : ink);
  else if (glyph) icon(r.x + 20, r.cy(), glyph, 14, sel ? col(pal::accent) : ink);
  float tx = r.x + (glyph ? 38 : 12);
  float rw = right.empty() ? 0 : textW(F_SMALL, right) + 10;
  text(tx, r.cy() - lineH(F_BODY) / 2, F_BODY, ink, fit(F_BODY, label, r.w - (tx - r.x) - rw - 6));
  if (!right.empty()) text(r.r() - 10, r.cy() - lineH(F_SMALL) / 2, F_SMALL, col(pal::ink3), right, 2);
  if (hv) cursor(IDC_HAND);
  return clicked(r);
}

static float g_sideScroll = 0, g_sideScrollT = 0;

static void drawSidebar() {
  R side{0, 0, g_sidebarW, G.H};
  if (!G.mica) fill(side, col(0x12151D));
  else fill(side, col(0x0B0D12, 0.35f));
  float x = 12, w = g_sidebarW - 24;
  bool hv = hover(side);
  if (hv && in.wheel != 0) { g_sideScrollT -= in.wheel * 80; in.wheel = 0; }
  float y = 16 - g_sideScroll;
  pushClip(side);
  // app mark
  text(x + 8, y, F_H2, col(pal::ink), "Camera Roll");
  y += 40;

  sectionLabel(x + 8, y, "Sources");
  y += 24;
  for (auto& e : g_sources) {
    wchar_t g = e.kind == SourceEntry::Device ? ic::phone : e.kind == SourceEntry::Mac ? ic::pc : ic::folder;
    bool sel = e.id == g_currentId;
    std::string right;
    if (sel && g_lib && g_lib->listing) right = "\xE2\x80\xA6";
    R r{x, y, w, 34};
    if (navRow(r, g, e.name, right, sel, !e.present, 1)) {
      if (e.kind == SourceEntry::Folder && !e.present) toast("That folder is not there any more.");
      else openSource(e);
    }
    if (rightClicked(r) && e.kind != SourceEntry::Device) {
      g_menu = 3;
      g_menuAnchor = r;
      g_add.target = e.mac;
      g_add.message = e.id;  // which entry the menu is for
    }
    if (hover(r)) tooltip(e.sub);
    y += 36;
  }
  if (navRow({x, y, w, 34}, ic::add, "Add a Mac\xE2\x80\xA6", "", false, false, 2)) {
    g_dialog = DLG_ADD_MAC;
    { int keep = g_add.gen; g_add = AddMacState{}; g_add.gen = keep + 1; }
    g_add.user.set(lower(utf8([] { wchar_t u[128] = L""; DWORD n = 128; GetUserNameW(u, &n); return std::wstring(u); }())));
    g_add.discovering = true;
    background([] {
      auto found = discoverMacs(2500);
      onUi([found] { g_add.found = found; g_add.discovering = false; if (g_add.pick < 0 && !found.empty()) g_add.pick = 0; });
    });
  }
  y += 36;
  if (navRow({x, y, w, 34}, ic::open, "Open folder\xE2\x80\xA6", "", false, false, 3)) request(RQ_PICK_FOLDER);
  y += 48;

  if (g_lib) {
    sectionLabel(x + 8, y, "Library");
    y += 24;
    for (int f = 0; f < FL_ALBUM; f++) {
      if (f != FL_ALL && g_counts[f] == 0) continue;
      if (navRow({x, y, w, 32}, kFilterIcon[f], kFilterName[f], thousands(g_counts[f]), g_filter == f, false, 10)) {
        g_filter = f;
        g_filterArg.clear();
        g_viewDirty = true;
        g_scrollTarget = 0;
      }
      y += 33;
    }
    if (!g_albums.empty()) {
      y += 14;
      sectionLabel(x + 8, y, "Albums");
      y += 24;
      for (auto& a : g_albums) {
        if (navRow({x, y, w, 32}, ic::album, a.first, thousands(a.second), g_filter == FL_ALBUM && g_filterArg == a.first, false, 20)) {
          g_filter = FL_ALBUM;
          g_filterArg = a.first;
          g_viewDirty = true;
          g_scrollTarget = 0;
        }
        y += 33;
      }
    }
    if (!g_people.empty()) {
      y += 14;
      sectionLabel(x + 8, y, "People");
      y += 24;
      for (auto& p : g_people) {
        if (navRow({x, y, w, 32}, ic::person, p.first, thousands(p.second), g_filter == FL_PERSON && g_filterArg == p.first, false, 30)) {
          g_filter = FL_PERSON;
          g_filterArg = p.first;
          g_viewDirty = true;
          g_scrollTarget = 0;
        }
        y += 33;
      }
    }
  }
  float contentH = y + g_sideScroll + 20;
  float maxS = std::max(0.f, contentH - G.H);
  g_sideScrollT = std::clamp(g_sideScrollT, 0.f, maxS);
  g_sideScroll = anim(hid("side-scroll"), g_sideScrollT, 18.f, 0.2f);
  popClip();
  fill({g_sidebarW - 1, 0, 1, G.H}, col(0xFFFFFF, 0.05f));
}

// Header: title, search, sort, group, sizes, details.
static void drawHeader(float x0, float w) {
  R hdr{x0, 0, w, kHeaderTop};
  std::string title = g_filter == FL_ALBUM || g_filter == FL_PERSON ? g_filterArg : kFilterName[g_filter];
  if (!g_lib) title = g_opening ? g_openingName : "Camera Roll";
  std::string sub;
  if (g_lib) {
    sub = plural(static_cast<int64_t>(g_view.size()), "item", "items") + "  \xC2\xB7  " + g_lib->source->name;
  }
  float right = hdr.r() - 16;
  // details toggle
  R det{right - 34, 15, 34, 34};
  if (iconButton(det, ic::details, S.details ? "Hide details (I)" : "Show details (I)", S.details, 15)) {
    S.details = !S.details;
    saveSettings();
  }
  right = det.x - 10;
  // sizes
  R seg{right - 4 * 34, 17, 4 * 34, 30};
  int s = segmented(seg, {"S", "M", "L", "XL"}, S.size);
  if (s >= 0 && s != S.size) { S.size = s; saveSettings(); }
  if (hover(seg)) tooltip("Thumbnail size (Ctrl + wheel)");
  right = seg.x - 10;
  // group
  static const char* groups[] = {"Month", "Day", "Year", "Folder", "None"};
  static const char* sorts[] = {"Newest first", "Oldest first", "Name", "Largest first"};
  std::string gl = std::string("Group: ") + groups[S.group];
  float gw = textW(F_SUB, gl) + 40;
  R gb{right - gw, 17, gw, 30};
  if (button(gb, "", B_PLAIN)) { g_menu = g_menu == 2 ? 0 : 2; g_menuAnchor = gb; }
  text(gb.x + 12, gb.cy() - lineH(F_SUB) / 2, F_SUB, col(pal::ink), gl);
  icon(gb.r() - 14, gb.cy(), ic::down, 9, col(pal::ink2));
  right = gb.x - 8;
  std::string sl = sorts[S.sort];
  float sw = textW(F_SUB, sl) + 40;
  R sb{right - sw, 17, sw, 30};
  if (button(sb, "", B_PLAIN)) { g_menu = g_menu == 1 ? 0 : 1; g_menuAnchor = sb; }
  text(sb.x + 12, sb.cy() - lineH(F_SUB) / 2, F_SUB, col(pal::ink), sl);
  icon(sb.r() - 14, sb.cy(), ic::down, 9, col(pal::ink2));
  right = sb.x - 10;
  // search
  float searchW = std::clamp(right - x0 - 260, 140.f, 300.f);
  R sr{right - searchW, 16, searchW, 32};
  if (textField(g_search, sr, "Search", ic::search)) { g_viewDirty = true; g_scrollTarget = 0; }
  if (!g_search.w.empty()) {
    R clr{sr.r() - 28, sr.y + 4, 24, 24};
    if (iconButton(clr, ic::close, "Clear", false, 10)) { g_search.set(""); g_viewDirty = true; }
  }
  if (g_search.focused && keyPressed(VK_ESCAPE)) {
    if (g_search.w.empty()) g_search.focused = false;
    g_search.set("");
    g_viewDirty = true;
  }
  if (g_search.focused && keyPressed(VK_RETURN)) g_search.focused = false;
  right = sr.x - 16;
  float tw = right - (x0 + 24);
  text(x0 + 24, 10, F_TITLE, col(pal::ink), fit(F_TITLE, title, tw));
  if (!sub.empty()) text(x0 + 25, 41, F_SMALL, col(pal::ink3), fit(F_SMALL, sub, tw));
}

static R tileRect(int index) {
  // Where item `index` sits on screen (layout must be current).
  for (auto& r : g_rows) {
    if (r.header || index < r.first || index >= r.first + r.count) continue;
    int c = index - r.first;
    return {g_gridR.x + kPad + c * (g_cellW + kGap), g_gridR.y + r.y - g_scroll, g_cellW, g_cellW};
  }
  return {g_gridR.cx() - 50, g_gridR.cy() - 50, 100, 100};
}
static float rowYOf(int index) {
  for (auto& r : g_rows)
    if (!r.header && index >= r.first && index < r.first + r.count) return r.y;
  return -1;
}
static void ensureVisible(int index) {
  float y = rowYOf(index);
  if (y < 0) return;
  float top = y - (kHeaderH + 6), bottom = y + g_cellW + kGap - g_gridR.h + 10;
  if (g_scrollTarget > top) g_scrollTarget = std::max(0.f, top);
  else if (g_scrollTarget < bottom) g_scrollTarget = bottom;
  // Jump the actual scroll too when far away, so tile rects are right immediately.
  if (std::fabs(g_scroll - g_scrollTarget) > g_gridR.h * 2) {
    g_scroll = g_scrollTarget;
    animSet(hid("grid-scroll"), g_scroll);
  }
}

static void moveFocus(int to, bool extend) {
  if (g_view.empty()) return;
  to = std::clamp(to, 0, static_cast<int>(g_view.size()) - 1);
  if (!extend || g_anchor < 0) {
    clearSelection();
    g_view[to]->selected = true;
    g_anchor = to;
  } else {
    clearSelection();
    for (int i = std::min(g_anchor, to); i <= std::max(g_anchor, to); i++) g_view[i]->selected = true;
  }
  g_focus = to;
  ensureVisible(to);
}

static bool g_marquee = false, g_marqueeEnded = false;
static float g_mqX = 0, g_mqY = 0;  // content coordinates of the press
static std::set<Item*> g_mqBase;
static bool g_scrollDrag = false;
static float g_scrollDragOff = 0;

static void drawBadge(float x, float y, const std::string& s, wchar_t glyph) {
  float w = textW(F_SMALL, s) + (glyph ? 27 : 14);
  R b{x - w, y, w, 20};
  rfill(b, 10, col(0x000000, 0.55f));
  if (glyph) icon(b.x + 12, b.cy(), glyph, 9, col(0xFFFFFF));
  text(b.r() - 7, b.cy() - lineH(F_SMALL) / 2, F_SMALL, col(0xFFFFFF), s, 2);
}

static void drawGrid() {
  R g = g_gridR;
  fill(g, col(pal::bg, G.mica ? 0.94f : 1.f));
  if (!g_lib) {
    // Empty state.
    float cy = g.cy() - 60;
    if (g_opening) {
      spinner(g.cx(), cy, 14, col(pal::accent));
      text(g.cx(), cy + 34, F_H2, col(pal::ink), "Opening " + g_openingName + "\xE2\x80\xA6", 1);
      text(g.cx(), cy + 62, F_BODY, col(pal::ink2), "If the phone asks, unlock it and tap Trust.", 1);
    } else if (!g_openError.empty()) {
      icon(g.cx(), cy, ic::warning, 30, col(pal::warn));
      text(g.cx(), cy + 34, F_H2, col(pal::ink), "Could not open it", 1);
      para({g.cx() - 220, cy + 62, 440, 80}, F_BODY, col(pal::ink2), g_openError);
      if (button({g.cx() - 50, cy + 120, 100, 34}, "Try again", B_PLAIN)) {
        std::string id = g_currentId;
        g_currentId.clear();
        for (auto& e : g_sources) if (e.id == id) openSource(e);
      }
    } else {
      icon(g.cx(), cy - 10, ic::photo, 40, col(pal::ink3));
      text(g.cx(), cy + 34, F_TITLE, col(pal::ink), "Plug in your iPhone", 1);
      text(g.cx(), cy + 72, F_BODY, col(pal::ink2), "Or open a folder, or add a Mac on your network.", 1);
      if (button({g.cx() - 160, cy + 110, 150, 36}, "Open folder\xE2\x80\xA6", B_PLAIN, ic::open)) request(RQ_PICK_FOLDER);
      if (button({g.cx() + 10, cy + 110, 150, 36}, "Add a Mac\xE2\x80\xA6", B_PLAIN, ic::pc)) {
        g_dialog = DLG_ADD_MAC;
        { int keep = g_add.gen; g_add = AddMacState{}; g_add.gen = keep + 1; }
        g_add.discovering = true;
        g_add.user.set(lower(utf8([] { wchar_t u[128] = L""; DWORD n = 128; GetUserNameW(u, &n); return std::wstring(u); }())));
        background([] {
          auto found = discoverMacs(2500);
          onUi([found] { g_add.found = found; g_add.discovering = false; if (g_add.pick < 0 && !found.empty()) g_add.pick = 0; });
        });
      }
    }
    return;
  }

  float cellTarget = kCell[S.size];
  float cell = anim(hid("cell"), cellTarget, 14.f, 0.2f);
  // Keep the item at the top of the view in place while the size animates.
  if (std::fabs(g_layoutW - g.w) > 0.5f || std::fabs(g_layoutCell - cell) > 0.01f || g_layoutViewStamp != g_viewStamp) {
    int anchorIdx = -1;
    float anchorOff = 0;
    for (auto& r : g_rows) {
      if (r.header || r.y + r.h < g_scroll) continue;
      anchorIdx = r.first;
      anchorOff = r.y - g_scroll;
      break;
    }
    bool sameView = g_layoutViewStamp == g_viewStamp;
    layoutGrid(g.w, cell);
    if (anchorIdx >= 0 && sameView) {
      float ny = rowYOf(anchorIdx);
      if (ny >= 0) {
        g_scroll = ny - anchorOff;
        g_scrollTarget = g_scroll;
        animSet(hid("grid-scroll"), g_scroll);
      }
    }
  }

  // Scrolling.
  bool over = hover(g);
  if (over && in.wheel != 0) {
    if (in.ctrl) {
      int ns = std::clamp(S.size + (in.wheel > 0 ? 1 : -1), 0, 3);
      if (ns != S.size) { S.size = ns; saveSettings(); }
    } else {
      g_scrollTarget -= in.wheel * std::max(120.f, g_cellW * 0.9f);
      g_scrolledAt = now();
    }
    in.wheel = 0;
  }
  float maxScroll = std::max(0.f, g_contentH - g.h);
  g_scrollTarget = std::clamp(g_scrollTarget, 0.f, maxScroll);
  g_scroll = std::clamp(anim(hid("grid-scroll"), g_scrollTarget, 16.f, 0.3f), 0.f, std::max(maxScroll, g_scroll));

  pushClip(g);
  // Visible rows.
  float top = g_scroll, bottom = g_scroll + g.h;
  auto first = std::lower_bound(g_rows.begin(), g_rows.end(), top, [](const Row& r, float y) { return r.y + r.h < y; });
  std::vector<std::pair<Item*, int>> want;
  int edge = std::min(420, static_cast<int>(std::ceil(cellTarget * G.scale / 32.f) * 32));
  Item* hovered = nullptr;
  int hoveredIdx = -1;
  bool clickConsumed = false;
  for (auto r = first; r != g_rows.end() && r->y < bottom; ++r) {
    float y = g.y + r->y - g_scroll;
    if (r->header) {
      auto& gr = g_groups[r->group];
      float tw2 = text(g.x + kPad + 2, y + 16, F_H2, col(pal::ink), gr.title);
      text(g.x + kPad + 2 + tw2 + 10, y + 19, F_SMALL, col(pal::ink3), gr.sub);
      continue;
    }
    for (int c = 0; c < r->count; c++) {
      int idx = r->first + c;
      Item* it = g_view[idx];
      R t{g.x + kPad + c * (g_cellW + kGap), y, g_cellW, g_cellW};
      ID2D1Bitmap* bmp = thumbOf(it);
      if (bmp) {
        float a = std::clamp(static_cast<float>((now() - it->thumbAt) / 0.22), 0.f, 1.f);
        if (a < 1) keepAnimating();
        if (a < 1) fill(t, col(pal::surface2));
        imageCover(bmp, t, 0, a);
      } else {
        fill(t, col(pal::surface2));
      }
      if (!bmp || it->thumbEdge < edge * 0.8f) want.push_back({it, edge});
      bool hv = !g_marquee && hover(t) && t.y >= g.y - 1;
      if (hv) { hovered = it; hoveredIdx = idx; }
      float h = anim(hidp(it, 1), hv ? 1.f : 0.f, 20.f);
      if (h > 0.01f) fill(t, col(0xFFFFFF, 0.07f * h));
      // badges
      if (it->isVideo()) {
        std::string d = it->durationText();
        drawBadge(t.r() - 6, t.b() - 26, d.empty() ? "Video" : d, ic::play);
      }
      if (it->flags & F_LIVE) {
        R lb{t.x + 6, t.y + 6, 44, 20};
        rfill(lb, 10, col(0x000000, 0.5f));
        liveGlyph(lb.x + 11, lb.cy(), 5.5f, col(0xFFFFFF));
        text(lb.x + 20, lb.cy() - lineH(F_SMALL) / 2, F_SMALL, col(0xFFFFFF), "LIVE");
      }
      if (it->flags & F_FAVORITE) icon(t.x + 14, t.b() - 15, ic::heartFill, 12, col(0xFFFFFF));
      // selection
      float s = anim(hidp(it, 2), it->selected ? 1.f : 0.f, 22.f);
      if (s > 0.01f) {
        rstroke(t, 0, col(pal::accent, s), 3.f);
        fill(t, col(pal::accent, 0.10f * s));
      }
      if (s > 0.01f || h > 0.01f) {
        float cx = t.r() - 16, cy = t.y + 16;
        float a = std::max(s, h * 0.9f);
        circle(cx, cy, 10, it->selected ? col(pal::accent, a) : col(0x000000, 0.35f * a));
        ring(cx, cy, 10, col(0xFFFFFF, 0.9f * a), 1.4f);
        if (it->selected) icon(cx, cy, ic::check, 10, col(0x1A0D05, a));
        R cb{cx - 14, cy - 14, 28, 28};
        Click ck;
        if (hv && clicked(cb, &ck)) {
          it->selected = !it->selected;
          g_focus = g_anchor = idx;
          clickConsumed = true;
        }
      }
      if (idx == g_focus && !it->selected && g_focus >= 0) rstroke(t, 0, col(0xFFFFFF, 0.5f), 1.5f);
    }
  }
  // Ahead and behind, at lower priority.
  for (int pass = 0; pass < 2; pass++) {
    float a0 = pass == 0 ? bottom : top - g.h, a1 = pass == 0 ? bottom + g.h : top;
    for (auto& r : g_rows) {
      if (r.header || r.y + r.h < a0 || r.y > a1) continue;
      for (int c = 0; c < r.count; c++) {
        Item* it = g_view[r.first + c];
        if (!thumbOf(it) || it->thumbEdge < edge * 0.8f) want.push_back({it, edge});
      }
    }
  }
  static std::vector<std::pair<Item*, int>> lastWant;
  if (want != lastWant) {
    g_lib->wantThumbs(want);
    lastWant = want;
  }

  // Sticky header for the group at the top.
  for (auto& r : g_rows) {
    if (r.y + r.h <= g_scroll + 2) continue;
    if (g_scroll > 4 && !(g_groups.size() == 1 && g_groups[0].title.empty())) {
      auto& gr = g_groups[r.group];
      float hy = g.y;
      // Push up when the next group's header arrives.
      for (auto& n : g_rows)
        if (n.header && n.group == r.group + 1) {
          float ny = g.y + n.y - g_scroll;
          if (ny < g.y + kHeaderH) hy = ny - kHeaderH;
          break;
        }
      R hr{g.x, hy, g.w, kHeaderH};
      fill(hr, col(pal::bg, 0.93f));
      fill({g.x, hr.b() - 1, g.w, 1}, col(0xFFFFFF, 0.05f));
      float tw2 = text(g.x + kPad + 2, hy + 16, F_H2, col(pal::ink), gr.title);
      text(g.x + kPad + 2 + tw2 + 10, hy + 19, F_SMALL, col(pal::ink3), gr.sub);
    }
    break;
  }

  // Marquee selection.
  float mx = in.mx - g.x, my = in.my - g.y + g_scroll;
  R track{g.r() - 12, g.y, 12, g.h};
  bool onTrack = track.has(in.downX, in.downY);
  if (in.pressedNow && active() && g.has(in.downX, in.downY) && !onTrack) {
    g_mqX = in.downX - g.x;
    g_mqY = in.downY - g.y + g_scroll;
    g_mqBase.clear();
    if (in.ctrl || in.shift)
      for (Item* i : g_view) if (i->selected) g_mqBase.insert(i);
  }
  if (active() && in.down && g.has(in.downX, in.downY) && !onTrack && !g_scrollDrag) {
    if (!g_marquee && (std::fabs(mx - g_mqX) > 6 || std::fabs(my - g_mqY) > 6)) g_marquee = true;
    if (g_marquee) {
      // Scroll while dragging near the edges.
      if (in.my < g.y + 30) g_scrollTarget -= 900 * dt();
      if (in.my > g.b() - 30) g_scrollTarget += 900 * dt();
      R m{std::min(mx, g_mqX), std::min(my, g_mqY), std::fabs(mx - g_mqX), std::fabs(my - g_mqY)};
      for (auto& r : g_rows) {
        if (r.header) continue;
        if (r.y > m.b() || r.y + r.h < m.y) {
          for (int c = 0; c < r.count; c++) {
            Item* it = g_view[r.first + c];
            it->selected = g_mqBase.count(it) > 0;
          }
          continue;
        }
        for (int c = 0; c < r.count; c++) {
          Item* it = g_view[r.first + c];
          R t{kPad + c * (g_cellW + kGap), r.y, g_cellW, g_cellW};
          it->selected = t.intersects(m) || g_mqBase.count(it) > 0;
        }
      }
      R ms{g.x + m.x, g.y + m.y - g_scroll, m.w, m.h};
      fill(ms, col(pal::accent, 0.12f));
      rstroke(ms, 2, col(pal::accent, 0.8f), 1.f);
      keepAnimating();
    }
  } else if (g_marquee) {
    g_marquee = false;
    g_marqueeEnded = true;
  }
  if (g_marqueeEnded) {
    // The release that ended a marquee is not a click.
    in.clicks.erase(std::remove_if(in.clicks.begin(), in.clicks.end(), [](const Click& c) { return c.button == 0 && !c.dbl; }),
                    in.clicks.end());
    g_marqueeEnded = false;
  }

  // Clicks on tiles.
  if (!clickConsumed && active()) {
    for (auto it = in.clicks.begin(); it != in.clicks.end();) {
      const Click& c = *it;
      if (c.button != 0 || !g.has(c.x, c.y) || track.has(c.x, c.y)) { ++it; continue; }
      int hit = -1;
      float cx = c.x - g.x, cy = c.y - g.y + g_scroll;
      for (auto& r : g_rows) {
        if (r.header || cy < r.y || cy >= r.y + r.h) continue;
        int col_ = static_cast<int>((cx - kPad) / (g_cellW + kGap));
        if (cx >= kPad && col_ >= 0 && col_ < r.count && cx - kPad - col_ * (g_cellW + kGap) <= g_cellW) hit = r.first + col_;
        break;
      }
      if (c.dbl) {
        if (hit >= 0) openViewer(hit);
      } else if (hit < 0) {
        if (!c.ctrl && !c.shift) clearSelection();
      } else if (c.ctrl) {
        g_view[hit]->selected = !g_view[hit]->selected;
        g_focus = g_anchor = hit;
      } else if (c.shift && g_anchor >= 0) {
        clearSelection();
        for (int i = std::min(g_anchor, hit); i <= std::max(g_anchor, hit); i++) g_view[i]->selected = true;
        g_focus = hit;
      } else {
        clearSelection();
        g_view[hit]->selected = true;
        g_focus = g_anchor = hit;
      }
      it = in.clicks.erase(it);
    }
    for (auto it = in.clicks.begin(); it != in.clicks.end();) {
      if (it->button == 1 && g.has(it->x, it->y)) it = in.clicks.erase(it); else ++it;
    }
  }
  (void)hovered;
  (void)hoveredIdx;

  // Scroll bar.
  if (maxScroll > 0) {
    bool nearBar = track.has(in.mx, in.my) || g_scrollDrag;
    bool recent = now() - g_scrolledAt < 1.2 || std::fabs(g_scroll - g_scrollTarget) > 1;
    float vis = anim(hid("sb-vis"), (nearBar || recent) ? 1.f : 0.f, nearBar || recent ? 18.f : 4.f);
    float wide_ = anim(hid("sb-wide"), nearBar ? 1.f : 0.f, 18.f);
    float th = std::max(40.f, g.h * g.h / g_contentH);
    float ty = g.y + (g.h - th) * (g_scroll / maxScroll);
    float bw = 4 + 4 * wide_;
    if (vis > 0.01f) rfill({g.r() - bw - 3, ty + 2, bw, th - 4}, bw / 2, col(0xFFFFFF, (0.25f + 0.2f * wide_) * vis));
    if (in.pressedNow && active() && track.has(in.downX, in.downY)) {
      g_scrollDrag = true;
      g_scrollDragOff = (in.downY >= ty && in.downY <= ty + th) ? in.downY - ty : th / 2;
    }
    if (g_scrollDrag) {
      if (!in.down) g_scrollDrag = false;
      else {
        float f = (in.my - g_scrollDragOff - g.y) / std::max(1.f, g.h - th);
        g_scrollTarget = std::clamp(f, 0.f, 1.f) * maxScroll;
        g_scroll = g_scrollTarget;
        animSet(hid("grid-scroll"), g_scroll);
        g_scrolledAt = now();
      }
    }
  }

  // Empty results.
  if (g_view.empty()) {
    float cy = g.cy() - 40;
    if (g_lib->listing && g_lib->shown.empty()) {
      spinner(g.cx(), cy, 14, col(pal::accent));
      text(g.cx(), cy + 34, F_H2, col(pal::ink), "Reading " + g_lib->source->name + "\xE2\x80\xA6", 1);
      std::string what = g_lib->listedCount ? plural(g_lib->listedCount, "file", "files") + " so far"
                                             : g_lib->source->kind == Source::Kind::Mac ? "Connecting and reading the Photos library"
                                                                                        : "The first listing of a phone takes a while";
      text(g.cx(), cy + 62, F_BODY, col(pal::ink2), what, 1);
    } else if (!g_lib->error.empty() && g_lib->shown.empty()) {
      icon(g.cx(), cy, ic::warning, 30, col(pal::warn));
      para({g.cx() - 240, cy + 30, 480, 120}, F_BODY, col(pal::ink2), g_lib->error);
      if (button({g.cx() - 50, cy + 110, 100, 34}, "Try again", B_PLAIN)) g_lib->refresh();
    } else {
      text(g.cx(), cy, F_H2, col(pal::ink2), g_search.w.empty() ? "Nothing here" : "Nothing matches", 1);
    }
  }
  popClip();
}

// ---- details panel -------------------------------------------------------------------------------------------------------
static void kvRow(float x, float& y, float w, wchar_t glyph, const std::string& main, const std::string& sub = {}) {
  if (main.empty()) return;
  icon(x + 9, y + 10, glyph, 14, col(pal::ink3));
  float h = para({x + 30, y, w - 30, 400}, F_BODY, col(pal::ink), main);
  y += std::max(20.f, h);
  if (!sub.empty()) {
    float h2 = para({x + 30, y, w - 30, 400}, F_SMALL, col(pal::ink3), sub);
    y += h2;
  }
  y += 10;
}
static void chip(float& x, float y, const std::string& s, const Color& c) {
  float w = textW(F_SMALL, s) + 18;
  rfill({x, y, w, 22}, 11, alpha(c, 0.16f));
  text(x + 9, y + 11 - lineH(F_SMALL) / 2, F_SMALL, c, s);
  x += w + 6;
}
static std::string exposureLine(const Meta& m) {
  std::vector<std::string> p;
  if (m.fnumber > 0) p.push_back(fmt("\xC6\x92/%.1f", m.fnumber));
  if (!m.exposure.empty()) p.push_back(m.exposure);
  if (m.iso) p.push_back(fmt("ISO %d", m.iso));
  if (m.focal > 0) p.push_back(fmt("%.1f mm", m.focal));
  std::string s;
  for (auto& x : p) s += (s.empty() ? "" : "  \xC2\xB7  ") + x;
  return s;
}
static std::string mapUrl(const Meta& m) {
  return fmt("https://www.openstreetmap.org/?mlat=%.6f&mlon=%.6f#map=16/%.6f/%.6f", m.lat, m.lon, m.lat, m.lon);
}

static void itemDetails(Item* it, float x, float& y, float w, bool withPreview) {
  const Meta* m = it->meta.get();
  if (withPreview) {
    ID2D1Bitmap* b = thumbOf(it);
    float ph = std::min(240.f, w * 0.85f);
    R pr{x, y, w, ph};
    if (b) {
      D2D1_SIZE_F s = b->GetSize();
      float sc = std::min(pr.w / s.width, pr.h / s.height);
      R d{pr.cx() - s.width * sc / 2, pr.y, s.width * sc, s.height * sc};
      imageCover(b, d, 8, 1);
      y += d.h + 16;
    } else {
      rfill(pr, 8, col(pal::surface2));
      y += ph + 16;
    }
  }
  y += para({x, y, w, 200}, F_H2, col(pal::ink), it->f.name) + 2;
  if (it->taken) {
    Civil c = civil(it->taken);
    text(x, y, F_BODY, col(pal::ink2), fmt("%s %d %s %d, %02d:%02d", dayName(c.wday), c.d, monthName(c.mo), c.y, c.h, c.mi));
    y += 26;
  }
  float cx = x;
  for (auto& t : it->tagWords()) {
    if (cx + textW(F_SMALL, t) + 24 > x + w) { cx = x; y += 28; }
    chip(cx, y, t, t == "Live" || t == "Edited" ? col(pal::accent) : col(pal::signal));
  }
  y += 36;
  if (m && !m->title.empty()) kvRow(x, y, w, ic::tag, m->title);
  if (m && !m->caption.empty()) kvRow(x, y, w, ic::edit, m->caption);
  std::string dims;
  if (m && m->width > 0) {
    dims = fmt("%d \xC3\x97 %d", m->width, m->height);
    double mp = m->width * double(m->height) / 1e6;
    if (!it->isVideo() && mp >= 0.5) dims += fmt("  \xC2\xB7  %.1f MP", mp);
  }
  std::string size = bytesText(it->f.size);
  if (it->isVideo() && !it->durationText().empty()) size = it->durationText() + "  \xC2\xB7  " + size;
  kvRow(x, y, w, it->isVideo() ? ic::video : ic::photo, dims.empty() ? size : dims, dims.empty() ? "" : size);
  if (m && (!m->model.empty() || !m->make.empty())) {
    std::string cam = m->model.empty() ? m->make : m->model;
    kvRow(x, y, w, ic::camera, cam, m->lens);
    std::string ex = exposureLine(*m);
    if (!ex.empty()) { y -= 6; text(x + 30, y, F_SMALL, col(pal::ink2), ex); y += 26; }
  }
  if (m && m->hasLocation) {
    std::string loc = fmt("%.5f, %.5f", m->lat, m->lon);
    if (m->hasAltitude) loc += fmt("  \xC2\xB7  %.0f m", m->altitude);
    icon(x + 9, y + 10, ic::pin, 14, col(pal::ink3));
    text(x + 30, y, F_BODY, col(pal::ink), loc);
    y += 22;
    R link{x + 30, y, textW(F_SMALL, "Show on map") + 4, 20};
    bool hv = hover(link);
    text(link.x, link.y, F_SMALL, hv ? col(0x7FDCF2) : col(pal::signal), "Show on map");
    if (hv) cursor(IDC_HAND);
    if (clicked(link)) request(RQ_SHELL_OPEN, wide(mapUrl(*m)));
    y += 30;
  }
  if (m && !m->people.empty()) {
    std::string p;
    for (auto& s : m->people) p += (p.empty() ? "" : ", ") + s;
    kvRow(x, y, w, ic::people, p);
  }
  if (m && !m->albums.empty()) {
    std::string p;
    for (auto& s : m->albums) p += (p.empty() ? "" : ", ") + s;
    kvRow(x, y, w, ic::album, p);
  }
  if (m && !m->keywords.empty()) kvRow(x, y, w, ic::tag, m->keywords);
  if (it->live) kvRow(x, y, w, ic::liveRing, "Live Photo video", it->live->f.name + "  \xC2\xB7  " + bytesText(it->live->f.size));
  if (it->aae) kvRow(x, y, w, ic::edit, "Edits saved on the phone", it->aae->f.name);
  std::string where = g_lib && g_lib->source->kind == Source::Kind::Folder ? it->f.path : it->folder;
  kvRow(x, y, w, ic::folder, where.empty() ? it->f.path : where);
}

static void drawDetails(const R& r) {
  if (r.w < 2) return;
  fill(r, col(0x12151D, G.mica ? 0.97f : 1.f));
  fill({r.x, r.y, 1, r.h}, col(0xFFFFFF, 0.05f));
  pushClip(r);
  float x = r.x + 20, w = std::max(10.f, r.w - 40);
  static float scroll = 0, target = 0;
  if (hover(r) && in.wheel != 0) { target -= in.wheel * 90; in.wheel = 0; }
  float y = r.y + 18 - scroll;
  int64_t bytes = 0;
  int n = selectedCount(&bytes);
  Item* it = nullptr;
  if (n == 1) for (Item* i : g_view) if (i->selected) { it = i; break; }
  if (!it && n == 0 && g_focus >= 0 && g_focus < static_cast<int>(g_view.size())) it = g_view[g_focus];
  static Item* lastIt = nullptr;
  if (it != lastIt) { target = 0; scroll = 0; lastIt = it; }
  if (n > 1) {
    text(x, y, F_TITLE, col(pal::ink), thousands(n) + " selected");
    y += 40;
    text(x, y, F_BODY, col(pal::ink2), bytesText(bytes));
    y += 26;
    Wall lo = 0, hi = 0;
    int videos = 0;
    for (Item* i : g_view) {
      if (!i->selected) continue;
      if (i->taken && (!lo || i->taken < lo)) lo = i->taken;
      if (i->taken > hi) hi = i->taken;
      videos += i->isVideo();
    }
    if (lo) {
      Civil a = civil(lo), b = civil(hi);
      text(x, y, F_BODY, col(pal::ink2), fmt("%d %s %d \xE2\x80\x93 %d %s %d", a.d, monthShort(a.mo), a.y, b.d, monthShort(b.mo), b.y));
      y += 26;
    }
    text(x, y, F_BODY, col(pal::ink2), plural(n - videos, "photo", "photos") + ", " + plural(videos, "video", "videos"));
    y += 40;
    if (button({x, y, 140, 34}, "Export\xE2\x80\xA6", B_PRIMARY, ic::download)) openExport(selectedItems());
    y += 50;
  } else if (it) {
    itemDetails(it, x, y, w, true);
    y += 6;
    if (button({x, y, 100, 34}, "Open", B_PLAIN, ic::photo)) {
      for (int i = 0; i < static_cast<int>(g_view.size()); i++) if (g_view[i] == it) openViewer(i);
    }
    if (button({x + 110, y, 120, 34}, "Export\xE2\x80\xA6", B_PLAIN, ic::download)) openExport({it});
    y += 50;
  } else {
    text(x, y, F_BODY, col(pal::ink3), "Select a photo to see its details.");
    y += 30;
  }
  float contentH = y + scroll - r.y;
  target = std::clamp(target, 0.f, std::max(0.f, contentH - r.h));
  scroll = anim(hid("details-scroll"), target, 18.f, 0.3f);
  popClip();
}

// ---- status bar ------------------------------------------------------------------------------------------------------------------
static void drawStatus(const R& r) {
  fill(r, col(0x0F1219, G.mica ? 0.96f : 1.f));
  fill({r.x, r.y, r.w, 1}, col(0xFFFFFF, 0.05f));
  float x = r.x + 18, cy = r.cy();
  std::string msg;
  float frac = -2;
  if (g_export && !g_export->finished) {
    int d = g_export->done, t = g_export->total;
    std::string cur;
    {
      std::lock_guard<std::mutex> lk(g_export->mu);
      cur = g_export->current;
    }
    msg = fmt("Exporting %d of %d", std::min(d + 1, t), t) + "  \xC2\xB7  " + bytesText(g_export->bytes) + " of " +
          bytesText(g_export->fileBytes) + "  \xC2\xB7  " + cur;
    frac = g_export->fileBytes ? float(double(g_export->bytes) / double(g_export->fileBytes)) : -1;
  } else if (g_lib) {
    if (g_lib->listing) {
      msg = g_lib->listedOnce || !g_lib->shown.empty() ? "Checking for changes\xE2\x80\xA6 " + thousands(g_lib->listedCount)
                                                       : "Listing\xE2\x80\xA6 " + thousands(g_lib->listedCount);
      frac = -1;
    } else if (!g_lib->error.empty()) {
      msg = g_lib->error;
    } else if (g_lib->indexTotal > 0 && g_lib->indexDone < g_lib->indexTotal) {
      msg = fmt("Reading details %s of %s", thousands(g_lib->indexDone).c_str(), thousands(g_lib->indexTotal).c_str());
      frac = float(g_lib->indexDone) / g_lib->indexTotal;
    } else {
      msg = plural(static_cast<int64_t>(g_lib->shown.size()), "item", "items") + " on " + g_lib->source->name;
    }
  }
  if (frac > -2) {
    progressBar({x, cy - 2, 120, 4}, frac, col(pal::accent));
    x += 134;
  }
  float right = r.r() - 14;
  if (g_export && !g_export->finished) {
    R cb{right - 80, cy - 13, 80, 26};
    if (button(cb, "Cancel", B_GHOST)) g_export->cancel = true;
    right = cb.x - 10;
  } else if (g_lib) {
    int64_t bytes = 0;
    int n = selectedCount(&bytes);
    std::string label = n ? "Export " + thousands(n) + "\xE2\x80\xA6" : "Export all\xE2\x80\xA6";
    float bw = textW(F_BOLD, label) + 46;
    R eb{right - bw, cy - 14, bw, 28};
    if (button(eb, label, n ? B_PRIMARY : B_PLAIN, ic::download, !g_view.empty())) openExport(n ? selectedItems() : g_view);
    right = eb.x - 8;
    if (n) {
      R cl{right - 70, cy - 14, 70, 28};
      if (button(cl, "Clear", B_GHOST)) clearSelection();
      right = cl.x - 8;
      text(right, cy - lineH(F_SMALL) / 2, F_SMALL, col(pal::ink2), plural(n, "selected", "selected") + "  \xC2\xB7  " + bytesText(bytes), 2);
      right -= textW(F_SMALL, plural(n, "selected", "selected") + "  \xC2\xB7  " + bytesText(bytes)) + 10;
    } else if (!g_view.empty()) {
      R sa{right - 90, cy - 14, 90, 28};
      if (button(sa, "Select all", B_GHOST)) for (Item* i : g_view) i->selected = true;
      right = sa.x - 8;
    }
    if (g_lib->source->kind != Source::Kind::Folder || true) {
      R rb{right - 30, cy - 15, 30, 30};
      if (iconButton(rb, ic::refresh, "Check for changes (F5)", false, 13) && !g_lib->listing) g_lib->refresh();
      right = rb.x - 6;
    }
  }
  text(x, cy - lineH(F_SMALL) / 2, F_SMALL, col(pal::ink2), fit(F_SMALL, msg, std::max(20.f, right - x - 10)));
}

// ---- viewer drawing -------------------------------------------------------------------------------------------------------------------
static std::string timeText(double s) {
  int t = static_cast<int>(s);
  return t >= 3600 ? fmt("%d:%02d:%02d", t / 3600, t / 60 % 60, t % 60) : fmt("%d:%02d", t / 60, t % 60);
}

static void viewerStep(int d) {
  int n = V.index + d;
  if (n >= 0 && n < static_cast<int>(g_view.size())) viewerShow(n);
}

static void drawViewer() {
  if (!V.open || !V.item) return;
  setLayer(1);
  float t = anim(hid("viewer-t"), V.closing ? 0.f : 1.f, V.closing ? 16.f : 13.f, 0.002f);
  if (V.closing && t <= 0.003f) { closeViewer(); return; }
  float e = t;  // already eased by the exponential approach
  R full{0, 0, G.W, G.H};
  fill(full, col(0x07080B, std::min(1.f, e * 1.25f)));
  if (in.moved) V.lastMove = now();
  bool chrome = now() - V.lastMove < 2.5 || V.info || (V.item->isVideo() && V.player.paused());
  float ca = anim(hid("viewer-chrome"), chrome ? 1.f : 0.f, chrome ? 16.f : 4.f) * e;
  if (!chrome) cursor(nullptr);
  float infoW = anim(hid("viewer-info"), V.info ? 360.f : 0.f, 16.f, 0.3f);
  R stage{0, 0, G.W - infoW, G.H};
  Item* it = V.item;

  // What to draw: the full image, else the thumbnail, else the video frame.
  ID2D1Bitmap* bmp = nullptr;
  if (auto f = V.full.find(it); f != V.full.end()) bmp = f->second.Get();
  ID2D1Bitmap* thumb = thumbOf(it);
  if (it->isVideo() && V.playerFor != it && V.localPath.count(it)) {
    V.player.open(V.localPath[it], false, false);
    V.playerFor = it;
    V.playingLive = false;
  }
  ID2D1Bitmap* vf = V.playerFor == it ? V.player.frame() : nullptr;
  if (V.player.isOpen() && !V.player.paused()) keepAnimating();
  float iw = 0, ih = 0;
  int rot = 0;
  if (vf) {
    iw = static_cast<float>(V.player.width());
    ih = static_cast<float>(V.player.height());
    rot = V.player.rotation();
    if (rot == 90 || rot == 270) std::swap(iw, ih);
  } else if (bmp) {
    auto s = bmp->GetPixelSize();
    iw = float(s.width);
    ih = float(s.height);
  } else if (it->meta && it->meta->width > 0) {
    iw = float(it->meta->width);
    ih = float(it->meta->height);
  } else if (thumb) {
    auto s = thumb->GetPixelSize();
    iw = float(s.width);
    ih = float(s.height);
  } else {
    iw = 4;
    ih = 3;
  }
  float margin = 0;
  float fitS = std::min((stage.w - margin * 2) / iw, (stage.h - margin * 2) / ih);
  // Zoom and pan.
  bool overStage = hover(stage) && !V.closing;
  if (overStage && in.wheel != 0 && !it->isVideo()) {
    float old = V.zoomTarget;
    float maxZ = std::max(4.f, (iw / G.scale) / (iw * fitS) * 2.f);
    V.zoomTarget = std::clamp(V.zoomTarget * std::pow(1.2f, in.wheel), 1.f, maxZ);
    // Keep the point under the pointer still.
    float k = V.zoomTarget / old;
    float px = in.mx - stage.cx(), py = in.my - stage.cy();
    V.panX = px - (px - V.panX) * k;
    V.panY = py - (py - V.panY) * k;
    in.wheel = 0;
  }
  if (overStage && !it->isVideo()) {
    for (auto ci = in.clicks.begin(); ci != in.clicks.end(); ++ci) {
      if (ci->dbl && stage.has(ci->x, ci->y)) {
        float actual = (1.f / G.scale) / fitS;  // one image pixel per screen pixel
        float target = V.zoomTarget > 1.01f ? 1.f : std::max(2.f, actual);
        float k = target / V.zoomTarget;
        float px = ci->x - stage.cx(), py = ci->y - stage.cy();
        V.panX = target == 1.f ? 0 : px - (px - V.panX) * k;
        V.panY = target == 1.f ? 0 : py - (py - V.panY) * k;
        V.zoomTarget = target;
        in.clicks.erase(ci);
        break;
      }
    }
  }
  static bool panning = false;
  static float panSX, panSY, panPX, panPY;
  if (V.zoomTarget > 1.01f && dragging(stage)) {
    if (!panning) { panning = true; panSX = in.downX; panSY = in.downY; panPX = V.panX; panPY = V.panY; }
    V.panX = panPX + (in.mx - panSX);
    V.panY = panPY + (in.my - panSY);
    cursor(IDC_SIZEALL);
  } else {
    panning = false;
  }
  if (V.zoomTarget <= 1.001f) { V.panX = 0; V.panY = 0; }
  float z = anim(hid("viewer-zoom"), V.zoomTarget, 16.f, 0.0005f);
  // Keep the image covering the stage when zoomed.
  float dw = iw * fitS * V.zoomTarget, dh = ih * fitS * V.zoomTarget;
  float limX = std::max(0.f, (dw - stage.w) / 2), limY = std::max(0.f, (dh - stage.h) / 2);
  if (!panning) { V.panX = std::clamp(V.panX, -limX, limX); V.panY = std::clamp(V.panY, -limY, limY); }
  float px = anim(hid("viewer-px"), V.panX, panning ? 60.f : 16.f, 0.1f);
  float py = anim(hid("viewer-py"), V.panY, panning ? 60.f : 16.f, 0.1f);
  float slide = anim(hid("viewer-slide"), 0.f, 14.f, 0.001f);
  if (V.slide != 0) { animSet(hid("viewer-slide"), V.slide); slide = V.slide; V.slide = 0; keepAnimating(); }
  float w = iw * fitS * z, h = ih * fitS * z;
  R target{stage.cx() - w / 2 + px + slide * 60, stage.cy() - h / 2 + py, w, h};
  // Opening and closing grow from (and shrink to) the tile.
  R from = V.closing && V.index >= 0 ? tileRect(V.index) : V.from;
  R dst{from.x + (target.x - from.x) * e, from.y + (target.y - from.y) * e, from.w + (target.w - from.w) * e,
        from.h + (target.h - from.h) * e};
  float op = 1.f - std::fabs(slide) * 0.6f;
  pushClip(stage);
  if (vf) {
    if (rot) {
      D2D1_MATRIX_3X2_F old;
      G.dc->GetTransform(&old);
      G.dc->SetTransform(D2D1::Matrix3x2F::Rotation(static_cast<float>(rot), {dst.cx(), dst.cy()}) * old);
      R rr = (rot == 90 || rot == 270) ? R{dst.cx() - dst.h / 2, dst.cy() - dst.w / 2, dst.h, dst.w} : dst;
      image(vf, rr, op);
      G.dc->SetTransform(old);
    } else {
      image(vf, dst, op);
    }
  } else {
    bool fullReady = bmp != nullptr;
    float fa = anim(hidp(it, 9), fullReady ? 1.f : 0.f, 12.f);
    if (thumb && fa < 1) image(thumb, dst, op * (e < 1 ? 1 : 1), true);
    if (bmp) image(bmp, dst, op * fa, true);
    if (!thumb && !bmp) {
      spinner(stage.cx(), stage.cy(), 14, col(pal::ink2, e));
    }
  }
  // Live Photo playback over the still.
  if (V.playingLive && V.playerFor == it->live && it->live) {
    ID2D1Bitmap* lf = V.player.frame();
    if (lf) image(lf, dst, 1.f);
    if (V.player.ended()) { V.playingLive = false; V.player.close(); V.playerFor = nullptr; }
    keepAnimating();
  }
  popClip();

  // Loading hints.
  bool loadingFull = !it->isVideo() && !bmp && !V.fullFailed.count(it);
  bool loadingVideo = it->isVideo() && !vf && !V.localFailed.count(it);
  if ((loadingFull || loadingVideo) && e > 0.9f) {
    R lb{stage.cx() - 70, stage.b() - 74, 140, 30};
    rfill(lb, 15, col(0x000000, 0.55f * ca));
    spinner(lb.x + 18, lb.cy(), 6, col(0xFFFFFF, ca));
    text(lb.x + 32, lb.cy() - lineH(F_SMALL) / 2, F_SMALL, col(0xFFFFFF, ca), loadingVideo ? "Loading video\xE2\x80\xA6" : "Loading\xE2\x80\xA6");
  }
  if ((V.fullFailed.count(it) && !thumb) || V.localFailed.count(it)) {
    text(stage.cx(), stage.cy() + 30, F_BODY, col(pal::ink2), "Could not read this file.", 1);
  }

  // Top bar.
  if (ca > 0.01f) {
    R top{0, 0, stage.w, 64};
    vgrad(top, col(0x000000, 0.6f * ca), col(0x000000, 0));
    if (iconButton({14, 14, 36, 36}, ic::back, "Back (Esc)", false, 15)) startCloseViewer();
    std::string title = it->f.name;
    text(62, 13, F_BOLD, col(0xFFFFFF, ca), title);
    std::string sub = it->taken ? dateTimeText(it->taken) : "";
    sub += (sub.empty() ? "" : "  \xC2\xB7  ") + fmt("%d of %d", V.index + 1, static_cast<int>(g_view.size()));
    text(62, 34, F_SMALL, col(0xFFFFFF, 0.65f * ca), sub);
    float rx = stage.w - 14;
    R ib{rx - 36, 14, 36, 36};
    if (iconButton(ib, ic::info, "Info (I)", V.info, 15)) {
      V.info = !V.info;
      if (V.info && !V.tags.count(it) && !V.tagsWanted.count(it)) { V.tagsWanted.insert(it); g_lib->wantTags(it); }
    }
    rx = ib.x - 6;
    R eb{rx - 36, 14, 36, 36};
    if (iconButton(eb, ic::download, "Export\xE2\x80\xA6", false, 15)) openExport({it});
    rx = eb.x - 6;
    R ob{rx - 36, 14, 36, 36};
    if (iconButton(ob, ic::open, "Open in the default app", false, 15)) {
      std::wstring lp = g_lib->source->localPath(it->f);
      if (!lp.empty()) request(RQ_SHELL_OPEN, lp);
      else { V.wantLocal = true; g_lib->wantLocal(it); toast("Copying to this PC to open it\xE2\x80\xA6"); }
    }
    rx = ob.x - 6;
    if (V.zoomTarget > 1.01f) {
      R zb{rx - 64, 18, 64, 28};
      if (button(zb, fmt("%.0f%%", z * fitS * G.scale * 100), B_GHOST)) { V.zoomTarget = 1; V.panX = V.panY = 0; }
      rx = zb.x - 6;
    }
    if (it->live) {
      R lb{rx - 74, 18, 74, 28};
      bool hv = hover(lb);
      rfill(lb, 14, col(0xFFFFFF, (hv ? 0.2f : 0.12f) * ca));
      liveGlyph(lb.x + 16, lb.cy(), 6, col(0xFFFFFF, ca));
      text(lb.x + 28, lb.cy() - lineH(F_SMALL) / 2, F_SMALL, col(0xFFFFFF, ca), "LIVE");
      if (hv) tooltip("Play the Live Photo (Space)");
      if (clicked(lb)) in.keys.push_back(VK_SPACE);
    }
    // Side arrows.
    if (V.index > 0) {
      R l{14, stage.cy() - 24, 44, 48};
      if (hover(l) || ca > 0.5f) {
        rfill(l, 10, col(0x000000, 0.35f * ca));
        if (iconButton(l, ic::left, "Previous (\xE2\x86\x90)", false, 16)) viewerStep(-1);
      }
    }
    if (V.index + 1 < static_cast<int>(g_view.size())) {
      R rr{stage.w - 58, stage.cy() - 24, 44, 48};
      rfill(rr, 10, col(0x000000, 0.35f * ca));
      if (iconButton(rr, ic::right, "Next (\xE2\x86\x92)", false, 16)) viewerStep(1);
    }
  }
  // Video controls.
  if (it->isVideo() && V.playerFor == it && V.player.isOpen() && ca > 0.01f) {
    R bar{stage.cx() - std::min(340.f, stage.w / 2 - 20), stage.b() - 70, std::min(680.f, stage.w - 40), 48};
    shadow(bar, 12, 10, 0.4f * ca);
    rfill(bar, 12, col(0x15181F, 0.88f * ca));
    if (iconButton({bar.x + 8, bar.y + 8, 32, 32}, V.player.paused() ? ic::play : ic::pause, "Play/Pause (Space)", false, 14))
      V.player.toggle();
    double pos = V.player.position(), dur = V.player.duration();
    text(bar.x + 48, bar.cy() - lineH(F_SMALL) / 2, F_SMALL, col(0xFFFFFF, 0.9f * ca), timeText(pos));
    R tr{bar.x + 96, bar.cy() - 2, bar.w - 96 - 100, 4};
    float f = dur > 0 ? float(pos / dur) : 0;
    R hit{tr.x, tr.y - 10, tr.w, 24};
    if (dragging(hit) && dur > 0) {
      float nf = std::clamp((in.mx - tr.x) / tr.w, 0.f, 1.f);
      V.player.seek(nf * dur);
      f = nf;
    }
    rfill(tr, 2, col(0xFFFFFF, 0.2f * ca));
    rfill({tr.x, tr.y, tr.w * f, tr.h}, 2, col(pal::accent, ca));
    circle(tr.x + tr.w * f, tr.cy(), hover(hit) ? 7.f : 5.f, col(0xFFFFFF, ca));
    text(tr.r() + 10, bar.cy() - lineH(F_SMALL) / 2, F_SMALL, col(0xFFFFFF, 0.6f * ca), timeText(dur));
    if (iconButton({bar.r() - 40, bar.y + 8, 32, 32}, V.player.muted() ? ic::mute : ic::volume, "Mute (M)", false, 14))
      V.player.setMuted(!V.player.muted());
  }
  // Info panel.
  if (infoW > 1) {
    R ip{G.W - infoW, 0, 360, G.H};
    fill(ip, col(0x11141B, 0.97f));
    fill({ip.x, 0, 1, G.H}, col(0xFFFFFF, 0.06f));
    pushClip({ip.x, 0, infoW, G.H});
    static float iscroll = 0, itarget = 0;
    if (hover(ip) && in.wheel != 0) { itarget -= in.wheel * 90; in.wheel = 0; }
    float x = ip.x + 22, y = 22 - iscroll, w = 360 - 44;
    itemDetails(it, x, y, w, false);
    auto tg = V.tags.find(it);
    sectionLabel(x, y, "All metadata");
    y += 24;
    if (tg == V.tags.end()) {
      if (it->isVideo() && !V.localPath.count(it) && g_lib->source->localPath(it->f).empty()) {
        text(x, y, F_SMALL, col(pal::ink3), "Shown once the video has loaded.");
        if (V.localPath.count(it) && !V.tagsWanted.count(it)) { V.tagsWanted.insert(it); g_lib->wantTags(it); }
      } else {
        spinner(x + 8, y + 8, 6, col(pal::ink3));
      }
      y += 30;
    } else {
      std::string group;
      for (auto& tag : tg->second) {
        if (tag.group != group) {
          group = tag.group;
          y += 6;
          text(x, y, F_CAPS, col(pal::accent), upper(group));
          y += 20;
        }
        text(x, y, F_SMALL, col(pal::ink3), fit(F_SMALL, tag.name, 130));
        float h2 = para({x + 136, y, w - 136, 300}, F_SMALL, col(pal::ink), tag.value);
        y += std::max(18.f, h2) + 3;
      }
      if (tg->second.empty()) { text(x, y, F_SMALL, col(pal::ink3), "No embedded metadata."); y += 20; }
    }
    float ch = y + iscroll + 20;
    itarget = std::clamp(itarget, 0.f, std::max(0.f, ch - G.H));
    iscroll = anim(hid("info-scroll"), itarget, 18.f, 0.3f);
    popClip();
  }

  // Keys.
  if (keyPressed(VK_ESCAPE)) { if (V.zoomTarget > 1.01f) { V.zoomTarget = 1; V.panX = V.panY = 0; } else startCloseViewer(); }
  if (keyPressed(VK_RIGHT) || keyPressed(VK_NEXT)) viewerStep(1);
  if (keyPressed(VK_LEFT) || keyPressed(VK_PRIOR)) viewerStep(-1);
  if (keyPressed(VK_HOME)) viewerShow(0);
  if (keyPressed(VK_END)) viewerShow(static_cast<int>(g_view.size()) - 1);
  if (keyPressed('I')) {
    V.info = !V.info;
    if (V.info && !V.tags.count(it) && !V.tagsWanted.count(it)) { V.tagsWanted.insert(it); g_lib->wantTags(it); }
  }
  if (keyPressed('M') && V.player.isOpen()) V.player.setMuted(!V.player.muted());
  if (keyPressed(VK_OEM_PLUS) || keyPressed(VK_ADD)) V.zoomTarget = std::min(V.zoomTarget * 1.5f, 16.f);
  if (keyPressed(VK_OEM_MINUS) || keyPressed(VK_SUBTRACT)) { V.zoomTarget = std::max(1.f, V.zoomTarget / 1.5f); }
  if (keyPressed(VK_SPACE)) {
    if (it->isVideo()) {
      if (V.player.isOpen()) V.player.toggle();
    } else if (it->live) {
      Item* lv = it->live;
      if (V.localPath.count(lv)) {
        V.player.open(V.localPath[lv], false, false);
        V.playerFor = lv;
        V.playingLive = true;
      } else if (!V.localFailed.count(lv)) {
        g_lib->wantLocal(lv);
        V.playingLive = true;  // starts when it arrives
        V.playerFor = nullptr;
      }
    }
  }
  if (it->isVideo() && !V.closing) {
    for (auto ci = in.clicks.begin(); ci != in.clicks.end(); ++ci)
      if (!ci->dbl && ci->button == 0 && stage.has(ci->x, ci->y) && dst.has(ci->x, ci->y) && V.player.isOpen()) {
        V.player.toggle();
        in.clicks.erase(ci);
        break;
      }
  }
  setLayer(0);
}

// ---- dialogs --------------------------------------------------------------------------------------------------------------------------------
static R dialogCard(float w, float h, float& a) {
  a = anim(hid("dialog-a", g_dialog), 1.f, 18.f);
  fill({0, 0, G.W, G.H}, col(0x000000, 0.55f * a));
  R card{G.W / 2 - w / 2, G.H / 2 - h / 2 + (1 - a) * 16, w, h};
  shadow(card, 14, 24, 0.8f * a);
  rfill(card, 12, col(0x1A1E29, a));
  rstroke(card, 12, col(0xFFFFFF, 0.08f * a));
  return card;
}

static void drawExportDialog() {
  float a;
  R c = dialogCard(560, 470, a);
  pushOpacity(a);
  float x = c.x + 28, y = c.y + 24, w = c.w - 56;
  text(x, y, F_TITLE, col(pal::ink), "Export");
  y += 40;
  int64_t bytes = 0;
  int companions = 0;
  for (Item* i : g_exportItems) {
    bytes += i->f.size;
    if (S.companions) {
      if (i->live) { bytes += i->live->f.size; companions++; }
      if (i->aae) { bytes += i->aae->f.size; companions++; }
    }
  }
  std::string what = plural(static_cast<int64_t>(g_exportItems.size()), "item", "items");
  if (companions) what += " and " + plural(companions, "companion file", "companion files");
  text(x, y, F_BODY, col(pal::ink2), what + "  \xC2\xB7  " + bytesText(bytes) + "  \xC2\xB7  copied exactly, metadata intact");
  y += 36;
  sectionLabel(x, y, "To");
  y += 22;
  R pathBox{x, y, w - 110, 34};
  rfill(pathBox, 7, col(0x000000, 0.25f));
  rstroke(pathBox, 7, col(0xFFFFFF, 0.08f));
  text(pathBox.x + 12, pathBox.cy() - lineH(F_BODY) / 2, F_BODY, col(pal::ink), fit(F_BODY, utf8(g_exportDest), pathBox.w - 24));
  if (button({pathBox.r() + 10, y, 100, 34}, "Choose\xE2\x80\xA6", B_PLAIN)) request(RQ_PICK_EXPORT, g_exportDest);
  y += 52;
  sectionLabel(x, y, "Names");
  y += 22;
  if (radio({x, y, w, 26}, "Keep the original names (IMG_1234.HEIC)", S.naming == 0)) S.naming = 0;
  y += 28;
  if (radio({x, y, w, 26}, "Start with the date taken (2026-11-11 13.22.05 IMG_1234.HEIC)", S.naming == 1)) S.naming = 1;
  y += 40;
  sectionLabel(x, y, "Folders");
  y += 22;
  float cw = w / 3;
  if (radio({x, y, cw, 26}, "All in one", S.layout == 0)) S.layout = 0;
  if (radio({x + cw, y, cw, 26}, "By year", S.layout == 1)) S.layout = 1;
  if (radio({x + cw * 2, y, cw, 26}, "By month", S.layout == 2)) S.layout = 2;
  y += 42;
  checkbox({x, y, w, 26}, "Include Live Photo videos and edit files (.AAE)", S.companions);
  y += 30;
  text(x + 28, y, F_SMALL, col(pal::ink3), "Files already there with the same name and size are skipped.");
  R go{c.r() - 28 - 130, c.b() - 24 - 36, 130, 36};
  R cancel{go.x - 10 - 100, go.y, 100, 36};
  if (button(cancel, "Cancel", B_GHOST) || keyPressed(VK_ESCAPE)) g_dialog = DLG_NONE;
  if (button(go, "Export", B_PRIMARY, ic::download) || keyPressed(VK_RETURN)) startExportNow();
  popOpacity();
}

static void macConnect(const MacHost& h) {
  g_add.target = h;
  g_add.stage = 1;
  g_add.message.clear();
  int gen = ++g_add.gen;
  background([h, gen] {
    std::string detail, lib;
    MacCheck c = checkMac(h, detail, &lib);
    onUi([h, c, detail, gen] {
      if (g_dialog != DLG_ADD_MAC || gen != g_add.gen) return;
      if (c == MacCheck::Ok) {
        MacHost keep = h;
        auto it = std::find_if(S.macs.begin(), S.macs.end(), [&](const MacHost& m) { return m.id() == keep.id(); });
        if (it == S.macs.end()) S.macs.push_back(keep); else *it = keep;
        saveSettings();
        rebuildSources();
        g_dialog = DLG_NONE;
        toast("Connected to " + (keep.name.empty() ? keep.host : keep.name) + " (" + detail + ")");
        for (auto& e : g_sources) if (e.id == keep.id()) openSource(e);
      } else if (c == MacCheck::NeedsKey) {
        g_add.stage = 2;
        g_add.password = TextField{};
        g_add.password.password = true;
        g_add.password.focused = true;
        g_add.message.clear();
      } else {
        g_add.stage = 4;
        g_add.message = detail;
        g_add.messageBad = true;
      }
    });
  });
}

static void drawAddMacDialog() {
  float a;
  R c = dialogCard(600, 540, a);
  pushOpacity(a);
  float x = c.x + 28, y = c.y + 24, w = c.w - 56;
  text(x, y, F_TITLE, col(pal::ink), "Add a Mac");
  y += 40;
  y += para({x, y, w, 100}, F_BODY, col(pal::ink2),
            "Camera Roll reads the Mac's Photos library over the network with Remote Login (SSH). Nothing is installed on the Mac.");
  y += 14;
  if (g_add.stage == 0 || g_add.stage == 4) {
    sectionLabel(x, y, "On your network");
    if (g_add.discovering) spinner(x + 150, y + 6, 5, col(pal::ink3));
    else if (iconButton({x + w - 28, y - 6, 28, 28}, ic::refresh, "Look again", false, 12)) {
      g_add.discovering = true;
      background([] {
        auto found = discoverMacs(2500);
        onUi([found] { g_add.found = found; g_add.discovering = false; });
      });
    }
    y += 24;
    if (g_add.found.empty() && !g_add.discovering) {
      text(x, y, F_SMALL, col(pal::ink3), "No Macs announced themselves. Type its name or address below.");
      y += 26;
    }
    for (int i = 0; i < static_cast<int>(g_add.found.size()) && i < 5; i++) {
      auto& m = g_add.found[i];
      R row{x, y, w, 48};
      bool sel = g_add.pick == i;
      bool hv = hover(row);
      rfill(row, 8, sel ? col(pal::accent, 0.14f) : col(0xFFFFFF, hv ? 0.06f : 0.03f));
      if (sel) rstroke(row, 8, col(pal::accent, 0.6f));
      icon(row.x + 24, row.cy(), ic::pc, 18, sel ? col(pal::accent) : col(pal::ink2));
      text(row.x + 50, row.y + 6, F_BOLD, col(pal::ink), m.name);
      std::string sub = m.host + (m.model.empty() ? "" : "  \xC2\xB7  " + m.model);
      text(row.x + 50, row.y + 26, F_SMALL, col(pal::ink3), sub);
      std::string st = m.sshSeen ? "Remote Login on" : "Remote Login off";
      text(row.r() - 14, row.cy() - lineH(F_SMALL) / 2, F_SMALL, m.sshSeen ? col(pal::good) : col(pal::warn), st, 2);
      if (clicked(row)) { g_add.pick = i; g_add.host.set(""); }
      y += 54;
    }
    y += 6;
    sectionLabel(x, y, "Or by name");
    y += 22;
    if (textField(g_add.host, {x, y, w, 34}, "MacBook-Pro.local or 192.168.1.20", ic::globe)) g_add.pick = -1;
    y += 48;
    sectionLabel(x, y, "Your account name on the Mac");
    y += 22;
    textField(g_add.user, {x, y, 260, 34}, "short name, e.g. james");
    y += 46;
    bool picked = g_add.pick >= 0 && g_add.pick < static_cast<int>(g_add.found.size());
    if (picked && !g_add.found[g_add.pick].sshSeen) {
      y += para({x, y, w, 80}, F_SMALL, col(pal::warn),
                "This Mac does not offer Remote Login yet. On the Mac: System Settings > General > Sharing > Remote Login, "
                "then click (i) and turn on \"Allow full disk access for remote users\".");
    }
    if (g_add.stage == 4 && !g_add.message.empty()) {
      y += 6;
      para({x, y, w, 90}, F_SMALL, g_add.messageBad ? col(pal::bad) : col(pal::ink2), g_add.message);
    }
    R go{c.r() - 28 - 130, c.b() - 24 - 36, 130, 36};
    R cancel{go.x - 10 - 100, go.y, 100, 36};
    if (button(cancel, "Cancel", B_GHOST) || keyPressed(VK_ESCAPE)) g_dialog = DLG_NONE;
    bool can = (picked || !trim(g_add.host.value()).empty()) && !trim(g_add.user.value()).empty();
    if (button(go, "Connect", B_PRIMARY, 0, can) || (can && keyPressed(VK_RETURN))) {
      MacHost h;
      if (!trim(g_add.host.value()).empty()) {
        h.host = trim(g_add.host.value());
        h.name = h.host;
        size_t dot = h.name.find(".local");
        if (dot != std::string::npos) h.name = h.name.substr(0, dot);
      } else {
        h = g_add.found[g_add.pick];
      }
      h.user = trim(g_add.user.value());
      macConnect(h);
    }
  } else if (g_add.stage == 1 || g_add.stage == 3) {
    spinner(c.cx(), y + 60, 14, col(pal::accent));
    text(c.cx(), y + 92, F_BODY, col(pal::ink), g_add.stage == 1 ? "Connecting to " + g_add.target.host + "\xE2\x80\xA6"
                                                                  : "Allowing this PC\xE2\x80\xA6", 1);
    R cancel{c.r() - 28 - 100, c.b() - 24 - 36, 100, 36};
    if (button(cancel, "Cancel", B_GHOST) || keyPressed(VK_ESCAPE)) {
      g_add.gen++;
      g_add.stage = 0;
    }
  } else if (g_add.stage == 2) {
    y += para({x, y, w, 100}, F_BODY, col(pal::ink),
              "Enter the password for " + g_add.target.user + " on " + (g_add.target.name.empty() ? g_add.target.host : g_add.target.name) +
                  " once. Camera Roll uses it only to add this PC's key to the Mac, and never stores it.");
    y += 16;
    textField(g_add.password, {x, y, 320, 34}, "Mac password", ic::lock);
    y += 46;
    if (!g_add.message.empty()) para({x, y, w, 60}, F_SMALL, col(pal::bad), g_add.message);
    R go{c.r() - 28 - 150, c.b() - 24 - 36, 150, 36};
    R cancel{go.x - 10 - 100, go.y, 100, 36};
    if (button(cancel, "Back", B_GHOST)) { g_add.stage = 0; g_add.password = TextField{}; }
    if (keyPressed(VK_ESCAPE)) g_dialog = DLG_NONE;
    bool can = !g_add.password.w.empty();
    if (button(go, "Allow this PC", B_PRIMARY, 0, can) || (can && keyPressed(VK_RETURN))) {
      std::wstring pw = g_add.password.w;
      SecureZeroMemory(g_add.password.w.data(), g_add.password.w.size() * sizeof(wchar_t));
      g_add.password = TextField{};
      g_add.password.password = true;
      g_add.stage = 3;
      MacHost h = g_add.target;
      int gen = ++g_add.gen;
      background([h, pw, gen]() mutable {
        std::string err;
        bool ok = installKey(h, pw, err);
        SecureZeroMemory(pw.data(), pw.size() * sizeof(wchar_t));
        onUi([h, ok, err, gen] {
          if (g_dialog != DLG_ADD_MAC || gen != g_add.gen) return;
          if (ok) macConnect(h);
          else { g_add.stage = 2; g_add.message = err; g_add.password.focused = true; }
        });
      });
    }
  }
  popOpacity();
}

// ---- frame ------------------------------------------------------------------------------------------------------------------------------------
static void handleEvents() {
  std::vector<std::function<void()>> posted;
  {
    std::lock_guard<std::mutex> lk(g_postMu);
    posted.swap(g_posted);
  }
  for (auto& f : posted) f();
  if (!g_lib) return;
  if (g_texGen != g_deviceGen) {
    // New device: every bitmap is gone.
    g_texGen = g_deviceGen;
    dropAllTextures();
    V.full.clear();
    V.fullOrder.clear();
    V.fullWanted.clear();
  }
  Events ev;
  g_lib->pump(ev);
  for (auto& t : ev.thumbs) {
    if (t.px.empty()) continue;
    auto b = upload(t.px);
    if (!b) continue;
    auto& slot = g_tex[t.item];
    bool first = !slot.bmp;
    g_texBytes -= slot.bytes;
    slot.bmp = b;
    slot.bytes = t.px.bytes();
    slot.used = G.frame;
    g_texBytes += slot.bytes;
    t.item->thumbEdge = std::min(t.px.w, t.px.h);
    if (first) t.item->thumbAt = now();
  }
  trimTextures();
  for (auto& f : ev.full) {
    V.fullWanted.erase(f.item);
    if (f.failed || f.px.empty()) { V.fullFailed.insert(f.item); continue; }
    if (!V.open) continue;
    auto b = upload(f.px);
    if (!b) { V.fullFailed.insert(f.item); continue; }
    V.full[f.item] = b;
    V.fullOrder.erase(std::remove(V.fullOrder.begin(), V.fullOrder.end(), f.item), V.fullOrder.end());
    V.fullOrder.push_back(f.item);
    while (V.fullOrder.size() > 4) {
      Item* old = V.fullOrder.front();
      V.fullOrder.erase(V.fullOrder.begin());
      if (old != V.item) V.full.erase(old); else V.fullOrder.push_back(old);
      if (V.fullOrder.size() <= 4) break;
    }
  }
  for (auto& l : ev.local) {
    if (l.failed) { V.localFailed.insert(l.item); continue; }
    V.localPath[l.item] = l.path;
    if (V.wantLocal && V.item == l.item && !l.item->isVideo()) {
      V.wantLocal = false;
      request(RQ_SHELL_OPEN, l.path);
    }
    if (V.open && V.item && V.item->live == l.item && V.playingLive && V.playerFor == nullptr) {
      V.player.open(l.path, false, false);
      V.playerFor = l.item;
    }
    if (V.open && V.info && V.item == l.item && !V.tags.count(l.item)) {
      V.tagsWanted.insert(l.item);
      g_lib->wantTags(l.item);
    }
  }
  for (auto& t : ev.tags) V.tags[t.item] = std::move(t.tags);
  if (ev.changed) {
    g_viewDirty = true;
  }
}

static void gridKeys() {
  if (g_view.empty() || g_search.focused) return;
  int n = static_cast<int>(g_view.size());
  int cur = g_focus < 0 ? -1 : g_focus;
  bool sh = in.shift;
  if (keyPressed(VK_RIGHT)) moveFocus(cur + 1, sh);
  if (keyPressed(VK_LEFT)) moveFocus(std::max(0, cur - 1), sh);
  if (keyPressed(VK_DOWN)) moveFocus(cur < 0 ? 0 : std::min(n - 1, cur + g_cols), sh);
  if (keyPressed(VK_UP)) moveFocus(cur < 0 ? 0 : std::max(0, cur - g_cols), sh);
  int page = std::max(1, static_cast<int>(g_gridR.h / (g_cellW + kGap))) * g_cols;
  if (keyPressed(VK_NEXT)) moveFocus(std::min(n - 1, std::max(0, cur) + page), sh);
  if (keyPressed(VK_PRIOR)) moveFocus(std::max(0, cur - page), sh);
  if (keyPressed(VK_HOME)) moveFocus(0, sh);
  if (keyPressed(VK_END)) moveFocus(n - 1, sh);
  if ((keyPressed(VK_RETURN) || keyPressed(VK_SPACE)) && g_focus >= 0) openViewer(g_focus);
  if (keyPressed(VK_ESCAPE)) clearSelection();
}

static void globalKeys() {
  for (wchar_t ch : in.chars) {
    if (ch == 1 && !g_search.focused && g_lib) { for (Item* i : g_view) i->selected = true; }       // Ctrl+A
    if (ch == 6) { g_search.focused = true; g_search.all = true; }                                      // Ctrl+F
    if (ch == 5 && g_lib && !g_view.empty()) { int n = selectedCount(); openExport(n ? selectedItems() : g_view); }  // Ctrl+E
    if (ch == 15) request(RQ_PICK_FOLDER);                                                              // Ctrl+O
  }
  if (!g_search.focused) {
    in.chars.erase(std::remove_if(in.chars.begin(), in.chars.end(), [](wchar_t c) { return c < 32; }), in.chars.end());
  }
  if (keyPressed(VK_F5) && g_lib && !g_lib->listing) g_lib->refresh();
  if (!g_search.focused && in.ctrl) {
    if (keyPressed(VK_OEM_PLUS) || keyPressed(VK_ADD)) { S.size = std::min(3, S.size + 1); saveSettings(); }
    if (keyPressed(VK_OEM_MINUS) || keyPressed(VK_SUBTRACT)) { S.size = std::max(0, S.size - 1); saveSettings(); }
  }
  if (!g_search.focused && !in.ctrl && keyPressed('I')) { S.details = !S.details; saveSettings(); }
}

static void drawToast() {
  double age = now() - g_toastAt;
  if (age > 4.5 || g_toast.empty()) return;
  float a = static_cast<float>(std::min(1.0, std::min(age / 0.2, (4.5 - age) / 0.4)));
  keepAnimating();
  float w = std::min(G.W - 40, textW(F_BODY, g_toast) + 40);
  R r{G.W / 2 - w / 2 + g_sidebarW / 2, G.H - kStatusH - 64 + (1 - a) * 10, w, 40};
  shadow(r, 10, 12, 0.6f * a);
  rfill(r, 10, col(0x262C3B, 0.98f * a));
  rstroke(r, 10, col(0xFFFFFF, 0.08f * a));
  text(r.cx(), r.cy() - lineH(F_BODY) / 2, F_BODY, col(pal::ink, a), fit(F_BODY, g_toast, w - 30), 1);
}

static void frame() {
  takeInput();
  handleEvents();
  if (g_viewDirty || (g_lib && g_lib->revision != g_viewRev && nowSec() - g_viewBuiltAt > (g_lib->listing ? 0.6 : 0.15))) {
    Item* focused = g_focus >= 0 && g_focus < static_cast<int>(g_view.size()) ? g_view[g_focus] : nullptr;
    rebuildView();
    g_viewStamp++;
    g_focus = g_anchor = -1;
    if (focused)
      for (int i = 0; i < static_cast<int>(g_view.size()); i++) if (g_view[i] == focused) { g_focus = g_anchor = i; break; }
    if (V.open && V.item) {
      V.index = -1;
      for (int i = 0; i < static_cast<int>(g_view.size()); i++) if (g_view[i] == V.item) { V.index = i; break; }
      if (V.index < 0) closeViewer();
    }
  }
  if (g_export && g_export->finished) {
    std::lock_guard<std::mutex> lk(g_export->mu);
    std::string s = fmt("Exported %d", g_export->copied);
    if (g_export->skipped) s += fmt(", %d already there", g_export->skipped);
    if (g_export->failed) s += fmt(", %d failed", g_export->failed);
    if (g_export->cancel) s = "Export cancelled. " + s;
    toast(s + " \xE2\x80\x94 " + utf8(g_exportDest));
    g_export.reset();
  }
  if (g_lib) g_lib->setBackground(!V.open || !g_lib->source->remote());

  int top = g_menu ? 3 : g_dialog ? 2 : V.open ? 1 : 0;
  setTopLayer(top);
  setLayer(0);

  if (!begin()) return;
  clear(G.mica ? D2D1::ColorF(0, 0, 0, 0) : col(pal::bg));
  float detailsTarget = (S.details && g_lib) ? 330.f : 0.f;
  g_detailsW = anim(hid("details-w"), detailsTarget, 16.f, 0.3f);
  float mainX = g_sidebarW, mainW = G.W - g_sidebarW - g_detailsW;
  fill({mainX, 0, G.W - mainX, G.H}, col(pal::bg, G.mica ? 0.94f : 1.f));
  g_gridR = {mainX, kHeaderTop, mainW, G.H - kHeaderTop - kStatusH};
  // Keys first for the topmost thing that wants them.
  if (top == 0) {
    globalKeys();
  }
  drawGrid();
  drawSidebar();
  drawHeader(mainX, mainW);
  if (top == 0) gridKeys();
  drawDetails({mainX + mainW, 0, g_detailsW, G.H - kStatusH});
  drawStatus({mainX, G.H - kStatusH, G.W - mainX, kStatusH});
  drawToast();
  drawViewer();
  if (g_dialog) {
    setLayer(2);
    if (g_dialog == DLG_EXPORT) drawExportDialog();
    else if (g_dialog == DLG_ADD_MAC) drawAddMacDialog();
    setLayer(0);
  }
  if (g_menu) {
    setLayer(3);
    static const std::vector<std::string> sorts = {"Newest first", "Oldest first", "Name", "Largest first"};
    static const std::vector<std::string> groups = {"Month", "Day", "Year", "Folder", "None"};
    int r = -1;
    if (g_menu == 1) {
      r = menu(g_menuAnchor, sorts, S.sort, 190);
      if (r >= 0) { S.sort = r; g_viewDirty = true; saveSettings(); }
    } else if (g_menu == 2) {
      r = menu(g_menuAnchor, groups, S.group, 170);
      if (r >= 0) { S.group = r; g_viewDirty = true; saveSettings(); }
    } else if (g_menu == 3) {
      std::string id = g_add.message;
      r = menu(g_menuAnchor, {"Remove from the list"}, -1, 200);
      if (r == 0) {
        S.macs.erase(std::remove_if(S.macs.begin(), S.macs.end(), [&](const MacHost& m) { return m.id() == id; }), S.macs.end());
        S.recent.erase(std::remove_if(S.recent.begin(), S.recent.end(), [&](const std::wstring& f) { return "dir:" + lower(utf8(f)) == id; }),
                       S.recent.end());
        if (g_currentId == id) { closeViewer(); dropAllTextures(); g_lib.reset(); g_currentId.clear(); g_view.clear(); g_rows.clear(); }
        rebuildSources();
        saveSettings();
      }
    }
    if (r != -1) g_menu = 0;
    setLayer(0);
  }
  setLayer(top);
  drawTooltip();
  end();
  LPCWSTR want = cursorWanted();
  if (want != g_cursor.load()) {
    g_cursor = want;
    PostMessageW(g_hwnd, WM_APP_CURSOR, 0, 0);
  }
}

static void renderThread() {
  nameThread(L"render");
  ComInit com;
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
  videoStartup();
  if (!ui::init(g_hwnd)) {
    MessageBoxW(g_hwnd, L"Could not start Direct3D / Direct2D.", L"Camera Roll", MB_ICONERROR);
    PostMessageW(g_hwnd, WM_CLOSE, 0, 0);
    return;
  }
  rebuildSources();
  if (!g_argFolder.empty()) {
    // Opened with a folder (Open with, or a shortcut): show it without adding it to the list.
    SourceEntry e{SourceEntry::Folder};
    e.folder = g_argFolder;
    e.name = baseName(utf8(g_argFolder));
    e.id = "dir:" + lower(utf8(g_argFolder));
    openSource(e);
  } else {
    // Reopen what was open last time (folders and Macs; phones open when they appear).
    for (auto& e : g_sources)
      if (e.id == S.lastSource && e.kind != SourceEntry::Device && e.present) { openSource(e); break; }
  }
  double lastDevScan = 0;
  while (!g_quit) {
    if (g_devicesChanged.exchange(false)) lastDevScan = nowSec() + 1.2;  // debounce plug-in storms
    if (lastDevScan > 0 && nowSec() >= lastDevScan) { lastDevScan = 0; scanDevices(); }
    if (IsIconic(g_hwnd)) { WaitForSingleObject(g_wakeEvent, 200); continue; }
    frame();
    if (!animating()) WaitForSingleObject(g_wakeEvent, 250);
  }
  closeViewer();
  dropAllTextures();
  g_lib.reset();
  ui::shutdown();
}

// ---- window --------------------------------------------------------------------------------------------------------------------------------
static std::wstring pickFolder(HWND owner, const std::wstring& start, const wchar_t* title) {
  ComPtr<IFileOpenDialog> d;
  if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&d)))) return {};
  DWORD o = 0;
  d->GetOptions(&o);
  d->SetOptions(o | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
  d->SetTitle(title);
  if (!start.empty()) {
    ComPtr<IShellItem> si;
    if (SUCCEEDED(SHCreateItemFromParsingName(start.c_str(), nullptr, IID_PPV_ARGS(&si)))) d->SetFolder(si.Get());
  }
  if (FAILED(d->Show(owner))) return {};
  ComPtr<IShellItem> r;
  if (FAILED(d->GetResult(&r))) return {};
  PWSTR p = nullptr;
  std::wstring out;
  if (SUCCEEDED(r->GetDisplayName(SIGDN_FILESYSPATH, &p))) out = p;
  CoTaskMemFree(p);
  return out;
}

static LRESULT CALLBACK wndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
  switch (msg) {
    case WM_SIZE:
      if (wp != SIZE_MINIMIZED) requestResize(LOWORD(lp), HIWORD(lp));
      wake();
      return 0;
    case WM_MOUSEMOVE: {
      TRACKMOUSEEVENT t{sizeof t, TME_LEAVE, hwnd, 0};
      TrackMouseEvent(&t);
      onMouseMove(static_cast<float>(GET_X_LPARAM(lp)), static_cast<float>(GET_Y_LPARAM(lp)));
      wake();
      return 0;
    }
    case WM_MOUSELEAVE:
      onLeave();
      wake();
      return 0;
    case WM_LBUTTONDOWN:
    case WM_LBUTTONDBLCLK:
      SetCapture(hwnd);
      onButton(0, true, msg == WM_LBUTTONDBLCLK, static_cast<float>(GET_X_LPARAM(lp)), static_cast<float>(GET_Y_LPARAM(lp)));
      wake();
      return 0;
    case WM_LBUTTONUP:
      onButton(0, false, false, static_cast<float>(GET_X_LPARAM(lp)), static_cast<float>(GET_Y_LPARAM(lp)));
      if (GetCapture() == hwnd) ReleaseCapture();
      wake();
      return 0;
    case WM_RBUTTONUP:
      onButton(1, false, false, static_cast<float>(GET_X_LPARAM(lp)), static_cast<float>(GET_Y_LPARAM(lp)));
      wake();
      return 0;
    case WM_CAPTURECHANGED:
      if (reinterpret_cast<HWND>(lp) != hwnd) {
        POINT p;
        GetCursorPos(&p);
        ScreenToClient(hwnd, &p);
        onButton(0, false, false, static_cast<float>(p.x), static_cast<float>(p.y));
      }
      return 0;
    case WM_MOUSEWHEEL:
      onWheel(GET_WHEEL_DELTA_WPARAM(wp) / static_cast<float>(WHEEL_DELTA));
      wake();
      return 0;
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN:
      if (wp == VK_F4 && (GetKeyState(VK_MENU) < 0)) break;
      onKey(static_cast<int>(wp));
      wake();
      if (msg == WM_SYSKEYDOWN) break;
      return 0;
    case WM_CHAR:
      onChar(static_cast<wchar_t>(wp));
      wake();
      return 0;
    case WM_SETCURSOR:
      if (LOWORD(lp) == HTCLIENT) {
        LPCWSTR c = g_cursor.load();
        SetCursor(c ? LoadCursorW(nullptr, c) : nullptr);
        return TRUE;
      }
      break;
    case WM_APP_CURSOR: {
      POINT p;
      if (GetCursorPos(&p) && WindowFromPoint(p) == hwnd) {
        RECT rc;
        GetClientRect(hwnd, &rc);
        ScreenToClient(hwnd, &p);
        if (PtInRect(&rc, p)) {
          LPCWSTR c = g_cursor.load();
          SetCursor(c ? LoadCursorW(nullptr, c) : nullptr);
        }
      }
      return 0;
    }
    case WM_DPICHANGED: {
      const RECT* rc = reinterpret_cast<const RECT*>(lp);
      SetWindowPos(hwnd, nullptr, rc->left, rc->top, rc->right - rc->left, rc->bottom - rc->top, SWP_NOZORDER | SWP_NOACTIVATE);
      return 0;
    }
    case WM_GETMINMAXINFO: {
      float s = GetDpiForWindow(hwnd) / 96.f;
      auto* mm = reinterpret_cast<MINMAXINFO*>(lp);
      mm->ptMinTrackSize = {static_cast<LONG>(960 * s), static_cast<LONG>(600 * s)};
      return 0;
    }
    case WM_DEVICECHANGE:
      if (wp == DBT_DEVNODES_CHANGED || wp == DBT_DEVICEARRIVAL || wp == DBT_DEVICEREMOVECOMPLETE) {
        g_devicesChanged = true;
        wake();
      }
      return TRUE;
    case WM_ERASEBKGND:
      return 1;
    case WM_PAINT:
      ValidateRect(hwnd, nullptr);
      return 0;
    case WM_APP_REQ: {
      std::unique_ptr<Req> r(reinterpret_cast<Req*>(lp));
      if (r->kind == RQ_PICK_FOLDER) {
        std::wstring f = pickFolder(hwnd, L"", L"Open a folder of photos");
        if (!f.empty()) onUi([f] {
            addRecentFolder(f);
            for (auto& e : g_sources) if (e.id == "dir:" + lower(utf8(f))) { g_currentId.clear(); openSource(e); }
          });
      } else if (r->kind == RQ_PICK_EXPORT) {
        std::wstring f = pickFolder(hwnd, r->arg, L"Export to");
        if (!f.empty()) onUi([f] { g_exportDest = f; });
      } else if (r->kind == RQ_SHELL_OPEN) {
        ShellExecuteW(hwnd, L"open", r->arg.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
      }
      return 0;
    }
    case WM_CLOSE:
      S.place.length = sizeof S.place;
      if (GetWindowPlacement(hwnd, &S.place)) S.havePlace = true;
      break;
    case WM_DESTROY:
      PostQuitMessage(0);
      return 0;
  }
  return DefWindowProcW(hwnd, msg, wp, lp);
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int show) {
  // ssh.exe starts us as its SSH_ASKPASS helper while adding this PC's key to a Mac.
  if (askpassMain()) return 0;
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  {
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argv && argc > 1 && dirExists(argv[1])) {
      wchar_t full[MAX_PATH * 4];
      g_argFolder = GetFullPathNameW(argv[1], MAX_PATH * 4, full, nullptr) ? full : argv[1];
      while (g_argFolder.size() > 3 && (g_argFolder.back() == L'\\' || g_argFolder.back() == L'/')) g_argFolder.pop_back();
    }
    LocalFree(argv);
  }
  CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
  loadSettings();
  g_wakeEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  g_libraryWake = [] { wake(); };
  extern void (*g_videoWake)();
  g_videoWake = [] { wake(); };

  WNDCLASSEXW wc{sizeof wc};
  wc.style = CS_DBLCLKS;
  wc.lpfnWndProc = wndProc;
  wc.hInstance = inst;
  wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
  wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
  if (!wc.hIcon) wc.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
  wc.hbrBackground = nullptr;
  wc.lpszClassName = L"CameraRollWindow";
  RegisterClassExW(&wc);
  float s = GetDpiForSystem() / 96.f;
  g_hwnd = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP, wc.lpszClassName, L"Camera Roll", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT,
                           CW_USEDEFAULT, static_cast<int>(1480 * s), static_cast<int>(940 * s), nullptr, nullptr, inst, nullptr);
  if (!g_hwnd) return 1;
  BOOL dark = TRUE;
  DwmSetWindowAttribute(g_hwnd, 20 /*DWMWA_USE_IMMERSIVE_DARK_MODE*/, &dark, sizeof dark);
  int backdrop = 2;  // DWMSBT_MAINWINDOW: Mica
  if (SUCCEEDED(DwmSetWindowAttribute(g_hwnd, 38 /*DWMWA_SYSTEMBACKDROP_TYPE*/, &backdrop, sizeof backdrop))) {
    MARGINS m{-1, -1, -1, -1};
    DwmExtendFrameIntoClientArea(g_hwnd, &m);
    G.mica = true;
  } else {
    COLORREF cap = RGB(14, 17, 24);
    DwmSetWindowAttribute(g_hwnd, 35 /*DWMWA_CAPTION_COLOR*/, &cap, sizeof cap);
  }
  if (S.havePlace) {
    WINDOWPLACEMENT p = S.place;
    if (show == SW_SHOWMINIMIZED || show == SW_MINIMIZE || show == SW_SHOWMINNOACTIVE) p.showCmd = show;
    SetWindowPlacement(g_hwnd, &p);
  } else {
    ShowWindow(g_hwnd, show);
  }
  std::thread render(renderThread);
  MSG msg;
  while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
    TranslateMessage(&msg);
    DispatchMessageW(&msg);
  }
  g_quit = true;
  wake();
  render.join();
  saveSettings();
  CoUninitialize();
  return 0;
}
