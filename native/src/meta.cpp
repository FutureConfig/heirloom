#include "meta.h"

#include <cmath>
#include <cstring>
#include <set>

namespace cr {

bool MemSource::read(uint64_t off, void* dst, size_t n) {
  if (off > n_ || n > n_ - off) return false;
  memcpy(dst, p_ + off, n);
  return true;
}
FileSource::FileSource(const std::wstring& path) {
  h_ = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                   OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  LARGE_INTEGER s{};
  if (h_ != INVALID_HANDLE_VALUE && GetFileSizeEx(h_, &s)) size_ = s.QuadPart;
}
FileSource::~FileSource() {
  if (h_ != INVALID_HANDLE_VALUE) CloseHandle(h_);
}
bool FileSource::read(uint64_t off, void* dst, size_t n) {
  if (h_ == INVALID_HANDLE_VALUE || off > size_ || n > size_ - off) return false;
  OVERLAPPED o{};
  o.Offset = static_cast<DWORD>(off);
  o.OffsetHigh = static_cast<DWORD>(off >> 32);
  DWORD got = 0;
  return ReadFile(h_, dst, static_cast<DWORD>(n), &got, &o) && got == n;
}

std::string exposureText(double s) {
  if (s <= 0) return {};
  if (s >= 1) return fmt("%gs", std::round(s * 10) / 10);
  return fmt("1/%.0fs", std::round(1 / s));
}

bool parseIso6709(std::string_view s, double& lat, double& lon, double* alt) {
  // "+51.5034-000.1276+012.345/"
  double v[3];
  int n = 0;
  size_t i = 0;
  while (i < s.size() && n < 3) {
    if (s[i] != '+' && s[i] != '-') { if (n) break; i++; continue; }
    size_t a = i++;
    while (i < s.size() && (isdigit((unsigned char)s[i]) || s[i] == '.')) i++;
    v[n++] = strtod(std::string(s.substr(a, i - a)).c_str(), nullptr);
  }
  if (n < 2 || (v[0] == 0 && v[1] == 0)) return false;
  lat = v[0];
  lon = v[1];
  if (alt && n == 3) *alt = v[2];
  return true;
}

namespace {

// ---- EXIF / TIFF ------------------------------------------------------------------------
struct TagName { uint16_t id; const char* name; };
const TagName kIfd0[] = {
    {0x010E, "Image Description"}, {0x010F, "Make"}, {0x0110, "Model"}, {0x0112, "Orientation"},
    {0x011A, "X Resolution"}, {0x011B, "Y Resolution"}, {0x0128, "Resolution Unit"}, {0x0131, "Software"},
    {0x0132, "Date/Time"}, {0x013B, "Artist"}, {0x0213, "YCbCr Positioning"}, {0x8298, "Copyright"},
    {0x0100, "Image Width"}, {0x0101, "Image Height"}, {0x9C9B, "Windows Title"}, {0x9C9C, "Windows Comment"},
    {0x9C9D, "Windows Author"}, {0x9C9E, "Windows Keywords"}, {0x9C9F, "Windows Subject"}, {0x0103, "Compression"},
    {0x0106, "Photometric Interpretation"}, {0x0115, "Samples Per Pixel"}, {0x013C, "Host Computer"},
};
const TagName kExif[] = {
    {0x829A, "Exposure Time"}, {0x829D, "F-Number"}, {0x8822, "Exposure Program"}, {0x8827, "ISO Speed"},
    {0x9000, "Exif Version"}, {0x9003, "Date/Time Original"}, {0x9004, "Date/Time Digitized"},
    {0x9010, "Offset Time"}, {0x9011, "Offset Time Original"}, {0x9012, "Offset Time Digitized"},
    {0x9101, "Components Configuration"}, {0x9201, "Shutter Speed Value"}, {0x9202, "Aperture Value"},
    {0x9203, "Brightness Value"}, {0x9204, "Exposure Bias"}, {0x9205, "Max Aperture"}, {0x9207, "Metering Mode"},
    {0x9209, "Flash"}, {0x920A, "Focal Length"}, {0x9214, "Subject Area"}, {0x9286, "User Comment"},
    {0x9290, "Sub-Sec Time"}, {0x9291, "Sub-Sec Time Original"}, {0x9292, "Sub-Sec Time Digitized"},
    {0xA000, "FlashPix Version"}, {0xA001, "Color Space"}, {0xA002, "Exif Image Width"},
    {0xA003, "Exif Image Height"}, {0xA217, "Sensing Method"}, {0xA301, "Scene Type"}, {0xA402, "Exposure Mode"},
    {0xA403, "White Balance"}, {0xA404, "Digital Zoom Ratio"}, {0xA405, "Focal Length 35mm"},
    {0xA406, "Scene Capture Type"}, {0xA420, "Image Unique ID"}, {0xA432, "Lens Specification"},
    {0xA433, "Lens Make"}, {0xA434, "Lens Model"}, {0xA460, "Composite Image"}, {0xA431, "Body Serial Number"},
    {0xA435, "Lens Serial Number"}, {0x8830, "Sensitivity Type"}, {0xA408, "Contrast"}, {0xA409, "Saturation"},
    {0xA40A, "Sharpness"},
};
const TagName kGps[] = {
    {0x0001, "Latitude Ref"}, {0x0002, "Latitude"}, {0x0003, "Longitude Ref"}, {0x0004, "Longitude"},
    {0x0005, "Altitude Ref"}, {0x0006, "Altitude"}, {0x0007, "Time Stamp"}, {0x000C, "Speed Ref"},
    {0x000D, "Speed"}, {0x0010, "Img Direction Ref"}, {0x0011, "Img Direction"}, {0x0017, "Dest Bearing Ref"},
    {0x0018, "Dest Bearing"}, {0x001D, "Date Stamp"}, {0x001F, "Horizontal Positioning Error"},
    {0x000A, "Measure Mode"}, {0x0012, "Map Datum"},
};
const TagName kApple[] = {
    {0x0001, "Maker Note Version"}, {0x0004, "AE Stable"}, {0x0005, "AE Target"}, {0x0006, "AE Average"},
    {0x0007, "AF Stable"}, {0x0008, "Acceleration Vector"}, {0x000A, "HDR Image Type"}, {0x000B, "Burst UUID"},
    {0x000C, "Focus Distance Range"}, {0x000F, "OIS Mode"}, {0x0011, "Content Identifier"},
    {0x0014, "Image Capture Type"}, {0x0015, "Image Unique ID"}, {0x0017, "Live Photo Video Index"},
    {0x0019, "Image Processing Flags"}, {0x001A, "Quality Hint"}, {0x001D, "Luminance Noise Amplitude"},
    {0x001F, "Photos App Feature Flags"}, {0x0020, "Image Capture Request ID"}, {0x0021, "HDR Headroom"},
    {0x0023, "AF Performance"}, {0x0025, "Scene Flags"}, {0x0026, "Signal To Noise Ratio Type"},
    {0x0027, "Signal To Noise Ratio"}, {0x002B, "Photo Identifier"}, {0x002D, "Color Temperature"},
    {0x002E, "Camera Type"}, {0x002F, "Focus Position"}, {0x0030, "HDR Gain"}, {0x0038, "AF Measured Depth"},
    {0x003D, "AF Confidence"}, {0x0040, "Semantic Style"}, {0x0041, "Semantic Style Rendering Ver"},
    {0x0042, "Semantic Style Preset"}, {0x004E, "Front Facing Camera"},
};
template <size_t N>
const char* nameOf(const TagName (&t)[N], uint16_t id) {
  for (auto& x : t)
    if (x.id == id) return x.name;
  return nullptr;
}

struct Tiff {
  ByteSource& src;
  uint64_t base;   // where the TIFF header starts
  uint64_t limit;  // end of the TIFF block
  bool le = true;
  MetaResult& out;
  bool wantTags;
  int depth = 0;

