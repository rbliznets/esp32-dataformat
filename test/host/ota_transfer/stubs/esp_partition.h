#pragma once

#include <cstddef>
#include <cstdint>

using esp_err_t = int;
constexpr esp_err_t ESP_OK = 0;
constexpr esp_err_t ESP_FAIL = -1;
constexpr esp_err_t ESP_ERR_INVALID_STATE = 0x103;
constexpr esp_err_t ESP_ERR_INVALID_SIZE = 0x104;
constexpr esp_err_t ESP_ERR_NOT_FOUND = 0x105;
constexpr esp_err_t ESP_ERR_NOT_SUPPORTED = 0x106;
constexpr int ESP_PARTITION_TYPE_APP = 0;
constexpr int ESP_PARTITION_TYPE_DATA = 1;
constexpr int ESP_PARTITION_SUBTYPE_APP_FACTORY = 0;
constexpr int ESP_PARTITION_SUBTYPE_APP_OTA_MIN = 0x10;
constexpr int ESP_PARTITION_SUBTYPE_APP_OTA_MAX = 0x20;
constexpr int ESP_PARTITION_SUBTYPE_DATA_OTA = 0;

struct esp_partition_t
{
    uint32_t size;
    const char *label;
    int type = ESP_PARTITION_TYPE_APP;
    int subtype = ESP_PARTITION_SUBTYPE_APP_OTA_MIN;
    uint32_t erase_size = 4096;
};

const esp_partition_t *esp_partition_find_first(int type, int subtype, const char *label);
esp_err_t esp_partition_read_raw(const esp_partition_t *partition, size_t offset, void *dst, size_t size);
