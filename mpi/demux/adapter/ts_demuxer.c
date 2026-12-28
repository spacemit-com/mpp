/*
 * Copyright (C) 2026 SpacemiT (Beijing) Technology Co. Ltd.
 * MIT license.
 */

#include "ts_demuxer.h"
#include "video_sample.h"
#include "mpeg-ts.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TS_PACKET_SIZE 188
#define M2TS_PACKET_SIZE 192
#define TS_SYNC_BYTE 0x47
#define TS_QUEUE_LIMIT (16U * 1024 * 1024)

typedef struct _TsFrame {
    struct _TsFrame *pNext;
    DemuxPacket stPacket;
    U8 au8Data[];
} TsFrame;

struct _TsDemuxer {
    FILE *pFile;
    struct ts_demuxer_t *pTs;
    DemuxStreamInfo stInfo;
    S32 s32Pid;
    S32 s32Error;
    BOOL bFlushed;
    U8 au8Input[3 * M2TS_PACKET_SIZE];
    U32 u32PacketSize;
    U32 u32Used;
    BOOL bResync;
    TsFrame *pHead;
    TsFrame *pTail;
    TsFrame *pCurrent;
    size_t queuedBytes;
};


static int ts_on_packet(void *param, int program, int stream, int codec, int flags, int64_t pts, int64_t dts,
                        const void *data, size_t bytes) {
    TsDemuxer *pDemux = param;
    if (codec != PSI_STREAM_H264 && codec != PSI_STREAM_H265)
        return 0;
    if (pDemux->s32Pid && stream != pDemux->s32Pid)
        return 0;
    if (pts < 0)
        pts = dts;
    if (pts < 0 || !bytes || bytes > TS_QUEUE_LIMIT - sizeof(TsFrame) ||
        pDemux->queuedBytes > TS_QUEUE_LIMIT - sizeof(TsFrame) - bytes) {
        pDemux->s32Error = ERR_DEMUX_READ_FAIL;
        return -1;
    }

    /* libmpeg reuses its payload immediately after the callback, including during flush. */
    TsFrame *pFrame = malloc(sizeof(*pFrame) + bytes);
    if (!pFrame) {
        pDemux->s32Error = ERR_DEMUX_NOMEM;
        return -1;
    }
    pDemux->s32Pid = stream;
    DemuxStreamInfo *pstInfo = &pDemux->stInfo;
    pstInfo->eCodecType = codec == PSI_STREAM_H264 ? DEMUX_CODEC_H264 : DEMUX_CODEC_H265;
    if (!pstInfo->u32Width || !pstInfo->u32Height)
        VideoSample_ParseSize(pstInfo, data, bytes);
    memcpy(pFrame->au8Data, data, bytes);
    pFrame->stPacket = (DemuxPacket){
        .pu8Data = pFrame->au8Data,
        .u32Size = (U32)bytes,
        .bKeyFrame = (flags & MPEG_FLAG_IDR_FRAME) != 0,
        .eCodecType = pstInfo->eCodecType,
        .u64PTS = (U64)pts * 100 / 9,
        .u32Width = pstInfo->u32Width,
        .u32Height = pstInfo->u32Height,
    };
    pFrame->pNext = NULL;
    if (pDemux->pTail)
        pDemux->pTail->pNext = pFrame;
    else
        pDemux->pHead = pFrame;
    pDemux->pTail = pFrame;
    pDemux->queuedBytes += sizeof(*pFrame) + bytes;
    return 0;
}

static VOID ts_clear(TsDemuxer *pDemux) {
    if (pDemux->pTs)
        ts_demuxer_destroy(pDemux->pTs);
    free(pDemux->pCurrent);
    while (pDemux->pHead) {
        TsFrame *pFrame = pDemux->pHead;
        pDemux->pHead = pFrame->pNext;
        free(pFrame);
    }
    *pDemux = (TsDemuxer){.pFile = pDemux->pFile};
}

static S32 ts_init(TsDemuxer *pDemux) {
    pDemux->pTs = ts_demuxer_create(ts_on_packet, pDemux);
    if (!pDemux->pTs) {
        pDemux->s32Error = ERR_DEMUX_NOMEM;
        return pDemux->s32Error;
    }
    pDemux->stInfo.eCodecType = DEMUX_CODEC_UNKNOWN;
    pDemux->stInfo.u32Fps = 25;
    return ERR_DEMUX_OK;
}

