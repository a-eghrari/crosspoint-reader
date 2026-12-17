#include "NetworkModeSelectionActivity.h"

#include <GfxRenderer.h>
#include <HalGPIO.h>
#include <I18n.h>

#include "CrossPointSettings.h"
#include "MappedInputManager.h"
#include "OpdsServerStore.h"
#include "activities/RenderLock.h"
#include "components/UITheme.h"
#include "components/UiAppHelpers.h"
#include "network/BackgroundTransfer.h"
#include "network/InkTransport.h"

namespace fui = freeink::ui;

namespace {
struct ModeRow {
  NetworkMode mode;
  StrId label;
  StrId desc;
  UIIcon icon;
};

constexpr ModeRow MODE_ROWS[] = {
    {NetworkMode::JOIN_NETWORK, StrId::STR_JOIN_NETWORK, StrId::STR_JOIN_DESC, UIIcon::Wifi},
#if FREEINK_DEVICE_X4
    {NetworkMode::SYNC_GROUP, StrId::STR_INK_GROUP, StrId::STR_INK_GROUP_DESC, UIIcon::Wifi},
    {NetworkMode::SYNC_NOW, StrId::STR_INK_NOW, StrId::STR_INK_ONCE_DESC, UIIcon::Wifi},
    {NetworkMode::REMOTE_ON, StrId::STR_INK_ON, StrId::STR_INK_DESC, UIIcon::Wifi},
    {NetworkMode::ADVANCED, StrId::STR_INK_ADVANCED, StrId::STR_PI_DESC, UIIcon::Wifi},
    {NetworkMode::BACKGROUND_ON, StrId::STR_PI_ENABLE, StrId::STR_PI_DESC, UIIcon::Wifi},
#endif
    {NetworkMode::CONNECT_CALIBRE, StrId::STR_CALIBRE_WIRELESS, StrId::STR_CALIBRE_DESC, UIIcon::Library},
    {NetworkMode::CREATE_HOTSPOT, StrId::STR_CREATE_HOTSPOT, StrId::STR_HOTSPOT_DESC, UIIcon::Hotspot},
    {NetworkMode::OPDS_BROWSER, StrId::STR_OPDS_BROWSER, StrId::STR_OPDS_DESC, UIIcon::Book},
#if FREEINK_CAP_USB_MSC
    {NetworkMode::USB_DRIVE, StrId::STR_USB_DRIVE, StrId::STR_USB_DRIVE_DESC, UIIcon::Usb},
#endif
};
static_assert(sizeof(MODE_ROWS) / sizeof(MODE_ROWS[0]) == NetworkModeSelectionActivity::MAX_ITEM_COUNT);

}  // namespace

#if FREEINK_DEVICE_X4
const char* NetworkModeSelectionActivity::remoteError(char* text, size_t capacity) {
  using backgroundtransfer::InkFailure;
  const auto error = backgroundtransfer::lastFailure();
  switch (error.reason) {
    case InkFailure::Wifi:
      return tr(STR_INK_WIFI);
    case InkFailure::Server:
      return tr(STR_INK_SERVER);
    case InkFailure::Identity:
      return tr(STR_INK_IDENTITY);
    case InkFailure::Key:
      return tr(STR_INK_KEY);
    case InkFailure::Memory:
    case InkFailure::Task:
      snprintf(text, capacity, error.reason == InkFailure::Task ? tr(STR_INK_TASK) : tr(STR_INK_MEMORY), error.freeKiB,
               error.blockKiB);
      return text;
    case InkFailure::Expired:
      return tr(STR_INK_EXPIRED);
    case InkFailure::Revoked:
      return tr(STR_INK_REVOKED);
    case InkFailure::Clock:
      return tr(STR_INK_CLOCK);
    case InkFailure::Dns:
      return tr(STR_INK_DNS);
    case InkFailure::Tcp:
      return tr(STR_INK_TCP);
    case InkFailure::Trust:
      snprintf(text, capacity, tr(STR_INK_TRUST), error.code);
      return text;
    case InkFailure::Certificate:
      snprintf(text, capacity, tr(STR_INK_CERT), error.code);
      return text;
    case InkFailure::Dates:
      snprintf(text, capacity, tr(STR_INK_DATES), error.code);
      return text;
    case InkFailure::Tls:
      snprintf(text, capacity, tr(STR_INK_TLS), error.code);
      return text;
    case InkFailure::TlsTimeout:
      return tr(STR_INK_TLS_TIMEOUT);
    case InkFailure::ReplyTimeout:
      return tr(STR_INK_REPLY_TIMEOUT);
    case InkFailure::Http:
      snprintf(text, capacity, tr(STR_INK_HTTP), error.code);
      return text;
    case InkFailure::Incomplete:
      return tr(STR_INK_INCOMPLETE);
    case InkFailure::Protocol:
      snprintf(text, capacity, tr(STR_INK_PROTOCOL), error.code);
      return text;
    case InkFailure::None:
      return tr(STR_INK_FAILED);
  }
  return tr(STR_INK_FAILED);
}
#endif

