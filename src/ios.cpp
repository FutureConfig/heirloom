// winsock2 must come before windows.h (pulled in by util.h)
#include <winsock2.h>
#include <ws2tcpip.h>

#include "ios.h"
#define SECURITY_WIN32
#include <ncrypt.h>
#include <schannel.h>
#include <security.h>
#include <wincrypt.h>

#include <shlobj.h>

#include <mutex>

#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "secur32.lib")
#pragma comment(lib, "crypt32.lib")
#pragma comment(lib, "ncrypt.lib")

namespace cr {

namespace {

// ---- sockets --------------------------------------------------------------------------------
struct Sock {
  SOCKET s = INVALID_SOCKET;
  ~Sock() { close(); }
  void close() {
    if (s != INVALID_SOCKET) { closesocket(s); s = INVALID_SOCKET; }
  }
  bool connectMux(int timeoutMs = 15000) {
    static std::once_flag once;
    std::call_once(once, [] { WSADATA w; WSAStartup(MAKEWORD(2, 2), &w); });
    s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return false;
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(27015);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::connect(s, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0) { close(); return false; }
    DWORD t = static_cast<DWORD>(timeoutMs);
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&t), sizeof t);
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&t), sizeof t);
    BOOL nd = TRUE;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nd), sizeof nd);
    int buf = 4 << 20;
    setsockopt(s, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&buf), sizeof buf);
    return true;
  }
  bool sendAll(const void* p, size_t n) {
    const char* c = static_cast<const char*>(p);
    while (n) {
      int k = ::send(s, c, static_cast<int>(std::min<size_t>(n, 1 << 20)), 0);
      if (k <= 0) return false;
      c += k;
      n -= static_cast<size_t>(k);
    }
    return true;
  }
  int recvSome(void* p, size_t n) { return ::recv(s, static_cast<char*>(p), static_cast<int>(std::min<size_t>(n, 1 << 24)), 0); }
  bool recvAll(void* p, size_t n) {
    char* c = static_cast<char*>(p);
    while (n) {
      int k = recvSome(c, n);
      if (k <= 0) return false;
      c += k;
      n -= static_cast<size_t>(k);
    }
    return true;
  }
};

// ---- usbmux -----------------------------------------------------------------------------------
Plist muxMessage(const char* type) {
  Plist p = Plist::dict();
  p.set("MessageType", Plist::str(type));
  p.set("ClientVersionString", Plist::str("Heirloom"));
  p.set("ProgName", Plist::str("Heirloom"));
  p.set("kLibUSBMuxVersion", Plist::integer(3));
  return p;
}
bool muxSend(Sock& s, const Plist& msg, uint32_t tag) {
  std::string body = toXmlPlist(msg);
  uint32_t h[4] = {static_cast<uint32_t>(16 + body.size()), 1, 8, tag};
  return s.sendAll(h, 16) && s.sendAll(body.data(), body.size());
}
bool muxRecv(Sock& s, Plist& out) {
  uint32_t h[4];
  if (!s.recvAll(h, 16) || h[0] < 16 || h[0] > (64u << 20)) return false;
  std::string body(h[0] - 16, '\0');
  if (!body.empty() && !s.recvAll(body.data(), body.size())) return false;
  return parsePlist(body, out);
}
bool muxCall(const Plist& msg, Plist& reply) {
  Sock s;
  return s.connectMux() && muxSend(s, msg, 1) && muxRecv(s, reply);
}

// ---- a pipe to a port on the phone, optionally TLS ------------------------------------------
struct Stream {
  Sock sock;
  bool tls = false;
  CredHandle cred{};
  CtxtHandle ctx{};
  bool haveCred = false, haveCtx = false;
  SecPkgContext_StreamSizes sizes{};
  std::string raw;     // received, not yet decrypted
  std::string plain;   // decrypted, not yet consumed
  size_t plainPos = 0;

  ~Stream() {
    if (haveCtx) DeleteSecurityContext(&ctx);
    if (haveCred) FreeCredentialsHandle(&cred);
  }

