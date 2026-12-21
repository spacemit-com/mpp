/*
 *------------------------------------------------------------------------------
 * Copyright (C) 2026 SpacemiT (Beijing) Technology Co. Ltd.
 * Use of this source code is governed by the MIT license
 * that can be found in the LICENSE file.
 *
 * @File      :    ao.c
 * @Date      :    2026-11-24
 * @Author    :    SPACEMIT
 * @Brief     :    AO (Audio Output) module: playback and per-channel
 *                 resampling on top of the pcm backend.
 *
 * AO_SendFrame copies a frame into the send queue of its channel. One
 * playback thread per enabled device writes a period to the backend every
 * time the device has room for it: the queued data when there is some,
 * silence otherwise, so the device clock keeps running while the
 * application is late.
 *
 * Locking: g_stAo.stCtlLock serializes every configuration call. Each
 * channel lock is a leaf that protects the send queue and the channel state
 * against the playback thread and AO_SendFrame.
 *------------------------------------------------------------------------------
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <errno.h>
#include <math.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include "ao_api.h"
#include "aio_dsp.h"
#include "aio_event.h"
#include "aio_internal.h"
#include "aio_codec.h"
#include "aio_ref.h"
#include "aio_resample.h"

#define AO_LOG_ERR(fmt, ...) MPP_LOG(MPP_LOG_ERROR, "ao", fmt, ##__VA_ARGS__)
#define AO_LOG_WARN(fmt, ...) MPP_LOG(MPP_LOG_WARN, "ao", fmt, ##__VA_ARGS__)
#define AO_LOG_INFO(fmt, ...) MPP_LOG(MPP_LOG_INFO, "ao", fmt, ##__VA_ARGS__)

#define AIO_DEC_BUF_DEFAULT 4096U
#define AIO_DEC_BUF_MAX 16384U
#define AO_DEC_PLUGIN_MAX 8U

typedef struct _AoDecPlugin {
    BOOL bUsed;
    S32 s32Handle;
    U32 u32InUse;
    AoDecoderS stDesc;
} AoDecPlugin;

static AoDecPlugin g_astAoDec[AO_DEC_PLUGIN_MAX];
static pthread_mutex_t g_stAoDecLock = PTHREAD_MUTEX_INITIALIZER;

/* ======================== Internal State ======================== */

typedef struct _AoChnCtx {
    pthread_mutex_t stLock;
    pthread_cond_t stCond;
    BOOL bEnabled;
    BOOL bLost; /* the device disappeared under the channel */
    U32 u32Waiters;
    U64 u64Epoch; /* bumped by every EnableChn */

    /* Resampling request, set while the channel is disabled. */
    BOOL bReSmp;
    AudioSampleRate eReSmpRate;

    /* Format AO_SendFrame accepts, fixed at EnableChn. */
    AudioPcmFormat eFormat;
    U32 u32Channels;
    U32 u32InRate;
    U32 u32InFrames;   /* sample points per submitted frame */
    U32 u32FrameBytes; /* bytes per submitted frame */

    U8 *pu8Queue;
    U32 u32QueueCap;
    U32 u32QueueHead;
    U32 u32QueueCnt;

    AioResampler *pstRs;
    float *pfIn;
    float *pfFifo; /* frames at the device rate, not yet played */
    U32 u32FifoCap;
    U32 u32FifoLen;
    BOOL bRsDirty; /* the converter holds the tail of real input */

    BOOL bPlaying; /* the last period was fully fed by this channel */
    BOOL bActive;  /* the channel has played since its epoch started */
    U64 u64Underruns;
    U32 u32PeakQueued;

    /* Channel parameters, written while the channel is disabled. */
    U32 u32ParamQueueFrames;
    U32 u32MaxQueueMs;
    U32 u32MapCount;
    S32 as32Map[AUDIO_MAX_PCM_CHANNELS];

    /* VQE request, written while the channel is disabled. */
    BOOL bVqeCfg;
    AoVqeConfigS stVqeCfg;

    /* Format of the queued frames and of the device mix, fixed at EnableChn. */
    U32 u32InChannels;
    U32 u32OutChannels;
    BOOL bMap;
    BOOL bVqeBuilt;
    AioVqe astVqe[AUDIO_MAX_PCM_CHANNELS];
    float *pfMono; /* VQE scratch, one channel */
    float *pfConv; /* one submitted frame, converted to float */
    float *pfChn;  /* one period of this channel at the device rate */

    /* Playback control and software channel gain. */
    BOOL bPaused;
    BOOL bDraining;
    BOOL bDrainAborted;
    BOOL bInputEnded;
    S32 s32VolDb;
    BOOL bMuteTarget;
    AioGain stVolume;
    AioGain stMute;

    /* Position counters, reset on a new epoch. */
    U64 u64Accepted;
    U64 u64Mixed;
    U64 u64Submitted;
    U64 u64Played;
    U64 u64LastSubmitDevFrame;
    U64 u64FirstPtsNs;
    BOOL bPtsSet;
    BOOL bDataSeen;

    S32 s32SpaceFd;
    BOOL bSpaceSignaled; /* s32SpaceFd currently readable */

    /* Identity, fixed at init. */
    U32 u32DevId;
    U32 u32ChnId;

    /* Decoder attachment (AO_EnableDecChn). */
    BOOL bDecEnabled;
    BOOL bDecPlugin;
    S32 s32DecHandle;
    AoDecoderS stDecPlugin;
    VOID *pDecCtx;
    AioCodec stDecCodec;
    AoDecMode eDecMode;
    U32 u32DecBufCap;
    U8 *pu8DecBuf;   /* coded bytes waiting for the decoder */
    U32 u32DecLen;
    U8 *pu8DecStage; /* decoded PCM of the frame being assembled */
    U32 u32StageLen;
    U8 *pu8DecTmp;   /* decoded samples not yet staged */
    U32 u32TmpCap;
    U32 u32DecTmpLen;
    U32 u32DecTmpPos;
    U32 u32DecWaiters;
    U64 u64DecPtsNs;
    BOOL bDecPtsSet;
    BOOL bDecResetPending;
    /* Whole-packet bookkeeping for PACK mode: the queue depth and the PTS
     * state as they were when the pending packet was accepted, so a packet
     * that only turns out to be invalid while decoding can be rolled back
     * completely, even across send calls. */
    U32 u32DecPackBase;
    BOOL bDecPackActive;
    BOOL bDecPackPts;
} AoChnCtx;

typedef struct _AoDevCtx {
    BOOL bAttrSet;
    AioDevAttrS stAttr;
    AudioPcmFormat eFormat;
    BOOL bSpkSet;
    SpkAttrS stSpk;

    BOOL bEnabled;
    AioAlPcm *pstPcm;
    pthread_t stThread;
    atomic_bool bRun;
    atomic_bool bLost;
    S32 s32WakeFd;
    U32 u32FrameBytes;
    U32 u32Prefill; /* frames of silence that start the stream */
    U8 *pu8Out;
    U8 *pu8Silence; /* one frame of silence, to start the stream with */
    float *pfMix;   /* sum of the enabled channels, one period */

    AioEventQueue stEvents;
    U64 u64EventEpoch;
    pthread_mutex_t stGainLock;
    pthread_mutex_t stPosLock;

    /* Device controls. */
    S32 s32VolumeDb;
    BOOL bMute;
    AudioFadeS stFade;
    AudioTrackMode eTrackMode;
    float fGain;
    float fGainStep;
    float fGainTarget;
    U32 u32GainLeft;

    /* Device playback position, updated by the playback thread. */
    U64 u64WrittenFrames;
    U64 u64PlayedFrames;
    S64 s64DelayFrames;
    BOOL bDelayValid;
    U64 u64DeltaNs;
    U64 u64DeltaStampNs;
    U64 u64StatusTsNs;
    BOOL bTsValid;
    U8 *pu8RefTmp; /* one period of a channel, for the reference ring */

    atomic_ullong u64Xruns;
    U64 u64LogNs;
    U32 u32LogSkip;

    AoChnCtx astChn[AO_MAX_CHN_NUM];
} AoDevCtx;

typedef struct _AoModCtx {
    pthread_mutex_t stCtlLock;
    atomic_bool bInited;
    const AioAlOps *pstOps;
    AoDevCtx astDev[AO_MAX_DEV_NUM];
} AoModCtx;

static AoModCtx g_stAo = {.stCtlLock = PTHREAD_MUTEX_INITIALIZER};
static pthread_once_t g_stAoOnce = PTHREAD_ONCE_INIT;

/* ======================== Validation Helpers ======================== */

#define AO_CHECK_DEV(dev)                              \
    do {                                               \
        if (((dev) < 0) || ((dev) >= AO_MAX_DEV_NUM)) { \
            AO_LOG_ERR("invalid dev %d", (dev));       \
            return SYS_ERR_INVAL;                      \
        }                                              \
    } while (0)

#define AO_CHECK_CHN(chn)                              \
    do {                                               \
        if (((chn) < 0) || ((chn) >= AO_MAX_CHN_NUM)) { \
            AO_LOG_ERR("invalid chn %d", (chn));       \
            return SYS_ERR_INVAL;                      \
        }                                              \
    } while (0)

#define AO_CHECK_POINTER(ptr)           \
    do {                                \
        if (NULL == (ptr)) {            \
            AO_LOG_ERR("null pointer"); \
            return SYS_ERR_INVAL;       \
        }                               \
    } while (0)

#define AO_CHECK_INIT()                      \
    do {                                     \
        if (!atomic_load(&g_stAo.bInited)) { \
            AO_LOG_ERR("not initialized");   \
            return SYS_ERR_NOT_INIT;         \
        }                                    \
    } while (0)

static VOID ao_init_once(VOID) {
    S32 d, c;

    for (d = 0; d < AO_MAX_DEV_NUM; d++) {
        g_stAo.astDev[d].s32WakeFd = -1;
        g_stAo.astDev[d].fGain = 1.0f;
        g_stAo.astDev[d].fGainTarget = 1.0f;
        pthread_mutex_init(&g_stAo.astDev[d].stGainLock, NULL);
        pthread_mutex_init(&g_stAo.astDev[d].stPosLock, NULL);
        pthread_mutex_init(&g_stAo.astDev[d].stEvents.stLock, NULL);
        aio_cond_init(&g_stAo.astDev[d].stEvents.stCond);
        g_stAo.astDev[d].stEvents.s32Fd = -1;
        for (c = 0; c < AO_MAX_CHN_NUM; c++) {
            pthread_mutex_init(&g_stAo.astDev[d].astChn[c].stLock, NULL);
            aio_cond_init(&g_stAo.astDev[d].astChn[c].stCond);
            g_stAo.astDev[d].astChn[c].s32SpaceFd = -1;
            g_stAo.astDev[d].astChn[c].u32DevId = (U32)d;
            g_stAo.astDev[d].astChn[c].u32ChnId = (U32)c;
            g_stAo.astDev[d].astChn[c].stVolume.fCurrent = 1.0f;
            g_stAo.astDev[d].astChn[c].stVolume.fTarget = 1.0f;
            g_stAo.astDev[d].astChn[c].stMute.fCurrent = 1.0f;
            g_stAo.astDev[d].astChn[c].stMute.fTarget = 1.0f;
        }
    }
}

/* Take the control lock; fails when the module is not initialized. */
static S32 ao_ctl_enter(VOID) {
    pthread_once(&g_stAoOnce, ao_init_once);
    pthread_mutex_lock(&g_stAo.stCtlLock);
    if (!atomic_load(&g_stAo.bInited)) {
        pthread_mutex_unlock(&g_stAo.stCtlLock);
        AO_LOG_ERR("not initialized");
        return SYS_ERR_NOT_INIT;
    }

    return SYS_ERR_OK;
}

#define AO_CTL_LEAVE(ret)                        \
    do {                                         \
        pthread_mutex_unlock(&g_stAo.stCtlLock); \
        return (ret);                            \
    } while (0)

/* ======================== Playback Path ======================== */

/*
 * Keep the queue-space fd level triggered: readable exactly while the send
 * queue has room. The counter is only ever 0 or 1 and only touched here, under
 * the channel lock. Call after every change of u32QueueCnt.
 */
static VOID ao_chn_sync_space_fd(AoChnCtx *pstChn) {
    BOOL bSpace = pstChn->u32QueueCnt < pstChn->u32QueueCap;
    uint64_t u64Val = 1;

    if (pstChn->s32SpaceFd < 0 || bSpace == pstChn->bSpaceSignaled)
        return;
    if (bSpace) {
        if (write(pstChn->s32SpaceFd, &u64Val, sizeof(u64Val)) < 0) {
            /* Cannot fail for a counter of 0 or 1. */
        }
    } else if (read(pstChn->s32SpaceFd, &u64Val, sizeof(u64Val)) < 0) {
        /* Already zero. */
    }
    pstChn->bSpaceSignaled = bSpace;
}

static VOID ao_dec_pump_locked(AoChnCtx *pstChn);

/* Undo every queue frame that a rejected PACK packet produced. */
static VOID ao_dec_pack_rollback(AoChnCtx *pstChn) {
    if (!pstChn->bDecPackActive)
        return;
    while (pstChn->u32QueueCnt > pstChn->u32DecPackBase) {
        pstChn->u32QueueCnt--;
        if (pstChn->u64Accepted >= pstChn->u32InFrames)
            pstChn->u64Accepted -= pstChn->u32InFrames;
    }
    if (!pstChn->bDecPackPts) {
        pstChn->bPtsSet = MPP_FALSE;
        pstChn->u64FirstPtsNs = 0;
    }
    pstChn->bDecPackActive = MPP_FALSE;
    ao_chn_sync_space_fd(pstChn);
}

static VOID ao_chn_pop(AoChnCtx *pstChn) {
    pstChn->u32QueueHead = (pstChn->u32QueueHead + 1) % pstChn->u32QueueCap;
    pstChn->u32QueueCnt--;
    pthread_cond_broadcast(&pstChn->stCond);
    ao_chn_sync_space_fd(pstChn);
    /* A slot just opened: drain any pending decoded bytes into the queue
     * immediately so non-blocking senders do not stall. */
    ao_dec_pump_locked(pstChn);
}


/* ======================== Decoder path ======================== */

static S32 ao_dec_plugin_acquire(AudioCodecType eType, AoDecoderS *pstDesc, S32 *ps32Handle) {
    S32 i;

    pthread_mutex_lock(&g_stAoDecLock);
    for (i = 0; i < (S32)AO_DEC_PLUGIN_MAX; i++) {
        if (g_astAoDec[i].bUsed && g_astAoDec[i].stDesc.eCodecType == eType) {
            g_astAoDec[i].u32InUse++;
            *pstDesc = g_astAoDec[i].stDesc;
            *ps32Handle = g_astAoDec[i].s32Handle;
            pthread_mutex_unlock(&g_stAoDecLock);
            return SYS_ERR_OK;
        }
    }
    pthread_mutex_unlock(&g_stAoDecLock);

    return SYS_ERR_NOT_FOUND;
}

static VOID ao_dec_plugin_release(S32 s32Handle) {
    S32 i;

    pthread_mutex_lock(&g_stAoDecLock);
    for (i = 0; i < (S32)AO_DEC_PLUGIN_MAX; i++) {
        if (g_astAoDec[i].bUsed && g_astAoDec[i].s32Handle == s32Handle) {
            if (g_astAoDec[i].u32InUse > 0)
                g_astAoDec[i].u32InUse--;
            break;
        }
    }
    pthread_mutex_unlock(&g_stAoDecLock);
}

static VOID ao_dec_reset_codec(AoChnCtx *pstChn) {
    if (!pstChn->bDecEnabled)
        return;
    if (pstChn->bDecPlugin) {
        if (pstChn->stDecPlugin.pfnResetDecoder != NULL && pstChn->pDecCtx != NULL)
            (VOID)pstChn->stDecPlugin.pfnResetDecoder(pstChn->pDecCtx);
    } else {
        aio_codec_dec_reset(&pstChn->stDecCodec);
    }
}

static VOID ao_dec_release_locked(AoChnCtx *pstChn) {
    if (pstChn->bDecPlugin && pstChn->pDecCtx != NULL && pstChn->stDecPlugin.pfnCloseDecoder != NULL)
        (VOID)pstChn->stDecPlugin.pfnCloseDecoder(pstChn->pDecCtx);
    if (pstChn->bDecPlugin && pstChn->s32DecHandle != 0)
        ao_dec_plugin_release(pstChn->s32DecHandle);
    pstChn->pDecCtx = NULL;
    free(pstChn->pu8DecBuf);
    pstChn->pu8DecBuf = NULL;
    free(pstChn->pu8DecStage);
    pstChn->pu8DecStage = NULL;
    free(pstChn->pu8DecTmp);
    pstChn->pu8DecTmp = NULL;
    pstChn->u32DecBufCap = 0;
    pstChn->u32DecLen = 0;
    pstChn->u32StageLen = 0;
    pstChn->u32TmpCap = 0;
    pstChn->u32DecTmpLen = 0;
    pstChn->u32DecTmpPos = 0;
    pstChn->bDecEnabled = MPP_FALSE;
    pstChn->bDecPlugin = MPP_FALSE;
    pstChn->s32DecHandle = 0;
    memset(&pstChn->stDecPlugin, 0, sizeof(pstChn->stDecPlugin));
    pstChn->bDecPtsSet = MPP_FALSE;
    pstChn->bDecResetPending = MPP_FALSE;
}

static VOID ao_dec_push_frame(AoChnCtx *pstChn) {
    U32 u32Tail = (pstChn->u32QueueHead + pstChn->u32QueueCnt) % pstChn->u32QueueCap;

    memcpy(pstChn->pu8Queue + (size_t)u32Tail * pstChn->u32FrameBytes, pstChn->pu8DecStage, pstChn->u32FrameBytes);
    pstChn->u32QueueCnt++;
    if (pstChn->u32QueueCnt > pstChn->u32PeakQueued)
        pstChn->u32PeakQueued = pstChn->u32QueueCnt;
    pstChn->u64Accepted += pstChn->u32InFrames;
    if (!pstChn->bPtsSet) {
        pstChn->u64FirstPtsNs = pstChn->u64DecPtsNs;
        pstChn->bPtsSet = MPP_TRUE;
    }
    pstChn->u32StageLen = 0;
    pthread_cond_broadcast(&pstChn->stCond);
    ao_chn_sync_space_fd(pstChn);
}

/* Coded bytes of one channel frame when the codec has a fixed frame size. */
static BOOL ao_dec_pack_frame_bytes(const AoChnCtx *pstChn, U32 *pu32Bytes) {
    if (pstChn->bDecPlugin)
        return MPP_FALSE;
    switch (pstChn->stDecCodec.eType) {
        case AUDIO_CODEC_G711A:
        case AUDIO_CODEC_G711U:
            *pu32Bytes = pstChn->u32InFrames;
            return MPP_TRUE;
        case AUDIO_CODEC_LPCM:
            *pu32Bytes = pstChn->u32InFrames * 2;
            return MPP_TRUE;
        case AUDIO_CODEC_G726:
            *pu32Bytes = pstChn->u32InFrames * pstChn->stDecCodec.stG726.u32Bits / 8;
            return MPP_TRUE;
        case AUDIO_CODEC_ADPCM:
            *pu32Bytes = pstChn->stDecCodec.u32Option == ADPCM_TYPE_ORG_DVI4 ? pstChn->u32InFrames / 2 :
                pstChn->stDecCodec.u32FrameBytes;
            return MPP_TRUE;
        default:
            return MPP_FALSE;
    }
}

/*
 * Move coded bytes through the decoder into the send queue as far as the
 * queue has room. *pbBlocked tells that it stopped because the stage and the
 * send queue are both full; *pbProgress that anything moved.
 */