  uint16_t u16(const uint8_t* p) const { return le ? uint16_t(p[0] | p[1] << 8) : uint16_t(p[0] << 8 | p[1]); }
  uint32_t u32(const uint8_t* p) const {
    return le ? uint32_t(p[0] | p[1] << 8 | p[2] << 16 | uint32_t(p[3]) << 24)
              : uint32_t(uint32_t(p[0]) << 24 | p[1] << 16 | p[2] << 8 | p[3]);
  }
  bool rd(uint64_t off, void* dst, size_t n) {
    if (off + n > limit) return false;
    return src.read(base + off, dst, n);
  }

  struct Entry {
    uint16_t tag, type;
    uint32_t count;
    std::vector<uint8_t> data;
  };
  static int typeSize(uint16_t t) {
    switch (t) {
      case 1: case 2: case 6: case 7: return 1;
      case 3: case 8: return 2;
      case 4: case 9: case 11: case 13: return 4;
      case 5: case 10: case 12: return 8;
      default: return 0;
    }
  }
  double num(const Entry& e, uint32_t i = 0) const {
    if (i >= e.count) return 0;
    const uint8_t* p = e.data.data();
    switch (e.type) {
      case 1: case 7: return p[i];
      case 6: return static_cast<int8_t>(p[i]);
      case 3: return u16(p + i * 2);
      case 8: return static_cast<int16_t>(u16(p + i * 2));
      case 4: case 13: return u32(p + i * 4);
      case 9: return static_cast<int32_t>(u32(p + i * 4));
      case 5: { uint32_t a = u32(p + i * 8), b = u32(p + i * 8 + 4); return b ? double(a) / b : 0; }
      case 10: {
        int32_t a = static_cast<int32_t>(u32(p + i * 8)), b = static_cast<int32_t>(u32(p + i * 8 + 4));
        return b ? double(a) / b : 0;
      }
      case 11: { float f; uint32_t v = u32(p + i * 4); memcpy(&f, &v, 4); return f; }
      case 12: {
        uint64_t v = le ? (uint64_t(u32(p + i * 8 + 4)) << 32 | u32(p + i * 8))
                        : (uint64_t(u32(p + i * 8)) << 32 | u32(p + i * 8 + 4));
        double d;
        memcpy(&d, &v, 8);
        return d;
      }
    }
    return 0;
  }
  static std::string asciiOf(const Entry& e) {
    std::string s(e.data.begin(), e.data.end());
    while (!s.empty() && (s.back() == '\0' || s.back() == ' ')) s.pop_back();
    size_t z = s.find('\0');
    if (z != std::string::npos) s.resize(z);
    return s;
  }
  std::string userComment(const Entry& e) const {
    if (e.data.size() < 8) return {};
    std::string code(e.data.begin(), e.data.begin() + 8);
    if (startsWith(code, "UNICODE")) {
      std::wstring w;
      for (size_t i = 8; i + 1 < e.data.size(); i += 2) {
        wchar_t c = static_cast<wchar_t>(le ? (e.data[i] | e.data[i + 1] << 8) : (e.data[i] << 8 | e.data[i + 1]));
        if (!c) break;
        w += c;
      }
      return trim(utf8(w));
    }
    std::string s(e.data.begin() + 8, e.data.end());
    size_t z = s.find('\0');
    if (z != std::string::npos) s.resize(z);
    return trim(s);
  }
  std::string display(const Entry& e) const {
    if (e.type == 2) return asciiOf(e);
    if (e.type == 7) {
      // Undefined: show short printable runs as text, otherwise the byte count.
      bool printable = e.count <= 64;
      for (uint8_t c : e.data)
        if (c && (c < 32 || c > 126)) { printable = false; break; }
      if (printable) return asciiOf(e);
      return fmt("(%u bytes)", e.count);
    }
    std::string s;
    uint32_t n = std::min<uint32_t>(e.count, 8);
    for (uint32_t i = 0; i < n; i++) {
      if (i) s += ", ";
      double v = num(e, i);
      if (e.type == 5 || e.type == 10 || e.type == 11 || e.type == 12) s += fmt("%.6g", v);
      else s += fmt("%.0f", v);
    }
    if (e.count > n) s += ", ...";
    return s;
  }

