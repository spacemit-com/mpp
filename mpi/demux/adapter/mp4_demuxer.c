/*
 * Copyright (C) 2026 SpacemiT (Beijing) Technology Co. Ltd.
 * MIT license.
 */

#include "mp4_demuxer.h"
#include "video_sample.h"
#include "mov-reader.h"
#include "mov-format.h"
#include <stdlib.h>
#include <string.h>

struct _Mp4Demuxer {
    FILE *pFile;
    mov_reader_t *pReader;
    VideoSample stSample;
    const U8 *pu8Config; /* Owned by the reader's sample description. */
    U32 u32ConfigSize;
    BOOL bPending;
};

static void on_video(void *param, uint32_t track, uint8_t object, int width, int height,
    const void *extra, size_t bytes) {
    DemuxCodecType codec;
    switch (object) {
    case MOV_OBJECT_H264:
        codec = DEMUX_CODEC_H264;
        break;
    case MOV_OBJECT_H265:
        codec = DEMUX_CODEC_H265;
        break;
    case MOV_OBJECT_MP4V:
        if (bytes > VIDEO_MAX_SAMPLE_SIZE || (bytes && !extra))
            return;
        codec = DEMUX_CODEC_MPEG4;
        break;
    case MOV_OBJECT_JPEG:
        codec = DEMUX_CODEC_MJPEG;
        break;
    default:
        return;
    }
    Mp4Demuxer *p = param;
    if (p->stSample.bSelected)
        return;
    VideoSample_SetTrack(&p->stSample, track, codec, width, height, extra, bytes);
    if (p->stSample.bSelected && codec == DEMUX_CODEC_MPEG4) {
        p->pu8Config = extra;
        p->u32ConfigSize = (U32)bytes;
    }
}

Mp4Demuxer *Mp4Demuxer_Create(VOID) {
    return calloc(1, sizeof(Mp4Demuxer));
}

VOID Mp4Demuxer_Close(Mp4Demuxer *pDemux) {
    if (!pDemux)
        return;
    if (pDemux->pReader)
        mov_reader_destroy(pDemux->pReader);
    if (pDemux->pFile)
        fclose(pDemux->pFile);
    VideoSample_Clear(&pDemux->stSample);
    *pDemux = (Mp4Demuxer){0};
}

VOID Mp4Demuxer_Destroy(Mp4Demuxer *pDemux) {
    Mp4Demuxer_Close(pDemux);
    free(pDemux);
}

static S32 mp4_read_sample(Mp4Demuxer *pDemux) {
    VideoSample *sample = &pDemux->stSample;
    do {
        sample->s32Error = 0;
        int ret = mov_reader_read2(pDemux->pReader, VideoSample_Alloc, sample);
        if (sample->s32Error)
            return sample->s32Error;
        if (ret <= 0)
            return ret ? ERR_DEMUX_READ_FAIL : ERR_DEMUX_NO_STREAM;
    } while (!sample->stPacket.u32Size);
    return ERR_DEMUX_OK;
}

