#pragma once

void network_log_init(void);

int network_log_printf(const char *format, ...)
    __attribute__((format(printf, 1, 2)));
