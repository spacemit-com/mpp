/*
 * Copyright (C) 2026 SpacemiT (Beijing) Technology Co. Ltd.
 * MIT license.
 */

#include "rtmp_client.h"
#include "rtmp_session.h"
#include "flv-demuxer.h"
#include "flv-proto.h"
#include "video_sample.h"
#include <stdlib.h>
#include <string.h>

typedef struct _Frame {
    struct _Frame *next;
    DemuxPacket packet;
    U8 data[];
} Frame;

struct _RtmpClient {
    RtmpSession session;
    flv_demuxer_t *decoder;
    DemuxStreamInfo info;
    Frame *head;
    Frame *tail;
    Frame *current;
    size_t queued;
};

static int on_frame(void *param, int codec, const void *data, size_t bytes, uint32_t pts, uint32_t dts, int flags) {
    RtmpClient *p = param;
    if (codec != FLV_VIDEO_H264 && codec != FLV_VIDEO_H265)
        return 0;
    if (bytes > 16 * 1024 * 1024 - p->queued || !bytes)
        return -1;
    Frame *f = malloc(sizeof(*f) + bytes);
    if (!f)
        return -1;
    p->info.eCodecType = codec == FLV_VIDEO_H264 ? DEMUX_CODEC_H264 : DEMUX_CODEC_H265;
    if (!p->info.u32Width)
        VideoSample_ParseSize(&p->info, data, bytes);
    memcpy(f->data, data, bytes);
    f->packet = (DemuxPacket){
        f->data, bytes, flags & 1, p->info.eCodecType, (U64)pts * 1000, p->info.u32Width, p->info.u32Height
    };
    f->next = NULL;
    if (p->tail)
        p->tail->next = f;
    else
        p->head = f;
    p->tail = f;
    p->queued += bytes;
    return 0;
}

static int receive_tag(void *param, const void *data, size_t bytes, uint32_t timestamp) {
    RtmpClient *p = param;
    return flv_demuxer_input(p->decoder, FLV_TYPE_VIDEO, data, bytes, timestamp);
}

RtmpClient *RtmpClient_Create(VOID) {
    RtmpClient *p = calloc(1, sizeof(*p));
    if (p)
        p->session.fd = -1;
    return p;
}

VOID RtmpClient_Disconnect(RtmpClient *p) {
    if (!p)
        return;
    RtmpSession_Close(&p->session);
    if (p->decoder)
        flv_demuxer_destroy(p->decoder);
    free(p->current);
    while (p->head) {
        Frame *f = p->head;
        p->head = f->next;
        free(f);
    }
    *p = (RtmpClient){.session.fd = -1};
}

VOID RtmpClient_Destroy(RtmpClient *p) {
    RtmpClient_Disconnect(p);
    free(p);
}

S32 RtmpClient_Connect(RtmpClient *p, const CHAR *url, U32 timeout) {
    if (!p || !url)
        return ERR_DEMUX_NULL_PTR;
    RtmpClient_Disconnect(p);
    p->session.user = p;
    p->session.video = receive_tag;
    p->decoder = flv_demuxer_create(on_frame, p);
    if (!p->decoder)
        return ERR_DEMUX_NOMEM;
    if (RtmpSession_Open(&p->session, url, timeout)) {
        RtmpClient_Disconnect(p);
        return ERR_DEMUX_OPEN_FAIL;
    }
    return ERR_DEMUX_OK;
}

BOOL RtmpClient_IsConnected(RtmpClient *p) {
    return p && p->session.client && rtmp_client_getstate(p->session.client) == 4;
}

S32 RtmpClient_GetStreamInfo(RtmpClient *p, DemuxStreamInfo *info) {
    if (!p || !info)
        return ERR_DEMUX_NULL_PTR;
    *info = p->info;
    return ERR_DEMUX_OK;
}

S32 RtmpClient_ReadPacket(RtmpClient *p, DemuxPacket *pkt) {
    if (!p || !pkt)
        return ERR_DEMUX_NULL_PTR;
    while (!p->head) {
        if (!RtmpClient_IsConnected(p) || RtmpSession_Read(&p->session, p->session.timeout))
            return ERR_DEMUX_READ_FAIL;
    }
    free(p->current);
    p->current = p->head;
    p->head = p->head->next;
    if (!p->head)
        p->tail = NULL;
    *pkt = p->current->packet;
    p->queued -= pkt->u32Size;
    return ERR_DEMUX_OK;
}
