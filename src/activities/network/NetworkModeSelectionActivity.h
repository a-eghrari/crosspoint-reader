#pragma once

#include <BoardConfig.h>

#include <optional>

#include "activities/UiListActivity.h"

enum class NetworkMode {
  JOIN_NETWORK,
  CONNECT_CALIBRE,
  CREATE_HOTSPOT,
  USB_DRIVE,
  OPDS_BROWSER,
  SYNC_GROUP,
  ADVANCED,
  SYNC_NOW,
  REMOTE_ON,
  BACKGROUND_ON,
  BACKGROUND_OFF
};

/**
 * NetworkModeSelectionActivity presents the user with a choice:
 * - "Join a Network" - Connect to an existing WiFi network (STA mode)
 * - "Calibre Wireless" - Use Calibre wireless device transfers
 * - "Create Hotspot" - Create an Access Point that others can connect to (AP mode)
 * - "OPDS Browser" - Browse OPDS catalogs, or add a server when none is configured.
 *   Hidden while Home shows it (plugins off and a server configured).
 * - "USB Drive" - Expose the SD card over USB (boards with USB mass storage)
 *
 * The onModeSelected callback is called with the user's choice.
 * The onCancel callback is called if the user presses back.
 *
 * The header stays on GUI.drawHeader for the battery indicator.
 */
class NetworkModeSelectionActivity final : public UiListActivity {
 public:
  explicit NetworkModeSelectionActivity(GfxRenderer& renderer, MappedInputManager& mappedInput,
                                        std::optional<NetworkMode> failed = std::nullopt);

  static constexpr int MAX_ITEM_COUNT = 4 + FREEINK_CAP_USB_MSC + 5 * FREEINK_DEVICE_X4;

  void onModeSelected(NetworkMode mode);
  void onCancel();
#if FREEINK_DEVICE_X4
  static const char* remoteError(char* text, size_t capacity);
#endif

 private:
  int listCount() const override;
  void buildScreen(UiScreen& screen) override;
  void activateIndex(int index) override;
  void onBackButton() override;
  void rebuild(int page, std::optional<NetworkMode> failed = std::nullopt);
  int page_ = 0;
  const char* headerTitle() const override;

  // Row storage: built on navigation instead of every buildScreen()
  // call, into fixed-capacity storage that avoids any heap allocation for the
  // row list. actionValue is the row index; rowModes_ maps it to a mode.
  freeink::ui::ListItem rowItems_[MAX_ITEM_COUNT]{};
  NetworkMode rowModes_[MAX_ITEM_COUNT]{};
  int rowCount_ = 0;
#if FREEINK_DEVICE_X4
  bool handleCustomInput() override;
  bool remotePairing = false;
  bool linked = false;
  char remoteAddress[128]{};
  char pairing[96]{};
#endif
};
