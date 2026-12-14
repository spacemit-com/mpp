/*
 * Copyright (C) 2026 SpacemiT (Beijing) Technology Co. Ltd.
 * MIT license.
 */

#include "video_sample.h"
#include "h264-sps.h"
#include "h265-sps.h"
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

FILE *VideoFile_Open(const CHAR *pszPath) {
    if (!strncmp(pszPath, "file://", 7))
        pszPath += 7;

    /* Avoid blocking on a FIFO before checking the opened file. */
    int fd = open(pszPath, O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOCTTY);
    if (fd < 0)
        return NULL;

    struct stat st;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size < 8) {
        close(fd);
        return NULL;
    }
    FILE *file = fdopen(fd, "rb");
    if (!file)
        close(fd);
    return file;
}

int VideoFile_Read(void *param, void *data, uint64_t bytes) {
    return bytes <= SIZE_MAX && fread(data, 1, bytes, param) == bytes ? 0 : -1;
}

int VideoFile_Seek(void *param, int64_t offset) {
    return fseeko(param, offset, offset < 0 ? SEEK_END : SEEK_SET);
}

int64_t VideoFile_Tell(void *param) {
    return ftello(param);
}

S32 VideoSample_Reserve(U8 **ppData, U32 *pu32Capacity, size_t bytes) {
    if (bytes > VIDEO_MAX_SAMPLE_SIZE)
        return ERR_DEMUX_UNSUPPORTED;
    if (*pu32Capacity >= bytes)
        return ERR_DEMUX_OK;
    U32 capacity = 512 * 1024;
    while (capacity < bytes)
        capacity *= 2;
    U8 *data = realloc(*ppData, capacity);
    if (!data)
        return ERR_DEMUX_NOMEM;
    *ppData = data;
    *pu32Capacity = capacity;
    return ERR_DEMUX_OK;
}

VOID VideoSample_Clear(VideoSample *pSample) {
    free(pSample->pu8Data);
    free(pSample->pu8Output);
    memset(pSample, 0, sizeof(*pSample));
}

VOID VideoSample_SetTrack(VideoSample *pSample, U32 track, DemuxCodecType codec, int width, int height,
    const void *extra, size_t bytes) {
    if (pSample->bSelected || width <= 0 || height <= 0)
        return;
    if (codec == DEMUX_CODEC_H264 && (!extra || bytes < 7 ||
        mpeg4_avc_decoder_configuration_record_load(extra, bytes, &pSample->config.avc) <= 0))
        return;
    if (codec == DEMUX_CODEC_H265 && (!extra || bytes < 23 ||
        mpeg4_hevc_decoder_configuration_record_load(extra, bytes, &pSample->config.hevc) <= 0))
        return;
    pSample->stInfo = (DemuxStreamInfo){codec, width, height, 0};
    pSample->u32Track = track;
    pSample->bSelected = MPP_TRUE;
}

/* Both read2 callbacks run before the library fills the buffer. Keep the previous
 * allocation on failure so the same sample can be retried. */
void *VideoSample_Alloc(void *param, uint32_t track, size_t bytes, int64_t pts, int64_t dts, int flags) {
    VideoSample *p = param;
    p->s32Error = VideoSample_Reserve(&p->pu8Data, &p->u32Capacity, bytes ? bytes : 1);
    if (p->s32Error)
        return NULL;
    p->stPacket = (DemuxPacket){
        .pu8Data = p->pu8Data, .u32Size = track == p->u32Track ? (U32)bytes : 0,
        .eCodecType = p->stInfo.eCodecType, .bKeyFrame = (flags & 1) != 0,
        .u64PTS = pts > 0 ? (U64)pts : 0,
        .u32Width = p->stInfo.u32Width, .u32Height = p->stInfo.u32Height,
    };
    return p->pu8Data;
}

S32 VideoSample_Output(VideoSample *p, DemuxPacket *pPacket) {
    DemuxPacket pkt = p->stPacket;
    if (pkt.eCodecType == DEMUX_CODEC_MJPEG) {
        if (pkt.u32Size < 2 || pkt.pu8Data[0] != 0xff || pkt.pu8Data[1] != 0xd8)
            return ERR_DEMUX_UNSUPPORTED;
        pkt.bKeyFrame = MPP_TRUE;
    } else {
        size_t capacity = (size_t)pkt.u32Size + 16384;
        if (capacity > VIDEO_MAX_SAMPLE_SIZE)
            capacity = VIDEO_MAX_SAMPLE_SIZE;
        S32 ret = VideoSample_Reserve(&p->pu8Output, &p->u32OutputCapacity, capacity);
        if (ret)
            return ret;
        int len = pkt.eCodecType == DEMUX_CODEC_H264 ?
            h264_mp4toannexb(&p->config.avc, pkt.pu8Data, pkt.u32Size, p->pu8Output, p->u32OutputCapacity) :
            h265_mp4toannexb(&p->config.hevc, pkt.pu8Data, pkt.u32Size, p->pu8Output, p->u32OutputCapacity);
        if (len <= 0)
            return ERR_DEMUX_READ_FAIL;
        pkt.pu8Data = p->pu8Output;
        pkt.u32Size = len;
    }
    *pPacket = pkt;
    return ERR_DEMUX_OK;
}

static void parse_sps(void *param, const uint8_t *nalu, size_t bytes) {
    DemuxStreamInfo *info = param;
    int x, y, width, height;
    if (bytes < 3)
        return;
    if (info->eCodecType == DEMUX_CODEC_H264 && (nalu[0] & 31) == 7) {
        struct h264_sps_t sps = {0};
        if (h264_sps_parse(nalu, bytes, &sps) < 0 || h264_display_rect(&sps, &x, &y, &width, &height) < 0)
            return;
    } else if (info->eCodecType == DEMUX_CODEC_H265 && ((nalu[0] >> 1) & 63) == 33) {
        struct h265_sps_t sps = {0};
        if (h265_sps_parse(nalu, bytes, &sps) < 0 || h265_display_rect(&sps, &x, &y, &width, &height) < 0)
            return;
    } else {
        return;
    }
    if (width > 0 && height > 0) {
        info->u32Width = width;
        info->u32Height = height;
    }
}

VOID VideoSample_ParseSize(DemuxStreamInfo *info, const U8 *data, U32 size) {
    if (data && size)
        mpeg4_h264_annexb_nalu(data, size, parse_sps, info);
}
