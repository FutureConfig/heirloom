#include "source.h"

#include <PortableDevice.h>
#include <PortableDeviceApi.h>
#include <propvarutil.h>
#include <wrl/client.h>

#include <deque>
#include <unordered_map>

using Microsoft::WRL::ComPtr;

namespace cr {

MediaKind kindOf(const std::string& e) {
  static const char* photos[] = {"JPG", "JPEG", "HEIC", "HEIF", "PNG", "GIF", "DNG", "TIF", "TIFF", "WEBP", "BMP", "AVIF"};
  static const char* videos[] = {"MOV", "MP4", "M4V", "3GP", "AVI"};
  for (auto p : photos)
    if (e == p) return MediaKind::Photo;
  for (auto v : videos)
    if (e == v) return MediaKind::Video;
  if (e == "AAE") return MediaKind::Sidecar;
  return MediaKind::Other;
}

bool Source::copyTo(const SourceFile& f, const std::wstring& dest, const std::function<bool(int64_t)>& progress,
                    const std::string& ref) {
  Bytes b;
  if (!read(f, b, ref)) return false;
  if (progress && !progress(static_cast<int64_t>(b.size()))) return false;
  std::wstring part = dest + L".part";
  HANDLE h = CreateFileW(part.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h == INVALID_HANDLE_VALUE) return false;
  DWORD put = 0;
  bool ok = WriteFile(h, b.data(), static_cast<DWORD>(b.size()), &put, nullptr) && put == b.size();
  CloseHandle(h);
  if (!ok || !MoveFileExW(part.c_str(), dest.c_str(), MOVEFILE_REPLACE_EXISTING)) {
    DeleteFileW(part.c_str());
    return false;
  }
  return true;
}

// ---- folder ------------------------------------------------------------------------------
namespace {

class FolderSource : public Source {
 public:
  explicit FolderSource(std::wstring root) : root_(std::move(root)) {
    while (root_.size() > 3 && (root_.back() == L'\\' || root_.back() == L'/')) root_.pop_back();
    kind = Kind::Folder;
    id = "dir-" + hash16(lower(utf8(root_)));
    name = baseName(utf8(root_));
    if (name.empty()) name = utf8(root_);
  }
  bool enumerate(const Batch& batch, const std::atomic<bool>& cancel, std::string& error) override {
    if (!dirExists(root_)) { error = "The folder is not there any more."; return false; }
    std::vector<std::wstring> stack{root_};
    std::vector<SourceFile> out;
    while (!stack.empty() && !cancel) {
      std::wstring dir = stack.back();
      stack.pop_back();
      WIN32_FIND_DATAW fd;
      HANDLE h = FindFirstFileExW((dir + L"\\*").c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr,
                                  FIND_FIRST_EX_LARGE_FETCH);
      if (h == INVALID_HANDLE_VALUE) continue;
      std::vector<std::wstring> subs;
      do {
        if (fd.cFileName[0] == L'.') continue;
        std::wstring full = dir + L"\\" + fd.cFileName;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
          if (!(fd.dwFileAttributes & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM | FILE_ATTRIBUTE_REPARSE_POINT)))
            subs.push_back(full);
          continue;
        }
        std::string nm = utf8(fd.cFileName);
        if (kindOf(extOf(nm)) == MediaKind::Other) continue;
        SourceFile f;
        f.path = utf8(full);
        f.name = nm;
        f.size = (int64_t(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow;
        f.modified = wallFromFileTime(fd.ftLastWriteTime);
        out.push_back(std::move(f));
        if (out.size() >= 400) batch(std::move(out)), out.clear();
      } while (FindNextFileW(h, &fd));
      FindClose(h);
      // Pushed in ascending order so the last (usually newest) folder is listed first.
      std::sort(subs.begin(), subs.end());
      for (auto& s : subs) stack.push_back(s);
    }
    if (!out.empty()) batch(std::move(out));
    return !cancel;
  }
  bool read(const SourceFile& f, Bytes& out, const std::string& ref) override {
    return readFile(wide(ref.empty() ? f.path : ref), out);
  }
  bool copyTo(const SourceFile& f, const std::wstring& dest, const std::function<bool(int64_t)>& progress,
              const std::string& ref) override {
    std::wstring src = wide(ref.empty() ? f.path : ref), part = dest + L".part";
    struct Ctx { const std::function<bool(int64_t)>* p; } ctx{&progress};
    BOOL cancel = FALSE;
    auto cb = [](LARGE_INTEGER, LARGE_INTEGER done, LARGE_INTEGER, LARGE_INTEGER, DWORD, DWORD, HANDLE, HANDLE,
                 LPVOID data) -> DWORD {
      auto* c = static_cast<Ctx*>(data);
      return (*c->p && !(*c->p)(done.QuadPart)) ? PROGRESS_CANCEL : PROGRESS_CONTINUE;
    };
    if (!CopyFileExW(src.c_str(), part.c_str(), cb, &ctx, &cancel, 0)) {
      DeleteFileW(part.c_str());
      return false;
    }
    if (!MoveFileExW(part.c_str(), dest.c_str(), MOVEFILE_REPLACE_EXISTING)) {
      DeleteFileW(part.c_str());
      return false;
    }
    return true;
  }
  std::wstring localPath(const SourceFile& f) override { return wide(f.path); }
  bool alive() override { return dirExists(root_); }

