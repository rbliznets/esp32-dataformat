/*!
    \file
    \brief Class for working with firmware update.
    \authors Bliznets R.A. (r.bliznets@gmail.com)
    \version 1.0.0.0
    \date 27.04.2025
*/

#include "COTASystem.h"
#include "esp_log.h"
#include "esp_partition.h"
#include <algorithm>
#include <atomic>
#include <mutex>
#include <string.h>
#include <vector>

static const char *TAG = "ota"; ///< Tag for logging

/// Max time given to app_main() to run diagnostics and confirm firmware after OTA.
/// If exceeded (hang/deadlock before confirmFirmware() is reached), the new image
/// is rolled back instead of being left stuck in ESP_OTA_IMG_PENDING_VERIFY forever.
#define OTA_CONFIRM_TIMEOUT_MS (30000)

std::list<onWriteEvent *> COTASystem::mWriteQueue; ///< Queue of callback functions for OTA process notifications

/**
 * @brief Call all callback functions from queue
 * @param lock Lock flag (true - OTA start, false - OTA end)
 *
 * Function notifies all registered callback functions about OTA process start or end.
 */
namespace
{
    std::mutex mWriteQueueMutex;
    std::mutex mTransferMutex;
}

void COTASystem::writeEvent(bool lock)
{
    std::vector<onWriteEvent *> snapshot;
    {
        std::lock_guard<std::mutex> guard(mWriteQueueMutex);
        snapshot.assign(mWriteQueue.begin(), mWriteQueue.end());
    }
    for (auto const &event : snapshot)
    {
        event(lock);
    }
}

/**
 * @brief Add callback function to notification queue
 * @param event Pointer to callback function
 *
 * Registers function that will be called at OTA update start and end.
 */
void COTASystem::addWriteEvent(onWriteEvent *event)
{
    if (event == nullptr)
        return;

    std::lock_guard<std::mutex> guard(mWriteQueueMutex);
    for (auto const &e : mWriteQueue)
    {
        if (e == event)
            return;
    }
    mWriteQueue.push_back(event);
}

/**
 * @brief Remove callback function from notification queue
 * @param event Pointer to callback function to remove
 *
 * Removes specified function from OTA notification queue.
 */
void COTASystem::removeWriteEvent(onWriteEvent *event)
{
    std::lock_guard<std::mutex> guard(mWriteQueueMutex);
    std::erase_if(mWriteQueue, [event](const auto &item)
                  { return item == event; });
}

esp_timer_handle_t COTASystem::mConfirmTimer = nullptr;

namespace
{
    enum class TrialState { Inactive, Pending, Resolving, Confirmed, Failed };
    std::atomic<TrialState> trialState{TrialState::Inactive};

    bool isTrialBlockingOta()
    {
        const TrialState st = trialState.load();
        return st != TrialState::Inactive && st != TrialState::Confirmed;
    }

    bool isOtaSlot(const esp_partition_t *part)
    {
        return part->type == ESP_PARTITION_TYPE_APP &&
               part->subtype >= ESP_PARTITION_SUBTYPE_APP_OTA_MIN &&
               part->subtype < ESP_PARTITION_SUBTYPE_APP_OTA_MAX;
    }

    // The IDF reports NOT_FOUND for both absent OTA records and a failed
    // otadata mmap. Use a different access path and check the entire partition
    // before allowing a serial-installed OTA slot to boot without validation.
    esp_err_t verifyEmptyOtaData()
    {
        const auto *part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_OTA, nullptr);
        if (part == nullptr)
            return ESP_ERR_NOT_FOUND;
        if (part->erase_size == 0 || part->size / part->erase_size < 2 || part->size % part->erase_size != 0)
            return ESP_ERR_INVALID_SIZE;

