#ifndef FAKE_FREERTOS_TASK_H
#define FAKE_FREERTOS_TASK_H
#include "FreeRTOS.h"
/* Fake vTaskDelay: only counts the calls (fake_yields); fbstore yields once after every sector it wrote. */
void vTaskDelay(TickType_t ticks);
#endif
