#pragma once
// Copies files byte-for-byte (so every bit of metadata survives), optionally renamed by
// capture date and sorted into year/month folders. Live Photo videos and .AAE edit files
// travel with their photo and get the same date prefix, so they stay paired.
#include "library.h"

namespace cr {

struct ExportOptions {
  std::wstring dest;
  int naming = 1;   // 0 original name, 1 date prefix "2026-11-11 13.22.05 IMG_1234.HEIC"
  int layout = 2;   // 0 flat, 1 by year, 2 by month (yyyy\yyyy-MM)
  bool companions = true;
};

struct ExportState {
  std::atomic<int> done{0}, total{0};
  std::atomic<int64_t> bytes{0}, fileBytes{0};
  std::atomic<bool> cancel{false}, finished{false};
  std::mutex mu;
  std::string current;
  int copied = 0, skipped = 0, failed = 0;
  std::vector<std::string> errors;
};

struct ExportItem {
  SourceFile f;
  Wall when = 0;  // the owner's capture time
};

/** Builds the copy list for `items` (companions included per the options). UI thread. */
std::vector<ExportItem> exportList(const std::vector<Item*>& items, const ExportOptions& o);
/** Runs on its own thread; watch `st`. */
void startExport(std::shared_ptr<Source> src, std::vector<ExportItem> list, ExportOptions o,
                 std::shared_ptr<ExportState> st);

}  // namespace cr
