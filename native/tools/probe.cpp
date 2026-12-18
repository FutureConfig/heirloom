// crprobe: checks the native core against a real device or folder without any UI.
//   crprobe devices                 list portable devices
//   crprobe list [n]                list the first Apple device, time it, print n files
//   crprobe meta <file>             parse a local file's metadata and print every tag
//   crprobe compare <n>             read n device photos, compare metadata with the .NET index
//   crprobe thumb <file> <out.jpg>  decode a local file to a 420px thumbnail
//   crprobe export <folder> <dest>  open a folder as a library and export all of it (dated names, by month)
#include "../src/exporter.h"
#include "../src/image.h"
#include <map>
#include "../src/ios.h"
#include "../src/photos.h"
#include "../src/library.h"
#include "../src/mac.h"
#include "../src/meta.h"
#include "../src/plist.h"
#include "../src/sqlite.h"
#include "../src/source.h"

#include <cstdio>

using namespace cr;

static void printMeta(const MetaResult& r) {
  const Meta& m = r.meta;
  printf("taken=%s  %dx%d  orient=%d\n", isoText(m.taken).c_str(), m.width, m.height, r.orientation);
  printf("make=%s model=%s lens=%s sw=%s\n", m.make.c_str(), m.model.c_str(), m.lens.c_str(), m.software.c_str());
  printf("f=%.1f exp=%s iso=%d focal=%.1f\n", m.fnumber, m.exposure.c_str(), m.iso, m.focal);
  if (m.hasLocation) printf("gps=%.6f,%.6f alt=%.1f\n", m.lat, m.lon, m.altitude);
  printf("dur=%.2f caption=%s kw=%s uc=%s cid=%s burst=%s pano=%d\n", m.duration, m.caption.c_str(),
         m.keywords.c_str(), m.userComment.c_str(), m.contentId.c_str(), m.burstId.c_str(), m.panorama);
}