TsDemuxer *TsDemuxer_Create(VOID) {
    return calloc(1, sizeof(TsDemuxer));
}

VOID TsDemuxer_Close(TsDemuxer *pDemux) {
    if (!pDemux)
        return;
    ts_clear(pDemux);
    if (pDemux->pFile)
        fclose(pDemux->pFile);
    pDemux->pFile = NULL;
}

VOID TsDemuxer_Destroy(TsDemuxer *pDemux) {
    TsDemuxer_Close(pDemux);
    free(pDemux);
}

/* Keep a partial packet across calls. After sync loss confirm alignment at the next packet. */
static S32 ts_input(TsDemuxer *pDemux, const U8 *pData, U32 u32Len, BOOL bEnd) {
    U8 *buf = pDemux->au8Input;
    U32 used = pDemux->u32Used;
    while (u32Len || used >= TS_PACKET_SIZE) {
        U32 take = sizeof(pDemux->au8Input) - used;
        if (take > u32Len)
            take = u32Len;
        if (take) {
            memcpy(buf + used, pData, take);
            used += take;
            pData += take;
            u32Len -= take;
        }
        if (!pDemux->u32PacketSize) {
            /* M2TS has a four-byte arrival timestamp before every TS packet.
             * Probe without seeking so split input and file reads agree. */
            if (used < 2 * M2TS_PACKET_SIZE + 5 && !bEnd)
                break;
            BOOL ts = used > 2 * TS_PACKET_SIZE && buf[0] == TS_SYNC_BYTE &&
                        buf[TS_PACKET_SIZE] == TS_SYNC_BYTE && buf[2 * TS_PACKET_SIZE] == TS_SYNC_BYTE;
            BOOL m2ts = used > 2 * M2TS_PACKET_SIZE + 4 && buf[4] == TS_SYNC_BYTE &&
                        buf[M2TS_PACKET_SIZE + 4] == TS_SYNC_BYTE && buf[2 * M2TS_PACKET_SIZE + 4] == TS_SYNC_BYTE;
            pDemux->u32PacketSize = m2ts && !ts ? M2TS_PACKET_SIZE : TS_PACKET_SIZE;
        }
        U32 stride = pDemux->u32PacketSize;
        if (used < stride)
            break;
        U32 prefix = stride - TS_PACKET_SIZE;
        U8 *pkt = buf + prefix;
        if (pkt[0] != TS_SYNC_BYTE || (pDemux->bResync && used > stride + prefix && pkt[stride] != TS_SYNC_BYTE)) {
            U8 *next = memchr(pkt + 1, TS_SYNC_BYTE, used - prefix - 1);
            U32 skip = next ? (U32)(next - pkt) : used - prefix;
            used -= skip;
            memmove(buf, buf + skip, used);
            pDemux->bResync = MPP_TRUE;
            continue;
        }
        if (pDemux->bResync && used <= stride + prefix && !bEnd)
            break;
        pDemux->bResync = MPP_FALSE;
        if (!(pkt[1] & 0x80) && (!(pkt[3] & 0x20) || pkt[4] <= TS_PACKET_SIZE - 5)) {
            int ret = ts_demuxer_input(pDemux->pTs, pkt, TS_PACKET_SIZE);
            if (ret && !pDemux->s32Error)
                pDemux->s32Error = ret == -ENOMEM ? ERR_DEMUX_NOMEM : ERR_DEMUX_READ_FAIL;
            if (pDemux->s32Error)
                return pDemux->s32Error;
        }
        used -= stride;
        memmove(buf, buf + stride, used);
    }
    pDemux->u32Used = used;
    if (bEnd) {
        pDemux->bFlushed = MPP_TRUE;
        /* Never flush a partial final PES as a complete video frame. */
        if (used || ts_demuxer_flush(pDemux->pTs))
            pDemux->s32Error = ERR_DEMUX_READ_FAIL;
    }
    return pDemux->s32Error;
}

S32 TsDemuxer_FeedData(TsDemuxer *pDemux, const U8 *pu8Data, U32 u32Len) {
    if (!pDemux || (!pu8Data && u32Len))
        return ERR_DEMUX_NULL_PTR;
    if (pDemux->pFile || pDemux->bFlushed)
        return ERR_DEMUX_BUSY;
    if (pDemux->s32Error)
        return pDemux->s32Error;
    if (!pDemux->pTs && ts_init(pDemux) != 0)
        return ERR_DEMUX_NOMEM;
    return ts_input(pDemux, pu8Data, u32Len, !pu8Data);
}