  bool open(int muxId, int port, std::string& err) {
    if (!sock.connectMux()) { err = "Apple Mobile Device Service is not running."; return false; }
    Plist m = muxMessage("Connect");
    m.set("DeviceID", Plist::integer(muxId));
    m.set("PortNumber", Plist::integer(((port & 0xFF) << 8) | ((port >> 8) & 0xFF)));
    Plist r;
    if (!muxSend(sock, m, 2) || !muxRecv(sock, r)) { err = "No answer from Apple Mobile Device Service."; return false; }
    if (r["Number"].num(-1) != 0) {
      err = fmt("The phone refused the connection (usbmux %lld).", static_cast<long long>(r["Number"].num(-1)));
      return false;
    }
    return true;
  }

  bool write(const void* p, size_t n) {
    if (!tls) return sock.sendAll(p, n);
    const char* c = static_cast<const char*>(p);
    std::string buf;
    while (n) {
      size_t take = std::min<size_t>(n, sizes.cbMaximumMessage);
      buf.assign(sizes.cbHeader + take + sizes.cbTrailer, '\0');
      memcpy(buf.data() + sizes.cbHeader, c, take);
      SecBuffer b[4] = {{sizes.cbHeader, SECBUFFER_STREAM_HEADER, buf.data()},
                        {static_cast<ULONG>(take), SECBUFFER_DATA, buf.data() + sizes.cbHeader},
                        {sizes.cbTrailer, SECBUFFER_STREAM_TRAILER, buf.data() + sizes.cbHeader + take},
                        {0, SECBUFFER_EMPTY, nullptr}};
      SecBufferDesc d{SECBUFFER_VERSION, 4, b};
      if (EncryptMessage(&ctx, 0, &d, 0) != SEC_E_OK) return false;
      if (!sock.sendAll(buf.data(), b[0].cbBuffer + b[1].cbBuffer + b[2].cbBuffer)) return false;
      c += take;
      n -= take;
    }
    return true;
  }

  bool fillRaw() {
    char tmp[1 << 16];
    int k = sock.recvSome(tmp, sizeof tmp);
    if (k <= 0) return false;
    raw.append(tmp, static_cast<size_t>(k));
    return true;
  }

  bool decryptMore() {
    for (;;) {
      if (raw.empty() && !fillRaw()) return false;
      SecBuffer b[4] = {{static_cast<ULONG>(raw.size()), SECBUFFER_DATA, raw.data()},
                        {0, SECBUFFER_EMPTY, nullptr},
                        {0, SECBUFFER_EMPTY, nullptr},
                        {0, SECBUFFER_EMPTY, nullptr}};
      SecBufferDesc d{SECBUFFER_VERSION, 4, b};
      SECURITY_STATUS st = DecryptMessage(&ctx, &d, 0, nullptr);
      if (st == SEC_E_INCOMPLETE_MESSAGE) {
        if (!fillRaw()) return false;
        continue;
      }
      if (st != SEC_E_OK) return false;  // renegotiation / close_notify: not expected here
      std::string extra;
      for (auto& x : b) {
        if (x.BufferType == SECBUFFER_DATA && x.cbBuffer) plain.append(static_cast<char*>(x.pvBuffer), x.cbBuffer);
        if (x.BufferType == SECBUFFER_EXTRA && x.cbBuffer) extra.assign(raw.data() + raw.size() - x.cbBuffer, x.cbBuffer);
      }
      raw.swap(extra);
      return true;
    }
  }

  bool read(void* p, size_t n) {
    if (!tls) return sock.recvAll(p, n);
    char* c = static_cast<char*>(p);
    while (n) {
      if (plainPos >= plain.size()) {
        plain.clear();
        plainPos = 0;
        if (!decryptMore()) return false;
        continue;
      }
      size_t take = std::min(n, plain.size() - plainPos);
      memcpy(c, plain.data() + plainPos, take);
      plainPos += take;
      c += take;
      n -= take;
    }
    return true;
  }