        const size_t length = part->size;
        bool empty = true;
        alignas(uint32_t) uint8_t bytes[128];
        for (size_t offset = 0; offset < length; )
        {
            const size_t count = std::min(sizeof(bytes), length - offset);
            const auto err = esp_partition_read_raw(part, offset, bytes, count);
            if (err != ESP_OK)
                return err;
            empty &= std::all_of(bytes, bytes + count, [](uint8_t byte) { return byte == 0xff; });
            offset += count;
        }
        return empty ? ESP_OK : ESP_ERR_INVALID_STATE;
    }

    bool claimTrial()
    {
        auto expected = TrialState::Pending;
        return trialState.compare_exchange_strong(expected, TrialState::Resolving);
    }

    // ESP-IDF marks the *active otadata record*. Before every attempt, make sure
    // it still belongs to the running trial; a flash error may have lost that record.
    bool trialSelected()
    {
        const auto *running = esp_ota_get_running_partition();
        esp_ota_img_states_t state;
        return running == esp_ota_get_boot_partition() &&
               esp_ota_get_state_partition(running, &state) == ESP_OK &&
               state == ESP_OTA_IMG_PENDING_VERIFY;
    }

    esp_err_t rollbackTrial()
    {
        esp_err_t err = ESP_ERR_INVALID_STATE;
        if (trialSelected())
            err = esp_ota_mark_app_invalid_rollback_and_reboot();
        // Success is non-returning. On failure keep the application gated: without
        // a verified fallback a forced restart can lead to a boot loop.
        ESP_LOGE(TAG, "OTA rollback did not reboot (%s); normal startup inhibited", esp_err_to_name(err));
        trialState.store(TrialState::Failed);
        return err == ESP_OK ? ESP_FAIL : err;
    }
}

void COTASystem::onConfirmTimeout(void *)
{
    if (claimTrial())
    {
        ESP_LOGE(TAG, "Firmware not confirmed within %d ms; attempting rollback", OTA_CONFIRM_TIMEOUT_MS);
        rollbackTrial();
        if (mConfirmTimer != nullptr)
        {
            (void)esp_timer_delete(mConfirmTimer);
            mConfirmTimer = nullptr;
        }
    }
}

esp_err_t COTASystem::init(bool &pending)
{
    pending = false;
    const auto *running = esp_ota_get_running_partition();
    if (running == nullptr || running->type != ESP_PARTITION_TYPE_APP)
        return ESP_ERR_INVALID_STATE;
    ESP_LOGI(TAG, "Running partition: %s", running->label);
    esp_ota_img_states_t state;
    esp_err_t err = esp_ota_get_state_partition(running, &state);
    if (err == ESP_ERR_NOT_SUPPORTED && !isOtaSlot(running))
        return ESP_OK; // A factory/test partition has no OTA state by definition.
    if (err == ESP_ERR_NOT_FOUND && isOtaSlot(running))
    {
        err = verifyEmptyOtaData();
        if (err != ESP_OK)
            ESP_LOGE(TAG, "Ambiguous OTA state; normal startup inhibited (%s)", esp_err_to_name(err));
        return err;
    }
    if (err != ESP_OK)
        return err;
    if (state == ESP_OTA_IMG_VALID || state == ESP_OTA_IMG_UNDEFINED)
        return ESP_OK;
    if (state != ESP_OTA_IMG_PENDING_VERIFY)
        return ESP_ERR_INVALID_STATE;

    pending = true;
    trialState.store(TrialState::Pending);
    if (mConfirmTimer != nullptr)
    {
        const esp_err_t stopErr = esp_timer_stop_blocking(mConfirmTimer, portMAX_DELAY);
        if (stopErr == ESP_OK || stopErr == ESP_ERR_INVALID_STATE)
            (void)esp_timer_delete(mConfirmTimer);
        mConfirmTimer = nullptr;
    }
    const esp_timer_create_args_t timerArgs = {
        .callback = &onConfirmTimeout,
        .arg = nullptr,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "ota_confirm_wdt",
        .skip_unhandled_events = false};
    err = esp_timer_create(&timerArgs, &mConfirmTimer);
    if (err == ESP_OK)
    {
        err = esp_timer_start_once(mConfirmTimer, (uint64_t)OTA_CONFIRM_TIMEOUT_MS * 1000);
        if (err != ESP_OK)
        {
            (void)esp_timer_delete(mConfirmTimer);
            mConfirmTimer = nullptr;
        }
    }
    if (err != ESP_OK)
        ESP_LOGE(TAG, "Cannot arm OTA confirmation deadline (%s)", esp_err_to_name(err));
    return err;
}

