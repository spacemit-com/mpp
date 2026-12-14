/*
 * Copyright (C) 2026 SpacemiT (Beijing) Technology Co. Ltd.
 * MIT license.
 */

#include "flv_demuxer.h"
#include "flv-reader.h"
#include "flv-demuxer.h"
#include "flv-proto.h"
#include "video_sample.h"
#include "http_client.h"
#include <stdlib.h>
#include <string.h>

#define FLV_MAX_TAG (1U << 24)

struct _FlvDemuxer {
    void *reader;
    HttpClient *http;
    flv_demuxer_t *decoder;
    U8 *tag;
    DemuxPacket packet;
    DemuxStreamInfo info;
    BOOL pending;
};

static int on_frame(void *param, int codec, const void *data, size_t bytes, uint32_t pts, uint32_t dts, int flags) {
    FlvDemuxer *p = param;
    if (codec != FLV_VIDEO_H264 && codec != FLV_VIDEO_H265)
        return 0;
    p->info.eCodecType = codec == FLV_VIDEO_H264 ? DEMUX_CODEC_H264 : DEMUX_CODEC_H265;
    if (!p->info.u32Width)
        VideoSample_ParseSize(&p->info, data, bytes);
    p->packet = (DemuxPacket){
        data, bytes, flags & 1, p->info.eCodecType, (U64)pts * 1000, p->info.u32Width, p->info.u32Height
    };
    p->pending = MPP_TRUE;
    return 0;
}

static S32 fill(FlvDemuxer *p) {
    while (!p->pending) {
        int type;
        uint32_t timestamp;
        size_t len;
        int ret = flv_reader_read(p->reader, &type, &timestamp, &len, p->tag, FLV_MAX_TAG);
        if (ret != 1)
            return ret ? ERR_DEMUX_READ_FAIL : ERR_DEMUX_NO_STREAM;
        if (len && type == FLV_TYPE_VIDEO && flv_demuxer_input(p->decoder, type, p->tag, len, timestamp))
            return ERR_DEMUX_READ_FAIL;
    }
    return ERR_DEMUX_OK;
}

FlvDemuxer *FlvDemuxer_Create(VOID) {
    return calloc(1, sizeof(FlvDemuxer));
}

VOID FlvDemuxer_Close(FlvDemuxer *p) {
    if (!p)
        return;
    if (p->reader)
        flv_reader_destroy(p->reader);
    if (p->decoder)
        flv_demuxer_destroy(p->decoder);
    free(p->tag);
    HttpClient_Close(p->http);
    *p = (FlvDemuxer){0};
}

VOID FlvDemuxer_Destroy(FlvDemuxer *p) {
    FlvDemuxer_Close(p);
    free(p);
}

S32 FlvDemuxer_Open(FlvDemuxer *p, const CHAR *path, U32 timeout) {
    if (!p || !path)
        return ERR_DEMUX_NULL_PTR;
    FlvDemuxer_Close(p);
    if (!strncasecmp(path, "http://", 7)) {
        p->http = HttpClient_Open(path, timeout);
        if (p->http)
            p->reader = flv_reader_create2(HttpClient_Read, p->http);
    } else {
        p->reader = flv_reader_create(!strncmp(path, "file://", 7) ? path + 7 : path);
    }
    if (!p->reader) {
        FlvDemuxer_Close(p);
        return ERR_DEMUX_OPEN_FAIL;
    }
    p->decoder = flv_demuxer_create(on_frame, p);
    p->tag = malloc(FLV_MAX_TAG);
    S32 ret = p->decoder && p->tag ? fill(p) : ERR_DEMUX_NOMEM;
    if (ret)
        FlvDemuxer_Close(p);
    return ret;
}

S32 FlvDemuxer_GetStreamInfo(FlvDemuxer *p, DemuxStreamInfo *info) {
    if (!p || !info)
        return ERR_DEMUX_NULL_PTR;
    if (!p->reader)
        return ERR_DEMUX_NOT_STARTED;
    *info = p->info;
    return ERR_DEMUX_OK;
}

S32 FlvDemuxer_ReadPacket(FlvDemuxer *p, DemuxPacket *pkt) {
    if (!p || !pkt)
        return ERR_DEMUX_NULL_PTR;
    if (!p->reader)
        return ERR_DEMUX_NOT_STARTED;
    S32 ret = fill(p);
    if (!ret) {
        *pkt = p->packet;
        p->pending = MPP_FALSE;
    }
    return ret;
}
