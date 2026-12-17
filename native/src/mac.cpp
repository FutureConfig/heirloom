#include "mac.h"

#include <wincrypt.h>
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
T=$(mktemp -d /tmp/cameraroll.XXXXXX) || exit 1
trap 'rm -rf "$T"' EXIT
printf 'CAMERAROLL 1\n'
while IFS= read -r line; do
  cmd=${line%% *}; arg=${line#* }
  case "$cmd" in
    get)
      if [ -f "$arg" ] && [ -r "$arg" ]; then
        s=$(stat -f %z "$arg"); printf 'OK %s\n' "$s"; cat -- "$arg"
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
  swprintf_s(pipeName, L"\\\\.\\pipe\\cameraroll-askpass-%lu-%llu", GetCurrentProcessId(),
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

// Core Data time: seconds since 2001-01-01 00:00 UTC.
Wall wallFromCoreData(double t, bool haveTz, double tzOffset) {
  if (t == 0) return 0;
  double unix = t + 978307200.0;
  if (haveTz) return static_cast<Wall>(std::floor(unix + tzOffset));  // the zone the photo was taken in
  ULARGE_INTEGER u;
  u.QuadPart = static_cast<ULONGLONG>((unix + 11644473600.0) * 10000000.0);
  FILETIME ft{u.LowPart, u.HighPart};
  return wallFromFileTime(ft);
}

struct Schema {
  std::unordered_map<std::string, std::vector<std::string>> cols;  // TABLE -> columns
  bool has(const std::string& t) const { return cols.count(t) > 0; }
  bool has(const std::string& t, const std::string& c) const {
    auto it = cols.find(t);
    return it != cols.end() && std::find(it->second.begin(), it->second.end(), c) != it->second.end();
  }
  /** The first column of `t` that starts with Z_ and ends with `suffix` ("ASSETS"). */
  std::string colEnding(const std::string& t, const std::string& suffix) const {
    auto it = cols.find(t);
    if (it == cols.end()) return {};
    for (auto& c : it->second)
      if (startsWith(c, "Z_") && endsWith(c, suffix)) return c;
    return {};
  }
};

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

  bool query(Session& s, const std::string& sql, Json& out, std::string& err) {
    std::string script = "sqlite3 -readonly -json \"$DB\" " + shq(sql) + "\n";
    std::string text, e;
    int rc = 0;
    if (!s.run("DB=" + shq(db_) + "\n" + script, text, &e, &rc)) { err = "The Mac stopped answering."; return false; }
    if (rc != 0) { err = e.empty() ? "sqlite3 failed" : e; return false; }
    text = trim(text);
    if (text.empty()) { out = Json{}; out.type = Json::Arr; return true; }
    bool ok = false;
    out = parseJson(text, &ok);
    if (!ok) { err = "Could not read sqlite3's output."; return false; }
    return true;
  }

  MacHost host_;
  std::string lib_, db_;
  std::mutex poolMu_;
  std::vector<std::unique_ptr<Slot>> pool_;
  size_t next_ = 0;
};

