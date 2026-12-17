#pragma once

#include <cstdint>
#include <string>

bool readSavedPosition(const std::string& path, uint8_t* snapshot);

// Clears the reading cache for a book file if its extension is recognised
// (EPUB, XTC, or TXT). Does nothing for other file types.
void clearBookCache(const std::string& path);

// Call after the file at `path` is replaced or removed. If it is a custom sleep
// image (/sleep.bmp, or a file in /sleep or /.sleep), removes the converted
// copies in /.crosspoint so the next sleep converts it again.
void sleepImageChanged(const char* path);

// Returns true if the directory name matches a book cache entry.
bool isBookCacheDirectoryName(const char* name);

// Move a book together with its reading state, bookmarks, clippings and recent entry.
bool renameBookWithState(const std::string& oldPath, const std::string& newPath);

// Delete a local book and its local clipping state after the file is removed.
bool removeBookFile(const std::string& path);
