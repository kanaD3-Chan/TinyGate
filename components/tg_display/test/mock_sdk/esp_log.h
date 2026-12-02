#pragma once

void mock_log_error(const char *tag, const char *format, ...);

#define ESP_LOGI(tag, ...) ((void)(tag))
#define ESP_LOGE(tag, ...) mock_log_error(tag, __VA_ARGS__)
