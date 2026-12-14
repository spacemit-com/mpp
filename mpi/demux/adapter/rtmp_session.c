/*
 * Copyright (C) 2026 SpacemiT (Beijing) Technology Co. Ltd.
 * MIT license.
 */

#include "rtmp_session.h"
#include "rtmp-url.h"
#include "socket_utils.h"
#include <stdio.h>
#include <string.h>
#include <time.h>

static int send_data(void *param, const void *header, size_t len, const void *payload, size_t bytes) {
    RtmpSession *s = param;
    if (len + bytes > INT32_MAX || Socket_SendAll(s->fd, header, len) != (int)len ||
        (bytes && Socket_SendAll(s->fd, payload, bytes) != (int)bytes))
        return -1;
    return (int)(len + bytes);
}

static int ignore_tag(void *param, const void *data, size_t bytes, uint32_t timestamp) {
    return 0;
}

static int receive_video(void *param, const void *data, size_t bytes, uint32_t timestamp) {
    RtmpSession *s = param;
    return s->video ? s->video(s->user, data, bytes, timestamp) : 0;
}

static U64 now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (U64)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

S32 RtmpSession_Read(RtmpSession *s, U32 timeout) {
    U8 buf[8192];
    S32 n = Socket_RecvTimeout(s->fd, buf, sizeof(buf), timeout);
    return n > 0 ? rtmp_client_input(s->client, buf, n) : -1;
}

VOID RtmpSession_Close(RtmpSession *s) {
    if (s->client)
        rtmp_client_destroy(s->client);
    if (s->fd >= 0)
        Socket_Close(s->fd);
    s->fd = -1;
    s->client = NULL;
}

S32 RtmpSession_Open(RtmpSession *s, const CHAR *url, U32 timeout) {
    static const struct rtmp_client_handler_t handlers = {send_data, receive_video, ignore_tag, ignore_tag};
    struct rtmp_url_t addr;
    s->fd = -1;
    if (!url || strncasecmp(url, "rtmp://", 7) || rtmp_url_parse_ex(url, &addr, 1))
        return -1;
    s->timeout = timeout ? timeout : 5000;
    U64 deadline = now_ms() + s->timeout;
    s->fd = Socket_TcpConnect(addr.host, addr.port, s->timeout);
    if (s->fd < 0)
        return -1;
    Socket_SetSendTimeout(s->fd, s->timeout);
    s->client = rtmp_client_create(addr.app, addr.stream, addr.tcurl, s, &handlers);
    if (!s->client || rtmp_client_start(s->client, s->video ? 1 : 0))
        goto fail;
    /* librtmp reports state 4 after the server accepts publish/play. */
    while (rtmp_client_getstate(s->client) != 4) {
        U64 now = now_ms();
        if (now >= deadline || RtmpSession_Read(s, deadline - now))
            goto fail;
    }
    return 0;
fail:
    RtmpSession_Close(s);
    return -1;
}
