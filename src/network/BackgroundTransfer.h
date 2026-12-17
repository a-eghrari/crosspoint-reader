#pragma once

#include <BoardConfig.h>

#include <cstddef>
#include <string>

namespace backgroundtransfer {
#if FREEINK_DEVICE_X4
bool installCatalogueBook(const std::string& staged, const std::string& name);
// The render task can gate HTTPS without accessing the main loop's session.
bool pauseForChapter();
void resumeAfterChapter();
bool start(bool outbound = false);
bool isRemote();
bool linked();
void stop();
bool enabled();
void describe(char* text, size_t capacity);
bool receiving();
void tick();
#else
inline bool pauseForChapter() { return true; }
inline void resumeAfterChapter() {}
inline bool start(bool = false) { return false; }
inline void stop() {}
inline bool enabled() { return false; }
inline void describe(char*, size_t) {}
inline bool receiving() { return false; }
inline void tick() {}
#endif
}  // namespace backgroundtransfer
