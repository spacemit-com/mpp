/*
 * Copyright (C) 2026 SpacemiT (Beijing) Technology Co. Ltd.
 * MIT license.
 */

#include "mux_rtmp.h"
#include "adapter/rtmp_session.h"
#include "flv-muxer.h"
#include <poll.h>
#include <sys/socket.h>
#include <stdlib.h>

struct _MuxRtmp {
    RtmpSession session;
    flv_muxer_t *mux;
    BOOL hevc;
    BOOL started;
    U64 base;
};

static int send_video(void *param, int type, const void *data, size_t bytes, uint32_t timestamp) {
    MuxRtmp *p = param;
    return rtmp_client_push_video(p->session.client, data, bytes, timestamp);
}

MuxRtmp *MuxRtmp_Create(const CHAR *url, const MuxStreamAttr *attr) {
    if (!url || !attr || (attr->eCodecType != MUX_CODEC_H264 && attr->eCodecType != MUX_CODEC_H265))
        return NULL;
    MuxRtmp *p = calloc(1, sizeof(*p));
    if (!p)
        return NULL;
    p->session.fd = -1;
    p->hevc = attr->eCodecType == MUX_CODEC_H265;
    p->mux = flv_muxer_create(send_video, p);
    if (!p->mux || RtmpSession_Open(&p->session, url, 5000)) {
        MuxRtmp_Destroy(p);
        return NULL;
    }
    return p;
}

S32 MuxRtmp_Write(MuxRtmp *p, const U8 *data, U32 bytes, BOOL key, U64 pts) {
    if (!p || !data || !bytes || bytes > 0xffffff)
        return ERR_MUX_INVALID_ARG;
    struct pollfd pollfd = {.fd = p->session.fd, .events = POLLIN};
    if (poll(&pollfd, 1, 0) > 0 && RtmpSession_Read(&p->session, 1))
        return ERR_MUX_WRITE_FAIL;
    if (!p->started) {
        if (!key)
            return ERR_MUX_NEED_KEYFRAME;
        p->base = pts;
        p->started = MPP_TRUE;
    }
    U32 ms = pts >= p->base ? (pts - p->base) / 1000 : 0;
    int ret = p->hevc ? flv_muxer_hevc(p->mux, data, bytes, ms, ms) : flv_muxer_avc(p->mux, data, bytes, ms, ms);
    return ret ? ERR_MUX_WRITE_FAIL : ERR_MUX_OK;
}

VOID MuxRtmp_Destroy(MuxRtmp *p) {
    if (!p)
        return;
    if (p->mux)
        flv_muxer_destroy(p->mux);
    if (p->session.client) {
        rtmp_client_stop(p->session.client);
        shutdown(p->session.fd, SHUT_WR);
        /* Drain the server's final control messages before closing the socket. */
        for (int i = 0; i < 4; ++i) {
            struct pollfd fd = {.fd = p->session.fd, .events = POLLIN};
            U8 buf[1024];
            if (poll(&fd, 1, 50) <= 0 || recv(fd.fd, buf, sizeof(buf), MSG_DONTWAIT) <= 0)
                break;
        }
    }
    RtmpSession_Close(&p->session);
    free(p);
}
