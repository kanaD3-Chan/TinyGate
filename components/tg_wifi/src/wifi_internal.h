#pragma once

#include <stdbool.h>
#include <stddef.h>

static inline size_t wifi_string_length(const char *str, size_t limit)
{
    size_t length = 0;
    while (length < limit && str[length] != '\0') ++length;
    return length;
}

static inline void wifi_clear_secret(void *buffer, size_t size)
{
    volatile unsigned char *bytes = buffer;
    while (size-- != 0) *bytes++ = 0;
}

bool tg_wifi_credentials_writable(void);
