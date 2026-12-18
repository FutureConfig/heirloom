#include "photos.h"

#include "plist.h"
#include "sqlite.h"

#include <cmath>
#include <map>
#include <unordered_set>

namespace cr {

Wall wallFromCoreData(double t, bool haveTz, double tzOffset) {
  if (t == 0) return 0;
  double unix = t + 978307200.0;
  if (haveTz) return static_cast<Wall>(std::floor(unix + tzOffset));  // the zone the photo was taken in
  ULARGE_INTEGER u;
  u.QuadPart = static_cast<ULONGLONG>((unix + 11644473600.0) * 10000000.0);
  FILETIME ft{u.LowPart, u.HighPart};
  return wallFromFileTime(ft);
}

std::vector<int> PhotosModel::of(PhotoCollection::Kind k) const {
  std::vector<int> v;
  for (int i = 0; i < static_cast<int>(collections.size()); i++)
    if (collections[i].kind == k) v.push_back(i);
  if (k == PhotoCollection::Album || k == PhotoCollection::Folder || k == PhotoCollection::SharedAlbum) {
    std::sort(v.begin(), v.end(), [&](int a, int b) { return lower(albumPath(a)) < lower(albumPath(b)); });
  } else if (k == PhotoCollection::Place) {
    std::sort(v.begin(), v.end(), [&](int a, int b) {
      return collections[a].assets.size() != collections[b].assets.size() ? collections[a].assets.size() > collections[b].assets.size()
                                                                            : collections[a].title < collections[b].title;
    });
  } else {
    std::sort(v.begin(), v.end(), [&](int a, int b) { return collections[a].start > collections[b].start; });
  }
  return v;
}

std::string PhotosModel::albumPath(int c) const {
  std::string p;
  for (int guard = 0; c >= 0 && guard < 16; guard++) {
    p = p.empty() ? collections[c].title : collections[c].title + " / " + p;
    c = collections[c].parent;
  }
  return p;
}

namespace {

struct Schema {
  std::unordered_map<std::string, std::vector<std::string>> cols;  // TABLE -> columns
  bool has(const std::string& t) const { return cols.count(t) > 0; }
  bool has(const std::string& t, const std::string& c) const {
    auto it = cols.find(t);
    return it != cols.end() && std::find(it->second.begin(), it->second.end(), c) != it->second.end();
  }
  /** The first column of `t` named Z_…`suffix` (not a Z_FOK_ ordering column). */
  std::string colEnding(const std::string& t, const std::string& suffix) const {
    auto it = cols.find(t);
    if (it == cols.end()) return {};
    for (auto& c : it->second)
      if (startsWith(c, "Z_") && !startsWith(c, "Z_FOK_") && endsWith(c, suffix)) return c;
    return {};
  }
};

Schema readSchema(Db& db) {
  Schema sc;
  Stmt s = db.prepare(
      "SELECT m.name, p.name FROM sqlite_master m JOIN pragma_table_info(m.name) p "
      "WHERE m.type = 'table' AND m.name LIKE 'Z%'");
  while (s.step()) sc.cols[s.text(0)].push_back(s.text(1));
  return sc;
}

/** A SELECT whose columns may be missing in this version: those read as NULL. */
struct Select {
  const Schema& sc;
  std::vector<std::string> exprs;
  std::unordered_map<std::string, int> at;
  explicit Select(const Schema& s) : sc(s) {}
  void col(const std::string& name, const std::string& table, const std::string& alias, const std::string& column) {
    at[name] = static_cast<int>(exprs.size());
    exprs.push_back(sc.has(table, column) ? alias + "." + column : std::string("NULL"));
  }
  void expr(const std::string& name, const std::string& e) {
    at[name] = static_cast<int>(exprs.size());
    exprs.push_back(e);
  }
  std::string list() const {
    std::string s;
    for (auto& e : exprs) s += (s.empty() ? "" : ", ") + e;
    return s;
  }
  int operator[](const char* n) const { return at.at(n); }
};

std::string clean(std::string s) {
  s.erase(std::remove(s.begin(), s.end(), '\0'), s.end());
  // Photos puts no-break spaces in its titles.
  for (size_t p; (p = s.find("\xC2\xA0")) != std::string::npos;) s.replace(p, 2, " ");
  return trim(s);
}

bool isPlaceholder(const std::string& s) {
  // PGPlaceParkSearchableText and the like: internal keys, not words.
  return s.size() > 16 && startsWith(s, "PG") && endsWith(s, "SearchableText");
}

void collectStrings(const Plist& p, std::vector<std::string>& out) {
  if (p.type == Plist::String) out.push_back(p.s);
  for (auto& x : p.a) collectStrings(x, out);
  for (auto& kv : p.d)
    if (kv.first != "$class") collectStrings(kv.second, out);
}

std::vector<std::string> archivedStrings(const std::string& blob) {
  std::vector<std::string> out;
  Plist p;
  if (blob.empty() || !parsePlist(blob, p)) return out;
  collectStrings(unarchive(p), out);
  return out;
}

struct PlaceParts { std::string poi, area, city, state, country; };

/** Reverse-geocode data Photos archives per photo (PLRevGeoLocationInfo). */
PlaceParts revGeo(const std::string& blob) {
  PlaceParts pp;
  Plist p;
  if (blob.empty() || !parsePlist(blob, p)) return pp;
  Plist info = unarchive(p);
  const Plist& addr = info["postalAddress"];
  pp.city = clean(addr["_city"].text());
  pp.state = clean(addr["_state"].text());
  pp.country = clean(addr["_country"].text());
  const Plist& places = info["mapItem"]["sortedPlaceInfos"];
  double poiArea = 1e300, areaArea = 1e300;
  for (auto& x : places.a) {
    int type = static_cast<int>(x["placeType"].num());
    double area = x["area"].real(1e299);
    std::string name = clean(x["name"].text());
    if (name.empty()) continue;
    if (type == 8 && area < poiArea) { pp.poi = name; poiArea = area; }              // area of interest
    if ((type == 6 || type == 11) && area < areaArea) { pp.area = name; areaArea = area; }  // neighbourhood, region
    if (type == 4 && pp.city.empty()) pp.city = name;
    if (type == 2 && pp.state.empty()) pp.state = name;
    if (type == 1 && pp.country.empty()) pp.country = name;
  }
  return pp;
}

std::string placeText(const PlaceParts& p) {
  std::vector<std::string> parts;
  auto add = [&](const std::string& s) {
    if (!s.empty() && std::find(parts.begin(), parts.end(), s) == parts.end()) parts.push_back(s);
  };
  add(p.poi.empty() ? p.area : p.poi);
  add(p.city);
  add(p.state.empty() ? p.country : p.state);
  std::string s;
  for (auto& x : parts) s += (s.empty() ? "" : ", ") + x;
  return s;
}

std::string appName(const std::string& displayName, const std::string& bundle) {
  if (!displayName.empty()) return displayName;
  static const std::pair<const char*, const char*> known[] = {
      {"com.apple.camera", "Camera"}, {"com.apple.mobileslideshow", "Photos"}, {"com.apple.MobileSMS", "Messages"},
      {"com.apple.mobilesafari", "Safari"}, {"com.apple.mobilemail", "Mail"}, {"com.apple.ScreenshotServicesService", "Screenshots"},
      {"com.apple.Photos", "Photos"}, {"com.apple.Image_Capture", "Image Capture"}, {"com.apple.sharingd", "AirDrop"}};
  for (auto& k : known)
    if (iequals(bundle, k.first)) return k.second;
  return {};
}

}  // namespace

std::shared_ptr<PhotosModel> loadPhotos(const std::wstring& path, std::string& error, const std::wstring& searchPath) {
  double t0 = nowSec();
  Db db;
  if (!db.open(path)) {
    error = "Could not open the Photos database: " + db.error();
    return nullptr;
  }
  Schema sc = readSchema(db);
  const std::string A = sc.has("ZASSET") ? "ZASSET" : sc.has("ZGENERICASSET") ? "ZGENERICASSET" : "";
  if (A.empty()) {
    error = "This Photos database is not one Heirloom knows.";
    return nullptr;
  }
  auto model = std::make_shared<PhotosModel>();
  PhotosModel& M = *model;
  {
    Stmt s = db.prepare("SELECT Z_PLIST FROM Z_METADATA");
    Plist p;
    if (s.step() && parsePlist(s.blob(0), p)) M.modelVersion = p["PLModelVersion"].num();
  }
  const std::string AA = "ZADDITIONALASSETATTRIBUTES", EX = "ZEXTENDEDATTRIBUTES", DS = "ZASSETDESCRIPTION";

  // ---- assets -------------------------------------------------------------------------------
  Select q(sc);
  q.col("pk", A, "a", "Z_PK");
  q.col("uuid", A, "a", "ZUUID");
  q.col("dir", A, "a", "ZDIRECTORY");
  q.col("file", A, "a", "ZFILENAME");
  q.col("kind", A, "a", "ZKIND");
  q.col("sub", A, "a", "ZKINDSUBTYPE");
  q.col("created", A, "a", "ZDATECREATED");
  q.col("w", A, "a", "ZWIDTH");
  q.col("h", A, "a", "ZHEIGHT");
  q.col("lat", A, "a", "ZLATITUDE");
  q.col("lon", A, "a", "ZLONGITUDE");
  q.col("fav", A, "a", "ZFAVORITE");
  q.col("hidden", A, "a", "ZHIDDEN");
  q.col("trashed", A, "a", "ZTRASHEDSTATE");
  q.col("saved", A, "a", "ZSAVEDASSETTYPE");
  q.col("dur", A, "a", "ZDURATION");
  q.col("burst", A, "a", "ZAVALANCHEUUID");
  q.col("adj", A, "a", sc.has(A, "ZADJUSTMENTSSTATE") ? "ZADJUSTMENTSSTATE" : "ZHASADJUSTMENTS");
  q.col("depth", A, "a", "ZDEPTHTYPE");
  q.col("play", A, "a", "ZPLAYBACKSTYLE");
  q.col("spatial", A, "a", "ZSPATIALTYPE");
  q.col("uti", A, "a", "ZUNIFORMTYPEIDENTIFIER");
  q.col("dup", A, "a", "ZDUPLICATEASSETVISIBILITYSTATE");
  q.col("front", A, "a", "ZDERIVEDCAMERACAPTUREDEVICE");
  q.col("moment", A, "a", "ZMOMENT");
  q.col("day", A, "a", "ZHIGHLIGHTBEINGASSETS");
  q.col("trip", A, "a", "ZDAYGROUPHIGHLIGHTBEINGASSETS");
  q.col("share", A, "a", "ZCOLLECTIONSHARE");
  std::string from = " FROM " + A + " a";
  bool haveAA = sc.has(AA, "ZASSET");
  if (haveAA) {
    q.col("orig", AA, "aa", "ZORIGINALFILENAME");
    q.col("title", AA, "aa", "ZTITLE");
    q.col("tz", AA, "aa", "ZTIMEZONEOFFSET");
    q.col("osize", AA, "aa", "ZORIGINALFILESIZE");
    q.col("cam", AA, "aa", "ZCAMERACAPTUREDEVICE");
    q.col("impName", AA, "aa", "ZIMPORTEDBYDISPLAYNAME");
    q.col("impBundle", AA, "aa", "ZIMPORTEDBYBUNDLEIDENTIFIER");
    q.col("revgeo", AA, "aa", "ZREVERSELOCATIONDATA");
    q.col("aapk", AA, "aa", "Z_PK");
    from += " LEFT JOIN " + AA + " aa ON aa.ZASSET = a.Z_PK";
    if (sc.has(AA, "ZASSETDESCRIPTION") && sc.has(DS, "ZLONGDESCRIPTION")) {
      q.expr("caption", "ds.ZLONGDESCRIPTION");
      from += " LEFT JOIN " + DS + " ds ON ds.Z_PK = aa.ZASSETDESCRIPTION";
    } else if (sc.has(DS, "ZASSETATTRIBUTES") && sc.has(DS, "ZLONGDESCRIPTION")) {
      q.expr("caption", "ds.ZLONGDESCRIPTION");
      from += " LEFT JOIN " + DS + " ds ON ds.ZASSETATTRIBUTES = aa.Z_PK";
    } else {
      q.expr("caption", "NULL");
    }
  } else {
    for (auto* n : {"orig", "title", "tz", "osize", "cam", "impName", "impBundle", "revgeo", "aapk", "caption"}) q.expr(n, "NULL");
  }
  bool haveEX = sc.has(EX, "ZASSET");
  for (auto& [n, c] : std::vector<std::pair<const char*, const char*>>{{"make", "ZCAMERAMAKE"}, {"model", "ZCAMERAMODEL"},
                                                                       {"lens", "ZLENSMODEL"}, {"iso", "ZISO"},
                                                                       {"fnum", "ZAPERTURE"}, {"shutter", "ZSHUTTERSPEED"},
                                                                       {"focal", "ZFOCALLENGTH"}, {"ai", "ZGENERATIVEAITYPE"}}) {
    if (haveEX) q.col(n, EX, "ex", c);
    else q.expr(n, "NULL");
  }
  if (haveEX) from += " LEFT JOIN " + EX + " ex ON ex.ZASSET = a.Z_PK";

  std::string where = " WHERE a.ZFILENAME IS NOT NULL";
  // Library items, and shared-album items (Photos keeps those out of the library view).
  std::string sharedTest = sc.has(A, "ZCOLLECTIONSHARE") ? "a.ZCOLLECTIONSHARE IS NOT NULL" : "0";
  if (sc.has(A, "ZSAVEDASSETTYPE")) sharedTest += " OR a.ZSAVEDASSETTYPE = 4";
  if (sc.has(A, "ZVISIBILITYSTATE")) where += " AND (a.ZVISIBILITYSTATE = 0 OR " + sharedTest + ")";
  // Shared with You items live in another library that is not reachable from here.
  if (sc.has(A, "ZSAVEDASSETTYPE")) where += " AND a.ZSAVEDASSETTYPE <> 12";

  std::unordered_map<int64_t, int> byPk, byAaPk;
  std::unordered_map<int64_t, std::vector<int>> momentOf, dayOf, tripOf, shareOf;
  std::vector<std::string> revgeoBlobs;
  {
    Stmt s = db.prepare("SELECT " + q.list() + from + where);
    if (!s.ok()) {
      error = "Could not read the Photos database: " + db.error();
      return nullptr;
    }
    while (s.step()) {
      PhotoAsset pa;
      pa.pk = s.i64(q["pk"]);
      pa.uuid = s.text(q["uuid"]);
      pa.dir = s.text(q["dir"]);
      pa.file = s.text(q["file"]);
      pa.original = s.text(q["orig"]);
      pa.kind = static_cast<int>(s.i64(q["kind"]));
      pa.subtype = static_cast<int>(s.i64(q["sub"]));
      pa.size = s.i64(q["osize"]);
      auto m = std::make_shared<Meta>();
      bool haveTz = !s.null(q["tz"]);
      m->taken = wallFromCoreData(s.num(q["created"]), haveTz, s.num(q["tz"]));
      m->width = static_cast<int>(s.i64(q["w"]));
      m->height = static_cast<int>(s.i64(q["h"]));
      m->make = s.text(q["make"]);
      m->model = s.text(q["model"]);
      m->lens = s.text(q["lens"]);
      m->iso = static_cast<int>(s.i64(q["iso"]));
      m->fnumber = std::round(s.num(q["fnum"]) * 10) / 10;
      double sh = s.num(q["shutter"]);
      if (sh > 0) m->exposure = exposureText(sh);
      m->focal = std::round(s.num(q["focal"]) * 10) / 10;
      double lat = s.num(q["lat"], -180), lon = s.num(q["lon"], -180);
      if (lat > -90.5 && lat < 90.5 && lon > -180.5 && lon < 180.5 && lat != -180 && !(lat == 0 && lon == 0)) {
        m->hasLocation = true;
        m->lat = std::round(lat * 1e6) / 1e6;
        m->lon = std::round(lon * 1e6) / 1e6;
      }
      if (pa.kind == 1) m->duration = s.num(q["dur"]);
      m->burstId = s.text(q["burst"]);
      m->caption = clean(s.text(q["caption"]));
      m->title = clean(s.text(q["title"]));
      m->favorite = s.i64(q["fav"]) != 0;
      m->importedBy = appName(s.text(q["impName"]), s.text(q["impBundle"]));
      uint32_t f = AF_FROM_PHOTOS;
      int sub = pa.subtype;
      int64_t saved = s.i64(q["saved"], -1);
      if (s.i64(q["hidden"])) f |= AF_HIDDEN;
      if (s.i64(q["trashed"]) == 1) f |= AF_TRASHED;
      if (!s.null(q["share"]) || saved == 4) f |= AF_SHARED;
      // Live: the playback style says whether the paired video is there (the subtype stays 2 when it is not).
      if (pa.kind == 0 && (s.null(q["play"]) ? sub == 2 : s.i64(q["play"]) == 3)) f |= AF_LIVE;
      if (sub == 1) f |= AF_PANO;
      if (sub == 10) f |= AF_SCREENSHOT;
      if (sub == 101) f |= AF_SLOMO;
      if (sub == 102) f |= AF_TIMELAPSE;
      if (sub == 103) f |= AF_SCREENREC;
      if (pa.kind == 0 && s.i64(q["depth"]) != 0) f |= AF_PORTRAIT;
      if (s.i64(q["front"]) == 1 || s.i64(q["cam"]) == 1) f |= AF_SELFIE;
      if (s.i64(q["spatial"]) > 0) f |= AF_SPATIAL;
      if (!m->burstId.empty()) f |= AF_BURST;
      if (icontains(s.text(q["uti"]), "raw-image")) f |= AF_RAW;
      if (s.i64(q["adj"]) != 0) { f |= AF_EDITED; pa.adjusted = true; }
      if (s.i64(q["dup"]) != 0) f |= AF_DUPLICATE;
      if (s.i64(q["play"]) == 2) f |= AF_ANIMATED;
      if (s.i64(q["ai"]) > 0) f |= AF_AI;
      if (m->favorite) f |= AF_FAVORITE;
      m->apple = f;
      m->panorama = (f & AF_PANO) != 0;
      m->complete = true;
      pa.live = (f & AF_LIVE) != 0;
      pa.meta = m;
      int idx = static_cast<int>(M.assets.size());
      byPk[pa.pk] = idx;
      if (!s.null(q["aapk"])) byAaPk[s.i64(q["aapk"])] = idx;
      if (!s.null(q["moment"])) momentOf[s.i64(q["moment"])].push_back(idx);
      if (!s.null(q["day"])) dayOf[s.i64(q["day"])].push_back(idx);
      if (!s.null(q["trip"])) tripOf[s.i64(q["trip"])].push_back(idx);
      if (!s.null(q["share"])) shareOf[s.i64(q["share"])].push_back(idx);
      revgeoBlobs.push_back(s.blob(q["revgeo"]));
      M.byUuid[pa.uuid] = idx;
      M.assets.push_back(std::move(pa));
    }
  }
  const int N = static_cast<int>(M.assets.size());
  auto visible = [&](int i) { return !(M.assets[i].meta->apple & (AF_HIDDEN | AF_TRASHED)); };
  auto finish = [&](PhotoCollection& c) {
    std::sort(c.assets.begin(), c.assets.end());
    c.assets.erase(std::unique(c.assets.begin(), c.assets.end()), c.assets.end());
    c.assets.erase(std::remove_if(c.assets.begin(), c.assets.end(), [&](int i) { return !visible(i); }), c.assets.end());
    std::stable_sort(c.assets.begin(), c.assets.end(), [&](int a, int b) { return M.assets[a].meta->taken < M.assets[b].meta->taken; });
    if (c.key >= 0 && !visible(c.key)) c.key = -1;
    if (c.key < 0 && !c.assets.empty()) c.key = c.assets[c.assets.size() / 2];
    if (!c.assets.empty()) {
      if (!c.start) c.start = M.assets[c.assets.front()].meta->taken;
      if (!c.end) c.end = M.assets[c.assets.back()].meta->taken;
    }
  };
  auto keyOf = [&](const Stmt& s, int c) {
    if (s.null(c)) return -1;
    auto it = byPk.find(s.i64(c));
    return it == byPk.end() ? -1 : it->second;
  };

  // ---- keywords -----------------------------------------------------------------------------
  for (auto& t : sc.cols) {
    const std::string& name = t.first;
    if (!startsWith(name, "Z_") || !endsWith(name, "KEYWORDS")) continue;
    std::string kw = sc.colEnding(name, "KEYWORDS"), aa = sc.colEnding(name, "ASSETATTRIBUTES");
    if (kw.empty() || aa.empty() || !sc.has("ZKEYWORD", "ZTITLE")) continue;
    Stmt s = db.prepare("SELECT j." + aa + ", k.ZTITLE FROM " + name + " j JOIN ZKEYWORD k ON k.Z_PK = j." + kw);
    while (s.step()) {
      auto it = byAaPk.find(s.i64(0));
      if (it == byAaPk.end()) continue;
      std::string& k = M.assets[it->second].meta->keywords;
      k += (k.empty() ? "" : ", ") + clean(s.text(1));
    }
  }

  // ---- moments, days, trips -------------------------------------------------------------------
  if (sc.has("ZMOMENT")) {
    Select m(sc);
    for (auto* c : {"Z_PK", "ZUUID", "ZTITLE", "ZSUBTITLE", "ZSTARTDATE", "ZENDDATE", "ZTIMEZONEOFFSET", "ZLOCALIZEDLOCATIONNAMES",
                    "ZTRASHEDSTATE"})
      m.col(c, "ZMOMENT", "m", c);
    Stmt s = db.prepare("SELECT " + m.list() + " FROM ZMOMENT m");
    while (s.step()) {
      if (s.i64(m["ZTRASHEDSTATE"]) == 1) continue;
      auto members = momentOf.find(s.i64(m["Z_PK"]));
      if (members == momentOf.end()) continue;
      PhotoCollection c;
      c.kind = PhotoCollection::Moment;
      c.pk = s.i64(m["Z_PK"]);
      c.uuid = s.text(m["ZUUID"]);
      c.title = clean(s.text(m["ZTITLE"]));
      c.sub = clean(s.text(m["ZSUBTITLE"]));
      if (c.title.empty()) {
        auto names = archivedStrings(s.blob(m["ZLOCALIZEDLOCATIONNAMES"]));
        for (auto& n : names) c.title += (c.title.empty() ? "" : ", ") + clean(n);
      }
      bool tz = !s.null(m["ZTIMEZONEOFFSET"]);
      c.start = wallFromCoreData(s.num(m["ZSTARTDATE"]), tz, s.num(m["ZTIMEZONEOFFSET"]));
      c.end = wallFromCoreData(s.num(m["ZENDDATE"]), tz, s.num(m["ZTIMEZONEOFFSET"]));
      c.assets = members->second;
      finish(c);
      if (c.assets.empty()) continue;
      int ci = static_cast<int>(M.collections.size());
      for (int a : c.assets) M.assets[a].moment = ci;
      M.collections.push_back(std::move(c));
    }
  }
  if (sc.has("ZPHOTOSHIGHLIGHT", "ZKIND")) {
    Select h(sc);
    for (auto* c : {"Z_PK", "ZUUID", "ZKIND", "ZTITLE", "ZSUBTITLE", "ZVERBOSESMARTDESCRIPTION", "ZSTARTDATE", "ZENDDATE",
                    "ZSTARTTIMEZONEOFFSET", "ZENDTIMEZONEOFFSET"})
      h.col(c, "ZPHOTOSHIGHLIGHT", "h", c);
    h.col("key", "ZPHOTOSHIGHLIGHT", "h", sc.has("ZPHOTOSHIGHLIGHT", "ZKEYASSETPRIVATE") ? "ZKEYASSETPRIVATE" : "ZKEYASSET");
    h.col("groupKey", "ZPHOTOSHIGHLIGHT", "h", "ZDAYGROUPKEYASSETPRIVATE");
    Stmt s = db.prepare("SELECT " + h.list() + " FROM ZPHOTOSHIGHLIGHT h WHERE h.ZKIND IN (0, 3)");
    while (s.step()) {
      int kind = static_cast<int>(s.i64(h["ZKIND"]));
      auto& index = kind == 0 ? dayOf : tripOf;
      auto members = index.find(s.i64(h["Z_PK"]));
      if (members == index.end()) continue;
      PhotoCollection c;
      c.kind = kind == 0 ? PhotoCollection::Day : PhotoCollection::Trip;
      c.pk = s.i64(h["Z_PK"]);
      c.uuid = s.text(h["ZUUID"]);
      // Highlights name the place in the subtitle; the title is only the dates ("Jul 4 – 8, 2026" U+F8FF "Jul 2026"),
      // which the app writes its own way.
      c.title = clean(s.text(h["ZSUBTITLE"]));
      if (c.title.empty()) c.title = clean(s.text(h["ZVERBOSESMARTDESCRIPTION"]));
      c.start = wallFromCoreData(s.num(h["ZSTARTDATE"]), !s.null(h["ZSTARTTIMEZONEOFFSET"]), s.num(h["ZSTARTTIMEZONEOFFSET"]));
      c.end = wallFromCoreData(s.num(h["ZENDDATE"]), !s.null(h["ZENDTIMEZONEOFFSET"]), s.num(h["ZENDTIMEZONEOFFSET"]));
      c.key = keyOf(s, kind == 3 && !s.null(h["groupKey"]) ? h["groupKey"] : h["key"]);
      c.assets = members->second;
      finish(c);
      if (c.assets.empty()) continue;
      int ci = static_cast<int>(M.collections.size());
      for (int a : c.assets) (kind == 0 ? M.assets[a].day : M.assets[a].trip) = ci;
      M.collections.push_back(std::move(c));
    }
  }

  // ---- memories --------------------------------------------------------------------------------
  if (sc.has("ZMEMORY")) {
    std::unordered_map<int64_t, std::vector<int>> members;
    for (auto& t : sc.cols) {
      const std::string& name = t.first;
      bool wanted = startsWith(name, "Z_") && (endsWith(name, "MEMORIESBEINGCURATEDASSETS") || endsWith(name, "MEMORIESBEINGUSERCURATEDASSETS") ||
                                               endsWith(name, "MEMORIESBEINGCUSTOMUSERASSETS"));
      if (!wanted || name.find("EXTENDED") != std::string::npos) continue;
      std::string memCol, assetCol;
      for (auto& c : t.second) {
        if (startsWith(c, "Z_FOK_")) continue;
        if (c.find("MEMORIESBEING") != std::string::npos) memCol = c;
        else if (startsWith(c, "Z_") && endsWith(c, "ASSETS")) assetCol = c;
      }
      if (memCol.empty() || assetCol.empty()) continue;
      Stmt s = db.prepare("SELECT " + memCol + ", " + assetCol + " FROM " + name);
      while (s.step()) {
        auto a = byPk.find(s.i64(1));
        if (a != byPk.end()) members[s.i64(0)].push_back(a->second);
      }
    }
    Select m(sc);
    for (auto* c : {"Z_PK", "ZUUID", "ZTITLE", "ZSUBTITLE", "ZCREATIONDATE", "ZSTARTDATE", "ZENDDATE", "ZKEYASSET", "ZFAVORITE",
                    "ZREJECTED", "ZPENDINGSTATE"})
      m.col(c, "ZMEMORY", "m", c);
    Stmt s = db.prepare("SELECT " + m.list() + " FROM ZMEMORY m");
    while (s.step()) {
      if (s.i64(m["ZREJECTED"]) != 0) continue;
      if (s.i64(m["ZPENDINGSTATE"]) != 0) continue;  // suggestions Photos has not shown yet
      auto mem = members.find(s.i64(m["Z_PK"]));
      if (mem == members.end()) continue;
      PhotoCollection c;
      c.kind = PhotoCollection::Memory;
      c.pk = s.i64(m["Z_PK"]);
      c.uuid = s.text(m["ZUUID"]);
      c.title = clean(s.text(m["ZTITLE"]));
      c.sub = clean(s.text(m["ZSUBTITLE"]));
      c.favorite = s.i64(m["ZFAVORITE"]) != 0;
      c.key = keyOf(s, m["ZKEYASSET"]);
      c.assets = mem->second;
      finish(c);
      if (c.assets.empty()) continue;
      int ci = static_cast<int>(M.collections.size());
      for (int a : c.assets) M.assets[a].in.push_back(ci);
      M.collections.push_back(std::move(c));
    }
  }

  // ---- albums, folders, shared albums -----------------------------------------------------------
  if (sc.has("ZGENERICALBUM", "ZKIND")) {
    Select g(sc);
    for (auto* c : {"Z_PK", "ZUUID", "ZTITLE", "ZKIND", "ZPARENTFOLDER", "ZTRASHEDSTATE", "ZCUSTOMKEYASSET", "ZCREATIONDATE"})
      g.col(c, "ZGENERICALBUM", "g", c);
    std::unordered_map<int64_t, int> albumByPk;
    std::vector<int64_t> parentPk;
    Stmt s = db.prepare("SELECT " + g.list() + " FROM ZGENERICALBUM g WHERE g.ZKIND IN (2, 1505, 4000)");
    while (s.step()) {
      if (s.i64(g["ZTRASHEDSTATE"]) == 1) continue;
      int kind = static_cast<int>(s.i64(g["ZKIND"]));
      PhotoCollection c;
      c.kind = kind == 4000 ? PhotoCollection::Folder : kind == 1505 ? PhotoCollection::SharedAlbum : PhotoCollection::Album;
      c.pk = s.i64(g["Z_PK"]);
      c.uuid = s.text(g["ZUUID"]);
      c.title = clean(s.text(g["ZTITLE"]));
      if (c.title.empty()) c.title = "Untitled";
      c.key = keyOf(s, g["ZCUSTOMKEYASSET"]);
      albumByPk[c.pk] = static_cast<int>(M.collections.size());
      parentPk.push_back(s.i64(g["ZPARENTFOLDER"]));
      M.collections.push_back(std::move(c));
    }
    // Parents, once every folder is known.
    int first = static_cast<int>(M.collections.size()) - static_cast<int>(parentPk.size());
    for (size_t i = 0; i < parentPk.size(); i++) {
      auto p = albumByPk.find(parentPk[i]);
      if (p != albumByPk.end() && M.collections[p->second].kind == PhotoCollection::Folder) M.collections[first + i].parent = p->second;
    }
    for (auto& t : sc.cols) {
      const std::string& name = t.first;
      if (!startsWith(name, "Z_") || !endsWith(name, "ASSETS")) continue;
      std::string albumCol = sc.colEnding(name, "ALBUMS"), assetCol = sc.colEnding(name, "ASSETS");
      if (albumCol.empty() || assetCol.empty()) continue;
      Stmt j = db.prepare("SELECT " + albumCol + ", " + assetCol + " FROM " + name);
      while (j.step()) {
        auto al = albumByPk.find(j.i64(0));
        auto as = byPk.find(j.i64(1));
        if (al != albumByPk.end() && as != byPk.end()) M.collections[al->second].assets.push_back(as->second);
      }
    }
    for (auto& kv : albumByPk) {
      PhotoCollection& c = M.collections[kv.second];
      finish(c);
      for (int a : c.assets) M.assets[a].in.push_back(kv.second);
    }
  }
  if (sc.has("ZSHARE", "Z_ENT") && !shareOf.empty()) {
    int64_t ent = -1;
    {
      Stmt e = db.prepare("SELECT Z_ENT FROM Z_PRIMARYKEY WHERE Z_NAME = 'CollectionShare'");
      if (e.step()) ent = e.i64(0);
    }
    Select h(sc);
    for (auto* c : {"Z_PK", "ZUUID", "ZTITLE", "ZTRASHEDSTATE", "ZCUSTOMKEYASSET", "ZCREATIONDATE"}) h.col(c, "ZSHARE", "s", c);
    Stmt s = db.prepare("SELECT " + h.list() + " FROM ZSHARE s WHERE s.Z_ENT = " + std::to_string(ent));
    while (s.step()) {
      if (s.i64(h["ZTRASHEDSTATE"]) == 1) continue;
      auto mem = shareOf.find(s.i64(h["Z_PK"]));
      if (mem == shareOf.end()) continue;
      PhotoCollection c;
      c.kind = PhotoCollection::SharedAlbum;
      c.pk = s.i64(h["Z_PK"]);
      c.uuid = s.text(h["ZUUID"]);
      c.title = clean(s.text(h["ZTITLE"]));
      if (c.title.empty()) c.title = "Shared album";
      c.key = keyOf(s, h["ZCUSTOMKEYASSET"]);
      c.assets = mem->second;
      finish(c);
      if (c.assets.empty()) continue;
      if (c.key < 0 || h["ZCUSTOMKEYASSET"] < 0) c.key = c.assets.back();
      int ci = static_cast<int>(M.collections.size());
      for (int a : c.assets) M.assets[a].in.push_back(ci);
      M.collections.push_back(std::move(c));
    }
  }

  // ---- people, pets and faces --------------------------------------------------------------------
  if (sc.has("ZPERSON") && sc.has("ZDETECTEDFACE")) {
    Select p(sc);
    for (auto* c : {"Z_PK", "ZPERSONUUID", "ZFULLNAME", "ZDISPLAYNAME", "ZDETECTIONTYPE", "ZFACECOUNT", "ZKEYFACE", "ZTYPE",
                    "ZVERIFIEDTYPE", "ZMERGETARGETPERSON"})
      p.col(c, "ZPERSON", "p", c);
    std::vector<PhotoPerson> candidates;
    std::vector<int64_t> keyFacePk;
    Stmt s = db.prepare("SELECT " + p.list() + " FROM ZPERSON p");
    while (s.step()) {
      if (!s.null(p["ZMERGETARGETPERSON"])) continue;
      int faces = static_cast<int>(s.i64(p["ZFACECOUNT"]));
      int det = static_cast<int>(s.i64(p["ZDETECTIONTYPE"], 1));
      std::string full = clean(s.text(p["ZFULLNAME"])), disp = clean(s.text(p["ZDISPLAYNAME"]));
      bool named = !full.empty() || !disp.empty();
      bool pet = det == 3 || det == 4;
      // What Photos' People & Pets shows: named and confirmed people, and pets seen more than once.
      if (faces <= 0 || !(named || s.i64(p["ZVERIFIEDTYPE"]) > 0 || (pet && faces >= 2))) continue;
      PhotoPerson pp;
      pp.pk = s.i64(p["Z_PK"]);
      pp.uuid = s.text(p["ZPERSONUUID"]);
      pp.name = !full.empty() ? full : disp;
      pp.kind = det == 3 ? 1 : det == 4 ? 2 : 0;
      pp.faceCount = faces;
      pp.favorite = s.i64(p["ZTYPE"]) == 1;
      candidates.push_back(std::move(pp));
      keyFacePk.push_back(s.i64(p["ZKEYFACE"], -1));
    }
    std::unordered_map<int64_t, int> candByPk;
    for (int i = 0; i < static_cast<int>(candidates.size()); i++) candByPk[candidates[i].pk] = i;

    std::string fa = sc.has("ZDETECTEDFACE", "ZASSETFORFACE") ? "ZASSETFORFACE" : "ZASSET";
    std::string fp = sc.has("ZDETECTEDFACE", "ZPERSONFORFACE") ? "ZPERSONFORFACE" : "ZPERSON";
    Select f(sc);
    f.col("pk", "ZDETECTEDFACE", "f", "Z_PK");
    f.col("asset", "ZDETECTEDFACE", "f", fa);
    f.col("person", "ZDETECTEDFACE", "f", fp);
    for (auto* c : {"ZCENTERX", "ZCENTERY", "ZSIZE", "ZBODYCENTERX", "ZBODYCENTERY", "ZBODYWIDTH", "ZBODYHEIGHT", "ZDETECTIONTYPE",
                    "ZHIDDEN", "ZISINTRASH"})
      f.col(c, "ZDETECTEDFACE", "f", c);
    std::unordered_map<int64_t, int> faceByPk;
    std::vector<int> candOfFace;
    Stmt fs = db.prepare("SELECT " + f.list() + " FROM ZDETECTEDFACE f WHERE f." + fa + " IS NOT NULL");
    while (fs.step()) {
      if (fs.i64(f["ZHIDDEN"]) || fs.i64(f["ZISINTRASH"])) continue;
      auto as = byPk.find(fs.i64(f["asset"]));
      if (as == byPk.end()) continue;
      const Meta& m = *M.assets[as->second].meta;
      if (m.width <= 0 || m.height <= 0) continue;
      PhotoFace face;
      face.asset = as->second;
      int det = static_cast<int>(fs.i64(f["ZDETECTIONTYPE"], 1));
      face.pet = det == 3 || det == 4;
      // Centres are fractions of the displayed photo with y going up; the size is the face's
      // diameter as a fraction of the photo's longer side. Pets often have only a body box.
      double size = fs.num(f["ZSIZE"]);
      double W = m.width, H = m.height, L = std::max(W, H);
      if (size > 0) {
        face.w = static_cast<float>(size * L / W);
        face.h = static_cast<float>(size * L / H);
        face.x = static_cast<float>(fs.num(f["ZCENTERX"]) - face.w / 2);
        face.y = static_cast<float>(1 - fs.num(f["ZCENTERY"]) - face.h / 2);
      } else if (fs.num(f["ZBODYWIDTH"]) > 0) {
        face.w = static_cast<float>(fs.num(f["ZBODYWIDTH"]));
        face.h = static_cast<float>(fs.num(f["ZBODYHEIGHT"]));
        face.x = static_cast<float>(fs.num(f["ZBODYCENTERX"]) - face.w / 2);
        face.y = static_cast<float>(1 - fs.num(f["ZBODYCENTERY"]) - face.h / 2);
      } else {
        continue;
      }
      auto c = fs.null(f["person"]) ? candByPk.end() : candByPk.find(fs.i64(f["person"]));
      candOfFace.push_back(c == candByPk.end() ? -1 : c->second);
      if (c != candByPk.end() && visible(face.asset)) candidates[c->second].assets.push_back(face.asset);
      faceByPk[fs.i64(f["pk"])] = static_cast<int>(M.faces.size());
      M.assets[face.asset].faces.push_back(static_cast<int>(M.faces.size()));
      M.faces.push_back(face);
    }
    // Keep those with something to show, favourites and named first, then by how often they appear.
    std::vector<int> order;
    for (int i = 0; i < static_cast<int>(candidates.size()); i++) {
      auto& v = candidates[i].assets;
      std::sort(v.begin(), v.end());
      v.erase(std::unique(v.begin(), v.end()), v.end());
      if (!v.empty()) order.push_back(i);
    }
    std::stable_sort(order.begin(), order.end(), [&](int a, int b) {
      const PhotoPerson &x = candidates[a], &y = candidates[b];
      if (x.favorite != y.favorite) return x.favorite;
      if (x.name.empty() != y.name.empty()) return !x.name.empty();
      return x.assets.size() > y.assets.size();
    });
    std::vector<int> finalOf(candidates.size(), -1);
    for (int i : order) {
      finalOf[i] = static_cast<int>(M.people.size());
      M.people.push_back(std::move(candidates[i]));
      PhotoPerson& pp = M.people.back();
      std::stable_sort(pp.assets.begin(), pp.assets.end(), [&](int a, int b) { return M.assets[a].meta->taken > M.assets[b].meta->taken; });
      auto kf = faceByPk.find(keyFacePk[i]);
      if (kf != faceByPk.end() && visible(M.faces[kf->second].asset)) pp.keyFace = kf->second;
    }
    for (int fi = 0; fi < static_cast<int>(M.faces.size()); fi++) {
      int c = candOfFace[fi];
      PhotoFace& fc = M.faces[fi];
      fc.person = c < 0 ? -1 : finalOf[c];
      if (fc.person < 0) continue;
      PhotoAsset& pa = M.assets[fc.asset];
      if (std::find(pa.people.begin(), pa.people.end(), fc.person) == pa.people.end()) pa.people.push_back(fc.person);
      PhotoPerson& pp = M.people[fc.person];
      if (pp.keyFace < 0 && visible(fc.asset)) pp.keyFace = fi;
    }
    for (auto& pa : M.assets)
      for (int p2 : pa.people)
        if (!M.people[p2].name.empty()) pa.meta->people.push_back(M.people[p2].name);
  }

  // ---- what search knows: labels, text in photos, places -------------------------------------------
  std::vector<PlaceParts> places(N);
  std::vector<std::string> words(N), labels(N);
  auto addWord = [&](int a, int cat, const std::string& content) {
    PlaceParts& pp = places[a];
    switch (cat) {
      case 2130: if (pp.poi.empty()) pp.poi = content; break;           // area of interest
      case 2110: case 2070: if (pp.area.empty()) pp.area = content; break;  // named area, neighbourhood
      case 2090: pp.city = content; break;
      case 2080: case 2100: case 2120: if (pp.city.empty()) pp.city = content; break;
      case 2140: pp.state = content; break;
      case 2160: pp.country = content; break;
    }
    std::string& w = words[a];
    w += (w.empty() ? "" : " ") + lower(content);
    // Scenes, landmarks, activities, venues, holidays: what is in the photo, in a few words.
    if (cat == 4000 || cat == 4010 || cat == 4020 || cat == 4090 || cat == 4060 || cat == 4050 || cat == 2230 || cat == 1030) {
      std::string& l = labels[a];
      if (("|" + l + "|").find("|" + content + "|") == std::string::npos) l += (l.empty() ? "" : "|") + content;
    }
  };
  bool haveSearch = false;
  if (sc.has("ZLEOLEXEME", "ZLEXEMEID") && sc.has("ZLEOITEM", "ZLEXEMEIDSDATA")) {
    std::unordered_map<uint32_t, std::pair<int, std::string>> lex;
    Stmt l = db.prepare("SELECT ZLEXEMEID, ZCATEGORY, ZCONTENT FROM ZLEOLEXEME WHERE ZLEXEMETYPE = 1");
    while (l.step()) {
      std::string c = clean(l.text(2));
      if (c.empty() || isPlaceholder(c)) continue;
      lex[static_cast<uint32_t>(l.i64(0))] = {static_cast<int>(l.i64(1)), std::move(c)};
    }
    Stmt it = db.prepare("SELECT ZIDENTIFIER, ZLEXEMEIDSDATA FROM ZLEOITEM WHERE ZITEMTYPE = 1");
    while (it.step()) {
      auto a = M.byUuid.find(upper(it.text(0)));
      if (a == M.byUuid.end()) continue;
      std::string ids = it.blob(1);
      for (size_t o = 0; o + 4 <= ids.size(); o += 4) {
        uint32_t id;
        memcpy(&id, ids.data() + o, 4);
        auto x = lex.find(id);
        if (x != lex.end()) addWord(a->second, x->second.first, x->second.second);
      }
      haveSearch = true;
    }
  }
  if (!haveSearch && !searchPath.empty() && fileExists(searchPath)) {
    // Older macOS: psi.sqlite, its asset UUIDs split into two integers.
    static const std::unordered_map<int, int> psiToLeo = {{5, 2090}, {4, 2080}, {6, 2100}, {8, 2120}, {7, 2110}, {9, 2130}, {10, 2140},
                                                          {12, 2160}, {3, 2070}, {2, 2050}, {1, 2130}, {2300, 6000}, {1500, 4000},
                                                          {1520, 4020}, {1600, 4090}, {1103, 1030}};
    Db psi;
    if (psi.open(searchPath)) {
      Stmt s = psi.prepare(
          "SELECT assets.uuid_0, assets.uuid_1, groups.category, groups.content_string FROM ga "
          "JOIN groups ON groups.rowid = ga.groupid JOIN assets ON assets.rowid = ga.assetid");
      while (s.step()) {
        uint8_t b[16];
        int64_t u0 = s.i64(0), u1 = s.i64(1);
        memcpy(b, &u0, 8);
        memcpy(b + 8, &u1, 8);
        std::string uuid = fmt("%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X", b[0], b[1], b[2], b[3], b[4],
                               b[5], b[6], b[7], b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
        auto a = M.byUuid.find(uuid);
        if (a == M.byUuid.end()) continue;
        std::string c = clean(s.text(3));
        if (c.empty() || isPlaceholder(c)) continue;
        int cat = static_cast<int>(s.i64(2));
        auto m = psiToLeo.find(cat);
        addWord(a->second, m == psiToLeo.end() ? 0 : m->second, c);
        haveSearch = true;
      }
    }
  }
  for (int i = 0; i < N; i++) {
    PhotoAsset& pa = M.assets[i];
    PlaceParts pp = places[i];
    if (pp.city.empty() && pp.country.empty() && pa.meta->hasLocation && !revgeoBlobs[i].empty()) {
      PlaceParts r = revGeo(revgeoBlobs[i]);
      pp = r;
      for (auto* s : {&r.poi, &r.area, &r.city, &r.state, &r.country})
        if (!s->empty()) words[i] += " " + lower(*s);
    }
    pa.meta->place = placeText(pp);
    pa.city = pp.city;
    pa.country = pp.country;
    pa.meta->words = std::move(words[i]);
    for (size_t p = 0; (p = labels[i].find('|', p)) != std::string::npos;) labels[i].replace(p, 1, ", ");
    pa.meta->labels = std::move(labels[i]);
  }
  revgeoBlobs.clear();

  // ---- places: one collection per town or city -----------------------------------------------------
  {
    std::map<std::string, int> byCity;
    for (int i = 0; i < N; i++) {
      PhotoAsset& pa = M.assets[i];
      if (pa.city.empty() || (pa.meta->apple & (AF_HIDDEN | AF_TRASHED | AF_SHARED))) continue;
      std::string key = pa.city + "|" + pa.country;
      auto it = byCity.find(key);
      if (it == byCity.end()) {
        PhotoCollection c;
        c.kind = PhotoCollection::Place;
        c.title = pa.city;
        c.sub = pa.country;
        it = byCity.emplace(key, static_cast<int>(M.collections.size())).first;
        M.collections.push_back(std::move(c));
      }
      M.collections[it->second].assets.push_back(i);
    }
    for (auto& kv : byCity) {
      PhotoCollection& c = M.collections[kv.second];
      finish(c);
      if (!c.assets.empty()) c.key = c.assets.back();
    }
  }

  // ---- album names on each photo, for search and details -------------------------------------------
  for (auto& pa : M.assets)
    for (int ci : pa.in) {
      const PhotoCollection& c = M.collections[ci];
      if (c.kind == PhotoCollection::Album || c.kind == PhotoCollection::SharedAlbum) pa.meta->albums.push_back(c.title);
    }

  int counts[8] = {};
  for (auto& c : M.collections) counts[c.kind]++;
  M.summary = fmt("%d items, %d faces, %zu people, %d moments, %d days, %d trips, %d memories, %d albums, %d folders, %d shared albums, "
                  "%d places, search %s, model %lld, %.2fs",
                  N, static_cast<int>(M.faces.size()), M.people.size(), counts[0], counts[1], counts[2], counts[3], counts[4], counts[5],
                  counts[6], counts[7], haveSearch ? "yes" : "no", static_cast<long long>(M.modelVersion), nowSec() - t0);
  return model;
}

}  // namespace cr
