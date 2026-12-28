/*
 * Copyright (C) 2026 SpacemiT (Beijing) Technology Co. Ltd.
 * MIT license.
 */

#include "mux_writer.h"
#include "mpeg-ts.h"

#include <stdlib.h>

typedef struct _MuxTsPriv {
    VOID *pTs;
    S32 s32Stream;
    U8 au8Packet[188];
} MuxTsPriv;

/* libmpeg writes and releases one transport packet before requesting the next. */
static void *ts_alloc(void *param, size_t bytes) {
    MuxWriter *pWr = param;
    MuxTsPriv *pPriv = pWr->pPriv;
    return bytes <= sizeof(pPriv->au8Packet) ? pPriv->au8Packet : NULL;
}

static void ts_free(void *param, void *packet) {
    /* The writer owns the packet buffer. */
}

static int ts_output(void *param, const void *packet, size_t bytes) {
    MuxWriter *pWr = param;
    return fwrite(packet, 1, bytes, pWr->pFile) == bytes ? 0 : -1;
}

static S32 ts_start(MuxWriter *pWr) {
    static const struct mpeg_ts_func_t stIo = {ts_alloc, ts_free, ts_output};
    MuxTsPriv *pPriv = pWr->pPriv;
    if (pPriv->pTs)
        return ERR_MUX_BAD_STATE;

    pPriv->pTs = mpeg_ts_create(&stIo, pWr);
    if (!pPriv->pTs)
        return ERR_MUX_NOMEM;
    int codec = pWr->eCodecType == MUX_CODEC_H265 ? PSI_STREAM_H265 : PSI_STREAM_H264;
    pPriv->s32Stream = mpeg_ts_add_stream(pPriv->pTs, codec, NULL, 0);
    if (pPriv->s32Stream <= 0) {
        mpeg_ts_destroy(pPriv->pTs);
        pPriv->pTs = NULL;
        return ERR_MUX_OPEN_FAIL;
    }
    return ERR_MUX_OK;
}

static S32 ts_write(MuxWriter *pWr, const U8 *pu8Data, U32 u32Size, BOOL bKeyFrame, U64 u64PtsUs) {
    MuxTsPriv *pPriv = pWr->pPriv;
    if (!pPriv->pTs)
        return ERR_MUX_BAD_STATE;

    /* Round to the nearest tick, including timestamps previously rounded down to us. */
    S64 s64Pts = (u64PtsUs / 100) * 9 + ((u64PtsUs % 100) * 9 + 50) / 100;
    int flags = bKeyFrame ? MPEG_FLAG_IDR_FRAME : 0;
    int ret = mpeg_ts_write(pPriv->pTs, pPriv->s32Stream, flags, s64Pts, s64Pts, pu8Data, u32Size);
    return ret == 0 && !ferror(pWr->pFile) ? ERR_MUX_OK : ERR_MUX_WRITE_FAIL;
}

static S32 ts_finish(MuxWriter *pWr) {
    return fflush(pWr->pFile) == 0 && !ferror(pWr->pFile) ? ERR_MUX_OK : ERR_MUX_WRITE_FAIL;
}

static VOID ts_destroy(MuxWriter *pWr) {
    MuxTsPriv *pPriv = pWr->pPriv;
    if (pPriv->pTs)
        mpeg_ts_destroy(pPriv->pTs);
}

S32 MuxTs_Attach(MuxWriter *pWr) {
    static const MuxWriterOps stOps = {"ts", ts_start, ts_write, ts_finish, ts_destroy};
    if (!pWr)
        return ERR_MUX_NULL_PTR;
    if (pWr->eCodecType != MUX_CODEC_H264 && pWr->eCodecType != MUX_CODEC_H265)
        return ERR_MUX_UNSUPPORTED;
    pWr->pPriv = calloc(1, sizeof(MuxTsPriv));
    if (!pWr->pPriv)
        return ERR_MUX_NOMEM;
    pWr->pstOps = &stOps;
    return ERR_MUX_OK;
}
