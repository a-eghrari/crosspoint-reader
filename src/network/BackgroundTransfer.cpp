#include "BackgroundTransfer.h"

#if FREEINK_DEVICE_X4
#include <BuildScratch.h>
#include <DeviceSecret.h>
#include <FsHelpers.h>
#include <HalGPIO.h>
#include <HalMemory.h>
#include <HalStorage.h>
#include <LibraryBuilder.h>
#include <Logging.h>
#include <Memory.h>
#include <WiFi.h>
#include <esp_random.h>
#include <fcntl.h>
#include <lwip/sockets.h>
#include <unistd.h>
#include <wolfssl/options.h>
#include <wolfssl/wolfcrypt/hash.h>
#include <wolfssl/wolfcrypt/hmac.h>
#include <wolfssl/wolfcrypt/sha256.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <memory>
#include <new>
#include <string_view>

#include "CrossPointSettings.h"
#include "CrossPointState.h"
#include "InkTransport.h"
#include "RecentBooksStore.h"
#include "activities/ActivityManager.h"
#include "util/BookCacheUtils.h"
#include "util/TaskWatchdog.h"

namespace backgroundtransfer {
namespace {
constexpr char PART[] = "/.crosspoint/pi-incoming.part";
constexpr char ROOT[] = "/Books";
constexpr size_t NAME_BYTES = 128;
constexpr size_t TAG = 32;
constexpr size_t BLOCK = 2048;
constexpr size_t COMMAND = 5 + 2 * NAME_BYTES;
constexpr size_t REPLY = 5 + NAME_BYTES;
constexpr uint32_t IDLE_MS = 20000;
constexpr uint32_t AUTH_MS = 5000;
constexpr uint32_t MAX_BYTES = 512UL * 1024 * 1024;
InkFailure failure;  // Main loop only, survives session teardown.

bool nonblocking(int fd) { return fcntl(fd, F_SETFL, O_NONBLOCK) == 0; }

void release(int& fd) {
  if (fd >= 0) close(fd);
  fd = -1;
}

bool validName(const char* name) {
  const size_t len = strnlen(name, NAME_BYTES);
  if (!len || len == NAME_BYTES || name[0] == '.' || name[0] == ' ' ||
      !FsHelpers::isSafePathComponent(std::string_view(name, len))) {
    return false;
  }
  const std::string_view file(name, len);
  const auto dot = file.rfind('.');
  if (dot == file.npos) return false;
  const auto ext = file.substr(dot);
  if (ext != ".epub" && ext != ".xtc" && ext != ".xtch") return false;
  // Pi editions have an eight-digit suffix. A case-only rename uses a recorded intermediate name.
  const auto stem = file.substr(0, dot);
  constexpr auto hex = "0123456789abcdef";
  if (stem.size() == 22 && stem.substr(0, 6) == "Shelf-" && stem.find_first_not_of(hex, 6) == stem.npos) return true;
  return dot > 11 && stem.substr(dot - 11, 3) == " - " && stem.find_first_not_of(hex, dot - 8) == stem.npos;
}

bool mayChange(const char* name, char* scratch, size_t capacity) {
  if (activityManager.isForegroundHomeShown()) return true;
  const char* path = activityManager.visibleBookPath();
  if (!path) return false;
  // Resolve the FAT name, including when the open path uses a short-name alias.
  auto active = Storage.open(path);
  return active && active.getName(scratch, capacity) && strcmp(name, scratch);
}

bool scanStopped(InkOnce* once, uint32_t started) {
  // Check the deadline between SD reads as well as before a move.
  return once && (once->interrupted() || millis() - started >= 840000);
}

bool fingerprint(HalFile& file, uint8_t* block, char* hex, InkOnce* once, uint32_t started = 0) {
  wc_Sha256 hash{};
  if (wc_InitSha256(&hash)) return false;
  uint64_t left = file.fileSize64();
  while (left) {
    resetTaskWatchdogIfSubscribed();
    const auto n = static_cast<uint32_t>(std::min<uint64_t>(left, 1024));
    if (scanStopped(once, started) || file.read(block, n) != static_cast<int>(n) || wc_Sha256Update(&hash, block, n))
      break;
    left -= n;
  }
  uint8_t sum[32];
  const bool ok = !left && !wc_Sha256Final(&hash, sum);
  wc_Sha256Free(&hash);
  if (!ok) return false;
  for (size_t i = 0; i < sizeof(sum); ++i) snprintf(hex + 2 * i, 3, "%02x", sum[i]);
  return true;
}

enum class LibraryMode { Catalogue, Background, Adopt, Review, Cleanup };

char unify(const std::string& dest, uint32_t size, const char* hex, uint8_t* block, InkOnce* once, LibraryMode mode,
           uint8_t* review = nullptr) {
  const uint32_t started = millis();
  const bool cleanup = mode == LibraryMode::Cleanup || mode == LibraryMode::Review;
  if (Storage.exists(dest.c_str())) {
    if (mode == LibraryMode::Background) return 'F';
    auto file = Storage.open(dest.c_str());
    char actual[65]{};
    if (!file || file.isDirectory() || file.fileSize64() != size || !fingerprint(file, block, actual, once, started) ||
        strcmp(actual, hex))
      return 'E';
    if (!cleanup) return 'K';
  } else if (cleanup)
    return 'E';

  bool exactEntry = false;
  std::string other;
  const char* configured = SETTINGS.opdsDownloadFolder;
  const auto suffix = dest.substr(dest.rfind('.'));
  const char* folders[] = {ROOT, "/", configured};
  for (const char* folder : folders) {
    if (!*folder || (folder == configured && (!strcasecmp(folder, ROOT) || !strcmp(folder, "/")))) continue;
    if (folder == configured && (folder[0] != '/' || strstr(folder, "/.") || strchr(folder, '\\'))) continue;
    auto dir = Storage.open(folder);
    if (!dir || !dir.isDirectory()) {
      if (folder == configured && !Storage.exists(folder)) continue;
      return 'E';
    }
    for (auto entry = dir.openNextFile(); entry; entry = dir.openNextFile()) {
      resetTaskWatchdogIfSubscribed();
      if (mode == LibraryMode::Background && millis() - started >= 75) return 'F';
      if (scanStopped(once, started)) return 'F';
      if (entry.isDirectory() || entry.fileSize64() != size) continue;
      char name[256]{};
      if (!entry.getName(name, sizeof(name)) || strlen(name) >= sizeof(name) - 1) return 'E';
      const auto* dot = strrchr(name, '.');
      if (name[0] == '.' || !dot || strcasecmp(dot, suffix.c_str())) continue;
      const std::string path = std::string(folder) + (folder[1] ? "/" : "") + name;
      if (!strcasecmp(path.c_str(), dest.c_str())) {
        if (cleanup && path != dest) return 'S';
        if (folder == ROOT && path == dest) exactEntry = true;
        continue;
      }
      if (mode == LibraryMode::Background) return 'F';
      char actual[65]{};
      if (!fingerprint(entry, block, actual, once, started)) return 'E';
      if (strcmp(actual, hex)) continue;
      if (mode == LibraryMode::Catalogue) return 'K';
      if ((!strcasecmp(folder, ROOT) && validName(name)) || !other.empty()) return 'M';
      other = path;
    }
  }
  if (cleanup && !exactEntry) return 'S';
  if (other.empty()) return 'N';
  // Leave a minute for the moves and acknowledgement before the Pi's 15-minute limit.
  if (!once || scanStopped(once, started)) return 'F';
  if (cleanup) {
    // Bind approval to both paths, content and exact progress bytes. Reuse the reply payload.
    if (!review || other.size() >= NAME_BYTES - 56) return 'L';
    memset(review, 0, NAME_BYTES);
    if (!readSavedPosition(dest, review + 32) || !readSavedPosition(other, review + 44)) return 'E';
    memcpy(review + 56, other.data(), other.size());
    wc_Sha256 hash{};
    if (wc_InitSha256(&hash)) return 'E';
    const bool failed = wc_Sha256Update(&hash, reinterpret_cast<const uint8_t*>(hex), 64) ||
                        wc_Sha256Update(&hash, reinterpret_cast<const uint8_t*>(dest.c_str()), dest.size() + 1) ||
                        wc_Sha256Update(&hash, review + 32, NAME_BYTES - 32) || wc_Sha256Final(&hash, review);
    wc_Sha256Free(&hash);
    if (failed) return 'E';
    if (mode == LibraryMode::Review) return 'V';
    if (memcmp(review, hex + 65, 32) || scanStopped(once, started)) return 'S';
    const bool keepOther = review[44];
    if (keepOther && review[32]) return 'P';
    const auto& spare = keepOther ? dest : other;
    const std::string folder = "/.crosspoint/duplicates" + spare.substr(0, spare.rfind('/'));
    const std::string archive = folder + spare.substr(spare.rfind('/'));
    if (!Storage.ensureDirectoryExists(folder.c_str()) || Storage.exists(archive.c_str()) ||
        !renameBookWithState(spare, archive))
      return 'E';
    RECENT_BOOKS.removeByPath(archive.c_str());
    if (keepOther && !renameBookWithState(other, dest)) {
      if (!renameBookWithState(archive, dest)) return 'Z';
      return 'E';
    }
  } else if (!renameBookWithState(other, dest))
    return 'E';
  library::markLibraryIndexDirty();
  return 'K';
}

enum class Phase { Hello, Challenge, Request, Listing, Accept, Body, Result };

struct Session {
  std::unique_ptr<InkTransport> worker;
  InkTransport* remote = nullptr;
  int listener = -1;
  int client = -1;
  Phase phase = Phase::Hello;
  size_t used = 0;
  uint32_t lastByte = 0;
  uint32_t accepted = 0;
  uint32_t remaining = 0;
  uint32_t total = 0;
  HalFile file;
  bool staged = false;
  char dest[sizeof(ROOT) + NAME_BYTES + 1]{};
  uint8_t key[12]{};
  uint8_t identity[32]{};
  uint8_t chain[TAG]{};
  Hmac mac{};
  uint8_t buf[BLOCK + TAG]{};

