#include "mac.h"
#include "photos.h"

#include <wincrypt.h>
#include <bcrypt.h>
#include <windns.h>

#include <cmath>
#include <thread>
#include <unordered_map>

#pragma comment(lib, "crypt32.lib")

namespace cr {

std::string MacHost::id() const { return "mac-" + hash16(lower(user + "@" + host)); }

// ---- helpers ------------------------------------------------------------------------------
static std::string base64(std::string_view s) {
  DWORD n = 0;
  CryptBinaryToStringA(reinterpret_cast<const BYTE*>(s.data()), static_cast<DWORD>(s.size()),
                       CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, nullptr, &n);
  std::string o(n, '\0');
  CryptBinaryToStringA(reinterpret_cast<const BYTE*>(s.data()), static_cast<DWORD>(s.size()),
                       CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, o.data(), &n);
  o.resize(n);
  while (!o.empty() && (o.back() == '\0' || o.back() == '\r' || o.back() == '\n')) o.pop_back();
  return o;
}

/** Single-quoted for sh: 'it'\''s'. */
static std::string shq(std::string_view s) {
  std::string o = "'";
  for (char c : s) {
    if (c == '\'') o += "'\\''";
    else o += c;
  }
  return o + "'";
}

static std::wstring sshExe() {
  wchar_t sys[MAX_PATH];
  GetSystemDirectoryW(sys, MAX_PATH);
  std::wstring p = std::wstring(sys) + L"\\OpenSSH\\ssh.exe";
  return fileExists(p) ? p : L"ssh.exe";
}

static std::wstring keyPath() {
  wchar_t home[MAX_PATH] = L"";
  GetEnvironmentVariableW(L"USERPROFILE", home, MAX_PATH);
  return std::wstring(home) + L"\\.ssh\\id_ed25519";
}

/** Argument quoting for CreateProcess (MSVCRT rules). */
static std::wstring argq(const std::wstring& a) {
  if (!a.empty() && a.find_first_of(L" \t\"") == std::wstring::npos) return a;
  std::wstring o = L"\"";
  size_t bs = 0;
  for (wchar_t c : a) {
    if (c == L'\\') { bs++; continue; }
    if (c == L'"') { o.append(bs * 2 + 1, L'\\'); o += L'"'; bs = 0; continue; }
    o.append(bs, L'\\');
    bs = 0;
    o += c;
  }
  o.append(bs * 2, L'\\');
  return o + L"\"";
}

static HANDLE killJob() {
  static HANDLE job = [] {
    HANDLE j = CreateJobObjectW(nullptr, nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION li{};
    li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    SetInformationJobObject(j, JobObjectExtendedLimitInformation, &li, sizeof li);
    return j;
  }();
  return job;
}

// ---- one ssh.exe process with pipes ----------------------------------------------------------
class Ssh {
 public:
  ~Ssh() { close(); }

  bool start(const MacHost& h, const std::vector<std::wstring>& opts, const std::string& remote,
             const std::vector<std::pair<std::wstring, std::wstring>>& env, std::string& err) {
    std::wstring cmd = argq(sshExe()) + L" -T -x -o LogLevel=ERROR -o ConnectTimeout=8 -o ServerAliveInterval=10"
                                        L" -o ServerAliveCountMax=3 -o StrictHostKeyChecking=accept-new";
    for (auto& o : opts) cmd += L" " + o;
    if (fileExists(keyPath())) cmd += L" -i " + argq(keyPath());
    // Connect to the address discovery found when there is one: Windows can take a long time
    // to resolve .local names. The host key stays filed under the Mac's name.
    std::string target = h.host;
    if (!h.address.empty() && !iequals(h.address, h.host)) {
      target = h.address;
      cmd += L" -o HostKeyAlias=" + argq(wide(lower(h.host)));
    }
    cmd += L" -p " + std::to_wstring(h.port) + L" -l " + argq(wide(h.user)) + L" " + argq(wide(target));
    cmd += L" " + argq(wide(remote));

    SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
    HANDLE inR, outW, errW;
    if (!CreatePipe(&inR, &inW_, &sa, 1 << 16) || !CreatePipe(&outR_, &outW, &sa, 1 << 20) ||
        !CreatePipe(&errR_, &errW, &sa, 1 << 16)) {
      err = "Could not create pipes.";
      return false;
    }
    SetHandleInformation(inW_, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(outR_, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(errR_, HANDLE_FLAG_INHERIT, 0);

    // Environment: ours plus any extras (askpass).
    std::wstring block;
    if (!env.empty()) {
      LPWCH cur = GetEnvironmentStringsW();
      for (LPWCH p = cur; *p; p += wcslen(p) + 1) {
        std::wstring kv = p;
        bool replaced = false;
        for (auto& e : env)
          if (_wcsnicmp(kv.c_str(), (e.first + L"=").c_str(), e.first.size() + 1) == 0) replaced = true;
        if (!replaced) block += kv + L'\0';
      }
      FreeEnvironmentStringsW(cur);
      for (auto& e : env) block += e.first + L"=" + e.second + L'\0';
      block += L'\0';
    }
    STARTUPINFOW si{sizeof si};
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = inR;
    si.hStdOutput = outW;
    si.hStdError = errW;
    PROCESS_INFORMATION pi{};
    BOOL ok = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE,
                             CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT | CREATE_SUSPENDED, env.empty() ? nullptr : block.data(),
                             nullptr, &si, &pi);
    CloseHandle(inR);
    CloseHandle(outW);
    CloseHandle(errW);
    if (!ok) {
      err = "Could not start ssh.exe. Is the Windows OpenSSH client installed?";
      return false;
    }
    AssignProcessToJobObject(killJob(), pi.hProcess);
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    proc_ = pi.hProcess;
    errThread_ = std::thread([this] {
      char b[1024];
      DWORD n;
      while (ReadFile(errR_, b, sizeof b, &n, nullptr) && n) {
        std::lock_guard<std::mutex> lk(errMu_);
        if (errText_.size() < 8192) errText_.append(b, n);
      }
    });
    return true;
  }

  bool write(const std::string& s) {
    DWORD n = 0;
    return inW_ && WriteFile(inW_, s.data(), static_cast<DWORD>(s.size()), &n, nullptr) && n == s.size();
  }
  void closeInput() {
    if (inW_) { CloseHandle(inW_); inW_ = nullptr; }
  }

  bool fill() {
    if (pos_ < buf_.size()) return true;
    buf_.resize(1 << 18);
    pos_ = 0;
    DWORD n = 0;
    if (!ReadFile(outR_, buf_.data(), static_cast<DWORD>(buf_.size()), &n, nullptr) || !n) {
      buf_.clear();
      return false;
    }
    buf_.resize(n);
    return true;
  }
  bool readLine(std::string& line) {
    line.clear();
    for (;;) {
      if (!fill()) return false;
      size_t nl = buf_.find('\n', pos_);
      if (nl != std::string::npos) {
        line.append(buf_, pos_, nl - pos_);
        pos_ = nl + 1;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        return true;
      }
      line.append(buf_, pos_, std::string::npos);
      pos_ = buf_.size();
      if (line.size() > (1 << 20)) return false;
    }
  }
  /** Exactly n bytes to `sink` in pieces. */
  bool readExact(uint64_t n, const std::function<bool(const char*, size_t)>& sink) {
    while (n) {
      if (!fill()) return false;
      size_t take = static_cast<size_t>(std::min<uint64_t>(n, buf_.size() - pos_));
      if (!sink(buf_.data() + pos_, take)) return false;
      pos_ += take;
      n -= take;
    }
    return true;
  }
  std::string errors() {
    std::lock_guard<std::mutex> lk(errMu_);
    return trim(errText_);
  }
  bool running() const { return proc_ && WaitForSingleObject(proc_, 0) == WAIT_TIMEOUT; }
  HANDLE process() const { return proc_; }
  DWORD wait(DWORD ms) {
    if (!proc_) return 255;
    WaitForSingleObject(proc_, ms);
    DWORD code = 255;
    GetExitCodeProcess(proc_, &code);
    return code;
  }
  void close() {
    closeInput();
    if (proc_) {
      if (WaitForSingleObject(proc_, 300) == WAIT_TIMEOUT) TerminateProcess(proc_, 1);
      CloseHandle(proc_);
      proc_ = nullptr;
    }
    if (outR_) { CloseHandle(outR_); outR_ = nullptr; }
    if (errThread_.joinable()) errThread_.join();
    if (errR_) { CloseHandle(errR_); errR_ = nullptr; }
  }

 private:
  HANDLE proc_ = nullptr, inW_ = nullptr, outR_ = nullptr, errR_ = nullptr;
  std::thread errThread_;
  std::mutex errMu_;
  std::string errText_;
  std::string buf_;
  size_t pos_ = 0;
};

// What runs on the Mac for the life of a session. POSIX sh, so it works whatever the login shell.
static const char* kServer = R"SH(
export LC_ALL=en_US.UTF-8
T=$(mktemp -d /tmp/heirloom.XXXXXX) || exit 1
trap 'rm -rf "$T"' EXIT
printf 'CAMERAROLL 1\n'
while IFS= read -r line; do
  cmd=${line%% *}; arg=${line#* }
  case "$cmd" in
    get)
      if [ -f "$arg" ] && [ -r "$arg" ]; then
        s=$(stat -f %z "$arg"); printf 'OK %s\n' "$s"; cat -- "$arg"
      else printf 'ERR %s\n' "not readable"; fi ;;
    part)
      off=${arg%% *}; rest=${arg#* }; cnt=${rest%% *}; f=${rest#* }
      if [ -f "$f" ] && [ -r "$f" ]; then
        dd if="$f" of="$T/part" bs=1048576 skip="$off" count="$cnt" 2>/dev/null
        printf 'OK %s\n' "$(stat -f %z "$T/part")"; cat "$T/part"; rm -f "$T/part"
      else printf 'ERR %s\n' "not readable"; fi ;;
    sh)
      printf '%s' "$arg" | base64 --decode > "$T/c.sh"
      ( cd "$T" && /bin/sh "$T/c.sh" > "$T/out" 2> "$T/err" < /dev/null )
      rc=$?
      printf 'OK %s %s %s\n' "$(stat -f %z "$T/out")" "$rc" "$(stat -f %z "$T/err")"
      cat "$T/out" "$T/err" ;;
    quit) exit 0 ;;
    *) printf 'ERR unknown\n' ;;
  esac
