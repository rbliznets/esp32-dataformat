#pragma once
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <sys/stat.h>

#ifndef S_ISDIR
#define S_ISDIR(mode) (((mode) & _S_IFMT) == _S_IFDIR)
#endif

using esp_err_t = int;
constexpr int ESP_OK = 0;
constexpr int ESP_FAIL = -1;
constexpr int ESP_ERR_NVS_PART_NOT_FOUND = 0x110f;
constexpr int ESP_ERR_NVS_INVALID_STATE = 0x110b;
constexpr int ESP_ERR_NVS_NO_FREE_PAGES = 0x110d;
constexpr int ESP_ERR_NVS_NEW_VERSION_FOUND = 0x1110;
constexpr int ESP_ERR_INVALID_SIZE = 0x104;
constexpr int ESP_ERR_NOT_SUPPORTED = 0x106;
constexpr int ESP_ERR_NOT_ALLOWED = 0x10d;
#define ESP_ERROR_CHECK(expr) do { if ((expr) != ESP_OK) std::abort(); } while (false)
#define CONFIG_DATAFORMAT_DEFAULT_DATA_SIZE 1024
#define ESP_LOGE(...) ((void)0)
#define ESP_LOGI(...) ((void)0)
#define ESP_LOGW(...) ((void)0)
inline const char *esp_err_to_name(esp_err_t) { return "mock error"; }
inline void esp_restart() { std::abort(); }
inline void vTaskDelay(int) {}
constexpr int ESP_PARTITION_TYPE_DATA = 1;
constexpr int ESP_PARTITION_SUBTYPE_DATA_OTA = 0;
constexpr int ESP_PARTITION_SUBTYPE_DATA_NVS = 2;
constexpr int ESP_PARTITION_SUBTYPE_DATA_LITTLEFS = 0x83;
struct esp_partition_t {
    uint32_t size;
    bool encrypted = false;
    bool readonly = false;
    int type = ESP_PARTITION_TYPE_DATA;
    int subtype = ESP_PARTITION_SUBTYPE_DATA_NVS;
};
const esp_partition_t *esp_partition_find_first(int, int, const char *);
esp_err_t esp_partition_read_raw(const esp_partition_t *, size_t, void *, size_t);
uint32_t esp_rom_crc32_le(uint32_t, const uint8_t *, uint32_t);
struct esp_vfs_littlefs_conf_t {
    const char *base_path;
    const char *partition_label;
    const esp_partition_t *partition;
    bool format_if_mount_failed, read_only, dont_mount, grow_on_mount;
};
esp_err_t esp_vfs_littlefs_register(const esp_vfs_littlefs_conf_t *);
esp_err_t esp_vfs_littlefs_unregister(const char *);
esp_err_t esp_littlefs_info(const char *, size_t *, size_t *);
esp_err_t esp_littlefs_format(const char *);
constexpr unsigned char DT_DIR = 4;
constexpr unsigned char DT_REG = 8;
struct dirent { char d_name[128]; unsigned char d_type; };
struct DIR {};
DIR *opendir(const char *);
dirent *readdir(DIR *);
inline void closedir(DIR *) {}
inline int rmdir(const char *) { std::abort(); }
inline int truncate(const char *, int) { std::abort(); }
using nvs_handle_t = int;
using nvs_open_mode_t = int;
struct nvs_stats_t { size_t used_entries, free_entries; };
constexpr int NVS_READONLY = 0;
constexpr int NVS_READWRITE = 1;
esp_err_t nvs_flash_init();
esp_err_t nvs_flash_init_partition(const char *);
esp_err_t nvs_flash_erase();
esp_err_t nvs_flash_erase_partition(const char *);
esp_err_t nvs_flash_deinit();
esp_err_t nvs_flash_deinit_partition(const char *);
esp_err_t nvs_open(const char *, int, nvs_handle_t *);
esp_err_t nvs_open_from_partition(const char *, const char *, nvs_open_mode_t, nvs_handle_t *);
inline void nvs_close(nvs_handle_t) {}
inline esp_err_t nvs_commit(nvs_handle_t) { return ESP_OK; }
inline esp_err_t nvs_get_stats(const char *, nvs_stats_t *) { return ESP_FAIL; }
#define MOCK_NVS(type) \
    inline esp_err_t nvs_set_##type(nvs_handle_t, const char *, type##_t) { return ESP_OK; } \
    inline esp_err_t nvs_get_##type(nvs_handle_t, const char *, type##_t *) { return ESP_FAIL; }
using u8_t = uint8_t;
using u16_t = uint16_t;
using u32_t = uint32_t;
using u64_t = uint64_t;
using i8_t = int8_t;
using i16_t = int16_t;
using i32_t = int32_t;
using i64_t = int64_t;
MOCK_NVS(u8)
MOCK_NVS(u16)
MOCK_NVS(u32)
MOCK_NVS(u64)
MOCK_NVS(i8)
MOCK_NVS(i16)
MOCK_NVS(i32)
MOCK_NVS(i64)
inline esp_err_t nvs_set_str(nvs_handle_t, const char *, const char *) { return ESP_OK; }
inline esp_err_t nvs_get_str(nvs_handle_t, const char *, char *, size_t *) { return ESP_FAIL; }
inline esp_err_t nvs_set_blob(nvs_handle_t, const char *, const void *, size_t) { return ESP_OK; }
inline esp_err_t nvs_get_blob(nvs_handle_t, const char *, void *, size_t *) { return ESP_FAIL; }