  bool startTls(PCCERT_CONTEXT cert, std::string& err) {
    SCHANNEL_CRED sc{};
    sc.dwVersion = SCHANNEL_CRED_VERSION;
    sc.cCreds = 1;
    sc.paCred = &cert;
    sc.grbitEnabledProtocols = SP_PROT_TLS1_2_CLIENT;
    sc.dwFlags = SCH_CRED_MANUAL_CRED_VALIDATION | SCH_CRED_NO_DEFAULT_CREDS | SCH_CRED_NO_SERVERNAME_CHECK;
    TimeStamp exp;
    SECURITY_STATUS st = AcquireCredentialsHandleW(nullptr, const_cast<LPWSTR>(UNISP_NAME_W), SECPKG_CRED_OUTBOUND, nullptr,
                                                   &sc, nullptr, nullptr, &cred, &exp);
    if (st != SEC_E_OK) { err = fmt("TLS credentials failed (0x%08X).", static_cast<unsigned>(st)); return false; }
    haveCred = true;
    const ULONG want = ISC_REQ_SEQUENCE_DETECT | ISC_REQ_REPLAY_DETECT | ISC_REQ_CONFIDENTIALITY | ISC_REQ_ALLOCATE_MEMORY |
                       ISC_REQ_STREAM | ISC_REQ_USE_SUPPLIED_CREDS | ISC_REQ_MANUAL_CRED_VALIDATION;
    ULONG attr = 0;
    bool first = true;
    raw.clear();
    for (int rounds = 0; rounds < 64; rounds++) {
      SecBuffer in[2] = {{static_cast<ULONG>(raw.size()), SECBUFFER_TOKEN, raw.data()}, {0, SECBUFFER_EMPTY, nullptr}};
      SecBufferDesc inD{SECBUFFER_VERSION, 2, in};
      SecBuffer out[1] = {{0, SECBUFFER_TOKEN, nullptr}};
      SecBufferDesc outD{SECBUFFER_VERSION, 1, out};
      st = InitializeSecurityContextW(&cred, first ? nullptr : &ctx, nullptr, want, 0, 0, first ? nullptr : &inD, 0,
                                      first ? &ctx : nullptr, &outD, &attr, nullptr);
      if (first) haveCtx = SUCCEEDED(st) || st == SEC_I_CONTINUE_NEEDED;
      first = false;
      if (out[0].pvBuffer) {
        bool sent = out[0].cbBuffer == 0 || sock.sendAll(out[0].pvBuffer, out[0].cbBuffer);
        FreeContextBuffer(out[0].pvBuffer);
        if (!sent) { err = "The phone closed the connection during TLS."; return false; }
      }
      if (st == SEC_E_INCOMPLETE_MESSAGE) {
        if (!fillRaw()) { err = "The phone closed the connection during TLS."; return false; }
        continue;
      }
      if (st == SEC_I_INCOMPLETE_CREDENTIALS) continue;  // the certificate is in the credentials; go again
      if (in[1].BufferType == SECBUFFER_EXTRA && in[1].cbBuffer) raw = raw.substr(raw.size() - in[1].cbBuffer);
      else if (st != SEC_E_INCOMPLETE_MESSAGE) raw.clear();
      if (st == SEC_E_OK) {
        QueryContextAttributesW(&ctx, SECPKG_ATTR_STREAM_SIZES, &sizes);
        tls = true;
        return true;
      }
      if (st != SEC_I_CONTINUE_NEEDED) {
        err = fmt("TLS with the phone failed (0x%08X).", static_cast<unsigned>(st));
        return false;
      }
      if (raw.empty() && !fillRaw()) { err = "The phone closed the connection during TLS."; return false; }
    }
    err = "TLS with the phone did not finish.";
    return false;
  }
};

// ---- pairing keys ---------------------------------------------------------------------------
std::string pemToDer(const std::string& pem) {
  DWORD n = 0;
  if (!CryptStringToBinaryA(pem.c_str(), static_cast<DWORD>(pem.size()), CRYPT_STRING_BASE64HEADER, nullptr, &n, nullptr, nullptr))
    return {};
  std::string der(n, '\0');
  if (!CryptStringToBinaryA(pem.c_str(), static_cast<DWORD>(pem.size()), CRYPT_STRING_BASE64HEADER,
                            reinterpret_cast<BYTE*>(der.data()), &n, nullptr, nullptr))
    return {};
  der.resize(n);
  return der;
}

