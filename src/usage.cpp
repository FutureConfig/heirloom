// What people do with Heirloom: see usage.h.
#include "usage.h"

#include <windows.h>
#include <winioctl.h>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cwctype>
#include <iterator>
#include <map>

namespace usage {
namespace {

int g_tally[static_cast<int>(Tally::Count)];
double g_spent[static_cast<int>(Page::Count)];
std::map<std::string, int> g_sent;

const char* const kTally[] = {"photos_viewed", "videos_played", "live_photos_played", "collections_opened", "searches",
                              "searches_empty", "exports",      "files_exported",     "libraries_opened",   "failures"};
static_assert(std::size(kTally) == static_cast<size_t>(Tally::Count));
const char* const kPage[] = {"library", "album",  "memories", "memory", "trips",  "trip",    "people",
                             "person",  "places", "place",    "viewer", "export", "add_mac", "other"};
static_assert(std::size(kPage) == static_cast<size_t>(Page::Count));

}  // namespace

const char* pageName(Page p) { return kPage[static_cast<int>(p)]; }

void add(Tally t, int n) {
  if (telemetry::detailed()) g_tally[static_cast<int>(t)] += n;
}
void spent(Page p, double seconds) {
  if (telemetry::detailed()) g_spent[static_cast<int>(p)] += seconds;
}
void track(const char* name, const std::string& key, int most, const telemetry::Props& p) {
  if (!telemetry::detailed()) return;
  if (g_sent[std::string(name) + "|" + key]++ < most) telemetry::track(name, p);
}
void summary(telemetry::Props& p) {
  if (!telemetry::detailed()) return;
  double all = 0;
  for (double s : g_spent) all += s;
  auto minutes = [](double s) { return static_cast<double>(static_cast<int64_t>(s / 6 + 0.5)) / 10; };
  p.n("active_minutes", minutes(all));
  for (int i = 0; i < static_cast<int>(Tally::Count); i++) {
    if (i == static_cast<int>(Tally::FilesExported)) p.s(kTally[i], countRange(g_tally[i]));
    else p.n(kTally[i], g_tally[i]);
  }
  for (int i = 0; i < static_cast<int>(Page::Count); i++)
    if (g_spent[i] >= 3) p.n((std::string("minutes_") + kPage[i]).c_str(), minutes(g_spent[i]));
}
void reset() {
  std::fill(std::begin(g_tally), std::end(g_tally), 0);
  std::fill(std::begin(g_spent), std::end(g_spent), 0.0);
  g_sent.clear();
}

const char* countRange(int64_t n) {
  return n <= 0        ? "0"
         : n == 1      ? "1"
         : n <= 10     ? "2-10"
         : n <= 100    ? "11-100"
         : n <= 1000   ? "101-1k"
         : n <= 10000  ? "1k-10k"
         : n <= 50000  ? "10k-50k"
         : n <= 100000 ? "50k-100k"
                       : "over 100k";
}
const char* bytesRange(int64_t b) {
  const int64_t mb = b >> 20;
  return mb < 100       ? "under 100 MB"
         : mb < 1024    ? "100 MB-1 GB"
         : mb < 10240   ? "1-10 GB"
         : mb < 102400  ? "10-100 GB"
         : mb < 1048576 ? "100 GB-1 TB"
                        : "over 1 TB";
}

const char* failure(const std::string& message) {
  static const struct { const char* has; const char* reason; } known[] = {
      {"Mobile Device Service", "apple_devices_missing"},
      {"not paired", "phone_not_trusted"},
      {"no longer trusts", "phone_not_trusted"},
      {"Unlock the iPhone", "phone_locked"},
      {"Unlock the phone", "phone_locked"},
      {"did you tap Trust", "phone_locked"},
      {"pairing", "phone_pairing"},
      {"TLS", "phone_connection"},
      {"iPhone closed", "phone_connection"},
      {"iPhone stopped", "phone_connection"},
      {"iPhone ended", "phone_connection"},
      {"lockdown", "phone_connection"},
      {"phone refused", "phone_connection"},
      {"Is it still connected", "phone_disconnected"},
      {"kept changing", "library_kept_changing"},
      {"Photos library is protected", "mac_no_disk_access"},
      {"No Photos library", "mac_no_library"},
      {"sqlite3", "mac_no_sqlite"},
      {"not allowed to sign in", "mac_key_refused"},
      {"did not accept that password", "mac_wrong_password"},
      {"timed out", "mac_unreachable"},
      {"did not resolve", "mac_unreachable"},
      {"Mac did not answer", "mac_unreachable"},
      {"Mac refused", "mac_ssh_off"},
      {"identity has changed", "mac_identity_changed"},
      {"connection failed", "mac_unreachable"},
      {"read the Mac's Photos", "library_unreadable"},
      {"Photos database", "library_unreadable"},
      {"SSH key could not", "ssh_key"},
      {"Unexpected key format", "ssh_key"},
      {"prepare the sign-in", "ssh_key"},
      {"OpenSSH", "ssh_client"},
      {"ssh", "ssh_client"},
      {"Mac stopped answering", "mac_disconnected"},
      {"Mac closed", "mac_disconnected"},
      {"folder is not there", "folder_missing"},
      {"cache folder", "disk_write"},
      {"write the copy", "disk_write"},
      {"Portable Devices", "device_driver"},
      {"device did not open", "device_driver"},
  };
  for (auto& k : known)
    if (message.find(k.has) != std::string::npos) return k.reason;
  return "other";
}

std::string model(const std::string& id) {
  // Letters, digits, a comma, digits: a model identifier. Anything else could be a name.
  static const char* families[] = {"iPhone", "iPad", "iPod", "iMac", "iMacPro", "MacBookPro", "MacBookAir", "MacBook", "Macmini", "MacPro", "Mac"};
  size_t i = 0;
  while (i < id.size() && std::isalpha(static_cast<unsigned char>(id[i]))) i++;
  const std::string family = id.substr(0, i);
  if (std::find(std::begin(families), std::end(families), family) == std::end(families)) return "other";
  size_t a = i;
  while (i < id.size() && std::isdigit(static_cast<unsigned char>(id[i]))) i++;
  if (i == a || i - a > 3 || i >= id.size() || id[i] != ',') return "other";
  size_t b = ++i;
  while (i < id.size() && std::isdigit(static_cast<unsigned char>(id[i]))) i++;
  return i == b || i - b > 3 || i != id.size() ? "other" : id;
}

int majorVersion(const std::string& v) {
  const int n = std::atoi(v.c_str());
  return n > 0 && n < 100 ? n : 0;
}

const char* format(const std::string& ext) {
  static const char* known[] = {"JPG", "JPEG", "HEIC", "HEIF", "PNG", "GIF", "DNG", "TIF", "TIFF", "WEBP",
                                "BMP", "AVIF", "MOV",  "MP4",  "M4V", "3GP", "AVI"};
  for (const char* k : known)
    if (ext == k) return k;
  return "other";
}

const char* drive(const std::wstring& path) {
  if (path.compare(0, 2, L"\\\\") == 0) return "network";
  std::wstring l = path;
  for (auto& c : l) c = static_cast<wchar_t>(std::towlower(c));
  for (const wchar_t* c : {L"\\onedrive", L"\\dropbox", L"\\google drive", L"\\iclouddrive", L"\\my drive"})
    if (l.find(c) != std::wstring::npos) return "cloud_folder";
  switch (GetDriveTypeW(path.substr(0, 3).c_str())) {
    case DRIVE_REMOTE: return "network";
    case DRIVE_REMOVABLE: return "usb_drive";
    case DRIVE_FIXED: {
      // A USB hard disk or SSD counts as fixed; what it is plugged into says otherwise.
      HANDLE h = CreateFileW((L"\\\\.\\" + path.substr(0, 2)).c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
      if (h == INVALID_HANDLE_VALUE) return "this_pc";
      STORAGE_PROPERTY_QUERY q{StorageDeviceProperty, PropertyStandardQuery};
      STORAGE_DEVICE_DESCRIPTOR d{};
      DWORD got = 0;
      const bool usb = DeviceIoControl(h, IOCTL_STORAGE_QUERY_PROPERTY, &q, sizeof q, &d, sizeof d, &got, nullptr) && d.BusType == BusTypeUsb;
      CloseHandle(h);
      return usb ? "usb_drive" : "this_pc";
    }
    default: return "other";
  }
}

}  // namespace usage
