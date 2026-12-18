#include "plist.h"

#include <cstring>

namespace cr {

static const Plist kNull;

const Plist& Plist::operator[](const std::string& k) const {
  if (type != Dict) return kNull;
  auto it = d.find(k);
  return it == d.end() ? kNull : it->second;
}
const Plist& Plist::operator[](size_t n) const { return type == Array && n < a.size() ? a[n] : kNull; }

// ---- base64 -------------------------------------------------------------------------------
static const char kB64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
std::string base64Encode(std::string_view s) {
  std::string out;
  out.reserve((s.size() + 2) / 3 * 4);
  size_t i = 0;
  for (; i + 2 < s.size(); i += 3) {
    uint32_t v = (uint8_t(s[i]) << 16) | (uint8_t(s[i + 1]) << 8) | uint8_t(s[i + 2]);
    out += kB64[v >> 18];
    out += kB64[(v >> 12) & 63];
    out += kB64[(v >> 6) & 63];
    out += kB64[v & 63];
  }
  if (i < s.size()) {
    uint32_t v = uint8_t(s[i]) << 16;
    if (i + 1 < s.size()) v |= uint8_t(s[i + 1]) << 8;
    out += kB64[v >> 18];
    out += kB64[(v >> 12) & 63];
    out += i + 1 < s.size() ? kB64[(v >> 6) & 63] : '=';
    out += '=';
  }
  return out;
}
std::string base64Decode(std::string_view s) {
  int map[256];
  for (int& m : map) m = -1;
  for (int i = 0; i < 64; i++) map[uint8_t(kB64[i])] = i;
  std::string out;
  uint32_t acc = 0;
  int bits = 0;
  for (char c : s) {
    int v = map[uint8_t(c)];
    if (v < 0) continue;
    acc = (acc << 6) | v;
    bits += 6;
    if (bits >= 8) {
      bits -= 8;
      out += static_cast<char>((acc >> bits) & 255);
    }
  }
  return out;
}

// ---- binary -------------------------------------------------------------------------------
namespace {
struct BReader {
  const uint8_t* p;
  size_t n;
  int offSize = 0, refSize = 0;
  uint64_t count = 0, top = 0, table = 0;
  int depth = 0;