/** Wraps a PKCS#1 RSA key in a PKCS#8 PrivateKeyInfo, so both formats import the same way. */
std::string pkcs1ToPkcs8(const std::string& pk1) {
  auto len = [](size_t n) {
    std::string o;
    if (n < 128) o += static_cast<char>(n);
    else if (n < 256) { o += '\x81'; o += static_cast<char>(n); }
    else if (n < 65536) { o += '\x82'; o += static_cast<char>(n >> 8); o += static_cast<char>(n & 255); }
    else { o += '\x83'; o += static_cast<char>(n >> 16); o += static_cast<char>((n >> 8) & 255); o += static_cast<char>(n & 255); }
    return o;
  };
  static const char algId[] = "\x30\x0d\x06\x09\x2a\x86\x48\x86\xf7\x0d\x01\x01\x01\x05\x00";
  std::string body = std::string("\x02\x01\x00", 3) + std::string(algId, 15) + "\x04" + len(pk1.size()) + pk1;
  return "\x30" + len(body.size()) + body;
}

PCCERT_CONTEXT clientCert(const Plist& pr, const std::string& udid, std::string& err) {
  std::string certDer = pemToDer(pr["HostCertificate"].s);
  std::string keyPem = pr["HostPrivateKey"].s;
  std::string keyDer = pemToDer(keyPem);
  if (certDer.empty() || keyDer.empty()) { err = "The pairing record has no host certificate."; return nullptr; }
  if (keyPem.find("RSA PRIVATE KEY") != std::string::npos) keyDer = pkcs1ToPkcs8(keyDer);
  PCCERT_CONTEXT cert = CertCreateCertificateContext(X509_ASN_ENCODING | PKCS_7_ASN_ENCODING,
                                                     reinterpret_cast<const BYTE*>(certDer.data()), static_cast<DWORD>(certDer.size()));
  if (!cert) { err = "The pairing certificate could not be read."; return nullptr; }
  // Schannel needs the key in a key store it can open by name.
  NCRYPT_PROV_HANDLE prov = 0;
  NCRYPT_KEY_HANDLE key = 0;
  std::wstring name = L"Heirloom iPhone " + wide(udid);
  SECURITY_STATUS st = NCryptOpenStorageProvider(&prov, MS_KEY_STORAGE_PROVIDER, 0);
  if (st == ERROR_SUCCESS) {
    // The copy kept under the app's earlier name.
    NCRYPT_KEY_HANDLE old = 0;
    std::wstring oldName = L"CameraRoll iPhone " + wide(udid);
    if (NCryptOpenKey(prov, &old, oldName.c_str(), 0, NCRYPT_SILENT_FLAG) == ERROR_SUCCESS) NCryptDeleteKey(old, NCRYPT_SILENT_FLAG);
    NCryptBuffer b{static_cast<ULONG>((name.size() + 1) * sizeof(wchar_t)), NCRYPTBUFFER_PKCS_KEY_NAME, name.data()};
    NCryptBufferDesc desc{NCRYPTBUFFER_VERSION, 1, &b};
    st = NCryptImportKey(prov, 0, NCRYPT_PKCS8_PRIVATE_KEY_BLOB, &desc, &key, reinterpret_cast<BYTE*>(keyDer.data()),
                         static_cast<DWORD>(keyDer.size()), NCRYPT_OVERWRITE_KEY_FLAG | NCRYPT_SILENT_FLAG);
  }
  if (key) NCryptFreeObject(key);
  if (prov) NCryptFreeObject(prov);
  SecureZeroMemory(keyDer.data(), keyDer.size());
  if (st != ERROR_SUCCESS) {
    CertFreeCertificateContext(cert);
    err = fmt("The pairing key could not be loaded (0x%08X).", static_cast<unsigned>(st));
    return nullptr;
  }
  CRYPT_KEY_PROV_INFO kpi{};
  kpi.pwszContainerName = name.data();
  kpi.pwszProvName = const_cast<LPWSTR>(MS_KEY_STORAGE_PROVIDER);
  kpi.dwProvType = 0;
  kpi.dwKeySpec = 0;
  if (!CertSetCertificateContextProperty(cert, CERT_KEY_PROV_INFO_PROP_ID, 0, &kpi)) {
    CertFreeCertificateContext(cert);
    err = "The pairing key could not be attached.";
    return nullptr;
  }
  return cert;
}