int wmain(int argc, wchar_t** argv) {
  if (askpassMain()) return 0;
  ComInit com;
  SetConsoleOutputCP(CP_UTF8);
  std::string cmd = argc > 1 ? utf8(argv[1]) : "devices";
  if (cmd == "devices") {
    for (auto& d : listDevices()) printf("%s | %s | apple=%d | %ls\n", d.name.c_str(), d.manufacturer.c_str(), d.apple, d.pnpId.c_str());
    return 0;
  }
  if (cmd == "meta" && argc > 2) {
    FileSource fs(argv[2]);
    double t = nowSec();
    MetaResult r = readMeta(fs, extOf(utf8(argv[2])), true);
    printf("parsed in %.1f ms\n", (nowSec() - t) * 1000);
    printMeta(r);
    for (auto& tg : r.tags) printf("  [%s] %s = %s\n", tg.group.c_str(), tg.name.c_str(), tg.value.c_str());
    return 0;
  }
  if (cmd == "thumb" && argc > 3) {
    FileSource fs(argv[2]);
    std::string ext = extOf(utf8(argv[2]));
    MetaResult r = readMeta(fs, ext, false);
    Pixels p;
    DecodeOpts o;
    o.shortEdge = 420;
    o.orientation = needsExifRotation(ext) ? r.orientation : 1;
    double t = nowSec();
    if (!decodeImageFile(argv[2], o, p)) { printf("decode failed\n"); return 1; }
    Bytes j;
    encodeJpeg(p, 0.84f, j);
    writeFileAtomic(argv[3], j.data(), j.size());
    printf("%dx%d in %.1f ms, %zu bytes\n", p.w, p.h, (nowSec() - t) * 1000, j.size());
    return 0;
  }
  if (cmd == "list" || cmd == "compare") {
    int n = argc > 2 ? _wtoi(argv[2]) : 10;
    auto devs = listDevices();
    if (devs.empty() || !devs[0].apple) { printf("no Apple device\n"); return 1; }
    std::string err;
    double t0 = nowSec();
    auto src = openDevice(devs[0], err);
    if (!src) { printf("open failed: %s\n", err.c_str()); return 1; }
    printf("opened %s id=%s in %.2fs\n", src->name.c_str(), src->id.c_str(), nowSec() - t0);
    std::vector<SourceFile> all;
    std::atomic<bool> cancel{false};
    t0 = nowSec();
    double first = 0;
    bool ok = src->enumerate([&](std::vector<SourceFile>&& b) {
      if (all.empty()) first = nowSec() - t0;
      for (auto& f : b) all.push_back(std::move(f));
    }, cancel, err);
    double took = nowSec() - t0;
    printf("listed %zu files in %.1fs (first batch after %.2fs) ok=%d %s\n", all.size(), took, first, ok, err.c_str());
    if (cmd == "list") {
      for (int i = 0; i < n && i < static_cast<int>(all.size()); i++)
        printf("  %s  %lld  %s\n", all[i].path.c_str(), static_cast<long long>(all[i].size), isoText(all[i].modified).c_str());
      return 0;
    }
    // compare with the .NET build's index
    std::string idx;
    readFile(appDir() + L"\\" + wide(src->id) + L"\\index.json", idx);
    Json j = parseJson(idx);
    printf("index has %zu entries\n", j.a.size());
    int done = 0, same = 0;
    for (auto& e : j.a) {
      if (done >= n) break;
      const Json& m = e["Meta"];
      if (m.isNull() || !m["Complete"].boolean()) continue;
      std::string path = e["Path"].str();
      if (kindOf(extOf(path)) != MediaKind::Photo) continue;
      SourceFile f;
      f.path = path;
      f.name = e["Name"].str();
      f.size = e["Size"].i64();
      Bytes b;
      double t = nowSec();
      if (!src->read(f, b)) { printf("read failed: %s\n", path.c_str()); continue; }
      double tr = nowSec() - t;
      MemSource ms(b.data(), b.size());
      t = nowSec();
      MetaResult r = readMeta(ms, extOf(path), false);
      double tm = nowSec() - t;
      done++;
      bool match = isoText(r.meta.taken) == m["Taken"].str() && r.meta.width == m["Width"].i64() &&
                   r.meta.height == m["Height"].i64() && r.meta.model == m["Model"].str("") &&
                   r.meta.lens == m["Lens"].str("") && (r.meta.hasLocation == !m["Latitude"].isNull());
      same += match;
      printf("%s %s read %.2fs (%s) meta %.1fms  %s %dx%d %s | net: %s %lldx%lld %s\n", match ? "OK  " : "DIFF",
             f.name.c_str(), tr, bytesText(f.size).c_str(), tm * 1000, isoText(r.meta.taken).c_str(), r.meta.width,
             r.meta.height, r.meta.lens.c_str(), m["Taken"].str().c_str(), static_cast<long long>(m["Width"].i64()),
             static_cast<long long>(m["Height"].i64()), m["Lens"].str().c_str());
      if (!match) printMeta(r);
    }
    printf("%d of %d match\n", same, done);
    return 0;
  }
  if (cmd == "macs") {
    for (auto& h : discoverMacs(argc > 2 ? _wtoi(argv[2]) : 3000))
      printf("%s | %s:%d | %s | model=%s ssh=%d\n", h.name.c_str(), h.host.c_str(), h.port, h.address.c_str(), h.model.c_str(), h.sshSeen);
    return 0;
  }
  if (cmd == "check" && argc > 3) {
    MacHost h;
    h.host = utf8(argv[2]);
    h.user = utf8(argv[3]);
    std::string detail, lib;
    MacCheck c = checkMac(h, detail, &lib);
    printf("result=%d detail=%s lib=%s\n", static_cast<int>(c), detail.c_str(), lib.c_str());
    return 0;
  }
  if (cmd == "keytest" && argc > 3) {
    // Exercises the askpass hand-off with a deliberately wrong password.
    MacHost h;
    h.host = utf8(argv[2]);
    h.user = utf8(argv[3]);
    std::string err;
    bool ok = installKey(h, L"not-the-password", err);
    printf("ok=%d err=%s\n", ok, err.c_str());
    return 0;
  }
  if (cmd == "maclist" && argc > 3) {
    MacHost h;
    h.host = utf8(argv[2]);
    h.user = utf8(argv[3]);
    if (argc > 4) h.address = utf8(argv[4]);
    auto src = openMac(h);
    std::atomic<bool> cancel{false};
    std::string err;
    size_t n = 0, live = 0, withThumb = 0, albums = 0, people = 0;
    double t0 = nowSec();
    bool ok = src->enumerate([&](std::vector<SourceFile>&& b) {
      for (auto& f : b) {
        n++;
        if (kindOf(extOf(f.name)) == MediaKind::Video && !f.meta) live++;
        if (!f.thumbRef.empty()) withThumb++;
        if (f.meta && !f.meta->albums.empty()) albums++;
        if (f.meta && !f.meta->people.empty()) people++;
        if (n <= 5) printf("  %s | %s | %lld | %s | thumb=%s render=%s\n", f.path.c_str(), f.name.c_str(),
                           static_cast<long long>(f.size), f.meta ? isoText(f.meta->taken).c_str() : "-",
                           f.thumbRef.c_str(), f.renderRef.c_str());
      }
    }, cancel, err);
    printf("ok=%d files=%zu live=%zu thumbs=%zu inAlbums=%zu withPeople=%zu in %.1fs err=%s\n", ok, n, live, withThumb,
           albums, people, nowSec() - t0, err.c_str());
    return 0;
  }
  if (cmd == "photos" && argc > 2) {
    std::string err;
    double t0 = nowSec();
    auto m = loadPhotos(argv[2], err, argc > 3 ? std::wstring(argv[3]) : std::wstring());
    if (!m) { printf("failed: %s\n", err.c_str()); return 1; }
    printf("%s (%.2fs)\n", m->summary.c_str(), nowSec() - t0);
    int place = 0, words = 0, people = 0, faces = 0, moment = 0, day = 0, trip = 0, in = 0;
    size_t wordBytes = 0;
    std::map<uint32_t, int> bits;
    for (auto& a : m->assets) {
      place += !a.meta->place.empty();
      words += !a.meta->words.empty();
      wordBytes += a.meta->words.size();
      people += !a.people.empty();
      faces += !a.faces.empty();
      moment += a.moment >= 0;
      day += a.day >= 0;
      trip += a.trip >= 0;
      in += !a.in.empty();
      for (int b = 0; b < 31; b++)
        if (a.meta->apple & (1u << b)) bits[b]++;
    }
    printf("with place %d, words %d (%zu KB), people %d, faces %d, moment %d, day %d, trip %d, in collections %d\n", place, words,
           wordBytes / 1024, people, faces, moment, day, trip, in);
    for (auto& b : bits) printf("bit %u: %d\n", b.first, b.second);
    int named = 0, pets = 0, keyed = 0;
    for (auto& p : m->people) { named += !p.name.empty(); pets += p.kind != 0; keyed += p.keyFace >= 0; }
    printf("people shown %zu: named %d, pets %d, with key face %d\n", m->people.size(), named, pets, keyed);
    int bad = 0;
    for (auto& f : m->faces)
      if (f.x < -0.05f || f.y < -0.05f || f.x + f.w > 1.05f || f.y + f.h > 1.05f) bad++;
    printf("faces outside the frame: %d of %zu\n", bad, m->faces.size());
    return 0;
  }
  if (cmd == "faces" && argc > 3) {
    // Predicted face boxes for photos with people, for checking against a face detector.
    std::string err;
    auto m = loadPhotos(argv[2], err, argc > 3 ? std::wstring(argv[3]) : std::wstring());
    if (!m) return 1;
    int n = _wtoi(argv[3]), shown = 0;
    for (size_t i = 0; i < m->assets.size() && shown < n; i += 7) {
      auto& a = m->assets[i];
      if (a.faces.empty() || a.kind != 0 || (a.meta->apple & AF_SHARED)) continue;
      bool human = false;
      for (int fi : a.faces) human |= !m->faces[fi].pet;
      if (!human) continue;
      printf("/PhotoData/Thumbnails/V2/%s/%s/5005.JPG", a.dir.c_str(), a.file.c_str());
      for (int fi : a.faces) {
        auto& f = m->faces[fi];
        if (!f.pet) printf(" %.4f,%.4f,%.4f,%.4f", f.x, f.y, f.w, f.h);
      }
      printf("\n");
      shown++;
    }
    return 0;
  }
  if ((cmd == "iosls" || cmd == "iosget") && argc > 2) {
    std::string err;
    auto devs = iosDevices(&err);
    if (devs.empty()) { printf("no phone: %s\n", err.c_str()); return 1; }
    IosSession s;
    if (!s.open(devs[0], err)) { printf("open failed: %s\n", err.c_str()); return 1; }
    auto afc = s.afc(err);
    if (!afc) { printf("afc failed: %s\n", err.c_str()); return 1; }
    std::string path = utf8(argv[2]);
    if (cmd == "iosget") {
      std::string data;
      bool ok = afc->read(path, [&](const char* p, size_t n) { data.append(p, n); return true; });
      printf("ok=%d %zu bytes %s\n", ok, data.size(), afc->lastError().c_str());
      if (ok && argc > 3) writeFileAtomic(argv[3], data);
      return ok ? 0 : 1;
    }
    int depth = argc > 3 ? _wtoi(argv[3]) : 1;
    std::function<void(const std::string&, int)> walk = [&](const std::string& dir, int d) {
      std::vector<std::string> names;
      if (!afc->list(dir, names)) { printf("%s: %s\n", dir.c_str(), afc->lastError().c_str()); return; }
      std::sort(names.begin(), names.end());
      int shown = 0;
      for (auto& n : names) {
        std::string full = dir == "/" ? "/" + n : dir + "/" + n;
        AfcInfo inf;
        afc->info(full, inf);
        if (shown++ < 12 || inf.dir) printf("%*s%s%s %lld\n", (depth - d) * 2, "", n.c_str(), inf.dir ? "/" : "", static_cast<long long>(inf.size));
        if (inf.dir && d > 1 && shown <= 6) walk(full, d - 1);
      }
      if (shown > 12) printf("%*s... %d entries\n", (depth - d) * 2, "", shown);
    };
    walk(path, depth);
    return 0;
  }
  if (cmd == "iphone") {
    // Opens the phone the way the app does and lists it twice (the second run uses the cache).
    std::string err;
    auto devs = iosDevices(&err);
    if (devs.empty()) { printf("no phone: %s\n", err.c_str()); return 1; }
    for (int run = 0; run < 2; run++) {
      double t0 = nowSec();
      auto src = openIphone(devs[0], err);
      if (!src) { printf("open failed: %s\n", err.c_str()); return 1; }
      std::atomic<bool> cancel{false};
      size_t n = 0, thumbs = 0, renders = 0, live = 0;
      bool ok = src->enumerate([&](std::vector<SourceFile>&& b) {
        for (auto& f : b) { n++; thumbs += !f.thumbRef.empty(); renders += !f.renderRef.empty(); live += f.asset < 0; }
      }, cancel, err);
      printf("run %d: ok=%d %zu files (%zu renders, %zu live videos) in %.1fs %s\n", run, ok, n, renders, live, nowSec() - t0, err.c_str());
      auto m = src->photos();
      if (m) printf("  %s\n", m->summary.c_str());
    }
    return 0;
  }
  if (cmd == "ios") {
    std::string err;
    auto devs = iosDevices(&err);
    printf("service=%d devices=%zu %s\n", iosServiceRunning(), devs.size(), err.c_str());
    for (auto& d : devs) {
      printf("udid=%s mux=%d %s\n", d.udid.c_str(), d.muxId, d.connection.c_str());
      IosSession s;
      double t0 = nowSec();
      if (!s.open(d, err)) { printf("open failed: %s\n", err.c_str()); continue; }
      printf("opened in %.2fs: %s %s iOS %s\n", nowSec() - t0, s.device().name.c_str(), s.device().productType.c_str(),
             s.device().iosVersion.c_str());
      auto afc = s.afc(err);
      if (!afc) { printf("afc failed: %s\n", err.c_str()); continue; }
      for (const char* dir : {"/", "/PhotoData", "/DCIM"}) {
        std::vector<std::string> names;
        if (!afc->list(dir, names)) { printf("list %s failed: %s\n", dir, afc->lastError().c_str()); continue; }
        printf("%s:", dir);
        for (auto& n : names) printf(" %s", n.c_str());
        printf("\n");
      }
      for (const char* f : {"/PhotoData/Photos.sqlite", "/PhotoData/Photos.sqlite-wal", "/PhotoData/Photos.sqlite-shm"}) {
        AfcInfo inf;
        if (afc->info(f, inf)) printf("%s size=%lld\n", f, static_cast<long long>(inf.size));
        else printf("%s: %s\n", f, afc->lastError().c_str());
      }
      if (argc > 2) {
        std::wstring outDir = argv[2];
        for (const char* f : {"Photos.sqlite", "Photos.sqlite-wal"}) {
          std::string data;
          t0 = nowSec();
          bool ok = afc->read(std::string("/PhotoData/") + f, [&](const char* p, size_t n) { data.append(p, n); return true; });
          printf("read %s: ok=%d %zu bytes in %.2fs (%s)\n", f, ok, data.size(), nowSec() - t0, afc->lastError().c_str());
          if (ok) writeFileAtomic(outDir + L"\\" + wide(f), data);
        }
      }
    }
    return 0;
  }
  if (cmd == "plist" && argc > 2) {
    std::string t;
    Plist p;
    if (!readFile(argv[2], t) || !parsePlist(t, p)) { printf("could not parse\n"); return 1; }
    if (p.has("$archiver")) p = unarchive(p);
    printf("%s", toXmlPlist(p).c_str());
    return 0;
  }
  if (cmd == "sql" && argc > 3) {
    Db db;
    if (!db.open(argv[2])) { printf("open failed: %s\n", db.error().c_str()); return 1; }
    Stmt s = db.prepare(utf8(argv[3]));
    if (!s.ok()) { printf("prepare failed: %s\n", db.error().c_str()); return 1; }
    int rows = 0;
    while (s.step() && rows++ < 200) {
      for (int c = 0; c < s.cols(); c++) printf("%s%s", c ? " | " : "", s.text(c).c_str());
      printf("\n");
    }
    return 0;
  }
  if (cmd == "export" && argc > 3) {
    Library lib(openFolder(argv[2]));
    lib.refresh();
    Events ev;
    double t0 = nowSec();
    while ((lib.listing || !lib.listedOnce) && nowSec() - t0 < 60) { lib.pump(ev); Sleep(50); }
    for (int i = 0; i < 40; i++) { lib.pump(ev); Sleep(50); }
    printf("listed %zu files, %zu shown\n", lib.items.size(), lib.shown.size());
    ExportOptions o;
    o.dest = argv[3];
    o.naming = 1;
    o.layout = 2;
    o.companions = true;
    auto list = exportList(lib.shown, o);
    printf("export list: %zu files\n", list.size());
    auto st = std::make_shared<ExportState>();
    startExport(lib.source, list, o, st);
    while (!st->finished) Sleep(50);
    printf("copied=%d skipped=%d failed=%d\n", st->copied, st->skipped, st->failed);
    for (auto& e : st->errors) printf("  %s\n", e.c_str());
    return 0;
  }
  printf("unknown command\n");
  return 1;
}