  ~Session() {
    if (worker) worker->stop();
    reset();
    release(listener);
    memset(key, 0, sizeof(key));
  }

  void reset() {
    release(client);
    if (file) file.close();
    if (staged) Storage.remove(PART);
    staged = false;
    phase = Phase::Hello;
    used = 0;
  }

  bool init(bool outbound) {
    uint8_t secret[32];
    if (!deviceSecret(secret)) {
      failure.record(InkFailure::Identity);
      return false;
    }
    memcpy(buf, secret, 32);
    memcpy(buf + 32, "xteink-pi", 9);
    if (wc_Sha256Hash(buf, 41, identity)) {
      failure.record(InkFailure::Key);
      return false;
    }
    if (outbound) {
      static_assert(BLOCK == InkTransport::BLOCK);
      memset(buf, 0, sizeof(buf));
      if (!remote) {
        auto transport = makeUniqueNoThrow<InkTransport>();
        if (!transport) {
          failure.record(InkFailure::Memory);
          return false;
        }
        if (!transport->start(secret, identity, buf)) {
          failure = transport->failure;
          return false;
        }
        worker = std::move(transport);
        remote = worker.get();
        return true;
      }
      if (!remote->start(secret, identity, buf)) {
        failure = remote->failure;
        return false;
      }
      return true;
    }
    // Domain separate from /api/status, which hashes secret || plugin.
    memcpy(buf, "X4-inbox-v1", 11);
    memcpy(buf + 11, secret, 32);
    if (wc_Sha256Hash(buf, 43, chain)) return false;
    memcpy(key, chain, sizeof(key));
    memset(buf, 0, sizeof(buf));

    listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listener < 0 || !nonblocking(listener)) return false;
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(8135);
    addr.sin_addr.s_addr = static_cast<uint32_t>(WiFi.localIP());
    return bind(listener, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0 && listen(listener, 1) == 0;
  }

