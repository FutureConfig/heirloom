#pragma once
// Property lists: Apple's XML and binary ("bplist00") formats, read and (XML) written.
// Used for the iPhone's usbmux/lockdown protocols, pairing records, and the archived objects
// Photos keeps in its database (place names). NSKeyedArchiver graphs can be flattened with
// unarchive().
#include "util.h"

#include <map>
#include <memory>

namespace cr {

struct Plist {
  enum Type { Null, Bool, Int, Real, Date, Data, String, Array, Dict, Uid } type = Null;
  bool b = false;
  int64_t i = 0;       // Int, Uid
  double r = 0;        // Real; Date as seconds since 2001-01-01 UTC
  std::string s;       // String (UTF-8), Data (raw bytes)
  std::vector<Plist> a;
  std::map<std::string, Plist> d;

  static Plist str(std::string v) { Plist p; p.type = String; p.s = std::move(v); return p; }
  static Plist integer(int64_t v) { Plist p; p.type = Int; p.i = v; return p; }
  static Plist boolean(bool v) { Plist p; p.type = Bool; p.b = v; return p; }
  static Plist data(std::string v) { Plist p; p.type = Data; p.s = std::move(v); return p; }
  static Plist dict() { Plist p; p.type = Dict; return p; }
  static Plist array() { Plist p; p.type = Array; return p; }

  const Plist& operator[](const std::string& k) const;
  const Plist& operator[](size_t n) const;
  Plist& set(const std::string& k, Plist v) { type = Dict; d[k] = std::move(v); return *this; }
  bool has(const std::string& k) const { return type == Dict && d.count(k); }
  bool isNull() const { return type == Null; }
  std::string text(const std::string& dflt = {}) const { return type == String ? s : dflt; }
  int64_t num(int64_t dflt = 0) const { return type == Int || type == Uid ? i : type == Real ? static_cast<int64_t>(r) : type == Bool ? b : dflt; }
  double real(double dflt = 0) const { return type == Real || type == Date ? r : type == Int ? static_cast<double>(i) : dflt; }
};

/** XML or binary, whichever the bytes are. */
bool parsePlist(const void* p, size_t n, Plist& out);
inline bool parsePlist(const std::string& s, Plist& out) { return parsePlist(s.data(), s.size(), out); }
std::string toXmlPlist(const Plist& p);

/** Resolves an NSKeyedArchiver archive into plain dictionaries/arrays/strings. Objects keep
 *  their class name under "$class". */
Plist unarchive(const Plist& archive);

std::string base64Encode(std::string_view s);
std::string base64Decode(std::string_view s);

}  // namespace cr
