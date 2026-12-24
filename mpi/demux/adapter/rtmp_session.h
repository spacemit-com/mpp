/*
 * Copyright (C) 2026 SpacemiT (Beijing) Technology Co. Ltd.
 * MIT license.
 */

#ifndef RTMP_SESSION_H
#define RTMP_SESSION_H

#include "sys/type.h"
#include "rtmp-client.h"

typedef struct _RtmpSession {
    rtmp_client_t *client;
    S32 fd;
    U32 timeout;
    void *user;
    int (*video)(void *, const void *, size_t, uint32_t);
} RtmpSession;

S32 RtmpSession_Open(RtmpSession *s, const CHAR *url, U32 timeout);
S32 RtmpSession_Read(RtmpSession *s, U32 timeout);
VOID RtmpSession_Close(RtmpSession *s);

#endif
