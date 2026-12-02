#include "CStorageTrial.h"
#include "esp_partition.h"
#include <atomic>

namespace
{
    enum class Guard { Off, Clean, RejectedWrite };
    std::atomic<Guard> guard{Guard::Off};

    bool rejectWrite(const esp_partition_t *partition)
    {
        if (partition == nullptr || partition->type != ESP_PARTITION_TYPE_DATA ||
            (partition->subtype != ESP_PARTITION_SUBTYPE_DATA_NVS &&
             partition->subtype != ESP_PARTITION_SUBTYPE_DATA_LITTLEFS))
            return false;

        // Test the normal writable initialization path, not the SDK's read-only
        // mode (which skips some repairs). Deny and remember every repair below
        // the storage drivers, even when they swallow the returned error.
        auto expected = Guard::Clean;
        if (guard.compare_exchange_strong(expected, Guard::RejectedWrite))
            return true;
        return expected == Guard::RejectedWrite;
    }
}

void CStorageTrial::protect()
{
    auto expected = Guard::Off;
    guard.compare_exchange_strong(expected, Guard::Clean);
}

bool CStorageTrial::clean()
{
    return guard.load() == Guard::Clean;
}

void CStorageTrial::release()
{
    guard.store(Guard::Off);
}

// All shared-storage block updates by the NVS/LittleFS drivers are external
// calls to these symbols in ESP-IDF. The component links with --wrap so neither
// a forgotten read-only flag nor a silent repair can modify flash during trial.
extern "C" esp_err_t __real_esp_partition_write(const esp_partition_t *, size_t, const void *, size_t);
extern "C" esp_err_t __real_esp_partition_write_raw(const esp_partition_t *, size_t, const void *, size_t);
extern "C" esp_err_t __real_esp_partition_erase_range(const esp_partition_t *, size_t, size_t);

extern "C" esp_err_t __wrap_esp_partition_write(const esp_partition_t *part, size_t offset, const void *data, size_t size)
{
    return rejectWrite(part) ? ESP_ERR_NOT_ALLOWED : __real_esp_partition_write(part, offset, data, size);
}

extern "C" esp_err_t __wrap_esp_partition_write_raw(const esp_partition_t *part, size_t offset, const void *data, size_t size)
{
    return rejectWrite(part) ? ESP_ERR_NOT_ALLOWED : __real_esp_partition_write_raw(part, offset, data, size);
}

extern "C" esp_err_t __wrap_esp_partition_erase_range(const esp_partition_t *part, size_t offset, size_t size)
{
    return rejectWrite(part) ? ESP_ERR_NOT_ALLOWED : __real_esp_partition_erase_range(part, offset, size);
}