NetworkModeSelectionActivity::NetworkModeSelectionActivity(GfxRenderer& renderer, MappedInputManager& mappedInput,
                                                           std::optional<NetworkMode> failed)
    : UiListActivity("NetworkModeSelection", renderer, mappedInput) {
  int page = 0;
#if FREEINK_DEVICE_X4
  if (backgroundtransfer::enabled()) page = backgroundtransfer::isRemote() ? 1 : 2;
  if (failed) page = *failed == NetworkMode::BACKGROUND_ON ? 2 : 1;
#endif
  rebuild(page, failed);
}

void NetworkModeSelectionActivity::rebuild(int page, std::optional<NetworkMode> failed) {
  page_ = page;
  rowCount_ = 0;
  nav.selected = 0;
#if FREEINK_DEVICE_X4
  pairing[0] = 0;
  linked = false;
#endif
  // Home shows OPDS in its Plugins slot while plugins are off and a server
  // exists, so the row is listed here only in the other cases.
  const bool opdsOnHome = !SETTINGS.pluginsEnabled && OPDS_STORE.hasServers();
  // Static until navigation, so built once here rather than every
  // buildScreen() call.
  for (const ModeRow& row : MODE_ROWS) {
    if (row.mode == NetworkMode::OPDS_BROWSER && opdsOnHome) continue;
#if FREEINK_DEVICE_X4
    const bool remote = row.mode == NetworkMode::REMOTE_ON;
    const bool sync = remote || row.mode == NetworkMode::SYNC_NOW || row.mode == NetworkMode::ADVANCED;
    const int level = row.mode == NetworkMode::BACKGROUND_ON ? 2 : sync ? 1 : 0;
    if (level != page || ((level || row.mode == NetworkMode::SYNC_GROUP) && !gpio.deviceIsX4())) continue;
#endif
    fui::ListItem item;
    item.label = I18N.get(row.label);
    item.subtitle = I18N.get(row.desc);
    item.icon = listIconFor(row.icon, 32);  // subtitle rows carry the larger icon
    item.actionValue = static_cast<int16_t>(rowCount_);
    rowModes_[rowCount_] = row.mode;
#if FREEINK_DEVICE_X4
    if (remote && backgroundtransfer::InkTransport::serverUrl(remoteAddress, sizeof(remoteAddress))) {
      item.subtitle = remoteAddress;
    }
    if (remote || row.mode == NetworkMode::BACKGROUND_ON) {
      if (backgroundtransfer::enabled() && remote == backgroundtransfer::isRemote()) {
        char details[48]{};
        backgroundtransfer::describe(details, sizeof(details));
        if (remote) {
          snprintf(pairing, sizeof(pairing), "%s  %s", details, tr(STR_INK_LINK));
        } else {
          snprintf(pairing, sizeof(pairing), "%s: %s", tr(STR_PI_CODE), details);
        }
        remotePairing = remote;
        linked = remote && backgroundtransfer::linked();
        item.label = remote ? tr(STR_INK_OFF) : tr(STR_PI_DISABLE);
        item.subtitle = linked ? tr(STR_INK_LINKED) : pairing;
        rowModes_[rowCount_] = NetworkMode::BACKGROUND_OFF;
      } else if (failed == row.mode) {
        item.subtitle = remote ? remoteError(remoteAddress, sizeof(remoteAddress)) : tr(STR_PI_FAILED);
      }
    }
#endif
    rowItems_[rowCount_++] = item;
  }
}

