// crprobe: checks the native core against a real device or folder without any UI.
//   crprobe devices                 list portable devices
//   crprobe list [n]                list the first Apple device, time it, print n files
//   crprobe meta <file>             parse a local file's metadata and print every tag
//   crprobe compare <n>             read n device photos, compare metadata with the .NET index
//   crprobe thumb <file> <out.jpg>  decode a local file to a 420px thumbnail
//   crprobe export <folder> <dest>  open a folder as a library and export all of it (dated names, by month)
#include "../src/exporter.h"
#include "../src/image.h"
#include "../src/library.h"
#include "../src/mac.h"
#include "../src/meta.h"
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