static S32 ts_fill(TsDemuxer *pDemux) {
    while (!pDemux->pHead) {
        if (pDemux->s32Error)
            return pDemux->s32Error;
        if (pDemux->bFlushed)
            return ERR_DEMUX_NO_STREAM;
        if (!pDemux->pFile)
            return ERR_DEMUX_NOT_STARTED;
        U8 buf[TS_PACKET_SIZE];
        size_t n = fread(buf, 1, sizeof(buf), pDemux->pFile);
        if (ferror(pDemux->pFile))
            return ERR_DEMUX_READ_FAIL;
        ts_input(pDemux, buf, n, feof(pDemux->pFile));
    }
    return ERR_DEMUX_OK;
}

S32 TsDemuxer_Open(TsDemuxer *pDemux, const CHAR *pszPath) {
    if (!pDemux || !pszPath)
        return ERR_DEMUX_NULL_PTR;
    TsDemuxer_Close(pDemux);
    pDemux->pFile = fopen(!strncmp(pszPath, "file://", 7) ? pszPath + 7 : pszPath, "rb");
    if (!pDemux->pFile)
        return ERR_DEMUX_OPEN_FAIL;
    S32 ret = ts_init(pDemux);
    if (!ret)
        ret = ts_fill(pDemux);
    if (ret)
        TsDemuxer_Close(pDemux);
    return ret == ERR_DEMUX_NO_STREAM ? ERR_DEMUX_UNSUPPORTED : ret;
}

S32 TsDemuxer_GetStreamInfo(TsDemuxer *pDemux, DemuxStreamInfo *pstInfo) {
    if (!pDemux || !pstInfo)
        return ERR_DEMUX_NULL_PTR;
    if (!pDemux->s32Pid)
        return ERR_DEMUX_NO_STREAM;
    *pstInfo = pDemux->stInfo;
    return ERR_DEMUX_OK;
}

S32 TsDemuxer_ReadPacket(TsDemuxer *pDemux, DemuxPacket *pstPkt) {
    if (!pDemux || !pstPkt)
        return ERR_DEMUX_NULL_PTR;
    S32 ret = ts_fill(pDemux);
    if (ret)
        return ret;
    free(pDemux->pCurrent);
    pDemux->pCurrent = pDemux->pHead;
    pDemux->pHead = pDemux->pCurrent->pNext;
    if (!pDemux->pHead)
        pDemux->pTail = NULL;
    *pstPkt = pDemux->pCurrent->stPacket;
    pDemux->queuedBytes -= sizeof(TsFrame) + pstPkt->u32Size;
    return ERR_DEMUX_OK;
}

static S32 ts_rewind(TsDemuxer *pDemux) {
    if (fseeko(pDemux->pFile, 0, SEEK_SET))
        return ERR_DEMUX_READ_FAIL;
    ts_clear(pDemux);
    S32 ret = ts_init(pDemux);
    return ret ? ret : ts_fill(pDemux);
}

S32 TsDemuxer_Seek(TsDemuxer *pDemux, S64 s64PtsUs) {
    if (!pDemux || !pDemux->pFile)
        return ERR_DEMUX_NULL_PTR;
    S32 ret = ts_rewind(pDemux);
    if (ret || s64PtsUs <= 0)
        return ret;

    /* A libmpeg callback may lag its PES by one or more packets. Replay by
     * frame number to restore all PMT/PES state without indexing the file. */
    DemuxPacket pkt;
    U64 best = 0;
    for (U64 index = 0; ; ++index) {
        ret = TsDemuxer_ReadPacket(pDemux, &pkt);
        if (ret == ERR_DEMUX_NO_STREAM)
            break;
        if (ret)
            return ret;
        if (pkt.bKeyFrame && pkt.u64PTS <= (U64)s64PtsUs)
            best = index;
        if (pkt.u64PTS >= (U64)s64PtsUs)
            break;
    }
    ret = ts_rewind(pDemux);
    for (U64 i = 0; !ret && i < best; ++i)
        ret = TsDemuxer_ReadPacket(pDemux, &pkt);
    return ret;
}
