#pragma once
// Talking to an iPhone the way Apple's own software does, through the Apple Mobile Device
// Service that the "Apple Devices" app installs (usbmuxd on 127.0.0.1:27015):
//   usbmux  -> lists phones and opens a pipe to a port on one
//   lockdown (port 62078) -> TLS session with this PC's pairing keys, starts services
//   AFC     -> the phone's media folder: DCIM, and PhotoData with the Photos database
#include "plist.h"
#include "source.h"

#include <functional>
#include <memory>

namespace cr {

struct IosDevice {
  int muxId = 0;          // usbmux DeviceID (changes per connection)
  std::string udid;       // SerialNumber
  std::string connection; // "USB" / "Network"
  std::string name, productType, iosVersion;  // filled by describe()
};

/** True if Apple's service answers on this PC. */
bool iosServiceRunning();
/** Phones connected by USB. */
std::vector<IosDevice> iosDevices(std::string* error = nullptr);

/** One phone: a lockdown session plus as many AFC connections as asked for. Thread-safe. */
class IosSession {
 public:
  IosSession();
  ~IosSession();
  IosSession(const IosSession&) = delete;
  bool open(const IosDevice& d, std::string& error);
  const IosDevice& device() const { return dev_; }
  Plist value(const std::string& key, const std::string& domain = {});

  class Afc;
  /** A new AFC connection (each is one request at a time; use several for parallel reads). */
  std::unique_ptr<Afc> afc(std::string& error);

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
  IosDevice dev_;
};

struct AfcInfo {
  int64_t size = -1;
  bool dir = false;
  int64_t mtimeNs = 0, birthNs = 0;
};

class IosSession::Afc {
 public:
  ~Afc();
  bool list(const std::string& path, std::vector<std::string>& names);
  bool info(const std::string& path, AfcInfo& out);
  /** Reads the whole file (or [offset, offset+length)) in pieces. */
  bool read(const std::string& path, const std::function<bool(const char*, size_t)>& sink, int64_t offset = 0,
            int64_t length = -1);
  bool ok() const;
  std::string lastError() const { return err_; }

 private:
  friend class IosSession;
  struct Conn;
  std::unique_ptr<Conn> c_;
  uint64_t packet_ = 0;
  std::string err_;
  bool request(uint64_t op, const std::string& params, uint64_t& replyOp, std::string& reply);
};

/** A phone's camera roll with everything its Photos library knows (see photos.h). */
std::shared_ptr<Source> openIphone(const IosDevice& d, std::string& error);

}  // namespace cr
