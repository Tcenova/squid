/* Host stub, see README.md: messages are type-checked and dropped. */
#pragma once
#include <stdio.h>
#define STUB_LOG(tag, ...) do { (void)(tag); if (0) printf(__VA_ARGS__); } while (0)
#define ESP_LOGE STUB_LOG
#define ESP_LOGW STUB_LOG
#define ESP_LOGI STUB_LOG
