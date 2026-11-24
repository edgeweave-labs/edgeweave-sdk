#ifndef FAKE_ESP_LOG_H
#define FAKE_ESP_LOG_H
/* Fake esp_log.h: the log line of fbstore_put is not captured, it only has to compile. */
#define ESP_LOGI(tag, fmt, ...) ((void)(tag), (void)sizeof(fmt))
#endif