 private:
  std::wstring root_;
};

}  // namespace

std::shared_ptr<Source> openFolder(const std::wstring& root) { return std::make_shared<FolderSource>(root); }

// ---- portable devices ----------------------------------------------------------------------
namespace {

std::string devString(IPortableDeviceManager* m, const wchar_t* id,
                      HRESULT (STDMETHODCALLTYPE IPortableDeviceManager::*fn)(LPCWSTR, WCHAR*, DWORD*)) {
  DWORD n = 0;
  if (FAILED((m->*fn)(id, nullptr, &n)) || !n) return {};
  std::wstring s(n, L'\0');
  if (FAILED((m->*fn)(id, s.data(), &n))) return {};
  while (!s.empty() && !s.back()) s.pop_back();
  return utf8(s);
}

std::string propString(IPortableDeviceValues* v, REFPROPERTYKEY k) {
  PWSTR s = nullptr;
  if (FAILED(v->GetStringValue(k, &s)) || !s) return {};
  std::string o = utf8(s);
  CoTaskMemFree(s);
  return o;
}

Wall propDate(IPortableDeviceValues* v, REFPROPERTYKEY k) {
  PROPVARIANT pv;
  PropVariantInit(&pv);
  Wall w = 0;
  if (SUCCEEDED(v->GetValue(k, &pv)) && pv.vt == VT_DATE) {
    SYSTEMTIME st;
    if (VariantTimeToSystemTime(pv.date, &st))
      w = wallFrom(st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);  // device local time
  }
  PropVariantClear(&pv);
  return w;
}

class DeviceSource : public Source {
 public:
  DeviceSource(ComPtr<IPortableDevice> dev, std::wstring pnp) : dev_(std::move(dev)), pnp_(std::move(pnp)) {
    kind = Kind::Device;
    dev_->Content(&content_);
    if (content_) {
      content_->Properties(&props_);
      content_->Transfer(&res_);
    }
  }
  ~DeviceSource() override {
    std::lock_guard<std::mutex> lk(mu_);
    if (dev_) dev_->Close();
  }

