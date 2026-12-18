#pragma once
// Small shared helpers: UTF-8/UTF-16, wall-clock dates, JSON, hashing, files, threads.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace cr {

using Bytes = std::vector<uint8_t>;

// ---- text -------------------------------------------------------------------------------
std::wstring wide(std::string_view s);
std::string utf8(std::wstring_view s);
std::string lower(std::string s);
std::wstring lowerW(std::wstring s);
std::string upper(std::string s);
std::string trim(std::string_view s);
bool iequals(std::string_view a, std::string_view b);
bool icontains(std::string_view hay, std::string_view needle);
bool startsWith(std::string_view s, std::string_view p);
bool endsWith(std::string_view s, std::string_view p);
std::vector<std::string> split(std::string_view s, char sep);
std::string fmt(const char* f, ...);
std::string bytesText(int64_t b);
/** "1,234" */
std::string thousands(int64_t n);
std::string plural(int64_t n, const char* one, const char* many);
/** File name without directory; works with / and \. */
std::string baseName(std::string_view path);
std::string dirName(std::string_view path);
/** Extension without the dot, upper case: "HEIC". */
std::string extOf(std::string_view name);
std::string stemOf(std::string_view name);

// ---- dates ------------------------------------------------------------------------------
/**
 * A wall-clock time with no zone, as cameras record it: seconds since 1970-01-01 00:00
 * of the same calendar. 0 means unknown.
 */
using Wall = int64_t;
Wall wallFrom(int y, int mo, int d, int h = 0, int mi = 0, int s = 0);
struct Civil { int y, mo, d, h, mi, s, wday; };
Civil civil(Wall w);
/** "2026-09-09T09:38:50"; empty for 0. */
std::string isoText(Wall w);
/** Accepts "2026-09-09T09:38:50", "2026:09:09 09:38:50", with or without a zone suffix (ignored). */
Wall parseWall(std::string_view s);
/** FILETIME (UTC) shown as local wall time. */
Wall wallFromFileTime(const FILETIME& ft);
FILETIME fileTimeFromWall(Wall w);
Wall nowWall();
const char* monthName(int mo);
const char* monthShort(int mo);
const char* dayName(int wday);
/** "9 Sep 2026, 09:38" */
std::string dateTimeText(Wall w);

// ---- JSON -------------------------------------------------------------------------------
struct Json {
  enum Type { Null, Bool, Num, Str, Arr, Obj } type = Null;
  bool b = false;
  double n = 0;
  std::string s;
  std::vector<Json> a;
  std::vector<std::pair<std::string, Json>> o;

  const Json* get(std::string_view key) const;
  const Json& operator[](std::string_view key) const;
  bool isNull() const { return type == Null; }
  std::string str(const std::string& def = "") const { return type == Str ? s : def; }
  double num(double def = 0) const { return type == Num ? n : (type == Bool ? (b ? 1 : 0) : def); }
  int64_t i64(int64_t def = 0) const { return type == Num ? static_cast<int64_t>(n) : def; }
  bool boolean(bool def = false) const { return type == Bool ? b : (type == Num ? n != 0 : def); }
};
/** Parses one JSON document; Null on error. */
Json parseJson(std::string_view text, bool* ok = nullptr);

/** Streaming writer, compact output. */
class JsonOut {
 public:
  std::string out;
  JsonOut& beginObj();
  JsonOut& endObj();
  JsonOut& beginArr();
  JsonOut& endArr();
  JsonOut& key(std::string_view k);
  JsonOut& str(std::string_view v);
  JsonOut& num(double v);
  JsonOut& i64(int64_t v);
  JsonOut& boolean(bool v);
  JsonOut& null();
  // key + value in one
  JsonOut& kv(std::string_view k, std::string_view v) { return key(k).str(v); }
  JsonOut& kn(std::string_view k, double v) { return key(k).num(v); }
  JsonOut& ki(std::string_view k, int64_t v) { return key(k).i64(v); }
  JsonOut& kb(std::string_view k, bool v) { return key(k).boolean(v); }

 private:
  void sep();
  std::vector<bool> first_;
  bool afterKey_ = false;
};
std::string jsonEscape(std::string_view s);

// ---- hashing ----------------------------------------------------------------------------
/** First 16 hex digits of SHA-1 over the UTF-8 bytes, lower case (matches the .NET build). */
std::string hash16(std::string_view s);
uint64_t fnv64(std::string_view s);

// ---- files ------------------------------------------------------------------------------
std::wstring appDir();  // %LOCALAPPDATA%\Heirloom, created (moved from the old CameraRoll folder)
bool readFile(const std::wstring& path, std::string& out);
bool readFile(const std::wstring& path, Bytes& out);
/** Writes via a .tmp file and a rename, so readers never see half a file. */
bool writeFileAtomic(const std::wstring& path, const void* data, size_t size);
bool writeFileAtomic(const std::wstring& path, const std::string& s);
bool fileExists(const std::wstring& path);
bool dirExists(const std::wstring& path);
int64_t fileSize(const std::wstring& path);
void makeDirs(const std::wstring& path);
std::wstring joinPath(const std::wstring& a, const std::wstring& b);
std::wstring exePath();
void logLine(const char* f, ...);

// ---- threads ----------------------------------------------------------------------------
void nameThread(const wchar_t* name);
double nowSec();

/** COM on this thread for its lifetime (MTA). */
struct ComInit {
  ComInit();
  ~ComInit();
};

}  // namespace cr