  uint64_t be(size_t at, int len) const {
    uint64_t v = 0;
    for (int i = 0; i < len; i++) v = (v << 8) | p[at + i];
    return v;
  }
  bool offsetOf(uint64_t obj, size_t& at) const {
    if (obj >= count) return false;
    size_t o = static_cast<size_t>(table + obj * offSize);
    if (o + offSize > n) return false;
    at = static_cast<size_t>(be(o, offSize));
    return at < n - 32;
  }
  bool lengthOf(size_t& at, size_t& len) const {
    uint8_t m = p[at] & 15;
    at++;
    if (m != 15) { len = m; return true; }
    if (at >= n) return false;
    uint8_t im = p[at];
    if ((im >> 4) != 1) return false;
    int bytes = 1 << (im & 15);
    if (at + 1 + bytes > n) return false;
    len = static_cast<size_t>(be(at + 1, bytes));
    at += 1 + bytes;
    return true;
  }
  bool read(uint64_t obj, Plist& out) {
    if (++depth > 64) return false;
    struct D { int& d; ~D() { d--; } } guard{depth};
    size_t at;
    if (!offsetOf(obj, at)) return false;
    uint8_t m = p[at];
    switch (m >> 4) {
      case 0:
        out.type = m == 8 || m == 9 ? Plist::Bool : Plist::Null;
        out.b = m == 9;
        return true;
      case 1: {
        int len = 1 << (m & 15);
        if (at + 1 + len > n) return false;
        out.type = Plist::Int;
        uint64_t v = be(at + 1, std::min(len, 8));
        out.i = len < 8 ? static_cast<int64_t>(v) : static_cast<int64_t>(v);
        return true;
      }
      case 2: {
        int len = 1 << (m & 15);
        if (at + 1 + len > n) return false;
        out.type = Plist::Real;
        uint64_t v = be(at + 1, len);
        if (len == 4) { uint32_t u = static_cast<uint32_t>(v); float f; memcpy(&f, &u, 4); out.r = f; }
        else { double dd; memcpy(&dd, &v, 8); out.r = dd; }
        return true;
      }
      case 3: {
        if (at + 9 > n) return false;
        out.type = Plist::Date;
        uint64_t v = be(at + 1, 8);
        memcpy(&out.r, &v, 8);
        return true;
      }
      case 4: case 5: case 6: {
        size_t len;
        if (!lengthOf(at, len)) return false;
        size_t bytes = (m >> 4) == 6 ? len * 2 : len;
        if (at + bytes > n) return false;
        out.type = (m >> 4) == 4 ? Plist::Data : Plist::String;
        if ((m >> 4) == 6) {
          std::wstring w(len, L'\0');
          for (size_t i = 0; i < len; i++) w[i] = static_cast<wchar_t>((p[at + 2 * i] << 8) | p[at + 2 * i + 1]);
          out.s = utf8(w);
        } else {
          out.s.assign(reinterpret_cast<const char*>(p + at), bytes);
        }
        return true;
      }
      case 8: {
        int len = (m & 15) + 1;
        if (at + 1 + len > n) return false;
        out.type = Plist::Uid;
        out.i = static_cast<int64_t>(be(at + 1, len));
        return true;
      }
      case 10: case 12: case 13: {
        size_t len;
        if (!lengthOf(at, len)) return false;
        bool dict = (m >> 4) == 13;
        size_t refs = dict ? len * 2 : len;
        if (at + refs * refSize > n) return false;
        if (dict) {
          out.type = Plist::Dict;
          for (size_t i = 0; i < len; i++) {
            Plist k, v;
            if (!read(be(at + i * refSize, refSize), k) || !read(be(at + (len + i) * refSize, refSize), v)) return false;
            out.d[k.s] = std::move(v);
          }
        } else {
          out.type = Plist::Array;
          out.a.resize(len);
          for (size_t i = 0; i < len; i++)
            if (!read(be(at + i * refSize, refSize), out.a[i])) return false;
        }
        return true;
      }
    }
    return false;
  }
};

// ---- XML ------------------------------------------------------------------------------------
struct XReader {
  const char* p;
  const char* e;