  // One command per connection. Both peers supply a fresh nonce. Each frame authenticates
  // the direction and the preceding tag, including the end of a directory listing.
  bool sign(uint8_t type, size_t length) {
    if (wc_HmacInit(&mac, nullptr, INVALID_DEVID)) return false;
    const bool ok = !wc_HmacSetKey(&mac, WC_SHA256, key, sizeof(key)) && !wc_HmacUpdate(&mac, &type, 1) &&
                    !wc_HmacUpdate(&mac, chain, TAG) && !wc_HmacUpdate(&mac, buf, length) && !wc_HmacFinal(&mac, chain);
    wc_HmacFree(&mac);
    return ok;
  }

  bool verify(size_t length) {
    if (!sign('P', length)) return false;
    uint8_t diff = 0;
    for (size_t i = 0; i < TAG; i++) diff |= chain[i] ^ buf[length + i];
    return diff == 0;
  }

  bool reply(char code, Phase next = Phase::Result, uint32_t size = 0) {
    buf[0] = code;
    const uint32_t net = htonl(size);
    memcpy(buf + 1, &net, 4);
    if (next != Phase::Listing && code != 'V') memset(buf + 5, 0, NAME_BYTES);
    if (remote) {
      if (remote->rows >= InkTransport::PAGE) return false;
      memcpy(remote->post + InkTransport::HEADER + remote->rows++ * REPLY, buf, REPLY);
      phase = next;
      return true;
    }
    if (!sign('X', REPLY)) return false;
    memcpy(buf + REPLY, chain, TAG);
    phase = next;
    return true;
  }

