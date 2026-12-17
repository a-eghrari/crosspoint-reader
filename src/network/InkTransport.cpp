#include <BoardConfig.h>

#if FREEINK_DEVICE_X4
#include <HalMemory.h>
#include <Logging.h>
#include <SecureHttpClient.h>
#include <esp_random.h>
#include <wolfssl/options.h>

// Load the platform options before the wolfSSL error definitions.
#include <wolfssl/error-ssl.h>
#include <wolfssl/wolfcrypt/error-crypt.h>
#include <wolfssl/wolfcrypt/hmac.h>
#include <wolfssl/wolfcrypt/wolfmath.h>

#include <algorithm>
#include <cstring>
#include <ctime>
#include <string_view>

#include "BackgroundTransfer.h"
#include "InkRoot.h"
#include "InkTransport.h"
#include "OpdsServerStore.h"
#include "util/TaskWatchdog.h"

namespace backgroundtransfer {
namespace {
constexpr size_t STACK = 12288;
// Reserve room for reading plus a TLS record and connection state.
constexpr size_t POLL_FREE = InkTransport::RESERVE + 20 * 1024;
constexpr size_t POLL_BLOCK = 20 * 1024;
// Same preflight as CrossPoint's foreground SyncRequest::ready().
constexpr size_t ONCE_FREE = 40000;
constexpr size_t ONCE_BLOCK = 20000;
constexpr size_t TICKET = 16;
constexpr size_t PREFIX = TICKET + InkTransport::COMMAND;
std::atomic<bool> chapterPending{false};
std::atomic<bool> tlsActive{false};

bool validClock(int64_t now) { return now >= 1735689600LL && now < 4102444800LL; }

bool validServer(std::string_view address) {
  if (!address.starts_with("https://") || !address.ends_with(".ts.net/opds")) return false;
  address.remove_prefix(8);
  address.remove_suffix(5);
  return address.size() <= 112 && address.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-.") == address.npos &&
         address.find("..") == address.npos && address.front() != '.';
}

void explainConnection(const freeink::SecureHttpClient& http, InkFailure& failure) {
  using Stage = freeink::SecureClient::Stage;
  const int code = http.tlsError();
  switch (http.failureStage()) {
    case Stage::None:
      return failure.record(http.timedOut() ? InkFailure::ReplyTimeout : InkFailure::Incomplete);
    case Stage::Dns:
      return failure.record(InkFailure::Dns);
    case Stage::Tcp:
      return failure.record(InkFailure::Tcp);
    case Stage::Allocation:
      return failure.record(InkFailure::Memory);
    case Stage::Trust:
      return failure.record(InkFailure::Trust, code);
    case Stage::Timeout:
      return failure.record(InkFailure::TlsTimeout);
    case Stage::Handshake:
      break;
  }
  switch (code) {
    case MP_MEM:
    case MEMORY_E:
      return failure.record(InkFailure::Memory, code);
    case ASN_BEFORE_DATE_E:
    case ASN_AFTER_DATE_E:
      return failure.record(InkFailure::Dates, code);
    case DOMAIN_NAME_MISMATCH:
    case VERIFY_CERT_ERROR:
    case ASN_NO_SIGNER_E:
    case ASN_SIG_CONFIRM_E:
      return failure.record(InkFailure::Certificate, code);
    default:
      return failure.record(InkFailure::Tls, code);
  }
}

void worker(void* arg) {
  auto* task = static_cast<InkTransport*>(arg);
  task->run();
  LOG_INF("INK", "Stack remaining %u", static_cast<unsigned>(uxTaskGetStackHighWaterMark(nullptr)));
  task->done = true;
  vTaskDelete(nullptr);
}
}  // namespace

bool pauseForChapter() {
  chapterPending = true;
  return !tlsActive;
}

void resumeAfterChapter() { chapterPending = false; }

bool InkTransport::serverUrl(char* output, size_t capacity) {
  bool found = false;
  for (const auto& server : OPDS_STORE.getServers()) {
    if (server.name != "Ink") continue;
    if (found || !validServer(server.url) || server.url.size() >= capacity) return false;
    memcpy(output, server.url.c_str(), server.url.size() + 1);
    found = true;
  }
  return found;
}

bool InkTransport::catalogueUrl(const std::string& url) {
  char ink[128]{};
  if (!serverUrl(ink, sizeof(ink))) return false;
  const std::string_view origin(ink, strlen(ink) - 5);
  if (!url.starts_with(origin)) return false;
  auto path = std::string_view(url).substr(origin.size());
  if (path.starts_with(":443/")) path.remove_prefix(4);
  return path.starts_with("/books/");
}

void InkFailure::record(Reason cause, int detail) {
  code = detail;
  const auto heap = HalMemory::getInternalHeap();
  reason = cause;
  freeKiB = heap.freeBytes / 1024;
  blockKiB = heap.largestBlockBytes / 1024;
  LOG_INF("INK", "Stopped %u, free %u KiB, block %u KiB", static_cast<unsigned>(cause), freeKiB, blockKiB);
}

bool InkTransport::start(const uint8_t* secret, const uint8_t* identity, uint8_t* block) {
  data = block;
  if (!validClock(std::time(nullptr))) {
    failure.record(InkFailure::Clock);
    return false;
  }
  if (!serverUrl(url, sizeof(url) - 2)) {
    failure.record(InkFailure::Server);
    return false;
  }
  memcpy(url + strlen(url) - 5, "/ink/v2", 8);
  // The local receiver key and OPDS credentials never travel on this connection.
  Hmac mac{};
  if (wc_HmacInit(&mac, nullptr, INVALID_DEVID)) {
    failure.record(InkFailure::Key);
    return false;
  }
  const bool ok = !wc_HmacSetKey(&mac, WC_SHA256, secret, 32) &&
                  !wc_HmacUpdate(&mac, reinterpret_cast<const uint8_t*>(url), strlen(url)) &&
                  !wc_HmacFinal(&mac, post + 32);
  wc_HmacFree(&mac);
  if (!ok) {
    failure.record(InkFailure::Key);
    return false;
  }
  memcpy(post, identity, 32);
  if (once && once->code[0]) {
    memcpy(code, once->code, sizeof(code));
  } else {
    snprintf(code, sizeof(code), "%08u", static_cast<unsigned>(esp_random() % 100000000));
    if (once) memcpy(once->code, code, sizeof(code));
  }
  memcpy(post + 64, code, 8);
  if (once) return true;
  const auto heap = HalMemory::getInternalHeap();
  if (heap.freeBytes < STACK + POLL_FREE || heap.largestBlockBytes < POLL_BLOCK) {
    failure.record(InkFailure::Memory);
    return false;
  }
  if (xTaskCreate(worker, "InkHTTPS", STACK, this, 1, nullptr) != pdPASS) {
    failure.record(InkFailure::Task);
    return false;
  }
  return true;
}

void InkTransport::stop() {
  cancel = true;
  while (!done) {
    resetTaskWatchdogIfSubscribed();
    delay(1);
  }
  memset(post, 0, sizeof(post));
}

bool InkTransport::publish(Event next) {
  if (cancel) return false;
  event = next;
  if (once) {
    dispatchSyncNow(receiver);
    return event == Event::Idle;
  }
  // A chapter may hold RenderLock. Release TLS before waiting for the main loop.
  while (event != Event::Idle && !cancel && (!chapterPending || next == Event::Reset)) delay(1);
  return !cancel && event == Event::Idle;
}

bool InkTransport::poll() {
  freeink::SecureHttpClient http;
  http.setCACert(INK_ROOT);
  // The Pi can wait seven seconds for a library operation.
  http.setTimeout(3500);
  http.setHeaderTimeout(9500);
  const auto abort = [this]() {
    if (once) {
      if (once->interrupted()) return true;
      if (HalMemory::getInternalHeap().freeBytes >= 8192) return false;
      failure.record(InkFailure::Memory);
      return true;
    }
    if (cancel || chapterPending) return true;
    if (HalMemory::getInternalHeap().freeBytes >= RESERVE) return false;
    failure.record(InkFailure::Memory);
    return true;
  };
  const auto minFree = once ? ONCE_FREE : POLL_FREE;
  const auto minBlock = once ? ONCE_BLOCK : POLL_BLOCK;
  while (!cancel && (once || !chapterPending)) {
    if (once && once->interrupted()) return false;
    auto heap = HalMemory::getInternalHeap();
    if (heap.freeBytes < minFree || heap.largestBlockBytes < minBlock) {
      // Release a retained TLS session before testing room for a fresh one.
      http.end();
      heap = HalMemory::getInternalHeap();
    }
    if (heap.freeBytes < minFree || heap.largestBlockBytes < minBlock) {
      failure.record(InkFailure::Memory);
      return false;
    }
    if (!http.begin(url)) {
      failure.record(InkFailure::Server);
      return false;
    }
    http.addHeader("X-Ink-Library", once ? "foreground" : "background");
    size_t received = 0;
    size_t buffered = 0;
    bool rejected = false;
    const auto accept = [&](Event next) {
      if (!publish(next)) return false;
      rejected = post[HEADER] != 'A';
      return !rejected;
    };
    // Keep the reply from the previous request intact until HTTP has sent it.
    const size_t payload = HEADER + rows * ROW;
    rows = 0;
    auto consume = [&](const uint8_t* bytes, size_t count) {
      if (http.getStatus() != 200 || cancel) return false;
      if (received < PREFIX) {
        const size_t take = std::min(PREFIX - received, count);
        memcpy(prefix + received, bytes, take);
        received += take;
        bytes += take;
        count -= take;
        if (received == PREFIX && prefix[TICKET] == 'U') {
          memcpy(data, prefix + TICKET, COMMAND);
          if (!accept(Event::Command)) return false;
        }
      }
      while (count) {
        if (prefix[TICKET] != 'U') return false;
        const size_t take = std::min(BLOCK - buffered, count);
        memcpy(data + buffered, bytes, take);
        bytes += take;
        count -= take;
        buffered += take;
        if (buffered == BLOCK) {
          length = buffered;
          if (!accept(Event::Block)) return false;
          buffered = 0;
        }
      }
      return true;
    };
    const int status = http.sendRequest("POST", post, payload, consume, abort);
    if (status == 202 && linked) {
      // The dashboard revoked this link. A fresh start generates a new code.
      failure.record(InkFailure::Revoked);
      return false;
    }
    if (cancel || (!once && chapterPending) || (once && once->result == InkOnce::Cancelled)) return false;
    if (rejected) {
      // Discard the body but return the reader's error for this exact operation.
      http.end();
      memcpy(post + 72, prefix, TICKET);
      continue;
    }
    if (failure.reason != InkFailure::None) return false;
    if (status >= 300) {
      if (once || !linked) failure.record(InkFailure::Http, status);
      return false;
    }
    if (!http.responseComplete() || status < 0) {
      // A linked background reader retries transient failures on its next pass.
      if (once || !linked) explainConnection(http, failure);
      return false;
    }
    if (status == 202) {
      if (once) once->result = InkOnce::Waiting;
      return false;
    }
    if (status != 204 && (status != 200 || received != PREFIX)) {
      if (once || !linked) failure.record(InkFailure::Protocol, status);
      return false;
    }
    memset(post + 64, 0, 8);
    linked = true;
    if (status == 204) return true;
    memcpy(post + 72, prefix, TICKET);
    if (prefix[TICKET] == 'U') {
      length = buffered;
      if (!publish(Event::Commit)) return false;
    } else {
      memcpy(data, prefix + TICKET, COMMAND);
      if (!publish(Event::Command)) return false;
    }
  }
  return false;
}

void InkTransport::run() {
  const uint32_t started = millis();
  while (!cancel) {
    while (chapterPending && !cancel) delay(30);
    if (cancel) return;
    const auto heap = HalMemory::getInternalHeap();
    if (heap.freeBytes < POLL_FREE || heap.largestBlockBytes < POLL_BLOCK) {
      failure.record(InkFailure::Memory);
      return;
    }
    rows = 0;
    memset(post + 72, 0, TICKET);
    if (millis() - started >= 300000) {
      if (!linked) {
        failure.record(InkFailure::Expired);
        return;
      }
      memset(post + 64, 0, 8);
    }
    tlsActive = true;
    const bool complete = !chapterPending && poll();
    tlsActive = false;
    if (failure.reason != InkFailure::None) return;
    // A published block still belongs to the main loop, even on interruption.
    while (event != Event::Idle && !cancel) delay(1);
    if (!publish(Event::Reset)) return;
    const uint32_t wait = complete ? 30000 : 5000;
    const uint32_t now = millis();
    while (!cancel && millis() - now < wait) delay(50);
  }
}
}  // namespace backgroundtransfer
#endif
