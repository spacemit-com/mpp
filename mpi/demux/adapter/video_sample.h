/*
 * Copyright (C) 2026 SpacemiT (Beijing) Technology Co. Ltd.
 * MIT license.
 */

#ifndef VIDEO_SAMPLE_H
#define VIDEO_SAMPLE_H

#include <stdio.h>
#include <stdint.h>
#include "demux/demux_type.h"
#include "mpeg4-avc.h"
#include "mpeg4-hevc.h"

#define VIDEO_MAX_SAMPLE_SIZE (64U * 1024 * 1024)

typedef struct _VideoSample {
    DemuxStreamInfo stInfo;
    DemuxPacket stPacket;
    U32 u32Track;
    U32 u32Capacity;
    U32 u32OutputCapacity;
    U8 *pu8Data;
    U8 *pu8Output;
    S32 s32Error;
    BOOL bSelected;
    union {
        struct mpeg4_avc_t avc;
        struct mpeg4_hevc_t hevc;
    } config;
} VideoSample;

VOID VideoSample_ParseSize(DemuxStreamInfo *pstInfo, const U8 *pData, U32 u32Size);
S32 VideoSample_Reserve(U8 **ppData, U32 *pu32Capacity, size_t bytes);
VOID VideoSample_Clear(VideoSample *pSample);
VOID VideoSample_SetTrack(VideoSample *pSample, U32 track, DemuxCodecType codec, int width, int height,
    const void *extra, size_t bytes);
void *VideoSample_Alloc(void *param, uint32_t track, size_t bytes, int64_t pts, int64_t dts, int flags);
S32 VideoSample_Output(VideoSample *pSample, DemuxPacket *pPacket);
FILE *VideoFile_Open(const CHAR *pszPath);
int VideoFile_Read(void *param, void *data, uint64_t bytes);
int VideoFile_Seek(void *param, int64_t offset);
int64_t VideoFile_Tell(void *param);

#endif