  bool nextEntry() {
    auto entry = file.openNextFile();
    if (!entry) return reply('K');
    auto* name = reinterpret_cast<char*>(buf + 5);
    memset(name, 0, NAME_BYTES + 1);
    // Read long unrelated names into the unused block buffer before filtering them.
    if (!entry.isDirectory() && !entry.getName(name, sizeof(buf) - 5)) return reply('E');
    if (entry.isDirectory() || !validName(name)) {
      memset(buf + 5, 0, NAME_BYTES);
      return reply('S', Phase::Listing);
    }
    if (entry.fileSize64() > UINT32_MAX) return reply('S', Phase::Listing);
    return reply('I', Phase::Listing, entry.size());
  }

  bool request() {
    if (!remote && !verify(COMMAND)) return false;
    const char op = buf[0];
    if (remote && op == '+') return phase == Phase::Listing && file ? nextEntry() : reply('E');
    if (remote) reset();
    if (op == 'L' || op == 'C') {
      if (op == 'C' && !Storage.ensureDirectoryExists(ROOT)) return reply('E');
      file = Storage.open(ROOT);
      return file && file.isDirectory() ? nextEntry() : reply('E');
    }

    const auto* name = reinterpret_cast<const char*>(buf + 5);
    const auto* target = name + NAME_BYTES;
    if (!validName(name)) return reply('E');
    snprintf(dest, sizeof(dest), "%s/%s", ROOT, name);
    uint32_t net;
    memcpy(&net, buf + 1, 4);
    total = ntohl(net);
    if (op == '?') {
      auto dir = Storage.open(ROOT);
      if (!dir || !dir.isDirectory()) return reply('E');
      return reply(Storage.exists(dest) ? 'Y' : 'N');
    }
    if (!total) return reply('E');
    if (remote && (op == 'H' || op == 'V' || op == 'W')) {
      if (total > MAX_BYTES || strnlen(target, NAME_BYTES) != 64 || strspn(target, "0123456789abcdef") != 64)
        return reply('E');
      if (op != 'H' && !remote->once) return reply('F');
      if (op != 'H') {
        const auto action = op == 'V' ? LibraryMode::Review : LibraryMode::Cleanup;
        return reply(unify(dest, total, target, buf + COMMAND, remote->once, action, buf + 5));
      }
      const auto mode = !remote->once ? LibraryMode::Background : LibraryMode::Adopt;
      return reply(unify(dest, total, target, buf + COMMAND, remote->once, mode));
    }
    if (op == 'U') {
      if (total > MAX_BYTES) return reply('E');
      if (Storage.exists(dest)) return reply('E');
      if (!Storage.openFileForWrite("PI", PART, file)) return reply('E');
      staged = true;
      remaining = total;
      return reply('A', Phase::Accept);
    }

    if (op != 'D' && op != 'R') return reply('E');
    // File Transfer replaces the reader, so no book is open during a foreground pass.
    if (!(remote && remote->once) && !mayChange(name, reinterpret_cast<char*>(buf + COMMAND), sizeof(buf) - COMMAND))
      return reply('B');
    {
      auto source = Storage.open(dest);
      char actual[NAME_BYTES + 1]{};
      if (!source || source.isDirectory() || source.fileSize64() != total || !source.getName(actual, sizeof(actual)) ||
          strcmp(actual, name))
        return reply('E');
    }
    if (op == 'D') {
      if (!removeBookFile(dest)) return reply('E');
      RECENT_BOOKS.removeByPath(dest);
      if (APP_STATE.openEpubPath == dest) {
        APP_STATE.openEpubPath.clear();
        APP_STATE.saveToFile();
      }
    } else {
      if (!validName(target) || strcmp(strrchr(name, '.'), strrchr(target, '.'))) return reply('E');
      const std::string path = std::string(ROOT) + "/" + target;
      if (Storage.exists(path.c_str()) || !renameBookWithState(dest, path)) return reply('E');
    }
    library::markLibraryIndexDirty();
    if (activityManager.isForegroundHomeShown()) activityManager.goHome();
    return reply('K');
  }