  bool readIfd(uint32_t off, std::vector<Entry>& entries, uint32_t* next = nullptr) {
    uint8_t c[2];
    if (!rd(off, c, 2)) return false;
    uint16_t n = u16(c);
    if (n > 1000) return false;
    std::vector<uint8_t> raw(n * 12u);
    if (!rd(off + 2, raw.data(), raw.size())) return false;
    for (uint16_t i = 0; i < n; i++) {
      const uint8_t* p = raw.data() + i * 12;
      Entry e{u16(p), u16(p + 2), u32(p + 4), {}};
      int ts = typeSize(e.type);
      if (!ts || e.count > (1u << 20)) continue;
      size_t bytes = static_cast<size_t>(ts) * e.count;
      e.data.resize(bytes);
      if (bytes <= 4) memcpy(e.data.data(), p + 8, bytes);
      else if (!rd(u32(p + 8), e.data.data(), bytes)) continue;
      entries.push_back(std::move(e));
    }
    if (next) {
      uint8_t nb[4];
      *next = rd(off + 2 + n * 12u, nb, 4) ? u32(nb) : 0;
    }
    return true;
  }

  void tag(const char* group, const char* name, uint16_t id, const std::string& v) {
    if (!wantTags || v.empty() || v.size() > 400) return;
    out.tags.push_back({group, name ? name : fmt("Tag 0x%04X", id), v});
  }

  void parse() {
    uint8_t h[8];
    if (!rd(0, h, 8)) return;
    if (h[0] == 'I' && h[1] == 'I') le = true;
    else if (h[0] == 'M' && h[1] == 'M') le = false;
    else return;
    if (u16(h + 2) != 42) return;
    std::vector<Entry> ifd0;
    if (!readIfd(u32(h + 4), ifd0)) return;
    Meta& m = out.meta;
    for (auto& e : ifd0) {
      switch (e.tag) {
        case 0x010F: if (m.make.empty()) m.make = asciiOf(e); break;
        case 0x0110: if (m.model.empty()) m.model = asciiOf(e); break;
        case 0x0131: if (m.software.empty()) m.software = asciiOf(e); break;
        case 0x0112: out.orientation = static_cast<int>(num(e)); break;
        case 0x010E: if (m.caption.empty()) m.caption = trim(asciiOf(e)); break;
        case 0x0132: if (!m.taken) m.taken = parseWall(asciiOf(e)); break;
      }
      if (e.tag == 0x8769 || e.tag == 0x8825) continue;
      if (e.tag >= 0x9C9B && e.tag <= 0x9C9F) {
        std::wstring w;
        for (size_t i = 0; i + 1 < e.data.size(); i += 2) {
          wchar_t ch = static_cast<wchar_t>(e.data[i] | e.data[i + 1] << 8);
          if (!ch) break;
          w += ch;
        }
        tag("EXIF", nameOf(kIfd0, e.tag), e.tag, utf8(w));
        if (e.tag == 0x9C9E && m.keywords.empty()) m.keywords = utf8(w);
        continue;
      }
      if (e.tag == 0x0111 || e.tag == 0x0117 || e.tag == 0x0201 || e.tag == 0x0202 || e.tag == 0x02BC ||
          e.tag == 0x83BB || e.tag == 0x8773 || e.tag == 0x014A)
        continue;  // strip offsets, embedded XMP/IPTC/ICC, sub-IFDs
      tag("EXIF", nameOf(kIfd0, e.tag), e.tag, display(e));
    }
    for (auto& e : ifd0) {
      if (e.tag == 0x8769) exif(static_cast<uint32_t>(num(e)));
      if (e.tag == 0x8825) gps(static_cast<uint32_t>(num(e)));
    }
  }

  void exif(uint32_t off) {
    std::vector<Entry> es;
    if (!readIfd(off, es)) return;
    Meta& m = out.meta;
    Wall original = 0, digitized = 0;
    for (auto& e : es) {
      switch (e.tag) {
        case 0x9003: original = parseWall(asciiOf(e)); break;
        case 0x9004: digitized = parseWall(asciiOf(e)); break;
        case 0xA434: if (m.lens.empty()) m.lens = asciiOf(e); break;
        case 0x829D: if (!m.fnumber) m.fnumber = std::round(num(e) * 10) / 10; break;
        case 0x829A: if (m.exposure.empty()) m.exposure = exposureText(num(e)); break;
        case 0x8827: if (!m.iso) m.iso = static_cast<int>(num(e)); break;
        case 0x920A: if (!m.focal) m.focal = std::round(num(e) * 10) / 10; break;
        case 0x9286: if (m.userComment.empty()) m.userComment = userComment(e); break;
        case 0xA002: if (!m.width) m.width = static_cast<int>(num(e)); break;
        case 0xA003: if (!m.height) m.height = static_cast<int>(num(e)); break;
      }
      if (e.tag == 0x927C) { makerNote(e); continue; }
      if (e.tag == 0xA005) continue;
      if (e.tag == 0x9286) { tag("EXIF", "User Comment", e.tag, userComment(e)); continue; }
      if (e.tag == 0x829A) { tag("EXIF", "Exposure Time", e.tag, exposureText(num(e))); continue; }
      tag("EXIF", nameOf(kExif, e.tag), e.tag, display(e));
    }
    if (original) m.taken = original;
    else if (digitized && !m.taken) m.taken = digitized;
  }