done
)SH";

static std::string serverCommand() {
  return "eval \"$(printf %s " + base64(kServer) + " | base64 --decode)\"";
}

static std::vector<std::wstring> batchOpts() {
  return {L"-o BatchMode=yes", L"-o PasswordAuthentication=no", L"-o KbdInteractiveAuthentication=no"};
}

/** A running server session: send requests, get blobs back. */
class Session {
 public:
  bool open(const MacHost& h, std::string& err) {
    if (openOnce(h, err)) return true;
    // A stale address (DHCP) fails differently from a Mac that answered and said no.
    std::string l = lower(err);
    if (!h.address.empty() && l.find("refused") == std::string::npos && l.find("permission denied") == std::string::npos &&
        l.find("host key") == std::string::npos && l.find("identification") == std::string::npos) {
      MacHost byName = h;
      byName.address.clear();
      std::string err2;
      if (openOnce(byName, err2)) return true;
      err = err2;
    }
    return false;
  }
  bool openOnce(const MacHost& h, std::string& err) {
    ssh_ = std::make_unique<Ssh>();
    if (!ssh_->start(h, batchOpts(), serverCommand(), {}, err)) return false;
    // ssh's ConnectTimeout does not cover name resolution; give the whole start-up 25 s.
    HANDLE ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE proc = ssh_->process();
    std::atomic<bool> timedOut{false};
    std::thread guard([&] {
      if (WaitForSingleObject(ready, 25000) == WAIT_TIMEOUT) {
        timedOut = true;
        TerminateProcess(proc, 1);
      }
    });
    bool ok = false;
    std::string line;
    for (int i = 0; i < 50; i++) {
      if (!ssh_->readLine(line)) break;
      if (line == "CAMERAROLL 1") { ok = true; break; }
    }
    SetEvent(ready);
    guard.join();
    CloseHandle(ready);
    if (ok) return true;
    ssh_->wait(3000);
    err = timedOut ? "Connection timed out." : ssh_->errors();
    if (err.empty()) err = "The Mac closed the connection.";
    ssh_.reset();
    return false;
  }
  bool ok() const { return ssh_ && ssh_->running(); }

  /** Runs a script; its stdout into `out`. */
  bool run(const std::string& script, std::string& out, std::string* errOut = nullptr, int* rc = nullptr) {
    if (!ssh_ || !ssh_->write("sh " + base64(script) + "\n")) return false;
    std::string line;
    if (!ssh_->readLine(line) || !startsWith(line, "OK ")) return false;
    unsigned long long n = 0, en = 0;
    int code = 0;
    if (sscanf_s(line.c_str() + 3, "%llu %d %llu", &n, &code, &en) < 3) return false;
    out.clear();
    out.reserve(static_cast<size_t>(n));
    if (!ssh_->readExact(n, [&](const char* p, size_t k) { out.append(p, k); return true; })) return false;
    std::string e;
    if (!ssh_->readExact(en, [&](const char* p, size_t k) { e.append(p, k); return true; })) return false;
    if (errOut) *errOut = trim(e);
    if (rc) *rc = code;
    return true;
  }

