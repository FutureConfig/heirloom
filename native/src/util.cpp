#include "util.h"

#include <bcrypt.h>
#include <shlobj.h>

#include <cstdarg>
#include <cstdio>
#include <cwctype>

namespace cr {

// ---- text -------------------------------------------------------------------------------
std::wstring wide(std::string_view s) {
  if (s.empty()) return {};
  int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
  std::wstring w(n, L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
  return w;
}
std::string utf8(std::wstring_view s) {
  if (s.empty()) return {};
  int n = WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0, nullptr, nullptr);
  std::string o(n, '\0');
  WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), o.data(), n, nullptr, nullptr);
  return o;
}
std::string lower(std::string s) {
  bool ascii = true;
  for (unsigned char c : s) if (c >= 0x80) { ascii = false; break; }
  if (ascii) {
    for (auto& c : s) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    return s;
  }
  return utf8(lowerW(wide(s)));
}
std::wstring lowerW(std::wstring s) {
  if (!s.empty()) CharLowerBuffW(s.data(), static_cast<DWORD>(s.size()));
  return s;
}
std::string upper(std::string s) {
  for (auto& c : s) c = static_cast<char>(toupper(static_cast<unsigned char>(c)));
  return s;
}
std::string trim(std::string_view s) {
  size_t a = 0, b = s.size();
  while (a < b && (unsigned char)s[a] <= ' ') a++;
  while (b > a && (unsigned char)s[b - 1] <= ' ') b--;
  return std::string(s.substr(a, b - a));
}
bool iequals(std::string_view a, std::string_view b) {
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); i++)
    if (tolower((unsigned char)a[i]) != tolower((unsigned char)b[i])) return false;
  return true;
}
bool icontains(std::string_view hay, std::string_view needle) {
  if (needle.empty()) return true;
  if (needle.size() > hay.size()) return false;
  for (size_t i = 0; i + needle.size() <= hay.size(); i++)
    if (iequals(hay.substr(i, needle.size()), needle)) return true;
  return false;
}
bool startsWith(std::string_view s, std::string_view p) { return s.size() >= p.size() && s.substr(0, p.size()) == p; }
bool endsWith(std::string_view s, std::string_view p) {
  return s.size() >= p.size() && s.substr(s.size() - p.size()) == p;
}
std::vector<std::string> split(std::string_view s, char sep) {
  std::vector<std::string> out;
  size_t a = 0;
  for (size_t i = 0; i <= s.size(); i++) {
    if (i == s.size() || s[i] == sep) {
      out.emplace_back(s.substr(a, i - a));
      a = i + 1;
    }
  }
  return out;
}
std::string fmt(const char* f, ...) {
  char buf[2048];
  va_list ap;
  va_start(ap, f);
  int n = vsnprintf(buf, sizeof buf, f, ap);
  va_end(ap);
  if (n < 0) return {};
  if (n < static_cast<int>(sizeof buf)) return std::string(buf, n);
  std::string big(n + 1, '\0');
  va_start(ap, f);
  vsnprintf(big.data(), big.size(), f, ap);
  va_end(ap);
  big.resize(n);
  return big;
}
std::string bytesText(int64_t b) {
  if (b >= (1LL << 30)) return fmt("%.1f GB", b / double(1LL << 30));
  if (b >= (1LL << 20)) return fmt("%.1f MB", b / double(1LL << 20));
  if (b >= 1024) return fmt("%.0f KB", b / 1024.0);
  return fmt("%lld B", static_cast<long long>(b));
}
std::string thousands(int64_t n) {
  std::string d = std::to_string(n < 0 ? -n : n), o;
  for (size_t i = 0; i < d.size(); i++) {
    if (i && (d.size() - i) % 3 == 0) o += ',';
    o += d[i];
  }
  return n < 0 ? "-" + o : o;
}
std::string plural(int64_t n, const char* one, const char* many) {
  return thousands(n) + " " + (n == 1 ? one : many);
}
std::string baseName(std::string_view p) {
  size_t i = p.find_last_of("/\\");
  return std::string(i == std::string_view::npos ? p : p.substr(i + 1));
}
std::string dirName(std::string_view p) {
  size_t i = p.find_last_of("/\\");
  return i == std::string_view::npos ? std::string() : std::string(p.substr(0, i));
}
std::string extOf(std::string_view name) {
  std::string b = baseName(name);
  size_t i = b.find_last_of('.');
  return i == std::string::npos ? std::string() : upper(b.substr(i + 1));
}
std::string stemOf(std::string_view name) {
  std::string b = baseName(name);
  size_t i = b.find_last_of('.');
  return i == std::string::npos ? b : b.substr(0, i);
}