static S32 ao_dec_decode_some(AoChnCtx *pstChn, BOOL *pbProgress, BOOL *pbBlocked) {
    *pbProgress = MPP_FALSE;
    *pbBlocked = MPP_FALSE;
    if (pstChn->eDecMode == AO_DEC_MODE_PACK && pstChn->u32DecLen > 0) {
        U32 u32FrameBytes = 0;

        if (ao_dec_pack_frame_bytes(pstChn, &u32FrameBytes) &&
            (u32FrameBytes == 0 || pstChn->u32DecLen % u32FrameBytes != 0)) {
            AO_LOG_ERR("chn %d: %u bytes are not whole coded frames of %u bytes", pstChn->u32ChnId,
                pstChn->u32DecLen, u32FrameBytes);
            return AO_ERR_DECODER;
        }
    }
    for (;;) {
        if (pstChn->u32StageLen == pstChn->u32FrameBytes) {
            if (pstChn->u32QueueCnt >= pstChn->u32QueueCap) {
                *pbBlocked = MPP_TRUE;
                return SYS_ERR_OK;
            }
            ao_dec_push_frame(pstChn);
            *pbProgress = MPP_TRUE;
            continue;
        }
        if (pstChn->u32DecTmpPos < pstChn->u32DecTmpLen) {
            U32 u32Avail = pstChn->u32FrameBytes - pstChn->u32StageLen;
            U32 u32Take = pstChn->u32DecTmpLen - pstChn->u32DecTmpPos;

            if (u32Take > u32Avail)
                u32Take = u32Avail;
            memcpy(pstChn->pu8DecStage + pstChn->u32StageLen, pstChn->pu8DecTmp + pstChn->u32DecTmpPos, u32Take);
            pstChn->u32StageLen += u32Take;
            pstChn->u32DecTmpPos += u32Take;
            *pbProgress = MPP_TRUE;
            continue;
        }
        if (pstChn->u32DecLen == 0) {
            if (pstChn->u32DecTmpPos >= pstChn->u32DecTmpLen &&
                pstChn->u32StageLen < pstChn->u32FrameBytes)
                pstChn->bDecPackActive = MPP_FALSE;
            return SYS_ERR_OK;
        }
        if (pstChn->bDecPlugin) {
            U8 *pu8In = pstChn->pu8DecBuf;
            S32 s32Left = (S32)pstChn->u32DecLen;
            U32 u32Out = pstChn->u32TmpCap / 2;
            U32 u32Chns = 0;
            S32 s32Ret = pstChn->stDecPlugin.pfnDecodeFrm(pstChn->pDecCtx, &pu8In, &s32Left,
                (U16 *)pstChn->pu8DecTmp, &u32Out, &u32Chns);
            U32 u32Consumed;

            if (s32Left < 0 || (U32)s32Left > pstChn->u32DecLen) {
                AO_LOG_ERR("chn %d: decoder plugin left %d bytes of %u", pstChn->u32ChnId, s32Left, pstChn->u32DecLen);
                return AO_ERR_DECODER;
            }
            u32Consumed = pstChn->u32DecLen - (U32)s32Left;
            if (u32Consumed > 0) {
                memmove(pstChn->pu8DecBuf, pstChn->pu8DecBuf + u32Consumed, pstChn->u32DecLen - u32Consumed);
                pstChn->u32DecLen -= u32Consumed;
                *pbProgress = MPP_TRUE;
            }
            if (s32Ret == AO_ERR_BUF_LACK) {
                if (u32Consumed == 0) {
                    /* PACK mode: one call carries whole frames; a packet the
                     * decoder cannot use is a bad packet, not a wait for more. */
                    if (pstChn->eDecMode == AO_DEC_MODE_PACK) {
                        AO_LOG_ERR("chn %d: decoder did not take the %u-byte packet", pstChn->u32ChnId,
                            pstChn->u32DecLen);
                        return AO_ERR_DECODER;
                    }
                    return SYS_ERR_OK;
                }
                continue;
            }
            if (s32Ret != SYS_ERR_OK) {
                AO_LOG_ERR("chn %d: decoder plugin error %d", pstChn->u32ChnId, s32Ret);
                return AO_ERR_DECODER;
            }
            if (u32Out > pstChn->u32TmpCap / 2) {
                AO_LOG_ERR("chn %d: decoder plugin wrote %u samples", pstChn->u32ChnId, u32Out);
                return AO_ERR_DECODER;
            }
            if (u32Out > 0 && u32Chns != pstChn->u32InChannels) {
                AO_LOG_ERR("chn %d: decoder produced %u channel(s), the channel has %u", pstChn->u32ChnId, u32Chns,
                    pstChn->u32InChannels);
                return AO_ERR_DECODER;
            }
            if (u32Out > 0) {
                pstChn->u32DecTmpLen = u32Out * 2;
                pstChn->u32DecTmpPos = 0;
                *pbProgress = MPP_TRUE;
                continue;
            }
            if (u32Consumed == 0)
                return SYS_ERR_OK;
            continue;
        }
        if (pstChn->stDecCodec.eType == AUDIO_CODEC_ADPCM &&
            pstChn->stDecCodec.u32Option != ADPCM_TYPE_ORG_DVI4) {
            U32 u32Need = pstChn->stDecCodec.u32FrameBytes;
            U32 u32Samples;
            S32 s32Ret;

            if (u32Need == 0 || pstChn->u32DecLen < u32Need) {
                if (pstChn->eDecMode == AO_DEC_MODE_PACK) {
                    AO_LOG_ERR("chn %d: %u bytes are not a whole frame", pstChn->u32ChnId, pstChn->u32DecLen);
                    return AO_ERR_DECODER;
                }
                return SYS_ERR_OK;
            }
            u32Samples = aio_codec_dec_samples(&pstChn->stDecCodec, u32Need);
            if (u32Samples == 0 || u32Samples * 2 > pstChn->u32TmpCap) {
                AO_LOG_ERR("chn %d: %u coded bytes are not a valid frame", pstChn->u32ChnId, u32Need);
                return AO_ERR_DECODER;
            }
            s32Ret = aio_codec_decode(&pstChn->stDecCodec, pstChn->pu8DecBuf, u32Need, (S16 *)pstChn->pu8DecTmp);
            if (s32Ret < 0 || (U32)s32Ret != u32Samples) {
                AO_LOG_ERR("chn %d: decoder rejected a frame of %u bytes", pstChn->u32ChnId, u32Need);
                return AO_ERR_DECODER;
            }
            if (u32Need < pstChn->u32DecLen)
                memmove(pstChn->pu8DecBuf, pstChn->pu8DecBuf + u32Need, pstChn->u32DecLen - u32Need);
            pstChn->u32DecLen -= u32Need;
            pstChn->u32DecTmpLen = u32Samples * 2;
            pstChn->u32DecTmpPos = 0;
            *pbProgress = MPP_TRUE;
            continue;
        }
        {
            U32 u32Samples = aio_codec_dec_samples(&pstChn->stDecCodec, pstChn->u32DecLen);
            S32 s32Ret;

            if (u32Samples * 2 > pstChn->u32TmpCap) {
                AO_LOG_ERR("chn %d: decoded data does not fit the decoder buffer", pstChn->u32ChnId);
                return AO_ERR_DECODER;
            }
            s32Ret = aio_codec_decode(&pstChn->stDecCodec, pstChn->pu8DecBuf, pstChn->u32DecLen,
                (S16 *)pstChn->pu8DecTmp);
            if (s32Ret < 0 || (U32)s32Ret != u32Samples) {
                AO_LOG_ERR("chn %d: decoder error %d", pstChn->u32ChnId, s32Ret);
                return AO_ERR_DECODER;
            }
            pstChn->u32DecLen = 0;
            if (u32Samples > 0) {
                pstChn->u32DecTmpLen = u32Samples * 2;
                pstChn->u32DecTmpPos = 0;
                *pbProgress = MPP_TRUE;
            }
            continue;
        }
    }
}

static VOID ao_chn_feed(AoChnCtx *pstChn, const float *pfIn, U32 u32Frames) {
    pstChn->u32FifoLen += aio_resampler_process(pstChn->pstRs, pfIn, u32Frames,
        pstChn->pfFifo + (size_t)pstChn->u32FifoLen * pstChn->u32Channels, pstChn->u32FifoCap - pstChn->u32FifoLen);
}

/*
 * Drain coded bytes waiting in the decoder buffers into the send queue
 * whenever the queue has room, so non-blocking senders can keep flowing
 * without a drain or end-of-stream trigger.
 * Called with the channel locked.
 */
static VOID ao_dec_pump_locked(AoChnCtx *pstChn) {
    BOOL bProgress = MPP_FALSE, bBlocked = MPP_FALSE;

    if (!pstChn->bDecEnabled || pstChn->bDraining || pstChn->bInputEnded)
        return;
    if (pstChn->u32DecLen == 0 && pstChn->u32DecTmpPos >= pstChn->u32DecTmpLen &&
        pstChn->u32StageLen < pstChn->u32FrameBytes)
        return;
    if (ao_dec_decode_some(pstChn, &bProgress, &bBlocked) != SYS_ERR_OK) {
        ao_dec_pack_rollback(pstChn);
        pstChn->u32DecLen = 0;
        pstChn->u32StageLen = 0;
        pstChn->u32DecTmpLen = 0;
        pstChn->u32DecTmpPos = 0;
        ao_dec_reset_codec(pstChn);
    }
    if (bProgress)
        pthread_cond_broadcast(&pstChn->stCond);
}

static BOOL ao_vqe_active(const AoChnCtx *pstChn) {
    U32 c;

    if (!pstChn->bVqeBuilt)
        return MPP_FALSE;
    for (c = 0; c < pstChn->u32InChannels && c < AUDIO_MAX_PCM_CHANNELS; c++) {
        if (pstChn->astVqe[c].bEnabled)
            return MPP_TRUE;
    }

    return MPP_FALSE;
}

/*
 * Convert one queued frame to float at u32OutChannels channels, applying VQE
 * on the input channels and the channel map when there is one.
 */
static VOID ao_frame_to_float(AoChnCtx *pstChn, const U8 *pu8Src, float *pfDst, U32 u32Frames, U32 u32OutCh) {
    const U32 u32InCh = pstChn->u32InChannels;
    U32 i, c;

    if (!pstChn->bMap && !ao_vqe_active(pstChn)) {
        aio_pcm_to_float(pu8Src, pfDst, u32Frames * u32OutCh, pstChn->eFormat);
        return;
    }
    aio_pcm_to_float(pu8Src, pstChn->pfConv, u32Frames * u32InCh, pstChn->eFormat);
    if (pstChn->bVqeBuilt) {
        for (c = 0; c < u32InCh; c++) {
            if (!pstChn->astVqe[c].bEnabled)
                continue;
            for (i = 0; i < u32Frames; i++)
                pstChn->pfMono[i] = pstChn->pfConv[(size_t)i * u32InCh + c];
            aio_vqe_process(&pstChn->astVqe[c], pstChn->pfMono, u32Frames);
            for (i = 0; i < u32Frames; i++)
                pstChn->pfConv[(size_t)i * u32InCh + c] = pstChn->pfMono[i];
        }
    }
    if (pstChn->bMap) {
        for (i = 0; i < u32Frames; i++) {
            for (c = 0; c < u32OutCh; c++) {
                S32 s32Src = pstChn->as32Map[c];

                pfDst[(size_t)i * u32OutCh + c] =
                    (s32Src < 0 || (U32)s32Src >= u32InCh) ? 0.0f : pstChn->pfConv[(size_t)i * u32InCh + (U32)s32Src];
            }
        }
    } else {
        memcpy(pfDst, pstChn->pfConv, (size_t)u32Frames * u32OutCh * sizeof(float));
    }
}

/*
 * Put one device period of this channel into pfChn and add it to the mix.
 * Called with the channel locked. Returns MPP_TRUE when the period carried
 * queued data of this channel.
 */
static BOOL ao_chn_pull(AoChnCtx *pstChn, float *pfMix, U32 u32Period, U32 u32Ch) {
    const U32 u32InCh = pstChn->u32InChannels;
    BOOL bData = MPP_FALSE;
    U32 u32Take, i;

    memset(pstChn->pfChn, 0, (size_t)u32Period * u32Ch * sizeof(float));
    if (pstChn->bPaused)
        return MPP_FALSE;

    if (pstChn->pstRs == NULL) {
        if (pstChn->u32QueueCnt > 0) {
            ao_frame_to_float(pstChn,
                pstChn->pu8Queue + (size_t)pstChn->u32QueueHead * pstChn->u32FrameBytes, pstChn->pfChn, u32Period,
                u32Ch);
            ao_chn_pop(pstChn);
            pstChn->bPlaying = MPP_TRUE;
            bData = MPP_TRUE;
        }
    } else {
        BOOL bFed = MPP_FALSE;

        while (pstChn->u32FifoLen < u32Period && pstChn->u32QueueCnt > 0) {
            ao_frame_to_float(pstChn,
                pstChn->pu8Queue + (size_t)pstChn->u32QueueHead * pstChn->u32FrameBytes, pstChn->pfConv,
                pstChn->u32InFrames, u32InCh);
            ao_chn_feed(pstChn, pstChn->pfConv, pstChn->u32InFrames);
            ao_chn_pop(pstChn);
            pstChn->bRsDirty = MPP_TRUE;
            bFed = MPP_TRUE;
        }

        if (pstChn->u32FifoLen < u32Period) {
            /*
             * A period without any new input means the stream stopped (or
             * the sender is late): push the tail out of the converter with
             * silence and play what is left. A period that did get input but
             * not enough yet only waits, so a just-in-time sender is not cut
             * up.
             */
            if (bFed) {
                /* Keep the previous period's fill level: wait for more input.
                 * Counted as a starved period by the caller. */
                aio_gain_apply(&pstChn->stVolume, pstChn->pfChn, u32Period * u32Ch, u32Ch);
                aio_gain_apply(&pstChn->stMute, pstChn->pfChn, u32Period * u32Ch, u32Ch);
                for (i = 0; i < u32Period * u32Ch; i++)
                    pfMix[i] += pstChn->pfChn[i];
                pstChn->u64Mixed += u32Period;
                if (pstChn->bActive)
                    pstChn->u64Underruns++;
                pstChn->bPlaying = MPP_FALSE;

                return MPP_FALSE;
            }
            if (pstChn->bRsDirty) {
                u32Take = aio_resampler_delay(pstChn->pstRs);
                memset(pstChn->pfConv, 0, (size_t)pstChn->u32InFrames * u32InCh * sizeof(float));
                while (u32Take > 0) {
                    U32 u32Chunk = u32Take < pstChn->u32InFrames ? u32Take : pstChn->u32InFrames;

                    ao_chn_feed(pstChn, pstChn->pfConv, u32Chunk);
                    u32Take -= u32Chunk;
                }
                pstChn->bRsDirty = MPP_FALSE;
            }
        } else {
            pstChn->bPlaying = MPP_TRUE;
        }

        u32Take = pstChn->u32FifoLen < u32Period ? pstChn->u32FifoLen : u32Period;
        memcpy(pstChn->pfChn, pstChn->pfFifo, (size_t)u32Take * u32Ch * sizeof(float));
        pstChn->u32FifoLen -= u32Take;
        memmove(pstChn->pfFifo, pstChn->pfFifo + (size_t)u32Take * u32Ch,
            (size_t)pstChn->u32FifoLen * u32Ch * sizeof(float));
        bData = u32Take > 0 || bFed;
    }

    /*
     * Header definition: periods the channel was starved while it is active,
     * excluding the initial wait for the first frame, pauses and end of
     * stream. bActive is set by the first period that carried data.
     */
    if (bData) {
        pstChn->bActive = MPP_TRUE;
        pstChn->bPlaying = MPP_TRUE;
    } else if (pstChn->bActive) {
        pstChn->u64Underruns++;
        pstChn->bPlaying = MPP_FALSE;
    }

    aio_gain_apply(&pstChn->stVolume, pstChn->pfChn, u32Period * u32Ch, u32Ch);
    aio_gain_apply(&pstChn->stMute, pstChn->pfChn, u32Period * u32Ch, u32Ch);
    for (i = 0; i < u32Period * u32Ch; i++)
        pfMix[i] += pstChn->pfChn[i];
    pstChn->u64Mixed += u32Period;
    if (bData)
        pstChn->u64Submitted += u32Period;

    return bData;
}

/* One channel and no processing: the queued PCM goes out bit for bit. */
static BOOL ao_chn_passthrough(const AoChnCtx *pstChn) {
    return !pstChn->bPaused && pstChn->pstRs == NULL && !pstChn->bMap && !ao_vqe_active(pstChn) &&
        pstChn->stVolume.fCurrent == 1.0f && pstChn->stVolume.u32Remaining == 0 &&
        pstChn->stMute.fCurrent == 1.0f && pstChn->stMute.u32Remaining == 0;
}

/* The bit-exact form of ao_chn_pull() for that case. */
static BOOL ao_chn_pull_pcm(AoChnCtx *pstChn, U8 *pu8Out, U32 u32Period, U32 u32Ch, AudioPcmFormat eFormat) {
    if (pstChn->u32QueueCnt > 0) {
        memcpy(pu8Out, pstChn->pu8Queue + (size_t)pstChn->u32QueueHead * pstChn->u32FrameBytes,
            pstChn->u32FrameBytes);
        ao_chn_pop(pstChn);
        pstChn->bPlaying = MPP_TRUE;
        pstChn->bActive = MPP_TRUE;
        pstChn->u64Mixed += u32Period;
        pstChn->u64Submitted += u32Period;
        return MPP_TRUE;
    }
    aio_fill_silence(pu8Out, u32Period * u32Ch, eFormat);
    pstChn->u64Mixed += u32Period;
    if (pstChn->bActive)
        pstChn->u64Underruns++;
    pstChn->bPlaying = MPP_FALSE;

    return MPP_FALSE;
}

/* Fill the device with silence up to its start level and start it. */
static S32 ao_dev_prefill(AoDevCtx *pstDev) {
    const AioAlOps *pstOps = g_stAo.pstOps;
    const U32 u32Period = pstDev->stAttr.u32PtNumPerFrm;
    U32 u32Left = pstDev->u32Prefill;

    while (u32Left > 0) {
        S32 s32Ret = pstOps->pcm_write(pstDev->pstPcm, pstDev->pu8Silence,
            u32Left < u32Period ? u32Left : u32Period);

        if (s32Ret == AIO_AL_ERR_AGAIN || s32Ret == 0)
            break;
        if (s32Ret < 0)
            return s32Ret;
        u32Left -= (U32)s32Ret;
    }
    /* The silence is part of the device stream: position counters count it,
     * otherwise the hardware delay would include frames the framework does
     * not know about. */
    pthread_mutex_lock(&pstDev->stPosLock);
    pstDev->u64WrittenFrames += pstDev->u32Prefill - u32Left;
    pthread_mutex_unlock(&pstDev->stPosLock);

    return pstOps->pcm_start(pstDev->pstPcm);
}

/*
 * Advance the device volume/mute ramp by one playback period and take the
 * track mode for that period. Volume, mute, fade and track mode are written
 * under stGainLock, so one period sees one consistent snapshot.
 */
static float ao_dev_gain_step(AoDevCtx *pstDev, AudioTrackMode *peTrack) {
    float fGain;

    pthread_mutex_lock(&pstDev->stGainLock);
    if (pstDev->u32GainLeft > 0) {
        pstDev->fGain += pstDev->fGainStep;
        if (--pstDev->u32GainLeft == 0)
            pstDev->fGain = pstDev->fGainTarget;
    }
    fGain = pstDev->fGain;
    *peTrack = pstDev->eTrackMode;
    pthread_mutex_unlock(&pstDev->stGainLock);

    return fGain;
}

static VOID ao_dev_gain_target(AoDevCtx *pstDev, U32 u32FadeSamples) {
    U32 u32Period = pstDev->stAttr.u32PtNumPerFrm;

    pthread_mutex_lock(&pstDev->stGainLock);
    pstDev->fGainTarget = aio_db_to_linear(pstDev->s32VolumeDb) * (pstDev->bMute ? 0.0f : 1.0f);
    if (u32FadeSamples == 0) {
        pstDev->fGain = pstDev->fGainTarget;
        pstDev->u32GainLeft = 0;
        pstDev->fGainStep = 0.0f;
    } else {
        U32 u32Periods = (u32FadeSamples + u32Period - 1) / u32Period;

        pstDev->u32GainLeft = u32Periods > 0 ? u32Periods : 1;
        pstDev->fGainStep = (pstDev->fGainTarget - pstDev->fGain) / (float)pstDev->u32GainLeft;
    }
    pthread_mutex_unlock(&pstDev->stGainLock);
}

static VOID ao_dev_update_pos(AoDevCtx *pstDev) {
    AioAlPcmStatus stStatus;

    memset(&stStatus, 0, sizeof(stStatus));
    if (pstDev->pstPcm != NULL &&
        g_stAo.pstOps->pcm_get_status(pstDev->pstPcm, &stStatus) == AIO_AL_OK && stStatus.s64DelayFrames >= 0) {
        U64 u64Delay = (U64)stStatus.s64DelayFrames;

        pthread_mutex_lock(&pstDev->stPosLock);
        pstDev->s64DelayFrames = stStatus.s64DelayFrames;
        pstDev->bDelayValid = MPP_TRUE;
        pstDev->u64StatusTsNs = stStatus.u64TimestampNs;
        pstDev->bTsValid = stStatus.bTimestampValid;
        pstDev->u64PlayedFrames =
            pstDev->u64WrittenFrames > u64Delay ? pstDev->u64WrittenFrames - u64Delay : 0;
        pthread_mutex_unlock(&pstDev->stPosLock);
    } else {
        pthread_mutex_lock(&pstDev->stPosLock);
        pstDev->bDelayValid = MPP_FALSE;
        pstDev->bTsValid = MPP_FALSE;
        pthread_mutex_unlock(&pstDev->stPosLock);
    }
}

