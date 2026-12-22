// Anonymous usage statistics, sent to Aptabase (aptabase.com). The same module as Farsight's.
//
// Two tiers. The install count is on by default: one event when Heirloom
// starts and one a day while it runs, carrying the version, the Windows
// version and a random install id. Detailed usage is asked for once and off
// until agreed to: which features get used, what kinds of source are opened,
// roughly how big the library is, the settings chosen. Nothing in either tier
// comes out of a photo or a library: no picture, file, album, person, place,
// date, search or device name. Every value is from a fixed list in the code or
// a count, never anything typed or read from a phone, a Mac or a folder.
#pragma once

#include <string>

namespace telemetry {

// The properties of one event: the inside of a JSON object.
struct Props {
    std::string json;
    Props& s(const char* key, const std::string& value);
    Props& n(const char* key, double value);
    Props& b(const char* key, bool value);
};

// Features counted at most once per session (detailed tier only).
enum class Use {
    IphoneLibrary, DeviceFiles, MacLibrary, Folder, Memories, Trips, People, Places, Collection, Person, Search, Viewer, Playback, Metadata,
    Export, MacAdded, About, Count
};

// automatedRun: a test run (--shot). Those send
// nothing unless HEIRLOOM_TELEMETRY_URL points them at a local stand-in, or
// HEIRLOOM_TELEMETRY_DEBUG marks what they send as coming from a test build.
void init(const std::wstring& dataDir, const char* appVersion, bool automatedRun);
void shutdown(const Props& sessionEnd);   // waits a few seconds for what is queued to go out

bool available();    // false when heirloom.params gives no Aptabase key: nothing is ever sent
bool basic();        // the install count is on
bool detailed();     // detailed usage is on
bool undecided();    // detailed usage has not been answered yet

void setBasic(bool on);
// launchExtras: what a detailed app_started carries, sent again when detailed usage is switched on.
void setDetailed(bool on, const char* source, const Props& launchExtras);

void launched(const char* kind, const Props& detailedExtras);   // once per process
void tick(const Props& summary);                                // every minute or so: daily ping, daily summary
void used(Use what);                                            // cheap enough to call every frame
void track(const char* name, const Props& props = {});          // detailed tier

std::wstring logFile();      // every event sent, one JSON line each
std::wstring privacyUrl();   // the page that says what is collected; empty if heirloom.params names none

}   // namespace telemetry
