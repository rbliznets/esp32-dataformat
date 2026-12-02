#pragma once

#include "esp_ota_ops.h"

using esp_timer_handle_t = void *;
enum esp_timer_dispatch_t { ESP_TIMER_TASK };
struct esp_timer_create_args_t
{
    void (*callback)(void *);
    void *arg;
    esp_timer_dispatch_t dispatch_method;
    const char *name;
    bool skip_unhandled_events;
};

esp_err_t esp_timer_create(const esp_timer_create_args_t *args, esp_timer_handle_t *timer);
esp_err_t esp_timer_start_once(esp_timer_handle_t timer, uint64_t timeout_us);
esp_err_t esp_timer_stop_blocking(esp_timer_handle_t timer, uint32_t ticks);
esp_err_t esp_timer_delete(esp_timer_handle_t timer);
