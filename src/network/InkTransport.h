#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>

namespace backgroundtransfer {
struct InkFailure {
  enum Reason {
    None,
    Wifi,
    Server,
    Identity,
    Key,
    Memory,
    Task,
    Expired,
    Revoked,
    Clock,
    Dns,
    Tcp,
    Trust,
    Certificate,
    Dates,
    Tls,
    TlsTimeout,
    ReplyTimeout,
    Http,
    Incomplete,
    Protocol
  };
  Reason reason = None;
  int code = 0;
  unsigned freeKiB = 0;
  unsigned blockKiB = 0;

  void record(Reason cause, int detail = 0);
};

InkFailure lastFailure();

// Owned by the File Transfer screen. Only the code survives between requests.
struct InkOnce {
  enum Result { Connecting, Waiting, Finished, Failed, Cancelled, Timeout };
  Result result = Connecting;
  char code[9]{};
  uint32_t started = 0;
  bool (*back)(void*) = nullptr;
  void* context = nullptr;
  bool active() const { return result == Connecting || result == Waiting; }
  bool interrupted();
  void step();
};

bool needsSyncNow(bool remote, bool linked);
void dispatchSyncNow(void* receiver);

// At Idle the HTTPS worker owns the buffers. A published event transfers
// ownership to the main loop until it returns to Idle.
struct InkTransport {
  enum class Event { Idle, Command, Block, Commit, Reset };
  static constexpr size_t HEADER = 88;
  static constexpr size_t ROW = 133;
  static constexpr size_t COMMAND = 261;
  static constexpr size_t PAGE = 6;
  static constexpr size_t BLOCK = 2048;
  static constexpr size_t RESERVE = 50 * 1024;
  InkFailure failure;
  InkOnce* once = nullptr;
  void* receiver = nullptr;
  std::atomic<Event> event{Event::Idle};
  std::atomic<bool> cancel{false};
  std::atomic<bool> done{false};
  std::atomic<bool> linked{false};
  char url[144]{};
  char code[9]{};
  uint8_t post[HEADER + PAGE * ROW]{};
  uint8_t prefix[16 + COMMAND]{};
  // Borrow the session's block until stop() joins the worker.
  uint8_t* data = nullptr;
  size_t length = 0;
  size_t rows = 0;

  static bool catalogueUrl(const std::string& url);
  static bool serverUrl(char* output, size_t capacity);
  bool start(const uint8_t* secret, const uint8_t* identity, uint8_t* block);
  void stop();
  bool publish(Event next);
  bool poll();
  void run();
};
}  // namespace backgroundtransfer