static BOOL ao_chn_software_empty(const AoChnCtx *pstChn) {
    /* Decoder leftovers shorter than a frame cannot be played; a complete
     * frame in the staging buffer still has to be pushed. */
    return pstChn->u32QueueCnt == 0 && pstChn->u32FifoLen == 0 && !pstChn->bRsDirty &&
        pstChn->u32StageLen < pstChn->u32FrameBytes;
}

/* Complete drains and end-of-stream markers whose last sample has played. */
static VOID ao_dev_check_drain(AoDevCtx *pstDev) {
    U64 u64Played;
    S32 c;

    pthread_mutex_lock(&pstDev->stPosLock);
    u64Played = pstDev->u64PlayedFrames;
    pthread_mutex_unlock(&pstDev->stPosLock);

    for (c = 0; c < AO_MAX_CHN_NUM; c++) {
        AoChnCtx *pstChn = &pstDev->astChn[c];

        pthread_mutex_lock(&pstChn->stLock);
        if (pstChn->bEnabled && pstChn->bDecEnabled && (pstChn->bDraining || pstChn->bInputEnded)) {
            BOOL bProg = MPP_FALSE, bBlk = MPP_FALSE;
            S32 s32Dec = ao_dec_decode_some(pstChn, &bProg, &bBlk);

            if (s32Dec != SYS_ERR_OK) {
                ao_dec_pack_rollback(pstChn);
                pstChn->u32DecLen = 0;
                pstChn->u32StageLen = 0;
                pstChn->u32DecTmpLen = 0;
                pstChn->u32DecTmpPos = 0;
                ao_dec_reset_codec(pstChn);
            }
        }
        if (pstChn->bEnabled && ao_chn_software_empty(pstChn) &&
            (!pstChn->bDataSeen || u64Played >= pstChn->u64LastSubmitDevFrame)) {
            if (pstChn->bDraining) {
                pstChn->bDraining = MPP_FALSE;
                pthread_cond_broadcast(&pstChn->stCond);
                aio_event_post(&pstDev->stEvents, AUDIO_EVENT_DRAIN_DONE, (S32)(pstDev - g_stAo.astDev), c, 0, 0);
            }
            if (pstChn->bInputEnded) {
                /* The next send starts a new playback epoch. */
                pstChn->bInputEnded = MPP_FALSE;
                pstChn->u64Epoch++;
                pstChn->u64Accepted = 0;
                pstChn->u64Mixed = 0;
                pstChn->u64Submitted = 0;
                pstChn->u64Played = 0;
                pstChn->u64FirstPtsNs = 0;
                pstChn->bPtsSet = MPP_FALSE;
                pstChn->bDataSeen = MPP_FALSE;
                pstChn->bActive = MPP_FALSE;
                if (pstChn->bDecEnabled) {
                    /* A trailing partial frame cannot be played. */
                    pstChn->u32DecLen = 0;
                    pstChn->u32StageLen = 0;
                    pstChn->u32DecTmpLen = 0;
                    pstChn->u32DecTmpPos = 0;
                    pstChn->u64DecPtsNs = 0;
                    pstChn->bDecPtsSet = MPP_FALSE;
                    pstChn->bDecPackActive = MPP_FALSE;
                    if (pstChn->bDecResetPending) {
                        ao_dec_reset_codec(pstChn);
                        pstChn->bDecResetPending = MPP_FALSE;
                    }
                }
                pthread_cond_broadcast(&pstChn->stCond);
            }
        }
        pthread_mutex_unlock(&pstChn->stLock);
    }
}

/* Returns MPP_TRUE when playback can go on. */
static BOOL ao_dev_recover(AoDevCtx *pstDev, S32 s32Err) {
    S32 c;

    if (s32Err == AIO_AL_ERR_XRUN || s32Err == AIO_AL_ERR_SUSPEND) {
        S32 s32Ret;

        atomic_fetch_add(&pstDev->u64Xruns, 1);
        if (aio_log_allow(&pstDev->u64LogNs, &pstDev->u32LogSkip)) {
            AO_LOG_WARN("playback %s, recovering (%u more not logged)",
                s32Err == AIO_AL_ERR_XRUN ? "underrun" : "suspended", pstDev->u32LogSkip);
            pstDev->u32LogSkip = 0;
        }
        aio_event_post(&pstDev->stEvents, AUDIO_EVENT_XRUN, (S32)(pstDev - g_stAo.astDev), AUDIO_ALL_CHANNELS, 1,
            s32Err);
        s32Ret = g_stAo.pstOps->pcm_recover(pstDev->pstPcm, s32Err);
        if (s32Ret == AIO_AL_OK)
            s32Ret = ao_dev_prefill(pstDev);
        if (s32Ret == AIO_AL_OK)
            return MPP_TRUE;
        s32Err = s32Ret;
    }

    AO_LOG_ERR("playback device lost (backend error %d)", s32Err);
    aio_event_post(&pstDev->stEvents, AUDIO_EVENT_DEVICE_LOST, (S32)(pstDev - g_stAo.astDev), AUDIO_ALL_CHANNELS, 0,
        s32Err);
    atomic_store(&pstDev->bLost, MPP_TRUE);
    for (c = 0; c < AO_MAX_CHN_NUM; c++) {
        AoChnCtx *pstChn = &pstDev->astChn[c];

        pthread_mutex_lock(&pstChn->stLock);
        if (pstChn->bEnabled) {
            pstChn->bLost = MPP_TRUE;
            pthread_cond_broadcast(&pstChn->stCond);
        }
        pthread_mutex_unlock(&pstChn->stLock);
    }

    return MPP_FALSE;
}

/* Monotonic time at which device frame u64Frame reaches the speaker. */
static U64 ao_dev_pts_for_frame(AoDevCtx *pstDev, U64 u64Frame) {
    const U64 u64Rate = (U64)pstDev->stAttr.eSampleRate;
    U64 u64Pts;

    pthread_mutex_lock(&pstDev->stPosLock);
    if (pstDev->bDelayValid && pstDev->bTsValid) {
        S64 s64Delta = (S64)u64Frame - (S64)pstDev->u64PlayedFrames;

        if (s64Delta >= 0)
            u64Pts = pstDev->u64StatusTsNs + (U64)s64Delta * 1000000000ULL / u64Rate;
        else
            u64Pts = pstDev->u64StatusTsNs - (U64)(-s64Delta) * 1000000000ULL / u64Rate;
    } else {
        u64Pts = aio_mono_ns();
    }
    pthread_mutex_unlock(&pstDev->stPosLock);

    return u64Pts;
}

static VOID *ao_playback_thread(VOID *pArg) {
    AoDevCtx *pstDev = (AoDevCtx *)pArg;
    const AioAlOps *pstOps = g_stAo.pstOps;
    const U32 u32Period = pstDev->stAttr.u32PtNumPerFrm;
    const U32 u32Ch = pstDev->stAttr.u32ChnCnt;
    char szName[16];
    S32 c;

    snprintf(szName, sizeof(szName), "mpp_ao%d", (S32)(pstDev - g_stAo.astDev));
    pthread_setname_np(pthread_self(), szName);

    while (atomic_load(&pstDev->bRun)) {
        BOOL bLost = MPP_FALSE;
        U32 u32Written = 0;
        S32 s32Ret;

        s32Ret = pstOps->pcm_wait(pstDev->pstPcm, u32Period, pstDev->s32WakeFd, AIO_WAIT_SLICE_MS);
        if (s32Ret == AIO_AL_ERR_TIMEOUT || s32Ret == AIO_AL_ERR_WAKE)
            continue;
        if (s32Ret != AIO_AL_OK) {
            if (!ao_dev_recover(pstDev, s32Ret))
                break;
            continue;
        }

        S32 s32DevId = (S32)(pstDev - g_stAo.astDev);
        U64 u64PtsNs;
        AudioTrackMode eTrack;
        float fGain;
        U32 u32Enabled = 0;
        S32 s32Single = -1;
        BOOL bDirect = MPP_FALSE;

        ao_dev_update_pos(pstDev);
        u64PtsNs = ao_dev_pts_for_frame(pstDev, pstDev->u64WrittenFrames);
        fGain = ao_dev_gain_step(pstDev, &eTrack);

        for (c = 0; c < AO_MAX_CHN_NUM; c++) {
            pthread_mutex_lock(&pstDev->astChn[c].stLock);
            if (pstDev->astChn[c].bEnabled) {
                u32Enabled++;
                s32Single = c;
            }
            pthread_mutex_unlock(&pstDev->astChn[c].stLock);
        }
        if (u32Enabled == 1 && fGain == 1.0f && eTrack == AUDIO_TRACK_NORMAL) {
            AoChnCtx *pstChn = &pstDev->astChn[s32Single];

            pthread_mutex_lock(&pstChn->stLock);
            if (ao_chn_passthrough(pstChn)) {
                BOOL bData = ao_chn_pull_pcm(pstChn, pstDev->pu8Out, u32Period, u32Ch, pstDev->eFormat);

                if (bData) {
                    pstChn->u64LastSubmitDevFrame = pstDev->u64WrittenFrames + u32Period;
                    pstChn->bDataSeen = MPP_TRUE;
                }
                bDirect = MPP_TRUE;
                if (aio_ref_has_readers(s32DevId, s32Single))
                    aio_ref_publish(s32DevId, s32Single, pstDev->pu8Out, u64PtsNs);
            }
            pthread_mutex_unlock(&pstChn->stLock);
        }
        if (!bDirect) {
            memset(pstDev->pfMix, 0, (size_t)u32Period * u32Ch * sizeof(float));
            for (c = 0; c < AO_MAX_CHN_NUM; c++) {
                AoChnCtx *pstChn = &pstDev->astChn[c];
                BOOL bData;

                pthread_mutex_lock(&pstChn->stLock);
                if (pstChn->bEnabled) {
                    bData = ao_chn_pull(pstChn, pstDev->pfMix, u32Period, u32Ch);
                    if (bData) {
                        pstChn->u64LastSubmitDevFrame = pstDev->u64WrittenFrames + u32Period;
                        pstChn->bDataSeen = MPP_TRUE;
                    }
                    if (aio_ref_has_readers(s32DevId, c)) {
                        /* Apply the same device track mode and gain that will
                         * be applied to pfMix so the reference matches the
                         * signal that actually reaches the speaker. */
                        aio_track_apply(eTrack, pstChn->pfChn, u32Period, u32Ch);
                        if (fGain != 1.0f) {
                            U32 r;

                            for (r = 0; r < u32Period * u32Ch; r++)
                                pstChn->pfChn[r] *= fGain;
                        }
                        aio_float_to_pcm(pstChn->pfChn, pstDev->pu8RefTmp, u32Period * u32Ch, pstDev->eFormat);
                        aio_ref_publish(s32DevId, c, pstDev->pu8RefTmp, u64PtsNs);
                    }
                }
                pthread_mutex_unlock(&pstChn->stLock);
            }

            aio_track_apply(eTrack, pstDev->pfMix, u32Period, u32Ch);
            if (fGain != 1.0f) {
                U32 i;

                for (i = 0; i < u32Period * u32Ch; i++)
                    pstDev->pfMix[i] *= fGain;
            }
            aio_float_to_pcm(pstDev->pfMix, pstDev->pu8Out, u32Period * u32Ch, pstDev->eFormat);
        }

        /* The frame has left the channel queue: all of it gets written, across
         * a recovery if need be, unless the device is being disabled or is lost. */
        while (u32Written < u32Period && atomic_load(&pstDev->bRun)) {
            s32Ret = pstOps->pcm_write(pstDev->pstPcm, pstDev->pu8Out + (size_t)u32Written * pstDev->u32FrameBytes,
                u32Period - u32Written);
            if (s32Ret > 0) {
                u32Written += (U32)s32Ret;
                continue;
            }
            if (s32Ret == AIO_AL_ERR_AGAIN || s32Ret == 0)
                s32Ret = pstOps->pcm_wait(pstDev->pstPcm, u32Period - u32Written, pstDev->s32WakeFd,
                    AIO_WAIT_SLICE_MS);
            if (s32Ret == AIO_AL_OK || s32Ret == AIO_AL_ERR_TIMEOUT || s32Ret == AIO_AL_ERR_WAKE)
                continue;
            if (!ao_dev_recover(pstDev, s32Ret)) {
                bLost = MPP_TRUE;
                break;
            }
        }
        if (bLost)
            break;
        if (u32Written == u32Period) {
            pstDev->u64WrittenFrames += u32Period;
            ao_dev_update_pos(pstDev);
            ao_dev_check_drain(pstDev);
        }
    }

    return NULL;
}

/* ======================== Channel / Device Teardown ======================== */

static VOID ao_chn_release_resources(AoChnCtx *pstChn) {
    U32 c;

    ao_dec_release_locked(pstChn);
    if (pstChn->s32SpaceFd >= 0) {
        close(pstChn->s32SpaceFd);
        pstChn->s32SpaceFd = -1;
        pstChn->bSpaceSignaled = MPP_FALSE;
    }
    if (pstChn->bVqeBuilt) {
        for (c = 0; c < AUDIO_MAX_PCM_CHANNELS; c++)
            aio_vqe_destroy(&pstChn->astVqe[c]);
        pstChn->bVqeBuilt = MPP_FALSE;
    }
    free(pstChn->pfMono);
    pstChn->pfMono = NULL;
    free(pstChn->pfConv);
    pstChn->pfConv = NULL;
    free(pstChn->pfChn);
    pstChn->pfChn = NULL;
    free(pstChn->pu8Queue);
    pstChn->pu8Queue = NULL;
    pstChn->u32QueueCnt = 0;
    pstChn->u32QueueHead = 0;
    aio_resampler_destroy(pstChn->pstRs);
    pstChn->pstRs = NULL;
    free(pstChn->pfIn);
    pstChn->pfIn = NULL;
    free(pstChn->pfFifo);
    pstChn->pfFifo = NULL;
    pstChn->u32FifoLen = 0;
}

static VOID ao_chn_disable(AoChnCtx *pstChn) {
    pthread_mutex_lock(&pstChn->stLock);
    if (pstChn->bEnabled) {
        pstChn->bEnabled = MPP_FALSE;
        pthread_cond_broadcast(&pstChn->stCond);
        while (pstChn->u32Waiters > 0 || pstChn->u32DecWaiters > 0)
            pthread_cond_wait(&pstChn->stCond, &pstChn->stLock);
        ao_chn_release_resources(pstChn);
        aio_ref_deactivate((S32)pstChn->u32DevId, (S32)pstChn->u32ChnId);
    }
    pthread_mutex_unlock(&pstChn->stLock);
}

static VOID ao_dev_close(AoDevCtx *pstDev) {
    if (pstDev->pstPcm != NULL) {
        g_stAo.pstOps->pcm_stop(pstDev->pstPcm);
        g_stAo.pstOps->pcm_close(pstDev->pstPcm);
        pstDev->pstPcm = NULL;
    }
    if (pstDev->s32WakeFd >= 0) {
        close(pstDev->s32WakeFd);
        pstDev->s32WakeFd = -1;
    }
    free(pstDev->pu8Out);
    pstDev->pu8Out = NULL;
    free(pstDev->pu8Silence);
    pstDev->pu8Silence = NULL;
    free(pstDev->pfMix);
    pstDev->pfMix = NULL;
    free(pstDev->pu8RefTmp);
    pstDev->pu8RefTmp = NULL;
}

static VOID ao_dev_disable(AoDevCtx *pstDev) {
    uint64_t u64One = 1;
    S32 c;

    atomic_store(&pstDev->bRun, MPP_FALSE);
    if (write(pstDev->s32WakeFd, &u64One, sizeof(u64One)) < 0)
        AO_LOG_WARN("wake fd write failed: %s", strerror(errno));
    pthread_join(pstDev->stThread, NULL);

    for (c = 0; c < AO_MAX_CHN_NUM; c++)
        ao_chn_disable(&pstDev->astChn[c]);
    ao_dev_close(pstDev);
    aio_event_close(&pstDev->stEvents);
    pstDev->bEnabled = MPP_FALSE;
}

static VOID ao_dev_reset_cfg(AoDevCtx *pstDev) {
    S32 c;

    pstDev->bAttrSet = MPP_FALSE;
    pstDev->bSpkSet = MPP_FALSE;
    memset(&pstDev->stAttr, 0, sizeof(pstDev->stAttr));
    memset(&pstDev->stSpk, 0, sizeof(pstDev->stSpk));
    pthread_mutex_lock(&pstDev->stGainLock);
    pstDev->s32VolumeDb = 0;
    pstDev->bMute = MPP_FALSE;
    memset(&pstDev->stFade, 0, sizeof(pstDev->stFade));
    pstDev->eTrackMode = AUDIO_TRACK_NORMAL;
    pstDev->fGain = 1.0f;
    pstDev->fGainTarget = 1.0f;
    pstDev->fGainStep = 0.0f;
    pstDev->u32GainLeft = 0;
    pthread_mutex_unlock(&pstDev->stGainLock);
    pstDev->u64WrittenFrames = 0;
    pstDev->u64PlayedFrames = 0;
    pstDev->bDelayValid = MPP_FALSE;
    pstDev->u64StatusTsNs = 0;
    pstDev->bTsValid = MPP_FALSE;
    for (c = 0; c < AO_MAX_CHN_NUM; c++) {
        pthread_mutex_lock(&pstDev->astChn[c].stLock);
        pstDev->astChn[c].bReSmp = MPP_FALSE;
        pstDev->astChn[c].bVqeCfg = MPP_FALSE;
        memset(&pstDev->astChn[c].stVqeCfg, 0, sizeof(pstDev->astChn[c].stVqeCfg));
        pstDev->astChn[c].u32ParamQueueFrames = 0;
        pstDev->astChn[c].u32MaxQueueMs = 0;
        pstDev->astChn[c].u32MapCount = 0;
        memset(pstDev->astChn[c].as32Map, 0, sizeof(pstDev->astChn[c].as32Map));
        pstDev->astChn[c].s32VolDb = 0;
        pstDev->astChn[c].bMuteTarget = MPP_FALSE;
        aio_gain_set(&pstDev->astChn[c].stVolume, 0, 0);
        aio_gain_set(&pstDev->astChn[c].stMute, 0, 0);
        pstDev->astChn[c].bDecEnabled = MPP_FALSE;
        pstDev->astChn[c].bDecPtsSet = MPP_FALSE;
        pstDev->astChn[c].bDecResetPending = MPP_FALSE;
        pthread_mutex_unlock(&pstDev->astChn[c].stLock);
    }
}

/* ======================== Module / Device ======================== */

S32 AO_Init(VOID) {
    S32 ret, d;

    pthread_once(&g_stAoOnce, ao_init_once);
    pthread_mutex_lock(&g_stAo.stCtlLock);
    if (atomic_load(&g_stAo.bInited))
        AO_CTL_LEAVE(SYS_ERR_OK);

    ret = aio_backend_acquire(&g_stAo.pstOps);
    if (ret != SYS_ERR_OK)
        AO_CTL_LEAVE(ret);
    for (d = 0; d < AO_MAX_DEV_NUM; d++)
        ao_dev_reset_cfg(&g_stAo.astDev[d]);
    atomic_store(&g_stAo.bInited, MPP_TRUE);

    AO_CTL_LEAVE(SYS_ERR_OK);
}

S32 AO_DeInit(VOID) {
    S32 d;

    pthread_once(&g_stAoOnce, ao_init_once);
    pthread_mutex_lock(&g_stAo.stCtlLock);
    if (!atomic_load(&g_stAo.bInited))
        AO_CTL_LEAVE(SYS_ERR_OK);

    for (d = 0; d < AO_MAX_DEV_NUM; d++) {
        if (g_stAo.astDev[d].bEnabled) {
            AO_LOG_ERR("dev %d is still enabled", d);
            AO_CTL_LEAVE(SYS_ERR_BUSY);
        }
    }
    atomic_store(&g_stAo.bInited, MPP_FALSE);
    for (d = 0; d < AO_MAX_DEV_NUM; d++)
        ao_dev_reset_cfg(&g_stAo.astDev[d]);
    pthread_mutex_lock(&g_stAoDecLock);
    memset(g_astAoDec, 0, sizeof(g_astAoDec));
    pthread_mutex_unlock(&g_stAoDecLock);
    aio_backend_release();
    g_stAo.pstOps = NULL;

    AO_CTL_LEAVE(SYS_ERR_OK);
}

