#pragma once
// Apple's Photos library database (Photos.sqlite), as an iPhone or a Mac keeps it, read from a
// copy on this PC with Windows' own SQLite. Everything Photos knows: people and pets with their
// faces, places, the labels and text its search finds, moments, days, trips, memories, albums,
// folders and shared albums, and each photo's kind (portrait, slo-mo, spatial, ...).
//
// Column and table names change between iOS/macOS versions; every query checks the schema first.
#include "meta.h"

#include <unordered_map>

namespace cr {

/** Bits in Meta::apple, set from the Photos database. */
enum AppleFlag : uint32_t {
  AF_HIDDEN = 1u << 0, AF_TRASHED = 1u << 1, AF_SHARED = 1u << 2, AF_PORTRAIT = 1u << 3, AF_SLOMO = 1u << 4,
  AF_TIMELAPSE = 1u << 5, AF_SCREENREC = 1u << 6, AF_SPATIAL = 1u << 7, AF_LIVE = 1u << 8, AF_SELFIE = 1u << 9,
  AF_SCREENSHOT = 1u << 10, AF_PANO = 1u << 11, AF_BURST = 1u << 12, AF_RAW = 1u << 13, AF_EDITED = 1u << 14,
  AF_DUPLICATE = 1u << 15, AF_HDR = 1u << 16, AF_ANIMATED = 1u << 17, AF_AI = 1u << 18, AF_FAVORITE = 1u << 19,
  AF_FROM_PHOTOS = 1u << 31,  // the rest of the bits are meaningful
};

struct PhotoFace {
  int asset = -1;
  int person = -1;                  // into PhotosModel::people; -1 = someone Photos does not show
  float x = 0, y = 0, w = 0, h = 0;  // box in the displayed photo, 0..1 from the top left
  bool pet = false;
};

struct PhotoAsset {
  int64_t pk = 0;
  std::string uuid, dir, file;      // where the original is (dir relative to the library / media root)
  std::string original;             // the name it came with ("IMG_1234.HEIC"), when Photos knows it
  int kind = 0, subtype = 0;        // 0 photo / 1 video; Photos' subtype
  std::shared_ptr<Meta> meta;       // complete: dates, camera, place, flags, search words
  int64_t size = 0;                 // the original's bytes, when Photos says
  bool adjusted = false;            // edited in Photos
  bool live = false;                // has a paired video
  int moment = -1, day = -1, trip = -1;   // into collections
  std::vector<int> faces;           // into faces
  std::vector<int> people;          // into people
  std::vector<int> in;              // memories, albums, shared albums (into collections)
  std::string city, country;        // for Places
};

struct PhotoCollection {
  enum Kind { Moment, Day, Trip, Memory, Album, Folder, SharedAlbum, Place } kind = Moment;
  int64_t pk = 0;
  std::string uuid, title, sub;
  Wall start = 0, end = 0;
  int key = -1;                     // the asset that stands for it
  int parent = -1;                  // folder, for albums and folders
  std::vector<int> assets;          // oldest first
  bool favorite = false;
};

struct PhotoPerson {
  int64_t pk = 0;
  std::string uuid, name;
  int kind = 0;                     // 0 person, 1 dog, 2 cat
  int keyFace = -1;                 // into faces
  int faceCount = 0;
  bool favorite = false;
  std::vector<int> assets;          // newest first
};

struct PhotosModel {
  std::vector<PhotoAsset> assets;
  std::vector<PhotoFace> faces;
  std::vector<PhotoPerson> people;  // the ones Photos shows: named, confirmed, pets
  std::vector<PhotoCollection> collections;
  std::unordered_map<std::string, int> byUuid;
  int64_t modelVersion = 0;
  std::string summary;              // counts, for the log

  /** Collections of one kind, in the order Photos shows them (newest first; albums by name). */
  std::vector<int> of(PhotoCollection::Kind k) const;
  const PhotoAsset* asset(int i) const { return i >= 0 && i < static_cast<int>(assets.size()) ? &assets[i] : nullptr; }
  /** "Folder / Album" for albums in folders. */
  std::string albumPath(int c) const;
};

/**
 * Reads a Photos.sqlite copy (with its -wal beside it, if any). `searchDb` is an optional
 * psi.sqlite (older macOS keeps search labels there; iOS and current macOS keep them inside).
 */
std::shared_ptr<PhotosModel> loadPhotos(const std::wstring& db, std::string& error, const std::wstring& searchDb = {});

/** Core Data time (seconds since 2001-01-01 UTC) as wall time: in `tzOffset` when known, else this PC's zone. */
Wall wallFromCoreData(double t, bool haveTz, double tzOffset);

}  // namespace cr