bool readPairRecord(const std::string& udid, Plist& out) {
  Plist m = muxMessage("ReadPairRecord");
  m.set("PairRecordID", Plist::str(udid));
  Plist r;
  if (muxCall(m, r) && r["PairRecordData"].type == Plist::Data && parsePlist(r["PairRecordData"].s, out) && out.has("HostID"))
    return true;
  // Apple keeps them here too (readable only by administrators on some PCs).
  std::string t;
  PWSTR pd = nullptr;
  std::wstring dir;
  if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_ProgramData, 0, nullptr, &pd))) dir = pd;
  CoTaskMemFree(pd);
  return !dir.empty() && readFile(dir + L"\\Apple\\Lockdown\\" + wide(udid) + L".plist", t) && parsePlist(t, out) &&
         out.has("HostID");
}

// lockdown framing: 4-byte big-endian length + XML plist
bool ldSend(Stream& s, const Plist& p) {
  std::string body = toXmlPlist(p);
  uint32_t n = static_cast<uint32_t>(body.size());
  unsigned char h[4] = {static_cast<unsigned char>(n >> 24), static_cast<unsigned char>(n >> 16),
                        static_cast<unsigned char>(n >> 8), static_cast<unsigned char>(n)};
  return s.write(h, 4) && s.write(body.data(), body.size());
}
bool ldRecv(Stream& s, Plist& p) {
  unsigned char h[4];
  if (!s.read(h, 4)) return false;
  uint32_t n = (uint32_t(h[0]) << 24) | (uint32_t(h[1]) << 16) | (uint32_t(h[2]) << 8) | h[3];
  if (n > (16u << 20)) return false;
  std::string body(n, '\0');
  return s.read(body.data(), n) && parsePlist(body, p);
}
Plist ldRequest(const char* req) {
  Plist p = Plist::dict();
  p.set("Label", Plist::str("Heirloom"));
  p.set("Request", Plist::str(req));
  return p;
}

std::string explainLockdown(const std::string& e) {
  if (e == "PasswordProtected") return "Unlock the iPhone and try again.";
  if (e == "InvalidHostID" || e == "InvalidPairRecord")
    return "The iPhone no longer trusts this PC. Unplug it, plug it in again and tap Trust (Apple Devices must be open).";
  if (e == "SessionInactive") return "The iPhone ended the session.";
  return e.empty() ? std::string("The iPhone refused the request.") : "The iPhone said: " + e;
}

}  // namespace

// ---- public ----------------------------------------------------------------------------------
bool iosServiceRunning() {
  Sock s;
  return s.connectMux(2000);
}

std::vector<IosDevice> iosDevices(std::string* error) {
  std::vector<IosDevice> out;
  Plist r;
  if (!muxCall(muxMessage("ListDevices"), r)) {
    if (error) *error = "Apple Mobile Device Service is not running (install Apple Devices from the Microsoft Store).";
    return out;
  }
  for (auto& d : r["DeviceList"].a) {
    const Plist& p = d["Properties"];
    IosDevice x;
    x.muxId = static_cast<int>(d["DeviceID"].num(p["DeviceID"].num()));
    x.udid = p["SerialNumber"].text();
    x.connection = p["ConnectionType"].text();
    if (x.connection != "USB" || x.udid.empty()) continue;
    // Some service versions report the UDID without its dash.
    if (x.udid.size() == 24 && x.udid.find('-') == std::string::npos) x.udid.insert(8, "-");
    out.push_back(x);
  }
  return out;
}

struct IosSession::Impl {
  std::mutex mu;
  Stream ld;
  Plist pair;
  PCCERT_CONTEXT cert = nullptr;
  ~Impl() {
    if (cert) CertFreeCertificateContext(cert);
  }
};

struct IosSession::Afc::Conn {
  Stream s;
};

IosSession::IosSession() : impl_(std::make_unique<Impl>()) {}
IosSession::~IosSession() = default;