S32 AO_SetDevAttr(AO_DEV AoDev, const AioDevAttrS *pstDevAttr) {
    AudioPcmFormat eFormat;
    AoDevCtx *pstDev;
    S32 ret;

    AO_CHECK_INIT();
    AO_CHECK_DEV(AoDev);
    AO_CHECK_POINTER(pstDevAttr);
    ret = ao_ctl_enter();
    if (ret != SYS_ERR_OK)
        return ret;

    pstDev = &g_stAo.astDev[AoDev];
    if (pstDev->bEnabled) {
        AO_LOG_ERR("dev %d is enabled, attribute is read-only", AoDev);
        AO_CTL_LEAVE(SYS_ERR_BUSY);
    }
    ret = aio_check_dev_attr("ao", pstDevAttr, &eFormat);
    if (ret != SYS_ERR_OK)
        AO_CTL_LEAVE(ret);
    pstDev->stAttr = *pstDevAttr;
    pstDev->eFormat = eFormat;
    pstDev->bAttrSet = MPP_TRUE;

    AO_CTL_LEAVE(SYS_ERR_OK);
}

S32 AO_GetDevAttr(AO_DEV AoDev, AioDevAttrS *pstDevAttr) {
    AoDevCtx *pstDev;
    S32 ret;

    AO_CHECK_INIT();
    AO_CHECK_DEV(AoDev);
    AO_CHECK_POINTER(pstDevAttr);
    ret = ao_ctl_enter();
    if (ret != SYS_ERR_OK)
        return ret;

    pstDev = &g_stAo.astDev[AoDev];
    if (!pstDev->bAttrSet) {
        AO_LOG_ERR("dev %d has no attribute yet", AoDev);
        AO_CTL_LEAVE(SYS_ERR_INVAL);
    }
    *pstDevAttr = pstDev->stAttr;

    AO_CTL_LEAVE(SYS_ERR_OK);
}

S32 AO_SetSpkAttr(AO_DEV AoDev, const SpkAttrS *pstSpkAttr) {
    AoDevCtx *pstDev;
    S32 ret;

    AO_CHECK_INIT();
    AO_CHECK_DEV(AoDev);
    AO_CHECK_POINTER(pstSpkAttr);
    ret = ao_ctl_enter();
    if (ret != SYS_ERR_OK)
        return ret;

    pstDev = &g_stAo.astDev[AoDev];
    if (pstDev->bEnabled) {
        AO_LOG_ERR("dev %d is enabled, SPK routing cannot change", AoDev);
        AO_CTL_LEAVE(SYS_ERR_INVAL);
    }
    if (pstSpkAttr->stSpkAttr.s32Dev < 0 || pstSpkAttr->stSpkAttr.s32Chns < 1 ||
        pstSpkAttr->stSpkAttr.s32Chns > (S32)AUDIO_MAX_PCM_CHANNELS) {
        AO_LOG_ERR("invalid SPK routing: card %d, %d channel(s)", pstSpkAttr->stSpkAttr.s32Dev,
            pstSpkAttr->stSpkAttr.s32Chns);
        AO_CTL_LEAVE(SYS_ERR_INVAL);
    }
    pstDev->stSpk = *pstSpkAttr;
    pstDev->bSpkSet = MPP_TRUE;

    AO_CTL_LEAVE(SYS_ERR_OK);
}

S32 AO_GetSpkAttr(AO_DEV AoDev, SpkAttrS *pstSpkAttr) {
    AoDevCtx *pstDev;
    S32 ret;

    AO_CHECK_INIT();
    AO_CHECK_DEV(AoDev);
    AO_CHECK_POINTER(pstSpkAttr);
    ret = ao_ctl_enter();
    if (ret != SYS_ERR_OK)
        return ret;

    pstDev = &g_stAo.astDev[AoDev];
    if (pstDev->bSpkSet) {
        *pstSpkAttr = pstDev->stSpk;
    } else {
        memset(pstSpkAttr, 0, sizeof(*pstSpkAttr));
        pstSpkAttr->stSpkAttr.s32Chns = 1;
    }

    AO_CTL_LEAVE(SYS_ERR_OK);
}

S32 AO_EnableDev(AO_DEV AoDev) {
    AioAlPcmCfg stCfg, stActual;
    AoDevCtx *pstDev;
    S32 ret, s32AlRet;

    AO_CHECK_INIT();
    AO_CHECK_DEV(AoDev);
    ret = ao_ctl_enter();
    if (ret != SYS_ERR_OK)
        return ret;

    pstDev = &g_stAo.astDev[AoDev];
    if (pstDev->bEnabled)
        AO_CTL_LEAVE(SYS_ERR_OK);
    if (!pstDev->bAttrSet) {
        AO_LOG_ERR("dev %d: call AO_SetDevAttr first", AoDev);
        AO_CTL_LEAVE(SYS_ERR_INVAL);
    }
    if (pstDev->bSpkSet && (U32)pstDev->stSpk.stSpkAttr.s32Chns != pstDev->stAttr.u32ChnCnt) {
        AO_LOG_ERR("dev %d: SPK routing has %d channel(s) but u32ChnCnt is %u", AoDev,
            pstDev->stSpk.stSpkAttr.s32Chns, pstDev->stAttr.u32ChnCnt);
        AO_CTL_LEAVE(SYS_ERR_INVAL);
    }

    memset(&stCfg, 0, sizeof(stCfg));
    stCfg.eDir = AIO_AL_DIR_PLAYBACK;
    stCfg.s32Card = pstDev->bSpkSet ? pstDev->stSpk.stSpkAttr.s32Dev : 0;
    stCfg.u32Rate = (U32)pstDev->stAttr.eSampleRate;
    stCfg.u32Channels = pstDev->stAttr.u32ChnCnt;
    stCfg.ePcmFormat = pstDev->eFormat;
    stCfg.u32PeriodFrames = pstDev->stAttr.u32PtNumPerFrm;
    stCfg.u32BufferFrames = pstDev->stAttr.u32FrmNum * pstDev->stAttr.u32PtNumPerFrm;
    stActual = stCfg;

    s32AlRet = g_stAo.pstOps->pcm_open(&stCfg, &pstDev->pstPcm, &stActual);
    if (s32AlRet != AIO_AL_OK) {
        pstDev->pstPcm = NULL;
        AO_LOG_ERR("dev %d: cannot open playback card %d (%u Hz, %u ch, format %d): backend error %d", AoDev,
            stCfg.s32Card, stCfg.u32Rate, stCfg.u32Channels, (S32)stCfg.ePcmFormat, s32AlRet);
        AO_CTL_LEAVE(aio_backend_err_to_sys(s32AlRet));
    }
    /* The card takes a hardware period at a time: what is queued has to
     * last that long between two wake-ups, see aio_min_device_frames(). */
    if (stActual.u32BufferFrames < aio_min_device_frames(stActual.u32PeriodFrames, stCfg.u32PeriodFrames)) {
        AO_LOG_ERR("dev %d: the card plays in periods of %u frames, which needs %u frames queued but u32FrmNum x "
            "u32PtNumPerFrm allows %u; raise u32FrmNum or u32PtNumPerFrm",
            AoDev, stActual.u32PeriodFrames,
            aio_min_device_frames(stActual.u32PeriodFrames, stCfg.u32PeriodFrames), stActual.u32BufferFrames);
        ao_dev_close(pstDev);
        AO_CTL_LEAVE(SYS_ERR_INVAL);
    }

    pstDev->u32FrameBytes = stCfg.u32Channels * aio_format_bytes(stCfg.ePcmFormat);
    pstDev->u32Prefill = stActual.u32BufferFrames;
    pstDev->pu8Out = (U8 *)calloc(stCfg.u32PeriodFrames, pstDev->u32FrameBytes);
    pstDev->pu8Silence = (U8 *)calloc(stCfg.u32PeriodFrames, pstDev->u32FrameBytes);
    pstDev->pfMix = (float *)calloc((size_t)stCfg.u32PeriodFrames * stCfg.u32Channels, sizeof(float));
    pstDev->pu8RefTmp = (U8 *)calloc(stCfg.u32PeriodFrames, pstDev->u32FrameBytes);
    pstDev->s32WakeFd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (pstDev->pu8Out == NULL || pstDev->pu8Silence == NULL || pstDev->pfMix == NULL ||
        pstDev->pu8RefTmp == NULL || pstDev->s32WakeFd < 0) {
        AO_LOG_ERR("dev %d: out of memory", AoDev);
        ao_dev_close(pstDev);
        AO_CTL_LEAVE(SYS_ERR_NOMEM);
    }
    aio_fill_silence(pstDev->pu8Silence, stCfg.u32PeriodFrames * stCfg.u32Channels, stCfg.ePcmFormat);

    pstDev->u64EventEpoch++;
    ret = aio_event_open(&pstDev->stEvents, pstDev->u64EventEpoch);
    if (ret != SYS_ERR_OK) {
        AO_LOG_ERR("dev %d: cannot create the event queue", AoDev);
        ao_dev_close(pstDev);
        AO_CTL_LEAVE(ret);
    }
    pstDev->u64WrittenFrames = 0;
    pstDev->u64PlayedFrames = 0;
    pstDev->bDelayValid = MPP_FALSE;
    pthread_mutex_lock(&pstDev->stGainLock);
    pstDev->fGain = aio_db_to_linear(pstDev->s32VolumeDb) * (pstDev->bMute ? 0.0f : 1.0f);
    pstDev->fGainTarget = pstDev->fGain;
    pstDev->u32GainLeft = 0;
    pthread_mutex_unlock(&pstDev->stGainLock);
    atomic_store(&pstDev->u64Xruns, 0);
    atomic_store(&pstDev->bLost, MPP_FALSE);
    atomic_store(&pstDev->bRun, MPP_TRUE);

    s32AlRet = ao_dev_prefill(pstDev);
    if (s32AlRet != AIO_AL_OK) {
        AO_LOG_ERR("dev %d: cannot start playback: backend error %d", AoDev, s32AlRet);
        aio_event_close(&pstDev->stEvents);
        ao_dev_close(pstDev);
        AO_CTL_LEAVE(aio_backend_err_to_sys(s32AlRet));
    }
    if (pthread_create(&pstDev->stThread, NULL, ao_playback_thread, pstDev) != 0) {
        AO_LOG_ERR("dev %d: cannot create playback thread", AoDev);
        aio_event_close(&pstDev->stEvents);
        ao_dev_close(pstDev);
        AO_CTL_LEAVE(SYS_ERR_NOMEM);
    }
    pstDev->bEnabled = MPP_TRUE;
    AO_LOG_INFO("dev %d enabled: card %d, %u Hz, %u ch, format %d, frame %u, device period %u, start level %u", AoDev,
        stCfg.s32Card, stCfg.u32Rate, stCfg.u32Channels, (S32)stCfg.ePcmFormat, stCfg.u32PeriodFrames,
        stActual.u32PeriodFrames, stActual.u32BufferFrames);

    AO_CTL_LEAVE(SYS_ERR_OK);
}

S32 AO_DisableDev(AO_DEV AoDev) {
    AoDevCtx *pstDev;
    S32 ret;

    AO_CHECK_INIT();
    AO_CHECK_DEV(AoDev);
    ret = ao_ctl_enter();
    if (ret != SYS_ERR_OK)
        return ret;

    pstDev = &g_stAo.astDev[AoDev];
    if (pstDev->bEnabled) {
        ao_dev_disable(pstDev);
        AO_LOG_INFO("dev %d disabled", AoDev);
    }

    AO_CTL_LEAVE(SYS_ERR_OK);
}

/* ======================== Channel ======================== */

S32 AO_EnableChn(AO_DEV AoDev, AO_CHN AoChn) {
    U32 u32DevRate, u32InRate, u32InFrames, u32Period, u32Ch;
    AoDevCtx *pstDev;
    AoChnCtx *pstChn;
    S32 ret, c;

    AO_CHECK_INIT();
    AO_CHECK_DEV(AoDev);
    AO_CHECK_CHN(AoChn);
    ret = ao_ctl_enter();
    if (ret != SYS_ERR_OK)
        return ret;

    pstDev = &g_stAo.astDev[AoDev];
    pstChn = &pstDev->astChn[AoChn];
    if (!pstDev->bEnabled) {
        AO_LOG_ERR("dev %d is not enabled", AoDev);
        AO_CTL_LEAVE(SYS_ERR_NOT_INIT);
    }
    if (atomic_load(&pstDev->bLost)) {
        AO_LOG_ERR("dev %d was lost, disable and enable it again", AoDev);
        AO_CTL_LEAVE(SYS_ERR_NOT_FOUND);
    }
    /* bEnabled only changes under the control lock, which is held here. */
    if (pstChn->bEnabled)
        AO_CTL_LEAVE(SYS_ERR_OK);

    u32Period = pstDev->stAttr.u32PtNumPerFrm;
    u32Ch = pstDev->stAttr.u32ChnCnt;
    u32DevRate = (U32)pstDev->stAttr.eSampleRate;

    pthread_mutex_lock(&pstChn->stLock);
    /* Looked at again under the channel lock: the playback thread raises the
     * flag before it tells the enabled channels, each under this lock, so a
     * channel that is enabled from here on cannot miss the loss. */
    if (atomic_load(&pstDev->bLost)) {
        pthread_mutex_unlock(&pstChn->stLock);
        AO_LOG_ERR("dev %d was lost, disable and enable it again", AoDev);
        AO_CTL_LEAVE(SYS_ERR_NOT_FOUND);
    }
    u32InRate = pstChn->bReSmp ? (U32)pstChn->eReSmpRate : u32DevRate;
    u32InFrames = u32Period;
    if (u32InRate != u32DevRate) {
        u32InFrames = aio_scale_frames(u32Period, u32DevRate, u32InRate);
        if (!aio_format_resamplable(pstDev->eFormat)) {
            AO_LOG_ERR("chn %d: pcm format %d cannot be resampled", AoChn, (S32)pstDev->eFormat);
            ret = SYS_ERR_INVAL;
        } else if (u32InFrames < 1 || u32InFrames > MAX_AIO_POINT_NUM ||
            (U64)u32InFrames * pstDev->u32FrameBytes > MAX_AUDIO_FRAME_LEN) {
            AO_LOG_ERR("chn %d: %u Hz -> %u Hz needs a frame of %u points, out of range", AoChn, u32InRate,
                u32DevRate, u32InFrames);
            ret = SYS_ERR_INVAL;
        }
    }
    if (ret != SYS_ERR_OK) {
        pthread_mutex_unlock(&pstChn->stLock);
        AO_CTL_LEAVE(ret);
    }

    if (pstChn->u32MapCount != 0) {
        U32 i;

        if (pstChn->u32MapCount != u32Ch || pstDev->eTrackMode != AUDIO_TRACK_NORMAL) {
            pthread_mutex_unlock(&pstChn->stLock);
            AO_LOG_ERR("chn %d: a channel map needs %u entries and track mode NORMAL", AoChn, u32Ch);
            AO_CTL_LEAVE(SYS_ERR_INVAL);
        }
        for (i = 0; i < pstChn->u32MapCount; i++) {
            if (pstChn->as32Map[i] < -1 || pstChn->as32Map[i] >= (S32)u32Ch) {
                pthread_mutex_unlock(&pstChn->stLock);
                AO_LOG_ERR("chn %d: map entry %u (%d) is out of range", AoChn, i, pstChn->as32Map[i]);
                AO_CTL_LEAVE(SYS_ERR_INVAL);
            }
        }
        pstChn->bMap = MPP_TRUE;
    } else {
        pstChn->bMap = MPP_FALSE;
    }
    if (pstChn->bVqeCfg && pstChn->stVqeCfg.u32OpenMask != 0 && !aio_format_resamplable(pstDev->eFormat)) {
        pthread_mutex_unlock(&pstChn->stLock);
        AO_LOG_ERR("chn %d: VQE needs a float-capable pcm format, not %d", AoChn, (S32)pstDev->eFormat);
        AO_CTL_LEAVE(SYS_ERR_INVAL);
    }

    pstChn->u32FrameBytes = u32InFrames * pstDev->u32FrameBytes;
    pstChn->u32QueueCap = pstChn->u32ParamQueueFrames != 0 ? pstChn->u32ParamQueueFrames :
        AIO_AO_QUEUE_FACTOR * pstDev->stAttr.u32FrmNum;
    if (pstChn->u32MaxQueueMs != 0) {
        U32 u32Limit = (U32)(((U64)pstChn->u32MaxQueueMs * u32InRate) / (1000ULL * u32InFrames));

        if (u32Limit < 1)
            u32Limit = 1;
        if (pstChn->u32QueueCap > u32Limit)
            pstChn->u32QueueCap = u32Limit;
    }
    pstChn->pu8Queue = (U8 *)calloc(pstChn->u32QueueCap, pstChn->u32FrameBytes);
    pstChn->pfChn = (float *)calloc((size_t)u32Period * u32Ch, sizeof(float));
    if (u32InRate != u32DevRate) {
        pstChn->pstRs = aio_resampler_create(u32InRate, u32DevRate, u32Ch, u32InFrames);
        pstChn->pfIn = (float *)calloc((size_t)u32InFrames * u32Ch, sizeof(float));
        if (pstChn->pstRs != NULL) {
            /* Room for a period, the frame that completes it and a flushed tail. */
            pstChn->u32FifoCap = u32Period + 2 * aio_resampler_max_out(pstChn->pstRs, u32InFrames) +
                2 * aio_resampler_max_out(pstChn->pstRs, aio_resampler_delay(pstChn->pstRs)) + 16;
            pstChn->pfFifo = (float *)calloc((size_t)pstChn->u32FifoCap * u32Ch, sizeof(float));
        }
    }
    /* The resampler path converts into it as well, so it is always needed. */
    pstChn->pfConv = (float *)calloc((size_t)u32InFrames * u32Ch, sizeof(float));
    pstChn->bVqeBuilt = MPP_FALSE;
    if (pstChn->bVqeCfg && pstChn->stVqeCfg.u32OpenMask != 0) {
        S32 i;

        pstChn->pfMono = (float *)calloc(u32InFrames, sizeof(float));
        pstChn->bVqeBuilt = MPP_TRUE;
        for (i = 0; i < (S32)u32Ch; i++) {
            ret = aio_vqe_init_ao(&pstChn->astVqe[i], u32InRate, pstChn->stVqeCfg.u32OpenMask, &pstChn->stVqeCfg);
            if (ret != SYS_ERR_OK) {
                while (--i >= 0)
                    aio_vqe_destroy(&pstChn->astVqe[i]);
                pstChn->bVqeBuilt = MPP_FALSE;
                break;
            }
        }
    }
    if (pstChn->pu8Queue == NULL || pstChn->pfChn == NULL || pstChn->pfConv == NULL ||
        (pstChn->bVqeBuilt && pstChn->pfMono == NULL) ||
        (u32InRate != u32DevRate && (pstChn->pstRs == NULL || pstChn->pfIn == NULL || pstChn->pfFifo == NULL))) {
        AO_LOG_ERR("chn %d: out of memory", AoChn);
        ao_chn_release_resources(pstChn);
        pthread_mutex_unlock(&pstChn->stLock);
        AO_CTL_LEAVE(SYS_ERR_NOMEM);
    }
    pstChn->s32SpaceFd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (pstChn->s32SpaceFd < 0) {
        AO_LOG_ERR("chn %d: cannot create the queue-space fd", AoChn);
        ao_chn_release_resources(pstChn);
        pthread_mutex_unlock(&pstChn->stLock);
        AO_CTL_LEAVE(SYS_ERR_NOMEM);
    }

    pstChn->u64Epoch++;
    pstChn->eFormat = pstDev->eFormat;
    pstChn->u32Channels = u32Ch;
    pstChn->u32InChannels = u32Ch;
    pstChn->u32OutChannels = u32Ch;
    pstChn->u32InRate = u32InRate;
    pstChn->u32InFrames = u32InFrames;
    pstChn->u32QueueHead = 0;
    pstChn->u32QueueCnt = 0;
    pstChn->u32FifoLen = 0;
    pstChn->bRsDirty = MPP_FALSE;
    pstChn->bPlaying = MPP_FALSE;
    pstChn->bActive = MPP_FALSE;
    pstChn->u64Underruns = 0;
    pstChn->u32PeakQueued = 0;
    pstChn->bLost = MPP_FALSE;
    pstChn->bPaused = MPP_FALSE;
    pstChn->bDraining = MPP_FALSE;
    pstChn->bDrainAborted = MPP_FALSE;
    pstChn->bInputEnded = MPP_FALSE;
    pstChn->u64Accepted = 0;
    pstChn->u64Mixed = 0;
    pstChn->u64Submitted = 0;
    pstChn->u64Played = 0;
    pstChn->u64LastSubmitDevFrame = 0;
    pstChn->u64FirstPtsNs = 0;
    pstChn->bPtsSet = MPP_FALSE;
    pstChn->bDataSeen = MPP_FALSE;
    aio_gain_set(&pstChn->stVolume, pstChn->s32VolDb, 0);
    aio_gain_set(&pstChn->stMute, pstChn->bMuteTarget ? AIO_VOLUME_MIN_DB : 0, 0);
    pstChn->bSpaceSignaled = MPP_FALSE;
    ao_chn_sync_space_fd(pstChn);
    pstChn->bDecEnabled = MPP_FALSE;
    pstChn->bDecPlugin = MPP_FALSE;
    pstChn->s32DecHandle = 0;
    memset(&pstChn->stDecPlugin, 0, sizeof(pstChn->stDecPlugin));
    pstChn->pDecCtx = NULL;
    pstChn->u32DecBufCap = 0;
    pstChn->u32DecLen = 0;
    pstChn->u32StageLen = 0;
    pstChn->u32DecTmpLen = 0;
    pstChn->u32DecTmpPos = 0;
    pstChn->u32DecWaiters = 0;
    pstChn->u64DecPtsNs = 0;
    pstChn->bDecPtsSet = MPP_FALSE;
    pstChn->bDecResetPending = MPP_FALSE;
    pstChn->bEnabled = MPP_TRUE;
    pthread_mutex_unlock(&pstChn->stLock);
    {
        AioRefGeom stRef;

        memset(&stRef, 0, sizeof(stRef));
        stRef.eFormat = pstDev->eFormat;
        stRef.eBitWidth = pstDev->stAttr.eBitWidth;
        stRef.eSoundMode = pstDev->stAttr.eSoundMode;
        stRef.u32Rate = (U32)pstDev->stAttr.eSampleRate;
        stRef.u32Channels = u32Ch;
        stRef.u32Frames = u32Period;
        stRef.u32SlotBytes = u32Period * pstDev->u32FrameBytes;
        aio_ref_activate(AoDev, AoChn, &stRef);
    }
    AO_LOG_INFO("dev %d chn %d enabled: %u Hz, %u points per frame, queue of %u frames", AoDev, AoChn, u32InRate,
        u32InFrames, pstChn->u32QueueCap);

    AO_CTL_LEAVE(SYS_ERR_OK);
}

