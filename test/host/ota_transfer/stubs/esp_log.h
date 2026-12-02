#pragma once

template <typename... Args>
inline void host_ota_log(const char *, const char *, Args...)
{
}
#define ESP_LOGE(...) host_ota_log(__VA_ARGS__)
#define ESP_LOGI(...) host_ota_log(__VA_ARGS__)
#define ESP_LOGW(...) host_ota_log(__VA_ARGS__)