bool IosSession::open(const IosDevice& d, std::string& error) {
  dev_ = d;
  Impl& m = *impl_;
  if (!readPairRecord(d.udid, m.pair)) {
    error = "This PC is not paired with the iPhone yet. Open Apple Devices, unlock the phone and tap Trust.";
    return false;
  }
  m.cert = clientCert(m.pair, d.udid, error);
  if (!m.cert) return false;
  if (!m.ld.open(d.muxId, 62078, error)) return false;
  Plist r;
  if (!ldSend(m.ld, ldRequest("QueryType")) || !ldRecv(m.ld, r) || r["Type"].text() != "com.apple.mobile.lockdown") {
    error = "The iPhone's lockdown service did not answer.";
    return false;
  }
  Plist ss = ldRequest("StartSession");
  ss.set("HostID", m.pair["HostID"]);
  std::string buid = m.pair["SystemBUID"].text();
  if (buid.empty()) {
    Plist b;
    if (muxCall(muxMessage("ReadBUID"), b)) buid = b["BUID"].text();
  }
  ss.set("SystemBUID", Plist::str(buid));
  if (!ldSend(m.ld, ss) || !ldRecv(m.ld, r)) { error = "The iPhone closed the connection."; return false; }
  if (r.has("Error")) { error = explainLockdown(r["Error"].text()); return false; }
  if (r["EnableSessionSSL"].b && !m.ld.startTls(m.cert, error)) return false;
  dev_.name = value("DeviceName").text();
  dev_.productType = value("ProductType").text();
  dev_.iosVersion = value("ProductVersion").text();
  return true;
}

Plist IosSession::value(const std::string& key, const std::string& domain) {
  std::lock_guard<std::mutex> lk(impl_->mu);
  Plist q = ldRequest("GetValue");
  if (!key.empty()) q.set("Key", Plist::str(key));
  if (!domain.empty()) q.set("Domain", Plist::str(domain));
  Plist r;
  if (!ldSend(impl_->ld, q) || !ldRecv(impl_->ld, r)) return {};
  return r["Value"];
}

std::unique_ptr<IosSession::Afc> IosSession::afc(std::string& error) {
  int port = 0;
  bool ssl = false;
  {
    std::lock_guard<std::mutex> lk(impl_->mu);
    Plist q = ldRequest("StartService");
    q.set("Service", Plist::str("com.apple.afc"));
    Plist r;
    if (!ldSend(impl_->ld, q) || !ldRecv(impl_->ld, r)) { error = "The iPhone stopped answering."; return nullptr; }
    if (r.has("Error")) { error = explainLockdown(r["Error"].text()); return nullptr; }
    port = static_cast<int>(r["Port"].num());
    ssl = r["EnableServiceSSL"].b;
  }
  auto a = std::unique_ptr<Afc>(new Afc());
  a->c_ = std::make_unique<Afc::Conn>();
  if (!a->c_->s.open(dev_.muxId, port, error)) return nullptr;
  if (ssl && !a->c_->s.startTls(impl_->cert, error)) return nullptr;
  return a;
}

// ---- AFC ---------------------------------------------------------------------------------------
namespace {
enum : uint64_t {
  AFC_STATUS = 1, AFC_DATA = 2, AFC_READ_DIR = 3, AFC_FILE_INFO = 10, AFC_FILE_OPEN = 13, AFC_FILE_OPEN_RES = 14,
  AFC_FILE_READ = 15, AFC_FILE_SEEK = 17, AFC_FILE_CLOSE = 20,
};
std::string u64le(uint64_t v) { return std::string(reinterpret_cast<const char*>(&v), 8); }
const char* afcErrorText(uint64_t code) {
  switch (code) {
    case 7: return "invalid argument";
    case 8: return "not found";
    case 9: return "is a folder";
    case 10: return "permission denied";
    case 14: return "end of data";
    case 15: return "not supported";
    default: return "error";
  }
}
}  // namespace

IosSession::Afc::~Afc() = default;
bool IosSession::Afc::ok() const { return c_ && c_->s.sock.s != INVALID_SOCKET; }

