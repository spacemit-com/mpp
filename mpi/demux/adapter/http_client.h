/*
 * Copyright (C) 2026 SpacemiT (Beijing) Technology Co. Ltd.
 * MIT license.
 */

#ifndef HTTP_CLIENT_H
#define HTTP_CLIENT_H

#include "sys/type.h"

typedef struct _HttpClient HttpClient;

HttpClient *HttpClient_Open(const CHAR *url, U32 timeout);
int HttpClient_Read(void *param, void *data, int bytes);
void HttpClient_Close(HttpClient *client);

#endif