  bool writeBlock(size_t n) {
    if (!verify(n) || file.write(buf, n) != n) return false;
    remaining -= n;
    return remaining || commit();
  }

  bool commit() {
    if (!file.close() || Storage.exists(dest)) return reply('E');
    auto check = Storage.open(PART);
    if (!check || check.fileSize64() != total) return reply('E');
    check.close();
    if (!Storage.rename(PART, dest)) return reply('E');
    staged = false;
    library::markLibraryIndexDirty();
    return reply('K');
  }

  void pollRemote() {
    static_assert(COMMAND == InkTransport::COMMAND && REPLY == InkTransport::ROW);
    using Event = InkTransport::Event;
    auto& task = *remote;
    const auto event = task.event.load();
    if (event == Event::Idle) return;
    task.rows = 0;
    bool ok = true;
    switch (event) {
      case Event::Idle:
        return;
      case Event::Command:
        ok = request();
        while (ok && phase == Phase::Listing && task.rows < InkTransport::PAGE) ok = nextEntry();
        break;
      case Event::Block:
      case Event::Commit:
        ok = phase == Phase::Accept && staged && task.length <= remaining &&
             (!task.length || file.write(buf, task.length) == task.length);
        if (ok) {
          remaining -= task.length;
          ok = event == Event::Commit ? !remaining && commit() : reply('A', Phase::Accept);
        }
        break;
      case Event::Reset:
        reset();
        break;
    }
    if (!ok) {
      task.rows = 0;
      reply('E');
    }
    if (phase == Phase::Result) reset();
    task.event = Event::Idle;
  }

