#include "BookCacheUtils.h"

#include <Epub.h>
#include <FsHelpers.h>
#include <HalStorage.h>
#include <Logging.h>
#include <Xtc.h>
#include <strings.h>

#include <cstring>
#include <functional>

#include "BookmarkUtil.h"
#include "ClippingStore.h"
#include "CrossPointState.h"
#include "RecentBooksStore.h"

namespace {
std::string getBookCachePath(const std::string& path) {
  if (FsHelpers::hasReflowableBookExtension(path)) {
    return Epub::findCachePath(path, "/.crosspoint");
  }
  if (FsHelpers::hasXtcExtension(path)) {
    return Xtc(path, "/.crosspoint").getCachePath();
  }
  return "";
}

bool moveStatePath(const std::string& oldPath, const std::string& newPath, bool& moved) {
  moved = false;
  if (oldPath.empty() || !Storage.exists(oldPath.c_str())) return true;
  if (Storage.exists(newPath.c_str())) {
    LOG_ERR("FileBrowser", "Rename state target already exists: %s", newPath.c_str());
    return false;
  }
  moved = Storage.rename(oldPath.c_str(), newPath.c_str());
  if (!moved) LOG_ERR("FileBrowser", "Failed to move rename state: %s -> %s", oldPath.c_str(), newPath.c_str());
  return moved;
}

void rollBackStatePath(const std::string& oldPath, const std::string& newPath, const bool moved) {
  if (moved && !Storage.rename(newPath.c_str(), oldPath.c_str())) {
    LOG_ERR("FileBrowser", "Failed to roll back rename state: %s -> %s", newPath.c_str(), oldPath.c_str());
  }
}
}  // namespace

bool readSavedPosition(const std::string& path, uint8_t* snapshot) {
  // Never migrate caches during review. Ambiguous legacy state blocks the move.
  const bool epub = FsHelpers::hasReflowableBookExtension(path);
  std::string cache;
  if (epub) {
    bool identified = false;
    cache = Epub::makeCachePath(path, "/.crosspoint", path, &identified);
    if (!identified) return false;
    const auto legacy = "/.crosspoint/epub_" + std::to_string(std::hash<std::string>{}(path));
    if (legacy != cache && Storage.exists(legacy.c_str())) return false;
  } else {
    cache = getBookCachePath(path);
  }
  if (cache.empty()) return false;
  const auto file = cache + "/progress.bin";
  if (!Storage.exists(file.c_str())) return true;
  auto progress = Storage.open(file.c_str());
  if (!progress || progress.isDirectory()) return false;
  const auto n = progress.fileSize64();
  if (n != 4 && !(epub && (n == 6 || n == 10))) return false;
  snapshot[0] = static_cast<uint8_t>(n);
  return progress.read(snapshot + 1, snapshot[0]) == snapshot[0];
}

bool renameBookWithState(const std::string& oldPath, const std::string& newPath) {
  const std::string oldCachePath = getBookCachePath(oldPath);
  // Key only: an old path-only cache for newPath belongs to a different book.
  const std::string newCachePath = FsHelpers::hasReflowableBookExtension(newPath)
                                       ? Epub::makeCachePath(newPath, "/.crosspoint", oldPath)
                                       : getBookCachePath(newPath);
  const bool hasBookmarks = FsHelpers::hasReflowableBookExtension(oldPath);
  const std::string oldBookmarkPath = hasBookmarks ? BookmarkUtil::getBookmarkPath(oldPath) : "";
  const std::string newBookmarkPath = hasBookmarks ? BookmarkUtil::getBookmarkPath(newPath) : "";
  bool cacheMoved = false;
  bool bookmarksMoved = false;
  if (!moveStatePath(oldCachePath, newCachePath, cacheMoved)) return false;
  if (!moveStatePath(oldBookmarkPath, newBookmarkPath, bookmarksMoved)) {
    rollBackStatePath(oldCachePath, newCachePath, cacheMoved);
    return false;
  }
  if (!ClippingStore::moveBook(oldPath, newPath)) {
    LOG_ERR("FileBrowser", "Failed to rename file: %s -> %s", oldPath.c_str(), newPath.c_str());
    rollBackStatePath(oldBookmarkPath, newBookmarkPath, bookmarksMoved);
    rollBackStatePath(oldCachePath, newCachePath, cacheMoved);
    return false;
  }

  sleepImageChanged(newPath.c_str());
  RECENT_BOOKS.updatePath(oldPath, newPath, oldCachePath, newCachePath);
  if (APP_STATE.openEpubPath == oldPath) {
    APP_STATE.openEpubPath = newPath;
    if (!APP_STATE.saveToFile()) LOG_ERR("FileBrowser", "Failed to save renamed open-book path");
  }

  return true;
}

bool isBookCacheDirectoryName(const char* name) {
  if (!name) {
    return false;
  }

  constexpr char EPUB_PREFIX[] = "epub_";
  constexpr char TXT_PREFIX[] = "txt_";
  constexpr char XTC_PREFIX[] = "xtc_";

  return strncmp(name, EPUB_PREFIX, std::size(EPUB_PREFIX) - 1) == 0 ||
         strncmp(name, TXT_PREFIX, std::size(TXT_PREFIX) - 1) == 0 ||
         strncmp(name, XTC_PREFIX, std::size(XTC_PREFIX) - 1) == 0;
}

void clearBookCache(const std::string& path) {
  const std::string cachePath = getBookCachePath(path);
  if (cachePath.empty()) return;
  if (Storage.exists(cachePath.c_str()) && !Storage.removeDir(cachePath.c_str())) {
    LOG_ERR("BookCache", "Failed to clear cache: %s", cachePath.c_str());
  }
  LOG_DBG("BookCache", "Done checking metadata cache for: %s", path.c_str());
}

void sleepImageChanged(const char* path) {
  while (path[0] == '/' && path[1] == '/') ++path;
  // FAT names are case-insensitive.
  if (strcasecmp(path, "/sleep.bmp") != 0 && strncasecmp(path, "/sleep/", 7) != 0 &&
      strncasecmp(path, "/.sleep/", 8) != 0) {
    return;
  }
  auto dir = Storage.open("/.crosspoint");
  if (!dir || !dir.isDirectory()) return;
  char cachePath[64] = "/.crosspoint/";
  constexpr size_t DIR_LEN = 13;
  char* const name = cachePath + DIR_LEN;
  for (auto entry = dir.openNextFile(); entry; entry = dir.openNextFile()) {
    name[0] = '\0';
    entry.getName(name, sizeof(cachePath) - DIR_LEN);
    entry.close();
    // Only sleep_<key>.bmp: sleep_frame.bin must stay.
    const size_t len = strlen(name);
    if (len > 4 && strncmp(name, "sleep_", 6) == 0 && strcmp(name + len - 4, ".bmp") == 0) Storage.remove(cachePath);
  }
}

bool removeBookFile(const std::string& path) {
  const std::string cachePath = getBookCachePath(path);
  if (!Storage.remove(path.c_str())) return false;
  sleepImageChanged(path.c_str());
  if (!cachePath.empty() && Storage.exists(cachePath.c_str()) && !Storage.removeDir(cachePath.c_str())) {
    LOG_ERR("BookCache", "Failed to clear cache after deleting book: %s", cachePath.c_str());
  }
  return ClippingStore::deleteForFilePath(path, "epub");
}