S32 AO_DisableChn(AO_DEV AoDev, AO_CHN AoChn) {
    S32 ret;

    AO_CHECK_INIT();
    AO_CHECK_DEV(AoDev);
    AO_CHECK_CHN(AoChn);
    ret = ao_ctl_enter();
    if (ret != SYS_ERR_OK)
        return ret;

    {
        AoChnCtx *pstChn = &g_stAo.astDev[AoDev].astChn[AoChn];
        BOOL bDec;

        pthread_mutex_lock(&pstChn->stLock);
        bDec = pstChn->bDecEnabled;
        pthread_mutex_unlock(&pstChn->stLock);
        if (bDec) {
            AO_LOG_ERR("dev %d chn %d: decoder still attached", AoDev, AoChn);
            AO_CTL_LEAVE(SYS_ERR_BUSY);
        }
    }
    ao_chn_disable(&g_stAo.astDev[AoDev].astChn[AoChn]);

    AO_CTL_LEAVE(SYS_ERR_OK);
}

S32 AO_QueryChnStat(AO_DEV AoDev, AO_CHN AoChn, AoChnStateS *pstStatus) {
    AoChnCtx *pstChn;

    AO_CHECK_INIT();
    AO_CHECK_DEV(AoDev);
    AO_CHECK_CHN(AoChn);
    AO_CHECK_POINTER(pstStatus);
    pthread_once(&g_stAoOnce, ao_init_once);

    pstChn = &g_stAo.astDev[AoDev].astChn[AoChn];
    pthread_mutex_lock(&pstChn->stLock);
    if (!pstChn->bEnabled) {
        pthread_mutex_unlock(&pstChn->stLock);
        AO_LOG_ERR("dev %d chn %d is not enabled", AoDev, AoChn);
        return SYS_ERR_NOT_INIT;
    }
    memset(pstStatus, 0, sizeof(*pstStatus));
    pstStatus->u32ChnTotalNum = pstChn->u32QueueCap;
    pstStatus->u32ChnFreeNum = pstChn->u32QueueCap - pstChn->u32QueueCnt;
    pstStatus->u32ChnBusyNum = pstChn->u32QueueCnt;
    pstStatus->u32PeakQueuedFrames = pstChn->u32PeakQueued;
    pstStatus->u32ValidMask = AUDIO_STATS_QUEUE | AUDIO_STATS_UNDERRUN;
    pstStatus->u64Epoch = pstChn->u64Epoch;
    pstStatus->u64UnderrunPeriods = pstChn->u64Underruns;
    pthread_mutex_unlock(&pstChn->stLock);

    return SYS_ERR_OK;
}

/* ======================== Playback ======================== */

static BOOL ao_frame_matches(const AoChnCtx *pstChn, const AudioFrameS *pstData) {
    AudioPcmFormat eFormat;

    if (aio_resolve_format(pstData->eBitWidth, pstData->ePcmFormat, &eFormat) != SYS_ERR_OK ||
        eFormat != pstChn->eFormat)
        return MPP_FALSE;
    if ((U32)pstData->eSampleRate != pstChn->u32InRate || pstData->s32Channels != (S32)pstChn->u32Channels ||
        pstData->eSoundMode != aio_sound_mode(pstChn->u32Channels))
        return MPP_FALSE;
    if (pstData->u32Len != pstChn->u32FrameBytes || (pstData->u32Flags & ~(U32)AUDIO_FRAME_DISCONTINUITY) != 0)
        return MPP_FALSE;

    return MPP_TRUE;
}

S32 AO_SendFrame(AO_DEV AoDev, AO_CHN AoChn, const AudioFrameS *pstData, S32 s32MilliSec) {
    struct timespec stDeadline;
    BOOL bTimedOut = MPP_FALSE;
    AoChnCtx *pstChn;
    S32 ret;

    AO_CHECK_INIT();
    AO_CHECK_DEV(AoDev);
    AO_CHECK_CHN(AoChn);
    AO_CHECK_POINTER(pstData);
    AO_CHECK_POINTER(pstData->pu8Data);
    if (s32MilliSec < AIO_BLOCK_INFINITE) {
        AO_LOG_ERR("invalid timeout %d", s32MilliSec);
        return SYS_ERR_INVAL;
    }
    pthread_once(&g_stAoOnce, ao_init_once);
    if (s32MilliSec > 0)
        aio_deadline(&stDeadline, s32MilliSec);

    pstChn = &g_stAo.astDev[AoDev].astChn[AoChn];
    pthread_mutex_lock(&pstChn->stLock);
    if (!pstChn->bEnabled) {
        pthread_mutex_unlock(&pstChn->stLock);
        AO_LOG_ERR("dev %d chn %d is not enabled", AoDev, AoChn);
        return SYS_ERR_NOT_INIT;
    }
    if (pstChn->bDecEnabled) {
        pthread_mutex_unlock(&pstChn->stLock);
        AO_LOG_ERR("dev %d chn %d has a decoder attached, use AO_SendStream", AoDev, AoChn);
        return SYS_ERR_INVAL;
    }
    if (pstChn->bDraining || pstChn->bInputEnded) {
        pthread_mutex_unlock(&pstChn->stLock);
        AO_LOG_ERR("dev %d chn %d is draining or ended, no new input", AoDev, AoChn);
        return SYS_ERR_BUSY;
    }
    if (!ao_frame_matches(pstChn, pstData)) {
        AO_LOG_ERR("dev %d chn %d: frame (%d Hz, %d ch, format %d/%d, %u bytes) does not match the channel "
            "(%u Hz, %u ch, format %d, %u bytes)",
            AoDev, AoChn, (S32)pstData->eSampleRate, pstData->s32Channels, (S32)pstData->eBitWidth,
            (S32)pstData->ePcmFormat, pstData->u32Len, pstChn->u32InRate, pstChn->u32Channels, (S32)pstChn->eFormat,
            pstChn->u32FrameBytes);
        pthread_mutex_unlock(&pstChn->stLock);
        return SYS_ERR_INVAL;
    }

    pstChn->u32Waiters++;
    for (;;) {
        if (!pstChn->bEnabled || pstChn->bLost) {
            ret = AO_ERR_ABORTED;
            break;
        }
        if (pstChn->bDecEnabled) {
            ret = SYS_ERR_INVAL;
            break;
        }
        /* The input may have been closed while this call slept. */
        if (pstChn->bDraining || pstChn->bInputEnded) {
            AO_LOG_ERR("dev %d chn %d is draining or ended, no new input", AoDev, AoChn);
            ret = SYS_ERR_BUSY;
            break;
        }
        if (pstChn->u32QueueCnt < pstChn->u32QueueCap) {
            /* The payload is copied: the caller may reuse its buffer at once. */
            memcpy(pstChn->pu8Queue +
                    (size_t)((pstChn->u32QueueHead + pstChn->u32QueueCnt) % pstChn->u32QueueCap) * pstChn->u32FrameBytes,
                pstData->pu8Data, pstChn->u32FrameBytes);
            pstChn->u32QueueCnt++;
            ao_chn_sync_space_fd(pstChn);
            if (pstChn->u32QueueCnt > pstChn->u32PeakQueued)
                pstChn->u32PeakQueued = pstChn->u32QueueCnt;
            pstChn->u64Accepted += pstChn->u32InFrames;
            if (!pstChn->bPtsSet) {
                pstChn->u64FirstPtsNs = pstData->u64PTS * AIO_NS_PER_MS;
                pstChn->bPtsSet = MPP_TRUE;
            }
            ret = SYS_ERR_OK;
            break;
        }
        if (bTimedOut) {
            ret = SYS_ERR_TIMEOUT;
            break;
        }
        if (s32MilliSec == AIO_NO_BLOCK) {
            ret = SYS_ERR_FULL;
            break;
        }
        /* After a timeout the loop looks at the queue once more. */
        if (s32MilliSec == AIO_BLOCK_INFINITE)
            pthread_cond_wait(&pstChn->stCond, &pstChn->stLock);
        else if (pthread_cond_timedwait(&pstChn->stCond, &pstChn->stLock, &stDeadline) == ETIMEDOUT)
            bTimedOut = MPP_TRUE;
    }
    pstChn->u32Waiters--;
    if (!pstChn->bEnabled)
        pthread_cond_broadcast(&pstChn->stCond);
    pthread_mutex_unlock(&pstChn->stLock);

    return ret;
}

/* ======================== Resample ======================== */

S32 AO_EnableReSmp(AO_DEV AoDev, AO_CHN AoChn, AudioSampleRate eInSampleRate) {
    AoChnCtx *pstChn;
    S32 ret;

    AO_CHECK_INIT();
    AO_CHECK_DEV(AoDev);
    AO_CHECK_CHN(AoChn);
    if (!aio_rate_valid(eInSampleRate)) {
        AO_LOG_ERR("unsupported sample rate %d", (S32)eInSampleRate);
        return SYS_ERR_INVAL;
    }
    ret = ao_ctl_enter();
    if (ret != SYS_ERR_OK)
        return ret;

    pstChn = &g_stAo.astDev[AoDev].astChn[AoChn];
    pthread_mutex_lock(&pstChn->stLock);
    if (pstChn->bEnabled) {
        AO_LOG_ERR("dev %d chn %d is enabled, call before AO_EnableChn", AoDev, AoChn);
        ret = SYS_ERR_INVAL;
    } else {
        pstChn->bReSmp = MPP_TRUE;
        pstChn->eReSmpRate = eInSampleRate;
    }
    pthread_mutex_unlock(&pstChn->stLock);

    AO_CTL_LEAVE(ret);
}

S32 AO_DisableReSmp(AO_DEV AoDev, AO_CHN AoChn) {
    AoChnCtx *pstChn;
    S32 ret;

    AO_CHECK_INIT();
    AO_CHECK_DEV(AoDev);
    AO_CHECK_CHN(AoChn);
    ret = ao_ctl_enter();
    if (ret != SYS_ERR_OK)
        return ret;

    pstChn = &g_stAo.astDev[AoDev].astChn[AoChn];
    pthread_mutex_lock(&pstChn->stLock);
    if (pstChn->bEnabled) {
        AO_LOG_ERR("dev %d chn %d is enabled, disable the channel first", AoDev, AoChn);
        ret = SYS_ERR_INVAL;
    } else {
        pstChn->bReSmp = MPP_FALSE;
    }
    pthread_mutex_unlock(&pstChn->stLock);

    AO_CTL_LEAVE(ret);
}

/* The codec has no such control (as opposed to a failed setting). */
static S32 ao_mixer_err(S32 s32AlErr) {
    return s32AlErr == AIO_AL_ERR_UNSUP ? SYS_ERR_NOT_FOUND : aio_backend_err_to_sys(s32AlErr);
}

/* ======================== Discovery / device diagnostics ======================== */

static U32 ao_dev_card(const AoDevCtx *pstDev) {
    return pstDev->bSpkSet && pstDev->stSpk.stSpkAttr.s32Dev >= 0 ? (U32)pstDev->stSpk.stSpkAttr.s32Dev : 0;
}

S32 AO_EnumDevices(AioDeviceInfoS *pstDevices, U32 u32Capacity, U32 *pu32Count) {
    S32 ret, d;

    AO_CHECK_INIT();
    AO_CHECK_POINTER(pu32Count);
    ret = ao_ctl_enter();
    if (ret != SYS_ERR_OK)
        return ret;
    *pu32Count = AO_MAX_DEV_NUM;
    if (pstDevices == NULL)
        u32Capacity = 0;
    for (d = 0; d < AO_MAX_DEV_NUM && (U32)d < u32Capacity; d++) {
        AoDevCtx *pstDev = &g_stAo.astDev[d];

        memset(&pstDevices[d], 0, sizeof(pstDevices[d]));
        pstDevices[d].s32DevId = d;
        snprintf((char *)pstDevices[d].au8PcmName, AUDIO_DEVICE_NAME_BYTES, "hw:%u,0", ao_dev_card(pstDev));
        if (atomic_load(&pstDev->bLost))
            pstDevices[d].eState = AUDIO_DEV_DISCONNECTED;
        else if (pstDev->bEnabled)
            pstDevices[d].eState = AUDIO_DEV_ENABLED;
        else if (pstDev->bAttrSet)
            pstDevices[d].eState = AUDIO_DEV_PRESENT;
        else
            pstDevices[d].eState = AUDIO_DEV_UNKNOWN;
    }
    if (u32Capacity == 0)
        AO_CTL_LEAVE(SYS_ERR_OK);
    if (u32Capacity < AO_MAX_DEV_NUM)
        AO_CTL_LEAVE(SYS_ERR_FULL);
    AO_CTL_LEAVE(SYS_ERR_OK);
}

S32 AO_GetEventFd(AO_DEV AoDev) {
    AoDevCtx *pstDev;
    S32 ret, s32Fd;

    AO_CHECK_INIT();
    AO_CHECK_DEV(AoDev);
    ret = ao_ctl_enter();
    if (ret != SYS_ERR_OK)
        return ret;
    pstDev = &g_stAo.astDev[AoDev];
    if (!pstDev->bEnabled) {
        AO_LOG_ERR("dev %d is not enabled", AoDev);
        AO_CTL_LEAVE(SYS_ERR_NOT_INIT);
    }
    s32Fd = aio_event_fd(&pstDev->stEvents);
    AO_CTL_LEAVE(s32Fd >= 0 ? s32Fd : SYS_ERR_NOT_INIT);
}

S32 AO_GetEvent(AO_DEV AoDev, AudioEventS *pstEvent, S32 s32MilliSec) {
    AoDevCtx *pstDev;
    S32 ret;

    AO_CHECK_INIT();
    AO_CHECK_DEV(AoDev);
    AO_CHECK_POINTER(pstEvent);
    if (s32MilliSec < AIO_BLOCK_INFINITE) {
        AO_LOG_ERR("invalid timeout %d", s32MilliSec);
        return SYS_ERR_INVAL;
    }
    pthread_once(&g_stAoOnce, ao_init_once);
    pstDev = &g_stAo.astDev[AoDev];
    if (!pstDev->bEnabled) {
        AO_LOG_ERR("dev %d is not enabled", AoDev);
        return SYS_ERR_NOT_INIT;
    }
    ret = aio_event_wait(&pstDev->stEvents, pstEvent, s32MilliSec);
    if (ret == AIO_EVENT_CANCELED)
        ret = AO_ERR_ABORTED;

    return ret;
}

static U32 ao_caps_build(const AoDevCtx *pstDev, AudioControlCapsS *pstCaps, U32 u32Capacity) {
    AudioControlCapsS astCaps[6];
    AudioAnalogGainS stRange;
    BOOL bHwMute = MPP_FALSE;
    U32 u32Cnt = 0;
    U32 i;

    memset(astCaps, 0, sizeof(astCaps));
    astCaps[u32Cnt].eControlId = AUDIO_CTRL_MASTER_VOLUME_DB;
    astCaps[u32Cnt].eUnit = AUDIO_UNIT_DB;
    astCaps[u32Cnt].s32MinValue = AIO_VOLUME_MIN_DB;
    astCaps[u32Cnt].s32MaxValue = AIO_VOLUME_MAX_DB;
    astCaps[u32Cnt].s32Step = 1;
    astCaps[u32Cnt].s32DefaultValue = 0;
    astCaps[u32Cnt].bDefaultValid = MPP_TRUE;
    astCaps[u32Cnt].bReadable = MPP_TRUE;
    astCaps[u32Cnt].bWritable = MPP_TRUE;
    astCaps[u32Cnt].bRuntimeWritable = MPP_TRUE;
    u32Cnt++;
    astCaps[u32Cnt].eControlId = AUDIO_CTRL_MASTER_MUTE;
    astCaps[u32Cnt].eUnit = AUDIO_UNIT_BOOL;
    astCaps[u32Cnt].s32MinValue = 0;
    astCaps[u32Cnt].s32MaxValue = 1;
    astCaps[u32Cnt].s32Step = 1;
    astCaps[u32Cnt].bReadable = MPP_TRUE;
    astCaps[u32Cnt].bWritable = MPP_TRUE;
    astCaps[u32Cnt].bRuntimeWritable = MPP_TRUE;
    u32Cnt++;
    astCaps[u32Cnt].eControlId = AUDIO_CTRL_CHN_VOLUME_DB;
    astCaps[u32Cnt].eUnit = AUDIO_UNIT_DB;
    astCaps[u32Cnt].s32MinValue = AIO_VOLUME_MIN_DB;
    astCaps[u32Cnt].s32MaxValue = AIO_VOLUME_MAX_DB;
    astCaps[u32Cnt].s32Step = 1;
    astCaps[u32Cnt].s32DefaultValue = 0;
    astCaps[u32Cnt].bDefaultValid = MPP_TRUE;
    astCaps[u32Cnt].u32ChannelMask = 0xFF;
    astCaps[u32Cnt].bReadable = MPP_TRUE;
    astCaps[u32Cnt].bWritable = MPP_TRUE;
    astCaps[u32Cnt].bRuntimeWritable = MPP_TRUE;
    u32Cnt++;
    astCaps[u32Cnt].eControlId = AUDIO_CTRL_CHN_MUTE;
    astCaps[u32Cnt].eUnit = AUDIO_UNIT_BOOL;
    astCaps[u32Cnt].s32MinValue = 0;
    astCaps[u32Cnt].s32MaxValue = 1;
    astCaps[u32Cnt].s32Step = 1;
    astCaps[u32Cnt].u32ChannelMask = 0xFF;
    astCaps[u32Cnt].bReadable = MPP_TRUE;
    astCaps[u32Cnt].bWritable = MPP_TRUE;
    astCaps[u32Cnt].bRuntimeWritable = MPP_TRUE;
    u32Cnt++;
    memset(&stRange, 0, sizeof(stRange));
    if (g_stAo.pstOps->mixer_get_range != NULL &&
        g_stAo.pstOps->mixer_get_range((S32)ao_dev_card(pstDev), AIO_AL_DIR_PLAYBACK, &stRange) == AIO_AL_OK &&
        stRange.s32MaxGain > stRange.s32MinGain) {
        astCaps[u32Cnt].eControlId = AUDIO_CTRL_HW_GAIN_DB;
        astCaps[u32Cnt].eUnit = AUDIO_UNIT_DB;
        astCaps[u32Cnt].s32MinValue = stRange.s32MinGain;
        astCaps[u32Cnt].s32MaxValue = stRange.s32MaxGain;
        astCaps[u32Cnt].s32Step = 1;
        astCaps[u32Cnt].bReadable = MPP_TRUE;
        astCaps[u32Cnt].bWritable = MPP_TRUE;
        astCaps[u32Cnt].bRuntimeWritable = MPP_TRUE;
        u32Cnt++;
        if (g_stAo.pstOps->mixer_get_mute != NULL && g_stAo.pstOps->mixer_set_mute != NULL &&
            g_stAo.pstOps->mixer_get_mute((S32)ao_dev_card(pstDev), AIO_AL_DIR_PLAYBACK, &bHwMute) == AIO_AL_OK) {
            astCaps[u32Cnt].eControlId = AUDIO_CTRL_HW_MUTE;
            astCaps[u32Cnt].eUnit = AUDIO_UNIT_BOOL;
            astCaps[u32Cnt].s32MinValue = 0;
            astCaps[u32Cnt].s32MaxValue = 1;
            astCaps[u32Cnt].s32Step = 1;
            astCaps[u32Cnt].bReadable = MPP_TRUE;
            astCaps[u32Cnt].bWritable = MPP_TRUE;
            astCaps[u32Cnt].bRuntimeWritable = MPP_TRUE;
            u32Cnt++;
        }
    }
    if (pstCaps != NULL) {
        for (i = 0; i < u32Cnt && i < u32Capacity; i++)
            pstCaps[i] = astCaps[i];
    }

    return u32Cnt;
}