  // Perform one nonblocking socket operation. A short read or write resumes next tick.
  bool step() {
    const bool output =
        phase == Phase::Challenge || phase == Phase::Listing || phase == Phase::Accept || phase == Phase::Result;
    const size_t block = std::min<size_t>(BLOCK, remaining);
    size_t len = REPLY + TAG;
    if (phase == Phase::Hello) len = 16;
    if (phase == Phase::Challenge) len = 16 + TAG;
    if (phase == Phase::Request) len = COMMAND + TAG;
    if (phase == Phase::Body) len = block + TAG;
    const int n = output ? send(client, buf + used, len - used, 0) : recv(client, buf + used, len - used, 0);
    if (n < 0) return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;
    if (!n) return false;
    lastByte = millis();
    used += n;
    if (used < len) return true;
    used = 0;
    switch (phase) {
      case Phase::Hello:
        memcpy(chain, identity, TAG);
        esp_fill_random(buf + 16, 16);
        if (!sign('X', 32)) return false;
        memmove(buf, buf + 16, 16);
        memcpy(buf + 16, chain, TAG);
        phase = Phase::Challenge;
        return true;
      case Phase::Challenge:
        phase = Phase::Request;
        return true;
      case Phase::Request:
        return request();
      case Phase::Listing:
        return nextEntry();
      case Phase::Accept:
        phase = Phase::Body;
        return true;
      case Phase::Body:
        return writeBlock(block);
      case Phase::Result:
        return false;
    }
    return false;
  }
};

std::unique_ptr<Session> session;
std::atomic<bool> running{false};
}  // namespace

bool installCatalogueBook(const std::string& staged, const std::string& name) {
  if (!validName(name.c_str()) || name.size() != strlen(name.c_str()) || !Storage.ensureDirectoryExists(ROOT))
    return false;
  const std::string dest = std::string(ROOT) + "/" + name;
  auto file = Storage.open(staged.c_str());
  uint8_t block[1024];
  char hex[65]{};
  if (!file || !file.fileSize64() || file.fileSize64() > MAX_BYTES || !fingerprint(file, block, hex, nullptr))
    return false;
  const auto size = file.size();
  file.close();
  const char result = unify(dest, size, hex, block, nullptr, LibraryMode::Catalogue);
  if (result == 'K') return Storage.remove(staged.c_str());
  return result == 'N' && Storage.rename(staged.c_str(), dest.c_str());
}

InkFailure lastFailure() { return failure; }

bool needsSyncNow(bool remote, bool linked) {
  return remote && !linked && (failure.reason == InkFailure::Memory || failure.reason == InkFailure::Task);
}

void dispatchSyncNow(void* receiver) { static_cast<Session*>(receiver)->pollRemote(); }

bool InkOnce::interrupted() {
  resetTaskWatchdogIfSubscribed();
  if (back && back(context)) result = Cancelled;
  return result == Cancelled || WiFi.status() != WL_CONNECTED;
}

void InkOnce::step() {
  struct Scratch {
    InkTransport transport;
    Session receiver;
  };
  static_assert(sizeof(Scratch) <= 48000);
  failure = {};
  if (result == Waiting && millis() - started >= 300000) {
    result = Timeout;
    return;
  }
  result = Failed;
  if (interrupted()) {
    if (result != Cancelled) failure.record(InkFailure::Wifi);
    return;
  }
  size_t space = sizeof(Scratch) + alignof(Scratch) - 1;
  auto* storage = buildscratch::claim(space);
  void* aligned = storage;
  if (!storage || !std::align(alignof(Scratch), sizeof(Scratch), aligned, space)) {
    if (storage) buildscratch::release(storage);
    failure.record(InkFailure::Memory);
    return;
  }
  auto* pass = new (aligned) Scratch{};
  pass->transport.once = this;
  pass->transport.receiver = &pass->receiver;
  pass->receiver.remote = &pass->transport;
  if (pass->receiver.init(true)) {
    if (pass->transport.poll()) result = Finished;
    failure = pass->transport.failure;
  }
  pass->~Scratch();
  memset(aligned, 0, sizeof(Scratch));
  buildscratch::release(storage);
  if (result == Failed && WiFi.status() != WL_CONNECTED) failure.record(InkFailure::Wifi);
}

bool start(bool outbound) {
  failure = {};
  if (!gpio.deviceIsX4() || session) return false;
  if (WiFi.status() != WL_CONNECTED) {
    failure.record(InkFailure::Wifi);
    return false;
  }
  auto candidate = makeUniqueNoThrow<Session>();
  if (!candidate) {
    failure.record(InkFailure::Memory);
    return false;
  }
  if (!candidate->init(outbound)) return false;
  if (!outbound && HalMemory::getInternalHeap().freeBytes < 64 * 1024) return false;
  session = std::move(candidate);
  running = true;
  WiFi.setSleep(true);
  LOG_INF("PI", "Background receiver started (%u bytes)", static_cast<unsigned>(sizeof(Session)));
  return true;
}

bool enabled() { return running.load(); }
bool receiving() { return session && (session->phase == Phase::Body || (session->remote && session->staged)); }
bool isRemote() { return session && session->remote; }
bool linked() { return isRemote() && session->remote->linked; }

void describe(char* text, size_t capacity) {
  if (!session) return;
  if (session->remote) {
    snprintf(text, capacity, "%s", session->remote->code);
    return;
  }
  char code[25]{};
  for (size_t i = 0; i < sizeof(session->key); ++i) snprintf(code + i * 2, 3, "%02x", session->key[i]);
  snprintf(text, capacity, "%s  (%s)", code, WiFi.localIP().toString().c_str());
}

void stop() {
  if (!session) return;
  running = false;
  session.reset();
  WiFi.disconnect(true);
  WiFi.mode(WIFI_OFF);
}

void tick() {
  if (!session) return;
  if (WiFi.status() != WL_CONNECTED) {
    failure.record(InkFailure::Wifi);
  } else if (session->remote && session->remote->done) {
    failure = session->remote->failure;
  } else if (HalMemory::getInternalHeap().freeBytes < InkTransport::RESERVE) {
    failure.record(InkFailure::Memory);
  }
  if (failure.reason != InkFailure::None) {
    stop();
    if (activityManager.isForegroundHomeShown()) activityManager.requestUpdate();
    return;
  }
  auto& s = *session;
  if (s.remote) {
    s.pollRemote();
    return;
  }
  if (s.client < 0) {
    s.client = accept(s.listener, nullptr, nullptr);
    if (s.client < 0) return;
    s.accepted = s.lastByte = millis();
    if (!nonblocking(s.client)) s.reset();
    return;
  }
  const bool handshake = s.phase == Phase::Hello || s.phase == Phase::Challenge || s.phase == Phase::Request;
  if (millis() - s.lastByte > IDLE_MS || (handshake && millis() - s.accepted > AUTH_MS) || !s.step()) s.reset();
}
}  // namespace backgroundtransfer
#endif