#if FREEINK_DEVICE_X4
bool NetworkModeSelectionActivity::handleCustomInput() {
  if (!pairing[0] || (backgroundtransfer::enabled() && linked == backgroundtransfer::linked())) return false;
  if (!backgroundtransfer::enabled() && backgroundtransfer::needsSyncNow(remotePairing, linked) &&
      !mappedInput.wasReleased(MappedInputManager::Button::Back) && !mappedInput.wasHomeGesture()) {
    onModeSelected(NetworkMode::SYNC_NOW);
    return true;
  }
  RenderLock lock;
  for (int i = 0; i < rowCount_; ++i) {
    if (rowModes_[i] != NetworkMode::BACKGROUND_OFF) continue;
    if (backgroundtransfer::enabled()) {
      linked = backgroundtransfer::linked();
      rowItems_[i].subtitle = linked ? tr(STR_INK_LINKED) : pairing;
    } else {
      const bool remote = remotePairing;
      rowItems_[i].label = remote ? tr(STR_INK_ON) : tr(STR_PI_ENABLE);
      rowItems_[i].subtitle = remote ? remoteError(remoteAddress, sizeof(remoteAddress)) : tr(STR_PI_FAILED);
      rowModes_[i] = remote ? NetworkMode::REMOTE_ON : NetworkMode::BACKGROUND_ON;
      pairing[0] = 0;
    }
    requestUpdate();
    // Keep Back and Confirm responsive when only the subtitle changed.
    return !backgroundtransfer::enabled() && !mappedInput.wasReleased(MappedInputManager::Button::Back);
  }
  return false;
}
#endif

int NetworkModeSelectionActivity::listCount() const { return rowCount_; }

const char* NetworkModeSelectionActivity::headerTitle() const {
  if (page_ == 2) return tr(STR_INK_ADVANCED);
  if (page_) return tr(STR_INK_GROUP);
  return tr(STR_FILE_TRANSFER);
}

void NetworkModeSelectionActivity::onBackButton() {
  if (!page_) return onCancel();
  RenderLock lock;
  rebuild(page_ - 1);
  requestUpdate();
}

void NetworkModeSelectionActivity::activateIndex(const int index) {
  // Selection leaves this screen; a lingering flash would gray an unrelated
  // element on the next render.
  app.clearTapFlash();
  nav.selected = index;

  if (rowModes_[index] == NetworkMode::SYNC_GROUP || rowModes_[index] == NetworkMode::ADVANCED) {
    RenderLock lock;
    rebuild(page_ + 1);
    requestUpdate();
    return;
  }
  onModeSelected(rowModes_[index]);
}

void NetworkModeSelectionActivity::buildScreen(UiScreen& screen) {
  const auto& metrics = UITheme::getInstance().getMetrics();
  // Content below the GUI.drawHeader band, above the button hints.
  screen.setContentMarginFromScreen(fui::Insets{static_cast<int16_t>(metrics.topPadding + metrics.headerHeight), 0,
                                                static_cast<int16_t>(metrics.buttonHintsHeight), 0});
  screen.spacer(static_cast<int16_t>(metrics.verticalSpacing));

  // rowItems_ was built on navigation and is reused here on every
  // repaint.
  fui::ListProps props;
  props.items = rowItems_;
  props.count = static_cast<uint16_t>(rowCount_);
  props.action = ACTION_ROW;
  props.inputMask = fui::InputTouch;  // physical buttons stay in loop()
  props.subtitleText = screen.theme().smallText;
  props.subtitleText.maxLines = 2;
  syncListViewport(screen, props);
  screen.list(props);
}

void NetworkModeSelectionActivity::onModeSelected(NetworkMode mode) {
  setResult(NetworkModeResult{mode});
  finish();
}

void NetworkModeSelectionActivity::onCancel() {
  ActivityResult result;
  result.isCancelled = true;
  setResult(std::move(result));
  finish();
}
