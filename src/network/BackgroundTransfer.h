#pragma once

#include <BoardConfig.h>

#include <cstddef>

namespace backgroundtransfer {
#if FREEINK_DEVICE_X4
// The main loop owns the session. Only enabled() is read by the render task.
bool start(bool outbound = false);
bool isRemote();
bool linked();
void stop();
bool enabled();
void describe(char* text, size_t capacity);
bool receiving();
void tick();
#else
inline bool start(bool = false) { return false; }
inline void stop() {}
inline bool enabled() { return false; }
inline void describe(char*, size_t) {}
inline bool receiving() { return false; }
inline void tick() {}
#endif
}  // namespace backgroundtransfer
