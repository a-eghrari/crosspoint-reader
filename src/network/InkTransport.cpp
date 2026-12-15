#include <BoardConfig.h>

#if FREEINK_DEVICE_X4
#include <HalMemory.h>
#include <Logging.h>
#include <SecureHttpClient.h>
#include <esp_random.h>
#include <wolfssl/options.h>
#include <wolfssl/wolfcrypt/hmac.h>

#include <algorithm>
#include <cstring>
#include <string_view>

#include "InkRoot.h"
#include "InkTransport.h"
#include "OpdsServerStore.h"
#include "util/TaskWatchdog.h"

namespace backgroundtransfer {
namespace {
constexpr size_t STACK = 12288;
constexpr size_t TICKET = 16;
constexpr size_t PREFIX = TICKET + InkTransport::COMMAND;

bool validServer(std::string_view address) {
  if (!address.starts_with("https://") || !address.ends_with(".ts.net/opds")) return false;
  address.remove_prefix(8);
  address.remove_suffix(5);
  return address.size() <= 112 && address.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-.") == address.npos &&
         address.find("..") == address.npos && address.front() != '.';
}

void worker(void* arg) {
  auto* task = static_cast<InkTransport*>(arg);
  task->run();
  LOG_INF("INK", "Stack remaining %u", static_cast<unsigned>(uxTaskGetStackHighWaterMark(nullptr)));
  task->done = true;
  vTaskDelete(nullptr);
}
}  // namespace

bool InkTransport::start(const uint8_t* secret, const uint8_t* identity) {
  for (const auto& server : OPDS_STORE.getServers()) {
    if (server.name != "Ink") continue;
    if (*url || !validServer(server.url)) return false;
    snprintf(url, sizeof(url), "%.*s/ink/v2", static_cast<int>(server.url.size() - 5), server.url.c_str());
  }
  if (!*url) return false;
  // The local receiver key and OPDS credentials never travel on this connection.
  Hmac mac{};
  if (wc_HmacInit(&mac, nullptr, INVALID_DEVID)) return false;
  const bool ok = !wc_HmacSetKey(&mac, WC_SHA256, secret, 32) &&
                  !wc_HmacUpdate(&mac, reinterpret_cast<const uint8_t*>(url), strlen(url)) &&
                  !wc_HmacFinal(&mac, post + 32);
  wc_HmacFree(&mac);
  if (!ok) return false;
  memcpy(post, identity, 32);
  snprintf(code, sizeof(code), "%08u", static_cast<unsigned>(esp_random() % 100000000));
  memcpy(post + 64, code, 8);
  const auto heap = HalMemory::getInternalHeap();
  if (heap.freeBytes < STACK + 96 * 1024 || heap.largestBlockBytes < 24 * 1024) return false;
  return xTaskCreate(worker, "InkHTTPS", STACK, this, 1, nullptr) == pdPASS;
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
  while (event != Event::Idle && !cancel) delay(1);
  return !cancel;
}

bool InkTransport::poll() {
  freeink::SecureHttpClient http;
  http.setCACert(INK_ROOT);
  http.setTimeout(10000);
  const auto abort = [this]() { return cancel.load(); };
  while (!cancel) {
    if (!http.begin(url)) return false;
    size_t received = 0;
    size_t buffered = 0;
    uint8_t prefix[PREFIX]{};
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
          if (!publish(Event::Command) || post[HEADER] != 'A') return false;
        }
      }
      while (count) {
        if (prefix[TICKET] != 'U') return false;
        const size_t take = std::min(sizeof(data) - buffered, count);
        memcpy(data + buffered, bytes, take);
        bytes += take;
        count -= take;
        buffered += take;
        if (buffered == sizeof(data)) {
          length = buffered;
          if (!publish(Event::Block) || post[HEADER] != 'A') return false;
          buffered = 0;
        }
      }
      return true;
    };
    const int status = http.sendRequest("POST", post, payload, consume, abort);
    if (cancel || !http.responseComplete()) return false;
    if (status == 204) {
      linked = true;
      return true;
    }
    if (status == 202) linked = false;
    if (status != 200 || received != PREFIX) return false;
    linked = true;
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
    const auto heap = HalMemory::getInternalHeap();
    if (heap.freeBytes < 96 * 1024 || heap.largestBlockBytes < 20 * 1024) return;
    rows = 0;
    memset(post + 72, 0, TICKET);
    if (millis() - started >= 300000) {
      if (!linked) return;
      memset(post + 64, 0, 8);
    }
    const bool complete = poll();
    if (!publish(Event::Reset)) return;
    const uint32_t wait = complete ? 30000 : 5000;
    const uint32_t now = millis();
    while (!cancel && millis() - now < wait) delay(50);
  }
}
}  // namespace backgroundtransfer
#endif