esp_err_t COTASystem::confirmFirmware(bool ok)
{
    // The timeout and the main task must never update otadata concurrently.
    if (!claimTrial())
        return ESP_ERR_INVALID_STATE;
    if (mConfirmTimer != nullptr)
    {
        esp_err_t err = esp_timer_stop_blocking(mConfirmTimer, portMAX_DELAY);
        if (err == ESP_OK || err == ESP_ERR_INVALID_STATE)
            err = esp_timer_delete(mConfirmTimer);
        if (err != ESP_OK)
            ESP_LOGE(TAG, "Cannot release OTA confirmation timer (%s)", esp_err_to_name(err));
        mConfirmTimer = nullptr;
    }
    if (!ok)
        return rollbackTrial();

    const esp_err_t err = trialSelected() ? esp_ota_mark_app_valid_cancel_rollback() : ESP_ERR_INVALID_STATE;
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Cannot confirm OTA firmware (%s); attempting rollback", esp_err_to_name(err));
        rollbackTrial();
        return err;
    }
    trialState.store(TrialState::Confirmed);
    ESP_LOGI(TAG, "Firmware confirmed");
    return ESP_OK;
}

/**
 * @brief Abort OTA update
 *
 * Emergency terminates current OTA update process and resets state.
 */
void COTASystem::abortLocked()
{
    if (mTransfer.state == TransferState::Staged)
        return; // No live handle; keep the selected image protected until reboot.
    if (mTransfer.state == TransferState::Writing)
        esp_ota_abort(mTransfer.handle);
    mInflate.reset();
    mTransfer = {};
}

void COTASystem::abort()
{
    std::lock_guard<std::mutex> guard(mTransferMutex);
    // A local "ota" session that never received "end" holds an SDK handle for the
    // passive slot; release it before another transport (HTTPS OTA) takes the slot.
    if (mTransfer.state == TransferState::Writing || mTransfer.state == TransferState::Ready)
        ESP_LOGW(TAG, "Discarding unfinished firmware transfer (%u bytes)", static_cast<unsigned>(mTransfer.offset));
    abortLocked();
}

COTASystem::Transfer COTASystem::mTransfer{};
CInflateStream COTASystem::mInflate{};

bool COTASystem::append(const uint8_t *data, size_t size, json &result)
{
    // Ready is a logical begin; don't open/erase flash until there is valid data.
    if (mTransfer.state == TransferState::Ready)
    {
        const auto *partition = esp_ota_get_next_update_partition(nullptr);
        if (partition == nullptr)
        {
            ESP_LOGE(TAG, "update partition failed");
            abortLocked();
            result["error"] = "update partition failed";
            return false;
        }
        if (size > partition->size)
        {
            result["error"] = "data exceeds update partition";
            return false;
        }
        esp_ota_handle_t handle = 0;
        const auto err = esp_ota_begin(partition, OTA_WITH_SEQUENTIAL_WRITES, &handle);
        if (err != ESP_OK)
        {
#ifdef ESP_ERR_OTA_ALREADY_IN_PROGRESS
            if (err == ESP_ERR_OTA_ALREADY_IN_PROGRESS)
                ESP_LOGE(TAG, "Another OTA operation keeps %s busy (unfinished transfer)", partition->label);
#endif
            ESP_LOGE(TAG, "esp_ota_begin failed (%s)", esp_err_to_name(err));
            abortLocked(); // Still Ready; there is no valid SDK handle to abort.
            result["error"] = "esp_ota_begin failed";
            return false;
        }
        mTransfer.state = TransferState::Writing;
        mTransfer.handle = handle;
        mTransfer.partition = partition;
    }

    if (size > mTransfer.partition->size - mTransfer.offset)
    {
        result["error"] = "data exceeds update partition";
        return false;
    }
    const auto err = esp_ota_write(mTransfer.handle, data, size);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "esp_ota_write failed (%s)", esp_err_to_name(err));
        abortLocked();
        result["error"] = "esp_ota_write failed";
        return false;
    }
    mTransfer.offset += size;
    return true;
}

bool COTASystem::appendCompressed(const uint8_t *data, size_t size, json &result)
{
    bool writeFailed = false;
    const bool ok = mInflate.feed(data, size, [&](const uint8_t *out, size_t outSize) -> bool
    {
        if (!append(out, outSize, result))
        {
            writeFailed = true;
            return false;
        }
        return true;
    });
    if (!ok)
    {
        if (!writeFailed)
            result["error"] = mInflate.error();
        abortLocked();
        return false;
    }
    mTransfer.rxOffset += size;
    return true;
}

