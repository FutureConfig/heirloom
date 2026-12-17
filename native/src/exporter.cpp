#include "exporter.h"

#include <thread>

namespace cr {

std::vector<ExportItem> exportList(const std::vector<Item*>& items, const ExportOptions& o) {
  std::vector<ExportItem> out;
  for (Item* i : items) {
    Wall when = i->taken ? i->taken : i->f.modified;
    out.push_back({i->f, when});
    if (o.companions) {
      if (i->live) {
        SourceFile f = i->live->f;
        // A Mac keeps the motion half under an internal name: give it the photo's.
        if (!i->live->f.group.empty()) f.name = stemOf(i->f.name) + "." + extOf(f.name);
        out.push_back({f, when});
      }
      if (i->aae) out.push_back({i->aae->f, when});
    }
  }
  return out;
}

static std::wstring sanitize(std::string name) {
  for (auto& c : name)
    if (c == '<' || c == '>' || c == ':' || c == '"' || c == '/' || c == '\\' || c == '|' || c == '?' || c == '*')
      c = '_';
  return wide(name);
}

void startExport(std::shared_ptr<Source> src, std::vector<ExportItem> list, ExportOptions o,
                 std::shared_ptr<ExportState> st) {
  st->total = static_cast<int>(list.size());
  for (auto& e : list) st->fileBytes += e.f.size;
  std::thread([src, list = std::move(list), o, st] {
    nameThread(L"export");
    ComInit com;
    for (auto& e : list) {
      if (st->cancel) break;
      {
        std::lock_guard<std::mutex> lk(st->mu);
        st->current = e.f.name;
      }
      Wall when = e.when ? e.when : e.f.modified;
      std::wstring folder = o.dest;
      if (when && o.layout >= 1) {
        Civil c = civil(when);
        folder = joinPath(folder, std::to_wstring(c.y));
        if (o.layout == 2) folder = joinPath(folder, wide(fmt("%04d-%02d", c.y, c.mo)));
      }
      makeDirs(folder);
      std::string name = e.f.name;
      if (o.naming == 1 && when) {
        Civil c = civil(when);
        name = fmt("%04d-%02d-%02d %02d.%02d.%02d ", c.y, c.mo, c.d, c.h, c.mi, c.s) + name;
      }
      std::wstring dest = joinPath(folder, sanitize(name));
      bool skip = false;
      // Same name and size: already exported. Same name, other size: a different file (iPhone
      // numbers repeat), so keep both.
      for (int n = 2; fileExists(dest); n++) {
        if (fileSize(dest) == e.f.size) { skip = true; break; }
        std::wstring stem = wide(stemOf(name)), ext = wide(extOf(name));
        dest = joinPath(folder, sanitize(utf8(stem) + fmt(" (%d)", n) + (ext.empty() ? "" : "." + lower(utf8(ext)))));
      }
      if (skip) {
        std::lock_guard<std::mutex> lk(st->mu);
        st->skipped++;
        st->bytes += e.f.size;
      } else {
        int64_t base = st->bytes;
        bool ok = src->copyTo(e.f, dest, [&](int64_t done) {
          st->bytes = base + done;
          return !st->cancel.load();
        });
        if (ok && when) {
          FILETIME ft = fileTimeFromWall(when);
          HANDLE h = CreateFileW(dest.c_str(), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
          if (h != INVALID_HANDLE_VALUE) {
            SetFileTime(h, &ft, nullptr, &ft);
            CloseHandle(h);
          }
        }
        std::lock_guard<std::mutex> lk(st->mu);
        st->bytes = base + e.f.size;
        if (ok) st->copied++;
        else if (!st->cancel) {
          st->failed++;
          if (st->errors.size() < 20) st->errors.push_back(e.f.name);
        }
      }
      st->done++;
    }
    st->finished = true;
    if (g_libraryWake) g_libraryWake();
  }).detach();
}

}  // namespace cr