S32 Mp4Demuxer_Open(Mp4Demuxer *pDemux, const CHAR *pszPath) {
    static const struct mov_buffer_t io = {VideoFile_Read, NULL, VideoFile_Seek, VideoFile_Tell};
    struct mov_reader_trackinfo_t callbacks = {.onvideo = on_video};
    if (!pDemux || !pszPath)
        return ERR_DEMUX_NULL_PTR;
    Mp4Demuxer_Close(pDemux);
    pDemux->pFile = VideoFile_Open(pszPath);
    if (!pDemux->pFile)
        return ERR_DEMUX_OPEN_FAIL;
    pDemux->pReader = mov_reader_create(&io, pDemux->pFile);
    if (!pDemux->pReader) {
        Mp4Demuxer_Close(pDemux);
        return ERR_DEMUX_OPEN_FAIL;
    }
    if (mov_reader_getinfo(pDemux->pReader, &callbacks, pDemux) || !pDemux->stSample.bSelected) {
        Mp4Demuxer_Close(pDemux);
        return ERR_DEMUX_UNSUPPORTED;
    }
    if (pDemux->stSample.stInfo.eCodecType == DEMUX_CODEC_MPEG4) {
        S32 ret = mp4_read_sample(pDemux);
        if (ret) {
            Mp4Demuxer_Close(pDemux);
            return ret;
        }
        /* Some cameras store JPEG under mp4v. Inspect the first sample
         * before publishing stream info and keep it for the first read. */
        DemuxPacket *pkt = &pDemux->stSample.stPacket;
        if (pkt->u32Size >= 2 && pkt->pu8Data[0] == 0xff && pkt->pu8Data[1] == 0xd8)
            pDemux->stSample.stInfo.eCodecType = pkt->eCodecType = DEMUX_CODEC_MJPEG;
        pDemux->bPending = MPP_TRUE;
    }
    pDemux->stSample.stInfo.u32Fps = mov_reader_fps(pDemux->pReader, pDemux->stSample.u32Track);
    return ERR_DEMUX_OK;
}

S32 Mp4Demuxer_GetStreamInfo(Mp4Demuxer *pDemux, DemuxStreamInfo *pstInfo) {
    if (!pDemux || !pstInfo)
        return ERR_DEMUX_NULL_PTR;
    if (!pDemux->pReader)
        return ERR_DEMUX_NOT_STARTED;
    *pstInfo = pDemux->stSample.stInfo;
    return ERR_DEMUX_OK;
}

S32 Mp4Demuxer_ReadPacket(Mp4Demuxer *pDemux, DemuxPacket *pstPkt) {
    if (!pDemux || !pstPkt)
        return ERR_DEMUX_NULL_PTR;
    if (!pDemux->pReader)
        return ERR_DEMUX_NOT_STARTED;
    VideoSample *sample = &pDemux->stSample;
    if (!pDemux->bPending) {
        S32 ret = mp4_read_sample(pDemux);
        if (ret)
            return ret;
    }
    if (sample->stInfo.eCodecType != DEMUX_CODEC_MPEG4) {
        pDemux->bPending = MPP_FALSE;
        return VideoSample_Output(sample, pstPkt);
    }

    DemuxPacket pkt = sample->stPacket;
    /* An elementary stream needs the VOL from esds after open or seek. */
    U32 prefix = pDemux->u32ConfigSize;
    if (prefix && (pDemux->bPending || pkt.bKeyFrame)) {
        if (pkt.u32Size > VIDEO_MAX_SAMPLE_SIZE - prefix)
            return ERR_DEMUX_UNSUPPORTED;
        S32 ret = VideoSample_Reserve(&sample->pu8Output, &sample->u32OutputCapacity, prefix + pkt.u32Size);
        if (ret)
            return ret;
        memcpy(sample->pu8Output, pDemux->pu8Config, prefix);
        memcpy(sample->pu8Output + prefix, pkt.pu8Data, pkt.u32Size);
        pkt.pu8Data = sample->pu8Output;
        pkt.u32Size += prefix;
    }
    pDemux->bPending = MPP_FALSE;
    *pstPkt = pkt;
    return ERR_DEMUX_OK;
}

S32 Mp4Demuxer_Seek(Mp4Demuxer *pDemux, S64 s64PtsUs) {
    if (!pDemux)
        return ERR_DEMUX_NULL_PTR;
    if (!pDemux->pReader)
        return ERR_DEMUX_NOT_STARTED;
    int64_t ms = s64PtsUs > 0 ? s64PtsUs / 1000 : 0;
    if (mov_reader_seek(pDemux->pReader, &ms))
        return ERR_DEMUX_READ_FAIL;
    pDemux->bPending = MPP_FALSE;
    return ERR_DEMUX_OK;
}

S64 Mp4Demuxer_GetDuration(Mp4Demuxer *pDemux) {
    return pDemux && pDemux->pReader ? (S64)mov_reader_getduration(pDemux->pReader) * 1000 : 0;
}
