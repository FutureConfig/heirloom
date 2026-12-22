#pragma once
// What people do with Heirloom, for the detailed tier of telemetry.h (off until agreed to).
//
// Everything here turns what the app knows into something that says nothing about whose photos
// they are: a label from a fixed list, a count of actions, or a coarse range. A message, name,
// path or search never goes in as it is. Render thread only, except where noted.
#include <cstdint>
#include <string>

#include "telemetry.h"

namespace usage {

// Where the time goes.
enum class Page { Library, Album, Memories, Memory, Trips, Trip, People, Person, Places, Place, Viewer, Export, AddMac, Other, Count };
const char* pageName(Page p);

/** This session's totals. Counted only while detailed usage is on. */
enum class Tally { Photos, Videos, LivePhotos, Collections, Searches, EmptySearches, Exports, FilesExported, Libraries, Failures, Count };
void add(Tally t, int n = 1);
void spent(Page p, double seconds);  // time in front of the user, by page

/** An event, at most `most` times a session for each `key`, so one busy session cannot crowd out the rest. */
void track(const char* name, const std::string& key, int most, const telemetry::Props& p);

/** What session_ended carries. Any thread, once the render thread has stopped. */
void summary(telemetry::Props& p);
/** Forget the totals: detailed usage was just switched on or off. */
void reset();

// ---- turning facts into labels
const char* countRange(int64_t n);         // "0", "1", "2-10" ... "over 100k"
const char* bytesRange(int64_t bytes);     // "under 100 MB" ... "over 1 TB"
const char* failure(const std::string& message);  // a reason from a fixed list; never the message, which can hold a name
std::string model(const std::string& id);  // "iPhone17,1" if it is exactly that shape, else "other"
int majorVersion(const std::string& v);    // "26.1.2" -> 26; 0 if it is not a version
const char* format(const std::string& ext);  // "HEIC", or "other" for anything not on the list
const char* drive(const std::wstring& path);  // the kind of place an export goes: "this_pc", "usb_drive", "network", "cloud_folder"

}  // namespace usage