bool MacSource::enumerate(const Batch& batch, const std::atomic<bool>& cancel, std::string& error) {
  bool result = false;
  bool connected = withSession([&](Session& s) {
    std::string out;
    if (!s.run(kInfoScript, out)) { error = "The Mac stopped answering."; return true; }
    MacInfo info = parseInfo(out);
    if (info.libs.empty()) {
      error = info.locked.empty() ? "No Photos library was found in ~/Pictures on the Mac." : kNoAccess;
      return true;
    }
    lib_ = info.libs[0];
    // A private, consistent snapshot of the database, so Photos can keep running.
    std::string snap =
        "L=" + shq(lib_) + "\n"
        "D=\"$PWD/photos.sqlite\"\n"
        "rm -f \"$D\"\n"
        "if ! sqlite3 -readonly \"$L/database/Photos.sqlite\" \".backup '$D'\" 2>/dev/null; then\n"
        "  cp \"$L/database/Photos.sqlite\" \"$D\" && { cp \"$L/database/Photos.sqlite-wal\" \"$D-wal\" 2>/dev/null; true; }\n"
        "fi\n"
        "[ -s \"$D\" ] && printf '%s' \"$D\"\n";
    std::string e;
    if (!s.run(snap, out, &e) || trim(out).empty()) {
      error = "Could not read the Photos database on the Mac. " + e;
      return true;
    }
    db_ = trim(out);
    if (cancel) return true;

    // Learn the schema: Apple renames tables and columns between macOS versions.
    Json tables;
    if (!query(s, "SELECT m.name AS t, p.name AS c FROM sqlite_master m JOIN pragma_table_info(m.name) p "
                  "WHERE m.type='table' AND m.name LIKE 'Z%'",
               tables, error))
      return true;
    Schema sc;
    for (auto& r : tables.a) sc.cols[r["t"].str()].push_back(r["c"].str());
    std::string A = sc.has("ZASSET") ? "ZASSET" : sc.has("ZGENERICASSET") ? "ZGENERICASSET" : "";
    if (A.empty()) { error = "This Photos library's database is not one Camera Roll knows."; return true; }
    auto col = [&](const std::string& t, const std::string& c, const std::string& as, const std::string& alias) {
      return sc.has(t, c) ? alias + "." + c + " AS " + as : "NULL AS " + as;
    };
    const std::string AA = "ZADDITIONALASSETATTRIBUTES", EX = "ZEXTENDEDATTRIBUTES", DS = "ZASSETDESCRIPTION";
    std::string sql = "SELECT a.Z_PK AS pk, " + col(A, "ZUUID", "uuid", "a") + ", " + col(A, "ZDIRECTORY", "dir", "a") +
                      ", " + col(A, "ZFILENAME", "file", "a") + ", " + col(A, "ZDATECREATED", "created", "a") + ", " +
                      col(A, "ZKIND", "kind", "a") + ", " + col(A, "ZKINDSUBTYPE", "sub", "a") + ", " +
                      col(A, "ZWIDTH", "w", "a") + ", " + col(A, "ZHEIGHT", "h", "a") + ", " +
                      col(A, "ZLATITUDE", "lat", "a") + ", " + col(A, "ZLONGITUDE", "lon", "a") + ", " +
                      col(A, "ZFAVORITE", "fav", "a") + ", " + col(A, "ZDURATION", "dur", "a") + ", " +
                      col(A, "ZAVALANCHEUUID", "burst", "a") + ", " + col(A, "ZHASADJUSTMENTS", "adj", "a");
    std::string from = " FROM " + A + " a";
    if (sc.has(AA)) {
      sql += ", " + col(AA, "ZORIGINALFILENAME", "orig", "aa") + ", " + col(AA, "ZTITLE", "title", "aa") + ", " +
             col(AA, "ZTIMEZONEOFFSET", "tz", "aa") + ", aa.Z_PK AS aapk";
      from += " LEFT JOIN " + AA + " aa ON aa.ZASSET = a.Z_PK";
      if (sc.has(DS, "ZLONGDESCRIPTION") && sc.has(DS, "ZASSETATTRIBUTES")) {
        sql += ", ds.ZLONGDESCRIPTION AS caption";
        from += " LEFT JOIN " + DS + " ds ON ds.ZASSETATTRIBUTES = aa.Z_PK";
      }
    }
    if (sc.has(EX, "ZASSET")) {
      sql += ", " + col(EX, "ZCAMERAMAKE", "make", "ex") + ", " + col(EX, "ZCAMERAMODEL", "model", "ex") + ", " +
             col(EX, "ZLENSMODEL", "lens", "ex") + ", " + col(EX, "ZISO", "iso", "ex") + ", " +
             col(EX, "ZAPERTURE", "fnum", "ex") + ", " + col(EX, "ZSHUTTERSPEED", "shutter", "ex") + ", " +
             col(EX, "ZFOCALLENGTH", "focal", "ex");
      from += " LEFT JOIN " + EX + " ex ON ex.ZASSET = a.Z_PK";
    }
    std::string where = " WHERE 1=1";
    if (sc.has(A, "ZTRASHEDSTATE")) where += " AND a.ZTRASHEDSTATE = 0";
    if (sc.has(A, "ZHIDDEN")) where += " AND a.ZHIDDEN = 0";
    if (sc.has(A, "ZVISIBILITYSTATE")) where += " AND (a.ZVISIBILITYSTATE IS NULL OR a.ZVISIBILITYSTATE = 0)";
    Json assets;
    if (!query(s, sql + from + where, assets, error)) return true;
    if (cancel) return true;

    // Albums, people and keywords, each through whatever join table this version uses.
    std::unordered_map<int64_t, std::vector<std::string>> albums, people, keywords;
    for (auto& t : sc.cols) {
      const std::string& name = t.first;
      if (!startsWith(name, "Z_")) continue;
      std::string albumCol = sc.colEnding(name, "ALBUMS"), assetCol = sc.colEnding(name, "ASSETS");
      if (endsWith(name, "ASSETS") && !albumCol.empty() && !assetCol.empty() && sc.has("ZGENERICALBUM", "ZTITLE")) {
        Json rows;
        std::string q = "SELECT j." + assetCol + " AS a, g.ZTITLE AS t FROM " + name +
                        " j JOIN ZGENERICALBUM g ON g.Z_PK = j." + albumCol + " WHERE g.ZTITLE IS NOT NULL AND g.ZTITLE <> ''" +
                        (sc.has("ZGENERICALBUM", "ZTRASHEDSTATE") ? " AND g.ZTRASHEDSTATE = 0" : "") +
                        (sc.has("ZGENERICALBUM", "ZKIND") ? " AND g.ZKIND = 2" : "");
        std::string e2;
        if (query(s, q, rows, e2))
          for (auto& r : rows.a) albums[r["a"].i64()].push_back(r["t"].str());
      }
      std::string kwCol = sc.colEnding(name, "KEYWORDS"), aaCol = sc.colEnding(name, "ASSETATTRIBUTES");
      if (endsWith(name, "KEYWORDS") && !kwCol.empty() && !aaCol.empty() && sc.has("ZKEYWORD", "ZTITLE") && sc.has(AA)) {
        Json rows;
        std::string q = "SELECT aa.ZASSET AS a, k.ZTITLE AS t FROM " + name + " j JOIN ZKEYWORD k ON k.Z_PK = j." +
                        kwCol + " JOIN " + AA + " aa ON aa.Z_PK = j." + aaCol;
        std::string e2;
        if (query(s, q, rows, e2))
          for (auto& r : rows.a) keywords[r["a"].i64()].push_back(r["t"].str());
      }
    }
    if (sc.has("ZDETECTEDFACE") && sc.has("ZPERSON")) {
      std::string fa = sc.has("ZDETECTEDFACE", "ZASSETFORFACE") ? "ZASSETFORFACE" : sc.has("ZDETECTEDFACE", "ZASSET") ? "ZASSET" : "";
      std::string fp = sc.has("ZDETECTEDFACE", "ZPERSONFORFACE") ? "ZPERSONFORFACE" : sc.has("ZDETECTEDFACE", "ZPERSON") ? "ZPERSON" : "";
      std::string nameExpr = sc.has("ZPERSON", "ZDISPLAYNAME") && sc.has("ZPERSON", "ZFULLNAME")
                                 ? "COALESCE(NULLIF(p.ZDISPLAYNAME, ''), p.ZFULLNAME)"
                                 : sc.has("ZPERSON", "ZFULLNAME") ? "p.ZFULLNAME" : "";
      if (!fa.empty() && !fp.empty() && !nameExpr.empty()) {
        Json rows;
        std::string q = "SELECT DISTINCT f." + fa + " AS a, " + nameExpr + " AS t FROM ZDETECTEDFACE f JOIN ZPERSON p ON p.Z_PK = f." +
                        fp + " WHERE " + nameExpr + " IS NOT NULL AND " + nameExpr + " <> ''";
        std::string e2;
        if (query(s, q, rows, e2))
          for (auto& r : rows.a) people[r["a"].i64()].push_back(r["t"].str());
      }
    }
    if (cancel) return true;

    // Every file in the library, with sizes: originals, Live Photo videos, edits and previews.
    std::string listing;
    std::string ls = "cd " + shq(lib_) + " || exit 1\n"
                     "find originals resources/renders resources/derivatives -type f "
                     "\\( -name '*.jpeg' -o -name '*.jpg' -o -name '*.heic' -o -name '*.mov' -o -name '*.mp4' -o "
                     "-name '*.png' -o -name '*.dng' -o -name '*.tif' -o -name '*.tiff' -o -name '*.gif' -o -name '*.JPG' -o "
                     "-name '*.HEIC' -o -name '*.MOV' -o -name '*.PNG' -o -name '*.MP4' -o -name '*.webp' -o -name '*.avif' \\) "
                     "-exec stat -f '%z %N' {} + 2>/dev/null\n";
    if (!s.run(ls, listing, &e)) { error = "The Mac stopped answering while listing files."; return true; }
    struct Res { std::string original, live, render, renderVideo, thumb; int thumbRank = 99; int64_t origSize = 0, liveSize = 0; };
    std::unordered_map<std::string, Res> byUuid;
    std::unordered_map<std::string, int64_t> sizes;
    for (auto& line : split(listing, '\n')) {
      size_t sp = line.find(' ');
      if (sp == std::string::npos) continue;
      int64_t sz = _strtoi64(line.c_str(), nullptr, 10);
      std::string path = line.substr(sp + 1);
      sizes[path] = sz;
      std::string file = baseName(path);
      size_t cut = file.find_first_of("_.");
      if (cut == std::string::npos) continue;
      std::string uuid = file.substr(0, cut), rest = file.substr(cut);
      Res& r = byUuid[uuid];
      std::string ext = extOf(file);
      if (startsWith(path, "originals/")) {
        if (rest == "_3.mov" || (startsWith(rest, "_3") && ext == "MOV")) { r.live = path; r.liveSize = sz; }
      } else if (startsWith(path, "resources/renders/")) {
        if (ext == "MOV" || ext == "MP4") { if (rest.find("_2_") != std::string::npos || r.renderVideo.empty()) r.renderVideo = path; }
        else if (startsWith(rest, "_1_201_a")) r.render = path;
        else if (r.render.empty() && rest.find("_a.") != std::string::npos) r.render = path;
      } else if (startsWith(path, "resources/derivatives/")) {
        int rank = startsWith(rest, "_1_105_c") ? 0 : path.find("/masters/") != std::string::npos ? 2 : 1;
        if (ext == "JPEG" || ext == "JPG") {
          if (rank < r.thumbRank) { r.thumb = path; r.thumbRank = rank; }
        }
      }
    }

    std::vector<SourceFile> files;
    for (auto& a : assets.a) {
      if (cancel) return true;
      std::string uuid = a["uuid"].str(), dir = a["dir"].str(), file = a["file"].str();
      if (uuid.empty() || file.empty()) continue;
      std::string path = "originals/" + (dir.empty() ? std::string() : dir + "/") + file;
      auto sz = sizes.find(path);
      if (sz == sizes.end()) continue;  // not on this Mac (or a shared item): nothing to show
      auto res = byUuid.find(uuid);
      Res r = res == byUuid.end() ? Res{} : res->second;
      auto m = std::make_shared<Meta>();
      bool haveTz = !a["tz"].isNull();
      m->taken = wallFromCoreData(a["created"].num(), haveTz, a["tz"].num());
      m->width = static_cast<int>(a["w"].i64());
      m->height = static_cast<int>(a["h"].i64());
      m->make = a["make"].str();
      m->model = a["model"].str();
      m->lens = a["lens"].str();
      m->iso = static_cast<int>(a["iso"].i64());
      m->fnumber = std::round(a["fnum"].num() * 10) / 10;
      m->exposure = exposureText(a["shutter"].num());
      m->focal = std::round(a["focal"].num() * 10) / 10;
      double lat = a["lat"].num(-180), lon = a["lon"].num(-180);
      if (lat > -90.5 && lat < 90.5 && lon > -180.5 && lon < 180.5 && !(lat == 0 && lon == 0) && lat != -180) {
        m->hasLocation = true;
        m->lat = std::round(lat * 1e6) / 1e6;
        m->lon = std::round(lon * 1e6) / 1e6;
      }
      int kind = static_cast<int>(a["kind"].i64()), sub = static_cast<int>(a["sub"].i64());
      if (kind == 1) m->duration = a["dur"].num();
      if (sub == 1) m->panorama = true;
      if (sub == 10) m->userComment = "Screenshot";
      m->burstId = a["burst"].str();
      m->caption = a["caption"].str();
      m->title = a["title"].str();
      m->favorite = a["fav"].i64() != 0;
      int64_t pk = a["pk"].i64();
      if (auto it = albums.find(pk); it != albums.end()) m->albums = it->second;
      if (auto it = people.find(pk); it != people.end()) {
        m->people = it->second;
        std::sort(m->people.begin(), m->people.end());
        m->people.erase(std::unique(m->people.begin(), m->people.end()), m->people.end());
      }
      if (auto it = keywords.find(pk); it != keywords.end()) {
        for (auto& k : it->second) m->keywords += (m->keywords.empty() ? "" : ", ") + k;
      }
      m->complete = true;  // the library knows it all; no need to read the file

      std::string orig = a["orig"].str();
      if (orig.empty()) orig = file;
      SourceFile f;
      f.path = path;
      f.name = orig;
      f.size = sz->second;
      f.modified = m->taken;
      f.meta = m;
      f.group = uuid;
      f.thumbRef = r.thumb;
      bool adjusted = a["adj"].i64() != 0;
      if (adjusted) f.renderRef = kind == 1 ? r.renderVideo : r.render;
      files.push_back(f);
      if (!r.live.empty() && kind == 0) {
        SourceFile v;
        v.path = r.live;
        v.name = stemOf(orig) + ".MOV";
        v.size = r.liveSize;
        v.modified = m->taken;
        v.group = uuid;
        files.push_back(std::move(v));
      }
      if (files.size() >= 1000) batch(std::move(files)), files.clear();
    }
    if (!files.empty()) batch(std::move(files));
    logLine("mac %s: %zu assets, %zu albums links, %zu people links", host_.host.c_str(), assets.a.size(), albums.size(),
            people.size());
    result = !cancel;
    return true;
  });
  if (!connected && error.empty()) {
    std::string e;
    {
      std::lock_guard<std::mutex> lk(poolMu_);
      if (!pool_.empty()) e = pool_[0]->session.errors();
    }
    std::string x = explainSshError(e);
    error = x == "needs-key" ? "This PC is not allowed to sign in to the Mac any more. Add the Mac again." : x;
  }
  return result;
}

}  // namespace

std::shared_ptr<Source> openMac(const MacHost& h) { return std::make_shared<MacSource>(h); }

}  // namespace cr
