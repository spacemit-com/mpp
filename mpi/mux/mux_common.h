/*
 * Copyright (C) 2026 SpacemiT (Beijing) Technology Co. Ltd.
 * MIT license.
 */

#ifndef MUX_COMMON_H
#define MUX_COMMON_H

#include "log.h"

#define MUX_LOGE(fmt, ...) MPP_LOG(MPP_LOG_ERROR, "mux", fmt, ##__VA_ARGS__)
#define MUX_LOGW(fmt, ...) MPP_LOG(MPP_LOG_WARN, "mux", fmt, ##__VA_ARGS__)
#define MUX_LOGI(fmt, ...) MPP_LOG(MPP_LOG_INFO, "mux", fmt, ##__VA_ARGS__)

#endif
