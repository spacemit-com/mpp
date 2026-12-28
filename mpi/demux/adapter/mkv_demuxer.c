/*
 * Copyright (C) 2026 SpacemiT (Beijing) Technology Co. Ltd.
 * MIT license.
 */

#include "mkv_demuxer.h"
#include "video_sample.h"
#include "mkv-reader.h"
#include "mkv-format.h"
#include <stdlib.h>
#include <string.h>

struct _MkvDemuxer {
    FILE *pFile;
    mkv_reader_t *pReader;
    VideoSample stSample;
};

static void on_video(void *param, uint32_t track, enum mkv_codec_t object, int width, int height,
    const void *extra, size_t bytes) {
    DemuxCodecType codec;
    switch (object) {
    case MKV_CODEC_VIDEO_H264:
        codec = DEMUX_CODEC_H264;
        break;
    case MKV_CODEC_VIDEO_H265:
        codec = DEMUX_CODEC_H265;
        break;
    case MKV_CODEC_VIDEO_VCM:
        if (bytes < 20 || memcmp((const U8 *)extra + 16, "MJPG", 4))
            return;
        /* fall through */
    case MKV_CODEC_VIDEO_MJPEG:
        codec = DEMUX_CODEC_MJPEG;
        break;
    default:
        return;
    }
    VideoSample_SetTrack(param, track, codec, width, height, extra, bytes);
}

static void *alloc_sample(void *param, uint32_t track, size_t bytes, int64_t pts, int64_t dts, int flags) {
    return VideoSample_Alloc(param, track, bytes, pts * 1000, dts * 1000, flags & MKV_FLAGS_KEYFRAME ? 1 : 0);
}

MkvDemuxer *MkvDemuxer_Create(VOID) {
    return calloc(1, sizeof(MkvDemuxer));
}

VOID MkvDemuxer_Close(MkvDemuxer *pDemux) {
    if (!pDemux)
        return;
    if (pDemux->pReader)
        mkv_reader_destroy(pDemux->pReader);
    if (pDemux->pFile)
        fclose(pDemux->pFile);
    VideoSample_Clear(&pDemux->stSample);
    pDemux->pFile = NULL;
    pDemux->pReader = NULL;
}

VOID MkvDemuxer_Destroy(MkvDemuxer *pDemux) {
    MkvDemuxer_Close(pDemux);
    free(pDemux);
}

S32 MkvDemuxer_Open(MkvDemuxer *pDemux, const CHAR *pszPath, U32 u32TimeoutMs) {
    static const struct mkv_buffer_t io = {VideoFile_Read, NULL, VideoFile_Seek, VideoFile_Tell};
    struct mkv_reader_trackinfo_t callbacks = {.onvideo = on_video};
    if (!pDemux || !pszPath)
        return ERR_DEMUX_NULL_PTR;
    MkvDemuxer_Close(pDemux);
    pDemux->pFile = VideoFile_Open(pszPath);
    if (!pDemux->pFile)
        return ERR_DEMUX_OPEN_FAIL;
    pDemux->pReader = mkv_reader_create(&io, pDemux->pFile);
    if (!pDemux->pReader) {
        MkvDemuxer_Close(pDemux);
        return ERR_DEMUX_OPEN_FAIL;
    }
    if (mkv_reader_getinfo(pDemux->pReader, &callbacks, &pDemux->stSample) || !pDemux->stSample.bSelected) {
        MkvDemuxer_Close(pDemux);
        return ERR_DEMUX_UNSUPPORTED;
    }
    pDemux->stSample.stInfo.u32Fps = mkv_reader_fps(pDemux->pReader, pDemux->stSample.u32Track);
    return ERR_DEMUX_OK;
}

S32 MkvDemuxer_GetStreamInfo(MkvDemuxer *pDemux, DemuxStreamInfo *pstInfo) {
    if (!pDemux || !pstInfo)
        return ERR_DEMUX_NULL_PTR;
    if (!pDemux->pReader)
        return ERR_DEMUX_NOT_STARTED;
    *pstInfo = pDemux->stSample.stInfo;
    return ERR_DEMUX_OK;
}

S32 MkvDemuxer_ReadPacket(MkvDemuxer *pDemux, DemuxPacket *pstPkt) {
    if (!pDemux || !pstPkt)
        return ERR_DEMUX_NULL_PTR;
    if (!pDemux->pReader)
        return ERR_DEMUX_NOT_STARTED;
    VideoSample *sample = &pDemux->stSample;
    do {
        sample->s32Error = 0;
        int ret = mkv_reader_read2(pDemux->pReader, alloc_sample, sample);
        if (sample->s32Error)
            return sample->s32Error;
        if (ret <= 0)
            return ret ? ERR_DEMUX_READ_FAIL : ERR_DEMUX_NO_STREAM;
    } while (!sample->stPacket.u32Size);
    return VideoSample_Output(sample, pstPkt);
}

S32 MkvDemuxer_Seek(MkvDemuxer *pDemux, S64 s64PtsUs) {
    if (!pDemux)
        return ERR_DEMUX_NULL_PTR;
    if (!pDemux->pReader)
        return ERR_DEMUX_NOT_STARTED;
    int64_t ms = s64PtsUs > 0 ? s64PtsUs / 1000 : 0;
    return mkv_reader_seek(pDemux->pReader, &ms) ? ERR_DEMUX_READ_FAIL : ERR_DEMUX_OK;
}

S64 MkvDemuxer_GetDuration(MkvDemuxer *pDemux) {
    return pDemux && pDemux->pReader ? (S64)mkv_reader_getduration(pDemux->pReader) * 1000 : 0;
}