S32 AO_QueryControlCaps(AO_DEV AoDev, AudioControlCapsS *pstCaps, U32 u32Capacity, U32 *pu32Count) {
    AoDevCtx *pstDev;
    U32 u32Cnt;
    S32 ret;

    AO_CHECK_INIT();
    AO_CHECK_DEV(AoDev);
    AO_CHECK_POINTER(pu32Count);
    ret = ao_ctl_enter();
    if (ret != SYS_ERR_OK)
        return ret;
    pstDev = &g_stAo.astDev[AoDev];
    if (pstCaps == NULL)
        u32Capacity = 0;
    u32Cnt = ao_caps_build(pstDev, pstCaps, u32Capacity);
    *pu32Count = u32Cnt;
    if (u32Capacity == 0)
        AO_CTL_LEAVE(SYS_ERR_OK);
    if (u32Capacity < u32Cnt)
        AO_CTL_LEAVE(SYS_ERR_FULL);
    AO_CTL_LEAVE(SYS_ERR_OK);
}

/* ======================== Channel parameters / fd ======================== */

S32 AO_SetChnParam(AO_DEV AoDev, AO_CHN AoChn, const AoChnParamS *pstParam) {
    AoChnCtx *pstChn;
    U32 i;
    S32 ret;

    AO_CHECK_INIT();
    AO_CHECK_DEV(AoDev);
    AO_CHECK_CHN(AoChn);
    AO_CHECK_POINTER(pstParam);
    ret = ao_ctl_enter();
    if (ret != SYS_ERR_OK)
        return ret;
    pstChn = &g_stAo.astDev[AoDev].astChn[AoChn];
    if (pstChn->bEnabled) {
        AO_LOG_ERR("dev %d chn %d is enabled, parameters are fixed", AoDev, AoChn);
        AO_CTL_LEAVE(SYS_ERR_INVAL);
    }
    if (pstParam->u32QueueFrames > 256 || pstParam->u32MaxQueueMs > 60000 ||
        pstParam->u32MapCount > AUDIO_MAX_PCM_CHANNELS) {
        AO_LOG_ERR("dev %d chn %d: channel parameter out of range", AoDev, AoChn);
        AO_CTL_LEAVE(SYS_ERR_INVAL);
    }
    pthread_mutex_lock(&pstChn->stLock);
    pstChn->u32ParamQueueFrames = pstParam->u32QueueFrames;
    pstChn->u32MaxQueueMs = pstParam->u32MaxQueueMs;
    pstChn->u32MapCount = pstParam->u32MapCount;
    memset(pstChn->as32Map, 0, sizeof(pstChn->as32Map));
    for (i = 0; i < pstParam->u32MapCount; i++)
        pstChn->as32Map[i] = pstParam->as32ChannelMap[i];
    pthread_mutex_unlock(&pstChn->stLock);

    AO_CTL_LEAVE(SYS_ERR_OK);
}

S32 AO_GetChnParam(AO_DEV AoDev, AO_CHN AoChn, AoChnParamS *pstParam) {
    AoChnCtx *pstChn;
    U32 i;

    AO_CHECK_INIT();
    AO_CHECK_DEV(AoDev);
    AO_CHECK_CHN(AoChn);
    AO_CHECK_POINTER(pstParam);
    pthread_once(&g_stAoOnce, ao_init_once);
    pstChn = &g_stAo.astDev[AoDev].astChn[AoChn];
    pthread_mutex_lock(&pstChn->stLock);
    memset(pstParam, 0, sizeof(*pstParam));
    pstParam->u32QueueFrames = pstChn->u32ParamQueueFrames != 0 ? pstChn->u32ParamQueueFrames :
        AIO_AO_QUEUE_FACTOR * g_stAo.astDev[AoDev].stAttr.u32FrmNum;
    pstParam->u32MaxQueueMs = pstChn->u32MaxQueueMs;
    pstParam->u32MapCount = pstChn->u32MapCount;
    for (i = 0; i < pstChn->u32MapCount; i++)
        pstParam->as32ChannelMap[i] = pstChn->as32Map[i];
    pthread_mutex_unlock(&pstChn->stLock);

    return SYS_ERR_OK;
}

S32 AO_GetFd(AO_DEV AoDev, AO_CHN AoChn) {
    AoChnCtx *pstChn;
    S32 s32Fd;

    AO_CHECK_INIT();
    AO_CHECK_DEV(AoDev);
    AO_CHECK_CHN(AoChn);
    pthread_once(&g_stAoOnce, ao_init_once);
    pstChn = &g_stAo.astDev[AoDev].astChn[AoChn];
    pthread_mutex_lock(&pstChn->stLock);
    if (!pstChn->bEnabled) {
        pthread_mutex_unlock(&pstChn->stLock);
        AO_LOG_ERR("dev %d chn %d is not enabled", AoDev, AoChn);
        return SYS_ERR_NOT_INIT;
    }
    s32Fd = pstChn->s32SpaceFd;
    pthread_mutex_unlock(&pstChn->stLock);

    return s32Fd >= 0 ? s32Fd : SYS_ERR_NOT_INIT;
}

/* ======================== Playback control ======================== */

S32 AO_PauseChn(AO_DEV AoDev, AO_CHN AoChn) {
    AoChnCtx *pstChn;
    S32 ret;

    AO_CHECK_INIT();
    AO_CHECK_DEV(AoDev);
    AO_CHECK_CHN(AoChn);
    ret = ao_ctl_enter();
    if (ret != SYS_ERR_OK)
        return ret;
    pstChn = &g_stAo.astDev[AoDev].astChn[AoChn];
    pthread_mutex_lock(&pstChn->stLock);
    if (!pstChn->bEnabled) {
        pthread_mutex_unlock(&pstChn->stLock);
        AO_CTL_LEAVE(SYS_ERR_NOT_INIT);
    }
    pstChn->bPaused = MPP_TRUE;
    pthread_mutex_unlock(&pstChn->stLock);

    AO_CTL_LEAVE(SYS_ERR_OK);
}

S32 AO_ResumeChn(AO_DEV AoDev, AO_CHN AoChn) {
    AoChnCtx *pstChn;
    S32 ret;

    AO_CHECK_INIT();
    AO_CHECK_DEV(AoDev);
    AO_CHECK_CHN(AoChn);
    ret = ao_ctl_enter();
    if (ret != SYS_ERR_OK)
        return ret;
    pstChn = &g_stAo.astDev[AoDev].astChn[AoChn];
    pthread_mutex_lock(&pstChn->stLock);
    if (!pstChn->bEnabled) {
        pthread_mutex_unlock(&pstChn->stLock);
        AO_CTL_LEAVE(SYS_ERR_NOT_INIT);
    }
    pstChn->bPaused = MPP_FALSE;
    pthread_mutex_unlock(&pstChn->stLock);

    AO_CTL_LEAVE(SYS_ERR_OK);
}

S32 AO_ClearChnBuf(AO_DEV AoDev, AO_CHN AoChn) {
    AoChnCtx *pstChn;
    S32 ret;

    AO_CHECK_INIT();
    AO_CHECK_DEV(AoDev);
    AO_CHECK_CHN(AoChn);
    ret = ao_ctl_enter();
    if (ret != SYS_ERR_OK)
        return ret;
    pstChn = &g_stAo.astDev[AoDev].astChn[AoChn];
    pthread_mutex_lock(&pstChn->stLock);
    if (!pstChn->bEnabled) {
        pthread_mutex_unlock(&pstChn->stLock);
        AO_CTL_LEAVE(SYS_ERR_NOT_INIT);
    }
    pstChn->u32QueueHead = 0;
    pstChn->u32QueueCnt = 0;
    ao_chn_sync_space_fd(pstChn);
    pstChn->u32FifoLen = 0;
    pstChn->bRsDirty = MPP_FALSE;
    pstChn->bPlaying = MPP_FALSE;
    if (pstChn->pstRs != NULL)
        aio_resampler_reset(pstChn->pstRs);
    pstChn->bActive = MPP_FALSE;
    pstChn->u64Epoch++;
    pstChn->u64Accepted = 0;
    pstChn->u64Mixed = 0;
    pstChn->u64Submitted = 0;
    pstChn->u64Played = 0;
    pstChn->u64FirstPtsNs = 0;
    pstChn->bPtsSet = MPP_FALSE;
    pstChn->bDataSeen = MPP_FALSE;
    if (pstChn->bDecEnabled) {
        pstChn->u32DecLen = 0;
        pstChn->u32StageLen = 0;
        pstChn->u32DecTmpLen = 0;
        pstChn->u32DecTmpPos = 0;
        pstChn->u64DecPtsNs = 0;
        pstChn->bDecPtsSet = MPP_FALSE;
        ao_dec_reset_codec(pstChn);
    }
    if (pstChn->bDraining) {
        pstChn->bDraining = MPP_FALSE;
        pstChn->bDrainAborted = MPP_TRUE;
    }
    pthread_cond_broadcast(&pstChn->stCond);
    pthread_mutex_unlock(&pstChn->stLock);

    AO_CTL_LEAVE(SYS_ERR_OK);
}

static BOOL ao_chn_drained(AoDevCtx *pstDev, AoChnCtx *pstChn, BOOL *pbKnown) {
    U64 u64Played;

    pthread_mutex_lock(&pstDev->stPosLock);
    *pbKnown = pstDev->bDelayValid;
    u64Played = pstDev->u64PlayedFrames;
    pthread_mutex_unlock(&pstDev->stPosLock);
    if (!ao_chn_software_empty(pstChn))
        return MPP_FALSE;
    if (!pstChn->bDataSeen)
        return MPP_TRUE;

    return *pbKnown && u64Played >= pstChn->u64LastSubmitDevFrame;
}

S32 AO_DrainChn(AO_DEV AoDev, AO_CHN AoChn, S32 s32MilliSec) {
    struct timespec stDeadline;
    AoDevCtx *pstDev;
    AoChnCtx *pstChn;
    BOOL bKnown = MPP_FALSE;
    BOOL bTimedOut = MPP_FALSE;
    U64 u64Epoch;
    S32 ret;

    AO_CHECK_INIT();
    AO_CHECK_DEV(AoDev);
    AO_CHECK_CHN(AoChn);
    if (s32MilliSec < AIO_BLOCK_INFINITE) {
        AO_LOG_ERR("invalid timeout %d", s32MilliSec);
        return SYS_ERR_INVAL;
    }
    ret = ao_ctl_enter();
    if (ret != SYS_ERR_OK)
        return ret;
    pstDev = &g_stAo.astDev[AoDev];
    pstChn = &pstDev->astChn[AoChn];
    pthread_mutex_lock(&pstChn->stLock);
    if (!pstChn->bEnabled) {
        pthread_mutex_unlock(&pstChn->stLock);
        AO_CTL_LEAVE(SYS_ERR_NOT_INIT);
    }
    pstChn->bDraining = MPP_TRUE;
    pstChn->bDrainAborted = MPP_FALSE;
    if (pstChn->bDecEnabled) {
        BOOL bProg = MPP_FALSE, bBlk = MPP_FALSE;
        S32 s32Dec = ao_dec_decode_some(pstChn, &bProg, &bBlk);

        if (s32Dec != SYS_ERR_OK) {
            pstChn->bDraining = MPP_FALSE;
            pthread_mutex_unlock(&pstChn->stLock);
            AO_CTL_LEAVE(s32Dec);
        }
    }
    if (ao_chn_drained(pstDev, pstChn, &bKnown)) {
        pstChn->bDraining = MPP_FALSE;
        pthread_mutex_unlock(&pstChn->stLock);
        AO_CTL_LEAVE(SYS_ERR_OK);
    }
    /*
     * bKnown == MPP_FALSE only means the device thread has not sampled the
     * hardware position yet; the drain stays pending and completes once it
     * has. A backend that never reports a position keeps it pending, which
     * the caller sees as a timeout, never as a false completion.
     */
    if (s32MilliSec == AIO_NO_BLOCK) {
        pthread_mutex_unlock(&pstChn->stLock);
        AO_CTL_LEAVE(SYS_ERR_TIMEOUT);
    }
    /* Waits release the control lock so that DisableDev can wake them. */
    u64Epoch = pstChn->u64Epoch;
    if (s32MilliSec > 0)
        aio_deadline(&stDeadline, s32MilliSec);
    pthread_mutex_unlock(&g_stAo.stCtlLock);
    /*
     * Counted as a waiter so that disabling the channel waits for this call
     * to leave. Otherwise a quick re-enable could reset the drain state
     * before the wake-up and an aborted drain would report success.
     */
    pstChn->u32Waiters++;
    for (;;) {
        if (!pstChn->bEnabled) {
            ret = AO_ERR_ABORTED;
            break;
        }
        if (pstChn->bDecEnabled && pstChn->bDraining) {
            BOOL bProg = MPP_FALSE, bBlk = MPP_FALSE;
            S32 s32Dec = ao_dec_decode_some(pstChn, &bProg, &bBlk);

            if (s32Dec != SYS_ERR_OK) {
                ret = s32Dec;
                break;
            }
        }
        /*
         * The drain state is checked before the epoch. Completing an end of
         * stream closes the playback epoch so that the next send starts a new
         * one; the drain it completes was still serviced, not aborted.
         */
        if (!pstChn->bDraining) {
            ret = pstChn->bDrainAborted ? AO_ERR_ABORTED : SYS_ERR_OK;
            break;
        }
        if (pstChn->u64Epoch != u64Epoch) {
            ret = AO_ERR_ABORTED;
            break;
        }
        if (bTimedOut) {
            ret = SYS_ERR_TIMEOUT;
            break;
        }
        if (pstChn->bLost) {
            ret = AO_ERR_ABORTED;
            break;
        }
        if (s32MilliSec == AIO_BLOCK_INFINITE) {
            pthread_cond_wait(&pstChn->stCond, &pstChn->stLock);
        } else if (pthread_cond_timedwait(&pstChn->stCond, &pstChn->stLock, &stDeadline) == ETIMEDOUT) {
            bTimedOut = MPP_TRUE;
        }
    }
    pstChn->u32Waiters--;
    if (!pstChn->bEnabled)
        pthread_cond_broadcast(&pstChn->stCond);
    pthread_mutex_unlock(&pstChn->stLock);

    return ret;
}

S32 AO_CancelDrainChn(AO_DEV AoDev, AO_CHN AoChn) {
    AoChnCtx *pstChn;
    S32 ret;

    AO_CHECK_INIT();
    AO_CHECK_DEV(AoDev);
    AO_CHECK_CHN(AoChn);
    ret = ao_ctl_enter();
    if (ret != SYS_ERR_OK)
        return ret;
    pstChn = &g_stAo.astDev[AoDev].astChn[AoChn];
    pthread_mutex_lock(&pstChn->stLock);
    if (pstChn->bDraining) {
        pstChn->bDraining = MPP_FALSE;
        pstChn->bDrainAborted = MPP_TRUE;
        pthread_cond_broadcast(&pstChn->stCond);
    }
    pthread_mutex_unlock(&pstChn->stLock);

    AO_CTL_LEAVE(SYS_ERR_OK);
}

S32 AO_SendEndOfStream(AO_DEV AoDev, AO_CHN AoChn, BOOL bInstant) {
    AoChnCtx *pstChn;
    S32 ret;

    AO_CHECK_INIT();
    AO_CHECK_DEV(AoDev);
    AO_CHECK_CHN(AoChn);
    ret = ao_ctl_enter();
    if (ret != SYS_ERR_OK)
        return ret;
    pstChn = &g_stAo.astDev[AoDev].astChn[AoChn];
    pthread_mutex_lock(&pstChn->stLock);
    if (!pstChn->bEnabled) {
        pthread_mutex_unlock(&pstChn->stLock);
        AO_CTL_LEAVE(SYS_ERR_NOT_INIT);
    }
    if (pstChn->bInputEnded) {
        pthread_mutex_unlock(&pstChn->stLock);
        AO_CTL_LEAVE(SYS_ERR_BUSY);
    }
    pstChn->bInputEnded = MPP_TRUE;
    if (bInstant) {
        pstChn->u32QueueHead = 0;
        pstChn->u32QueueCnt = 0;
        ao_chn_sync_space_fd(pstChn);
        pstChn->u32FifoLen = 0;
        pstChn->bRsDirty = MPP_FALSE;
        if (pstChn->pstRs != NULL)
            aio_resampler_reset(pstChn->pstRs);
    }
    if (pstChn->bDecEnabled) {
        if (bInstant) {
            pstChn->u32DecLen = 0;
            pstChn->u32StageLen = 0;
            pstChn->u32DecTmpLen = 0;
            pstChn->u32DecTmpPos = 0;
            pstChn->u64DecPtsNs = 0;
            pstChn->bDecPtsSet = MPP_FALSE;
            ao_dec_reset_codec(pstChn);
            pstChn->bDecResetPending = MPP_FALSE;
        } else {
            /* Draining decodes what is left; reset the decoder afterwards. */
            pstChn->bDecResetPending = MPP_TRUE;
        }
    }
    pthread_cond_broadcast(&pstChn->stCond);
    pthread_mutex_unlock(&pstChn->stLock);

    AO_CTL_LEAVE(SYS_ERR_OK);
}

/* ======================== Decoder attachment API ======================== */

S32 AO_RegisterDecoder(S32 *ps32Handle, const AoDecoderS *pstDecoder) {
    S32 i, s32Free = -1;

    if (ps32Handle == NULL || pstDecoder == NULL)
        return SYS_ERR_INVAL;
    if (pstDecoder->eCodecType >= AUDIO_CODEC_MAX || aio_codec_builtin(pstDecoder->eCodecType) ||
        pstDecoder->pfnOpenDecoder == NULL || pstDecoder->pfnDecodeFrm == NULL ||
        pstDecoder->pfnCloseDecoder == NULL) {
        AO_LOG_ERR("invalid decoder plugin");
        return SYS_ERR_INVAL;
    }
    pthread_mutex_lock(&g_stAoDecLock);
    for (i = 0; i < (S32)AO_DEC_PLUGIN_MAX; i++) {
        if (g_astAoDec[i].bUsed && g_astAoDec[i].stDesc.eCodecType == pstDecoder->eCodecType) {
            pthread_mutex_unlock(&g_stAoDecLock);
            return SYS_ERR_EXIST;
        }
        if (!g_astAoDec[i].bUsed && s32Free < 0)
            s32Free = i;
    }
    if (s32Free < 0) {
        pthread_mutex_unlock(&g_stAoDecLock);
        return SYS_ERR_FULL;
    }
    g_astAoDec[s32Free].bUsed = MPP_TRUE;
    g_astAoDec[s32Free].s32Handle = s32Free + 1;
    g_astAoDec[s32Free].u32InUse = 0;
    g_astAoDec[s32Free].stDesc = *pstDecoder;
    *ps32Handle = g_astAoDec[s32Free].s32Handle;
    pthread_mutex_unlock(&g_stAoDecLock);

    return SYS_ERR_OK;
}

S32 AO_UnRegisterDecoder(S32 s32Handle) {
    S32 i;

    pthread_mutex_lock(&g_stAoDecLock);
    for (i = 0; i < (S32)AO_DEC_PLUGIN_MAX; i++) {
        if (g_astAoDec[i].bUsed && g_astAoDec[i].s32Handle == s32Handle) {
            if (g_astAoDec[i].u32InUse > 0) {
                pthread_mutex_unlock(&g_stAoDecLock);
                return SYS_ERR_BUSY;
            }
            memset(&g_astAoDec[i], 0, sizeof(g_astAoDec[i]));
            pthread_mutex_unlock(&g_stAoDecLock);
            return SYS_ERR_OK;
        }
    }
    pthread_mutex_unlock(&g_stAoDecLock);

    return SYS_ERR_NOT_FOUND;
}