  void ws() { while (p < e && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) p++; }
  // Skips <?xml ...?>, <!DOCTYPE ...>, comments; leaves p at the next element's '<'.
  bool nextTag(std::string& name, bool& closing, bool& empty) {
    for (;;) {
      while (p < e && *p != '<') p++;
      if (p >= e) return false;
      if (e - p >= 4 && !strncmp(p, "<!--", 4)) {
        const char* c = strstr(p, "-->");
        if (!c || c >= e) return false;
        p = c + 3;
        continue;
      }
      if (p[1] == '?' || p[1] == '!') {
        while (p < e && *p != '>') p++;
        p++;
        continue;
      }
      break;
    }
    p++;
    closing = *p == '/';
    if (closing) p++;
    const char* s = p;
    while (p < e && *p != '>' && *p != ' ' && *p != '/' && *p != '\t' && *p != '\n' && *p != '\r') p++;
    name.assign(s, p - s);
    while (p < e && *p != '>') p++;
    empty = p > s && p[-1] == '/';
    if (p < e) p++;
    return true;
  }
  std::string textUntilClose() {
    const char* s = p;
    while (p < e && *p != '<') p++;
    std::string raw(s, p - s), out;
    for (size_t i = 0; i < raw.size(); i++) {
      if (raw[i] != '&') { out += raw[i]; continue; }
      size_t semi = raw.find(';', i);
      if (semi == std::string::npos) { out += raw[i]; continue; }
      std::string ent = raw.substr(i + 1, semi - i - 1);
      if (ent == "amp") out += '&';
      else if (ent == "lt") out += '<';
      else if (ent == "gt") out += '>';
      else if (ent == "quot") out += '"';
      else if (ent == "apos") out += '\'';
      else if (!ent.empty() && ent[0] == '#') {
        unsigned long cp = ent.size() > 1 && (ent[1] == 'x' || ent[1] == 'X') ? strtoul(ent.c_str() + 2, nullptr, 16)
                                                                             : strtoul(ent.c_str() + 1, nullptr, 10);
        std::wstring w;
        if (cp >= 0x10000) { cp -= 0x10000; w += wchar_t(0xD800 + (cp >> 10)); w += wchar_t(0xDC00 + (cp & 0x3FF)); }
        else w += wchar_t(cp);
        out += utf8(w);
      } else {
        out += '&' + ent + ';';
      }
      i = semi;
    }
    // skip the closing tag
    std::string n;
    bool c, em;
    nextTag(n, c, em);
    return out;
  }
  bool value(const std::string& tag, bool empty, Plist& out, int depth) {
    if (depth > 64) return false;
    if (tag == "dict") {
      out.type = Plist::Dict;
      if (empty) return true;
      for (;;) {
        std::string n;
        bool c, em;
        if (!nextTag(n, c, em)) return false;
        if (c && n == "dict") return true;
        if (n != "key") return false;
        std::string key = em ? std::string() : textUntilClose();
        if (!nextTag(n, c, em) || c) return false;
        Plist v;
        if (!value(n, em, v, depth + 1)) return false;
        out.d[key] = std::move(v);
      }
    }
    if (tag == "array") {
      out.type = Plist::Array;
      if (empty) return true;
      for (;;) {
        std::string n;
        bool c, em;
        if (!nextTag(n, c, em)) return false;
        if (c && n == "array") return true;
        Plist v;
        if (!value(n, em, v, depth + 1)) return false;
        out.a.push_back(std::move(v));
      }
    }
    if (tag == "true" || tag == "false") {
      out.type = Plist::Bool;
      out.b = tag == "true";
      if (!empty) textUntilClose();
      return true;
    }
    std::string t = empty ? std::string() : textUntilClose();
    if (tag == "string") { out.type = Plist::String; out.s = t; return true; }
    if (tag == "integer") { out.type = Plist::Int; out.i = _strtoi64(trim(t).c_str(), nullptr, 10); return true; }
    if (tag == "real") { out.type = Plist::Real; out.r = strtod(trim(t).c_str(), nullptr); return true; }
    if (tag == "data") { out.type = Plist::Data; out.s = base64Decode(t); return true; }
    if (tag == "date") {
      out.type = Plist::Date;
      Wall w = parseWall(trim(t));  // ISO 8601, UTC
      out.r = w ? static_cast<double>(w - 978307200) : 0;
      return true;
    }
    return false;
  }
};

void xmlEscape(std::string& o, const std::string& s) {
  for (char c : s) {
    if (c == '&') o += "&amp;";
    else if (c == '<') o += "&lt;";
    else if (c == '>') o += "&gt;";
    else o += c;
  }
}
void writeXml(std::string& o, const Plist& p, int ind) {
  std::string pad(ind, '\t');
  switch (p.type) {
    case Plist::Null: o += pad + "<string></string>\n"; break;
    case Plist::Bool: o += pad + (p.b ? "<true/>\n" : "<false/>\n"); break;
    case Plist::Int: case Plist::Uid: o += pad + "<integer>" + std::to_string(p.i) + "</integer>\n"; break;
    case Plist::Real: o += pad + "<real>" + fmt("%.17g", p.r) + "</real>\n"; break;
    case Plist::Date: {
      Civil c = civil(static_cast<Wall>(p.r) + 978307200);
      o += pad + fmt("<date>%04d-%02d-%02dT%02d:%02d:%02dZ</date>\n", c.y, c.mo, c.d, c.h, c.mi, c.s);
      break;
    }
    case Plist::Data: o += pad + "<data>" + base64Encode(p.s) + "</data>\n"; break;
    case Plist::String: o += pad + "<string>"; xmlEscape(o, p.s); o += "</string>\n"; break;
    case Plist::Array:
      o += pad + "<array>\n";
      for (auto& v : p.a) writeXml(o, v, ind + 1);
      o += pad + "</array>\n";
      break;
    case Plist::Dict:
      o += pad + "<dict>\n";
      for (auto& kv : p.d) {
        o += pad + "\t<key>";
        xmlEscape(o, kv.first);
        o += "</key>\n";
        writeXml(o, kv.second, ind + 1);
      }
      o += pad + "</dict>\n";
      break;
  }
}

Plist resolve(const Plist& objects, const Plist& ref, int depth) {
  if (depth > 48) return {};
  if (ref.type != Plist::Uid) return ref;
  const Plist& o = objects[static_cast<size_t>(ref.i)];
  if (o.type == Plist::String && o.s == "$null") return {};
  if (o.type != Plist::Dict) return o;
  std::string cls;
  if (o.has("$class")) cls = objects[static_cast<size_t>(o["$class"].i)]["$classname"].text();
  if (o.has("NS.keys") && o.has("NS.objects")) {
    Plist d = Plist::dict();
    const Plist& ks = o["NS.keys"];
    const Plist& vs = o["NS.objects"];
    for (size_t i = 0; i < ks.a.size() && i < vs.a.size(); i++) {
      Plist k = resolve(objects, ks.a[i], depth + 1);
      d.d[k.type == Plist::String ? k.s : std::to_string(k.i)] = resolve(objects, vs.a[i], depth + 1);
    }
    return d;
  }
  if (o.has("NS.objects")) {
    Plist a = Plist::array();
    for (auto& v : o["NS.objects"].a) a.a.push_back(resolve(objects, v, depth + 1));
    return a;
  }
  if (o.has("NS.string")) return Plist::str(o["NS.string"].text());
  if (o.has("NS.bytes")) return Plist::data(o["NS.bytes"].s);
  if (o.has("NS.time")) { Plist t; t.type = Plist::Date; t.r = o["NS.time"].real(); return t; }
  Plist d = Plist::dict();
  for (auto& kv : o.d) {
    if (kv.first == "$class") continue;
    d.d[kv.first] = resolve(objects, kv.second, depth + 1);
  }
  if (!cls.empty()) d.d["$class"] = Plist::str(cls);
  return d;
}
}  // namespace

bool parsePlist(const void* data, size_t n, Plist& out) {
  out = Plist{};
  const uint8_t* p = static_cast<const uint8_t*>(data);
  if (n >= 40 && !memcmp(p, "bplist00", 8)) {
    BReader r{p, n};
    const uint8_t* t = p + n - 32;
    r.offSize = t[6];
    r.refSize = t[7];
    r.count = r.be(n - 24, 8);
    r.top = r.be(n - 16, 8);
    r.table = r.be(n - 8, 8);
    if (r.offSize < 1 || r.offSize > 8 || r.refSize < 1 || r.refSize > 8 || r.table >= n || r.count > n) return false;
    return r.read(r.top, out);
  }
  XReader x{static_cast<const char*>(data), static_cast<const char*>(data) + n};
  std::string tag;
  bool c, em;
  while (x.nextTag(tag, c, em)) {
    if (tag == "plist" && !c) continue;
    if (c) return false;
    return x.value(tag, em, out, 0);
  }
  return false;
}

std::string toXmlPlist(const Plist& p) {
  std::string o =
      "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
      "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n<plist version=\"1.0\">\n";
  writeXml(o, p, 0);
  o += "</plist>\n";
  return o;
}

Plist unarchive(const Plist& archive) {
  const Plist& objects = archive["$objects"];
  const Plist& top = archive["$top"];
  if (objects.type != Plist::Array || top.type != Plist::Dict) return archive;
  Plist root = top.has("root") ? top["root"] : top.d.begin()->second;
  return resolve(objects, root, 0);
}

}  // namespace cr
