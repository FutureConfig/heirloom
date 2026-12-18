#pragma once
// A thin wrapper over Windows' own SQLite (winsqlite3.dll, part of Windows 10 and 11), used to
// read copies of Apple's Photos databases on this PC.
#include "util.h"

#include <winsqlite/winsqlite3.h>

namespace cr {

class Stmt {
 public:
  Stmt() = default;
  Stmt(sqlite3* db, const std::string& sql) {
    if (sqlite3_prepare_v2(db, sql.c_str(), static_cast<int>(sql.size()), &s_, nullptr) != SQLITE_OK) s_ = nullptr;
  }
  ~Stmt() { if (s_) sqlite3_finalize(s_); }
  Stmt(Stmt&& o) noexcept : s_(o.s_) { o.s_ = nullptr; }
  Stmt& operator=(Stmt&& o) noexcept { std::swap(s_, o.s_); return *this; }
  Stmt(const Stmt&) = delete;

  bool ok() const { return s_ != nullptr; }
  bool step() { return s_ && sqlite3_step(s_) == SQLITE_ROW; }
  void reset() { if (s_) sqlite3_reset(s_); }
  Stmt& bind(int i, int64_t v) { if (s_) sqlite3_bind_int64(s_, i, v); return *this; }
  Stmt& bind(int i, const std::string& v) { if (s_) sqlite3_bind_text(s_, i, v.data(), static_cast<int>(v.size()), SQLITE_TRANSIENT); return *this; }

  int cols() const { return s_ ? sqlite3_column_count(s_) : 0; }
  bool null(int c) const { return sqlite3_column_type(s_, c) == SQLITE_NULL; }
  int64_t i64(int c, int64_t dflt = 0) const { return null(c) ? dflt : sqlite3_column_int64(s_, c); }
  double num(int c, double dflt = 0) const { return null(c) ? dflt : sqlite3_column_double(s_, c); }
  std::string text(int c) const {
    auto* p = sqlite3_column_text(s_, c);
    return p ? std::string(reinterpret_cast<const char*>(p), sqlite3_column_bytes(s_, c)) : std::string();
  }
  std::string blob(int c) const {
    auto* p = sqlite3_column_blob(s_, c);
    return p ? std::string(static_cast<const char*>(p), sqlite3_column_bytes(s_, c)) : std::string();
  }

 private:
  sqlite3_stmt* s_ = nullptr;
};

class Db {
 public:
  Db() = default;
  ~Db() { close(); }
  Db(const Db&) = delete;
  bool open(const std::wstring& path, bool readOnly = true) {
    close();
    std::string u = utf8(path);
    int flags = readOnly ? SQLITE_OPEN_READONLY : (SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE);
    if (sqlite3_open_v2(u.c_str(), &db_, flags | SQLITE_OPEN_NOMUTEX, nullptr) != SQLITE_OK) {
      error_ = db_ ? sqlite3_errmsg(db_) : "could not open";
      close();
      return false;
    }
    sqlite3_busy_timeout(db_, 3000);
    return true;
  }
  void close() { if (db_) { sqlite3_close_v2(db_); db_ = nullptr; } }
  bool ok() const { return db_ != nullptr; }
  sqlite3* raw() const { return db_; }
  Stmt prepare(const std::string& sql) {
    Stmt s(db_, sql);
    if (!s.ok() && db_) error_ = sqlite3_errmsg(db_);
    return s;
  }
  bool exec(const std::string& sql) { return db_ && sqlite3_exec(db_, sql.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK; }
  const std::string& error() const { return error_; }

 private:
  sqlite3* db_ = nullptr;
  std::string error_;
};

}  // namespace cr