  /** A file, piece by piece; false if it is not there or the connection failed. */
  bool get(const std::string& path, const std::function<bool(const char*, size_t)>& sink, int64_t* sizeOut = nullptr) {
    if (!ssh_ || path.find('\n') != std::string::npos || !ssh_->write("get " + path + "\n")) return false;
    std::string line;
    if (!ssh_->readLine(line)) return false;
    if (!startsWith(line, "OK ")) return false;
    unsigned long long n = _strtoui64(line.c_str() + 3, nullptr, 10);
    if (sizeOut) *sizeOut = static_cast<int64_t>(n);
    bool keep = true;
    bool ok = ssh_->readExact(n, [&](const char* p, size_t k) {
      if (keep) keep = sink(p, k);
      return true;  // always drain, so the session stays in step
    });
    return ok && keep;
  }
  /** `count` MiB of a file from MiB `first`; fewer at the end of the file. */
  bool part(const std::string& path, int64_t first, int64_t count, const std::function<bool(const char*, size_t)>& sink) {
    if (!ssh_ || path.find('\n') != std::string::npos ||
        !ssh_->write("part " + std::to_string(first) + " " + std::to_string(count) + " " + path + "\n"))
      return false;
    std::string line;
    if (!ssh_->readLine(line) || !startsWith(line, "OK ")) return false;
    unsigned long long n = _strtoui64(line.c_str() + 3, nullptr, 10);
    bool keep = true;
    bool ok = ssh_->readExact(n, [&](const char* p, size_t k) {
      if (keep) keep = sink(p, k);
      return true;
    });
    return ok && keep;
  }
  std::string errors() { return ssh_ ? ssh_->errors() : std::string(); }
  void close() {
    if (ssh_) {
      ssh_->write("quit\n");
      ssh_->close();
      ssh_.reset();
    }
  }
  ~Session() { close(); }

 private:
  std::unique_ptr<Ssh> ssh_;
};

static std::string explainSshError(const std::string& e) {
  std::string l = lower(e);
  if (l.find("permission denied") != std::string::npos) return "needs-key";
  if (l.find("could not resolve") != std::string::npos || l.find("no such host") != std::string::npos)
    return "The Mac's name did not resolve. Is it awake and on this network?";
  if (l.find("connection refused") != std::string::npos)
    return "The Mac refused the connection. Turn on Remote Login in System Settings > General > Sharing.";
  if (l.find("timed out") != std::string::npos || l.find("unreachable") != std::string::npos)
    return "The Mac did not answer. Is it awake and on this network?";
  if (l.find("host key verification failed") != std::string::npos || l.find("remote host identification") != std::string::npos)
    return "The Mac's identity has changed since this PC last connected (" + e + ").";
  return e.empty() ? "The connection failed." : e;
}

// ---- discovery ------------------------------------------------------------------------------
namespace {
struct Browse {
  std::mutex mu;
  std::vector<std::wstring> instances;
};
VOID WINAPI browseCb(DWORD status, PVOID ctx, PDNS_RECORD rec) {
  auto* b = static_cast<Browse*>(ctx);
  if (status == ERROR_SUCCESS) {
    for (PDNS_RECORD r = rec; r; r = r->pNext) {
      if (r->wType == DNS_TYPE_PTR && r->Data.PTR.pNameHost) {
        std::lock_guard<std::mutex> lk(b->mu);
        std::wstring n = r->Data.PTR.pNameHost;
        if (std::find(b->instances.begin(), b->instances.end(), n) == b->instances.end()) b->instances.push_back(n);
      }
    }
  }
  if (rec) DnsRecordListFree(rec, DnsFreeRecordList);
}
struct Resolve {
  HANDLE done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  std::string host, ip, model;
  int port = 22;
  ~Resolve() { CloseHandle(done); }
};
VOID WINAPI resolveCb(DWORD status, PVOID ctx, PDNS_SERVICE_INSTANCE inst) {
  auto* r = static_cast<Resolve*>(ctx);
  if (status == ERROR_SUCCESS && inst) {
    if (inst->pszHostName) r->host = utf8(inst->pszHostName);
    r->port = inst->wPort ? inst->wPort : 22;
    if (inst->ip4Address) {
      DWORD a = *inst->ip4Address;
      r->ip = fmt("%u.%u.%u.%u", a & 255, (a >> 8) & 255, (a >> 16) & 255, (a >> 24) & 255);
    }
    for (DWORD i = 0; i < inst->dwPropertyCount; i++)
      if (inst->keys && inst->keys[i] && _wcsicmp(inst->keys[i], L"model") == 0 && inst->values && inst->values[i])
        r->model = utf8(inst->values[i]);
  }
  if (inst) DnsServiceFreeInstance(inst);
  SetEvent(r->done);
}
std::string unescapeBonjour(const std::string& n) {
  std::string clean;
  for (size_t k = 0; k < n.size(); k++) {
    if (n[k] == '\\' && k + 3 < n.size() && isdigit((unsigned char)n[k + 1]) && isdigit((unsigned char)n[k + 2]) &&
        isdigit((unsigned char)n[k + 3])) {
      clean += static_cast<char>(atoi(n.substr(k + 1, 3).c_str()));
      k += 3;
    } else if (n[k] == '\\' && k + 1 < n.size()) {
      clean += n[++k];
    } else {
      clean += n[k];
    }
  }
  return clean;
}
}  // namespace

