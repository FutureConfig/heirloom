#pragma once
// Macs on the network, over SSH (macOS "Remote Login"). Nothing is installed on the Mac: one
// long-lived ssh.exe session runs a few lines of shell that hand over files on request, and the
// Photos library's database is read from a private snapshot with the sqlite3 macOS ships.
//
// On the Mac: System Settings > General > Sharing > Remote Login on, and in its (i) panel
// "Allow full disk access for remote users" (the Photos library is protected without it).
#include "source.h"

namespace cr {

struct MacHost {
  std::string name;        // what Bonjour calls it ("James's MacBook Pro"), or the host
  std::string host;        // "James-MacBook-Pro.local" or an address
  int port = 22;
  std::string user;        // the Mac account's short name
  std::string address;     // last IPv4 seen, a fallback when .local names do not resolve
  std::string model;       // "iMac21,1", from Bonjour, when it says
  bool sshSeen = false;    // announces SSH (Remote Login is on)
  std::string id() const;  // "mac-…"
};

/**
 * Macs on the local network, from Bonjour: those offering SSH, and Macs that announce themselves
 * otherwise (AirPlay), whose Remote Login is presumably off. Blocks up to `ms`.
 */
std::vector<MacHost> discoverMacs(int ms);

enum class MacCheck { Ok, NeedsKey, NoAccess, NoLibrary, Unreachable, NoSsh, Failed };
/** Connect with this PC's key and look around. `detail` says what went wrong, for the user. */
MacCheck checkMac(const MacHost& h, std::string& detail, std::string* libraryOut = nullptr);
/** One sign-in with the Mac password, to add this PC's key to ~/.ssh/authorized_keys. */
bool installKey(const MacHost& h, const std::wstring& password, std::string& error);

std::shared_ptr<Source> openMac(const MacHost& h);

/** When this exe was started as ssh's SSH_ASKPASS helper: answer and return true (then exit). */
bool askpassMain();

}  // namespace cr