bool COTASystem::finish(json &result)
{
    const auto transfer = mTransfer;
    mInflate.reset();
    auto err = esp_ota_end(transfer.handle);
    mTransfer = {}; // esp_ota_end consumes the handle even if validation fails.
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "esp_ota_end failed (%s)", esp_err_to_name(err));
        result["error"] = "esp_ota_end failed";
        return false;
    }

    err = esp_ota_set_boot_partition(transfer.partition);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "esp_ota_set_boot_partition failed (%s)", esp_err_to_name(err));
        result["error"] = "esp_ota_set_boot_partition failed";
        return false;
    }

    mTransfer.state = TransferState::Staged;
    mTransfer.offset = transfer.offset;
    mTransfer.rxOffset = transfer.rxOffset;
    mTransfer.compressed = transfer.compressed;
    if (transfer.compressed)
    {
        result["offset"] = mTransfer.rxOffset;
        result["written"] = mTransfer.offset;
    }
    else
    {
        result["offset"] = mTransfer.offset;
    }
    result["mode"] = "end";
    return true;
}

static int hexNibble(char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    return -1;
}

/** @brief Process standalone begin/end and optional data in OTA JSON commands. */
void COTASystem::command(json &cmd, json &answer)
{
    if (cmd.contains("ota"))
    {
        auto &result = answer["ota"] = json::object();
        handleCommand(cmd["ota"], result, false);
    }
    if (cmd.contains("ota_zip"))
    {
        auto &result = answer["ota_zip"] = json::object();
        handleCommand(cmd["ota_zip"], result, true);
    }
}

void COTASystem::handleCommand(const json &request, json &result, bool compressed)
{
    if (isTrialBlockingOta())
    {
        result["error"] = "OTA unavailable during firmware trial";
        return;
    }
    if (!request.is_object())
    {
        result["error"] = "wrong format";
        return;
    }

    const auto mode = request.find("mode");
    const bool begin = mode != request.end() && *mode == "begin";
    const bool end = mode != request.end() && *mode == "end";
    const auto hex = request.find("data");
    const bool hasData = hex != request.end();
    const auto position = request.find("offset");
    const bool hasOffset = position != request.end();
    if ((mode != request.end() && !begin && !end) || (!begin && !end && !hasData) ||
        (hasData && !hex->is_string() && !hex->is_binary()) || (hasOffset && !hasData))
    {
        result["error"] = "wrong format";
        return;
    }

    // Validate the complete request before replacing a session or touching flash.
    if (hasOffset && (!position->is_number_integer() ||
                      (!position->is_number_unsigned() && position->get<int64_t>() < 0)))
    {
        result["error"] = "invalid offset";
        return;
    }
    std::vector<uint8_t> data;
    if (hasData)
    {
        if (hex->is_binary())
        {
            const auto &bin = hex->get_binary();
            if (bin.empty())
            {
                result["error"] = "invalid hex data";
                return;
            }
            data.assign(bin.begin(), bin.end());
        }
        else
        {
            const auto &str = hex->get_ref<const std::string &>();
            if (str.empty() || str.size() % 2 != 0)
            {
                result["error"] = "invalid hex data";
                return;
            }
            data.resize(str.size() / 2);
            for (size_t i = 0; i < data.size(); ++i)
            {
                const int high = hexNibble(str[2 * i]);
                const int low = hexNibble(str[2 * i + 1]);
                if (high < 0 || low < 0)
                {
                    result["error"] = "invalid hex data";
                    return;
                }
                data[i] = static_cast<uint8_t>((high << 4) | low);
            }
        }
    }

    std::lock_guard<std::mutex> guard(mTransferMutex);
    if (mTransfer.state == TransferState::Staged)
    {
        if (mTransfer.compressed)
        {
            result["offset"] = mTransfer.rxOffset;
            result["written"] = mTransfer.offset;
        }
        else
        {
            result["offset"] = mTransfer.offset;
        }
        if (end && !hasData && (mTransfer.compressed == compressed))
            result["mode"] = "end"; // A caller can recover a lost final acknowledgement.
        else
            result["error"] = "firmware already staged";
        return;
    }
    if (!begin && (mTransfer.state == TransferState::Idle ||
                   (mTransfer.compressed != compressed) ||
                   (end && !hasData && mTransfer.state == TransferState::Ready &&
                    (!compressed || mTransfer.rxOffset == 0))))
    {
        result["error"] = "not started";
        return;
    }
    const size_t expectedOffset = begin ? 0 : (compressed ? mTransfer.rxOffset : mTransfer.offset);
    if (hasOffset && position->get<uint64_t>() != expectedOffset)
    {
        result["error"] = "offset mismatch";
        result["offset"] = expectedOffset;
        return;
    }

    if (begin && !hasData)
    {
        if (mTransfer.state == TransferState::Writing)
        {
            writeEvent(true);
            abortLocked();
            writeEvent(false);
        }
        else
        {
            abortLocked();
        }
        if (compressed && !mInflate.begin(CInflateStream::EFormat::Auto))
        {
            result["error"] = mInflate.error();
            return;
        }
        mTransfer.state = TransferState::Ready;
        mTransfer.compressed = compressed;
        result["mode"] = "begin";
        return;
    }

    writeEvent(true);
    if (begin)
    {
        abortLocked();
        if (compressed && !mInflate.begin(CInflateStream::EFormat::Auto))
        {
            result["error"] = mInflate.error();
            writeEvent(false);
            return;
        }
        mTransfer.state = TransferState::Ready;
        mTransfer.compressed = compressed;
    }
    const bool appendOk = !hasData || (compressed
                                           ? appendCompressed(data.data(), data.size(), result)
                                           : append(data.data(), data.size(), result));
    if (appendOk)
    {
        if (end)
        {
            if (compressed)
            {
                bool writeFailed = false;
                const bool done = mInflate.finish([&](const uint8_t *out, size_t outSize) -> bool
                {
                    if (!append(out, outSize, result))
                    {
                        writeFailed = true;
                        return false;
                    }
                    return true;
                });
                if (!done)
                {
                    if (!writeFailed)
                        result["error"] = mInflate.error();
                    abortLocked();
                }
                else if (mTransfer.state != TransferState::Writing)
                {
                    result["error"] = "empty compressed image";
                    abortLocked();
                }
                else
                {
                    finish(result);
                }
            }
            else
            {
                finish(result);
            }
        }
        else
        {
            if (begin)
                result["mode"] = "begin";
            if (compressed)
            {
                result["offset"] = mTransfer.rxOffset;
                result["written"] = mTransfer.offset;
            }
            else
            {
                result["offset"] = mTransfer.offset;
            }
        }
    }
    writeEvent(false);
}

