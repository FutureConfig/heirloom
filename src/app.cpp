// Heirloom: a Win32 window drawn with Direct2D on its own render thread.
// The window thread only gathers input and runs the few things that need it (file dialogs,
// device notifications); everything else, the photo library included, lives on the render
// thread, which draws whenever something changed and every refresh while anything moves.
#include "demo.h"
#include "telemetry.h"
#include "update.h"
#include "usage.h"
#include "version.h"
#include "exporter.h"
#include "ios.h"
#include "library.h"
#include "mac.h"
#include "photos.h"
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

static const char* kVersion = HEIRLOOM_VERSION;

// ---- cross-thread plumbing ---------------------------------------------------------------------
static HWND g_hwnd;
static HANDLE g_wakeEvent;
static std::atomic<bool> g_quit{false};
static std::atomic<bool> g_devicesChanged{true};
static std::atomic<LPCWSTR> g_cursor{IDC_ARROW};
constexpr UINT WM_APP_REQ = WM_APP + 1;
constexpr UINT WM_APP_CURSOR = WM_APP + 2;
constexpr UINT WM_APP_RESTART = WM_APP + 3;  // the updater put a new version in place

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
enum ReqKind { RQ_PICK_FOLDER = 1, RQ_PICK_EXPORT, RQ_SHELL_OPEN, RQ_REVEAL, RQ_USAGE_LOG };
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
  int group = 0; // month, day, year, folder, none, moment
  int groupPhotos = 5;  // the same, for Photos libraries (iPhone, Mac): moments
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
static bool g_demo = false;  // --demo: invented libraries, nothing real touched

static std::wstring settingsPath() { return appDir() + (g_demo ? L"\\demo-settings.json" : L"\\native-settings.json"); }
static void loadSettings() {
  std::string t;
  if (!readFile(settingsPath(), t)) return;
  Json j = parseJson(t);
  S.size = std::clamp(static_cast<int>(j["size"].i64(1)), 0, 3);
  S.sort = std::clamp(static_cast<int>(j["sort"].i64(0)), 0, 3);
  S.group = std::clamp(static_cast<int>(j["group"].i64(0)), 0, 4);
  S.groupPhotos = std::clamp(static_cast<int>(j["groupPhotos"].i64(5)), 0, 5);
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
  o.ki("size", S.size).ki("sort", S.sort).ki("group", S.group).ki("groupPhotos", S.groupPhotos).kb("details", S.details);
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
  enum Kind { Device, Mac, Folder, Iphone } kind;
  std::string id, name, sub;
  DeviceInfo dev;
  IosDevice ios;
  MacHost mac;
  std::wstring folder;
  bool present = true;
  int demo = 0;  // --demo: which invented library
};
static std::vector<DeviceInfo> g_devices;
static std::vector<IosDevice> g_iphones;  // through Apple's service (Apple Devices installed)
static std::vector<SourceEntry> g_sources;
static std::string g_currentId;
static std::unique_ptr<Library> g_lib;
static bool g_opening = false;
static std::string g_openError;
static int g_openSeq = 0;       // which opening this is, for usage statistics
static double g_openedAt = 0;   // and when it began
static std::string g_openingName;