std::vector<MacHost> discoverMacs(int ms) {
  const wchar_t* types[] = {L"_ssh._tcp.local", L"_airplay._tcp.local", L"_companion-link._tcp.local"};
  Browse b[3];
  DNS_SERVICE_CANCEL cancel[3]{};
  bool started[3]{};
  wchar_t override[64] = L"";
  bool diag = GetEnvironmentVariableW(L"CAMERAROLL_BROWSE", override, 64) > 0;  // diagnostics
  for (int t = 0; t < 3; t++) {
    DNS_SERVICE_BROWSE_REQUEST req{};
    req.Version = DNS_QUERY_REQUEST_VERSION1;
    req.QueryName = diag ? override : types[t];
    req.pBrowseCallback = browseCb;
    req.pQueryContext = &b[t];
    started[t] = DnsServiceBrowse(&req, &cancel[t]) == DNS_REQUEST_PENDING;
    if (diag) break;
  }
  Sleep(ms);
  for (int t = 0; t < 3; t++)
    if (started[t]) DnsServiceBrowseCancel(&cancel[t]);
  Sleep(50);
  std::vector<MacHost> out;
  for (int t = 0; t < 3; t++) {
    std::vector<std::wstring> inst;
    {
      std::lock_guard<std::mutex> lk(b[t].mu);
      inst = b[t].instances;
    }
    for (auto& i : inst) {
      Resolve r;
      DNS_SERVICE_RESOLVE_REQUEST rr{};
      rr.Version = DNS_QUERY_REQUEST_VERSION1;
      rr.QueryName = const_cast<PWSTR>(i.c_str());
      rr.pResolveCompletionCallback = resolveCb;
      rr.pQueryContext = &r;
      DNS_SERVICE_CANCEL rc{};
      if (DnsServiceResolve(&rr, &rc) != DNS_REQUEST_PENDING) continue;
      if (WaitForSingleObject(r.done, 2500) == WAIT_TIMEOUT) {
        DnsServiceResolveCancel(&rc);
        WaitForSingleObject(r.done, 500);
        continue;
      }
      std::string host = r.host;
      while (!host.empty() && host.back() == '.') host.pop_back();
      if (host.empty()) continue;
      bool isSsh = t == 0 && !diag;
      // Only Macs from the non-SSH services: AirPlay says its model; companion-link is Apple-only.
      bool mac = isSsh || diag || startsWith(r.model, "Mac") || startsWith(r.model, "iMac") || r.model.empty();
      if (!isSsh && !diag && (icontains(r.model, "AppleTV") || icontains(r.model, "AudioAccessory") ||
                              icontains(r.model, "iPad") || icontains(r.model, "iPhone")))
        mac = false;
      if (!mac) continue;
      std::string full = utf8(i);
      size_t dot = full.find("._");
      std::string name = unescapeBonjour(dot == std::string::npos ? full : full.substr(0, dot));
      // AirPlay names can be "MAC@Name"; keep the part after '@'.
      if (t == 1 && name.find('@') != std::string::npos) name = name.substr(name.find('@') + 1);
      auto same = std::find_if(out.begin(), out.end(), [&](const MacHost& m) { return iequals(m.host, host); });
      if (same == out.end()) {
        if (t == 2 && r.model.empty()) {
          // companion-link only: Apple, but iPads and Apple TVs say so here too. Need a model to keep it.
          continue;
        }
        MacHost h;
        h.name = name;
        h.host = host;
        h.address = r.ip;
        h.model = r.model;
        h.port = isSsh ? r.port : 22;
        h.sshSeen = isSsh;
        out.push_back(h);
      } else {
        if (isSsh) { same->sshSeen = true; same->port = r.port; }
        if (same->model.empty()) same->model = r.model;
        if (same->address.empty()) same->address = r.ip;
      }
    }
    if (diag) break;
  }
  return out;
}

