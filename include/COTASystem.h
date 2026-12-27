/*!
  \file
  \brief Class for working with firmware update.
  \authors Bliznets R.A. (r.bliznets@gmail.com)
  \version 1.0.0.0
  \date 27.04.2025
*/

#pragma once

#include "sdkconfig.h"

#include "freertos/FreeRTOS.h"
#include "esp_ota_ops.h"
#include "esp_timer.h"
#include <list>

#include "CJsonType.h"
#include "CInflateStream.h"
#include "CWriteEvent.h"

/// Static class for OTA (Over-The-Air) firmware update operations.
/*!
  Provides functions for performing ESP32 firmware OTA update,
  including step-by-step update through JSON commands and update from data buffer.
  Supports callback function registration for update process notifications.
*/
class COTASystem
{
private:
  static void abortLocked();

protected:
  static std::list<onWriteEvent *> mWriteQueue; ///< Queue of callback functions for OTA process notification
  static void writeEvent(bool lock);         ///< Call all callback functions from queue

  enum class TransferState { Idle, Ready, Writing, Staged };
  struct Transfer
  {
    TransferState state = TransferState::Idle;
    esp_ota_handle_t handle = 0;
    const esp_partition_t *partition = nullptr;
    size_t offset = 0;    ///< Uncompressed bytes written to flash
    size_t rxOffset = 0;  ///< Compressed bytes received (used when compressed == true)
    bool compressed = false;
  };
  static Transfer mTransfer;
  static CInflateStream mInflate;
  static bool append(const uint8_t *data, size_t size, json &result);
  static bool appendCompressed(const uint8_t *data, size_t size, json &result);
  static void handleCommand(const json &request, json &result, bool compressed);

  static esp_timer_handle_t mConfirmTimer; ///< Watchdog: rolls back if firmware isn't confirmed in time after OTA
  static void onConfirmTimeout(void *arg); ///< Callback: firmware wasn't confirmed in time - roll back and reboot

  /// Validate the image and select the saved OTA partition as the boot partition.
  static bool finish(json &result);

public:
  /// Detect trial boot and arm its deadline. On a timer error pending is still true;
  /// the caller must request rollback rather than starting normal operation.
  static esp_err_t init(bool &pending);

  /// Resolve a trial from a task context, exactly once (including the timeout).
  /// Only ESP_OK from confirmFirmware(true) permits normal startup. Successful rollback reboots.
  static esp_err_t confirmFirmware(bool ok = true);

  /// Abort current OTA update process.
  /*!
    Cancels an open transfer; a successfully staged image remains selected.
  */
  static void abort();

  /// Process JSON OTA update commands.
  /*!
   * @brief Process JSON commands for OTA update
   * Supported commands:
   * - "mode": operation mode ("begin", "end")
   * - "data": HEX string with firmware data
   * - "offset": optional byte position to verify before writing data
   *
   * @param cmd JSON object with OTA update commands (key "ota" at root)
   * @param[out] answer JSON object with command execution results.
   */
  static void command(json &cmd, json &answer);

  /// Perform OTA update from data buffer.
  /*!
    Performs complete OTA update from passed data buffer.
    Used for update from pre-loaded buffer.

    \param data Pointer to firmware data buffer
    \param size Data size in bytes
    \return JSON object with operation result ("ok" or "error").
  */
  static json update(const uint8_t *data, uint32_t size);

  /// Add callback function for OTA process notification.
  /*!
    Registers function that will be called at OTA update start and end.
    \param event Pointer to callback function of type onWriteEvent.
  */
  static void addWriteEvent(onWriteEvent *event);

  /// Remove callback function from OTA notifications.
  /*!
    Removes specified function from OTA update process notification queue.
    \param event Pointer to callback function for removal.
  */
  static void removeWriteEvent(onWriteEvent *event);
};