// ---- dates ------------------------------------------------------------------------------
// Howard Hinnant's civil calendar algorithms.
static int64_t daysFromCivil(int64_t y, unsigned m, unsigned d) {
  y -= m <= 2;
  const int64_t era = (y >= 0 ? y : y - 399) / 400;
  const unsigned yoe = static_cast<unsigned>(y - era * 400);
  const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097 + static_cast<int64_t>(doe) - 719468;
}
Wall wallFrom(int y, int mo, int d, int h, int mi, int s) {
  if (y < 1800 || y > 2200 || mo < 1 || mo > 12 || d < 1 || d > 31) return 0;
  return daysFromCivil(y, mo, d) * 86400 + h * 3600 + mi * 60 + s;
}
Civil civil(Wall w) {
  int64_t z = w >= 0 ? w / 86400 : (w - 86399) / 86400;
  int64_t secs = w - z * 86400;
  Civil c{};
  c.wday = static_cast<int>((z + 4) % 7);  // 1970-01-01 was a Thursday
  if (c.wday < 0) c.wday += 7;
  z += 719468;
  const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
  const unsigned doe = static_cast<unsigned>(z - era * 146097);
  const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
  const int64_t y = static_cast<int64_t>(yoe) + era * 400;
  const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
  const unsigned mp = (5 * doy + 2) / 153;
  c.d = static_cast<int>(doy - (153 * mp + 2) / 5 + 1);
  c.mo = static_cast<int>(mp < 10 ? mp + 3 : mp - 9);
  c.y = static_cast<int>(y + (c.mo <= 2));
  c.h = static_cast<int>(secs / 3600);
  c.mi = static_cast<int>(secs / 60 % 60);
  c.s = static_cast<int>(secs % 60);
  return c;
}
std::string isoText(Wall w) {
  if (!w) return {};
  Civil c = civil(w);
  return fmt("%04d-%02d-%02dT%02d:%02d:%02d", c.y, c.mo, c.d, c.h, c.mi, c.s);
}
Wall parseWall(std::string_view s) {
  int v[6] = {};
  int idx = 0;
  size_t i = 0;
  while (i < s.size() && idx < 6) {
    if (!isdigit((unsigned char)s[i])) { i++; continue; }
    int n = 0, digits = 0;
    while (i < s.size() && isdigit((unsigned char)s[i]) && digits < (idx == 0 ? 4 : 2)) {
      n = n * 10 + (s[i] - '0');
      i++;
      digits++;
    }
    v[idx++] = n;
    if (idx == 6) break;
  }
  if (idx < 3) return 0;
  return wallFrom(v[0], v[1], v[2], v[3], v[4], v[5]);
}
Wall wallFromFileTime(const FILETIME& ft) {
  if (!ft.dwHighDateTime && !ft.dwLowDateTime) return 0;
  // The zone rules for that date (summer time included), not today's offset.
  SYSTEMTIME utc, st;
  if (!FileTimeToSystemTime(&ft, &utc) || !SystemTimeToTzSpecificLocalTime(nullptr, &utc, &st)) return 0;
  return wallFrom(st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
}
FILETIME fileTimeFromWall(Wall w) {
  Civil c = civil(w);
  SYSTEMTIME st{};
  st.wYear = static_cast<WORD>(c.y);
  st.wMonth = static_cast<WORD>(c.mo);
  st.wDay = static_cast<WORD>(c.d);
  st.wHour = static_cast<WORD>(c.h);
  st.wMinute = static_cast<WORD>(c.mi);
  st.wSecond = static_cast<WORD>(c.s);
  SYSTEMTIME ust{};
  FILETIME utc{};
  if (TzSpecificLocalTimeToSystemTime(nullptr, &st, &ust)) SystemTimeToFileTime(&ust, &utc);
  return utc;
}
Wall nowWall() {
  SYSTEMTIME st;
  GetLocalTime(&st);
  return wallFrom(st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
}
static const char* kMonths[] = {"January", "February", "March",     "April",   "May",      "June",
                                "July",    "August",   "September", "October", "November", "December"};
static const char* kMon[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
static const char* kDays[] = {"Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday"};
const char* monthName(int mo) { return mo >= 1 && mo <= 12 ? kMonths[mo - 1] : ""; }
const char* monthShort(int mo) { return mo >= 1 && mo <= 12 ? kMon[mo - 1] : ""; }
const char* dayName(int wday) { return wday >= 0 && wday < 7 ? kDays[wday] : ""; }
std::string dateTimeText(Wall w) {
  if (!w) return {};
  Civil c = civil(w);
  return fmt("%d %s %d, %02d:%02d", c.d, monthShort(c.mo), c.y, c.h, c.mi);
}

// ---- JSON -------------------------------------------------------------------------------
static const Json kNullJson;
const Json* Json::get(std::string_view key) const {
  if (type != Obj) return nullptr;
  for (auto& kv : o)
    if (kv.first == key) return &kv.second;
  return nullptr;
}
const Json& Json::operator[](std::string_view key) const {
  const Json* j = get(key);
  return j ? *j : kNullJson;
}

namespace {
struct Parser {
  std::string_view t;
  size_t i = 0;
  bool bad = false;
  int depth = 0;
  void ws() {
    while (i < t.size() && (t[i] == ' ' || t[i] == '\t' || t[i] == '\n' || t[i] == '\r')) i++;
  }
  bool lit(const char* w) {
    size_t n = strlen(w);
    if (t.substr(i, n) == w) { i += n; return true; }
    return false;
  }
  static void putUtf8(std::string& o, uint32_t cp) {
    if (cp < 0x80) o += static_cast<char>(cp);
    else if (cp < 0x800) { o += static_cast<char>(0xC0 | (cp >> 6)); o += static_cast<char>(0x80 | (cp & 63)); }
    else if (cp < 0x10000) {
      o += static_cast<char>(0xE0 | (cp >> 12));
      o += static_cast<char>(0x80 | ((cp >> 6) & 63));
      o += static_cast<char>(0x80 | (cp & 63));
    } else {
      o += static_cast<char>(0xF0 | (cp >> 18));
      o += static_cast<char>(0x80 | ((cp >> 12) & 63));
      o += static_cast<char>(0x80 | ((cp >> 6) & 63));
      o += static_cast<char>(0x80 | (cp & 63));
    }
  }
  bool hex4(uint32_t& v) {
    if (i + 4 > t.size()) return false;
    v = 0;
    for (int k = 0; k < 4; k++) {
      char c = t[i++];
      v <<= 4;
      if (c >= '0' && c <= '9') v |= c - '0';
      else if (c >= 'a' && c <= 'f') v |= c - 'a' + 10;
      else if (c >= 'A' && c <= 'F') v |= c - 'A' + 10;
      else return false;
    }
    return true;
  }
  bool string(std::string& o) {
    if (i >= t.size() || t[i] != '"') return false;
    i++;
    while (i < t.size()) {
      char c = t[i++];
      if (c == '"') return true;
      if (c != '\\') { o += c; continue; }
      if (i >= t.size()) return false;
      char e = t[i++];
      switch (e) {
        case '"': o += '"'; break;
        case '\\': o += '\\'; break;
        case '/': o += '/'; break;
        case 'b': o += '\b'; break;
        case 'f': o += '\f'; break;
        case 'n': o += '\n'; break;
        case 'r': o += '\r'; break;
        case 't': o += '\t'; break;
        case 'u': {
          uint32_t cp;
          if (!hex4(cp)) return false;
          if (cp >= 0xD800 && cp < 0xDC00 && i + 6 <= t.size() && t[i] == '\\' && t[i + 1] == 'u') {
            i += 2;
            uint32_t lo;
            if (!hex4(lo)) return false;
            cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
          }
          putUtf8(o, cp);
          break;
        }
        default: return false;
      }
    }
    return false;
  }
  Json value() {
    Json j;
    if (++depth > 200) { bad = true; return j; }
    ws();
    if (i >= t.size()) { bad = true; return j; }
    char c = t[i];
    if (c == '{') {
      i++;
      j.type = Json::Obj;
      ws();
      if (i < t.size() && t[i] == '}') { i++; depth--; return j; }
      while (!bad) {
        ws();
        std::string k;
        if (!string(k)) { bad = true; break; }
        ws();
        if (i >= t.size() || t[i] != ':') { bad = true; break; }
        i++;
        Json v = value();
        j.o.emplace_back(std::move(k), std::move(v));
        ws();
        if (i < t.size() && t[i] == ',') { i++; continue; }
        if (i < t.size() && t[i] == '}') { i++; break; }
        bad = true;
      }
    } else if (c == '[') {
      i++;
      j.type = Json::Arr;
      ws();
      if (i < t.size() && t[i] == ']') { i++; depth--; return j; }
      while (!bad) {
        j.a.push_back(value());
        ws();
        if (i < t.size() && t[i] == ',') { i++; continue; }
        if (i < t.size() && t[i] == ']') { i++; break; }
        bad = true;
      }
    } else if (c == '"') {
      j.type = Json::Str;
      if (!string(j.s)) bad = true;
    } else if (lit("true")) { j.type = Json::Bool; j.b = true; }
    else if (lit("false")) { j.type = Json::Bool; j.b = false; }
    else if (lit("null")) { j.type = Json::Null; }
    else {
      size_t a = i;
      while (i < t.size() && (isdigit((unsigned char)t[i]) || t[i] == '-' || t[i] == '+' || t[i] == '.' ||
                              t[i] == 'e' || t[i] == 'E'))
        i++;
      if (a == i) { bad = true; return j; }
      j.type = Json::Num;
      j.n = strtod(std::string(t.substr(a, i - a)).c_str(), nullptr);
    }
    depth--;
    return j;
  }
};
}  // namespace

Json parseJson(std::string_view text, bool* ok) {
  if (text.size() >= 3 && (unsigned char)text[0] == 0xEF && (unsigned char)text[1] == 0xBB &&
      (unsigned char)text[2] == 0xBF)
    text.remove_prefix(3);
  Parser p{text};
  Json j = p.value();
  if (ok) *ok = !p.bad;
  return p.bad ? Json{} : j;
}

std::string jsonEscape(std::string_view s) {
  std::string o;
  o.reserve(s.size() + 2);
  for (unsigned char c : s) {
    switch (c) {
      case '"': o += "\\\""; break;
      case '\\': o += "\\\\"; break;
      case '\n': o += "\\n"; break;
      case '\r': o += "\\r"; break;
      case '\t': o += "\\t"; break;
      default:
        if (c < 0x20) o += fmt("\\u%04x", c);
        else o += static_cast<char>(c);
    }
  }
  return o;
}
void JsonOut::sep() {
  if (afterKey_) { afterKey_ = false; return; }
  if (!first_.empty()) {
    if (!first_.back()) out += ',';
    first_.back() = false;
  }
}
JsonOut& JsonOut::beginObj() { sep(); out += '{'; first_.push_back(true); return *this; }
JsonOut& JsonOut::endObj() { out += '}'; first_.pop_back(); return *this; }
JsonOut& JsonOut::beginArr() { sep(); out += '['; first_.push_back(true); return *this; }
JsonOut& JsonOut::endArr() { out += ']'; first_.pop_back(); return *this; }
JsonOut& JsonOut::key(std::string_view k) {
  sep();
  out += '"';
  out += jsonEscape(k);
  out += "\":";
  afterKey_ = true;
  return *this;
}
JsonOut& JsonOut::str(std::string_view v) { sep(); out += '"'; out += jsonEscape(v); out += '"'; return *this; }
JsonOut& JsonOut::num(double v) {
  sep();
  if (v != v || v > 1e300 || v < -1e300) { out += "null"; return *this; }
  char b[40];
  snprintf(b, sizeof b, "%.10g", v);
  out += b;
  return *this;
}
JsonOut& JsonOut::i64(int64_t v) { sep(); out += std::to_string(v); return *this; }
JsonOut& JsonOut::boolean(bool v) { sep(); out += v ? "true" : "false"; return *this; }
JsonOut& JsonOut::null() { sep(); out += "null"; return *this; }

// ---- hashing ----------------------------------------------------------------------------
std::string hash16(std::string_view s) {
  BCRYPT_ALG_HANDLE alg = nullptr;
  uint8_t digest[20] = {};
  if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA1_ALGORITHM, nullptr, 0) == 0) {
    BCryptHash(alg, nullptr, 0, reinterpret_cast<PUCHAR>(const_cast<char*>(s.data())), static_cast<ULONG>(s.size()),
               digest, sizeof digest);
    BCryptCloseAlgorithmProvider(alg, 0);
  }
  static const char* hx = "0123456789abcdef";
  std::string o;
  for (int i = 0; i < 8; i++) {
    o += hx[digest[i] >> 4];
    o += hx[digest[i] & 15];
  }
  return o;
}
uint64_t fnv64(std::string_view s) {
  uint64_t h = 1469598103934665603ull;
  for (unsigned char c : s) { h ^= c; h *= 1099511628211ull; }
  return h;
}

// ---- files ------------------------------------------------------------------------------
std::wstring appDir() {
  static std::wstring dir = [] {
    PWSTR p = nullptr;
    std::wstring d;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &p))) d = p;
    CoTaskMemFree(p);
    std::wstring old = d + L"\\CameraRoll";
    d += L"\\Heirloom";
    // The app was called Camera Roll: keep its settings and caches (same drive, so this is a rename).
    if (GetFileAttributesW(d.c_str()) == INVALID_FILE_ATTRIBUTES && GetFileAttributesW(old.c_str()) != INVALID_FILE_ATTRIBUTES)
      MoveFileW(old.c_str(), d.c_str());
    CreateDirectoryW(d.c_str(), nullptr);
    return d;
  }();
  return dir;
}
template <class T>
static bool readInto(const std::wstring& path, T& out) {
  HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                         OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
  if (h == INVALID_HANDLE_VALUE) return false;
  LARGE_INTEGER sz{};
  GetFileSizeEx(h, &sz);
  if (sz.QuadPart > (1LL << 31)) { CloseHandle(h); return false; }
  out.resize(static_cast<size_t>(sz.QuadPart));
  DWORD got = 0;
  bool ok = out.empty() || (ReadFile(h, out.data(), static_cast<DWORD>(out.size()), &got, nullptr) && got == out.size());
  CloseHandle(h);
  return ok;
}
bool readFile(const std::wstring& path, std::string& out) { return readInto(path, out); }
bool readFile(const std::wstring& path, Bytes& out) { return readInto(path, out); }
bool writeFileAtomic(const std::wstring& path, const void* data, size_t size) {
  std::wstring tmp = path + L".tmp";
  HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h == INVALID_HANDLE_VALUE) return false;
  DWORD put = 0;
  bool ok = WriteFile(h, data, static_cast<DWORD>(size), &put, nullptr) && put == size;
  CloseHandle(h);
  if (!ok || !MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
    DeleteFileW(tmp.c_str());
    return false;
  }
  return true;
}
bool writeFileAtomic(const std::wstring& path, const std::string& s) { return writeFileAtomic(path, s.data(), s.size()); }
bool fileExists(const std::wstring& path) {
  DWORD a = GetFileAttributesW(path.c_str());
  return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}