  void gps(uint32_t off) {
    std::vector<Entry> es;
    if (!readIfd(off, es)) return;
    double lat = 0, lon = 0, alt = 0;
    bool haveLat = false, haveLon = false, haveAlt = false;
    char latRef = 'N', lonRef = 'E';
    int altRef = 0;
    for (auto& e : es) {
      auto dms = [&](const Entry& x) { return num(x, 0) + num(x, 1) / 60 + num(x, 2) / 3600; };
      switch (e.tag) {
        case 1: if (!e.data.empty()) latRef = static_cast<char>(e.data[0]); break;
        case 2: if (e.count >= 3) { lat = dms(e); haveLat = true; } break;
        case 3: if (!e.data.empty()) lonRef = static_cast<char>(e.data[0]); break;
        case 4: if (e.count >= 3) { lon = dms(e); haveLon = true; } break;
        case 5: altRef = static_cast<int>(num(e)); break;
        case 6: alt = num(e); haveAlt = true; break;
      }
      tag("GPS", nameOf(kGps, e.tag), e.tag, display(e));
    }
    Meta& m = out.meta;
    if (haveLat && haveLon && !(lat == 0 && lon == 0)) {
      m.hasLocation = true;
      m.lat = std::round((latRef == 'S' ? -lat : lat) * 1e6) / 1e6;
      m.lon = std::round((lonRef == 'W' ? -lon : lon) * 1e6) / 1e6;
    }
    if (haveAlt) {
      m.hasAltitude = true;
      m.altitude = std::round((altRef == 1 ? -alt : alt) * 10) / 10;
    }
  }