S32 AO_EnableDecChn(AO_DEV AoDev, AO_CHN AoChn, const AoDecChnAttrS *pstDecAttr) {
    AoChnCtx *pstChn;
    S32 ret;
    BOOL bBuiltin;
    U32 u32BufCap, u32TmpCap;
    U32 u32Option = AIO_CODEC_OPT_DEFAULT;
    AoDecoderS stDesc;
    S32 s32Handle = 0;
    VOID *pDecCtx = NULL;

    AO_CHECK_INIT();
    AO_CHECK_DEV(AoDev);
    AO_CHECK_CHN(AoChn);
    AO_CHECK_POINTER(pstDecAttr);
    if (pstDecAttr->eCodecType >= AUDIO_CODEC_MAX || pstDecAttr->eMode >= AO_DEC_MODE_MAX)
        return SYS_ERR_INVAL;
    ret = ao_ctl_enter();
    if (ret != SYS_ERR_OK)
        return ret;
    pstChn = &g_stAo.astDev[AoDev].astChn[AoChn];
    pthread_mutex_lock(&pstChn->stLock);
    if (!pstChn->bEnabled) {
        pthread_mutex_unlock(&pstChn->stLock);
        AO_LOG_ERR("dev %d chn %d is not enabled", AoDev, AoChn);
        AO_CTL_LEAVE(SYS_ERR_NOT_INIT);
    }
    if (pstChn->bDecEnabled) {
        pthread_mutex_unlock(&pstChn->stLock);
        AO_CTL_LEAVE(SYS_ERR_BUSY);
    }
    if (pstChn->eFormat != AUDIO_PCM_S16_LE) {
        pthread_mutex_unlock(&pstChn->stLock);
        AO_LOG_ERR("chn %d: a decoder needs a 16-bit channel format, not %d", AoChn, (S32)pstChn->eFormat);
        AO_CTL_LEAVE(SYS_ERR_INVAL);
    }
    u32BufCap = pstDecAttr->u32BufSize != 0 ? pstDecAttr->u32BufSize : AIO_DEC_BUF_DEFAULT;
    if (u32BufCap > AIO_DEC_BUF_MAX) {
        pthread_mutex_unlock(&pstChn->stLock);
        AO_LOG_ERR("chn %d: decoder buffer of %u bytes is too large (max %u)", AoChn, u32BufCap, AIO_DEC_BUF_MAX);
        AO_CTL_LEAVE(SYS_ERR_INVAL);
    }
    bBuiltin = aio_codec_builtin(pstDecAttr->eCodecType);
    if (bBuiltin) {
        if (pstChn->u32InChannels != 1) {
            pthread_mutex_unlock(&pstChn->stLock);
            AO_LOG_ERR("chn %d: built-in decoders produce one channel, the channel has %u", AoChn,
                pstChn->u32InChannels);
            AO_CTL_LEAVE(SYS_ERR_INVAL);
        }
        if (pstDecAttr->eCodecType == AUDIO_CODEC_G726 && pstDecAttr->pValue != NULL) {
            u32Option = (U32)((const AoDecAttrG726S *)pstDecAttr->pValue)->eG726Bps;
            if (u32Option >= G726_BPS_MAX) {
                pthread_mutex_unlock(&pstChn->stLock);
                AO_CTL_LEAVE(SYS_ERR_INVAL);
            }
        }
        if (pstDecAttr->eCodecType == AUDIO_CODEC_ADPCM && pstDecAttr->pValue != NULL) {
            u32Option = (U32)((const AoDecAttrAdpcmS *)pstDecAttr->pValue)->eAdpcmType;
            if (u32Option >= ADPCM_TYPE_MAX) {
                pthread_mutex_unlock(&pstChn->stLock);
                AO_CTL_LEAVE(SYS_ERR_INVAL);
            }
        }
        ret = aio_codec_dec_open(&pstChn->stDecCodec, pstDecAttr->eCodecType, u32Option, pstChn->u32InFrames,
            pstDecAttr->eMode == AO_DEC_MODE_STREAM);
        if (ret != SYS_ERR_OK) {
            pthread_mutex_unlock(&pstChn->stLock);
            AO_LOG_ERR("chn %d: codec %d cannot be opened in mode %d", AoChn, (S32)pstDecAttr->eCodecType,
                (S32)pstDecAttr->eMode);
            AO_CTL_LEAVE(SYS_ERR_INVAL);
        }
    } else {
        ret = ao_dec_plugin_acquire(pstDecAttr->eCodecType, &stDesc, &s32Handle);
        if (ret != SYS_ERR_OK) {
            pthread_mutex_unlock(&pstChn->stLock);
            AO_LOG_ERR("chn %d: no decoder registered for codec %d", AoChn, (S32)pstDecAttr->eCodecType);
            AO_CTL_LEAVE(SYS_ERR_NOT_FOUND);
        }
        ret = stDesc.pfnOpenDecoder(pstDecAttr->pValue, &pDecCtx);
        if (ret != SYS_ERR_OK) {
            ao_dec_plugin_release(s32Handle);
            pthread_mutex_unlock(&pstChn->stLock);
            AO_CTL_LEAVE(ret < 0 ? ret : SYS_ERR_INVAL);
        }
    }
    u32TmpCap = pstChn->u32FrameBytes;
    if (8 * u32BufCap + 8 > u32TmpCap)
        u32TmpCap = 8 * u32BufCap + 8;
    pstChn->pu8DecBuf = (U8 *)calloc(1, u32BufCap);
    pstChn->pu8DecStage = (U8 *)calloc(1, pstChn->u32FrameBytes);
    pstChn->pu8DecTmp = (U8 *)calloc(1, u32TmpCap);
    if (pstChn->pu8DecBuf == NULL || pstChn->pu8DecStage == NULL || pstChn->pu8DecTmp == NULL) {
        if (!bBuiltin) {
            if (pDecCtx != NULL && stDesc.pfnCloseDecoder != NULL)
                (VOID)stDesc.pfnCloseDecoder(pDecCtx);
            ao_dec_plugin_release(s32Handle);
        }
        free(pstChn->pu8DecBuf);
        free(pstChn->pu8DecStage);
        free(pstChn->pu8DecTmp);
        pstChn->pu8DecBuf = NULL;
        pstChn->pu8DecStage = NULL;
        pstChn->pu8DecTmp = NULL;
        pthread_mutex_unlock(&pstChn->stLock);
        AO_CTL_LEAVE(SYS_ERR_NOMEM);
    }
    pstChn->bDecPlugin = !bBuiltin;
    pstChn->s32DecHandle = s32Handle;
    if (!bBuiltin)
        pstChn->stDecPlugin = stDesc;
    pstChn->pDecCtx = pDecCtx;
    pstChn->eDecMode = pstDecAttr->eMode;
    pstChn->u32DecBufCap = u32BufCap;
    pstChn->u32DecLen = 0;
    pstChn->u32StageLen = 0;
    pstChn->u32TmpCap = u32TmpCap;
    pstChn->u32DecTmpLen = 0;
    pstChn->u32DecTmpPos = 0;
    pstChn->u64DecPtsNs = 0;
    pstChn->bDecPtsSet = MPP_FALSE;
    pstChn->bDecResetPending = MPP_FALSE;
    pstChn->bDecEnabled = MPP_TRUE;
    pthread_mutex_unlock(&pstChn->stLock);

    AO_CTL_LEAVE(SYS_ERR_OK);
}

S32 AO_DisableDecChn(AO_DEV AoDev, AO_CHN AoChn) {
    AoChnCtx *pstChn;
    S32 ret;

    AO_CHECK_INIT();
    AO_CHECK_DEV(AoDev);
    AO_CHECK_CHN(AoChn);
    ret = ao_ctl_enter();
    if (ret != SYS_ERR_OK)
        return ret;
    pstChn = &g_stAo.astDev[AoDev].astChn[AoChn];
    pthread_mutex_lock(&pstChn->stLock);
    if (!pstChn->bEnabled) {
        pthread_mutex_unlock(&pstChn->stLock);
        AO_CTL_LEAVE(SYS_ERR_NOT_INIT);
    }
    if (!pstChn->bDecEnabled) {
        pthread_mutex_unlock(&pstChn->stLock);
        AO_CTL_LEAVE(SYS_ERR_INVAL);
    }
    pstChn->bDecEnabled = MPP_FALSE;
    pthread_cond_broadcast(&pstChn->stCond);
    while (pstChn->u32DecWaiters > 0)
        pthread_cond_wait(&pstChn->stCond, &pstChn->stLock);
    ao_dec_release_locked(pstChn);
    pthread_mutex_unlock(&pstChn->stLock);

    AO_CTL_LEAVE(SYS_ERR_OK);
}

S32 AO_SendStreamEx(AO_DEV AoDev, AO_CHN AoChn, const AudioStreamS *pstStream, S32 s32MilliSec,
    U32 *pu32ConsumedBytes) {
    struct timespec stDeadline;
    BOOL bTimedOut = MPP_FALSE;
    AoChnCtx *pstChn;
    const U8 *pu8Src;
    U32 u32Len, u32Consumed = 0;
    S32 ret = SYS_ERR_OK;

    AO_CHECK_INIT();
    AO_CHECK_DEV(AoDev);
    AO_CHECK_CHN(AoChn);
    AO_CHECK_POINTER(pstStream);
    AO_CHECK_POINTER(pu32ConsumedBytes);
    *pu32ConsumedBytes = 0;
    if (s32MilliSec < AIO_BLOCK_INFINITE) {
        AO_LOG_ERR("invalid timeout %d", s32MilliSec);
        return SYS_ERR_INVAL;
    }
    if (pstStream->pu8Data == NULL && pstStream->u32Len > 0)
        return SYS_ERR_INVAL;
    pthread_once(&g_stAoOnce, ao_init_once);
    if (s32MilliSec > 0)
        aio_deadline(&stDeadline, s32MilliSec);
    pstChn = &g_stAo.astDev[AoDev].astChn[AoChn];
    pthread_mutex_lock(&pstChn->stLock);
    if (!pstChn->bEnabled) {
        pthread_mutex_unlock(&pstChn->stLock);
        AO_LOG_ERR("dev %d chn %d is not enabled", AoDev, AoChn);
        return SYS_ERR_NOT_INIT;
    }
    if (!pstChn->bDecEnabled) {
        pthread_mutex_unlock(&pstChn->stLock);
        AO_LOG_ERR("dev %d chn %d has no decoder attached", AoDev, AoChn);
        return SYS_ERR_INVAL;
    }
    if (pstChn->bDraining || pstChn->bInputEnded) {
        pthread_mutex_unlock(&pstChn->stLock);
        AO_LOG_ERR("dev %d chn %d is draining or ended, no new input", AoDev, AoChn);
        return SYS_ERR_BUSY;
    }
    u32Len = pstStream->u32Len;
    pu8Src = pstStream->pu8Data;
    if (u32Len == 0) {
        pthread_mutex_unlock(&pstChn->stLock);
        return SYS_ERR_OK;
    }
    /* Record the candidate PTS but do not commit it yet; it is committed
     * only when the first byte is successfully accepted (see below). */
    U64 u64CandidatePtsNs = pstStream->u64PTS * AIO_NS_PER_MS;
    BOOL bWasPtsSet = pstChn->bDecPtsSet;
    U64 u64WasPtsNs = pstChn->u64DecPtsNs;
    pstChn->u32DecWaiters++;
    for (;;) {
        BOOL bProgress = MPP_FALSE, bBlocked = MPP_FALSE;

        if (!pstChn->bEnabled || pstChn->bLost) {
            ret = AO_ERR_ABORTED;
            break;
        }
        if (!pstChn->bDecEnabled) {
            ret = AO_ERR_ABORTED;
            break;
        }
        if (pstChn->bDraining || pstChn->bInputEnded) {
            ret = SYS_ERR_BUSY;
            break;
        }
        ret = ao_dec_decode_some(pstChn, &bProgress, &bBlocked);
        if (ret != SYS_ERR_OK) {
            if (ret == AO_ERR_DECODER) {
                /* PACK: frames decoded from the rejected packet must not
                 * play, including those queued across earlier send calls. */
                if (pstChn->eDecMode == AO_DEC_MODE_PACK)
                    ao_dec_pack_rollback(pstChn);
                /* The bytes are consumed: do not leave them in the buffer for
                 * the next stream, and start the decoder from scratch. */
                pstChn->u32DecLen = 0;
                pstChn->u32StageLen = 0;
                pstChn->u32DecTmpLen = 0;
                pstChn->u32DecTmpPos = 0;
                ao_dec_reset_codec(pstChn);
            }
            /* If we never accepted any data in this call, roll back the
             * PTS so a rejected packet does not anchor the clock. */
            if (u32Consumed == 0 && !bWasPtsSet) {
                pstChn->bDecPtsSet = MPP_FALSE;
                pstChn->u64DecPtsNs = u64WasPtsNs;
            }
            break;
        }
        if (u32Consumed < u32Len) {
            U32 u32Rem = u32Len - u32Consumed;
            U32 u32Space = pstChn->u32DecBufCap - pstChn->u32DecLen;

            if (pstChn->eDecMode == AO_DEC_MODE_PACK) {
                if (u32Rem > pstChn->u32DecBufCap) {
                    ret = SYS_ERR_INVAL;
                    break;
                }
                if (pstChn->u32DecLen == 0) {
                    memcpy(pstChn->pu8DecBuf, pu8Src + u32Consumed, u32Rem);
                    pstChn->u32DecLen = u32Rem;
                    u32Consumed = u32Len;
                    bProgress = MPP_TRUE;
                    /* Commit the PTS now that input was accepted. */
                    if (!pstChn->bDecPtsSet) {
                        pstChn->u64DecPtsNs = u64CandidatePtsNs;
                        pstChn->bDecPtsSet = MPP_TRUE;
                    }
                    /* Start whole-packet bookkeeping for this packet. */
                    pstChn->u32DecPackBase = pstChn->u32QueueCnt;
                    pstChn->bDecPackPts = pstChn->bPtsSet;
                    pstChn->bDecPackActive = MPP_TRUE;
                }
            } else {
                U32 u32Take = u32Rem < u32Space ? u32Rem : u32Space;

                if (u32Take > 0) {
                    memcpy(pstChn->pu8DecBuf + pstChn->u32DecLen, pu8Src + u32Consumed, u32Take);
                    pstChn->u32DecLen += u32Take;
                    u32Consumed += u32Take;
                    bProgress = MPP_TRUE;
                    /* Commit the PTS on the first byte accepted. */
                    if (!pstChn->bDecPtsSet) {
                        pstChn->u64DecPtsNs = u64CandidatePtsNs;
                        pstChn->bDecPtsSet = MPP_TRUE;
                    }
                }
            }
        }
        if (u32Consumed == u32Len && !bProgress) {
            if (!bBlocked)
                break;
        } else if (!bProgress) {
            if (!bBlocked) {
                if (u32Consumed == u32Len)
                    break;
                ret = AO_ERR_DECODER;
                break;
            }
        }
        if (!bProgress) {
            if (bTimedOut || s32MilliSec == AIO_NO_BLOCK) {
                ret = SYS_ERR_TIMEOUT;
                break;
            }
            if (s32MilliSec == AIO_BLOCK_INFINITE) {
                pthread_cond_wait(&pstChn->stCond, &pstChn->stLock);
            } else if (pthread_cond_timedwait(&pstChn->stCond, &pstChn->stLock, &stDeadline) == ETIMEDOUT) {
                bTimedOut = MPP_TRUE;
            }
        }
    }
    *pu32ConsumedBytes = u32Consumed;
    pstChn->u32DecWaiters--;
    if (!pstChn->bEnabled || !pstChn->bDecEnabled)
        pthread_cond_broadcast(&pstChn->stCond);
    pthread_mutex_unlock(&pstChn->stLock);

    return ret;
}

S32 AO_SendStream(AO_DEV AoDev, AO_CHN AoChn, const AudioStreamS *pstStream, BOOL bBlock) {
    U32 u32Consumed = 0;
    S32 ret;

    if (!bBlock) {
        AoChnCtx *pstChn;
        U32 u32Len;

        AO_CHECK_INIT();
        AO_CHECK_DEV(AoDev);
        AO_CHECK_CHN(AoChn);
        AO_CHECK_POINTER(pstStream);
        if (pstStream->pu8Data == NULL && pstStream->u32Len > 0)
            return SYS_ERR_INVAL;
        pthread_once(&g_stAoOnce, ao_init_once);
        pstChn = &g_stAo.astDev[AoDev].astChn[AoChn];
        pthread_mutex_lock(&pstChn->stLock);
        if (!pstChn->bEnabled) {
            pthread_mutex_unlock(&pstChn->stLock);
            return SYS_ERR_NOT_INIT;
        }
        if (!pstChn->bDecEnabled) {
            pthread_mutex_unlock(&pstChn->stLock);
            return SYS_ERR_INVAL;
        }
        if (pstChn->bDraining || pstChn->bInputEnded) {
            pthread_mutex_unlock(&pstChn->stLock);
            return SYS_ERR_BUSY;
        }
        u32Len = pstStream->u32Len;
        if (u32Len > pstChn->u32DecBufCap) {
            pthread_mutex_unlock(&pstChn->stLock);
            AO_LOG_ERR("dev %d chn %d: %u bytes exceed the decoder input buffer of %u", AoDev, AoChn, u32Len,
                pstChn->u32DecBufCap);
            return SYS_ERR_INVAL;
        }
        /* Try to free decoder buffer space before giving up. */
        ao_dec_pump_locked(pstChn);
        if ((pstChn->eDecMode == AO_DEC_MODE_PACK && pstChn->u32DecLen != 0) ||
            (pstChn->eDecMode == AO_DEC_MODE_STREAM && pstChn->u32DecBufCap - pstChn->u32DecLen < u32Len)) {
            pthread_mutex_unlock(&pstChn->stLock);
            AO_LOG_ERR("dev %d chn %d: decoder input buffer has no room for %u bytes", AoDev, AoChn, u32Len);
            return SYS_ERR_FULL;
        }
        pthread_mutex_unlock(&pstChn->stLock);
    }
    ret = AO_SendStreamEx(AoDev, AoChn, pstStream, bBlock ? AIO_BLOCK_INFINITE : AIO_NO_BLOCK, &u32Consumed);
    if (ret == SYS_ERR_TIMEOUT && u32Consumed == pstStream->u32Len)
        return SYS_ERR_OK;
    if (ret == SYS_ERR_TIMEOUT)
        return SYS_ERR_FULL;

    return ret;
}

BOOL aio_ao_chn_enabled(S32 s32AoDev, S32 s32AoChn) {
    AoChnCtx *pstChn;
    BOOL bEnabled;

    if (s32AoDev < 0 || s32AoDev >= AO_MAX_DEV_NUM || s32AoChn < 0 || s32AoChn >= AO_MAX_CHN_NUM)
        return MPP_FALSE;
    if (!atomic_load(&g_stAo.bInited))
        return MPP_FALSE;
    pthread_once(&g_stAoOnce, ao_init_once);
    pstChn = &g_stAo.astDev[s32AoDev].astChn[s32AoChn];
    pthread_mutex_lock(&pstChn->stLock);
    bEnabled = pstChn->bEnabled;
    pthread_mutex_unlock(&pstChn->stLock);

    return bEnabled;
}

S32 AO_QueryDelay(AO_DEV AoDev, AO_CHN AoChn, AoDelayS *pstDelay) {
    AoDevCtx *pstDev;
    AoChnCtx *pstChn;
    U64 u64QueueUs;

    AO_CHECK_INIT();
    AO_CHECK_DEV(AoDev);
    AO_CHECK_CHN(AoChn);
    AO_CHECK_POINTER(pstDelay);
    pthread_once(&g_stAoOnce, ao_init_once);
    pstDev = &g_stAo.astDev[AoDev];
    pstChn = &pstDev->astChn[AoChn];
    pthread_mutex_lock(&pstChn->stLock);
    if (!pstChn->bEnabled) {
        pthread_mutex_unlock(&pstChn->stLock);
        AO_LOG_ERR("dev %d chn %d is not enabled", AoDev, AoChn);
        return SYS_ERR_NOT_INIT;
    }
    memset(pstDelay, 0, sizeof(*pstDelay));
    u64QueueUs = (U64)pstChn->u32QueueCnt * pstChn->u32InFrames * 1000000ULL / pstChn->u32InRate;
    if (pstChn->pstRs != NULL || pstDev->u64WrittenFrames != 0)
        u64QueueUs += (U64)pstChn->u32FifoLen * 1000000ULL / (U64)pstDev->stAttr.eSampleRate;
    pstDelay->u64Epoch = pstChn->u64Epoch;
    pstDelay->u64SnapshotPTS = aio_ns_to_pts(aio_mono_ns());
    pstDelay->u64QueueDelayUs = u64QueueUs;
    pstDelay->u32ValidMask = AUDIO_DELAY_QUEUE;
    pthread_mutex_unlock(&pstChn->stLock);

    pthread_mutex_lock(&pstDev->stPosLock);
    if (pstDev->bDelayValid) {
        S64 s64Delay = pstDev->s64DelayFrames;

        if (s64Delay < 0)
            s64Delay = 0;
        pstDelay->u64SharedDeviceDelayUs = (U64)s64Delay * 1000000ULL / (U64)pstDev->stAttr.eSampleRate;
        pstDelay->u32ValidMask |= AUDIO_DELAY_DEVICE | AUDIO_DELAY_TOTAL;
        pstDelay->u64TotalDelayUs = pstDelay->u64QueueDelayUs + pstDelay->u64SharedDeviceDelayUs;
    }
    pthread_mutex_unlock(&pstDev->stPosLock);

    return SYS_ERR_OK;
}