bool dirExists(const std::wstring& path) {
  DWORD a = GetFileAttributesW(path.c_str());
  return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}
int64_t fileSize(const std::wstring& path) {
  WIN32_FILE_ATTRIBUTE_DATA d;
  if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &d)) return -1;
  return (int64_t(d.nFileSizeHigh) << 32) | d.nFileSizeLow;
}
void makeDirs(const std::wstring& path) { SHCreateDirectoryExW(nullptr, path.c_str(), nullptr); }
std::wstring joinPath(const std::wstring& a, const std::wstring& b) {
  if (a.empty()) return b;
  if (a.back() == L'\\' || a.back() == L'/') return a + b;
  return a + L"\\" + b;
}
std::wstring exePath() {
  wchar_t buf[MAX_PATH * 2];
  DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH * 2);
  return std::wstring(buf, n);
}
void logLine(const char* f, ...) {
  static std::mutex mu;
  char buf[2048];
  va_list ap;
  va_start(ap, f);
  vsnprintf(buf, sizeof buf, f, ap);
  va_end(ap);
  std::lock_guard<std::mutex> lk(mu);
  static std::wstring path = appDir() + L"\\native.log";
  static bool trimmed = false;
  if (!trimmed) {
    trimmed = true;
    if (fileSize(path) > 4 * 1024 * 1024) DeleteFileW(path.c_str());
  }
  FILE* fp = _wfopen(path.c_str(), L"ab");
  if (!fp) return;
  SYSTEMTIME st;
  GetLocalTime(&st);
  fprintf(fp, "%04d-%02d-%02d %02d:%02d:%02d.%03d %s\r\n", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute,
          st.wSecond, st.wMilliseconds, buf);
  fclose(fp);
}

// ---- threads ----------------------------------------------------------------------------
void nameThread(const wchar_t* name) { SetThreadDescription(GetCurrentThread(), name); }
double nowSec() {
  static LARGE_INTEGER f = [] { LARGE_INTEGER x; QueryPerformanceFrequency(&x); return x; }();
  LARGE_INTEGER c;
  QueryPerformanceCounter(&c);
  return static_cast<double>(c.QuadPart) / static_cast<double>(f.QuadPart);
}
ComInit::ComInit() { CoInitializeEx(nullptr, COINIT_MULTITHREADED); }
ComInit::~ComInit() { CoUninitialize(); }

}  // namespace cr