  bool enumerate(const Batch& batch, const std::atomic<bool>& cancel, std::string& error) override {
    std::lock_guard<std::mutex> lk(mu_);
    if (!content_ || !props_) { error = "The device did not open."; return false; }
    // Depth-first from the device object, newest folders first (iPhone folders sort by date).
    struct Dir { std::wstring id; std::string path; };
    std::vector<Dir> stack{{WPD_DEVICE_OBJECT_ID, ""}};
    std::vector<SourceFile> out;
    bool any = false;
    while (!stack.empty() && !cancel) {
      Dir d = stack.back();
      stack.pop_back();
      std::vector<std::wstring> kids;
      if (!children(d.id, kids)) continue;
      any = true;
      std::vector<Obj> objs;
      describe(kids, objs, cancel);
      std::vector<Dir> subs;
      for (auto& o : objs) {
        std::string p = d.path + "\\" + o.name;
        if (o.folder) {
          subs.push_back({o.id, p});
          dirs_[p] = o.id;
          continue;
        }
        if (kindOf(extOf(o.name)) == MediaKind::Other) continue;
        ids_[p] = o.id;
        SourceFile f;
        f.path = p;
        f.name = o.name;
        f.size = o.size;
        f.modified = o.modified;
        out.push_back(std::move(f));
      }
      if (!out.empty()) batch(std::move(out)), out.clear();
      std::sort(subs.begin(), subs.end(), [](const Dir& a, const Dir& b) { return a.path < b.path; });
      for (auto& s : subs) stack.push_back(s);
    }
    if (!any) { error = "The phone did not list any files. Is it unlocked, and did you tap Trust?"; return false; }
    return !cancel;
  }

  bool read(const SourceFile& f, Bytes& out, const std::string& ref) override {
    out.clear();
    return stream(ref.empty() ? f.path : ref, WPD_RESOURCE_DEFAULT, [&](const uint8_t* p, size_t n) {
      out.insert(out.end(), p, p + n);
      return true;
    }, f.size);
  }
  bool copyTo(const SourceFile& f, const std::wstring& dest, const std::function<bool(int64_t)>& progress,
              const std::string& ref) override {
    std::wstring part = dest + L".part";
    HANDLE h = CreateFileW(part.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    int64_t done = 0;
    bool ok = stream(ref.empty() ? f.path : ref, WPD_RESOURCE_DEFAULT, [&](const uint8_t* p, size_t n) {
      DWORD put = 0;
      if (!WriteFile(h, p, static_cast<DWORD>(n), &put, nullptr) || put != n) return false;
      done += static_cast<int64_t>(n);
      return !progress || progress(done);
    }, 0);
    CloseHandle(h);
    if (!ok || !MoveFileExW(part.c_str(), dest.c_str(), MOVEFILE_REPLACE_EXISTING)) {
      DeleteFileW(part.c_str());
      return false;
    }
    return true;
  }
  bool quickThumb(const SourceFile& f, Bytes& out) override {
    out.clear();
    bool ok = stream(f.path, WPD_RESOURCE_THUMBNAIL, [&](const uint8_t* p, size_t n) {
      out.insert(out.end(), p, p + n);
      return true;
    }, 0);
    return ok && !out.empty();
  }
  bool alive() override {
    std::lock_guard<std::mutex> lk(mu_);
    if (!props_) return false;
    ComPtr<IPortableDeviceValues> v;
    return SUCCEEDED(props_->GetValues(WPD_DEVICE_OBJECT_ID, nullptr, &v));
  }

  std::string serial() {
    std::lock_guard<std::mutex> lk(mu_);
    ComPtr<IPortableDeviceValues> v;
    if (!props_ || FAILED(props_->GetValues(WPD_DEVICE_OBJECT_ID, nullptr, &v))) return {};
    return propString(v.Get(), WPD_DEVICE_SERIAL_NUMBER);
  }

 private:
  struct Obj {
    std::wstring id;
    std::string name;
    bool folder = false;
    int64_t size = 0;
    Wall modified = 0;
  };

  bool children(const std::wstring& parent, std::vector<std::wstring>& out) {
    ComPtr<IEnumPortableDeviceObjectIDs> en;
    if (FAILED(content_->EnumObjects(0, parent.c_str(), nullptr, &en))) return false;
    for (;;) {
      PWSTR ids[128] = {};
      DWORD got = 0;
      HRESULT hr = en->Next(128, ids, &got);
      for (DWORD i = 0; i < got; i++) {
        out.emplace_back(ids[i]);
        CoTaskMemFree(ids[i]);
      }
      if (hr != S_OK || !got) break;
    }
    return true;
  }

  ComPtr<IPortableDeviceKeyCollection> keys() {
    ComPtr<IPortableDeviceKeyCollection> k;
    if (FAILED(CoCreateInstance(CLSID_PortableDeviceKeyCollection, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&k))))
      return nullptr;
    k->Add(WPD_OBJECT_NAME);
    k->Add(WPD_OBJECT_ORIGINAL_FILE_NAME);
    k->Add(WPD_OBJECT_CONTENT_TYPE);
    k->Add(WPD_OBJECT_SIZE);
    k->Add(WPD_OBJECT_DATE_MODIFIED);
    k->Add(WPD_OBJECT_DATE_CREATED);
    return k;
  }