  void makerNote(const Entry& e) {
    // Apple: "Apple iOS\0" + version(2) + "MM" + IFD at offset 14; offsets are from the note's start.
    if (e.data.size() < 16 || memcmp(e.data.data(), "Apple iOS", 9) != 0) return;
    MemSource ms(e.data.data(), e.data.size());
    MetaResult sub;
    Tiff t{ms, 0, e.data.size(), e.data[12] == 'I', sub, false};
    std::vector<Entry> es;
    if (!t.readIfd(14, es)) return;
    Meta& m = out.meta;
    for (auto& x : es) {
      std::string v = x.type == 2 ? asciiOf(x) : t.display(x);
      if (x.tag == 0x0011 && x.type == 2 && m.contentId.empty()) m.contentId = v;
      if (x.tag == 0x000B && x.type == 2 && m.burstId.empty()) m.burstId = v;
      if (x.type == 7 && x.count > 64) continue;  // opaque blobs
      tag("Apple", nameOf(kApple, x.tag), x.tag, v);
    }
  }
};

void parseTiff(ByteSource& src, uint64_t off, uint64_t len, MetaResult& out, bool wantTags) {
  Tiff t{src, off, len, true, out, wantTags};
  t.parse();
}

// ---- XMP --------------------------------------------------------------------------------
std::string xmlUnescape(std::string s) {
  struct { const char* from; const char* to; } r[] = {{"&lt;", "<"}, {"&gt;", ">"}, {"&quot;", "\""}, {"&apos;", "'"},
                                                       {"&#xA;", "\n"}, {"&#10;", "\n"}, {"&amp;", "&"}};
  for (auto& x : r) {
    size_t p = 0, n = strlen(x.from);
    while ((p = s.find(x.from, p)) != std::string::npos) { s.replace(p, n, x.to); p += strlen(x.to); }
  }
  return s;
}

void parseXmp(std::string_view x, MetaResult& out, bool wantTags) {
  Meta& m = out.meta;
  std::vector<std::string> keywords;
  // Attributes: prefix:Name="value"
  for (size_t i = 0; i < x.size();) {
    size_t eq = x.find("=\"", i);
    if (eq == std::string_view::npos) break;
    size_t a = eq;
    while (a > 0 && (isalnum((unsigned char)x[a - 1]) || x[a - 1] == ':' || x[a - 1] == '_' || x[a - 1] == '-')) a--;
    size_t end = x.find('"', eq + 2);
    if (end == std::string_view::npos) break;
    std::string name(x.substr(a, eq - a)), val = xmlUnescape(std::string(x.substr(eq + 2, end - eq - 2)));
    i = end + 1;
    if (name.find(':') == std::string::npos || startsWith(name, "xmlns") || startsWith(name, "rdf:") ||
        startsWith(name, "x:") || startsWith(name, "xml:"))
      continue;
    if (startsWith(name, "GPano:")) m.panorama = true;
    if (name == "photoshop:Headline" && m.caption.empty()) m.caption = val;
    if (wantTags && !val.empty() && val.size() < 400) out.tags.push_back({"XMP", name, val});
  }
  // Elements: <prefix:Name>text</prefix:Name>, and rdf:li items inside bags/alts.
  for (size_t i = 0; i < x.size();) {
    size_t lt = x.find('<', i);
    if (lt == std::string_view::npos) break;
    size_t gt = x.find('>', lt);
    if (gt == std::string_view::npos) break;
    std::string_view head = x.substr(lt + 1, gt - lt - 1);
    i = gt + 1;
    if (head.empty() || head[0] == '/' || head[0] == '?' || head[0] == '!' || head.back() == '/') continue;
    size_t sp = head.find_first_of(" \t\r\n");
    std::string name(head.substr(0, sp));
    if (name.find(':') == std::string::npos || startsWith(name, "rdf:") || startsWith(name, "x:")) continue;
    std::string close = "</" + name + ">";
    size_t end = x.find(close, i);
    if (end == std::string_view::npos) continue;
    std::string_view body = x.substr(i, end - i);
    std::vector<std::string> values;
    if (body.find("<rdf:li") != std::string_view::npos) {
      for (size_t j = 0; (j = body.find("<rdf:li", j)) != std::string_view::npos;) {
        size_t s = body.find('>', j);
        size_t e = body.find("</rdf:li>", s);
        if (s == std::string_view::npos || e == std::string_view::npos) break;
        if (body[s - 1] != '/') values.push_back(xmlUnescape(trim(body.substr(s + 1, e - s - 1))));
        j = e + 9;
      }
    } else if (body.find('<') == std::string_view::npos) {
      values.push_back(xmlUnescape(trim(body)));
    } else {
      continue;  // a structure; its parts are picked up individually
    }
    std::string joined;
    for (auto& v : values) {
      if (v.empty()) continue;
      if (!joined.empty()) joined += ", ";
      joined += v;
    }
    if (joined.empty()) continue;
    if (startsWith(name, "GPano:")) m.panorama = true;
    if ((name == "dc:description" || name == "dc:title" || name == "photoshop:Headline") && m.caption.empty())
      m.caption = joined;
    if (name == "dc:subject" || name == "lr:hierarchicalSubject")
      for (auto& v : values) keywords.push_back(v);
    if (wantTags && joined.size() < 400) out.tags.push_back({"XMP", name, joined});
    i = end + close.size();
  }
  if (!keywords.empty()) {
    std::set<std::string> seen;
    for (auto& k : split(m.keywords, ',')) seen.insert(lower(trim(k)));
    for (auto& k : keywords) {
      if (k.empty() || !seen.insert(lower(k)).second) continue;
      if (!m.keywords.empty()) m.keywords += ", ";
      m.keywords += k;
    }
  }
}

// ---- IPTC (Photoshop APP13) ---------------------------------------------------------------
void parseIptc(const uint8_t* p, size_t n, MetaResult& out, bool wantTags) {
  // 8BIM resource blocks; 0x0404 holds IPTC-IIM records.
  size_t i = 14;  // "Photoshop 3.0\0"
  while (i + 12 <= n) {
    if (memcmp(p + i, "8BIM", 4) != 0) break;
    uint16_t id = uint16_t(p[i + 4] << 8 | p[i + 5]);
    size_t nameLen = p[i + 6];
    size_t j = i + 6 + ((nameLen + 2) & ~size_t(1));
    if (j + 4 > n) break;
    uint32_t len = uint32_t(p[j]) << 24 | p[j + 1] << 16 | p[j + 2] << 8 | p[j + 3];
    j += 4;
    if (j + len > n) break;
    if (id == 0x0404) {
      std::vector<std::string> kws;
      for (size_t k = j; k + 5 <= j + len && p[k] == 0x1C;) {
        uint8_t rec = p[k + 1], ds = p[k + 2];
        uint16_t l = uint16_t(p[k + 3] << 8 | p[k + 4]);
        if (k + 5 + l > j + len) break;
        std::string v(reinterpret_cast<const char*>(p + k + 5), l);
        if (rec == 2 && ds == 120 && out.meta.caption.empty()) out.meta.caption = trim(v);
        if (rec == 2 && ds == 25) kws.push_back(trim(v));
        if (rec == 2 && wantTags && !v.empty() && ds != 0) {
          const char* nm = ds == 120 ? "Caption" : ds == 25 ? "Keywords" : ds == 5 ? "Object Name" :
                           ds == 80 ? "By-line" : ds == 90 ? "City" : ds == 101 ? "Country" : nullptr;
          out.tags.push_back({"IPTC", nm ? nm : fmt("2:%d", ds), trim(v)});
        }
        k += 5 + l;
      }
      for (auto& k : kws) {
        if (!out.meta.keywords.empty()) out.meta.keywords += ", ";
        out.meta.keywords += k;
      }
    }
    i = j + ((len + 1) & ~uint32_t(1));
  }
}

// ---- JPEG -------------------------------------------------------------------------------
void parseJpeg(ByteSource& src, MetaResult& out, bool wantTags) {
  uint64_t off = 2, total = src.size();
  while (off + 4 <= total) {
    uint8_t h[4];
    if (!src.read(off, h, 4) || h[0] != 0xFF) break;
    uint8_t marker = h[1];
    if (marker == 0xD8 || (marker >= 0xD0 && marker <= 0xD7) || marker == 0x01) { off += 2; continue; }
    if (marker == 0xDA || marker == 0xD9) break;  // image data: no more metadata
    uint16_t len = uint16_t(h[2] << 8 | h[3]);
    if (len < 2) break;
    uint64_t body = off + 4, blen = len - 2u;
    if (marker == 0xE1 && blen > 6) {
      char sig[29] = {};
      src.read(body, sig, std::min<size_t>(29, blen));
      if (memcmp(sig, "Exif\0\0", 6) == 0) parseTiff(src, body + 6, blen - 6, out, wantTags);
      else if (blen > 29 && memcmp(sig, "http://ns.adobe.com/xap/1.0/", 28) == 0) {
        std::string x(blen - 29, '\0');
        if (src.read(body + 29, x.data(), x.size())) parseXmp(x, out, wantTags);
      }
    } else if (marker == 0xED && blen > 14) {
      Bytes b(blen);
      if (src.read(body, b.data(), b.size()) && memcmp(b.data(), "Photoshop 3.0", 13) == 0)
        parseIptc(b.data(), b.size(), out, wantTags);
    } else if ((marker == 0xC0 || marker == 0xC1 || marker == 0xC2) && blen >= 5) {
      uint8_t sof[5];
      if (src.read(body, sof, 5) && !out.meta.width) {
        out.meta.height = sof[1] << 8 | sof[2];
        out.meta.width = sof[3] << 8 | sof[4];
      }
    }
    off = body + blen;
  }
}

// ---- PNG --------------------------------------------------------------------------------
void parsePng(ByteSource& src, MetaResult& out, bool wantTags) {
  uint64_t off = 8, total = src.size();
  while (off + 12 <= total) {
    uint8_t h[8];
    if (!src.read(off, h, 8)) break;
    uint32_t len = uint32_t(h[0]) << 24 | h[1] << 16 | h[2] << 8 | h[3];
    std::string type(reinterpret_cast<char*>(h + 4), 4);
    uint64_t body = off + 8;
    if (body + len > total) break;
    if (type == "IHDR" && len >= 8) {
      uint8_t d[8];
      src.read(body, d, 8);
      out.meta.width = int(uint32_t(d[0]) << 24 | d[1] << 16 | d[2] << 8 | d[3]);
      out.meta.height = int(uint32_t(d[4]) << 24 | d[5] << 16 | d[6] << 8 | d[7]);
    } else if (type == "eXIf") {
      parseTiff(src, body, len, out, wantTags);
    } else if (type == "iTXt" && len < (8u << 20)) {
      std::string t(len, '\0');
      if (src.read(body, t.data(), len) && startsWith(t, "XML:com.adobe.xmp")) {
        size_t p = t.find('<');
        if (p != std::string::npos) parseXmp(std::string_view(t).substr(p), out, wantTags);
      }
    } else if (type == "IDAT" || type == "IEND") {
      if (type == "IEND") break;
    }
    off = body + len + 4;
  }
}

// ---- ISO base media (HEIF and QuickTime) ---------------------------------------------------
struct Box {
  std::string type;
  uint64_t body = 0, end = 0;
};
bool nextBox(ByteSource& src, uint64_t& off, uint64_t end, Box& b) {
  if (off + 8 > end) return false;
  uint8_t h[16];
  if (!src.read(off, h, 8)) return false;
  uint64_t size = uint32_t(h[0]) << 24 | h[1] << 16 | h[2] << 8 | h[3];
  b.type.assign(reinterpret_cast<char*>(h + 4), 4);
  uint64_t hdr = 8;
  if (size == 1) {
    if (!src.read(off + 8, h + 8, 8)) return false;
    size = 0;
    for (int i = 8; i < 16; i++) size = size << 8 | h[i];
    hdr = 16;
  } else if (size == 0) {
    size = end - off;
  }
  if (size < hdr || off + size > end) return false;
  b.body = off + hdr;
  b.end = off + size;
  off += size;
  return true;
}
uint32_t be32(const uint8_t* p) { return uint32_t(p[0]) << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
uint16_t be16(const uint8_t* p) { return uint16_t(p[0] << 8 | p[1]); }
uint64_t beN(const uint8_t* p, int n) {
  uint64_t v = 0;
  for (int i = 0; i < n; i++) v = v << 8 | p[i];
  return v;
}

void parseHeif(ByteSource& src, const Box& meta, MetaResult& out, bool wantTags) {
  // meta is a full box: 4 bytes of version/flags first.
  struct Item { uint32_t id = 0; std::string type, contentType; };
  struct Loc { uint32_t id; int method; uint64_t base; std::vector<std::pair<uint64_t, uint64_t>> ext; };
  std::vector<Item> items;
  std::vector<Loc> locs;
  uint64_t off = meta.body + 4;
  Box b;
  while (nextBox(src, off, meta.end, b)) {
    if (b.type == "iinf") {
      uint8_t vh[4];
      src.read(b.body, vh, 4);
      uint64_t o = b.body + 4 + (vh[0] == 0 ? 2 : 4);
      Box e;
      while (nextBox(src, o, b.end, e)) {
        if (e.type != "infe") continue;
        size_t n = static_cast<size_t>(std::min<uint64_t>(e.end - e.body, 512));
        Bytes d(n);
        if (!src.read(e.body, d.data(), n) || n < 12) continue;
        int ver = d[0];
        if (ver < 2) continue;
        Item it;
        size_t p = 4;
        if (ver == 2) { it.id = be16(&d[p]); p += 2; } else { it.id = be32(&d[p]); p += 4; }
        p += 2;  // protection index
        it.type.assign(reinterpret_cast<char*>(&d[p]), 4);
        p += 4;
        size_t z = p;
        while (z < n && d[z]) z++;  // item name
        p = z + 1;
        if (it.type == "mime" && p < n) {
          z = p;
          while (z < n && d[z]) z++;
          it.contentType.assign(reinterpret_cast<char*>(&d[p]), z - p);
        }
        items.push_back(it);
      }
    } else if (b.type == "iloc") {
      size_t n = static_cast<size_t>(std::min<uint64_t>(b.end - b.body, 1 << 20));
      Bytes d(n);
      if (!src.read(b.body, d.data(), n) || n < 8) continue;
      int ver = d[0];
      int offSize = d[4] >> 4, lenSize = d[4] & 15, baseSize = d[5] >> 4, idxSize = ver >= 1 ? d[5] & 15 : 0;
      size_t p = 6;
      uint32_t count;
      if (ver < 2) { count = be16(&d[p]); p += 2; } else { count = be32(&d[p]); p += 4; }
      for (uint32_t k = 0; k < count && p < n; k++) {
        Loc l{};
        if (ver < 2) { l.id = be16(&d[p]); p += 2; } else { l.id = be32(&d[p]); p += 4; }
        if (ver >= 1) { l.method = d[p + 1] & 15; p += 2; }
        p += 2;  // data reference index
        if (p + baseSize + 2 > n) break;
        l.base = beN(&d[p], baseSize);
        p += baseSize;
        uint16_t ec = be16(&d[p]);
        p += 2;
        for (uint16_t x = 0; x < ec; x++) {
          if (p + idxSize + offSize + lenSize > n) break;
          p += idxSize;
          uint64_t eo = beN(&d[p], offSize);
          p += offSize;
          uint64_t el = beN(&d[p], lenSize);
          p += lenSize;
          l.ext.push_back({eo, el});
        }
        locs.push_back(std::move(l));
      }
    }
  }
  for (auto& it : items) {
    bool exif = it.type == "Exif";
    bool xmp = it.type == "mime" && it.contentType.find("rdf+xml") != std::string::npos;
    if (!exif && !xmp) continue;
    for (auto& l : locs) {
      if (l.id != it.id || l.method != 0 || l.ext.empty()) continue;
      uint64_t start = l.base + l.ext[0].first, len = l.ext[0].second;
      if (!len) len = src.size() - start;
      if (len > (16u << 20)) break;
      if (exif) {
        uint8_t h[4];
        if (!src.read(start, h, 4)) break;
        uint32_t skip = be32(h);
        if (4 + skip < len) parseTiff(src, start + 4 + skip, len - 4 - skip, out, wantTags);
      } else {
        std::string x(len, '\0');
        if (src.read(start, x.data(), x.size())) parseXmp(x, out, wantTags);
      }
      break;
    }
  }
}

// QuickTime: 1904 epoch, UTC.
Wall wallFromMac1904(uint64_t secs) {
  if (secs < 2082844800ull + 86400) return 0;
  uint64_t unix = secs - 2082844800ull;
  // seconds since 1970 UTC -> FILETIME -> local wall time
  ULARGE_INTEGER u;
  u.QuadPart = (unix + 11644473600ull) * 10000000ull;
  FILETIME ft{u.LowPart, u.HighPart};
  return wallFromFileTime(ft);
}

struct QtState {
  std::vector<std::string> keys;
  bool videoTrack = false;
  int trackW = 0, trackH = 0;
  bool rotated = false;
};

void qtString(MetaResult& out, const std::string& key, const std::string& v, bool wantTags) {
  Meta& m = out.meta;
  std::string k = lower(key);
  if (k.find("creationdate") != std::string::npos || k == "\xa9" "day") {
    Wall w = parseWall(v);
    if (w && (!m.taken || k.find("creationdate") != std::string::npos)) m.taken = w;
  } else if (k.find("location.iso6709") != std::string::npos || k == "\xa9xyz") {
    double lat, lon, alt;
    bool hasAlt = false;
    alt = 0;
    if (!m.hasLocation && parseIso6709(v, lat, lon, &alt)) {
      m.hasLocation = true;
      m.lat = lat;
      m.lon = lon;
      hasAlt = alt != 0;
      if (hasAlt && !m.hasAltitude) { m.hasAltitude = true; m.altitude = alt; }
    }
  } else if (endsWith(k, ".make") || k == "\xa9mak") { if (m.make.empty()) m.make = v; }
  else if (endsWith(k, ".model") || k == "\xa9mod") { if (m.model.empty()) m.model = v; }
  else if (endsWith(k, ".software") || k == "\xa9swr") { if (m.software.empty()) m.software = v; }
  else if (k.find("content.identifier") != std::string::npos) { if (m.contentId.empty()) m.contentId = v; }
  else if (endsWith(k, ".description") || k == "\xa9" "des") { if (m.caption.empty()) m.caption = v; }
  else if (endsWith(k, ".keywords")) { if (m.keywords.empty()) m.keywords = v; }
  else if (endsWith(k, ".camera.lens_model")) { if (m.lens.empty()) m.lens = v; }
  if (wantTags && !v.empty() && v.size() < 400) {
    std::string name = key;
    if (!name.empty() && (unsigned char)name[0] == 0xA9) name = "(c)" + name.substr(1);
    out.tags.push_back({"QuickTime", name, v});
  }
}

void walkQt(ByteSource& src, uint64_t off, uint64_t end, MetaResult& out, QtState& st, bool wantTags, int depth) {
  if (depth > 8) return;
  Box b;
  while (nextBox(src, off, end, b)) {
    const std::string& t = b.type;
    if (t == "trak") {
      QtState ts;
      ts.keys = st.keys;
      walkQt(src, b.body, b.end, out, ts, wantTags, depth + 1);
      if (ts.videoTrack && ts.trackW > 0 && !out.meta.width) {
        out.meta.width = ts.rotated ? ts.trackH : ts.trackW;
        out.meta.height = ts.rotated ? ts.trackW : ts.trackH;
      }
    } else if (t == "mdia" || t == "udta" || t == "minf" || t == "stbl") {
      walkQt(src, b.body, b.end, out, st, wantTags, depth + 1);
    } else if (t == "meta") {
      // QuickTime 'meta' is a plain container; ISO 'meta' (in udta) is a full box.
      uint8_t peek[8];
      uint64_t start = b.body;
      if (src.read(b.body, peek, 8) && memcmp(peek + 4, "hdlr", 4) != 0) start += 4;
      walkQt(src, start, b.end, out, st, wantTags, depth + 1);
    } else if (t == "hdlr") {
      uint8_t h[12];
      if (src.read(b.body, h, 12) && memcmp(h + 8, "vide", 4) == 0) st.videoTrack = true;
    } else if (t == "mvhd") {
      uint8_t h[32];
      if (!src.read(b.body, h, std::min<uint64_t>(32, b.end - b.body))) continue;
      uint64_t created, timescale, duration;
      if (h[0] == 1) {
        created = beN(h + 4, 8);
        timescale = be32(h + 20);
        duration = beN(h + 24, 8);
      } else {
        created = be32(h + 4);
        timescale = be32(h + 12);
        duration = be32(h + 16);
      }
      if (timescale && !out.meta.duration) out.meta.duration = double(duration) / double(timescale);
      Wall w = wallFromMac1904(created);
      if (w && !out.meta.taken) out.meta.taken = w;
      if (wantTags) {
        out.tags.push_back({"QuickTime", "Duration", fmt("%.2f s", double(duration) / double(timescale ? timescale : 1))});
        if (w) out.tags.push_back({"QuickTime", "Created", isoText(w)});
      }
    } else if (t == "tkhd") {
      uint8_t h[92];
      uint64_t n = std::min<uint64_t>(92, b.end - b.body);
      if (!src.read(b.body, h, n) || n < 84) continue;
      size_t mat = h[0] == 1 ? 52 : 40;
      size_t wh = mat + 36;
      if (wh + 8 > n) continue;
      int32_t a = static_cast<int32_t>(be32(h + mat)), bb = static_cast<int32_t>(be32(h + mat + 4));
      st.rotated = a == 0 && bb != 0;
      st.trackW = static_cast<int>(be32(h + wh) >> 16);
      st.trackH = static_cast<int>(be32(h + wh + 4) >> 16);
    } else if (t == "keys") {
      uint8_t h[8];
      if (!src.read(b.body, h, 8)) continue;
      uint32_t count = be32(h + 4);
      uint64_t o = b.body + 8;
      st.keys.clear();
      for (uint32_t i = 0; i < count && o + 8 <= b.end; i++) {
        uint8_t kh[8];
        if (!src.read(o, kh, 8)) break;
        uint32_t ks = be32(kh);
        if (ks < 8 || o + ks > b.end) break;
        std::string name(ks - 8, '\0');
        src.read(o + 8, name.data(), name.size());
        st.keys.push_back(name);
        o += ks;
      }
    } else if (t == "ilst") {
      uint64_t o = b.body;
      Box item;
      while (nextBox(src, o, b.end, item)) {
        std::string key;
        uint8_t raw[4];
        memcpy(raw, item.type.data(), 4);
        uint32_t idx = be32(raw);
        if (idx >= 1 && idx <= st.keys.size()) key = st.keys[idx - 1];
        else key = item.type;
        uint64_t io = item.body;
        Box d;
        while (nextBox(src, io, item.end, d)) {
          if (d.type != "data" || d.end - d.body < 8 || d.end - d.body > 4096) continue;
          Bytes v(static_cast<size_t>(d.end - d.body));
          src.read(d.body, v.data(), v.size());
          uint32_t type = be32(v.data()) & 0xFFFFFF;
          if (type == 1) qtString(out, key, std::string(v.begin() + 8, v.end()), wantTags);
          else if (type == 23 && v.size() >= 12) {
            float f;
            uint32_t x = be32(&v[8]);
            memcpy(&f, &x, 4);
            if (wantTags) out.tags.push_back({"QuickTime", key, fmt("%g", f)});
          } else if ((type == 21 || type == 22) && wantTags && v.size() > 8 && v.size() <= 16) {
            out.tags.push_back({"QuickTime", key, std::to_string(beN(&v[8], static_cast<int>(v.size() - 8)))});
          }
        }
      }
    } else if (!t.empty() && (unsigned char)t[0] == 0xA9 && b.end - b.body >= 4 && b.end - b.body < 4096) {
      // udta classic string: size(2) language(2) text
      Bytes v(static_cast<size_t>(b.end - b.body));
      src.read(b.body, v.data(), v.size());
      uint16_t len = be16(v.data());
      if (4u + len <= v.size()) qtString(out, t, std::string(v.begin() + 4, v.begin() + 4 + len), wantTags);
    }
  }
}

}  // namespace

MetaResult readMeta(ByteSource& src, const std::string& ext, bool wantTags) {
  MetaResult out;
  uint8_t h[16] = {};
  if (!src.read(0, h, std::min<uint64_t>(16, src.size()))) return out;
  try {
    if (h[0] == 0xFF && h[1] == 0xD8) parseJpeg(src, out, wantTags);
    else if (memcmp(h, "\x89PNG", 4) == 0) parsePng(src, out, wantTags);
    else if ((h[0] == 'I' && h[1] == 'I' && h[2] == 42) || (h[0] == 'M' && h[1] == 'M' && h[3] == 42))
      parseTiff(src, 0, src.size(), out, wantTags);
    else if (memcmp(h + 4, "ftyp", 4) == 0 || memcmp(h + 4, "wide", 4) == 0 || memcmp(h + 4, "mdat", 4) == 0 ||
             memcmp(h + 4, "moov", 4) == 0 || memcmp(h + 4, "free", 4) == 0) {
      std::string brand(reinterpret_cast<char*>(h + 8), 4);
      bool heif = memcmp(h + 4, "ftyp", 4) == 0 &&
                  (brand == "heic" || brand == "heix" || brand == "mif1" || brand == "heim" || brand == "heis" ||
                   brand == "hevc" || brand == "avif" || brand == "msf1");
      uint64_t off = 0;
      Box b;
      QtState st;
      while (nextBox(src, off, src.size(), b)) {
        if (b.type == "meta" && heif) parseHeif(src, b, out, wantTags);
        else if (b.type == "moov") walkQt(src, b.body, b.end, out, st, wantTags, 0);
        else if (b.type == "meta") {
          QtState ms;
          walkQt(src, b.body + 4, b.end, out, ms, wantTags, 1);
        }
      }
    }
  } catch (...) {
  }
  (void)ext;
  Meta& m = out.meta;
  // Pixel dimensions are recorded before rotation; report them as the viewer sees them.
  if (out.orientation >= 5 && out.orientation <= 8 && m.width > 0) std::swap(m.width, m.height);
  m.complete = true;
  return out;
}

}  // namespace cr