// ---- checks and key setup -----------------------------------------------------------------------
static const char* kInfoScript = R"SH(
printf 'name=%s\n' "$(scutil --get ComputerName 2>/dev/null || hostname)"
printf 'os=%s\n' "$(sw_vers -productVersion 2>/dev/null)"
printf 'user=%s\n' "$(id -un)"
for d in "$HOME/Pictures"/*.photoslibrary "$HOME"/*.photoslibrary; do
  [ -d "$d" ] || continue
  if ls "$d/database" >/dev/null 2>&1; then printf 'lib=%s\n' "$d"; else printf 'locked=%s\n' "$d"; fi
done
command -v sqlite3 >/dev/null 2>&1 && printf 'sqlite=1\n'
)SH";

struct MacInfo {
  std::string name, os, user;
  std::vector<std::string> libs, locked;
  bool sqlite = false;
};
static MacInfo parseInfo(const std::string& out) {
  MacInfo m;
  for (auto& l : split(out, '\n')) {
    if (startsWith(l, "name=")) m.name = l.substr(5);
    else if (startsWith(l, "os=")) m.os = l.substr(3);
    else if (startsWith(l, "user=")) m.user = l.substr(5);
    else if (startsWith(l, "lib=")) m.libs.push_back(l.substr(4));
    else if (startsWith(l, "locked=")) m.locked.push_back(l.substr(7));
    else if (l == "sqlite=1") m.sqlite = true;
  }
  // The default library first.
  std::stable_sort(m.libs.begin(), m.libs.end(), [](const std::string& a, const std::string& b) {
    return endsWith(a, "/Photos Library.photoslibrary") && !endsWith(b, "/Photos Library.photoslibrary");
  });
  return m;
}

static const char* kNoAccess =
    "The Mac's Photos library is protected. On the Mac open System Settings > General > Sharing, click (i) next to "
    "Remote Login, and turn on \"Allow full disk access for remote users\".";

MacCheck checkMac(const MacHost& h, std::string& detail, std::string* libraryOut) {
  if (!fileExists(sshExe()) && sshExe() != L"ssh.exe") {
    detail = "The Windows OpenSSH client is missing (Settings > System > Optional features > OpenSSH Client).";
    return MacCheck::NoSsh;
  }
  Session s;
  std::string err;
  if (!s.open(h, err)) {
    std::string e = explainSshError(err);
    if (e == "needs-key") {
      detail = "This PC is not yet allowed to sign in to the Mac.";
      return MacCheck::NeedsKey;
    }
    detail = e;
    return MacCheck::Unreachable;
  }
  std::string out;
  if (!s.run(kInfoScript, out)) {
    detail = "The Mac stopped answering.";
    return MacCheck::Failed;
  }
  MacInfo info = parseInfo(out);
  if (info.libs.empty()) {
    if (!info.locked.empty()) { detail = kNoAccess; return MacCheck::NoAccess; }
    detail = "No Photos library was found in ~/Pictures on the Mac.";
    return MacCheck::NoLibrary;
  }
  if (!info.sqlite) { detail = "The Mac has no sqlite3."; return MacCheck::Failed; }
  if (libraryOut) *libraryOut = info.libs[0];
  detail = info.name + (info.os.empty() ? "" : ", macOS " + info.os);
  return MacCheck::Ok;
}

static bool ensureKey(std::string& pub, std::string& error) {
  std::wstring k = keyPath();
  if (!fileExists(k)) {
    makeDirs(wide(dirName(utf8(k))));
    std::wstring keygen = wide(dirName(utf8(sshExe()))) + L"\\ssh-keygen.exe";
    if (!fileExists(keygen)) keygen = L"ssh-keygen.exe";
    std::wstring line = argq(keygen) + L" -q -t ed25519 -N \"\" -C camera-roll -f " + argq(k);
    STARTUPINFOW si{sizeof si};
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, line.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
      error = "Could not run ssh-keygen to make a key for this PC.";
      return false;
    }
    WaitForSingleObject(pi.hProcess, 30000);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
  }
  if (!readFile(k + L".pub", pub)) {
    error = "This PC's SSH key could not be read.";
    return false;
  }
  pub = trim(pub);
  return true;
}

bool installKey(const MacHost& h, const std::wstring& password, std::string& error) {
  std::string pub;
  if (!ensureKey(pub, error)) return false;
  if (pub.find('\'') != std::string::npos || pub.find('\n') != std::string::npos) {
    error = "Unexpected key format.";
    return false;
  }
  // Hand the password to ssh through our own exe as SSH_ASKPASS, over a one-shot pipe, so it
  // never appears on a command line or in the environment.
  wchar_t pipeName[96];
  swprintf_s(pipeName, L"\\\\.\\pipe\\heirloom-askpass-%lu-%llu", GetCurrentProcessId(),
             static_cast<unsigned long long>(GetTickCount64()));
  HANDLE pipe = CreateNamedPipeW(pipeName, PIPE_ACCESS_OUTBOUND | FILE_FLAG_FIRST_PIPE_INSTANCE,
                                 PIPE_TYPE_BYTE | PIPE_REJECT_REMOTE_CLIENTS, 4, 4096, 4096, 0, nullptr);
  if (pipe == INVALID_HANDLE_VALUE) {
    error = "Could not prepare the sign-in.";
    return false;
  }
  std::atomic<bool> quit{false};
  std::string pw = utf8(password);
  std::thread server([&] {
    // Answer up to three prompts (keyboard-interactive may ask more than once).
    for (int i = 0; i < 3; i++) {
      BOOL c = ConnectNamedPipe(pipe, nullptr);
      if (!c && GetLastError() != ERROR_PIPE_CONNECTED) break;
      if (quit) break;
      DWORD n;
      WriteFile(pipe, pw.data(), static_cast<DWORD>(pw.size()), &n, nullptr);
      FlushFileBuffers(pipe);
      DisconnectNamedPipe(pipe);
    }
  });
  std::string remote = "umask 077; mkdir -p ~/.ssh && touch ~/.ssh/authorized_keys && "
                       "(grep -qxF " + shq(pub) + " ~/.ssh/authorized_keys || printf '%s\\n' " + shq(pub) +
                       " >> ~/.ssh/authorized_keys) && echo CAMERAROLL-KEY-OK";
  Ssh s;
  std::string err;
  std::vector<std::wstring> opts = {L"-o BatchMode=no", L"-o PubkeyAuthentication=no",
                                    L"-o PreferredAuthentications=keyboard-interactive,password",
                                    L"-o NumberOfPasswordPrompts=1"};
  bool started = s.start(h, opts, remote,
                         {{L"SSH_ASKPASS", exePath()}, {L"SSH_ASKPASS_REQUIRE", L"force"}, {L"DISPLAY", L"camera-roll"},
                          {L"CAMERAROLL_ASKPASS", pipeName}},
                         err);
  bool ok = false;
  if (started) {
    s.closeInput();
    std::string line;
    while (s.readLine(line))
      if (line == "CAMERAROLL-KEY-OK") ok = true;
    s.wait(5000);
    if (!ok) {
      std::string e = s.errors();
      error = lower(e).find("permission denied") != std::string::npos ? "The Mac did not accept that password."
                                                                       : explainSshError(e);
    }
  } else {
    error = err;
  }
  quit = true;
  // Release the server if it is still waiting for a client.
  HANDLE poke = CreateFileW(pipeName, GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr);
  if (poke != INVALID_HANDLE_VALUE) CloseHandle(poke);
  server.join();
  CloseHandle(pipe);
  SecureZeroMemory(pw.data(), pw.size());
  return ok;
}

bool askpassMain() {
  wchar_t pipe[128] = L"";
  if (!GetEnvironmentVariableW(L"CAMERAROLL_ASKPASS", pipe, 128)) return false;
  // Only answer password prompts; anything else (a yes/no question) gets nothing.
  std::wstring prompt;
  int argc = 0;
  LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
  if (argv && argc > 1) prompt = lowerW(argv[1]);
  if (argv) LocalFree(argv);
  logLine("askpass: prompt \"%s\"", utf8(prompt).c_str());
  if (prompt.find(L"password") == std::wstring::npos && prompt.find(L"passphrase") == std::wstring::npos) return true;
  HANDLE h = INVALID_HANDLE_VALUE;
  for (int i = 0; i < 50 && h == INVALID_HANDLE_VALUE; i++) {
    h = CreateFileW(pipe, GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
      if (GetLastError() == ERROR_PIPE_BUSY) WaitNamedPipeW(pipe, 200); else Sleep(50);
    }
  }
  if (h == INVALID_HANDLE_VALUE) return true;
  char buf[1024];
  DWORD n = 0;
  std::string pw;
  while (ReadFile(h, buf, sizeof buf, &n, nullptr) && n) pw.append(buf, n);
  CloseHandle(h);
  pw += "\n";
  HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
  DWORD put;
  if (out && out != INVALID_HANDLE_VALUE) WriteFile(out, pw.data(), static_cast<DWORD>(pw.size()), &put, nullptr);
  SecureZeroMemory(pw.data(), pw.size());
  return true;
}

// ---- the Photos library -----------------------------------------------------------------------
namespace {

class MacSource : public Source {
 public:
  explicit MacSource(MacHost h) : host_(std::move(h)) {
    kind = Kind::Mac;
    id = host_.id();
    name = host_.name.empty() ? host_.host : host_.name;
  }

  bool enumerate(const Batch& batch, const std::atomic<bool>& cancel, std::string& error) override;
  bool read(const SourceFile& f, Bytes& out, const std::string& ref) override {
    out.clear();
    if (f.size > 0 && ref.empty()) out.reserve(static_cast<size_t>(f.size));
    return withSession([&](Session& s) {
      out.clear();
      return s.get(full(ref.empty() ? f.path : ref), [&](const char* p, size_t n) {
        out.insert(out.end(), p, p + n);
        return true;
      });
    });
  }
  bool copyTo(const SourceFile& f, const std::wstring& dest, const std::function<bool(int64_t)>& progress,
              const std::string& ref) override {
    std::wstring part = dest + L".part";
    bool ok = withSession([&](Session& s) {
      HANDLE h = CreateFileW(part.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
      if (h == INVALID_HANDLE_VALUE) return false;
      int64_t done = 0;
      bool good = s.get(full(ref.empty() ? f.path : ref), [&](const char* p, size_t n) {
        DWORD put = 0;
        if (!WriteFile(h, p, static_cast<DWORD>(n), &put, nullptr) || put != n) return false;
        done += static_cast<int64_t>(n);
        return !progress || progress(done);
      });
      CloseHandle(h);
      return good;
    });
    if (!ok || !MoveFileExW(part.c_str(), dest.c_str(), MOVEFILE_REPLACE_EXISTING)) {
      DeleteFileW(part.c_str());
      return false;
    }
    return true;
  }
  std::shared_ptr<const PhotosModel> photos() override {
    std::lock_guard<std::mutex> lk(statusMu_);
    return model_;
  }
  std::string status() override {
    std::lock_guard<std::mutex> lk(statusMu_);
    return status_;
  }
  bool alive() override {
    std::lock_guard<std::mutex> lk(poolMu_);
    for (auto& s : pool_)
      if (s->session.ok()) return true;
    return false;
  }

 private:
  struct Slot {
    std::mutex mu;
    Session session;
  };

  std::string full(const std::string& p) const { return startsWith(p, "/") ? p : lib_ + "/" + p; }

  /** Runs `fn` on a free session (two at most), reconnecting once if the connection dropped. */
  bool withSession(const std::function<bool(Session&)>& fn) {
    Slot* slot = nullptr;
    std::unique_lock<std::mutex> held;
    {
      std::lock_guard<std::mutex> lk(poolMu_);
      for (auto& s : pool_) {
        std::unique_lock<std::mutex> l(s->mu, std::try_to_lock);
        if (l.owns_lock()) { slot = s.get(); held = std::move(l); break; }
      }
      if (!slot && pool_.size() < 2) {
        pool_.push_back(std::make_unique<Slot>());
        slot = pool_.back().get();
        held = std::unique_lock<std::mutex>(slot->mu);
      }
      if (!slot) slot = pool_[next_++ % pool_.size()].get();
    }
    if (!held.owns_lock()) held = std::unique_lock<std::mutex>(slot->mu);
    for (int attempt = 0; attempt < 2; attempt++) {
      if (!slot->session.ok()) {
        std::string err;
        slot->session.close();
        if (!slot->session.open(host_, err)) {
          logLine("mac %s: connect failed: %s", host_.host.c_str(), err.c_str());
          return false;
        }
      }
      if (fn(slot->session)) return true;
      if (slot->session.ok()) return false;  // a real failure (no such file), not a dropped link
    }
    return false;
  }

  void setStatus(std::string st) {
    std::lock_guard<std::mutex> lk(statusMu_);
    status_ = std::move(st);
  }
  /** Copies a consistent snapshot of a database on the Mac to `dest`, unless the stamp says it has not changed. */
  bool fetchDb(Session& s, const std::string& macPath, const std::wstring& dest, const std::string& what, const std::atomic<bool>& cancel,
               std::string& error);

  MacHost host_;
  std::string lib_;
  std::mutex statusMu_;
  std::string status_;
  std::shared_ptr<const PhotosModel> model_;
  std::mutex poolMu_;
  std::vector<std::unique_ptr<Slot>> pool_;
  size_t next_ = 0;
};

