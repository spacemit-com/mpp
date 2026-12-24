/*
 * Copyright (C) 2026 SpacemiT (Beijing) Technology Co. Ltd.
 * MIT license.
 */

#include "mux_writer.h"
#include "fmp4-writer.h"
#include "mov-format.h"
#include "mpeg4-avc.h"
#include "mpeg4-hevc.h"
#include <stdlib.h>
#include <stdint.h>

typedef struct _Mp4Writer {
    fmp4_writer_t *writer;
    union {
        struct mpeg4_avc_t avc;
        struct mpeg4_hevc_t hevc;
    } config;
    U8 *data;
    U32 capacity;
    S32 track;
    U64 firstPts;
    U64 fragmentPts;
    U64 lastDtsMs;
    U32 samples;
    U64 fragmentBytes;
    S32 error;
} Mp4Writer;

static int write_bytes(void *param, const void *data, uint64_t bytes) {
    return bytes <= SIZE_MAX && fwrite(data, 1, bytes, param) == bytes ? 0 : -1;
}

static int seek_file(void *param, int64_t offset) {
    return fseeko(param, offset, offset < 0 ? SEEK_END : SEEK_SET);
}

static int64_t tell_file(void *param) {
    return ftello(param);
}

static S32 mp4_start(MuxWriter *wr) {
    static const struct mov_buffer_t io = {NULL, write_bytes, seek_file, tell_file};
    Mp4Writer *p = wr->pPriv;
    if (p->writer)
        return ERR_MUX_BAD_STATE;
    p->writer = fmp4_writer_create(&io, wr->pFile, 0);
    p->track = -1;
    return p->writer ? ERR_MUX_OK : ERR_MUX_NOMEM;
}

static S32 mp4_write(MuxWriter *wr, const U8 *data, U32 size, BOOL key, U64 pts) {
    Mp4Writer *p = wr->pPriv;
    if (!p->writer)
        return ERR_MUX_BAD_STATE;
    if (p->error)
        return p->error;
    if (size > 64U * 1024 * 1024)
        return ERR_MUX_INVALID_ARG;
    if (p->capacity < size * 2) {
        U8 *buf = realloc(p->data, size * 2);
        if (!buf)
            return ERR_MUX_NOMEM;
        p->data = buf;
        p->capacity = size * 2;
    }
    BOOL hevc = wr->eCodecType == MUX_CODEC_H265;
    int vcl = 0, update = 0;
    int bytes = hevc
        ? h265_annexbtomp4(&p->config.hevc, data, size, p->data, p->capacity, &vcl, &update)
        : h264_annexbtomp4(&p->config.avc, data, size, p->data, p->capacity, &vcl, &update);
    if (bytes < 0)
        return ERR_MUX_INVALID_ARG;
    if (!vcl)
        return ERR_MUX_OK;
    if (!bytes)
        return ERR_MUX_WRITE_FAIL;
    if (p->track < 0) {
        if (!key || (hevc ? p->config.hevc.numOfArrays < 3 : !p->config.avc.nb_sps || !p->config.avc.nb_pps))
            return ERR_MUX_OK;
        U8 extra[8192];
        int n = hevc
            ? mpeg4_hevc_decoder_configuration_record_save(&p->config.hevc, extra, sizeof(extra))
            : mpeg4_avc_decoder_configuration_record_save(&p->config.avc, extra, sizeof(extra));
        if (n <= 0)
            return ERR_MUX_INVALID_ARG;
        p->track = fmp4_writer_add_video(p->writer, hevc ? MOV_OBJECT_H265 : MOV_OBJECT_H264,
                                        wr->u32Width, wr->u32Height, extra, n);
        if (p->track < 0 || fmp4_writer_init_segment(p->writer))
            return p->error = ERR_MUX_WRITE_FAIL;
        p->firstPts = p->fragmentPts = pts;
    }
    /* MPP provides PTS in decode order. Preserve presentation offsets for
     * B-frames and advance only the synthetic decode clock on reordering. */
    U64 ptsMs = pts >= p->firstPts ? (pts - p->firstPts) / 1000 : 0;
    U64 dtsMs = ptsMs;
    if (p->samples && dtsMs <= p->lastDtsMs)
        dtsMs = p->lastDtsMs + 1;
    if (dtsMs > INT64_MAX / 1000 || dtsMs - ptsMs > INT32_MAX ||
        (p->samples && dtsMs - p->lastDtsMs > UINT32_MAX))
        return ERR_MUX_INVALID_ARG;
    int flags = key ? MOV_AV_FLAG_KEYFREAME : 0;
    if (p->samples >= 512 || p->fragmentBytes + bytes > 64U * 1024 * 1024)
        flags |= MOV_AV_FLAG_SEGMENT_FORCE;
    else if (key && pts >= p->fragmentPts && pts - p->fragmentPts < wr->u32FragDurationMs * 1000ULL)
        flags |= MOV_AV_FLAG_SEGMENT_DISABLE;
    if ((flags & MOV_AV_FLAG_SEGMENT_FORCE) || (key && !(flags & MOV_AV_FLAG_SEGMENT_DISABLE))) {
        p->samples = 0;
        p->fragmentBytes = 0;
        p->fragmentPts = pts;
    }
    if (fmp4_writer_write(p->writer, p->track, p->data, bytes, ptsMs, dtsMs, flags))
        return p->error = ERR_MUX_WRITE_FAIL;
    p->lastDtsMs = dtsMs;
    p->samples++;
    p->fragmentBytes += bytes;
    return ERR_MUX_OK;
}

static S32 mp4_finish(MuxWriter *wr) {
    Mp4Writer *p = wr->pPriv;
    if (p->writer) {
        if (fmp4_writer_save_segment(p->writer))
            p->error = ERR_MUX_WRITE_FAIL;
        fmp4_writer_destroy(p->writer);
        p->writer = NULL;
    }
    if (fflush(wr->pFile) || ferror(wr->pFile))
        p->error = ERR_MUX_WRITE_FAIL;
    return p->error;
}

static VOID mp4_destroy(MuxWriter *wr) {
    Mp4Writer *p = wr->pPriv;
    if (p->writer)
        fmp4_writer_destroy(p->writer);
    free(p->data);
}

S32 MuxMp4_Attach(MuxWriter *wr) {
    static const MuxWriterOps ops = {"fmp4", mp4_start, mp4_write, mp4_finish, mp4_destroy};
    if (!wr)
        return ERR_MUX_NULL_PTR;
    if (wr->eCodecType != MUX_CODEC_H264 && wr->eCodecType != MUX_CODEC_H265)
        return ERR_MUX_UNSUPPORTED;
    wr->pPriv = calloc(1, sizeof(Mp4Writer));
    if (!wr->pPriv)
        return ERR_MUX_NOMEM;
    wr->pstOps = &ops;
    return ERR_MUX_OK;
}
