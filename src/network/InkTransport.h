#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace backgroundtransfer {
// At Idle the HTTPS worker owns the buffers. A published event transfers
// ownership to the main loop until it returns to Idle.
struct InkTransport {
  enum class Event { Idle, Command, Block, Commit, Reset };
  static constexpr size_t HEADER = 88;
  static constexpr size_t ROW = 133;
  static constexpr size_t COMMAND = 261;
  static constexpr size_t PAGE = 12;
  std::atomic<Event> event{Event::Idle};
  std::atomic<bool> cancel{false};
  std::atomic<bool> done{false};
  std::atomic<bool> linked{false};
  char url[144]{};
  char code[9]{};
  uint8_t post[HEADER + PAGE * ROW]{};
  uint8_t prefix[16 + COMMAND]{};
  uint8_t data[2048]{};
  size_t length = 0;
  size_t rows = 0;

  static bool serverUrl(char* output, size_t capacity);
  bool start(const uint8_t* secret, const uint8_t* identity);
  void stop();
  bool publish(Event next);
  bool poll();
  void run();
};
}  // namespace backgroundtransfer