/** @brief Stage an entire firmware image from a preloaded buffer. */
json COTASystem::update(const uint8_t *data, uint32_t size)
{
    if (isTrialBlockingOta())
        return {{"error", "OTA unavailable during firmware trial"}};
    if (data == nullptr || size == 0)
        return {{"error", "empty firmware buffer"}};

    std::lock_guard<std::mutex> guard(mTransferMutex);
    if (mTransfer.state == TransferState::Staged)
        return {{"error", "firmware already staged"}};

    auto result = json::object();
    writeEvent(true);
    abortLocked();
    mTransfer.state = TransferState::Ready;
    const bool compressed = (size >= 2) && CInflateStream::isCompressedHeader(data[0], data[1]);
    mTransfer.compressed = compressed;
    bool ok = false;
    if (compressed)
    {
        if (!mInflate.begin(CInflateStream::EFormat::Auto))
        {
            result["error"] = mInflate.error();
        }
        else if (appendCompressed(data, size, result))
        {
            bool writeFailed = false;
            if (!mInflate.finish([&](const uint8_t *out, size_t outSize) -> bool
            {
                if (!append(out, outSize, result))
                {
                    writeFailed = true;
                    return false;
                }
                return true;
            }))
            {
                if (!writeFailed)
                    result["error"] = mInflate.error();
            }
            else if (mTransfer.state != TransferState::Writing)
            {
                result["error"] = "empty compressed image";
            }
            else
            {
                ok = true;
            }
        }
    }
    else
    {
        ok = append(data, size, result);
    }
    if (!ok)
        abortLocked(); // A failed buffer update never leaves a stream armed.
    else if (finish(result))
        result = {{"ok", "firmware was saved"}};
    writeEvent(false);
    return result;
}