static void rebuildSources() {
  g_sources.clear();
  if (g_demo) {
    SourceEntry a{SourceEntry::Iphone};
    a.name = "Sam's iPhone";
    a.sub = "Connected by USB \xC2\xB7 Photos library";
    a.id = "demo-iphone";
    a.demo = 1;
    g_sources.push_back(a);
    SourceEntry b{SourceEntry::Mac};
    b.name = "Studio iMac";
    b.sub = "Sam\xE2\x80\x99s library";
    b.id = "demo-mac";
    b.demo = 2;
    g_sources.push_back(b);
    return;
  }
  for (auto& d : g_iphones) {
    SourceEntry e{SourceEntry::Iphone};
    e.name = d.name.empty() ? "iPhone" : d.name;
    e.sub = "Connected by USB \xC2\xB7 Photos library";
    e.ios = d;
    e.id = "ios:" + d.udid;
    g_sources.push_back(e);
  }
  for (auto& d : g_devices) {
    // A phone Apple's service already has: the Photos library beats the plain camera roll.
    std::wstring pnp = lowerW(d.pnpId);
    bool dup = false;
    for (auto& i : g_iphones) {
      std::string u = lower(i.udid);
      u.erase(std::remove(u.begin(), u.end(), '-'), u.end());
      if (!u.empty() && pnp.find(wide(u)) != std::wstring::npos) dup = true;
    }
    if (dup || (d.apple && !g_iphones.empty() && g_iphones.size() == 1 && std::count_if(g_devices.begin(), g_devices.end(), [](const DeviceInfo& x) { return x.apple; }) == 1)) continue;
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
    // Each account on a Mac has its own Photos library, so say whose this is.
    e.sub = m.user.empty() ? m.host : m.user + "\xE2\x80\x99s library";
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
enum Filter { FL_ALL, FL_FAVS, FL_PLACES,
              FL_PHOTOS, FL_VIDEOS, FL_LIVE, FL_PORTRAIT, FL_SELFIES, FL_PANOS, FL_SLOMO, FL_TIMELAPSE, FL_SCREENSHOTS,
              FL_SCREENREC, FL_SPATIAL, FL_BURSTS, FL_RAW, FL_EDITED,
              FL_DUPLICATES, FL_HIDDEN, FL_DELETED,
              FL_ALBUM, FL_PERSON, FL_COLLECTION, FL_PPERSON, FL_COUNT };
static const char* kFilterName[] = {"All items", "Favourites", "Places", "Photos", "Videos", "Live Photos", "Portrait", "Selfies",
                                    "Panoramas", "Slo-mo", "Time-lapse", "Screenshots", "Screen recordings", "Spatial", "Bursts", "RAW",
                                    "Edited", "Duplicates", "Hidden", "Recently deleted", "", "", "", ""};
static const wchar_t kFilterIcon[] = {ic::all, ic::heart, ic::pin, ic::photo, ic::video, ic::liveRing, ic::person, ic::selfie,
                                      ic::pano, ic::stopwatch, ic::clock, ic::screenshot, ic::monitor, ic::cube, ic::burst, ic::raw,
                                      ic::edit, ic::copy, ic::hide, ic::trash, ic::album, ic::person, ic::album, ic::person};
static int g_filter = FL_ALL;
static std::string g_filterArg;  // album / person (sources without a Photos library)
static TextField g_search;
static std::vector<Item*> g_view;
struct Group { std::string title, sub; int start = 0, count = 0; };
static std::vector<Group> g_groups;
static int g_counts[FL_COUNT] = {};
static std::vector<std::pair<std::string, int>> g_albums, g_people;
static int64_t g_viewRev = -1;
static bool g_viewDirty = true;
static double g_viewBuiltAt = 0;

// What a Photos library adds: browsing its memories, trips, people and places, and opening one.
enum Browse { BR_NONE, BR_MEMORIES, BR_TRIPS, BR_PEOPLE, BR_PLACES };
static const char* kBrowseName[] = {"", "Memories", "Trips", "People & Pets", "Places"};
static int g_browse = BR_NONE;      // a page of cards instead of the grid
static int g_browseBack = BR_NONE;  // the page a collection was opened from
static int g_coll = -1;             // FL_COLLECTION: into photos->collections; FL_PPERSON: into photos->people
static std::vector<uint8_t> g_member;  // per asset: in the open collection / person
static const PhotosModel* g_memberOf = nullptr;
static std::vector<Item*> g_itemOfAsset;  // asset -> its item
static std::map<std::string, ComPtr<ID2D1Bitmap>> g_crops;  // sharp face crops by key
static std::set<std::string> g_cropWanted;

static const PhotosModel* photosNow() { return g_lib && g_lib->photos ? g_lib->photos.get() : nullptr; }
static const PhotoAsset* assetOf(const Item* i) {
  const PhotosModel* m = photosNow();
  return m ? m->asset(i->f.asset) : nullptr;
}
static Item* itemOfAsset(int a) { return a >= 0 && a < static_cast<int>(g_itemOfAsset.size()) ? g_itemOfAsset[a] : nullptr; }

static void rebuildMembership() {
  const PhotosModel* m = photosNow();
  g_memberOf = m;
  g_member.assign(m ? m->assets.size() : 0, 0);
  if (!m) return;
  if (g_filter == FL_COLLECTION && g_coll >= 0 && g_coll < static_cast<int>(m->collections.size()))
    for (int a : m->collections[g_coll].assets) g_member[a] = 1;
  if (g_filter == FL_PPERSON && g_coll >= 0 && g_coll < static_cast<int>(m->people.size()))
    for (int a : m->people[g_coll].assets) g_member[a] = 1;
}

static int groupMode() {
  int mode = photosNow() ? S.groupPhotos : S.group;
  if (mode == 5 && !photosNow()) mode = 0;
  return (S.sort >= 2 && mode != 3) ? 4 : mode;  // date groups only make sense sorted by date
}

static bool passes(Item* i, int f) {
  uint32_t fl = i->flags;
  switch (f) {
    case FL_HIDDEN: return (fl & F_HIDDEN) && !(fl & F_TRASHED);
    case FL_DELETED: return fl & F_TRASHED;
    case FL_COLLECTION:
    case FL_PPERSON: {
      int a = i->f.asset;
      if (a < 0 || a >= static_cast<int>(g_member.size()) || !g_member[a]) return false;
      return !(fl & (F_HIDDEN | F_TRASHED));
    }
    default: break;
  }
  if (fl & F_SET_ASIDE) return false;  // hidden, deleted and shared-album items have their own places
  switch (f) {
    case FL_ALL: return true;
    case FL_FAVS: return fl & F_FAVORITE;
    case FL_PLACES: return fl & F_LOCATION;
    case FL_PHOTOS: return !(fl & F_VIDEO);
    case FL_VIDEOS: return fl & F_VIDEO;
    case FL_LIVE: return fl & F_LIVE;
    case FL_PORTRAIT: return fl & F_PORTRAIT;
    case FL_SELFIES: return fl & F_SELFIE;
    case FL_PANOS: return fl & F_PANO;
    case FL_SLOMO: return fl & F_SLOMO;
    case FL_TIMELAPSE: return fl & F_TIMELAPSE;
    case FL_SCREENSHOTS: return fl & F_SCREENSHOT;
    case FL_SCREENREC: return fl & F_SCREENREC;
    case FL_SPATIAL: return fl & F_SPATIAL;
    case FL_BURSTS: return fl & F_BURST;
    case FL_RAW: return fl & F_RAW;
    case FL_EDITED: return fl & F_EDITED;
    case FL_DUPLICATES: return fl & F_DUPLICATE;
    case FL_ALBUM: return i->meta && std::find(i->meta->albums.begin(), i->meta->albums.end(), g_filterArg) != i->meta->albums.end();
    case FL_PERSON: return i->meta && std::find(i->meta->people.begin(), i->meta->people.end(), g_filterArg) != i->meta->people.end();
  }
  return true;
}

static std::string dateRange(Wall a, Wall b) {
  if (!a) return {};
  Civil x = civil(a), y = civil(b ? b : a);
  if (x.y == y.y && x.mo == y.mo && x.d == y.d) return fmt("%d %s %d", x.d, monthName(x.mo), x.y);
  if (x.y == y.y && x.mo == y.mo) return fmt("%d\xE2\x80\x93%d %s %d", x.d, y.d, monthName(x.mo), x.y);
  if (x.y == y.y) return fmt("%d %s \xE2\x80\x93 %d %s %d", x.d, monthShort(x.mo), y.d, monthShort(y.mo), x.y);
  return fmt("%d %s %d \xE2\x80\x93 %d %s %d", x.d, monthShort(x.mo), x.y, y.d, monthShort(y.mo), y.y);
}

static std::string groupKey(Item* i, int mode) {
  if (mode == 3) return i->folder;
  if (mode == 5) {
    const PhotoAsset* a = assetOf(i);
    if (a && a->moment >= 0) return "m" + std::to_string(a->moment);
    mode = 1;  // no moment (shared albums): by day
  }
  if (!i->taken) return "~";
  Civil c = civil(i->taken);
  if (mode == 0) return fmt("%04d-%02d", c.y, c.mo);
  if (mode == 1) return fmt("%04d-%02d-%02d", c.y, c.mo, c.d);
  if (mode == 2) return fmt("%04d", c.y);
  return "";
}
/** Title, and what goes before the counts in the subtitle. */
static std::string groupTitle(Item* i, int mode, std::string& lead) {
  lead.clear();
  if (mode == 3) return i->folder.empty() ? "(top level)" : i->folder;
  const PhotosModel* m = photosNow();
  const PhotoAsset* a = assetOf(i);
  if (mode == 5 && a && a->moment >= 0) {
    const PhotoCollection& c = m->collections[a->moment];
    std::string when = dateRange(c.start, c.end);
    if (c.title.empty()) return when;
    lead = when;
    return c.title;
  }
  if (mode == 5) mode = 1;
  if (!i->taken) return "Unknown date";
  Civil c = civil(i->taken);
  if (mode == 1 && a && a->day >= 0) {
    // Photos' name for the day ("Navy Pier", "Christmas Day").
    const PhotoCollection& d = m->collections[a->day];
    lead = d.title;
  }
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
  g_itemOfAsset.clear();
  if (!g_lib) return;
  g_viewRev = g_lib->revision;
  const PhotosModel* pm = photosNow();
  if (pm) {
    g_itemOfAsset.assign(pm->assets.size(), nullptr);
    for (Item* i : g_lib->shown)
      if (i->f.asset >= 0 && i->f.asset < static_cast<int>(pm->assets.size())) g_itemOfAsset[i->f.asset] = i;
  }
  if (pm != g_memberOf) rebuildMembership();
  if ((g_filter == FL_COLLECTION || g_filter == FL_PPERSON) && !pm) g_filter = FL_ALL;
  std::vector<std::string> terms;
  for (auto& t : split(lower(trim(g_search.value())), ' '))
    if (!t.empty()) terms.push_back(t);
  std::map<std::string, int> albums, people;
  for (Item* i : g_lib->shown) {
    for (int f = 0; f < FL_ALBUM; f++)
      if (passes(i, f)) g_counts[f]++;
    if (i->meta && !pm) {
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
  int mode = groupMode();
  std::vector<std::string> leads;
  if (mode == 4) {
    if (!g_view.empty()) { g_groups.push_back({"", "", 0, static_cast<int>(g_view.size())}); leads.push_back({}); }
  } else {
    std::string last = "\x01";
    for (int i = 0; i < static_cast<int>(g_view.size()); i++) {
      std::string k = groupKey(g_view[i], mode);
      if (k != last || g_groups.empty()) {
        std::string lead;
        g_groups.push_back({groupTitle(g_view[i], mode, lead), "", i, 0});
        leads.push_back(lead);
        last = k;
      }
      g_groups.back().count++;
    }
  }
  for (size_t gi = 0; gi < g_groups.size(); gi++) {
    auto& g = g_groups[gi];
    int v = 0;
    for (int i = g.start; i < g.start + g.count; i++) v += g_view[i]->isVideo();
    int p = g.count - v;
    if (v && p) g.sub = plural(p, "photo", "photos") + ", " + plural(v, "video", "videos");
    else if (v) g.sub = plural(v, "video", "videos");
    else g.sub = plural(p, "photo", "photos");
    if (!leads[gi].empty()) g.sub = leads[gi] + "  \xC2\xB7  " + g.sub;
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

// Navigation within a Photos library.
static float g_bScroll = 0, g_bScrollT = 0;
static const char* filterLabel(int f);
static usage::Page currentPage();
static void showFilter(int f, const std::string& arg = {}) {
  g_filter = f;
  g_filterArg = arg;
  g_browse = g_browseBack = BR_NONE;
  g_viewDirty = true;
  g_scrollTarget = 0;
  if (f != FL_ALL) usage::track("filter_used", filterLabel(f), 1, telemetry::Props().s("filter", filterLabel(f)));
}
static void showBrowse(int b) {
  if (g_browse != b) { g_bScroll = g_bScrollT = 0; g_search.set(""); }
  g_browse = b;
  g_browseBack = BR_NONE;
  if (b == BR_MEMORIES) telemetry::used(telemetry::Use::Memories);
  else if (b == BR_TRIPS) telemetry::used(telemetry::Use::Trips);
  else if (b == BR_PEOPLE) telemetry::used(telemetry::Use::People);
  else if (b == BR_PLACES) telemetry::used(telemetry::Use::Places);
}
static void openCollection(int c, bool person) {
  telemetry::used(person ? telemetry::Use::Person : telemetry::Use::Collection);
  if (g_browse != BR_NONE) g_search.set("");
  g_browseBack = g_browse;
  g_browse = BR_NONE;
  g_filter = person ? FL_PPERSON : FL_COLLECTION;
  g_coll = c;
  usage::add(usage::Tally::Collections);
  {
    const char* kind = usage::pageName(currentPage());
    if (person && g_lib && g_lib->photos && c >= 0 && c < static_cast<int>(g_lib->photos->people.size()) && g_lib->photos->people[c].kind)
      kind = "pet";
    usage::track("collection_opened", kind, 1, telemetry::Props().s("kind", kind));
  }
  rebuildMembership();
  g_viewDirty = true;
  g_scrollTarget = 0;
}
static void goBack() {
  if (g_browseBack != BR_NONE) {
    g_browse = g_browseBack;
    g_browseBack = BR_NONE;
    g_filter = FL_ALL;
    g_viewDirty = true;
  }
}

// ---- what is being done, for detailed usage statistics (usage.h) -------------------------------------
/** The page behind the viewer and the dialogs. */
static usage::Page currentPage() {
  using P = usage::Page;
  switch (g_browse) {
    case BR_MEMORIES: return P::Memories;
    case BR_TRIPS: return P::Trips;
    case BR_PEOPLE: return P::People;
    case BR_PLACES: return P::Places;
    default: break;
  }
  if (g_filter == FL_PPERSON || g_filter == FL_PERSON) return P::Person;
  if (g_filter == FL_ALBUM) return P::Album;
  if (g_filter == FL_COLLECTION && g_lib && g_lib->photos && g_coll >= 0 && g_coll < static_cast<int>(g_lib->photos->collections.size())) {
    switch (g_lib->photos->collections[g_coll].kind) {
      case PhotoCollection::Memory: return P::Memory;
      case PhotoCollection::Trip: return P::Trip;
      case PhotoCollection::Place: return P::Place;
      default: return P::Album;
    }
  }
  return P::Library;
}
/** The filter in use, by our own name for it. Hidden and Recently deleted are not told apart from Duplicates. */
static const char* filterLabel(int f) {
  static const char* names[] = {"all", "favourites", "places", "photos", "videos", "live_photos", "portrait", "selfies", "panoramas",
                                "slo_mo", "time_lapse", "screenshots", "screen_recordings", "spatial", "bursts", "raw", "edited",
                                "utilities", "utilities", "utilities", "album", "person", "collection", "person"};
  static_assert(std::size(names) == FL_COUNT);
  return names[std::clamp(f, 0, FL_COUNT - 1)];
}
static const char* sourceLabel() {
  if (g_currentId.rfind("demo", 0) == 0 || g_demo) return "demo";
  if (g_currentId.rfind("ios:", 0) == 0) return "iphone";
  if (g_currentId.rfind("pnp:", 0) == 0) return "device_files";
  if (g_currentId.rfind("dir:", 0) == 0) return "folder";
  return "mac";
}
static void viewChanged(const char* what, const char* to) {
  usage::track("view_changed", std::string(what) + to, 1, telemetry::Props().s("what", what).s("to", to));
}
static const char* const kSortLabel[] = {"newest", "oldest", "name", "largest"};
static const char* const kGroupLabel[] = {"month", "day", "year", "folder", "none", "moment"};
static const char* const kSizeLabel[] = {"small", "medium", "large", "extra_large"};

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
enum Dialog { DLG_NONE, DLG_EXPORT, DLG_ADD_MAC, DLG_ABOUT, DLG_USAGE };
static int g_dialog = DLG_NONE;
static int g_menu = 0;  // 1 sort, 2 group, 3 source context
static R g_menuAnchor;
static std::string g_toast;
static double g_toastAt = -100;
static std::shared_ptr<ExportState> g_export;
static std::wstring g_exportDest;
static std::vector<Item*> g_exportItems;
static double g_exportAt = 0;              // when it began
static telemetry::Props g_exportWhat;      // what was asked for, in labels and ranges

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
  g_browse = g_browseBack = BR_NONE;
  g_coll = -1;
  g_member.clear();
  g_memberOf = nullptr;
  g_crops.clear();
  g_cropWanted.clear();
  g_openError.clear();
  g_currentId = e.id;
  g_openSeq++;
  g_openedAt = nowSec();
  g_openingName = e.name;
  S.lastSource = e.id;
  g_opening = true;
  g_viewDirty = true;
  std::string id = e.id;
  if (!e.demo)  // the kind of source, never which one
    telemetry::used(e.kind == SourceEntry::Iphone   ? telemetry::Use::IphoneLibrary
                    : e.kind == SourceEntry::Mac    ? telemetry::Use::MacLibrary
                    : e.kind == SourceEntry::Folder ? telemetry::Use::Folder
                                                    : telemetry::Use::DeviceFiles);
  if (e.demo) {
    g_lib = std::make_unique<Library>(openDemo(e.demo, e.name, e.id, e.kind == SourceEntry::Mac));
    g_lib->refresh();
    g_opening = false;
    return;
  }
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
  if (e.kind == SourceEntry::Iphone) {
    IosDevice d = e.ios;
    background([d, id] {
      std::string err;
      auto src = openIphone(d, err);
      onUi([src, err, id] {
        if (g_currentId != id) return;
        g_opening = false;
        if (!src) { g_openError = err; return; }
        g_lib = std::make_unique<Library>(src);
        g_lib->refresh();
        g_viewDirty = true;
      });
    });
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
  telemetry::used(telemetry::Use::FolderAdded);
  auto it = std::find_if(S.recent.begin(), S.recent.end(), [&](const std::wstring& x) { return _wcsicmp(x.c_str(), f.c_str()) == 0; });
  if (it != S.recent.end()) S.recent.erase(it);
  S.recent.insert(S.recent.begin(), f);
  if (S.recent.size() > 6) S.recent.resize(6);
  rebuildSources();
  saveSettings();
}

static void scanDevices() {
  background([] {
    std::vector<IosDevice> phones = iosDevices();
    for (auto& p : phones) {
      // Its name, for the sidebar (a quick lockdown question; pairing not needed for this).
      IosSession s;
      std::string err;
      if (s.open(p, err)) {
        p.name = s.device().name;
        p.productType = s.device().productType;
        p.iosVersion = s.device().iosVersion;
      }
    }
    auto all = listDevices();
    std::vector<DeviceInfo> keep;
    for (auto& d : all) {
      // Drives already have a letter; only phones and cameras belong here.
      std::wstring l = lowerW(d.pnpId);
      if (l.find(L"usbstor") != std::wstring::npos || l.find(L"scsi") != std::wstring::npos) continue;
      if (d.name.size() == 3 && d.name[1] == ':') continue;
      keep.push_back(d);
    }
    onUi([keep, phones] {
      bool hadCurrent = false;
      for (auto& d : g_devices)
        if ("pnp:" + utf8(d.pnpId) == g_currentId) hadCurrent = true;
      for (auto& d : g_iphones)
        if ("ios:" + d.udid == g_currentId) hadCurrent = true;
      g_devices = keep;
      g_iphones = phones;
      rebuildSources();
      bool stillThere = false;
      for (auto& d : g_devices)
        if ("pnp:" + utf8(d.pnpId) == g_currentId) stillThere = true;
      for (auto& d : g_iphones)
        if ("ios:" + d.udid == g_currentId) stillThere = true;
      if (hadCurrent && !stillThere) {
        // The phone went away: keep what was cached on screen; reads will fail gracefully.
        toast("The phone was disconnected.");
      }
      // A phone just plugged in, and nothing else open (or it was last used): open it.
      for (auto& e : g_sources) {
        if (e.kind != SourceEntry::Iphone && (e.kind != SourceEntry::Device || !e.dev.apple)) continue;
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
  if (prev != index) usage::add(V.item->isVideo() ? usage::Tally::Videos : usage::Tally::Photos);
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
  telemetry::used(telemetry::Use::Viewer);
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
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Pictures, 0, nullptr, &p))) g_exportDest = std::wstring(p) + L"\\Heirloom";
    CoTaskMemFree(p);
  }
  g_dialog = DLG_EXPORT;
}
/** What is being exported and from where, in labels and ranges. */
static telemetry::Props exportProps() {
  int64_t bytes = 0, videos = 0;
  for (Item* i : g_exportItems) { bytes += i->f.size; videos += i->isVideo(); }
  telemetry::Props p;
  p.s("source", sourceLabel())
      .s("from", V.open ? "viewer" : usage::pageName(currentPage()))
      .s("filter", filterLabel(g_filter))
      .b("searched", !g_search.w.empty())
      .s("chosen", g_exportItems.size() == 1 ? "one" : g_exportItems.size() == g_view.size() ? "everything_shown" : "selection")
      .s("items", usage::countRange(static_cast<int64_t>(g_exportItems.size())))
      .s("videos", usage::countRange(videos))
      .s("size", usage::bytesRange(bytes));
  return p;
}
/** How an export ended. `closed`: Heirloom was closed while it ran. */
static void exportEnded(ExportState& e, bool closed) {  // e.mu held
  telemetry::Props p = g_exportWhat;
  const int there = e.copied + e.skipped;
  p.s("result", closed ? "closed" : e.cancel ? "cancelled" : !e.failed ? "done" : there ? "some_failed" : "failed")
      .s("copied", usage::countRange(e.copied))
      .s("already_there", usage::countRange(e.skipped))
      .s("failed", usage::countRange(e.failed))
      .n("minutes", static_cast<double>(static_cast<int64_t>((nowSec() - g_exportAt) / 6 + 0.5)) / 10);
  usage::add(usage::Tally::FilesExported, e.copied);
  usage::track("export_finished", {}, 15, p);
}
static void startExportNow() {
  telemetry::used(telemetry::Use::Export);
  static const char* layouts[] = {"one_folder", "by_year", "by_month"};
  g_exportAt = nowSec();
  g_exportWhat = exportProps();
  g_exportWhat.s("to", usage::drive(g_exportDest))
      .s("names", S.naming ? "date_first" : "original")
      .s("folders", layouts[std::clamp(S.layout, 0, 2)])
      .b("companions", S.companions);
  usage::add(usage::Tally::Exports);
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
  text(x + 8, y, F_H2, col(pal::ink), "Heirloom");
  {
    // About and updates; a dot when a newer version is waiting.
    update::Phase up = update::status().phase;
    bool waiting = up == update::Phase::Available || up == update::Phase::Failed;
    R ab{x + w - 30, y - 2, 30, 30};
    if (iconButton(ab, ic::info, waiting ? "A new version is available" : "About Heirloom and updates", false, 15)) {
      g_dialog = DLG_ABOUT;
      telemetry::used(telemetry::Use::About);
    }
    if (waiting) circle(ab.r() - 7, ab.y + 7, 4, col(pal::accent));
  }
  y += 40;

  sectionLabel(x + 8, y, "Sources");
  y += 24;
  for (auto& e : g_sources) {
    wchar_t g = e.kind == SourceEntry::Device || e.kind == SourceEntry::Iphone ? ic::phone : e.kind == SourceEntry::Mac ? ic::pc : ic::folder;
    bool sel = e.id == g_currentId;
    std::string right;
    if (sel && g_lib && g_lib->listing) right = "\xE2\x80\xA6";
    R r{x, y, w, 34};
    if (navRow(r, g, e.name, right, sel, !e.present, 1)) {
      if (e.kind == SourceEntry::Folder && !e.present) toast("That folder is not there any more.");
      else openSource(e);
    }
    if (rightClicked(r) && e.kind != SourceEntry::Device && e.kind != SourceEntry::Iphone && !e.demo) {
      g_menu = 3;
      g_menuAnchor = r;
      g_add.target = e.mac;
      g_add.message = e.id;  // which entry the menu is for
    }
    if (hover(r)) tooltip(e.sub);
    y += 36;
  }
  if (navRow({x, y, w, 34}, ic::add, "Add a Mac\xE2\x80\xA6", "", false, false, 2)) {
    telemetry::used(telemetry::Use::AddMac);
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
    const PhotosModel* pm = photosNow();
    auto filterRow = [&](int f) {
      if (f != FL_ALL && g_counts[f] == 0) return;
      bool sel = g_filter == f && g_browse == BR_NONE;
      if (navRow({x, y, w, 32}, kFilterIcon[f], kFilterName[f], thousands(g_counts[f]), sel, false, 10)) showFilter(f);
      y += 33;
    };
    auto section = [&](const char* name) {
      y += 14;
      sectionLabel(x + 8, y, name);
      y += 24;
    };
    sectionLabel(x + 8, y, "Library");
    y += 24;
    filterRow(FL_ALL);
    filterRow(FL_FAVS);
    if (!pm) filterRow(FL_PLACES);
    if (pm) {
      section("Collections");
      int nMem = static_cast<int>(pm->of(PhotoCollection::Memory).size()), nTrip = static_cast<int>(pm->of(PhotoCollection::Trip).size());
      int nPlace = static_cast<int>(pm->of(PhotoCollection::Place).size());
      struct B { int b; wchar_t g; int n; } rows[] = {{BR_MEMORIES, ic::slideshow, nMem}, {BR_TRIPS, ic::airplane, nTrip},
                                                      {BR_PEOPLE, ic::people, static_cast<int>(pm->people.size())}, {BR_PLACES, ic::pin, nPlace}};
      for (auto& r : rows) {
        if (!r.n) continue;
        bool sel = g_browse == r.b || g_browseBack == r.b;
        if (navRow({x, y, w, 32}, r.g, kBrowseName[r.b], thousands(r.n), sel, false, 40)) showBrowse(r.b);
        y += 33;
      }
    }
    section("Media types");
    for (int f = FL_PHOTOS; f <= FL_EDITED; f++) filterRow(f);
    if (pm) {
      auto albumRows = [&](PhotoCollection::Kind k, const char* title, wchar_t glyph) {
        auto list = pm->of(k);
        if (list.empty()) return;
        section(title);
        for (int c : list) {
          const PhotoCollection& col = pm->collections[c];
          bool sel = g_filter == FL_COLLECTION && g_coll == c && g_browse == BR_NONE;
          if (navRow({x, y, w, 32}, glyph, k == PhotoCollection::SharedAlbum ? col.title : pm->albumPath(c), thousands(col.assets.size()), sel, false,
                     50 + c)) {
            openCollection(c, false);
            g_browseBack = BR_NONE;
          }
          y += 33;
        }
      };
      albumRows(PhotoCollection::Album, "Albums", ic::album);
      albumRows(PhotoCollection::SharedAlbum, "Shared albums", ic::shared);
      if (g_counts[FL_DUPLICATES] || g_counts[FL_HIDDEN] || g_counts[FL_DELETED]) {
        section("Utilities");
        filterRow(FL_DUPLICATES);
        filterRow(FL_HIDDEN);
        filterRow(FL_DELETED);
      }
    } else {
      if (!g_albums.empty()) {
        section("Albums");
        for (auto& a : g_albums) {
          if (navRow({x, y, w, 32}, ic::album, a.first, thousands(a.second), g_filter == FL_ALBUM && g_filterArg == a.first, false, 20))
            showFilter(FL_ALBUM, a.first);
          y += 33;
        }
      }
      if (!g_people.empty()) {
        section("People");
        for (auto& p : g_people) {
          if (navRow({x, y, w, 32}, ic::person, p.first, thousands(p.second), g_filter == FL_PERSON && g_filterArg == p.first, false, 30))
            showFilter(FL_PERSON, p.first);
          y += 33;
        }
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
  if (!g_lib) title = g_opening ? g_openingName : "Heirloom";
  std::string sub;
  if (g_lib) {
    sub = plural(static_cast<int64_t>(g_view.size()), "item", "items") + "  \xC2\xB7  " + g_lib->source->name;
  }
  const PhotosModel* pm = photosNow();
  if (pm && g_filter == FL_COLLECTION && g_coll >= 0 && g_coll < static_cast<int>(pm->collections.size())) {
    const PhotoCollection& c = pm->collections[g_coll];
    title = c.kind == PhotoCollection::Album ? pm->albumPath(g_coll) : c.title;
    std::string when = dateRange(c.start, c.end);
    if (c.kind == PhotoCollection::Place && !c.sub.empty()) when = c.sub;
    else if (!c.sub.empty() && c.kind != PhotoCollection::Trip) when = c.sub;
    sub = (when.empty() ? "" : when + "  \xC2\xB7  ") + plural(static_cast<int64_t>(g_view.size()), "item", "items");
  }
  if (pm && g_filter == FL_PPERSON && g_coll >= 0 && g_coll < static_cast<int>(pm->people.size())) {
    const PhotoPerson& p = pm->people[g_coll];
    title = !p.name.empty() ? p.name : p.kind == 1 ? "Dog" : p.kind == 2 ? "Cat" : "Unnamed person";
    sub = plural(static_cast<int64_t>(g_view.size()), "item", "items");
  }
  bool browsing = g_lib && g_browse != BR_NONE;
  if (browsing) {
    title = kBrowseName[g_browse];
    sub = g_lib->source->name;
  }
  float titleX = x0 + 24;
  if (g_lib && !browsing && g_browseBack != BR_NONE) {
    if (iconButton({x0 + 14, 16, 34, 34}, ic::back, std::string("Back to ") + kBrowseName[g_browseBack] + " (Esc)", false, 14)) goBack();
    titleX = x0 + 56;
  }
  float right = hdr.r() - 16;
  // details toggle
  R det{right - 34, 15, 34, 34};
  if (iconButton(det, ic::details, S.details ? "Hide details (I)" : "Show details (I)", S.details, 15)) {
    S.details = !S.details;
    saveSettings();
  }
  right = det.x - 10;
  if (browsing) {
    R seg{right - 4 * 34, 17, 4 * 34, 30};
    int s2 = segmented(seg, {"S", "M", "L", "XL"}, S.size);
    if (s2 >= 0 && s2 != S.size) { S.size = s2; saveSettings(); viewChanged("size", kSizeLabel[S.size]); }
    right = seg.x - 10;
    float searchW = std::clamp(right - x0 - 260, 140.f, 300.f);
    R sr{right - searchW, 16, searchW, 32};
    textField(g_search, sr, "Search " + lower(kBrowseName[g_browse]), ic::search);
    if (g_search.focused && keyPressed(VK_ESCAPE)) { if (g_search.w.empty()) g_search.focused = false; g_search.set(""); }
    if (g_search.focused && keyPressed(VK_RETURN)) g_search.focused = false;
    float tw = sr.x - 16 - titleX;
    text(titleX, 10, F_TITLE, col(pal::ink), fit(F_TITLE, title, tw));
    text(titleX + 1, 41, F_SMALL, col(pal::ink3), fit(F_SMALL, sub, tw));
    return;
  }
  // sizes
  R seg{right - 4 * 34, 17, 4 * 34, 30};
  int s = segmented(seg, {"S", "M", "L", "XL"}, S.size);
  if (s >= 0 && s != S.size) { S.size = s; saveSettings(); viewChanged("size", kSizeLabel[S.size]); }
  if (hover(seg)) tooltip("Thumbnail size (Ctrl + wheel)");
  right = seg.x - 10;
  // group
  static const char* groups[] = {"Month", "Day", "Year", "Folder", "None", "Moment"};
  static const char* sorts[] = {"Newest first", "Oldest first", "Name", "Largest first"};
  std::string gl = std::string("Group: ") + groups[pm ? S.groupPhotos : S.group];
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
  if (textField(g_search, sr, "Search", ic::search)) {
    g_viewDirty = true;
    g_scrollTarget = 0;
    if (!g_search.w.empty()) telemetry::used(telemetry::Use::Search);  // that it is used, never what for
  }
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
  float tw = right - titleX;
  text(titleX, 10, F_TITLE, col(pal::ink), fit(F_TITLE, title, tw));
  if (!sub.empty()) text(titleX + 1, 41, F_SMALL, col(pal::ink3), fit(F_SMALL, sub, tw));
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

// ---- Photos library pages: memories, trips, people and pets, places --------------------------------------------

/** The square around a face, a little wider than the face, in 0..1 of the photo. */
static void faceSquare(const PhotoFace& f, const Meta& m, float& x, float& y, float& w, float& h) {
  float W = static_cast<float>(std::max(1, m.width)), H = static_cast<float>(std::max(1, m.height));
  float side = std::max(f.w * W, f.h * H) * (f.pet ? 1.25f : 1.9f);
  w = side / W;
  h = side / H;
  x = f.x + f.w / 2 - w / 2;
  y = f.y + f.h / 2 - h / 2;
  // Keep it inside the photo where possible.
  x = std::clamp(x, std::min(0.f, 1 - w), std::max(0.f, 1 - w));
  y = std::clamp(y, std::min(0.f, 1 - h), std::max(0.f, 1 - h));
}

/** A person's face in a circle (a sharp crop when it has arrived, the thumbnail meanwhile). */
static void drawFace(const PhotosModel& pm, int person, const R& r, float opacity = 1.f) {
  const PhotoPerson& p = pm.people[person];
  const PhotoFace* f = p.keyFace >= 0 ? &pm.faces[p.keyFace] : nullptr;
  Item* it = f ? itemOfAsset(f->asset) : nullptr;
  std::string key = "face:" + p.uuid + ":" + std::to_string(p.keyFace);
  auto c = g_crops.find(key);
  if (c != g_crops.end() && c->second) {
    imageCover(c->second.Get(), r, r.w / 2, opacity);
    return;
  }
  float x = 0, y = 0, w = 1, h = 1;
  if (f && it && it->meta) faceSquare(*f, *it->meta, x, y, w, h);
  ID2D1Bitmap* bmp = it ? thumbOf(it) : nullptr;
  if (bmp) imageRegion(bmp, x, y, w, h, r, r.w / 2, opacity);
  else {
    circle(r.cx(), r.cy(), r.w / 2, col(pal::surface3, opacity));
    icon(r.cx(), r.cy(), p.kind ? ic::heart : ic::person, r.w * 0.3f, col(pal::ink3, opacity));
  }
  if (it && f && !g_cropWanted.count(key)) {
    g_cropWanted.insert(key);
    g_lib->wantCrop(it, x, y, w, h, static_cast<int>(std::ceil(std::max(r.w, 160.f) * G.scale)), key);
  }
}

static void drawBrowser() {
  R g = g_gridR;
  const PhotosModel* pm = photosNow();
  if (!pm) {
    spinner(g.cx(), g.cy() - 30, 14, col(pal::accent));
    text(g.cx(), g.cy(), F_BODY, col(pal::ink2), "Reading the Photos library\xE2\x80\xA6", 1);
    return;
  }
  bool people = g_browse == BR_PEOPLE;
  struct Card { int idx; std::string title, sub; int key; int count; bool fav; };
  std::vector<Card> cards;
  std::vector<std::string> terms;
  for (auto& t : split(lower(trim(g_search.value())), ' '))
    if (!t.empty()) terms.push_back(t);
  auto add = [&](Card c) {
    std::string hay = lower(c.title + " " + c.sub);
    for (auto& t : terms)
      if (hay.find(t) == std::string::npos) return;
    cards.push_back(std::move(c));
  };
  if (people) {
    for (int i = 0; i < static_cast<int>(pm->people.size()); i++) {
      const PhotoPerson& p = pm->people[i];
      std::string name = !p.name.empty() ? p.name : p.kind == 1 ? "Dog" : p.kind == 2 ? "Cat" : "Unnamed";
      add({i, name, plural(static_cast<int64_t>(p.assets.size()), "item", "items"), -1, static_cast<int>(p.assets.size()), p.favorite});
    }
  } else {
    auto kind = g_browse == BR_MEMORIES ? PhotoCollection::Memory : g_browse == BR_TRIPS ? PhotoCollection::Trip : PhotoCollection::Place;
    for (int c : pm->of(kind)) {
      const PhotoCollection& col = pm->collections[c];
      std::string sub = kind == PhotoCollection::Place ? col.sub : !col.sub.empty() && kind == PhotoCollection::Memory ? col.sub : dateRange(col.start, col.end);
      add({c, col.title.empty() ? dateRange(col.start, col.end) : col.title, sub, col.key, static_cast<int>(col.assets.size()), col.favorite});
    }
  }

  static const float kCard[] = {170, 220, 290, 380}, kPerson[] = {104, 132, 168, 220};
  float target = (people ? kPerson : kCard)[S.size];
  float gap = people ? 22.f : 14.f;
  float avail = g.w - kPad * 2;
  int cols = std::max(1, static_cast<int>((avail + gap) / (target + gap)));
  float cw = (avail - (cols - 1) * gap) / cols;
  float imgH = people ? cw : cw * 0.72f;
  float cardH = imgH + (people ? 54.f : 0.f);
  int rows = (static_cast<int>(cards.size()) + cols - 1) / cols;
  float contentH = 18 + rows * (cardH + gap) + 30;
  bool over = hover(g);
  if (over && in.wheel != 0) {
    g_bScrollT -= in.wheel * std::max(120.f, cardH * 0.8f);
    in.wheel = 0;
  }
  float maxScroll = std::max(0.f, contentH - g.h);
  g_bScrollT = std::clamp(g_bScrollT, 0.f, maxScroll);
  g_bScroll = std::clamp(anim(hid("browse-scroll"), g_bScrollT, 16.f, 0.3f), 0.f, std::max(maxScroll, 0.f));

  pushClip(g);
  if (cards.empty()) {
    text(g.cx(), g.cy() - 10, F_BODY, col(pal::ink2), terms.empty() ? std::string("Nothing here yet.") : "No matches.", 1);
  }
  std::vector<std::pair<Item*, int>> want;
  int edge = std::min(420, static_cast<int>(std::ceil(cw * G.scale / 32.f) * 32));
  for (int i = 0; i < static_cast<int>(cards.size()); i++) {
    int row = i / cols, c = i % cols;
    float y = g.y + 18 + row * (cardH + gap) - g_bScroll;
    if (y > g.b() + cardH || y + cardH < g.y - cardH) continue;
    bool visible = y < g.b() && y + cardH > g.y;
    const Card& cd = cards[i];
    R img{g.x + kPad + c * (cw + gap), y, cw, imgH};
    R whole{img.x, img.y, img.w, cardH};
    bool hv = visible && hover(whole);
    float h = anim(hid("card", static_cast<uint64_t>(cd.idx) * 8 + g_browse), hv ? 1.f : 0.f, 18.f);
    if (people) {
      R circ = img.inset(4 * (1 - h));
      if (h > 0.01f) circle(circ.cx(), circ.cy(), circ.w / 2 + 3, col(pal::accent, 0.85f * h));
      drawFace(*pm, cd.idx, circ);
      const PhotoPerson& p = pm->people[cd.idx];
      const PhotoFace* f = p.keyFace >= 0 ? &pm->faces[p.keyFace] : nullptr;
      if (Item* it = f ? itemOfAsset(f->asset) : nullptr)
        if (visible && (!thumbOf(it) || it->thumbEdge < 200)) want.push_back({it, 420});
      float ty = img.b() + 10;
      text(img.cx(), ty, F_BOLD, col(pal::ink), fit(F_BOLD, cd.title, cw), 1);
      text(img.cx(), ty + 22, F_SMALL, col(pal::ink3), cd.sub, 1);
      if (cd.fav) icon(circ.r() - 12, circ.y + 12, ic::heartFill, 12, col(0xFFFFFF));
    } else {
      Item* it = itemOfAsset(cd.key);
      ID2D1Bitmap* bmp = it ? thumbOf(it) : nullptr;
      if (visible && h > 0.01f) shadow(img, 12, 14, 0.5f * h);
      rfill(img, 12, col(pal::surface2));
      if (bmp) {
        float a = std::clamp(static_cast<float>((now() - it->thumbAt) / 0.22), 0.f, 1.f);
        if (a < 1) keepAnimating();
        imageCover(bmp, img, 12, a);
      }
      if (it && visible && (!bmp || it->thumbEdge < edge * 0.8f)) want.push_back({it, edge});
      // Words over the photo, on a soft shade.
      R shade{img.x, img.y + img.h * 0.45f, img.w, img.h * 0.55f};
      pushClip(img);
      vgrad(shade, col(0x000000, 0), col(0x000000, 0.72f));
      popClip();
      if (h > 0.01f) rfill(img, 12, col(0xFFFFFF, 0.06f * h));
      float pad = 14;
      float lh = lineH(F_SMALL);
      text(img.x + pad, img.b() - pad - lh, F_SMALL, col(0xFFFFFF, 0.78f),
           fit(F_SMALL, cd.sub + (cd.sub.empty() ? "" : "  \xC2\xB7  ") + thousands(cd.count), img.w - pad * 2));
      int tf = cw >= 240 ? F_H2 : F_BOLD;
      text(img.x + pad, img.b() - pad - lh - lineH(tf) - 2, tf, col(0xFFFFFF), fit(tf, cd.title, img.w - pad * 2));
      if (cd.fav) icon(img.r() - 18, img.y + 18, ic::heartFill, 13, col(0xFFFFFF));
    }
    if (hv) cursor(IDC_HAND);
    if (visible && clicked(whole)) openCollection(cd.idx, people);
  }
  static std::vector<std::pair<Item*, int>> lastWant;
  if (want != lastWant) {
    g_lib->wantThumbs(want);
    lastWant = want;
  }
  popClip();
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
        telemetry::used(telemetry::Use::AddMac);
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
  if (g_browse != BR_NONE) {
    drawBrowser();
    return;
  }
  if (g_view.empty() && g_lib->listing) {
    // First listing of a big library: say what is happening.
    std::string st = g_lib->source->status();
    spinner(g.cx(), g.cy() - 40, 14, col(pal::accent));
    text(g.cx(), g.cy() - 6, F_H2, col(pal::ink), st.empty() ? std::string("Listingâ¦") : st, 1);
    if (g_lib->source->kind == Source::Kind::Device)
      text(g.cx(), g.cy() + 24, F_BODY, col(pal::ink2), "The first time takes a minute; after that it opens in seconds.", 1);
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
      if (ns != S.size) { S.size = ns; saveSettings(); viewChanged("size", kSizeLabel[S.size]); }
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

static void closeViewer();
/** A row that opens something (a person, a trip, an album) when clicked. */
static bool linkRow(float x, float& y, float w, wchar_t glyph, const std::string& main, const std::string& sub = {}) {
  float h = sub.empty() ? 28.f : 44.f;
  R r{x - 6, y - 4, w + 12, h};
  bool hv = hover(r);
  if (hv) { rfill(r, 6, col(0xFFFFFF, 0.05f)); cursor(IDC_HAND); }
  icon(x + 9, y + 10, glyph, 14, col(hv ? pal::accent : pal::ink3));
  text(x + 30, y, F_BODY, col(pal::ink), fit(F_BODY, main, w - 40));
  if (!sub.empty()) text(x + 30, y + 20, F_SMALL, col(pal::ink3), fit(F_SMALL, sub, w - 40));
  if (hv) icon(x + w - 6, y + 10, ic::chevronRight, 10, col(pal::ink3));
  y += h;
  return clicked(r);
}
/** What the Photos library says about the photo: people, place, moment, trip, memories, albums, labels. */
static void photosDetails(Item* it, float x, float& y, float w) {
  const PhotosModel* pm = photosNow();
  const PhotoAsset* a = assetOf(it);
  if (!pm || !a) return;
  int open = -1;
  bool openPerson = false;
  if (!a->people.empty()) {
    // Faces, as small circles with names.
    float fx = x;
    for (int p : a->people) {
      const PhotoPerson& pp = pm->people[p];
      std::string n = !pp.name.empty() ? pp.name : pp.kind == 1 ? "Dog" : pp.kind == 2 ? "Cat" : "Unnamed";
      float cw = std::max(56.f, std::min(90.f, textW(F_SMALL, n) + 8));
      if (fx + cw > x + w) { fx = x; y += 78; }
      R c{fx + cw / 2 - 22, y, 44, 44};
      R hit{fx, y, cw, 70};
      bool hv = hover(hit);
      if (hv) { ring(c.cx(), c.cy(), 24, col(pal::accent), 2); cursor(IDC_HAND); }
      drawFace(*pm, p, c);
      text(fx + cw / 2, y + 50, F_SMALL, col(hv ? pal::ink : pal::ink2), fit(F_SMALL, n, cw), 1);
      if (clicked(hit)) { open = p; openPerson = true; }
      fx += cw + 4;
    }
    y += 80;
  }
  if (a->moment >= 0) {
    const PhotoCollection& m = pm->collections[a->moment];
    if (linkRow(x, y, w, ic::calendar, m.title.empty() ? dateRange(m.start, m.end) : m.title,
                (m.title.empty() ? "" : dateRange(m.start, m.end) + "  \xC2\xB7  ") + plural(static_cast<int64_t>(m.assets.size()), "item", "items")))
      open = a->moment;
  }
  if (a->trip >= 0) {
    const PhotoCollection& t = pm->collections[a->trip];
    if (linkRow(x, y, w, ic::airplane, t.title, "Trip  \xC2\xB7  " + dateRange(t.start, t.end))) open = a->trip;
  }
  for (int c : a->in) {
    const PhotoCollection& m = pm->collections[c];
    wchar_t g = m.kind == PhotoCollection::Memory ? ic::slideshow : m.kind == PhotoCollection::SharedAlbum ? ic::shared : ic::album;
    const char* what = m.kind == PhotoCollection::Memory ? "Memory" : m.kind == PhotoCollection::SharedAlbum ? "Shared album" : "Album";
    std::string title = m.kind == PhotoCollection::Album ? pm->albumPath(c) : m.title;
    if (linkRow(x, y, w, g, title, std::string(what) + "  \xC2\xB7  " + plural(static_cast<int64_t>(m.assets.size()), "item", "items"))) open = c;
  }
  const Meta* m = it->meta.get();
  if (m && !m->labels.empty()) {
    icon(x + 9, y + 10, ic::eye, 14, col(pal::ink3));
    y += para({x + 30, y, w - 30, 200}, F_BODY, col(pal::ink), m->labels) + 8;
  }
  if (m && !m->importedBy.empty() && lower(m->importedBy) != "camera") kvRow(x, y, w, ic::app, "Saved from " + m->importedBy);
  if (open >= 0) {
    if (V.open) closeViewer();
    g_browse = BR_NONE;
    openCollection(open, openPerson);
    g_browseBack = BR_NONE;
  }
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
  if (m && !m->place.empty()) {
    icon(x + 9, y + 10, ic::pin, 14, col(pal::ink3));
    y += para({x + 30, y, w - 30, 120}, F_BODY, col(pal::ink), m->place) + 6;
  }
  float cx = x;
  for (auto& t : it->tagWords()) {
    if (cx + textW(F_SMALL, t) + 24 > x + w) { cx = x; y += 28; }
    chip(cx, y, t, t == "Live" || t == "Edited" ? col(pal::accent) : col(pal::signal));
  }
  y += 36;
  photosDetails(it, x, y, w);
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
    if (clicked(link)) {
      telemetry::used(telemetry::Use::ShowOnMap);
      request(RQ_SHELL_OPEN, wide(mapUrl(*m)));
    }
    y += 30;
  }
  bool fromPhotos = assetOf(it) != nullptr;
  if (m && !m->people.empty() && !fromPhotos) {
    std::string p;
    for (auto& s : m->people) p += (p.empty() ? "" : ", ") + s;
    kvRow(x, y, w, ic::people, p);
  }
  if (m && !m->albums.empty() && !fromPhotos) {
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
    std::string st = g_lib->listing ? g_lib->source->status() : std::string();
    if (!st.empty()) {
      msg = st;
      frac = -1;
    } else if (g_lib->listing) {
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
      if (button(sa, "Select all", B_GHOST)) {
        for (Item* i : g_view) i->selected = true;
        telemetry::used(telemetry::Use::SelectAll);
      }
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
  if (V.player.isOpen() && !V.player.paused()) {
    keepAnimating();
    telemetry::used(telemetry::Use::Playback);
  }
  if (V.info) telemetry::used(telemetry::Use::Metadata);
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
  if (V.zoomTarget > 1.01f) telemetry::used(telemetry::Use::Zoom);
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
      telemetry::used(telemetry::Use::OpenElsewhere);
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
      telemetry::used(telemetry::Use::LivePhoto);
      if (!V.localFailed.count(lv)) usage::add(usage::Tally::LivePhotos);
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
  if (button(cancel, "Cancel", B_GHOST) || keyPressed(VK_ESCAPE)) {
    g_dialog = DLG_NONE;
    usage::track("export_not_started", {}, 5, exportProps());
  }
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
      static const char* results[] = {"connected", "needs_password", "no_disk_access", "no_library", "unreachable", "no_ssh_client", "failed"};
      usage::track("mac_connect", {}, 10,
                   telemetry::Props()
                       .s("result", results[static_cast<int>(c)])
                       .s("reason", c == MacCheck::Ok || c == MacCheck::NeedsKey ? "none" : usage::failure(detail))
                       .s("model", h.model.empty() ? "unknown" : usage::model(h.model))
                       .s("macs_found", usage::countRange(static_cast<int64_t>(g_add.found.size()))));
      if (g_dialog != DLG_ADD_MAC || gen != g_add.gen) return;
      if (c == MacCheck::Ok) {
        MacHost keep = h;
        auto it = std::find_if(S.macs.begin(), S.macs.end(), [&](const MacHost& m) { return m.id() == keep.id(); });
        if (it == S.macs.end()) S.macs.push_back(keep); else *it = keep;
        telemetry::used(telemetry::Use::MacAdded);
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

// ---- updates ---------------------------------------------------------------------------------
// A newer version is offered in a bar along the bottom; the About dialog has the switch for the
// daily check. The work is in update.cpp, the same updater as Farsight's.
static std::atomic<bool> g_restartDue{false};  // the updater is done; the render thread asks for the restart when no export is running
static bool g_restart = false;          // window thread: a new version is in place; start it once settings are saved
static std::string g_updatedFrom;       // --updated=: this run replaced that version (a note until it is dismissed)
static int64_t g_updateHiddenAt = -1;   // "Not now": the bar stays away until a later check finds the version again
constexpr float kUpdateBarH = 64;

static void openUrl(const std::wstring& url) {
  // Web pages only: a link that came in GitHub's answer must not be able to start anything else.
  if (!_wcsnicmp(url.c_str(), L"https://", 8)) request(RQ_SHELL_OPEN, url);
}

// "today at 14:05", "yesterday at 09:12", "on 3 Dec at 14:05", as this PC writes times.
static std::string whenText(int64_t unixSec) {
  const uint64_t t = (static_cast<uint64_t>(unixSec) + 11644473600ull) * 10000000ull;
  const FILETIME ft{static_cast<DWORD>(t), static_cast<DWORD>(t >> 32)};
  SYSTEMTIME utc{}, st{}, now{};
  FileTimeToSystemTime(&ft, &utc);
  if (!SystemTimeToTzSpecificLocalTime(nullptr, &utc, &st)) st = utc;
  GetLocalTime(&now);
  auto day = [](const SYSTEMTIME& x) {
    FILETIME f{};
    SystemTimeToFileTime(&x, &f);
    return static_cast<int64_t>(((static_cast<uint64_t>(f.dwHighDateTime) << 32) | f.dwLowDateTime) / 864000000000ull);
  };
  wchar_t clock[32] = L"", date[32] = L"";
  GetTimeFormatEx(LOCALE_NAME_USER_DEFAULT, TIME_NOSECONDS, &st, nullptr, clock, 32);
  const int64_t ago = day(now) - day(st);
  if (ago == 0) return "today at " + utf8(clock);
  if (ago == 1) return "yesterday at " + utf8(clock);
  GetDateFormatEx(LOCALE_NAME_USER_DEFAULT, 0, &st, L"d MMM", date, 32, nullptr);
  return "on " + utf8(date) + " at " + utf8(clock);
}

// A note from the updater as a sentence of its own.
static std::string sentence(std::string s) {
  if (s.empty()) return s;
  s[0] = static_cast<char>(toupper(static_cast<unsigned char>(s[0])));
  if (s.back() != '.') s += '.';
  return s;
}

// Where updating stands, in a line.
static std::string updateLine(const update::Status& u) {
  using update::Phase;
  std::string cur = utf8(u.current), latest = utf8(u.latest);
  switch (u.phase) {
    case Phase::Off: return utf8(u.note);
    case Phase::Idle: return u.checkedAt ? "Last checked " + whenText(u.checkedAt) + "." : "Not checked yet.";
    case Phase::Checking: return "Asking GitHub for the latest release\xE2\x80\xA6";
    case Phase::Latest: return "Heirloom " + cur + " is the latest version. Checked " + whenText(u.checkedAt) + ".";
    case Phase::CheckFailed: return "Could not check for updates: " + utf8(u.note) + ".";
    case Phase::Available:
      return "Heirloom " + latest + " is available" + (u.published.empty() ? std::string() : ", released " + utf8(u.published)) +
             ". You have " + cur + ".";
    case Phase::Downloading: return fmt("Downloading Heirloom %s\xE2\x80\xA6 %d%%", latest.c_str(), static_cast<int>(u.progress * 100 + 0.5));
    case Phase::Installing: return "Checking the download and putting Heirloom " + latest + " in place\xE2\x80\xA6";
    case Phase::Restarting: return "Restarting with Heirloom " + latest + "\xE2\x80\xA6";
    case Phase::Failed: return "Heirloom " + latest + " could not be installed: " + utf8(u.note) + ". This copy is unchanged.";
  }
  return {};
}

static bool updateBarShown(const update::Status& u) {
  using update::Phase;
  switch (u.phase) {
    case Phase::Available:
    case Phase::Failed: return u.checkedAt != g_updateHiddenAt;
    case Phase::Downloading:
    case Phase::Installing:
    case Phase::Restarting: return true;
    default: return !g_updatedFrom.empty();
  }
}

// The bar along the bottom: a newer version, its download, or (on the first run after an update)
// a note that it happened.
static void updateBar(const R& bar, const update::Status& u) {
  using update::Phase;
  shadow(bar, 12, 16, 0.6f);
  rfill(bar, 12, col(0x1A1E29));
  rstroke(bar, 12, col(pal::accent, 0.45f));
  float right = bar.r() - 12;
  auto btn = [&](const std::string& label, int style = B_PLAIN) {  // laid out from the right-hand end leftwards
    float bw = std::max(96.f, textW(F_BOLD, label) + 32);
    R r{right - bw, bar.cy() - 16, bw, 32};
    right = r.x - 8;
    return button(r, label, style);
  };
  std::string title, sub;
  Color subColor = col(pal::ink2);
  std::string latest = utf8(u.latest), cur = utf8(u.current);
  switch (u.phase) {
    case Phase::Available:
    case Phase::Failed: {
      bool failed = u.phase == Phase::Failed;
      title = failed ? "Heirloom " + latest + " could not be installed. This copy is unchanged." : "Heirloom " + latest + " is available. You have " + cur + ".";
      if (failed) {
        sub = sentence(utf8(u.note));
        subColor = col(pal::bad);
      } else if (!u.canInstall) {
        sub = utf8(u.note);
        subColor = col(pal::warn);
      } else {
        sub = "Installing restarts Heirloom. Your sources and settings carry over.";
      }
      if (btn("Not now", B_GHOST)) g_updateHiddenAt = u.checkedAt;
      if (!u.canInstall) {
        if (btn("Download page", B_PRIMARY)) openUrl(u.notesUrl);
      } else {
        if (btn(failed ? "Release page" : "What's new")) openUrl(u.notesUrl);
        if (btn(failed ? "Try again" : "Install update", B_PRIMARY)) update::install();
      }
      break;
    }
    case Phase::Downloading:
    case Phase::Installing:
    case Phase::Restarting: {
      title = updateLine(u);
      sub = g_export && !g_export->finished ? "Heirloom restarts by itself once the export has finished."
                                            : "Heirloom restarts by itself when the new version is in place.";
      float part = u.phase == Phase::Downloading ? static_cast<float>(u.progress) : 1.f;
      progressBar({bar.x + 16, bar.b() - 9, bar.w - 32, 3}, part, col(pal::accent));
      keepAnimating();
      break;
    }
    default: {  // the first run after an update
      title = "Heirloom is now " + cur + ".";
      sub = "Updated from " + g_updatedFrom + ". Your sources and settings carried over.";
      if (btn("OK", B_PRIMARY)) g_updatedFrom.clear();
      if (btn("What's new")) openUrl(update::notesUrl(u.current));
      break;
    }
  }
  float tw = right - 8 - (bar.x + 18);
  text(bar.x + 18, bar.y + 12, F_BOLD, col(pal::ink), fit(F_BOLD, title, tw));
  text(bar.x + 18, bar.y + 34, F_SMALL, subColor, fit(F_SMALL, sub, tw));
}

// About Heirloom: the version, where it lives, and updates.
static void drawAboutDialog() {
  using update::Phase;
  const update::Status u = update::status();
  const bool on = u.phase != Phase::Off;
  const bool busy = u.phase == Phase::Checking || u.phase == Phase::Downloading || u.phase == Phase::Installing ||
                    u.phase == Phase::Restarting;
  if (busy) keepAnimating();
  float a;
  R c = dialogCard(600, on ? 560.f : 390.f, a);
  pushOpacity(a);
  float x = c.x + 28, y = c.y + 24, w = c.w - 56;
  text(x, y, F_TITLE, col(pal::ink), "Heirloom");
  text(x + textW(F_TITLE, "Heirloom") + 12, y + 9, F_BODY, col(pal::ink3), std::string("version ") + kVersion);
  y += 40;
  y += para({x, y, w, 100}, F_BODY, col(pal::ink2),
            "Your iPhone and Mac photo libraries, on Windows. Free and open source under the MIT licence, from FutureConfig.");
  y += 22;
  sectionLabel(x, y, "Updates");
  y += 26;
  if (!on) {
    y += para({x, y, w, 60}, F_BODY, col(pal::ink2), utf8(u.note));
  } else {
    y += para({x, y, w, 80}, F_SMALL, col(pal::ink2),
              "When Heirloom starts, and once a day while it runs, it asks GitHub whether there is a newer release. A new "
              "version is only offered: nothing is downloaded until you choose to install it.");
    y += 14;
    text(x, y + 6, F_BOLD, col(pal::ink), "Check for updates");
    if (int v = segmented({x + w - 120, y, 120, 30}, {"Off", "On"}, update::automatic() ? 1 : 0); v >= 0) update::setAutomatic(v == 1);
    y += 46;
    y += para({x, y, w, 80}, F_SMALL, col(pal::ink2),
              "Installing downloads heirloom.exe from the release, checks it against the SHA-256 checksum published with it, "
              "puts it in place of this copy and restarts Heirloom. Sources, settings and caches carry over.");
    y += 14;
    Color lc = u.phase == Phase::Latest ? col(pal::good)
               : u.phase == Phase::CheckFailed || u.phase == Phase::Failed ? col(pal::bad)
                                                                         : col(pal::ink);
    y += para({x, y, w, 60}, F_BODY, lc, updateLine(u));
    if (u.phase == Phase::Available && !u.canInstall) y += para({x, y + 4, w, 60}, F_SMALL, col(pal::warn), utf8(u.note));
  }
  R done{c.r() - 28 - 100, c.b() - 24 - 36, 100, 36};
  float bx = x;
  {
    float uy = done.y - 80;
    sectionLabel(x, uy, "Usage statistics");
    text(x, uy + 26, F_BODY, col(pal::ink2),
         !telemetry::available()  ? "This build has none: nothing is sent."
         : telemetry::detailed() ? "Sharing anonymous detailed usage."
         : telemetry::basic()    ? "Counting this install, anonymously."
                                 : "Switched off: nothing is sent.");
    if (button({c.r() - 28 - 100, uy + 18, 100, 32}, "Details\xE2\x80\xA6")) {
      g_dialog = DLG_USAGE;
      popOpacity();
      return;
    }
  }
  if (on) {
    if (button({bx, done.y, 130, 36}, "Check now", B_PLAIN, ic::refresh, !busy)) update::check();
    bx += 140;
  }
  std::wstring all = update::releasesUrl();
  if (!all.empty() && button({bx, done.y, 130, 36}, "All releases", B_GHOST)) openUrl(all);
  bool offer = (u.phase == Phase::Available || u.phase == Phase::Failed) && u.canInstall;
  if (offer && button({done.x - 10 - 150, done.y, 150, 36}, u.phase == Phase::Failed ? "Try again" : "Install update", B_PRIMARY,
                      ic::download)) {
    update::install();
    g_updateHiddenAt = -1;  // the bar along the bottom shows how it goes, even after "Not now"
    g_dialog = DLG_NONE;
  }
  if (button(done, "Done", offer ? B_PLAIN : B_PRIMARY) || keyPressed(VK_ESCAPE) || keyPressed(VK_RETURN)) g_dialog = DLG_NONE;
  popOpacity();
}

// ---- usage statistics ------------------------------------------------------------------------
/** What a detailed start-up event says about how Heirloom is set up: counts and choices only. */
static telemetry::Props usageExtras() {
  static const char* layouts[] = {"one_folder", "by_year", "by_month"};
  telemetry::Props p;
  p.b("demo", g_demo)
      .n("macs", static_cast<double>(S.macs.size()))
      .n("folders", static_cast<double>(S.recent.size()))
      .s("thumbnail_size", kSizeLabel[S.size])
      .s("sort", kSortLabel[S.sort])
      .s("grouping", kGroupLabel[S.groupPhotos])
      .s("folder_grouping", kGroupLabel[S.group])
      .s("export_names", S.naming ? "date_first" : "original")
      .s("export_folders", layouts[std::clamp(S.layout, 0, 2)])
      .b("export_companions", S.companions)
      .b("maximised", IsZoomed(g_hwnd) != 0)
      .b("remote_desktop", GetSystemMetrics(SM_REMOTESESSION) != 0)
      .b("details_pane", S.details)
      .b("update_check", update::automatic());
  return p;
}
/** How an opening turned out: the library, roughly, or why it could not be shown. */
static void watchLibrary() {
  static int seq = 0, outcome = 0;  // 0 not known yet, 1 shown, 2 failed
  static double listedAt = 0;
  if (seq != g_openSeq) { seq = g_openSeq; outcome = 0; listedAt = 0; }
  if (g_opening || !seq) return;
  const bool reading = g_lib && (g_lib->listing || !g_lib->listedOnce);
  const double t = nowSec();
  if (reading) {
    if (listedAt && outcome) g_openedAt = t;  // read again: time this attempt, not the first
    listedAt = 0;
    return;
  }
  if (!listedAt) listedAt = t;
  if (t - listedAt < 1 || !telemetry::detailed()) return;  // a moment for the files to be arranged
  telemetry::Props p;
  p.s("source", sourceLabel());
  for (auto& d : g_iphones)
    if ("ios:" + d.udid == g_currentId) p.s("phone", usage::model(d.productType)).n("ios", usage::majorVersion(d.iosVersion));
  const std::string& err = g_lib ? g_lib->error : g_openError;
  const double took = static_cast<double>(static_cast<int64_t>(listedAt - g_openedAt + 0.5));
  if (!err.empty()) {
    if (outcome == 2) return;
    outcome = 2;
    usage::add(usage::Tally::Failures);
    usage::track("library_failed", {}, 10, p.s("reason", usage::failure(err)).n("seconds", took));
  } else if (g_lib && outcome != 1) {
    p.b("after_failure", outcome == 2);
    outcome = 1;
    int64_t videos = 0;
    for (Item* i : g_lib->shown) videos += i->isVideo();
    p.s("items", usage::countRange(static_cast<int64_t>(g_lib->shown.size()))).s("videos", usage::countRange(videos)).n("seconds", took);
    p.b("photos_library", g_lib->photos != nullptr);
    if (auto& m = g_lib->photos) {
      auto n = [&](PhotoCollection::Kind k) { return usage::countRange(static_cast<int64_t>(m->of(k).size())); };
      p.s("albums", n(PhotoCollection::Album))
          .s("shared_albums", n(PhotoCollection::SharedAlbum))
          .s("memories", n(PhotoCollection::Memory))
          .s("trips", n(PhotoCollection::Trip))
          .s("people", usage::countRange(static_cast<int64_t>(m->people.size())));
    }
    usage::add(usage::Tally::Libraries);
    usage::track("library_opened", {}, 15, p);
  }
}
/** A search counts once typing has stopped for a moment: how many words and roughly how many hits, never what for. */
static void watchSearch(double t) {
  static std::wstring last;
  static double changedAt = 0;
  static bool told = true;
  if (g_search.w != last) { last = g_search.w; changedAt = t; told = last.empty(); }
  if (told || t - changedAt < 2.5) return;
  told = true;
  int words = 0;
  for (auto& w : split(trim(g_search.value()), ' ')) words += !w.empty();
  if (!words) return;
  telemetry::Props p;
  p.s("where", usage::pageName(currentPage())).s("source", sourceLabel()).n("words", std::min(words, 6));
  if (g_browse == BR_NONE) {
    p.s("results", usage::countRange(static_cast<int64_t>(g_view.size())));
    if (g_view.empty()) usage::add(usage::Tally::EmptySearches);
  }
  usage::add(usage::Tally::Searches);
  usage::track("searched", {}, 15, p);
}
/** Time spent on each page, while Heirloom is in front and someone is there (or a video plays). */
static void watchTime(double t) {
  static double last = 0;
  const double dt = std::min(t - last, 0.5);
  last = t;
  if (GetForegroundWindow() != g_hwnd) return;
  LASTINPUTINFO li{sizeof li};
  const bool there = GetLastInputInfo(&li) && GetTickCount() - li.dwTime < 60'000;
  if (!there && !(V.open && V.player.isOpen() && !V.player.paused())) return;
  using P = usage::Page;
  usage::spent(g_dialog == DLG_EXPORT    ? P::Export
               : g_dialog == DLG_ADD_MAC ? P::AddMac
               : g_dialog || !g_lib      ? P::Other
               : V.open                  ? P::Viewer
                                         : currentPage(),
               dt);
}
static void watchUse(double t) {
  watchLibrary();
  watchSearch(t);
  watchTime(t);
  if (V.open && V.playerFor && V.player.failed())
    usage::track("item_failed", std::string("play") + usage::format(V.playerFor->ext), 1,
                 telemetry::Props().s("what", "play").s("format", usage::format(V.playerFor->ext)).s("source", sourceLabel()));
}
/** The switch for detailed usage: totals start from the moment it is agreed to. */
static void shareUsage(bool on, const char* where) {
  if (on != telemetry::detailed()) usage::reset();
  telemetry::setDetailed(on, where, on ? usageExtras() : telemetry::Props{});
}
/** The start-up event, then a check every minute for the daily ping and summary; also while minimised. */
static void usageTick() {
  static const double start = nowSec();
  static double next = 0;
  static bool launched = false;
  if (!telemetry::available()) return;
  double t = nowSec();
  if (!launched) {
    if (t - start < 2) return;
    launched = true;
    next = t + 60;
    telemetry::launched(g_demo ? "demo" : "normal", usageExtras());
    return;
  }
  watchUse(t);
  if (t < next) return;
  next = t + 60;
  telemetry::tick(telemetry::Props()
                      .b("demo", g_demo)
                      .n("macs", static_cast<double>(S.macs.size()))
                      .s("source", g_lib ? sourceLabel() : "none")
                      .s("library_size", usage::countRange(g_lib ? static_cast<int64_t>(g_lib->shown.size()) : 0)));
}

/** Asked once, along the bottom of the window. */
static void usageBar(const R& bar) {
  shadow(bar, 12, 16, 0.6f);
  rfill(bar, 12, col(0x1A1E29));
  rstroke(bar, 12, col(pal::signal, 0.4f));
  float right = bar.r() - 12;
  auto btn = [&](const std::string& label, int style = B_PLAIN) {
    float bw = std::max(90.f, textW(F_BOLD, label) + 28);
    R r{right - bw, bar.cy() - 16, bw, 32};
    right = r.x - 8;
    return button(r, label, style);
  };
  if (btn("What's collected", B_GHOST)) g_dialog = DLG_USAGE;
  if (btn("No thanks")) shareUsage(false, "banner");
  if (btn("Share usage", B_PRIMARY)) shareUsage(true, "banner");
  float tw = right - 8 - (bar.x + 18);
  text(bar.x + 18, bar.y + 12, F_BOLD, col(pal::ink), fit(F_BOLD, "Share detailed usage to help improve Heirloom?", tw));
  text(bar.x + 18, bar.y + 34, F_SMALL, col(pal::ink2), fit(F_SMALL, "Installs are already counted. This adds what you do, never your photos.", tw));
}

/** What Heirloom reports about its own use, and the switches for it. */
static void drawUsageDialog() {
  const bool can = telemetry::available();
  float a;
  R c = dialogCard(600, can ? 510.f : 200.f, a);
  pushOpacity(a);
  float x = c.x + 28, y = c.y + 24, w = c.w - 56;
  text(x, y, F_TITLE, col(pal::ink), "Usage statistics");
  y += 44;
  auto note = [&](const char* t, uint32_t color) { y += para({x, y, w, 100}, F_SMALL, col(color), t); };
  auto toggle = [&](const char* label, bool on) {
    text(x, y + 6, F_BOLD, col(pal::ink), label);
    int v = segmented({x + w - 120, y, 120, 30}, {"Off", "On"}, on ? 1 : 0);
    y += 38;
    return v;
  };
  if (!can) {
    note("This build has no usage statistics: nothing is collected and nothing is sent.", pal::ink2);
  } else {
    note("Heirloom can tell its author how many people use it and what they use it for. Both kinds below are anonymous and go to "
         "Aptabase, an analytics service that records the country and region a report came from but does not store your IP address.",
         pal::ink2);
    y += 18;
    if (int v = toggle("Count this install", telemetry::basic()); v >= 0) telemetry::setBasic(v == 1);
    note("On unless you turn it off. Sent when Heirloom starts and once a day while it runs: Heirloom's version, the Windows version, "
         "your language setting and a random id made on this PC.",
         pal::ink2);
    y += 18;
    if (int v = toggle("Share detailed usage", telemetry::detailed()); v >= 0) shareUsage(v == 1, "settings");
    note("Off unless you turn it on. Adds what you do and how it turns out: features and time on each page, the kind and rough size of "
         "the libraries you open, exports, how many words you search for, what goes wrong, your phone or Mac's model, your settings, "
         "and this PC's processor count, memory and screen size.",
         pal::ink2);
    y += 18;
    note("Never sent: your photos or anything in them, file or album names, people, places, dates, what you search for, or the names of your "
         "phone, Mac or PC.",
         pal::ink);
  }
  R done{c.r() - 28 - 100, c.b() - 24 - 36, 100, 36};
  if (can) {
    if (button({x, done.y, 190, 36}, "See what has been sent")) request(RQ_USAGE_LOG);
    std::wstring url = telemetry::privacyUrl();
    if (!url.empty() && button({x + 200, done.y, 130, 36}, "Privacy details", B_GHOST)) openUrl(url);
  }
  if (button(done, "Done", B_PRIMARY) || keyPressed(VK_ESCAPE) || keyPressed(VK_RETURN)) g_dialog = DLG_NONE;
  popOpacity();
}

static void drawAddMacDialog() {
  float a;
  R c = dialogCard(600, 540, a);
  pushOpacity(a);
  float x = c.x + 28, y = c.y + 24, w = c.w - 56;
  text(x, y, F_TITLE, col(pal::ink), "Add a Mac");
  y += 40;
  y += para({x, y, w, 100}, F_BODY, col(pal::ink2),
            "Heirloom reads the Mac's Photos library over the network with Remote Login (SSH). Nothing is installed on the Mac.");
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
                  " once. Heirloom uses it only to add this PC's key to the Mac, and never stores it.");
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
          usage::track("mac_sign_in", {}, 5, telemetry::Props().s("result", ok ? "ok" : usage::failure(err)));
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
    g_crops.clear();
    g_cropWanted.clear();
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
    if (f.failed || f.px.empty()) {
      V.fullFailed.insert(f.item);
      usage::track("item_failed", std::string("show") + usage::format(f.item->ext), 1,
                   telemetry::Props().s("what", "show").s("format", usage::format(f.item->ext)).s("source", sourceLabel()));
      continue;
    }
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
    if (l.failed) {
      V.localFailed.insert(l.item);
      usage::track("item_failed", std::string("copy") + usage::format(l.item->ext), 1,
                   telemetry::Props().s("what", "copy").s("format", usage::format(l.item->ext)).s("source", sourceLabel()));
      continue;
    }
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
  for (auto& c : ev.crops) {
    if (c.px.empty()) continue;
    g_crops[c.key] = upload(c.px);
  }
  if (ev.changed) {
    g_viewDirty = true;
  }
}

static void gridKeys() {
  if (g_browse != BR_NONE || g_view.empty() || g_search.focused) return;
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
  if (keyPressed(VK_ESCAPE)) {
    if (selectedCount() == 0 && g_browseBack != BR_NONE) goBack();
    else clearSelection();
  }
  if (keyPressed(VK_BACK) && g_browseBack != BR_NONE) goBack();
}

static void globalKeys() {
  for (wchar_t ch : in.chars) {
    if (ch == 1 && !g_search.focused && g_lib) { for (Item* i : g_view) i->selected = true; telemetry::used(telemetry::Use::SelectAll); }       // Ctrl+A
    if (ch == 6) { g_search.focused = true; g_search.all = true; }                                      // Ctrl+F
    if (ch == 5 && g_lib && !g_view.empty()) { int n = selectedCount(); openExport(n ? selectedItems() : g_view); }  // Ctrl+E
    if (ch == 15) request(RQ_PICK_FOLDER);                                                              // Ctrl+O
  }
  if (!g_search.focused) {
    in.chars.erase(std::remove_if(in.chars.begin(), in.chars.end(), [](wchar_t c) { return c < 32; }), in.chars.end());
  }
  if (keyPressed(VK_F5) && g_lib && !g_lib->listing) g_lib->refresh();
  if (!g_search.focused && in.ctrl) {
    if (keyPressed(VK_OEM_PLUS) || keyPressed(VK_ADD)) { S.size = std::min(3, S.size + 1); saveSettings(); viewChanged("size", kSizeLabel[S.size]); }
    if (keyPressed(VK_OEM_MINUS) || keyPressed(VK_SUBTRACT)) { S.size = std::max(0, S.size - 1); saveSettings(); viewChanged("size", kSizeLabel[S.size]); }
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

// --demo --shot <file.bmp> --view <page> [--size WxH]: opens a page of the demo library, lets the
// thumbnails arrive, saves one frame and quits. For README and website screenshots.
static struct {
  std::wstring path;
  std::string view = "library";
  int w = 1480, h = 920;
  int stage = 0;
  double t = 0;
  std::atomic<bool> done{false};
} g_shot;

static void shotStep() {
  if (g_shot.path.empty()) return;
  const PhotosModel* pm = photosNow();
  double now = nowSec();
  const std::string& v = g_shot.view;
  if (g_shot.stage == 0) {
    if (!g_lib || g_opening || g_lib->listing || !pm) return;
    S.details = v == "library" || v == "viewer";
    if (v == "trips") showBrowse(BR_TRIPS);
    else if (v == "people") showBrowse(BR_PEOPLE);
    else if (v == "memories") showBrowse(BR_MEMORIES);
    else if (v == "places") showBrowse(BR_PLACES);
    else if (v == "trip" || v == "memory") {
      auto kind = v == "trip" ? PhotoCollection::Trip : PhotoCollection::Memory;
      auto list = pm->of(kind);
      int pick = list.empty() ? -1 : list.back();
      for (int c : list)
        if (pm->collections[c].title == "Lisbon & Sintra" || pm->collections[c].title == "Summer in Lisbon") pick = c;
      if (pick >= 0) openCollection(pick, false);
    } else if (v == "person" && !pm->people.empty()) {
      openCollection(0, true);
    } else if (v == "about" || v == "usage") {
      g_dialog = v == "about" ? DLG_ABOUT : DLG_USAGE;
    }
    g_shot.stage = 1;
    g_shot.t = now;
  } else if (g_shot.stage == 1 && now - g_shot.t > 1.5) {
    if (v == "library" || v == "viewer") {
      // A photo with people in it, near the top.
      int pick = -1;
      for (int i = 0; i < std::min<int>(static_cast<int>(g_view.size()), 40) && pick < 0; i++) {
        const PhotoAsset* a = assetOf(g_view[i]);
        if (a && a->people.size() >= 2 && a->meta && a->meta->width > a->meta->height) pick = i;
      }
      if (pick < 0 && !g_view.empty()) pick = 0;
      if (pick >= 0) {
        g_focus = g_anchor = pick;
        if (v == "viewer") openViewer(pick);
      }
    }
    g_shot.stage = 2;
    g_shot.t = now;
  } else if (g_shot.stage == 2 && now - g_shot.t > 8 && (g_lib->indexDone >= g_lib->indexTotal || now - g_shot.t > 240)) {
    captureNextFrame(g_shot.path, &g_shot.done);
    g_shot.stage = 3;
  } else if (g_shot.stage == 3 && g_shot.done) {
    g_shot.stage = 4;
    PostMessageW(g_hwnd, WM_CLOSE, 0, 0);
  }
  wake();
}

static void frame() {
  takeInput();
  handleEvents();
  shotStep();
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
    exportEnded(*g_export, false);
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
  static update::Status ust;
  if (update::seq() != ust.seq) ust = update::status();
  const bool showUpdate = updateBarShown(ust) && mainW >= 560;
  const bool askUsage = telemetry::undecided() && mainW >= 560;
  const float usageH = askUsage ? kUpdateBarH + 8 : 0.f;
  const float updateH = (showUpdate ? kUpdateBarH + 8 : 0.f) + usageH + (showUpdate || askUsage ? 4.f : 0.f);
  g_gridR = {mainX, kHeaderTop, mainW, G.H - kHeaderTop - kStatusH - updateH};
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
  if (askUsage) usageBar({mainX + 12, G.H - kStatusH - kUpdateBarH - 8, mainW - 24, kUpdateBarH});
  if (showUpdate) updateBar({mainX + 12, G.H - kStatusH - kUpdateBarH - 8 - usageH, mainW - 24, kUpdateBarH}, ust);
  drawToast();
  drawViewer();
  if (g_dialog) {
    setLayer(2);
    if (g_dialog == DLG_EXPORT) drawExportDialog();
    else if (g_dialog == DLG_ADD_MAC) drawAddMacDialog();
    else if (g_dialog == DLG_ABOUT) drawAboutDialog();
    else if (g_dialog == DLG_USAGE) drawUsageDialog();
    setLayer(0);
  }
  if (g_menu) {
    setLayer(3);
    static const std::vector<std::string> sorts = {"Newest first", "Oldest first", "Name", "Largest first"};
    static const std::vector<std::string> groups = {"Month", "Day", "Year", "Folder", "None"};
    int r = -1;
    if (g_menu == 1) {
      r = menu(g_menuAnchor, sorts, S.sort, 190);
      if (r >= 0) { S.sort = r; g_viewDirty = true; saveSettings(); viewChanged("sort", kSortLabel[r]); }
    } else if (g_menu == 2) {
      if (photosNow()) {
        // Photos libraries: moments first, as Photos shows them.
        static const std::vector<std::string> pg = {"Moment", "Day", "Month", "Year", "None"};
        static const int modes[] = {5, 1, 0, 2, 4};
        int cur = 0;
        for (int i = 0; i < 5; i++) if (modes[i] == S.groupPhotos) cur = i;
        r = menu(g_menuAnchor, pg, cur, 170);
        if (r >= 0) { S.groupPhotos = modes[r]; g_viewDirty = true; saveSettings(); viewChanged("group", kGroupLabel[S.groupPhotos]); }
      } else {
        r = menu(g_menuAnchor, groups, S.group, 170);
        if (r >= 0) { S.group = r; g_viewDirty = true; saveSettings(); viewChanged("group", kGroupLabel[r]); }
      }
    } else if (g_menu == 3) {
      std::string id = g_add.message;
      r = menu(g_menuAnchor, {"Remove from the list"}, -1, 200);
      if (r == 0) {
        telemetry::used(telemetry::Use::SourceRemoved);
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
    MessageBoxW(g_hwnd, L"Could not start Direct3D / Direct2D.", L"Heirloom", MB_ICONERROR);
    PostMessageW(g_hwnd, WM_CLOSE, 0, 0);
    return;
  }
  rebuildSources();
  if (g_demo) {
    SourceEntry e = g_sources[0];
    for (auto& s2 : g_sources)
      if (s2.id == S.lastSource) e = s2;
    if (!g_shot.path.empty()) e = g_sources[wcsstr(GetCommandLineW(), L"--mac") ? 1 : 0];
    openSource(e);
  } else if (!g_argFolder.empty()) {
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
    if (lastDevScan > 0 && nowSec() >= lastDevScan && !g_demo) { lastDevScan = 0; scanDevices(); }
    usageTick();
    // A new version is in place: restart, but never in the middle of an export.
    if (g_restartDue && (!g_export || g_export->finished)) { g_restartDue = false; PostMessageW(g_hwnd, WM_APP_RESTART, 0, 0); }
    if (IsIconic(g_hwnd)) { WaitForSingleObject(g_wakeEvent, 200); continue; }
    frame();
    if (!animating()) WaitForSingleObject(g_wakeEvent, 250);
  }
  if (g_export) {
    std::lock_guard<std::mutex> lk(g_export->mu);
    exportEnded(*g_export, !g_export->finished);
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
      } else if (r->kind == RQ_USAGE_LOG) {
        // Everything sent so far, in Notepad. An empty file says nothing has been.
        std::wstring f = telemetry::logFile();
        HANDLE made = CreateFileW(f.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, 0, nullptr);
        if (made != INVALID_HANDLE_VALUE) CloseHandle(made);
        ShellExecuteW(hwnd, L"open", L"notepad.exe", (L"\"" + f + L"\"").c_str(), nullptr, SW_SHOWNORMAL);
      }
      return 0;
    }
    case WM_APP_RESTART:
      // A new version is in place. This run closes, and once its settings are saved wWinMain
      // starts the new one, which may come to the front as this one was.
      g_restart = true;
      AllowSetForegroundWindow(ASFW_ANY);
      PostMessageW(hwnd, WM_CLOSE, 0, 0);
      return 0;
    case WM_ENDSESSION:
      if (wp) telemetry::closingCleanly();  // Windows is shutting down; the process is about to be ended
      return 0;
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
    for (int i = 1; argv && i + 1 < argc; i++) {
      std::wstring a = argv[i];
      if (a == L"--shot") g_shot.path = argv[i + 1];
      else if (a == L"--view") g_shot.view = utf8(argv[i + 1]);
      else if (a == L"--size") swscanf_s(argv[i + 1], L"%dx%d", &g_shot.w, &g_shot.h);
      else if (a == L"--selftest-update") {
        // Ask for the latest release once, as the daily check does, and write what came back.
        std::wstring out = update::selftest();
        std::string u8 = utf8(out);
        bool ok = writeFileAtomic(argv[i + 1], u8);
        LocalFree(argv);
        return ok ? 0 : 1;
      }
    }
    if (argv && argc > 1 && dirExists(argv[1])) {
      wchar_t full[MAX_PATH * 4];
      g_argFolder = GetFullPathNameW(argv[1], MAX_PATH * 4, full, nullptr) ? full : argv[1];
      while (g_argFolder.size() > 3 && (g_argFolder.back() == L'\\' || g_argFolder.back() == L'/')) g_argFolder.pop_back();
    }
    LocalFree(argv);
  }
  // --demo (or HEIRLOOM_DEMO): invented libraries for screenshots; no phone, Mac or folder is touched.
  g_demo = wcsstr(GetCommandLineW(), L"--demo") != nullptr || GetEnvironmentVariableW(L"HEIRLOOM_DEMO", nullptr, 0) != 0;
  CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
  loadSettings();
  telemetry::init(appDir() + L"\\", kVersion, !g_shot.path.empty());
  // Once a new version is in place, the window is asked to close (and the new one is started below).
  update::init(appDir() + L"\\update.ini", !g_shot.path.empty(), g_demo, [] { g_restartDue = true; wake(); });
  g_updatedFrom = utf8(update::updatedFrom());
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
  wc.lpszClassName = L"HeirloomWindow";
  RegisterClassExW(&wc);
  float s = GetDpiForSystem() / 96.f;
  g_hwnd = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP, wc.lpszClassName, L"Heirloom", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT,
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
  if (!g_shot.path.empty()) {
    // A fixed client size for screenshots.
    UINT dpi = GetDpiForWindow(g_hwnd);
    RECT r{0, 0, MulDiv(g_shot.w, dpi, 96), MulDiv(g_shot.h, dpi, 96)};
    AdjustWindowRectExForDpi(&r, WS_OVERLAPPEDWINDOW, FALSE, WS_EX_NOREDIRECTIONBITMAP, dpi);
    SetWindowPos(g_hwnd, nullptr, 40, 40, r.right - r.left, r.bottom - r.top, SWP_NOZORDER);
    ShowWindow(g_hwnd, SW_SHOWNORMAL);
  } else if (S.havePlace) {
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
  // A new version was put in place: start it, now that it will find this run's settings.
  if (g_restart && !update::restart())
    MessageBoxW(nullptr, L"The new version of Heirloom is installed, but it did not start. Please start Heirloom again.", L"Heirloom",
                MB_ICONWARNING);
  update::shutdown();
  telemetry::Props session;
  session.b("demo", g_demo).b("for_update", g_restart);
  usage::summary(session);
  telemetry::shutdown(session);
  CoUninitialize();
  return 0;
}