  static Obj objFrom(const std::wstring& id, IPortableDeviceValues* v) {
    Obj o;
    o.id = id;
    o.name = propString(v, WPD_OBJECT_ORIGINAL_FILE_NAME);
    if (o.name.empty()) o.name = propString(v, WPD_OBJECT_NAME);
    GUID ct{};
    if (SUCCEEDED(v->GetGuidValue(WPD_OBJECT_CONTENT_TYPE, &ct)))
      o.folder = ct == WPD_CONTENT_TYPE_FOLDER || ct == WPD_CONTENT_TYPE_FUNCTIONAL_OBJECT;
    ULONGLONG sz = 0;
    if (SUCCEEDED(v->GetUnsignedLargeIntegerValue(WPD_OBJECT_SIZE, &sz))) o.size = static_cast<int64_t>(sz);
    o.modified = propDate(v, WPD_OBJECT_DATE_MODIFIED);
    if (!o.modified) o.modified = propDate(v, WPD_OBJECT_DATE_CREATED);
    return o;
  }

  // Bulk property reads when the driver supports them (one round trip per folder);
  // otherwise one object at a time.
  class BulkCallback : public IPortableDevicePropertiesBulkCallback {
   public:
    std::vector<std::pair<std::wstring, ComPtr<IPortableDeviceValues>>> results;
    HANDLE done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HRESULT status = S_OK;
    ~BulkCallback() { CloseHandle(done); }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID r, void** p) override {
      if (r == IID_IUnknown || r == __uuidof(IPortableDevicePropertiesBulkCallback)) {
        *p = this;
        AddRef();
        return S_OK;
      }
      *p = nullptr;
      return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
    ULONG STDMETHODCALLTYPE Release() override {
      ULONG r = --refs_;
      if (!r) delete this;
      return r;
    }
    HRESULT STDMETHODCALLTYPE OnStart(REFGUID) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnProgress(REFGUID, IPortableDeviceValuesCollection* vals) override {
      DWORD n = 0;
      if (vals) vals->GetCount(&n);
      for (DWORD i = 0; i < n; i++) {
        ComPtr<IPortableDeviceValues> v;
        if (FAILED(vals->GetAt(i, &v))) continue;
        PWSTR id = nullptr;
        if (SUCCEEDED(v->GetStringValue(WPD_OBJECT_ID, &id)) && id) {
          results.emplace_back(id, v);
          CoTaskMemFree(id);
        }
      }
      return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnEnd(REFGUID, HRESULT hr) override {
      status = hr;
      SetEvent(done);
      return S_OK;
    }

   private:
    std::atomic<ULONG> refs_{1};
  };

  void describe(const std::vector<std::wstring>& ids, std::vector<Obj>& out, const std::atomic<bool>& cancel) {
    auto k = keys();
    if (!k) return;
    if (bulkOk_ && ids.size() > 4) {
      ComPtr<IPortableDevicePropertiesBulk> bulk;
      ComPtr<IPortableDevicePropVariantCollection> list;
      if (SUCCEEDED(props_.As(&bulk)) &&
          SUCCEEDED(CoCreateInstance(CLSID_PortableDevicePropVariantCollection, nullptr, CLSCTX_INPROC_SERVER,
                                     IID_PPV_ARGS(&list)))) {
        for (auto& id : ids) {
          PROPVARIANT pv;
          InitPropVariantFromString(id.c_str(), &pv);
          list->Add(&pv);
          PropVariantClear(&pv);
        }
        auto* cb = new BulkCallback();
        GUID ctx{};
        HRESULT hr = bulk->QueueGetValuesByObjectList(list.Get(), k.Get(), cb, &ctx);
        if (SUCCEEDED(hr)) hr = bulk->Start(ctx);
        if (SUCCEEDED(hr)) {
          while (WaitForSingleObject(cb->done, 200) == WAIT_TIMEOUT)
            if (cancel) { bulk->Cancel(ctx); WaitForSingleObject(cb->done, 2000); break; }
        }
        bool good = SUCCEEDED(hr) && SUCCEEDED(cb->status) && cb->results.size() == ids.size();
        if (good) {
          for (auto& r : cb->results) out.push_back(objFrom(r.first, r.second.Get()));
          cb->Release();
          return;
        }
        logLine("device: bulk properties unavailable (hr=0x%08lx, %zu of %zu); reading one at a time",
                static_cast<unsigned long>(FAILED(hr) ? hr : cb->status), cb->results.size(), ids.size());
        cb->Release();
        bulkOk_ = false;
      } else {
        bulkOk_ = false;
      }
    }
    for (auto& id : ids) {
      if (cancel) return;
      ComPtr<IPortableDeviceValues> v;
      if (FAILED(props_->GetValues(id.c_str(), k.Get(), &v))) continue;
      out.push_back(objFrom(id, v.Get()));
    }
  }

  // Path to object id, walking from the top when the listing has not reached it yet.
  bool resolve(const std::string& path, std::wstring& id) {
    auto it = ids_.find(path);
    if (it != ids_.end()) { id = it->second; return true; }
    std::wstring cur = WPD_DEVICE_OBJECT_ID;
    std::string sofar;
    auto parts = split(path, '\\');
    auto k = keys();
    for (size_t i = 0; i < parts.size(); i++) {
      if (parts[i].empty()) continue;
      sofar += "\\" + parts[i];
      bool last = i + 1 == parts.size();
      auto d = dirs_.find(sofar);
      if (!last && d != dirs_.end()) { cur = d->second; continue; }
      std::vector<std::wstring> kids;
      if (!children(cur, kids)) return false;
      std::vector<Obj> objs;
      std::atomic<bool> never{false};
      describe(kids, objs, never);
      bool found = false;
      for (auto& o : objs) {
        std::string p = sofar.substr(0, sofar.size() - parts[i].size()) + o.name;
        if (o.folder) dirs_[p] = o.id; else ids_[p] = o.id;
        if (iequals(o.name, parts[i])) { cur = o.id; found = true; }
      }
      if (!found) return false;
    }
    id = cur;
    return true;
  }

  bool stream(const std::string& path, REFPROPERTYKEY resource, const std::function<bool(const uint8_t*, size_t)>& sink,
              int64_t expect) {
    std::lock_guard<std::mutex> lk(mu_);
    if (!res_) return false;
    std::wstring id;
    if (!resolve(path, id)) return false;
    DWORD optimal = 0;
    ComPtr<IStream> s;
    if (FAILED(res_->GetStream(id.c_str(), resource, STGM_READ, &optimal, &s))) return false;
    std::vector<uint8_t> buf(std::clamp<DWORD>(optimal, 64 * 1024, 4 * 1024 * 1024));
    int64_t total = 0;
    for (;;) {
      ULONG got = 0;
      HRESULT hr = s->Read(buf.data(), static_cast<ULONG>(buf.size()), &got);
      if (got) {
        if (!sink(buf.data(), got)) return false;
        total += got;
      }
      if (FAILED(hr)) return false;
      if (!got || hr == S_FALSE) break;
    }
    return expect <= 0 || total == expect;
  }

  std::mutex mu_;
  ComPtr<IPortableDevice> dev_;
  ComPtr<IPortableDeviceContent> content_;
  ComPtr<IPortableDeviceProperties> props_;
  ComPtr<IPortableDeviceResources> res_;
  std::wstring pnp_;
  std::unordered_map<std::string, std::wstring> ids_, dirs_;
  bool bulkOk_ = true;
};

}  // namespace

std::vector<DeviceInfo> listDevices() {
  std::vector<DeviceInfo> out;
  ComPtr<IPortableDeviceManager> m;
  if (FAILED(CoCreateInstance(CLSID_PortableDeviceManager, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&m))))
    return out;
  m->RefreshDeviceList();
  DWORD n = 0;
  if (FAILED(m->GetDevices(nullptr, &n)) || !n) return out;
  std::vector<PWSTR> ids(n);
  if (FAILED(m->GetDevices(ids.data(), &n))) return out;
  for (DWORD i = 0; i < n; i++) {
    DeviceInfo d;
    d.pnpId = ids[i];
    d.name = devString(m.Get(), ids[i], &IPortableDeviceManager::GetDeviceFriendlyName);
    if (d.name.empty()) d.name = devString(m.Get(), ids[i], &IPortableDeviceManager::GetDeviceDescription);
    d.manufacturer = devString(m.Get(), ids[i], &IPortableDeviceManager::GetDeviceManufacturer);
    d.apple = icontains(d.manufacturer, "apple") || icontains(d.name, "iphone") || icontains(d.name, "ipad");
    CoTaskMemFree(ids[i]);
    out.push_back(std::move(d));
  }
  std::stable_sort(out.begin(), out.end(), [](const DeviceInfo& a, const DeviceInfo& b) { return a.apple > b.apple; });
  return out;
}

std::shared_ptr<Source> openDevice(const DeviceInfo& d, std::string& error) {
  ComPtr<IPortableDevice> dev;
  if (FAILED(CoCreateInstance(CLSID_PortableDeviceFTM, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dev)))) {
    error = "Windows Portable Devices is not available.";
    return nullptr;
  }
  ComPtr<IPortableDeviceValues> client;
  CoCreateInstance(CLSID_PortableDeviceValues, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&client));
  if (client) {
    client->SetStringValue(WPD_CLIENT_NAME, L"Camera Roll");
    client->SetUnsignedIntegerValue(WPD_CLIENT_MAJOR_VERSION, 1);
    client->SetUnsignedIntegerValue(WPD_CLIENT_MINOR_VERSION, 0);
    client->SetUnsignedIntegerValue(WPD_CLIENT_REVISION, 0);
    client->SetUnsignedIntegerValue(WPD_CLIENT_DESIRED_ACCESS, GENERIC_READ);
    client->SetUnsignedIntegerValue(WPD_CLIENT_SECURITY_QUALITY_OF_SERVICE, SECURITY_IMPERSONATION);
  }
  HRESULT hr = dev->Open(d.pnpId.c_str(), client.Get());
  if (FAILED(hr)) {
    error = fmt("Could not open %s (0x%08lx). Unlock the phone and tap Trust.", d.name.c_str(),
                static_cast<unsigned long>(hr));
    return nullptr;
  }
  auto s = std::make_shared<DeviceSource>(dev, d.pnpId);
  std::string serial = s->serial();
  s->name = d.name.empty() ? "Device" : d.name;
  s->id = "dev-" + hash16(serial.empty() ? (d.name.empty() ? utf8(d.pnpId) : d.name) : serial);
  return s;
}

}  // namespace cr