bool IosSession::Afc::request(uint64_t op, const std::string& params, uint64_t& replyOp, std::string& reply) {
  if (!ok()) { err_ = "not connected"; return false; }
  std::string pkt = "CFA6LPAA";
  uint64_t total = 40 + params.size();
  pkt += u64le(total) + u64le(total) + u64le(++packet_) + u64le(op) + params;
  if (!c_->s.write(pkt.data(), pkt.size())) { err_ = "the iPhone stopped answering"; c_->s.sock.close(); return false; }
  char h[40];
  if (!c_->s.read(h, 40) || memcmp(h, "CFA6LPAA", 8) != 0) { err_ = "the iPhone stopped answering"; c_->s.sock.close(); return false; }
  uint64_t entire, thisLen, num;
  memcpy(&entire, h + 8, 8);
  memcpy(&thisLen, h + 16, 8);
  memcpy(&num, h + 24, 8);
  memcpy(&replyOp, h + 32, 8);
  if (entire < 40 || entire > (64ull << 20)) { err_ = "bad reply"; c_->s.sock.close(); return false; }
  reply.resize(static_cast<size_t>(entire - 40));
  if (!reply.empty() && !c_->s.read(reply.data(), reply.size())) { err_ = "the iPhone stopped answering"; c_->s.sock.close(); return false; }
  if (replyOp == AFC_STATUS) {
    uint64_t code = 0;
    if (reply.size() >= 8) memcpy(&code, reply.data(), 8);
    if (code != 0) { err_ = afcErrorText(code); return false; }
  }
  return true;
}

bool IosSession::Afc::list(const std::string& path, std::vector<std::string>& names) {
  names.clear();
  uint64_t op;
  std::string r;
  if (!request(AFC_READ_DIR, path + std::string(1, '\0'), op, r)) return false;
  size_t i = 0;
  while (i < r.size()) {
    size_t z = r.find('\0', i);
    if (z == std::string::npos) z = r.size();
    std::string n = r.substr(i, z - i);
    if (!n.empty() && n != "." && n != "..") names.push_back(n);
    i = z + 1;
  }
  return true;
}

bool IosSession::Afc::info(const std::string& path, AfcInfo& out) {
  uint64_t op;
  std::string r;
  if (!request(AFC_FILE_INFO, path + std::string(1, '\0'), op, r)) return false;
  std::vector<std::string> kv;
  size_t i = 0;
  while (i < r.size()) {
    size_t z = r.find('\0', i);
    if (z == std::string::npos) z = r.size();
    kv.push_back(r.substr(i, z - i));
    i = z + 1;
  }
  out = AfcInfo{};
  for (size_t k = 0; k + 1 < kv.size(); k += 2) {
    if (kv[k] == "st_size") out.size = _strtoi64(kv[k + 1].c_str(), nullptr, 10);
    else if (kv[k] == "st_ifmt") out.dir = kv[k + 1] == "S_IFDIR";
    else if (kv[k] == "st_mtime") out.mtimeNs = _strtoi64(kv[k + 1].c_str(), nullptr, 10);
    else if (kv[k] == "st_birthtime") out.birthNs = _strtoi64(kv[k + 1].c_str(), nullptr, 10);
  }
  return true;
}

bool IosSession::Afc::read(const std::string& path, const std::function<bool(const char*, size_t)>& sink, int64_t offset,
                           int64_t length) {
  uint64_t op;
  std::string r;
  if (!request(AFC_FILE_OPEN, u64le(1) + path + std::string(1, '\0'), op, r) || op != AFC_FILE_OPEN_RES || r.size() < 8) {
    if (err_.empty()) err_ = "could not open";
    return false;
  }
  uint64_t handle;
  memcpy(&handle, r.data(), 8);
  bool good = true;
  if (offset > 0) good = request(AFC_FILE_SEEK, u64le(handle) + u64le(0) + u64le(static_cast<uint64_t>(offset)), op, r);
  int64_t left = length < 0 ? INT64_MAX : length;
  while (good && left > 0) {
    uint64_t want = static_cast<uint64_t>(std::min<int64_t>(left, 4 << 20));
    if (!request(AFC_FILE_READ, u64le(handle) + u64le(want), op, r)) { good = false; break; }
    if (r.empty()) break;  // end of file
    if (!sink(r.data(), r.size())) { good = false; break; }
    left -= static_cast<int64_t>(r.size());
  }
  std::string ignore;
  request(AFC_FILE_CLOSE, u64le(handle), op, ignore);
  return good;
}

}  // namespace cr