S32 AO_QueryPlaybackPosition(AO_DEV AoDev, AO_CHN AoChn, AoPlaybackPositionS *pstPosition) {
    AoDevCtx *pstDev;
    AoChnCtx *pstChn;
    U64 u64Played = 0;

    AO_CHECK_INIT();
    AO_CHECK_DEV(AoDev);
    AO_CHECK_CHN(AoChn);
    AO_CHECK_POINTER(pstPosition);
    pthread_once(&g_stAoOnce, ao_init_once);
    pstDev = &g_stAo.astDev[AoDev];
    pstChn = &pstDev->astChn[AoChn];
    pthread_mutex_lock(&pstChn->stLock);
    if (!pstChn->bEnabled) {
        pthread_mutex_unlock(&pstChn->stLock);
        AO_LOG_ERR("dev %d chn %d is not enabled", AoDev, AoChn);
        return SYS_ERR_NOT_INIT;
    }
    pthread_mutex_lock(&pstDev->stPosLock);
    if (pstDev->bDelayValid) {
        U64 u64Left = pstDev->u64PlayedFrames < pstChn->u64LastSubmitDevFrame ?
            pstChn->u64LastSubmitDevFrame - pstDev->u64PlayedFrames : 0;

        if (u64Left > pstChn->u64Mixed)
            u64Left = pstChn->u64Mixed;
        u64Played = pstChn->u64Mixed - u64Left;
        pstPosition->u32ValidMask |= AUDIO_POS_PLAYED | AUDIO_POS_PTS;
        pstPosition->u64PlayedPTS = pstChn->bPtsSet ?
            aio_ns_to_pts(pstChn->u64FirstPtsNs) + u64Played * 1000ULL / (U64)pstDev->stAttr.eSampleRate : 0;
    }
    pthread_mutex_unlock(&pstDev->stPosLock);
    pstPosition->u64Epoch = pstChn->u64Epoch;
    pstPosition->u64SnapshotPTS = aio_ns_to_pts(aio_mono_ns());
    pstPosition->u32InputSampleRate = pstChn->u32InRate;
    pstPosition->u32OutputSampleRate = (U32)pstDev->stAttr.eSampleRate;
    pstPosition->u64AcceptedInputSamples = pstChn->u64Accepted;
    pstPosition->u64MixedOutputSamples = pstChn->u64Mixed;
    pstPosition->u64SubmittedOutputSamples = pstChn->u64Submitted;
    pstPosition->u64PlayedOutputSamples = u64Played;
    pstPosition->bDraining = pstChn->bDraining;
    pstPosition->bInputEnded = pstChn->bInputEnded;
    pstPosition->u32ValidMask |= AUDIO_POS_ACCEPTED | AUDIO_POS_MIXED | AUDIO_POS_SUBMITTED;
    pthread_mutex_unlock(&pstChn->stLock);

    return SYS_ERR_OK;
}

/* ======================== Channel volume / mute ======================== */

S32 AO_SetChnVolume(AO_DEV AoDev, AO_CHN AoChn, S32 s32VolumeDb, U32 u32FadeMs) {
    AoChnCtx *pstChn;
    S32 ret;

    AO_CHECK_INIT();
    AO_CHECK_DEV(AoDev);
    AO_CHECK_CHN(AoChn);
    if (s32VolumeDb < AIO_VOLUME_MIN_DB || s32VolumeDb > AIO_VOLUME_MAX_DB || u32FadeMs > 60000) {
        AO_LOG_ERR("volume %d dB / fade %u ms out of range", s32VolumeDb, u32FadeMs);
        return SYS_ERR_INVAL;
    }
    ret = ao_ctl_enter();
    if (ret != SYS_ERR_OK)
        return ret;
    pstChn = &g_stAo.astDev[AoDev].astChn[AoChn];
    pthread_mutex_lock(&pstChn->stLock);
    if (!pstChn->bEnabled) {
        pthread_mutex_unlock(&pstChn->stLock);
        AO_CTL_LEAVE(SYS_ERR_NOT_INIT);
    }
    pstChn->s32VolDb = s32VolumeDb;
    aio_gain_set(&pstChn->stVolume, s32VolumeDb,
        (U32)((U64)u32FadeMs * g_stAo.astDev[AoDev].stAttr.eSampleRate / 1000));
    pthread_mutex_unlock(&pstChn->stLock);

    AO_CTL_LEAVE(SYS_ERR_OK);
}

S32 AO_GetChnVolume(AO_DEV AoDev, AO_CHN AoChn, AudioChnVolumeS *pstVolume) {
    AoChnCtx *pstChn;
    float fGain;

    AO_CHECK_INIT();
    AO_CHECK_DEV(AoDev);
    AO_CHECK_CHN(AoChn);
    AO_CHECK_POINTER(pstVolume);
    pthread_once(&g_stAoOnce, ao_init_once);
    pstChn = &g_stAo.astDev[AoDev].astChn[AoChn];
    pthread_mutex_lock(&pstChn->stLock);
    if (!pstChn->bEnabled) {
        pthread_mutex_unlock(&pstChn->stLock);
        return SYS_ERR_NOT_INIT;
    }
    fGain = pstChn->stVolume.fCurrent;
    pstVolume->s32TargetVolumeDb = pstChn->s32VolDb;
    pstVolume->s32CurrentVolumeMilliDb =
        fGain > 0.0f ? (S32)(20000.0f * log10f(fGain)) : AIO_VOLUME_MIN_DB * 1000;
    pstVolume->u32RemainingFadeMs = (U32)((U64)pstChn->stVolume.u32Remaining * 1000 /
        g_stAo.astDev[AoDev].stAttr.eSampleRate);
    pthread_mutex_unlock(&pstChn->stLock);

    return SYS_ERR_OK;
}

S32 AO_SetChnMute(AO_DEV AoDev, AO_CHN AoChn, BOOL bMute, U32 u32FadeMs) {
    AoChnCtx *pstChn;
    S32 ret;

    AO_CHECK_INIT();
    AO_CHECK_DEV(AoDev);
    AO_CHECK_CHN(AoChn);
    if (u32FadeMs > 60000) {
        AO_LOG_ERR("fade %u ms out of range", u32FadeMs);
        return SYS_ERR_INVAL;
    }
    ret = ao_ctl_enter();
    if (ret != SYS_ERR_OK)
        return ret;
    pstChn = &g_stAo.astDev[AoDev].astChn[AoChn];
    pthread_mutex_lock(&pstChn->stLock);
    if (!pstChn->bEnabled) {
        pthread_mutex_unlock(&pstChn->stLock);
        AO_CTL_LEAVE(SYS_ERR_NOT_INIT);
    }
    pstChn->bMuteTarget = bMute ? MPP_TRUE : MPP_FALSE;
    aio_gain_set(&pstChn->stMute, bMute ? AIO_VOLUME_MIN_DB : 0,
        (U32)((U64)u32FadeMs * g_stAo.astDev[AoDev].stAttr.eSampleRate / 1000));
    pthread_mutex_unlock(&pstChn->stLock);

    AO_CTL_LEAVE(SYS_ERR_OK);
}

S32 AO_GetChnMute(AO_DEV AoDev, AO_CHN AoChn, AudioChnMuteS *pstMute) {
    AoChnCtx *pstChn;

    AO_CHECK_INIT();
    AO_CHECK_DEV(AoDev);
    AO_CHECK_CHN(AoChn);
    AO_CHECK_POINTER(pstMute);
    pthread_once(&g_stAoOnce, ao_init_once);
    pstChn = &g_stAo.astDev[AoDev].astChn[AoChn];
    pthread_mutex_lock(&pstChn->stLock);
    if (!pstChn->bEnabled) {
        pthread_mutex_unlock(&pstChn->stLock);
        return SYS_ERR_NOT_INIT;
    }
    pstMute->bTargetMute = pstChn->bMuteTarget;
    pstMute->u32CurrentMuteGainQ16 = (U32)(pstChn->stMute.fCurrent * 65536.0f);
    pstMute->u32RemainingFadeMs = (U32)((U64)pstChn->stMute.u32Remaining * 1000 /
        g_stAo.astDev[AoDev].stAttr.eSampleRate);
    pthread_mutex_unlock(&pstChn->stLock);

    return SYS_ERR_OK;
}

/* ======================== Device volume / mute / track ======================== */

S32 AO_SetVolume(AO_DEV AoDev, S32 s32VolumeDb) {
    AoDevCtx *pstDev;
    S32 ret;

    AO_CHECK_INIT();
    AO_CHECK_DEV(AoDev);
    if (s32VolumeDb < AIO_VOLUME_MIN_DB || s32VolumeDb > AIO_VOLUME_MAX_DB) {
        AO_LOG_ERR("volume %d dB out of range [%d, %d]", s32VolumeDb, AIO_VOLUME_MIN_DB, AIO_VOLUME_MAX_DB);
        return SYS_ERR_INVAL;
    }
    ret = ao_ctl_enter();
    if (ret != SYS_ERR_OK)
        return ret;
    pstDev = &g_stAo.astDev[AoDev];
    pthread_mutex_lock(&pstDev->stGainLock);
    pstDev->s32VolumeDb = s32VolumeDb;
    pthread_mutex_unlock(&pstDev->stGainLock);
    ao_dev_gain_target(pstDev, 0);

    AO_CTL_LEAVE(SYS_ERR_OK);
}

S32 AO_GetVolume(AO_DEV AoDev, S32 *ps32VolumeDb) {
    AO_CHECK_INIT();
    AO_CHECK_DEV(AoDev);
    AO_CHECK_POINTER(ps32VolumeDb);
    pthread_once(&g_stAoOnce, ao_init_once);
    pthread_mutex_lock(&g_stAo.astDev[AoDev].stGainLock);
    *ps32VolumeDb = g_stAo.astDev[AoDev].s32VolumeDb;
    pthread_mutex_unlock(&g_stAo.astDev[AoDev].stGainLock);

    return SYS_ERR_OK;
}

S32 AO_SetAnalogGain(AO_DEV AoDev, const AudioAnalogGainS *pstSetGain) {
    AoDevCtx *pstDev;
    S32 ret, s32AlRet;

    AO_CHECK_INIT();
    AO_CHECK_DEV(AoDev);
    AO_CHECK_POINTER(pstSetGain);
    ret = ao_ctl_enter();
    if (ret != SYS_ERR_OK)
        return ret;
    pstDev = &g_stAo.astDev[AoDev];
    if (g_stAo.pstOps->mixer_set_gain == NULL) {
        AO_LOG_ERR("dev %d: the playback card has no analog gain control", AoDev);
        AO_CTL_LEAVE(SYS_ERR_NOT_FOUND);
    }
    s32AlRet = g_stAo.pstOps->mixer_set_gain((S32)ao_dev_card(pstDev), AIO_AL_DIR_PLAYBACK, pstSetGain);
    AO_CTL_LEAVE(ao_mixer_err(s32AlRet));
}

S32 AO_GetAnalogGain(AO_DEV AoDev, AudioAnalogGainS *pstGain) {
    AoDevCtx *pstDev;
    S32 ret, s32AlRet;

    AO_CHECK_INIT();
    AO_CHECK_DEV(AoDev);
    AO_CHECK_POINTER(pstGain);
    ret = ao_ctl_enter();
    if (ret != SYS_ERR_OK)
        return ret;
    pstDev = &g_stAo.astDev[AoDev];
    if (g_stAo.pstOps->mixer_get_gain == NULL) {
        AO_LOG_ERR("dev %d: the playback card has no analog gain control", AoDev);
        AO_CTL_LEAVE(SYS_ERR_NOT_FOUND);
    }
    s32AlRet = g_stAo.pstOps->mixer_get_gain((S32)ao_dev_card(pstDev), AIO_AL_DIR_PLAYBACK, pstGain);
    AO_CTL_LEAVE(ao_mixer_err(s32AlRet));
}

S32 AO_SetMute(AO_DEV AoDev, BOOL bEnable, const AudioFadeS *pstFade) {
    AoDevCtx *pstDev;
    U32 u32Fade = 0;
    S32 ret;

    AO_CHECK_INIT();
    AO_CHECK_DEV(AoDev);
    ret = ao_ctl_enter();
    if (ret != SYS_ERR_OK)
        return ret;
    pstDev = &g_stAo.astDev[AoDev];
    pthread_mutex_lock(&pstDev->stGainLock);
    pstDev->bMute = bEnable ? MPP_TRUE : MPP_FALSE;
    if (pstFade != NULL) {
        pstDev->stFade = *pstFade;
        if (pstFade->bFade)
            u32Fade = aio_fade_samples(bEnable ? pstFade->eFadeOutRate : pstFade->eFadeInRate);
    } else {
        memset(&pstDev->stFade, 0, sizeof(pstDev->stFade));
    }
    pthread_mutex_unlock(&pstDev->stGainLock);
    ao_dev_gain_target(pstDev, u32Fade);

    AO_CTL_LEAVE(SYS_ERR_OK);
}

S32 AO_GetMute(AO_DEV AoDev, BOOL *pbEnable, AudioFadeS *pstFade) {
    AoDevCtx *pstDev;

    AO_CHECK_INIT();
    AO_CHECK_DEV(AoDev);
    AO_CHECK_POINTER(pbEnable);
    pthread_once(&g_stAoOnce, ao_init_once);
    pstDev = &g_stAo.astDev[AoDev];
    pthread_mutex_lock(&pstDev->stGainLock);
    *pbEnable = pstDev->bMute;
    if (pstFade != NULL)
        *pstFade = pstDev->stFade;
    pthread_mutex_unlock(&pstDev->stGainLock);

    return SYS_ERR_OK;
}

S32 AO_SetTrackMode(AO_DEV AoDev, AudioTrackMode eTrackMode) {
    AoDevCtx *pstDev;
    S32 c, ret;

    AO_CHECK_INIT();
    AO_CHECK_DEV(AoDev);
    if (eTrackMode < AUDIO_TRACK_NORMAL || eTrackMode >= AUDIO_TRACK_MAX) {
        AO_LOG_ERR("invalid track mode %d", (S32)eTrackMode);
        return SYS_ERR_INVAL;
    }
    ret = ao_ctl_enter();
    if (ret != SYS_ERR_OK)
        return ret;
    pstDev = &g_stAo.astDev[AoDev];
    if (eTrackMode != AUDIO_TRACK_NORMAL) {
        for (c = 0; c < AO_MAX_CHN_NUM; c++) {
            if (pstDev->astChn[c].bEnabled && pstDev->astChn[c].u32MapCount != 0) {
                AO_LOG_ERR("dev %d chn %d uses a channel map, track mode has to stay NORMAL", AoDev, c);
                AO_CTL_LEAVE(SYS_ERR_BUSY);
            }
        }
    }
    pthread_mutex_lock(&pstDev->stGainLock);
    pstDev->eTrackMode = eTrackMode;
    pthread_mutex_unlock(&pstDev->stGainLock);

    AO_CTL_LEAVE(SYS_ERR_OK);
}

S32 AO_GetTrackMode(AO_DEV AoDev, AudioTrackMode *peTrackMode) {
    AO_CHECK_INIT();
    AO_CHECK_DEV(AoDev);
    AO_CHECK_POINTER(peTrackMode);
    pthread_once(&g_stAoOnce, ao_init_once);
    pthread_mutex_lock(&g_stAo.astDev[AoDev].stGainLock);
    *peTrackMode = g_stAo.astDev[AoDev].eTrackMode;
    pthread_mutex_unlock(&g_stAo.astDev[AoDev].stGainLock);

    return SYS_ERR_OK;
}

/* ======================== VQE ======================== */

S32 AO_SetVqeAttr(AO_DEV AoDev, AO_CHN AoChn, const AoVqeConfigS *pstVqeConfig) {
    AoChnCtx *pstChn;
    S32 ret;

    AO_CHECK_INIT();
    AO_CHECK_DEV(AoDev);
    AO_CHECK_CHN(AoChn);
    AO_CHECK_POINTER(pstVqeConfig);
    if (!aio_vqe_mask_supported(pstVqeConfig->u32OpenMask, MPP_FALSE)) {
        AO_LOG_ERR("dev %d chn %d: VQE mask 0x%x is not supported on playback", AoDev, AoChn,
            pstVqeConfig->u32OpenMask);
        return SYS_ERR_INVAL;
    }
    ret = ao_ctl_enter();
    if (ret != SYS_ERR_OK)
        return ret;
    pstChn = &g_stAo.astDev[AoDev].astChn[AoChn];
    pthread_mutex_lock(&pstChn->stLock);
    if (pstChn->bEnabled) {
        pthread_mutex_unlock(&pstChn->stLock);
        AO_LOG_ERR("dev %d chn %d is enabled, call before AO_EnableChn", AoDev, AoChn);
        AO_CTL_LEAVE(SYS_ERR_INVAL);
    }
    pstChn->stVqeCfg = *pstVqeConfig;
    pstChn->bVqeCfg = MPP_TRUE;
    pthread_mutex_unlock(&pstChn->stLock);

    AO_CTL_LEAVE(SYS_ERR_OK);
}

S32 AO_GetVqeAttr(AO_DEV AoDev, AO_CHN AoChn, AoVqeConfigS *pstVqeConfig) {
    AoChnCtx *pstChn;

    AO_CHECK_INIT();
    AO_CHECK_DEV(AoDev);
    AO_CHECK_CHN(AoChn);
    AO_CHECK_POINTER(pstVqeConfig);
    pthread_once(&g_stAoOnce, ao_init_once);
    pstChn = &g_stAo.astDev[AoDev].astChn[AoChn];
    pthread_mutex_lock(&pstChn->stLock);
    memset(pstVqeConfig, 0, sizeof(*pstVqeConfig));
    if (pstChn->bVqeCfg)
        *pstVqeConfig = pstChn->stVqeCfg;
    pthread_mutex_unlock(&pstChn->stLock);

    return SYS_ERR_OK;
}

S32 AO_EnableVqe(AO_DEV AoDev, AO_CHN AoChn) {
    AoChnCtx *pstChn;
    U32 c;
    S32 ret;

    AO_CHECK_INIT();
    AO_CHECK_DEV(AoDev);
    AO_CHECK_CHN(AoChn);
    ret = ao_ctl_enter();
    if (ret != SYS_ERR_OK)
        return ret;
    pstChn = &g_stAo.astDev[AoDev].astChn[AoChn];
    pthread_mutex_lock(&pstChn->stLock);
    if (!pstChn->bEnabled || !pstChn->bVqeBuilt) {
        pthread_mutex_unlock(&pstChn->stLock);
        AO_LOG_ERR("dev %d chn %d: no VQE configuration or channel not enabled", AoDev, AoChn);
        AO_CTL_LEAVE(SYS_ERR_NOT_INIT);
    }
    for (c = 0; c < pstChn->u32InChannels && c < AUDIO_MAX_PCM_CHANNELS; c++) {
        aio_vqe_reset(&pstChn->astVqe[c]);
        pstChn->astVqe[c].bEnabled = MPP_TRUE;
    }
    pthread_mutex_unlock(&pstChn->stLock);

    AO_CTL_LEAVE(SYS_ERR_OK);
}

S32 AO_DisableVqe(AO_DEV AoDev, AO_CHN AoChn) {
    AoChnCtx *pstChn;
    U32 c;

    AO_CHECK_INIT();
    AO_CHECK_DEV(AoDev);
    AO_CHECK_CHN(AoChn);
    pthread_once(&g_stAoOnce, ao_init_once);
    pstChn = &g_stAo.astDev[AoDev].astChn[AoChn];
    pthread_mutex_lock(&pstChn->stLock);
    for (c = 0; c < AUDIO_MAX_PCM_CHANNELS; c++)
        pstChn->astVqe[c].bEnabled = MPP_FALSE;
    pthread_mutex_unlock(&pstChn->stLock);

    return SYS_ERR_OK;
}