namespace {
constexpr int64_t kChunk = 1 << 20;

/** MD5 of each MiB of a local file, as hex, one per MiB. */
std::vector<std::string> chunkHashes(const std::wstring& path) {
  std::vector<std::string> out;
  HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
  if (h == INVALID_HANDLE_VALUE) return out;
  BCRYPT_ALG_HANDLE alg = nullptr;
  if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_MD5_ALGORITHM, nullptr, 0) != 0) { CloseHandle(h); return out; }
  std::vector<char> buf(static_cast<size_t>(kChunk));
  for (;;) {
    DWORD got = 0, total = 0;
    while (total < buf.size() && ReadFile(h, buf.data() + total, static_cast<DWORD>(buf.size() - total), &got, nullptr) && got) total += got;
    if (!total) break;
    UCHAR d[16];
    BCryptHash(alg, nullptr, 0, reinterpret_cast<PUCHAR>(buf.data()), total, d, 16);
    std::string hex;
    for (UCHAR c : d) hex += fmt("%02x", c);
    out.push_back(hex);
    if (total < buf.size()) break;
  }
  BCryptCloseAlgorithmProvider(alg, 0);
  CloseHandle(h);
  return out;
}
}  // namespace

bool MacSource::fetchDb(Session& s, const std::string& macPath, const std::wstring& dest, const std::string& what,
                        const std::atomic<bool>& cancel, std::string& error) {
  std::wstring stampPath = dest + L".stamp";
  std::string saved, e;
  readFile(stampPath, saved);
  saved = trim(saved);
  if (saved.find(' ') != std::string::npos) saved.clear();  // the old format also stamped the log
  auto stampOf = [&](std::string& st) {
    std::string out;
    if (!s.run("D=" + shq(macPath) + "\n[ -f \"$D\" ] || exit 3\nstat -f '%z:%Fm' \"$D\"\n", out, &e)) return false;
    st = trim(out);
    return !st.empty();
  };
  // The main file changes only when Photos checkpoints; the write-ahead log beside it holds the rest,
  // and is small, so it is fetched every time. Both read as they are, then checked: if the main file
  // moved meanwhile, again.
  for (int attempt = 0; attempt < 3 && !cancel; attempt++) {
    std::string before, after;
    if (!stampOf(before)) return false;
    bool have = fileSize(dest) > 0;
    if (before != saved || !have) {
      int64_t size = _strtoi64(before.c_str(), nullptr, 10);
      int64_t chunks = (size + kChunk - 1) / kChunk;
      // Which MiB differ from the copy here (all of them when there is none).
      std::vector<int64_t> need;
      std::vector<std::string> local = have ? chunkHashes(dest) : std::vector<std::string>();
      std::vector<std::string> remote;
      if (!local.empty()) {
        std::string out;
        if (s.run("perl -MDigest::MD5=md5_hex -e 'open F,q(<),$ARGV[0] or exit 1; binmode F; "
                  "while(read(F,$b,1048576)){print md5_hex($b),qq(\\n)}' " + shq(macPath) + "\n",
                  out, &e))
          remote = split(trim(out), '\n');
      }
      for (int64_t c = 0; c < chunks; c++)
        if (remote.size() != static_cast<size_t>(chunks) || c >= static_cast<int64_t>(local.size()) || local[c] != remote[c]) need.push_back(c);
      HANDLE h = CreateFileW(dest.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
      if (h == INVALID_HANDLE_VALUE) { error = "Could not write the copy of " + what + "."; return false; }
      int64_t done = 0, todo = static_cast<int64_t>(need.size()) * kChunk;
      double last = 0;
      bool ok = true;
      for (size_t i = 0; i < need.size() && ok;) {
        size_t j = i + 1;
        while (j < need.size() && need[j] == need[j - 1] + 1 && j - i < 64) j++;  // runs of up to 64 MiB
        LARGE_INTEGER at;
        at.QuadPart = need[i] * kChunk;
        SetFilePointerEx(h, at, nullptr, FILE_BEGIN);
        ok = s.part(macPath, need[i], static_cast<int64_t>(j - i), [&](const char* p, size_t n) {
          DWORD put = 0;
          if (!WriteFile(h, p, static_cast<DWORD>(n), &put, nullptr) || put != n) return false;
          done += static_cast<int64_t>(n);
          if (nowSec() - last > 0.25) {
            last = nowSec();
            setStatus(fmt("%s %s from the Mac\xE2\x80\xA6 %d%%", have ? "Updating" : "Copying", what.c_str(),
                          static_cast<int>(done * 100 / std::max<int64_t>(1, todo))));
          }
          return !cancel.load();
        });
        i = j;
      }
      LARGE_INTEGER end;
      end.QuadPart = size;
      if (ok) ok = SetFilePointerEx(h, end, nullptr, FILE_BEGIN) && SetEndOfFile(h);
      CloseHandle(h);
      if (!ok) {
        DeleteFileW(stampPath.c_str());  // the copy is part old, part new: compare it all next time
        if (!cancel) error = "The Mac stopped answering while copying " + what + ".";
        return false;
      }
      logLine("mac %s: %s: fetched %zu of %lld MiB", host_.host.c_str(), what.c_str(), need.size(), static_cast<long long>(chunks));
    }
    // The log of recent changes.
    std::string wal;
    bool haveWal = s.get(macPath + "-wal", [&](const char* p, size_t n) { wal.append(p, n); return !cancel.load(); });
    DeleteFileW((dest + L"-shm").c_str());
    if (haveWal && !wal.empty()) writeFileAtomic(dest + L"-wal", wal);
    else DeleteFileW((dest + L"-wal").c_str());
    if (!stampOf(after)) return false;
    if (after == before) {
      writeFileAtomic(stampPath, before);
      return true;
    }
    DeleteFileW(stampPath.c_str());
    saved.clear();
  }
  if (!cancel) error = "The Mac's Photos library kept changing while it was being copied. Try again in a moment.";
  return false;
}

bool MacSource::enumerate(const Batch& batch, const std::atomic<bool>& cancel, std::string& error) {
  std::wstring dir = appDir() + L"\\" + wide(id);
  makeDirs(dir);
  std::wstring db = dir + L"\\photos.sqlite", psi = dir + L"\\psi.sqlite";
  std::string listing;
  bool havePsi = false;
  double t0 = nowSec();
  setStatus("Connecting to " + name + "\xE2\x80\xA6");
  bool connected = withSession([&](Session& s) {
    std::string out;
    if (!s.run(kInfoScript, out)) { error = "The Mac stopped answering."; return true; }
    MacInfo info = parseInfo(out);
    if (info.libs.empty()) {
      error = info.locked.empty() ? "No Photos library was found in ~/Pictures on the Mac." : kNoAccess;
      return true;
    }
    if (!info.sqlite) { error = "The Mac has no sqlite3, which Heirloom needs to read the Photos library."; return true; }
    lib_ = info.libs[0];
    setStatus("Reading the Mac's Photos library\xE2\x80\xA6");
    std::string err;
    if (!fetchDb(s, lib_ + "/database/Photos.sqlite", db, "the Photos library", cancel, err)) {
      if (cancel) return true;
      if (!fileExists(db)) { error = err.empty() ? "Could not read the Photos database on the Mac." : err; return true; }
      logLine("mac %s: using the cached library (%s)", host_.host.c_str(), err.c_str());
    }
    if (cancel) return true;
    // The search index (older macOS keeps it apart; newer ones inside Photos.sqlite).
    std::string e2;
    havePsi = fetchDb(s, lib_ + "/database/search/psi.sqlite", psi, "the search index", cancel, e2) || fileExists(psi);
    if (cancel) return true;
    // Every file in the library, with sizes: originals, Live Photo videos, edits and previews.
    // Photos records every change in its database, so an unchanged database means unchanged files.
    std::string walBytes, stampText;
    readFile(db + L"-wal", walBytes);
    readFile(db + L".stamp", stampText);
    std::string listKey = lib_ + "|" + trim(stampText) + "|" + hash16(walBytes);
    std::wstring listPath = dir + L"\\files.txt";
    std::string cached;
    if (!trim(stampText).empty() && readFile(listPath, cached) && startsWith(cached, listKey + "\n")) {
      listing = cached.substr(listKey.size() + 1);
      return true;
    }
    setStatus("Listing the Mac's photos\xE2\x80\xA6");
    std::string ls = "cd " + shq(lib_) + " || exit 1\n"
                     "set --\n"
                     "for d in originals resources/renders resources/derivatives scopes/cloudsharing resources/cloudsharing; do\n"
                     "  [ -d \"$d\" ] && set -- \"$@\" \"$d\"\n"
                     "done\n"
                     "[ $# -gt 0 ] || exit 0\n"
                     "find \"$@\" -type f "
                     "\\( -iname '*.jpeg' -o -iname '*.jpg' -o -iname '*.heic' -o -iname '*.mov' -o -iname '*.mp4' -o "
                     "-iname '*.png' -o -iname '*.dng' -o -iname '*.tif' -o -iname '*.tiff' -o -iname '*.gif' -o -iname '*.webp' -o "
                     "-iname '*.avif' -o -iname '*.cr2' -o -iname '*.cr3' -o -iname '*.nef' -o -iname '*.arw' -o -iname '*.raf' \\) "
                     "-exec stat -f '%z %N' {} + 2>/dev/null\n";
    std::string e;
    if (!s.run(ls, listing, &e)) { error = "The Mac stopped answering while listing files."; return true; }
    writeFileAtomic(listPath, listKey + "\n" + listing);
    return true;
  });
  if (!connected) {
    setStatus({});
    if (error.empty()) {
      std::string e;
      {
        std::lock_guard<std::mutex> lk(poolMu_);
        if (!pool_.empty()) e = pool_[0]->session.errors();
      }
      std::string x = explainSshError(e);
      error = x == "needs-key" ? "This PC is not allowed to sign in to the Mac any more. Add the Mac again." : x;
    }
    return false;
  }
  if (cancel || !error.empty()) { setStatus({}); return false; }

  setStatus("Reading the Mac's Photos library\xE2\x80\xA6");
  std::string err;
  auto model = loadPhotos(db, err, havePsi ? psi : std::wstring());
  if (!model) {
    error = err.empty() ? "Could not read the Mac's Photos library." : err;
    setStatus({});
    return false;
  }
  logLine("mac %s: %s", host_.host.c_str(), model->summary.c_str());

  struct Res { std::string live, render, renderVideo, thumb; int thumbRank = 99; int64_t liveSize = 0; };
  std::unordered_map<std::string, Res> byUuid;
  std::unordered_map<std::string, int64_t> sizes;
  auto rank0 = [](const Res& r) { return r.thumbRank > 0; };
  // Shared-album files by "FOLDER/NAME" (upper case, up to the first dot): the database's name and
  // extension do not always match what is on disk (UUID.MOV for a .MP4, .jpg for .JPG).
  std::unordered_map<std::string, std::string> sharedStill, sharedVideo;
  for (auto& line : split(listing, '\n')) {
    size_t sp = line.find(' ');
    if (sp == std::string::npos) continue;
    int64_t sz = _strtoi64(line.c_str(), nullptr, 10);
    std::string path = line.substr(sp + 1);
    sizes[path] = sz;
    for (const char* root : {"scopes/cloudsharing/data/", "resources/cloudsharing/data/"}) {
      if (!startsWith(path, root)) continue;
      std::string rel = path.substr(strlen(root));
      size_t slash = rel.rfind('/');
      std::string name = slash == std::string::npos ? rel : rel.substr(slash + 1);
      if (upper(name).find(".POSTER.") != std::string::npos) break;
      std::string key = upper(rel.substr(0, slash == std::string::npos ? 0 : slash + 1) + name.substr(0, name.find('.')));
      std::string x = extOf(name);
      bool video = x == "MOV" || x == "MP4" || x == "M4V";
      (video ? sharedVideo : sharedStill)[key] = path;
      break;
    }
    std::string file = baseName(path);
    size_t cut = file.find_first_of("_.");
    if (cut == std::string::npos) continue;
    std::string uuid = file.substr(0, cut), rest = file.substr(cut);
    Res& r = byUuid[uuid];
    std::string ext = extOf(file);
    if (startsWith(path, "originals/")) {
      if (startsWith(rest, "_3") && ext == "MOV") { r.live = path; r.liveSize = sz; }
    } else if (startsWith(path, "resources/renders/")) {
      if (ext == "MOV" || ext == "MP4") { if (rest.find("_2_") != std::string::npos || r.renderVideo.empty()) r.renderVideo = path; }
      else if (startsWith(rest, "_1_201_a")) r.render = path;
      else if (r.render.empty() && rest.find("_a.") != std::string::npos) r.render = path;
    } else if (path.find("cloudsharing/resources/derivatives/") != std::string::npos) {
      if (startsWith(rest, "_4_5005_c") && rank0(r)) { r.thumb = path; r.thumbRank = 0; }
    } else if (startsWith(path, "resources/derivatives/")) {
      int rank = startsWith(rest, "_1_105_c") ? 0 : path.find("/masters/") != std::string::npos ? 2 : 1;
      if ((ext == "JPEG" || ext == "JPG") && rank < r.thumbRank) { r.thumb = path; r.thumbRank = rank; }
    }
  }

  std::vector<SourceFile> files;
  files.reserve(model->assets.size() + 1000);
  int missing = 0, lives = 0, edits = 0, previews = 0;
  for (int i = 0; i < static_cast<int>(model->assets.size()); i++) {
    if (cancel) { setStatus({}); return false; }
    const PhotoAsset& a = model->assets[i];
    std::string sub = (a.dir.empty() ? std::string() : a.dir + "/");
    std::string path = "originals/" + sub + a.file;
    auto sz = sizes.find(path);
    auto res = byUuid.find(a.uuid);
    Res r = res == byUuid.end() ? Res{} : res->second;
    bool previewOnly = false;
    if (sz == sizes.end()) {
      // Shared albums keep their own folder.
      auto& pool = a.kind == 1 ? sharedVideo : sharedStill;
      for (const std::string& key : {upper(sub + a.file.substr(0, a.file.find('.'))), upper(sub + a.uuid)}) {
        auto f = pool.find(key);
        if (f != pool.end()) { sz = sizes.find(f->second); break; }
      }
      // A shared photo the Mac never downloaded: Photos shows its preview, and so can we.
      if (sz == sizes.end() && a.kind == 0 && (a.meta->apple & AF_SHARED) && !r.thumb.empty()) {
        sz = sizes.find(r.thumb);
        previewOnly = sz != sizes.end();
      }
      if (sz != sizes.end()) path = sz->first;
    }
    if (sz == sizes.end()) { missing++; continue; }  // not on this Mac (iCloud-only, or not downloaded)
    if (previewOnly) previews++;
    std::string orig = a.original.empty() ? a.file : a.original;
    if (previewOnly) orig = stemOf(orig) + ".jpeg";
    SourceFile f;
    f.path = path;
    f.name = orig;
    f.size = sz->second;
    f.modified = a.meta->taken;
    f.meta = a.meta;
    f.group = a.uuid;
    f.asset = i;
    f.thumbRef = r.thumb;
    if (a.adjusted) {
      f.renderRef = a.kind == 1 ? r.renderVideo : r.render;
      if (!f.renderRef.empty()) edits++;
    }
    files.push_back(std::move(f));
    if (!r.live.empty() && a.kind == 0) {
      SourceFile v;
      v.path = r.live;
      v.name = stemOf(orig) + ".MOV";
      v.size = r.liveSize;
      v.modified = a.meta->taken;
      v.group = a.uuid;
      files.push_back(std::move(v));
      lives++;
    }
  }
  logLine("mac %s: listed %zu files (%d edits, %d live videos, %d shared previews, %d not on the Mac) in %.1fs", host_.host.c_str(),
          files.size(), edits, lives, previews, missing, nowSec() - t0);
  {
    std::lock_guard<std::mutex> lk(statusMu_);
    model_ = model;
    status_.clear();
  }
  batch(std::move(files));
  return !cancel;
}

}  // namespace

std::shared_ptr<Source> openMac(const MacHost& h) { return std::make_shared<MacSource>(h); }

}  // namespace cr
