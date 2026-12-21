/*
 *------------------------------------------------------------------------------
 * Copyright (C) 2026 SpacemiT (Beijing) Technology Co. Ltd.
 * Use of this source code is governed by the MIT license
 * that can be found in the LICENSE file.
 *
 * @File      :    ai.c
 * @Date      :    2026-11-24
 * @Author    :    SPACEMIT
 * @Brief     :    AI (Audio Input) module: capture and per-channel
 *                 resampling on top of the pcm backend.
 *
 * One capture thread per enabled device reads a period from the backend,
 * timestamps it and hands it to every enabled channel. A channel copies (or
 * resamples) the period into a slot of its own pool; AI_GetFrame lends the
 * slot to the user until AI_ReleaseFrame.
 *
 * Locking: g_stAi.stCtlLock serializes every configuration call. Each
 * channel lock is a leaf that protects the pool, the queue and the channel
 * state against the capture thread and the data path calls.
 *------------------------------------------------------------------------------
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include "ai_api.h"
#include "aio_codec.h"
#include "aio_dsp.h"
#include "aio_event.h"
#include "aio_internal.h"
#include "aio_ref.h"
#include "aio_resample.h"

#define AI_LOG_ERR(fmt, ...) MPP_LOG(MPP_LOG_ERROR, "ai", fmt, ##__VA_ARGS__)
#define AI_LOG_WARN(fmt, ...) MPP_LOG(MPP_LOG_WARN, "ai", fmt, ##__VA_ARGS__)
#define AI_LOG_INFO(fmt, ...) MPP_LOG(MPP_LOG_INFO, "ai", fmt, ##__VA_ARGS__)

/* A capture clock error beyond this restarts the timeline. */
#define AI_RESYNC_NS (200 * AIO_NS_PER_MS)
/* Share of the measured clock error applied per period. */
#define AI_DRIFT_DIV 32
#define AI_SLOT_INVALID ((U32)-1)
#define AI_ENC_PLUGIN_MAX 8U

typedef struct _AiEncPlugin {
    BOOL bUsed;
    S32 s32Handle;
    U32 u32InUse;
    AiEncoderS stDesc;
} AiEncPlugin;

static AiEncPlugin g_astAiEnc[AI_ENC_PLUGIN_MAX];
static pthread_mutex_t g_stAiEncLock = PTHREAD_MUTEX_INITIALIZER;

/* ======================== Internal State ======================== */

typedef enum _AiSlotState {
    AI_SLOT_FREE = 0,
    AI_SLOT_QUEUED,
    AI_SLOT_HELD,
} AiSlotState;

typedef struct _AiSlot {
    AiSlotState eState;
    U32 u32Seq;
    U32 u32Flags;
    U64 u64PtsNs;
    /* AEC reference frame copied for the user (AI_GetFrame). */
    BOOL bRefValid;
    U32 u32RefSeq;
    U32 u32RefLen;
    U64 u64RefPtsNs;
    U64 u64RefEpoch;
} AiSlot;

/* Frame memory of one channel generation. It outlives the channel while the
 * user still holds frames, so that their pointers stay valid. */
typedef struct _AiPool {
    struct _AiPool *pstNext; /* list of pools orphaned by DisableChn */
    U64 u64Epoch;
    U32 u32SlotCnt;
    U32 u32SlotBytes;
    U32 u32HeldCnt;
    U32 u32QueueCap;
    U32 u32QueueHead;
    U32 u32QueueCnt;
    AiSlot *pstSlots;
    U32 *pu32Queue; /* slot ids in capture order */
    U8 *pu8Mem;
    U32 u32RefBytes; /* AEC reference copy per slot, 0 without one */
    U8 *pu8RefMem;
} AiPool;

typedef struct _AiStreamSlot {
    AiSlotState eState;
    U32 u32Seq;
    U64 u64PtsNs;
    U32 u32Len;
} AiStreamSlot;

/* The stream slot id carries the pool generation in its high bits, so a
 * stale descriptor cannot match a new pool that happens to reuse the memory
 * of a retired one. */
#define AI_STREAM_SLOT(id) ((U32)((id) & 0xFFFFu))
#define AI_STREAM_GEN(id) ((U32)((id) >> 16))
#define AI_STREAM_ID(gen, slot) ((((U32)(gen)) << 16) | ((U32)(slot)))

typedef struct _AiStreamPool {
    struct _AiStreamPool *pstNext;
    U64 u64Epoch;
    U32 u32Gen;
    U32 u32SlotCnt;
    U32 u32SlotBytes;
    U32 u32HeldCnt;
    U32 u32QueueCap;
    U32 u32QueueHead;
    U32 u32QueueCnt;
    AiStreamSlot *pstSlots;
    U32 *pu32Queue;
    U8 *pu8Mem;
} AiStreamPool;

typedef struct _AiChnCtx {
    pthread_mutex_t stLock;
    pthread_cond_t stCond;
    BOOL bEnabled;
    BOOL bLost; /* the device disappeared under the channel */
    U32 u32Waiters;
    U64 u64Epoch; /* bumped by every EnableChn */
    AiPool *pstPool;
    AiPool *pstOrphans;
    U32 u32UsrDepth;
    U32 u32DevId; /* owning device, used by the processing helpers */

    /* Channel parameters, written while the channel is disabled. */
    U32 u32ParamUsrDepth;
    U32 u32ParamQueueFrames;
    AudioDropPolicy eDropPolicy;
    U32 u32MapCount;
    S32 as32Map[AUDIO_MAX_PCM_CHANNELS];

    /* VQE request, written while the channel is disabled. */
    BOOL bVqeCfg;
    AiVqeConfigS stVqeCfg;

    /* Processing state, fixed at EnableChn. */
    U32 u32OutChannels;
    BOOL bVqeBuilt;
    AioVqe astVqe[AUDIO_MAX_PCM_CHANNELS];
    float *pfProc;
    float *pfTmp;
    float *pfOut;
    BOOL bMute;
    S32 s32VolumeDb;
    S32 s32MuteGainDb;

    S32 s32DataFd; /* readable when a frame is queued */
    BOOL bDataSignaled; /* s32DataFd currently readable */
    S32 s32SaveFd; /* debug save file */
    U64 u64SavedBytes;
    U32 u32SaveLimit;

    /* Resampling request, set while the channel is disabled. */
    BOOL bReSmp;
    AudioSampleRate eReSmpRate;

    /* Output format, fixed at EnableChn. */
    AudioBitWidth eBitWidth;
    AudioPcmFormat eFormat;
    U32 u32Channels;
    U32 u32DevRate;
    U32 u32OutRate;
    U32 u32OutFrames; /* sample points per delivered frame */

    AioResampler *pstRs;
    float *pfFifo; /* resampled frames not yet cut into a slot */
    U32 u32FifoCap;
    U32 u32FifoLen;

    /* Position on the device timeline, capture thread only. */
    U64 u64TlGen;
    U64 u64InBase;
    U64 u64OutCnt;
    BOOL bDiscont;
    U32 u32Seq;

    U64 u64Dropped;
    U32 u32PeakQueued;

    /* Identity. */
    U32 u32ChnId;

    /* Encoder attachment (AI_EnableEncChn). */
    BOOL bEncEnabled;
    BOOL bEncPlugin;
    S32 s32EncHandle;
    AiEncoderS stEncPlugin;
    VOID *pEncCtx;
    AioCodec stEncCodec;
    U32 u32EncMaxFrm;
    U8 *pu8EncOut;
    U8 *pu8EncPcm;
    AiStreamPool *pstStreamPool;
    AiStreamPool *pstStreamOrphans;
    U32 u32StreamSeq;
    U32 u32StreamPoolGen;
    U32 u32StreamUsrDepth;
    U64 u64EncLogNs;
    U32 u32EncLogSkip;

    /* AEC reference path, configured before EnableChn. */
    BOOL bAecRefCfg;
    S32 s32AecAoDev;
    S32 s32AecAoChn;
    BOOL bAecRefAttached;
    BOOL bAecGeomValid;
    AioRefGeom stAecGeom;
    BOOL bVqeAecCfg;
    S32 s32VqeAoDev;
    S32 s32VqeAoChn;
    BOOL bVqeRefAttached;
    BOOL bVqeGeomValid;
    AioRefGeom stVqeGeom;
    BOOL bVqeRefBuilt;
    AioResampler *apstRefRs[AUDIO_MAX_PCM_CHANNELS];
    U32 u32RefFrac;
    U32 u32RefMaxAo;
    U8 *pu8RefIn;
    float *pfRefFloat;
    float *pfRefMono;
    float *apfRefFifo[AUDIO_MAX_PCM_CHANNELS];
    U32 au32RefFifoLen[AUDIO_MAX_PCM_CHANNELS];
    U32 au32RefFifoCap[AUDIO_MAX_PCM_CHANNELS];
    float *pfRefFrame;
    BOOL bVqeRsValid;
    U64 u64VqeRsBaseNs;
    U64 u64VqeRsFed;
    U64 u64VqeRsLastNs;
} AiChnCtx;

typedef struct _AiDevCtx {
    BOOL bAttrSet;
    AioDevAttrS stAttr;
    AudioPcmFormat eFormat;
    BOOL bMicSet;
    MicAttrS stMic;

    BOOL bEnabled;
    AioAlPcm *pstPcm;
    AioEventQueue stEvents;
    U64 u64EventEpoch;
    pthread_mutex_t stGainLock;

    /* Device-level controls, capture thread only while enabled. */
    S32 s32VolumeDb;
    BOOL bMute;
    AudioFadeS stFade;
    AudioTrackMode eTrackMode;
    float fGain;      /* current period multiplier of volume and mute */
    float fGainStep;
    float fGainTarget;
    U32 u32GainLeft;  /* periods left in the current ramp */
    pthread_t stThread;
    atomic_bool bRun;
    atomic_bool bLost;
    S32 s32WakeFd;
    U32 u32FrameBytes;
    U8 *pu8Raw;
    float *pfRaw;
    BOOL bRawFloat;

    /* Timeline, capture thread only. Frame 0 was captured at u64AnchorNs. */
    BOOL bAnchored;
    U64 u64AnchorNs;
    U64 u64Frames;
    U64 u64TlGen;

    atomic_ullong u64Xruns;
    U64 u64LogNs;
    U32 u32LogSkip;

    AiChnCtx astChn[AI_MAX_CHN_NUM];
} AiDevCtx;

typedef struct _AiModCtx {
    pthread_mutex_t stCtlLock;
    atomic_bool bInited;
    const AioAlOps *pstOps;
    AiDevCtx astDev[AI_MAX_DEV_NUM];
} AiModCtx;

static AiModCtx g_stAi = {.stCtlLock = PTHREAD_MUTEX_INITIALIZER};
static pthread_once_t g_stAiOnce = PTHREAD_ONCE_INIT;

/* ======================== Validation Helpers ======================== */

#define AI_CHECK_DEV(dev)                              \
    do {                                               \
        if (((dev) < 0) || ((dev) >= AI_MAX_DEV_NUM)) { \
            AI_LOG_ERR("invalid dev %d", (dev));       \
            return SYS_ERR_INVAL;                      \
        }                                              \
    } while (0)

#define AI_CHECK_CHN(chn)                              \
    do {                                               \
        if (((chn) < 0) || ((chn) >= AI_MAX_CHN_NUM)) { \
            AI_LOG_ERR("invalid chn %d", (chn));       \
            return SYS_ERR_INVAL;                      \
        }                                              \
    } while (0)

#define AI_CHECK_POINTER(ptr)           \
    do {                                \
        if (NULL == (ptr)) {            \
            AI_LOG_ERR("null pointer"); \
            return SYS_ERR_INVAL;       \
        }                               \
    } while (0)

#define AI_CHECK_INIT()                         \
    do {                                        \
        if (!atomic_load(&g_stAi.bInited)) {    \
            AI_LOG_ERR("not initialized");      \
            return SYS_ERR_NOT_INIT;            \
        }                                       \
    } while (0)

static VOID ai_init_once(VOID) {
    S32 d, c;

    for (d = 0; d < AI_MAX_DEV_NUM; d++) {
        g_stAi.astDev[d].s32WakeFd = -1;
        pthread_mutex_init(&g_stAi.astDev[d].stGainLock, NULL);
        g_stAi.astDev[d].fGain = 1.0f;
        g_stAi.astDev[d].fGainTarget = 1.0f;
        pthread_mutex_init(&g_stAi.astDev[d].stEvents.stLock, NULL);
        aio_cond_init(&g_stAi.astDev[d].stEvents.stCond);
        g_stAi.astDev[d].stEvents.s32Fd = -1;
        for (c = 0; c < AI_MAX_CHN_NUM; c++) {
            pthread_mutex_init(&g_stAi.astDev[d].astChn[c].stLock, NULL);
            aio_cond_init(&g_stAi.astDev[d].astChn[c].stCond);
            g_stAi.astDev[d].astChn[c].s32DataFd = -1;
            g_stAi.astDev[d].astChn[c].s32SaveFd = -1;
            g_stAi.astDev[d].astChn[c].u32DevId = (U32)d;
            g_stAi.astDev[d].astChn[c].u32ChnId = (U32)c;
            g_stAi.astDev[d].astChn[c].eDropPolicy = AUDIO_DROP_OLDEST_QUEUED;
        }
    }
}

/* Take the control lock; fails when the module is not initialized. */
static S32 ai_ctl_enter(VOID) {
    pthread_once(&g_stAiOnce, ai_init_once);
    pthread_mutex_lock(&g_stAi.stCtlLock);
    if (!atomic_load(&g_stAi.bInited)) {
        pthread_mutex_unlock(&g_stAi.stCtlLock);
        AI_LOG_ERR("not initialized");
        return SYS_ERR_NOT_INIT;
    }

    return SYS_ERR_OK;
}

#define AI_CTL_LEAVE(ret)                          \
    do {                                           \
        pthread_mutex_unlock(&g_stAi.stCtlLock);   \
        return (ret);                              \
    } while (0)

/* ======================== Pool ======================== */

static AiPool *ai_pool_create(U32 u32SlotCnt, U32 u32QueueCap, U32 u32SlotBytes, U32 u32RefBytes, U64 u64Epoch) {
    size_t szSlots = (size_t)u32SlotCnt * sizeof(AiSlot);
    size_t szQueue = (size_t)u32QueueCap * sizeof(U32);
    size_t szPcm = (size_t)u32SlotCnt * u32SlotBytes;
    size_t szRef = (size_t)u32SlotCnt * u32RefBytes;
    AiPool *pstPool = (AiPool *)calloc(1, sizeof(AiPool) + szSlots + szQueue + szPcm + szRef);

    if (pstPool == NULL)
        return NULL;
    pstPool->u64Epoch = u64Epoch;
    pstPool->u32SlotCnt = u32SlotCnt;
    pstPool->u32SlotBytes = u32SlotBytes;
    pstPool->u32QueueCap = u32QueueCap;
    pstPool->pstSlots = (AiSlot *)(pstPool + 1);
    pstPool->pu32Queue = (U32 *)((U8 *)pstPool->pstSlots + szSlots);
    pstPool->pu8Mem = (U8 *)pstPool->pu32Queue + szQueue;
    pstPool->u32RefBytes = u32RefBytes;
    pstPool->pu8RefMem = u32RefBytes != 0 ? pstPool->pu8Mem + szPcm : NULL;

    return pstPool;
}

/* A free slot for a new frame. A full queue first gives up its oldest
 * pending frame; frames the user holds are never touched. */
static U32 ai_pool_get_slot(AiChnCtx *pstChn) {
    AiPool *pstPool = pstChn->pstPool;
    U32 i;

    if (pstPool->u32QueueCnt == pstPool->u32QueueCap) {
        U32 u32Old;

        if (pstChn->eDropPolicy == AUDIO_DROP_NEWEST) {
            /* The frame that arrived last is the one that goes away. */
            pstChn->u64Dropped++;
            return AI_SLOT_INVALID;
        }
        u32Old = pstPool->pu32Queue[pstPool->u32QueueHead];
        pstPool->u32QueueHead = (pstPool->u32QueueHead + 1) % pstPool->u32QueueCap;
        pstPool->u32QueueCnt--;
        pstPool->pstSlots[u32Old].eState = AI_SLOT_FREE;
        pstChn->u64Dropped++;
    }
    for (i = 0; i < pstPool->u32SlotCnt; i++) {
        if (pstPool->pstSlots[i].eState == AI_SLOT_FREE)
            return i;
    }

    return AI_SLOT_INVALID;
}

/* ======================== Capture Path ======================== */

/*
 * Keep the data-ready fd level triggered: readable exactly while a frame is
 * queued. The counter is only ever 0 or 1 and only touched here, under the
 * channel lock. Call after every change of the queue count.
 */
static VOID ai_chn_sync_data_fd(AiChnCtx *pstChn) {
    BOOL bReady = pstChn->pstPool != NULL && pstChn->pstPool->u32QueueCnt > 0;
    uint64_t u64Val = 1;

    if (pstChn->s32DataFd < 0 || bReady == pstChn->bDataSignaled)
        return;
    if (bReady) {
        if (write(pstChn->s32DataFd, &u64Val, sizeof(u64Val)) < 0) {
            /* Cannot fail for a counter of 0 or 1. */
        }
    } else if (read(pstChn->s32DataFd, &u64Val, sizeof(u64Val)) < 0) {
        /* Already zero. */
    }
    pstChn->bDataSignaled = bReady;
}

/* Advance the device volume/mute ramp by one capture period. */
static float ai_dev_gain_step(AiDevCtx *pstDev) {
    float fGain;

    pthread_mutex_lock(&pstDev->stGainLock);
    if (pstDev->u32GainLeft > 0) {
        pstDev->fGain += pstDev->fGainStep;
        if (--pstDev->u32GainLeft == 0)
            pstDev->fGain = pstDev->fGainTarget;
    }
    fGain = pstDev->fGain;
    pthread_mutex_unlock(&pstDev->stGainLock);

    return fGain;
}

/* Aim volume and mute at the level they stand for now, over one fade. */
static VOID ai_dev_gain_target(AiDevCtx *pstDev, U32 u32FadeSamples) {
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


/* ======================== Encoder attachment ======================== */

static S32 ai_enc_plugin_acquire(AudioCodecType eType, AiEncoderS *pstDesc, S32 *ps32Handle) {
    S32 i;

    pthread_mutex_lock(&g_stAiEncLock);
    for (i = 0; i < (S32)AI_ENC_PLUGIN_MAX; i++) {
        if (g_astAiEnc[i].bUsed && g_astAiEnc[i].stDesc.eCodecType == eType) {
            g_astAiEnc[i].u32InUse++;
            *pstDesc = g_astAiEnc[i].stDesc;
            *ps32Handle = g_astAiEnc[i].s32Handle;
            pthread_mutex_unlock(&g_stAiEncLock);
            return SYS_ERR_OK;
        }
    }
    pthread_mutex_unlock(&g_stAiEncLock);

    return SYS_ERR_NOT_FOUND;
}

static VOID ai_enc_plugin_release(S32 s32Handle) {
    S32 i;

    pthread_mutex_lock(&g_stAiEncLock);
    for (i = 0; i < (S32)AI_ENC_PLUGIN_MAX; i++) {
        if (g_astAiEnc[i].bUsed && g_astAiEnc[i].s32Handle == s32Handle) {
            if (g_astAiEnc[i].u32InUse > 0)
                g_astAiEnc[i].u32InUse--;
            break;
        }
    }
    pthread_mutex_unlock(&g_stAiEncLock);
}

static AiStreamPool *ai_stream_pool_create(U32 u32SlotCnt, U32 u32QueueCap, U32 u32SlotBytes, U64 u64Epoch,
    U32 u32Gen) {
    size_t szSlots = (size_t)u32SlotCnt * sizeof(AiStreamSlot);
    size_t szQueue = (size_t)u32QueueCap * sizeof(U32);
    AiStreamPool *pstPool = (AiStreamPool *)calloc(1, sizeof(AiStreamPool) + szSlots + szQueue +
        (size_t)u32SlotCnt * u32SlotBytes);

    if (pstPool == NULL)
        return NULL;
    pstPool->u64Epoch = u64Epoch;
    pstPool->u32Gen = u32Gen;
    pstPool->u32SlotCnt = u32SlotCnt;
    pstPool->u32SlotBytes = u32SlotBytes;
    pstPool->u32QueueCap = u32QueueCap;
    pstPool->pstSlots = (AiStreamSlot *)(pstPool + 1);
    pstPool->pu32Queue = (U32 *)((U8 *)pstPool->pstSlots + szSlots);
    pstPool->pu8Mem = (U8 *)pstPool->pu32Queue + szQueue;

    return pstPool;
}

static VOID ai_enc_release_locked(AiChnCtx *pstChn) {
    if (pstChn->bEncEnabled) {
        if (pstChn->bEncPlugin && pstChn->pEncCtx != NULL && pstChn->stEncPlugin.pfnCloseEncoder != NULL)
            (VOID)pstChn->stEncPlugin.pfnCloseEncoder(pstChn->pEncCtx);
        if (pstChn->bEncPlugin && pstChn->s32EncHandle != 0)
            ai_enc_plugin_release(pstChn->s32EncHandle);
        pstChn->bEncEnabled = MPP_FALSE;
        pstChn->bEncPlugin = MPP_FALSE;
        pstChn->pEncCtx = NULL;
        pstChn->s32EncHandle = 0;
        memset(&pstChn->stEncPlugin, 0, sizeof(pstChn->stEncPlugin));
    }
    free(pstChn->pu8EncOut);
    pstChn->pu8EncOut = NULL;
    free(pstChn->pu8EncPcm);
    pstChn->pu8EncPcm = NULL;
    if (pstChn->pstStreamPool != NULL) {
        AiStreamPool *pstPool = pstChn->pstStreamPool;

        pstChn->pstStreamPool = NULL;
        if (pstPool->u32HeldCnt == 0) {
            /* Nothing is on loan from this pool anymore: release it now. */
            free(pstPool);
        } else {
            /* Held frames keep pointers into the pool: free it when the last
             * one comes back in AI_ReleaseStream. */
            pstPool->pstNext = pstChn->pstStreamOrphans;
            pstChn->pstStreamOrphans = pstPool;
        }
    }
    pthread_cond_broadcast(&pstChn->stCond);
}

static VOID ai_stream_push(AiChnCtx *pstChn, const U8 *pu8Data, U32 u32Len, U64 u64PtsNs) {
    AiStreamPool *pstPool = pstChn->pstStreamPool;
    U32 u32Slot = AI_SLOT_INVALID, i;
    U32 u32Seq;
    AiStreamSlot *pstSlot;

    if (pstPool == NULL || u32Len > pstPool->u32SlotBytes)
        return;
    /* Every produced frame takes a number, so a drop shows as a gap. */
    u32Seq = pstChn->u32StreamSeq++;
    if (pstPool->u32QueueCnt == pstPool->u32QueueCap) {
        U32 u32Old;

        if (pstChn->eDropPolicy == AUDIO_DROP_NEWEST)
            return;
        u32Old = pstPool->pu32Queue[pstPool->u32QueueHead];
        pstPool->u32QueueHead = (pstPool->u32QueueHead + 1) % pstPool->u32QueueCap;
        pstPool->u32QueueCnt--;
        pstPool->pstSlots[u32Old].eState = AI_SLOT_FREE;
    }
    for (i = 0; i < pstPool->u32SlotCnt; i++) {
        if (pstPool->pstSlots[i].eState == AI_SLOT_FREE) {
            u32Slot = i;
            break;
        }
    }
    if (u32Slot == AI_SLOT_INVALID)
        return;
    memcpy(pstPool->pu8Mem + (size_t)u32Slot * pstPool->u32SlotBytes, pu8Data, u32Len);
    pstSlot = &pstPool->pstSlots[u32Slot];
    pstSlot->eState = AI_SLOT_QUEUED;
    pstSlot->u32Seq = u32Seq;
    pstSlot->u64PtsNs = u64PtsNs;
    pstSlot->u32Len = u32Len;
    pstPool->pu32Queue[(pstPool->u32QueueHead + pstPool->u32QueueCnt) % pstPool->u32QueueCap] = u32Slot;
    pstPool->u32QueueCnt++;
    pthread_cond_broadcast(&pstChn->stCond);
}

static VOID ai_chn_encode(AiChnCtx *pstChn, const U8 *pu8Pcm, U32 u32PcmSeq, U64 u64PtsNs) {
    U32 u32OutLen = 0;

    if (pstChn->bEncPlugin) {
        AudioFrameS stFrame;
        S32 ret;

        memset(&stFrame, 0, sizeof(stFrame));
        stFrame.eBitWidth = pstChn->eBitWidth;
        stFrame.eSoundMode = aio_sound_mode(pstChn->u32OutChannels);
        stFrame.eSampleRate = (AudioSampleRate)pstChn->u32OutRate;
        stFrame.s32Channels = (S32)pstChn->u32OutChannels;
        stFrame.pu8Data = (U8 *)pu8Pcm;
        stFrame.u32Len = pstChn->u32OutFrames * pstChn->u32OutChannels * aio_format_bytes(pstChn->eFormat);
        stFrame.u64PTS = aio_ns_to_pts(u64PtsNs);
        stFrame.u32Seq = u32PcmSeq;
        stFrame.u32SlotId = 0;
        stFrame.ePcmFormat = pstChn->eFormat;
        stFrame.u32Flags = 0;
        stFrame.u64Epoch = pstChn->u64Epoch;
        u32OutLen = pstChn->u32EncMaxFrm;
        ret = pstChn->stEncPlugin.pfnEncodeFrm(pstChn->pEncCtx, &stFrame, pstChn->pu8EncOut, &u32OutLen);
        if (ret != SYS_ERR_OK) {
            if (aio_log_allow(&pstChn->u64EncLogNs, &pstChn->u32EncLogSkip))
                AI_LOG_WARN("dev %d chn %d: encoder plugin error %d (%u suppressed)", pstChn->u32DevId,
                    pstChn->u32ChnId, ret, pstChn->u32EncLogSkip);
            aio_event_post(&g_stAi.astDev[pstChn->u32DevId].stEvents, AUDIO_EVENT_ERROR, (S32)pstChn->u32DevId,
                (S32)pstChn->u32ChnId, 0, AI_ERR_ENCODER);
            return;
        }
        if (u32OutLen > pstChn->u32EncMaxFrm) {
            if (aio_log_allow(&pstChn->u64EncLogNs, &pstChn->u32EncLogSkip))
                AI_LOG_WARN("dev %d chn %d: encoder plugin wrote %u bytes, max is %u (%u suppressed)",
                    pstChn->u32DevId, pstChn->u32ChnId, u32OutLen, pstChn->u32EncMaxFrm, pstChn->u32EncLogSkip);
            aio_event_post(&g_stAi.astDev[pstChn->u32DevId].stEvents, AUDIO_EVENT_ERROR, (S32)pstChn->u32DevId,
                (S32)pstChn->u32ChnId, 0, AI_ERR_ENCODER);
            return;
        }
    } else {
        u32OutLen = aio_codec_encode(&pstChn->stEncCodec, (const S16 *)pu8Pcm, pstChn->pu8EncOut);
    }
    if (u32OutLen > 0)
        ai_stream_push(pstChn, pstChn->pu8EncOut, u32OutLen, u64PtsNs);
}

/* ======================== AEC reference ======================== */

static VOID ai_chn_ref_copy(AiChnCtx *pstChn, U32 u32Slot, U64 u64PtsNs) {
    AiPool *pstPool = pstChn->pstPool;
    AiSlot *pstSlot = &pstPool->pstSlots[u32Slot];
    U8 *pu8Dst = pstPool->pu8RefMem + (size_t)u32Slot * pstPool->u32RefBytes;

    if (!pstChn->bAecGeomValid)
        return;
    if (aio_ref_slot_at(pstChn->s32AecAoDev, pstChn->s32AecAoChn, &pstChn->stAecGeom, u64PtsNs, pu8Dst,
        pstPool->u32RefBytes, &pstSlot->u32RefLen, &pstSlot->u64RefPtsNs, &pstSlot->u32RefSeq,
        &pstSlot->u64RefEpoch))
        pstSlot->bRefValid = MPP_TRUE;
}

static U64 ai_ns_frames_ceil(U64 u64Ns, U64 u64Rate) {
    return (u64Ns / 1000000000ULL) * u64Rate + ((u64Ns % 1000000000ULL) * u64Rate + 999999999ULL) / 1000000000ULL;
}

static U64 ai_frames_to_ns_u64(U64 u64Frames, U64 u64Rate) {
    return (u64Frames / u64Rate) * 1000000000ULL + (u64Frames % u64Rate) * 1000000000ULL / u64Rate;
}

static VOID ai_ref_reset_vqe_rs(AiChnCtx *pstChn) {
    U32 c;

    for (c = 0; c < AUDIO_MAX_PCM_CHANNELS; c++) {
        if (pstChn->apstRefRs[c] != NULL)
            aio_resampler_reset(pstChn->apstRefRs[c]);
        pstChn->au32RefFifoLen[c] = 0;
    }
    pstChn->bVqeRsValid = MPP_FALSE;
    pstChn->u64VqeRsBaseNs = 0;
    pstChn->u64VqeRsFed = 0;
    pstChn->u64VqeRsLastNs = 0;
}

/* Fetch the far-end reference of one channel frame at the AI rate. */
static BOOL ai_ref_fetch_vqe(AiChnCtx *pstChn, U64 u64PtsNs) {
    U32 u32AoCh = pstChn->stVqeGeom.u32Channels;
    U32 u32AiCh = pstChn->u32Channels;
    U32 u32Frames = pstChn->u32OutFrames;
    U32 u32RateAi = pstChn->u32OutRate;
    U32 u32RateAo = pstChn->stVqeGeom.u32Rate;
    U32 u32Nao, c, i;
    BOOL bValid;

    if (!pstChn->bVqeGeomValid || u32AoCh == 0 || u32AiCh == 0) {
        memset(pstChn->pfRefFrame, 0, (size_t)u32Frames * u32AiCh * sizeof(float));
        return MPP_FALSE;
    }
    if (u32RateAo == u32RateAi) {
        u32Nao = u32Frames;
        bValid = aio_ref_read(pstChn->s32VqeAoDev, pstChn->s32VqeAoChn, &pstChn->stVqeGeom, u64PtsNs,
            u32Nao, pstChn->pu8RefIn, NULL);
        if (bValid)
            aio_pcm_to_float(pstChn->pu8RefIn, pstChn->pfRefFloat, u32Nao * u32AoCh, pstChn->stVqeGeom.eFormat);
        else
            memset(pstChn->pfRefFloat, 0, (size_t)u32Nao * u32AoCh * sizeof(float));
        for (c = 0; c < u32AiCh; c++) {
            U32 u32Src = c < u32AoCh ? c : u32AoCh - 1;
            float *pfDst = pstChn->pfRefFrame + (size_t)c * u32Frames;

            for (i = 0; i < u32Frames; i++)
                pfDst[i] = pstChn->pfRefFloat[(size_t)i * u32AoCh + u32Src];
        }
        return bValid;
    }
    {
        U32 u32Delay = aio_resampler_delay(pstChn->apstRefRs[0]);
        U64 u64FrameNs = (U64)u32Frames * 1000000000ULL / u32RateAi;
        U64 u64Need;
        BOOL bAnyValid = MPP_FALSE;

        /* The resampler needs lookahead input before it emits a frame: keep
         * the input stream a filter delay ahead of the capture frame so every
         * frame gets a full reference aligned with its PTS. */
        if (!pstChn->bVqeRsValid ||
            u64PtsNs < pstChn->u64VqeRsLastNs ||
            u64PtsNs - pstChn->u64VqeRsLastNs > 2 * u64FrameNs) {
            ai_ref_reset_vqe_rs(pstChn);
            pstChn->bVqeRsValid = MPP_TRUE;
            pstChn->u64VqeRsBaseNs = u64PtsNs;
        }
        pstChn->u64VqeRsLastNs = u64PtsNs;
        u64Need = ai_ns_frames_ceil(u64PtsNs - pstChn->u64VqeRsBaseNs + u64FrameNs, u32RateAo) + u32Delay + 1;
        while (pstChn->u64VqeRsFed < u64Need) {
            U64 u64Rem = u64Need - pstChn->u64VqeRsFed;
            U32 u32Chunk = u64Rem > pstChn->u32RefMaxAo ? pstChn->u32RefMaxAo : (U32)u64Rem;
            U64 u64Start = pstChn->u64VqeRsBaseNs + ai_frames_to_ns_u64(pstChn->u64VqeRsFed, u32RateAo);

            bValid = aio_ref_read(pstChn->s32VqeAoDev, pstChn->s32VqeAoChn, &pstChn->stVqeGeom, u64Start,
                u32Chunk, pstChn->pu8RefIn, NULL);
            if (bValid) {
                aio_pcm_to_float(pstChn->pu8RefIn, pstChn->pfRefFloat, u32Chunk * u32AoCh,
                    pstChn->stVqeGeom.eFormat);
                bAnyValid = MPP_TRUE;
            } else {
                memset(pstChn->pfRefFloat, 0, (size_t)u32Chunk * u32AoCh * sizeof(float));
            }
            for (c = 0; c < u32AiCh; c++) {
                U32 u32Src = c < u32AoCh ? c : u32AoCh - 1;
                U32 u32Len = pstChn->au32RefFifoLen[c];
                U32 u32Cap = pstChn->au32RefFifoCap[c];
                U32 u32Out;

                for (i = 0; i < u32Chunk; i++)
                    pstChn->pfRefMono[i] = pstChn->pfRefFloat[(size_t)i * u32AoCh + u32Src];
                if (u32Len >= u32Cap)
                    u32Len = 0;
                u32Out = aio_resampler_process(pstChn->apstRefRs[c], pstChn->pfRefMono, u32Chunk,
                    pstChn->apfRefFifo[c] + u32Len, u32Cap - u32Len);
                pstChn->au32RefFifoLen[c] = u32Len + u32Out;
            }
            pstChn->u64VqeRsFed += u32Chunk;
        }
        for (c = 0; c < u32AiCh; c++) {
            float *pfDst = pstChn->pfRefFrame + (size_t)c * u32Frames;
            float *pfFifo = pstChn->apfRefFifo[c];
            U32 u32Len = pstChn->au32RefFifoLen[c];

            for (i = 0; i < u32Frames; i++)
                pfDst[i] = i < u32Len ? pfFifo[i] : 0.0f;
            if (u32Len > u32Frames) {
                memmove(pfFifo, pfFifo + u32Frames, (size_t)(u32Len - u32Frames) * sizeof(float));
                u32Len -= u32Frames;
            } else {
                u32Len = 0;
            }
            pstChn->au32RefFifoLen[c] = u32Len;
        }

        return bAnyValid;
    }
}

static S32 ai_ref_setup(AiChnCtx *pstChn, U32 u32OutFrames, U32 u32Ch, U32 u32OutRate) {
    U32 c;
    U64 u64Max;

    pstChn->bVqeRefBuilt = MPP_FALSE;
    if (!pstChn->bVqeGeomValid || pstChn->stVqeGeom.u32Channels == 0 || pstChn->stVqeGeom.u32Rate == 0)
        return SYS_ERR_OK;
    u64Max = ((U64)u32OutFrames * pstChn->stVqeGeom.u32Rate + u32OutRate - 1) / u32OutRate + 4;
    if (u64Max > 65536)
        return SYS_ERR_INVAL;
    pstChn->u32RefMaxAo = (U32)u64Max;
    pstChn->u32RefFrac = 0;
    pstChn->bVqeRsValid = MPP_FALSE;
    pstChn->u64VqeRsBaseNs = 0;
    pstChn->u64VqeRsFed = 0;
    pstChn->u64VqeRsLastNs = 0;
    pstChn->pu8RefIn = (U8 *)calloc((size_t)pstChn->u32RefMaxAo * pstChn->stVqeGeom.u32Channels,
        aio_format_bytes(pstChn->stVqeGeom.eFormat));
    pstChn->pfRefFloat = (float *)calloc((size_t)pstChn->u32RefMaxAo * pstChn->stVqeGeom.u32Channels,
        sizeof(float));
    pstChn->pfRefMono = (float *)calloc(pstChn->u32RefMaxAo, sizeof(float));
    pstChn->pfRefFrame = (float *)calloc((size_t)u32OutFrames * u32Ch, sizeof(float));
    if (pstChn->pu8RefIn == NULL || pstChn->pfRefFloat == NULL || pstChn->pfRefMono == NULL ||
        pstChn->pfRefFrame == NULL)
        return SYS_ERR_NOMEM;
    if (pstChn->stVqeGeom.u32Rate != u32OutRate) {
        for (c = 0; c < u32Ch && c < AUDIO_MAX_PCM_CHANNELS; c++) {
            pstChn->apstRefRs[c] = aio_resampler_create(pstChn->stVqeGeom.u32Rate, u32OutRate, 1,
                pstChn->u32RefMaxAo);
            if (pstChn->apstRefRs[c] == NULL)
                return SYS_ERR_NOMEM;
            pstChn->au32RefFifoCap[c] = 4 * u32OutFrames +
                2 * aio_resampler_max_out(pstChn->apstRefRs[c], pstChn->u32RefMaxAo) +
                2 * aio_resampler_max_out(pstChn->apstRefRs[c], aio_resampler_delay(pstChn->apstRefRs[c])) + 64;
            pstChn->apfRefFifo[c] = (float *)calloc(pstChn->au32RefFifoCap[c], sizeof(float));
            if (pstChn->apfRefFifo[c] == NULL)
                return SYS_ERR_NOMEM;
            pstChn->au32RefFifoLen[c] = 0;
        }
    }
    pstChn->bVqeRefBuilt = MPP_TRUE;

    return SYS_ERR_OK;
}

static VOID ai_chn_save(AiChnCtx *pstChn, const U8 *pu8Data, U32 u32Len) {
    U32 u32Write = u32Len;

    if (pstChn->s32SaveFd < 0)
        return;
    if (pstChn->u32SaveLimit != 0) {
        if (pstChn->u64SavedBytes >= pstChn->u32SaveLimit) {
            close(pstChn->s32SaveFd);
            pstChn->s32SaveFd = -1;
            return;
        }
        if (u32Write > pstChn->u32SaveLimit - pstChn->u64SavedBytes)
            u32Write = (U32)(pstChn->u32SaveLimit - pstChn->u64SavedBytes);
    }
    if (write(pstChn->s32SaveFd, pu8Data, u32Write) == (ssize_t)u32Write) {
        pstChn->u64SavedBytes += u32Write;
    } else {
        AI_LOG_WARN("chn save file write failed, stopped");
        close(pstChn->s32SaveFd);
        pstChn->s32SaveFd = -1;
        return;
    }
    if (pstChn->u32SaveLimit != 0 && pstChn->u64SavedBytes >= pstChn->u32SaveLimit) {
        close(pstChn->s32SaveFd);
        pstChn->s32SaveFd = -1;
    }
}

/*
 * Turn one device period into the channel output: VQE on the input
 * channels, then the channel map, track mode and the device volume.
 */
static VOID ai_chn_format(AiChnCtx *pstChn, const U8 *pu8Pcm, const float *pfSamples, float fGain,
    AudioTrackMode eTrack, U64 u64PtsNs, U8 *pu8Dst) {
    const U32 u32Frames = pstChn->u32OutFrames;
    const U32 u32Ch = pstChn->u32Channels;
    const U32 u32OutCh = pstChn->u32OutChannels;
    BOOL bVqe = pstChn->bVqeBuilt && pstChn->astVqe[0].bEnabled;
    BOOL bMap = pstChn->u32MapCount != 0;
    float *pfOut = pstChn->pfProc;
    U32 i, c;

    if (!bVqe && !bMap && eTrack == AUDIO_TRACK_NORMAL && fGain == 1.0f) {
        if (pu8Pcm != NULL)
            memcpy(pu8Dst, pu8Pcm, (size_t)u32Frames * u32Ch * aio_format_bytes(pstChn->eFormat));
        else
            aio_float_to_pcm(pfSamples, pu8Dst, u32Frames * u32Ch, pstChn->eFormat);
        return;
    }

    if (pu8Pcm != NULL)
        aio_pcm_to_float(pu8Pcm, pstChn->pfProc, u32Frames * u32Ch, pstChn->eFormat);
    else
        memcpy(pstChn->pfProc, pfSamples, (size_t)u32Frames * u32Ch * sizeof(float));

    if (bVqe) {
        BOOL bRef = pstChn->bVqeRefBuilt && pstChn->astVqe[0].bAec;

        if (bRef)
            (VOID)ai_ref_fetch_vqe(pstChn, u64PtsNs);
        for (c = 0; c < u32Ch; c++) {
            if (!pstChn->astVqe[c].bEnabled)
                continue;
            for (i = 0; i < u32Frames; i++)
                pstChn->pfTmp[i] = pstChn->pfProc[(size_t)i * u32Ch + c];
            if (bRef)
                aio_vqe_process_ref(&pstChn->astVqe[c], pstChn->pfTmp, u32Frames,
                    pstChn->pfRefFrame + (size_t)c * u32Frames);
            else
                aio_vqe_process(&pstChn->astVqe[c], pstChn->pfTmp, u32Frames);
            for (i = 0; i < u32Frames; i++)
                pstChn->pfProc[(size_t)i * u32Ch + c] = pstChn->pfTmp[i];
        }
    }
    if (bMap) {
        for (i = 0; i < u32Frames; i++) {
            for (c = 0; c < u32OutCh; c++) {
                S32 s32Src = pstChn->as32Map[c];

                pstChn->pfOut[(size_t)i * u32OutCh + c] =
                    (s32Src < 0 || (U32)s32Src >= u32Ch) ? 0.0f : pstChn->pfProc[(size_t)i * u32Ch + (U32)s32Src];
            }
        }
        pfOut = pstChn->pfOut;
    }
    aio_track_apply(eTrack, pfOut, u32Frames, u32OutCh);
    if (fGain != 1.0f) {
        U32 u32Count = u32Frames * u32OutCh;

        for (i = 0; i < u32Count; i++)
            pfOut[i] *= fGain;
    }
    aio_float_to_pcm(pfOut, pu8Dst, u32Frames * u32OutCh, pstChn->eFormat);
}

/* Queue one frame, taken from device PCM or from resampled float samples. */
static VOID ai_chn_emit(AiChnCtx *pstChn, const U8 *pu8Pcm, const float *pfSamples, U64 u64PtsNs) {
    AiPool *pstPool = pstChn->pstPool;
    U32 u32Slot = ai_pool_get_slot(pstChn);
    U32 u32Seq = pstChn->u32Seq++;
    AiSlot *pstSlot;
    AudioTrackMode eTrack;
    U8 *pu8Dst;
    float fGain;

    if (u32Slot == AI_SLOT_INVALID && !pstChn->bEncEnabled)
        return;
    pu8Dst = u32Slot == AI_SLOT_INVALID ? pstChn->pu8EncPcm :
        pstPool->pu8Mem + (size_t)u32Slot * pstPool->u32SlotBytes;
    /* Gain and track mode are written under stGainLock: take one snapshot. */
    pthread_mutex_lock(&g_stAi.astDev[pstChn->u32DevId].stGainLock);
    fGain = g_stAi.astDev[pstChn->u32DevId].fGain;
    eTrack = g_stAi.astDev[pstChn->u32DevId].eTrackMode;
    pthread_mutex_unlock(&g_stAi.astDev[pstChn->u32DevId].stGainLock);
    ai_chn_format(pstChn, pu8Pcm, pfSamples, fGain, eTrack, u64PtsNs, pu8Dst);
    if (u32Slot != AI_SLOT_INVALID) {
        ai_chn_save(pstChn, pu8Dst, pstPool->u32SlotBytes);
        pstSlot = &pstPool->pstSlots[u32Slot];
        pstSlot->eState = AI_SLOT_QUEUED;
        pstSlot->u32Seq = u32Seq;
        pstSlot->u64PtsNs = u64PtsNs;
        pstSlot->u32Flags = pstChn->bDiscont ? AUDIO_FRAME_DISCONTINUITY : 0;
        pstSlot->bRefValid = MPP_FALSE;
        if (pstChn->bAecRefCfg && pstPool->pu8RefMem != NULL)
            ai_chn_ref_copy(pstChn, u32Slot, u64PtsNs);
        pstChn->bDiscont = MPP_FALSE;
        pstPool->pu32Queue[(pstPool->u32QueueHead + pstPool->u32QueueCnt) % pstPool->u32QueueCap] = u32Slot;
        pstPool->u32QueueCnt++;
        if (pstPool->u32QueueCnt > pstChn->u32PeakQueued)
            pstChn->u32PeakQueued = pstPool->u32QueueCnt;
        pthread_cond_broadcast(&pstChn->stCond);
        ai_chn_sync_data_fd(pstChn);
    }
    if (pstChn->bEncEnabled)
        ai_chn_encode(pstChn, pu8Dst, u32Seq, u64PtsNs);
}

/* Feed one device period to a channel. Called with the channel locked. */
static VOID ai_chn_push(AiDevCtx *pstDev, AiChnCtx *pstChn) {
    const U32 u32Period = pstDev->stAttr.u32PtNumPerFrm;
    const U32 u32Ch = pstChn->u32Channels;

    if (pstChn->u64TlGen != pstDev->u64TlGen) {
        /* The device timeline restarted (or the channel just joined it). */
        if (pstChn->u64TlGen != 0)
            pstChn->bDiscont = MPP_TRUE;
        pstChn->u64TlGen = pstDev->u64TlGen;
        pstChn->u64InBase = pstDev->u64Frames;
        pstChn->u64OutCnt = 0;
        if (pstChn->pstRs != NULL) {
            aio_resampler_reset(pstChn->pstRs);
            pstChn->u32FifoLen = 0;
        }
    }

    if (pstChn->pstRs == NULL) {
        ai_chn_emit(pstChn, pstDev->pu8Raw, NULL,
            pstDev->u64AnchorNs + aio_frames_to_ns(pstDev->u64Frames, pstChn->u32DevRate));
        return;
    }

    if (!pstDev->bRawFloat) {
        aio_pcm_to_float(pstDev->pu8Raw, pstDev->pfRaw, u32Period * u32Ch, pstDev->eFormat);
        pstDev->bRawFloat = MPP_TRUE;
    }
    pstChn->u32FifoLen += aio_resampler_process(pstChn->pstRs, pstDev->pfRaw, u32Period,
        pstChn->pfFifo + (size_t)pstChn->u32FifoLen * u32Ch, pstChn->u32FifoCap - pstChn->u32FifoLen);

    while (pstChn->u32FifoLen >= pstChn->u32OutFrames) {
        /* Output frame k is the signal at input time k * in / out. */
        U64 u64PtsNs = pstDev->u64AnchorNs + aio_frames_to_ns(pstChn->u64InBase, pstChn->u32DevRate) +
            aio_frames_to_ns(pstChn->u64OutCnt, pstChn->u32OutRate);

        ai_chn_emit(pstChn, NULL, pstChn->pfFifo, u64PtsNs);
        pstChn->u64OutCnt += pstChn->u32OutFrames;
        pstChn->u32FifoLen -= pstChn->u32OutFrames;
        memmove(pstChn->pfFifo, pstChn->pfFifo + (size_t)pstChn->u32OutFrames * u32Ch,
            (size_t)pstChn->u32FifoLen * u32Ch * sizeof(float));
    }
}

/* Relate the period about to be read to CLOCK_MONOTONIC. */
static VOID ai_dev_stamp(AiDevCtx *pstDev) {
    const U32 u32Rate = (U32)pstDev->stAttr.eSampleRate;
    const U64 u64PeriodNs = aio_frames_to_ns(pstDev->stAttr.u32PtNumPerFrm, u32Rate);
    AioAlPcmStatus stStatus;
    U64 u64Measured;
    S64 s64Err, s64Step, s64Max;

    memset(&stStatus, 0, sizeof(stStatus));
    if (g_stAi.pstOps->pcm_get_status(pstDev->pstPcm, &stStatus) == AIO_AL_OK && stStatus.bTimestampValid)
        /* The oldest unread frame was captured avail frames before the stamp. */
        u64Measured = stStatus.u64TimestampNs - aio_frames_to_ns(stStatus.u32AvailFrames, u32Rate);
    else
        u64Measured = aio_mono_ns() - u64PeriodNs;

    if (pstDev->bAnchored) {
        s64Err = (S64)(u64Measured - (pstDev->u64AnchorNs + aio_frames_to_ns(pstDev->u64Frames, u32Rate)));
        if (s64Err <= (S64)AI_RESYNC_NS && s64Err >= -(S64)AI_RESYNC_NS) {
            /* Follow the device clock slowly; never by enough to reorder PTS. */
            s64Step = s64Err / AI_DRIFT_DIV;
            s64Max = (S64)(u64PeriodNs / 8);
            if (s64Step > s64Max)
                s64Step = s64Max;
            else if (s64Step < -s64Max)
                s64Step = -s64Max;
            pstDev->u64AnchorNs = (U64)((S64)pstDev->u64AnchorNs + s64Step);
            return;
        }
        AI_LOG_WARN("capture clock jumped by %lld ms, timeline restarted", (long long)(s64Err / (S64)AIO_NS_PER_MS));
    }
    pstDev->bAnchored = MPP_TRUE;
    pstDev->u64AnchorNs = u64Measured;
    pstDev->u64Frames = 0;
    pstDev->u64TlGen++;
}

/* Returns MPP_TRUE when capture can go on. */
static BOOL ai_dev_recover(AiDevCtx *pstDev, S32 s32Err) {
    const AioAlOps *pstOps = g_stAi.pstOps;
    S32 c;

    if (s32Err == AIO_AL_ERR_XRUN || s32Err == AIO_AL_ERR_SUSPEND) {
        S32 s32Ret;

        atomic_fetch_add(&pstDev->u64Xruns, 1);
        if (aio_log_allow(&pstDev->u64LogNs, &pstDev->u32LogSkip)) {
            AI_LOG_WARN("capture %s, recovering (%u more not logged)",
                s32Err == AIO_AL_ERR_XRUN ? "overrun" : "suspended", pstDev->u32LogSkip);
            pstDev->u32LogSkip = 0;
        }
        aio_event_post(&pstDev->stEvents, AUDIO_EVENT_XRUN, (S32)(pstDev - g_stAi.astDev), AUDIO_ALL_CHANNELS,
            1, s32Err);
        s32Ret = pstOps->pcm_recover(pstDev->pstPcm, s32Err);
        if (s32Ret == AIO_AL_OK)
            s32Ret = pstOps->pcm_start(pstDev->pstPcm);
        if (s32Ret == AIO_AL_OK) {
            pstDev->bAnchored = MPP_FALSE;
            return MPP_TRUE;
        }
        s32Err = s32Ret;
    }

    AI_LOG_ERR("capture device lost (backend error %d)", s32Err);
    aio_event_post(&pstDev->stEvents, AUDIO_EVENT_DEVICE_LOST, (S32)(pstDev - g_stAi.astDev),
        AUDIO_ALL_CHANNELS, 0, s32Err);
    atomic_store(&pstDev->bLost, MPP_TRUE);
    for (c = 0; c < AI_MAX_CHN_NUM; c++) {
        AiChnCtx *pstChn = &pstDev->astChn[c];

        pthread_mutex_lock(&pstChn->stLock);
        if (pstChn->bEnabled) {
            pstChn->bLost = MPP_TRUE;
            pthread_cond_broadcast(&pstChn->stCond);
        }
        pthread_mutex_unlock(&pstChn->stLock);
    }

    return MPP_FALSE;
}

static VOID *ai_capture_thread(VOID *pArg) {
    AiDevCtx *pstDev = (AiDevCtx *)pArg;
    const AioAlOps *pstOps = g_stAi.pstOps;
    const U32 u32Period = pstDev->stAttr.u32PtNumPerFrm;
    char szName[16];
    S32 c;

    snprintf(szName, sizeof(szName), "mpp_ai%d", (S32)(pstDev - g_stAi.astDev));
    pthread_setname_np(pthread_self(), szName);

    while (atomic_load(&pstDev->bRun)) {
        BOOL bStamped = MPP_FALSE;
        S32 s32Ret = AIO_AL_OK;
        U32 u32Got = 0;

        while (u32Got < u32Period && atomic_load(&pstDev->bRun)) {
            s32Ret = pstOps->pcm_wait(pstDev->pstPcm, u32Period - u32Got, pstDev->s32WakeFd, AIO_WAIT_SLICE_MS);
            if (s32Ret == AIO_AL_ERR_TIMEOUT) {
                s32Ret = AIO_AL_OK;
                continue;
            }
            if (s32Ret != AIO_AL_OK)
                break;
            if (!bStamped) {
                ai_dev_stamp(pstDev);
                bStamped = MPP_TRUE;
            }
            s32Ret = pstOps->pcm_read(pstDev->pstPcm, pstDev->pu8Raw + (size_t)u32Got * pstDev->u32FrameBytes,
                u32Period - u32Got);
            if (s32Ret == AIO_AL_ERR_AGAIN) {
                s32Ret = AIO_AL_OK;
                continue;
            }
            if (s32Ret < 0)
                break;
            u32Got += (U32)s32Ret;
            s32Ret = AIO_AL_OK;
        }
        if (!atomic_load(&pstDev->bRun) || s32Ret == AIO_AL_ERR_WAKE)
            continue;
        if (s32Ret != AIO_AL_OK) {
            if (!ai_dev_recover(pstDev, s32Ret))
                break;
            continue;
        }

        pstDev->bRawFloat = MPP_FALSE;
        (VOID)ai_dev_gain_step(pstDev);
        for (c = 0; c < AI_MAX_CHN_NUM; c++) {
            AiChnCtx *pstChn = &pstDev->astChn[c];

            pthread_mutex_lock(&pstChn->stLock);
            if (pstChn->bEnabled)
                ai_chn_push(pstDev, pstChn);
            pthread_mutex_unlock(&pstChn->stLock);
        }
        pstDev->u64Frames += u32Period;
    }

    return NULL;
}

/* ======================== Channel / Device Teardown ======================== */

static VOID ai_chn_release_resources(AiChnCtx *pstChn) {
    AiPool *pstPool = pstChn->pstPool;
    U32 c;

    ai_enc_release_locked(pstChn);
    if (pstChn->bAecRefAttached) {
        aio_ref_detach(pstChn->s32AecAoDev, pstChn->s32AecAoChn);
        pstChn->bAecRefAttached = MPP_FALSE;
    }
    if (pstChn->bVqeRefAttached) {
        aio_ref_detach(pstChn->s32VqeAoDev, pstChn->s32VqeAoChn);
        pstChn->bVqeRefAttached = MPP_FALSE;
    }
    for (c = 0; c < AUDIO_MAX_PCM_CHANNELS; c++) {
        aio_resampler_destroy(pstChn->apstRefRs[c]);
        pstChn->apstRefRs[c] = NULL;
        free(pstChn->apfRefFifo[c]);
        pstChn->apfRefFifo[c] = NULL;
        pstChn->au32RefFifoLen[c] = 0;
        pstChn->au32RefFifoCap[c] = 0;
    }
    free(pstChn->pu8RefIn);
    pstChn->pu8RefIn = NULL;
    free(pstChn->pfRefFloat);
    pstChn->pfRefFloat = NULL;
    free(pstChn->pfRefMono);
    pstChn->pfRefMono = NULL;
    free(pstChn->pfRefFrame);
    pstChn->pfRefFrame = NULL;
    pstChn->bVqeRefBuilt = MPP_FALSE;
    pstChn->bVqeRsValid = MPP_FALSE;
    pstChn->u64VqeRsBaseNs = 0;
    pstChn->u64VqeRsFed = 0;
    pstChn->u64VqeRsLastNs = 0;
    pstChn->bAecGeomValid = MPP_FALSE;
    pstChn->bVqeGeomValid = MPP_FALSE;
    if (pstChn->s32DataFd >= 0) {
        close(pstChn->s32DataFd);
        pstChn->s32DataFd = -1;
        pstChn->bDataSignaled = MPP_FALSE;
    }
    if (pstChn->s32SaveFd >= 0) {
        close(pstChn->s32SaveFd);
        pstChn->s32SaveFd = -1;
    }
    if (pstChn->bVqeBuilt) {
        for (c = 0; c < AUDIO_MAX_PCM_CHANNELS; c++)
            aio_vqe_destroy(&pstChn->astVqe[c]);
        pstChn->bVqeBuilt = MPP_FALSE;
    }
    free(pstChn->pfProc);
    pstChn->pfProc = NULL;
    free(pstChn->pfTmp);
    pstChn->pfTmp = NULL;
    free(pstChn->pfOut);
    pstChn->pfOut = NULL;

    if (pstPool != NULL) {
        if (pstPool->u32HeldCnt > 0) {
            /* Keep the memory until the user returns the frames. */
            pstPool->pstNext = pstChn->pstOrphans;
            pstChn->pstOrphans = pstPool;
        } else {
            free(pstPool);
        }
        pstChn->pstPool = NULL;
    }
    aio_resampler_destroy(pstChn->pstRs);
    pstChn->pstRs = NULL;
    free(pstChn->pfFifo);
    pstChn->pfFifo = NULL;
    pstChn->u32FifoLen = 0;
}

static VOID ai_chn_disable(AiChnCtx *pstChn) {
    pthread_mutex_lock(&pstChn->stLock);
    if (pstChn->bEnabled) {
        pstChn->bEnabled = MPP_FALSE;
        pthread_cond_broadcast(&pstChn->stCond);
        while (pstChn->u32Waiters > 0)
            pthread_cond_wait(&pstChn->stCond, &pstChn->stLock);
        ai_chn_release_resources(pstChn);
    }
    pthread_mutex_unlock(&pstChn->stLock);
}

static VOID ai_dev_close(AiDevCtx *pstDev) {
    if (pstDev->pstPcm != NULL) {
        g_stAi.pstOps->pcm_stop(pstDev->pstPcm);
        g_stAi.pstOps->pcm_close(pstDev->pstPcm);
        pstDev->pstPcm = NULL;
    }
    if (pstDev->s32WakeFd >= 0) {
        close(pstDev->s32WakeFd);
        pstDev->s32WakeFd = -1;
    }
    free(pstDev->pu8Raw);
    pstDev->pu8Raw = NULL;
    free(pstDev->pfRaw);
    pstDev->pfRaw = NULL;
}

static VOID ai_dev_disable(AiDevCtx *pstDev) {
    uint64_t u64One = 1;
    S32 c;

    atomic_store(&pstDev->bRun, MPP_FALSE);
    if (write(pstDev->s32WakeFd, &u64One, sizeof(u64One)) < 0)
        AI_LOG_WARN("wake fd write failed: %s", strerror(errno));
    pthread_join(pstDev->stThread, NULL);

    for (c = 0; c < AI_MAX_CHN_NUM; c++)
        ai_chn_disable(&pstDev->astChn[c]);
    ai_dev_close(pstDev);
    aio_event_close(&pstDev->stEvents);
    pstDev->bEnabled = MPP_FALSE;
}

static VOID ai_dev_reset_cfg(AiDevCtx *pstDev) {
    S32 c;

    pstDev->bAttrSet = MPP_FALSE;
    pstDev->bMicSet = MPP_FALSE;
    memset(&pstDev->stAttr, 0, sizeof(pstDev->stAttr));
    memset(&pstDev->stMic, 0, sizeof(pstDev->stMic));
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
    for (c = 0; c < AI_MAX_CHN_NUM; c++) {
        AiChnCtx *pstChn = &pstDev->astChn[c];

        pthread_mutex_lock(&pstChn->stLock);
        pstChn->bReSmp = MPP_FALSE;
        pstChn->bVqeCfg = MPP_FALSE;
        memset(&pstChn->stVqeCfg, 0, sizeof(pstChn->stVqeCfg));
        pstChn->u32ParamUsrDepth = 0;
        pstChn->u32ParamQueueFrames = 0;
        pstChn->eDropPolicy = AUDIO_DROP_OLDEST_QUEUED;
        pstChn->bAecRefCfg = MPP_FALSE;
        pstChn->s32AecAoDev = AI_INVALID_DEV_ID;
        pstChn->s32AecAoChn = AI_INVALID_CHN_ID;
        pstChn->bVqeAecCfg = MPP_FALSE;
        pstChn->s32VqeAoDev = AI_INVALID_DEV_ID;
        pstChn->s32VqeAoChn = AI_INVALID_CHN_ID;
        pstChn->bEncEnabled = MPP_FALSE;
        pstChn->u32MapCount = 0;
        memset(pstChn->as32Map, 0, sizeof(pstChn->as32Map));
        while (pstChn->pstOrphans != NULL) {
            AiPool *pstPool = pstChn->pstOrphans;

            AI_LOG_WARN("%u frame(s) never released, their memory is freed now", pstPool->u32HeldCnt);
            pstChn->pstOrphans = pstPool->pstNext;
            free(pstPool);
        }
        while (pstChn->pstStreamOrphans != NULL) {
            AiStreamPool *pstPool = pstChn->pstStreamOrphans;

            AI_LOG_WARN("%u stream frame(s) never released, their memory is freed now", pstPool->u32HeldCnt);
            pstChn->pstStreamOrphans = pstPool->pstNext;
            free(pstPool);
        }
        pthread_mutex_unlock(&pstChn->stLock);
    }
}

/* ======================== Module / Device ======================== */

S32 AI_Init(VOID) {
    S32 ret, d;

    pthread_once(&g_stAiOnce, ai_init_once);
    pthread_mutex_lock(&g_stAi.stCtlLock);
    if (atomic_load(&g_stAi.bInited))
        AI_CTL_LEAVE(SYS_ERR_OK);

    ret = aio_backend_acquire(&g_stAi.pstOps);
    if (ret != SYS_ERR_OK)
        AI_CTL_LEAVE(ret);
    for (d = 0; d < AI_MAX_DEV_NUM; d++)
        ai_dev_reset_cfg(&g_stAi.astDev[d]);
    atomic_store(&g_stAi.bInited, MPP_TRUE);

    AI_CTL_LEAVE(SYS_ERR_OK);
}

S32 AI_DeInit(VOID) {
    S32 d;

    pthread_once(&g_stAiOnce, ai_init_once);
    pthread_mutex_lock(&g_stAi.stCtlLock);
    if (!atomic_load(&g_stAi.bInited))
        AI_CTL_LEAVE(SYS_ERR_OK);

    for (d = 0; d < AI_MAX_DEV_NUM; d++) {
        if (g_stAi.astDev[d].bEnabled) {
            AI_LOG_ERR("dev %d is still enabled", d);
            AI_CTL_LEAVE(SYS_ERR_BUSY);
        }
    }
    atomic_store(&g_stAi.bInited, MPP_FALSE);
    for (d = 0; d < AI_MAX_DEV_NUM; d++)
        ai_dev_reset_cfg(&g_stAi.astDev[d]);
    pthread_mutex_lock(&g_stAiEncLock);
    memset(g_astAiEnc, 0, sizeof(g_astAiEnc));
    pthread_mutex_unlock(&g_stAiEncLock);
    aio_backend_release();
    g_stAi.pstOps = NULL;

    AI_CTL_LEAVE(SYS_ERR_OK);
}

S32 AI_SetDevAttr(AI_DEV AiDev, const AioDevAttrS *pstDevAttr) {
    AudioPcmFormat eFormat;
    AiDevCtx *pstDev;
    S32 ret;

    AI_CHECK_INIT();
    AI_CHECK_DEV(AiDev);
    AI_CHECK_POINTER(pstDevAttr);
    ret = ai_ctl_enter();
    if (ret != SYS_ERR_OK)
        return ret;

    pstDev = &g_stAi.astDev[AiDev];
    if (pstDev->bEnabled) {
        AI_LOG_ERR("dev %d is enabled, attribute is read-only", AiDev);
        AI_CTL_LEAVE(SYS_ERR_BUSY);
    }
    ret = aio_check_dev_attr("ai", pstDevAttr, &eFormat);
    if (ret != SYS_ERR_OK)
        AI_CTL_LEAVE(ret);
    pstDev->stAttr = *pstDevAttr;
    pstDev->eFormat = eFormat;
    pstDev->bAttrSet = MPP_TRUE;

    AI_CTL_LEAVE(SYS_ERR_OK);
}

S32 AI_GetDevAttr(AI_DEV AiDev, AioDevAttrS *pstDevAttr) {
    AiDevCtx *pstDev;
    S32 ret;

    AI_CHECK_INIT();
    AI_CHECK_DEV(AiDev);
    AI_CHECK_POINTER(pstDevAttr);
    ret = ai_ctl_enter();
    if (ret != SYS_ERR_OK)
        return ret;

    pstDev = &g_stAi.astDev[AiDev];
    if (!pstDev->bAttrSet) {
        AI_LOG_ERR("dev %d has no attribute yet", AiDev);
        AI_CTL_LEAVE(SYS_ERR_INVAL);
    }
    *pstDevAttr = pstDev->stAttr;

    AI_CTL_LEAVE(SYS_ERR_OK);
}

S32 AI_SetMicAttr(AI_DEV AiDev, const MicAttrS *pstMicAttr) {
    AiDevCtx *pstDev;
    S32 ret;

    AI_CHECK_INIT();
    AI_CHECK_DEV(AiDev);
    AI_CHECK_POINTER(pstMicAttr);
    ret = ai_ctl_enter();
    if (ret != SYS_ERR_OK)
        return ret;

    pstDev = &g_stAi.astDev[AiDev];
    if (pstDev->bEnabled) {
        AI_LOG_ERR("dev %d is enabled, MIC routing cannot change", AiDev);
        AI_CTL_LEAVE(SYS_ERR_INVAL);
    }
    if (pstMicAttr->stMicAttr.s32Dev < 0 || pstMicAttr->stMicAttr.s32Chns < 1 ||
        pstMicAttr->stMicAttr.s32Chns > (S32)AUDIO_MAX_PCM_CHANNELS) {
        AI_LOG_ERR("invalid MIC routing: card %d, %d channel(s)", pstMicAttr->stMicAttr.s32Dev,
            pstMicAttr->stMicAttr.s32Chns);
        AI_CTL_LEAVE(SYS_ERR_INVAL);
    }
    pstDev->stMic = *pstMicAttr;
    pstDev->bMicSet = MPP_TRUE;

    AI_CTL_LEAVE(SYS_ERR_OK);
}

S32 AI_GetMicAttr(AI_DEV AiDev, MicAttrS *pstMicAttr) {
    AiDevCtx *pstDev;
    S32 ret;

    AI_CHECK_INIT();
    AI_CHECK_DEV(AiDev);
    AI_CHECK_POINTER(pstMicAttr);
    ret = ai_ctl_enter();
    if (ret != SYS_ERR_OK)
        return ret;

    pstDev = &g_stAi.astDev[AiDev];
    if (pstDev->bMicSet) {
        *pstMicAttr = pstDev->stMic;
    } else {
        memset(pstMicAttr, 0, sizeof(*pstMicAttr));
        pstMicAttr->stMicAttr.s32Chns = 1;
    }

    AI_CTL_LEAVE(SYS_ERR_OK);
}

S32 AI_EnableDev(AI_DEV AiDev) {
    AioAlPcmCfg stCfg, stActual;
    AiDevCtx *pstDev;
    S32 ret, s32AlRet;

    AI_CHECK_INIT();
    AI_CHECK_DEV(AiDev);
    ret = ai_ctl_enter();
    if (ret != SYS_ERR_OK)
        return ret;

    pstDev = &g_stAi.astDev[AiDev];
    if (pstDev->bEnabled)
        AI_CTL_LEAVE(SYS_ERR_OK);
    if (!pstDev->bAttrSet) {
        AI_LOG_ERR("dev %d: call AI_SetDevAttr first", AiDev);
        AI_CTL_LEAVE(SYS_ERR_INVAL);
    }
    if (pstDev->bMicSet && (U32)pstDev->stMic.stMicAttr.s32Chns != pstDev->stAttr.u32ChnCnt) {
        AI_LOG_ERR("dev %d: MIC routing has %d channel(s) but u32ChnCnt is %u", AiDev,
            pstDev->stMic.stMicAttr.s32Chns, pstDev->stAttr.u32ChnCnt);
        AI_CTL_LEAVE(SYS_ERR_INVAL);
    }

    memset(&stCfg, 0, sizeof(stCfg));
    stCfg.eDir = AIO_AL_DIR_CAPTURE;
    stCfg.s32Card = pstDev->bMicSet ? pstDev->stMic.stMicAttr.s32Dev : 0;
    stCfg.u32Rate = (U32)pstDev->stAttr.eSampleRate;
    stCfg.u32Channels = pstDev->stAttr.u32ChnCnt;
    stCfg.ePcmFormat = pstDev->eFormat;
    stCfg.u32PeriodFrames = pstDev->stAttr.u32PtNumPerFrm;
    stCfg.u32BufferFrames = pstDev->stAttr.u32FrmNum * pstDev->stAttr.u32PtNumPerFrm;
    stActual = stCfg;

    s32AlRet = g_stAi.pstOps->pcm_open(&stCfg, &pstDev->pstPcm, &stActual);
    if (s32AlRet != AIO_AL_OK) {
        pstDev->pstPcm = NULL;
        AI_LOG_ERR("dev %d: cannot open capture card %d (%u Hz, %u ch, format %d): backend error %d", AiDev,
            stCfg.s32Card, stCfg.u32Rate, stCfg.u32Channels, (S32)stCfg.ePcmFormat, s32AlRet);
        AI_CTL_LEAVE(aio_backend_err_to_sys(s32AlRet));
    }
    /* The card hands over a hardware period at a time and its buffer has to
     * take that on top of what is unread, see aio_min_device_frames(). */
    if (stActual.u32BufferFrames < aio_min_device_frames(stActual.u32PeriodFrames, stCfg.u32PeriodFrames)) {
        AI_LOG_ERR("dev %d: the card captures in periods of %u frames, so its buffer has to hold %u frames but "
            "holds %u; raise u32FrmNum or u32PtNumPerFrm",
            AiDev, stActual.u32PeriodFrames,
            aio_min_device_frames(stActual.u32PeriodFrames, stCfg.u32PeriodFrames), stActual.u32BufferFrames);
        ai_dev_close(pstDev);
        AI_CTL_LEAVE(SYS_ERR_INVAL);
    }

    pstDev->u32FrameBytes = stCfg.u32Channels * aio_format_bytes(stCfg.ePcmFormat);
    pstDev->pu8Raw = (U8 *)calloc(stCfg.u32PeriodFrames, pstDev->u32FrameBytes);
    pstDev->pfRaw = (float *)calloc((size_t)stCfg.u32PeriodFrames * stCfg.u32Channels, sizeof(float));
    pstDev->s32WakeFd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (pstDev->pu8Raw == NULL || pstDev->pfRaw == NULL || pstDev->s32WakeFd < 0) {
        AI_LOG_ERR("dev %d: out of memory", AiDev);
        ai_dev_close(pstDev);
        AI_CTL_LEAVE(SYS_ERR_NOMEM);
    }

    pstDev->bAnchored = MPP_FALSE;
    pstDev->u64Frames = 0;
    pstDev->u64TlGen = 0;
    pstDev->u64EventEpoch++;
    ret = aio_event_open(&pstDev->stEvents, pstDev->u64EventEpoch);
    if (ret != SYS_ERR_OK) {
        AI_LOG_ERR("dev %d: cannot create the event queue", AiDev);
        ai_dev_close(pstDev);
        AI_CTL_LEAVE(ret);
    }
    pthread_mutex_lock(&pstDev->stGainLock);
    pstDev->fGain = aio_db_to_linear(pstDev->s32VolumeDb) * (pstDev->bMute ? 0.0f : 1.0f);
    pstDev->fGainTarget = pstDev->fGain;
    pstDev->u32GainLeft = 0;
    pthread_mutex_unlock(&pstDev->stGainLock);
    atomic_store(&pstDev->u64Xruns, 0);
    atomic_store(&pstDev->bLost, MPP_FALSE);
    atomic_store(&pstDev->bRun, MPP_TRUE);

    s32AlRet = g_stAi.pstOps->pcm_start(pstDev->pstPcm);
    if (s32AlRet != AIO_AL_OK) {
        AI_LOG_ERR("dev %d: cannot start capture: backend error %d", AiDev, s32AlRet);
        aio_event_close(&pstDev->stEvents);
        ai_dev_close(pstDev);
        AI_CTL_LEAVE(aio_backend_err_to_sys(s32AlRet));
    }
    if (pthread_create(&pstDev->stThread, NULL, ai_capture_thread, pstDev) != 0) {
        AI_LOG_ERR("dev %d: cannot create capture thread", AiDev);
        aio_event_close(&pstDev->stEvents);
        ai_dev_close(pstDev);
        AI_CTL_LEAVE(SYS_ERR_NOMEM);
    }
    pstDev->bEnabled = MPP_TRUE;
    AI_LOG_INFO("dev %d enabled: card %d, %u Hz, %u ch, format %d, frame %u, device period %u, buffer %u", AiDev,
        stCfg.s32Card, stCfg.u32Rate, stCfg.u32Channels, (S32)stCfg.ePcmFormat, stCfg.u32PeriodFrames,
        stActual.u32PeriodFrames, stActual.u32BufferFrames);

    AI_CTL_LEAVE(SYS_ERR_OK);
}

S32 AI_DisableDev(AI_DEV AiDev) {
    AiDevCtx *pstDev;
    S32 ret;

    AI_CHECK_INIT();
    AI_CHECK_DEV(AiDev);
    ret = ai_ctl_enter();
    if (ret != SYS_ERR_OK)
        return ret;

    pstDev = &g_stAi.astDev[AiDev];
    if (pstDev->bEnabled) {
        ai_dev_disable(pstDev);
        AI_LOG_INFO("dev %d disabled", AiDev);
    }

    AI_CTL_LEAVE(SYS_ERR_OK);
}

/* ======================== Channel ======================== */

S32 AI_EnableChn(AI_DEV AiDev, AI_CHN AiChn) {
    U32 u32DevRate, u32OutRate, u32OutFrames, u32Period, u32SlotBytes, u32Ch, u32OutCh;
    AiDevCtx *pstDev;
    AiChnCtx *pstChn;
    S32 ret;

    AI_CHECK_INIT();
    AI_CHECK_DEV(AiDev);
    AI_CHECK_CHN(AiChn);
    ret = ai_ctl_enter();
    if (ret != SYS_ERR_OK)
        return ret;

    pstDev = &g_stAi.astDev[AiDev];
    pstChn = &pstDev->astChn[AiChn];
    if (!pstDev->bEnabled) {
        AI_LOG_ERR("dev %d is not enabled", AiDev);
        AI_CTL_LEAVE(SYS_ERR_NOT_INIT);
    }
    if (atomic_load(&pstDev->bLost)) {
        AI_LOG_ERR("dev %d was lost, disable and enable it again", AiDev);
        AI_CTL_LEAVE(SYS_ERR_NOT_FOUND);
    }

    u32Period = pstDev->stAttr.u32PtNumPerFrm;
    u32Ch = pstDev->stAttr.u32ChnCnt;
    u32DevRate = (U32)pstDev->stAttr.eSampleRate;

    pthread_mutex_lock(&pstChn->stLock);
    /* Looked at again under the channel lock: the capture thread raises the
     * flag before it tells the enabled channels, each under this lock, so a
     * channel that is enabled from here on cannot miss the loss. */
    if (atomic_load(&pstDev->bLost)) {
        pthread_mutex_unlock(&pstChn->stLock);
        AI_LOG_ERR("dev %d was lost, disable and enable it again", AiDev);
        AI_CTL_LEAVE(SYS_ERR_NOT_FOUND);
    }
    if (pstChn->bEnabled) {
        pthread_mutex_unlock(&pstChn->stLock);
        AI_CTL_LEAVE(SYS_ERR_OK);
    }

    u32OutRate = pstChn->bReSmp ? (U32)pstChn->eReSmpRate : u32DevRate;
    u32OutFrames = u32Period;
    ret = SYS_ERR_OK;
    if (u32OutRate != u32DevRate) {
        u32OutFrames = aio_scale_frames(u32Period, u32DevRate, u32OutRate);
        if (!aio_format_resamplable(pstDev->eFormat)) {
            AI_LOG_ERR("chn %d: pcm format %d cannot be resampled", AiChn, (S32)pstDev->eFormat);
            ret = SYS_ERR_INVAL;
        } else if (u32OutFrames < 1 || u32OutFrames > MAX_AIO_POINT_NUM ||
            (U64)u32OutFrames * pstDev->u32FrameBytes > MAX_AUDIO_FRAME_LEN) {
            AI_LOG_ERR("chn %d: %u Hz -> %u Hz gives a frame of %u points, out of range", AiChn, u32DevRate,
                u32OutRate, u32OutFrames);
            ret = SYS_ERR_INVAL;
        }
    }
    if (ret != SYS_ERR_OK) {
        pthread_mutex_unlock(&pstChn->stLock);
        AI_CTL_LEAVE(ret);
    }

    u32OutCh = pstChn->u32MapCount != 0 ? pstChn->u32MapCount : u32Ch;
    if (pstChn->u32MapCount != 0 && pstDev->eTrackMode != AUDIO_TRACK_NORMAL) {
        AI_LOG_ERR("chn %d: a channel map needs track mode NORMAL", AiChn);
        pthread_mutex_unlock(&pstChn->stLock);
        AI_CTL_LEAVE(SYS_ERR_INVAL);
    }
    if (pstChn->bVqeCfg && pstChn->stVqeCfg.u32OpenMask != 0 && !aio_format_resamplable(pstDev->eFormat)) {
        AI_LOG_ERR("chn %d: VQE needs a float-capable pcm format, not %d", AiChn, (S32)pstDev->eFormat);
        pthread_mutex_unlock(&pstChn->stLock);
        AI_CTL_LEAVE(SYS_ERR_INVAL);
    }

    u32SlotBytes = u32OutFrames * u32OutCh * aio_format_bytes(pstDev->eFormat);
    pstChn->u32UsrDepth = pstChn->u32ParamUsrDepth != 0 ? pstChn->u32ParamUsrDepth : AIO_AI_USR_FRM_DEPTH;
    pstChn->bAecRefAttached = MPP_FALSE;
    pstChn->bVqeRefAttached = MPP_FALSE;
    pstChn->bAecGeomValid = MPP_FALSE;
    pstChn->bVqeGeomValid = MPP_FALSE;
    pstChn->bVqeRefBuilt = MPP_FALSE;
    {
        U32 u32RefBytes = 0;
        AioRefGeom stGeom;

        if (pstChn->bAecRefCfg) {
            ret = aio_ref_attach(pstChn->s32AecAoDev, pstChn->s32AecAoChn);
            if (ret != SYS_ERR_OK) {
                pthread_mutex_unlock(&pstChn->stLock);
                AI_LOG_ERR("chn %d: cannot attach the AEC reference ring: %d", AiChn, ret);
                AI_CTL_LEAVE(ret);
            }
            pstChn->bAecRefAttached = MPP_TRUE;
            if (aio_ref_get_geom(pstChn->s32AecAoDev, pstChn->s32AecAoChn, &stGeom)) {
                pstChn->stAecGeom = stGeom;
                pstChn->bAecGeomValid = MPP_TRUE;
                u32RefBytes = stGeom.u32SlotBytes;
            }
        }
        if (pstChn->bVqeCfg && (pstChn->stVqeCfg.u32OpenMask & AIO_VQE_MASK_AEC) != 0 && pstChn->bVqeAecCfg) {
            ret = aio_ref_attach(pstChn->s32VqeAoDev, pstChn->s32VqeAoChn);
            if (ret != SYS_ERR_OK) {
                ai_chn_release_resources(pstChn);
                pthread_mutex_unlock(&pstChn->stLock);
                AI_LOG_ERR("chn %d: cannot attach the VQE AEC reference ring: %d", AiChn, ret);
                AI_CTL_LEAVE(ret);
            }
            pstChn->bVqeRefAttached = MPP_TRUE;
            if (aio_ref_get_geom(pstChn->s32VqeAoDev, pstChn->s32VqeAoChn, &stGeom)) {
                pstChn->stVqeGeom = stGeom;
                pstChn->bVqeGeomValid = MPP_TRUE;
            }
        }
        {
            U32 u32Queue = pstChn->u32ParamQueueFrames != 0 ? pstChn->u32ParamQueueFrames : pstChn->u32UsrDepth;

            pstChn->pstPool = ai_pool_create(u32Queue + pstChn->u32UsrDepth, u32Queue, u32SlotBytes, u32RefBytes,
                pstChn->u64Epoch + 1);
        }
    }
    if (pstChn->pstPool != NULL && u32OutRate != u32DevRate) {
        pstChn->pstRs = aio_resampler_create(u32DevRate, u32OutRate, u32Ch, u32Period);
        if (pstChn->pstRs != NULL) {
            pstChn->u32FifoCap = u32OutFrames + aio_resampler_max_out(pstChn->pstRs, u32Period);
            pstChn->pfFifo = (float *)calloc((size_t)pstChn->u32FifoCap * u32Ch, sizeof(float));
        }
    }
    pstChn->pfProc = (float *)calloc((size_t)u32OutFrames * u32Ch, sizeof(float));
    if (pstChn->bVqeCfg && pstChn->stVqeCfg.u32OpenMask != 0)
        pstChn->pfTmp = (float *)calloc(u32OutFrames, sizeof(float));
    /* A map always needs its own buffer: entries may be swapped or repeated. */
    if (pstChn->u32MapCount != 0)
        pstChn->pfOut = (float *)calloc((size_t)u32OutFrames * u32OutCh, sizeof(float));
    pstChn->bVqeBuilt = MPP_FALSE;
    if (pstChn->bVqeCfg && pstChn->stVqeCfg.u32OpenMask != 0) {
        S32 c;

        pstChn->bVqeBuilt = MPP_TRUE;
        for (c = 0; c < (S32)u32Ch; c++) {
            ret = aio_vqe_init(&pstChn->astVqe[c], u32OutRate, pstChn->stVqeCfg.u32OpenMask, &pstChn->stVqeCfg);
            if (ret != SYS_ERR_OK) {
                aio_vqe_destroy(&pstChn->astVqe[c]);
                while (--c >= 0)
                    aio_vqe_destroy(&pstChn->astVqe[c]);
                pstChn->bVqeBuilt = MPP_FALSE;
                break;
            }
        }
    }
    if (pstChn->bVqeRefAttached) {
        ret = ai_ref_setup(pstChn, u32OutFrames, u32Ch, u32OutRate);
        if (ret != SYS_ERR_OK) {
            AI_LOG_ERR("chn %d: cannot set up the AEC reference: %d", AiChn, ret);
            ai_chn_release_resources(pstChn);
            pthread_mutex_unlock(&pstChn->stLock);
            AI_CTL_LEAVE(ret);
        }
    }
    if (pstChn->pstPool == NULL || pstChn->pfProc == NULL ||
        (pstChn->bVqeCfg && pstChn->stVqeCfg.u32OpenMask != 0 && (pstChn->pfTmp == NULL || !pstChn->bVqeBuilt)) ||
        (pstChn->u32MapCount != 0 && pstChn->pfOut == NULL) ||
        (u32OutRate != u32DevRate && (pstChn->pstRs == NULL || pstChn->pfFifo == NULL))) {
        AI_LOG_ERR("chn %d: out of memory", AiChn);
        ai_chn_release_resources(pstChn);
        pthread_mutex_unlock(&pstChn->stLock);
        AI_CTL_LEAVE(SYS_ERR_NOMEM);
    }
    pstChn->s32DataFd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (pstChn->s32DataFd < 0) {
        AI_LOG_ERR("chn %d: cannot create the data-ready fd", AiChn);
        ai_chn_release_resources(pstChn);
        pthread_mutex_unlock(&pstChn->stLock);
        AI_CTL_LEAVE(SYS_ERR_NOMEM);
    }

    pstChn->u64Epoch++;
    pstChn->eBitWidth = pstDev->stAttr.eBitWidth;
    pstChn->eFormat = pstDev->eFormat;
    pstChn->u32Channels = u32Ch;
    pstChn->u32OutChannels = u32OutCh;
    pstChn->u32DevRate = u32DevRate;
    pstChn->u32OutRate = u32OutRate;
    pstChn->u32OutFrames = u32OutFrames;
    pstChn->u32FifoLen = 0;
    pstChn->u64TlGen = 0;
    pstChn->bDiscont = MPP_FALSE;
    pstChn->u32Seq = 0;
    pstChn->u64Dropped = 0;
    pstChn->u32PeakQueued = 0;
    pstChn->bLost = MPP_FALSE;
    pstChn->bDataSignaled = MPP_FALSE;
    pstChn->bEnabled = MPP_TRUE;
    pthread_mutex_unlock(&pstChn->stLock);
    AI_LOG_INFO("dev %d chn %d enabled: %u Hz, %u points per frame", AiDev, AiChn, u32OutRate, u32OutFrames);

    AI_CTL_LEAVE(SYS_ERR_OK);
}

S32 AI_DisableChn(AI_DEV AiDev, AI_CHN AiChn) {
    S32 ret;

    AI_CHECK_INIT();
    AI_CHECK_DEV(AiDev);
    AI_CHECK_CHN(AiChn);
    ret = ai_ctl_enter();
    if (ret != SYS_ERR_OK)
        return ret;

    {
        AiChnCtx *pstChn = &g_stAi.astDev[AiDev].astChn[AiChn];
        BOOL bEnc;

        pthread_mutex_lock(&pstChn->stLock);
        bEnc = pstChn->bEncEnabled;
        pthread_mutex_unlock(&pstChn->stLock);
        if (bEnc) {
            AI_LOG_ERR("dev %d chn %d: encoder still attached", AiDev, AiChn);
            AI_CTL_LEAVE(SYS_ERR_BUSY);
        }
    }
    ai_chn_disable(&g_stAi.astDev[AiDev].astChn[AiChn]);

    AI_CTL_LEAVE(SYS_ERR_OK);
}

S32 AI_QueryChnStat(AI_DEV AiDev, AI_CHN AiChn, AiChnStateS *pstStatus) {
    AiChnCtx *pstChn;
    U32 i;

    AI_CHECK_INIT();
    AI_CHECK_DEV(AiDev);
    AI_CHECK_CHN(AiChn);
    AI_CHECK_POINTER(pstStatus);
    pthread_once(&g_stAiOnce, ai_init_once);

    pstChn = &g_stAi.astDev[AiDev].astChn[AiChn];
    pthread_mutex_lock(&pstChn->stLock);
    if (!pstChn->bEnabled) {
        pthread_mutex_unlock(&pstChn->stLock);
        AI_LOG_ERR("dev %d chn %d is not enabled", AiDev, AiChn);
        return SYS_ERR_NOT_INIT;
    }
    memset(pstStatus, 0, sizeof(*pstStatus));
    pstStatus->u32ChnTotalNum = pstChn->pstPool->u32SlotCnt;
    for (i = 0; i < pstChn->pstPool->u32SlotCnt; i++) {
        if (pstChn->pstPool->pstSlots[i].eState == AI_SLOT_FREE)
            pstStatus->u32ChnFreeNum++;
    }
    pstStatus->u32ChnBusyNum = pstChn->pstPool->u32HeldCnt;
    pstStatus->u32QueuedFrames = pstChn->pstPool->u32QueueCnt;
    pstStatus->u32PeakQueuedFrames = pstChn->u32PeakQueued;
    pstStatus->u32ValidMask = AUDIO_STATS_QUEUE | AUDIO_STATS_DROP;
    pstStatus->u64Epoch = pstChn->u64Epoch;
    pstStatus->u64DroppedFrames = pstChn->u64Dropped;
    pthread_mutex_unlock(&pstChn->stLock);

    return SYS_ERR_OK;
}

/* ======================== Frame capture ======================== */

S32 AI_GetFrame(AI_DEV AiDev, AI_CHN AiChn, AudioFrameS *pstFrame, AecFrameS *pstAecFrame, S32 s32MilliSec) {
    struct timespec stDeadline;
    BOOL bTimedOut = MPP_FALSE;
    AiChnCtx *pstChn;
    U64 u64Epoch;
    S32 ret;

    AI_CHECK_INIT();
    AI_CHECK_DEV(AiDev);
    AI_CHECK_CHN(AiChn);
    AI_CHECK_POINTER(pstFrame);
    if (s32MilliSec < AIO_BLOCK_INFINITE) {
        AI_LOG_ERR("invalid timeout %d", s32MilliSec);
        return SYS_ERR_INVAL;
    }
    pthread_once(&g_stAiOnce, ai_init_once);
    if (s32MilliSec > 0)
        aio_deadline(&stDeadline, s32MilliSec);

    pstChn = &g_stAi.astDev[AiDev].astChn[AiChn];
    pthread_mutex_lock(&pstChn->stLock);
    if (!pstChn->bEnabled) {
        pthread_mutex_unlock(&pstChn->stLock);
        AI_LOG_ERR("dev %d chn %d is not enabled", AiDev, AiChn);
        return SYS_ERR_NOT_INIT;
    }

    u64Epoch = pstChn->u64Epoch;
    pstChn->u32Waiters++;
    for (;;) {
        AiPool *pstPool = pstChn->pstPool;

        if (!pstChn->bEnabled || pstChn->u64Epoch != u64Epoch) {
            ret = AI_ERR_ABORTED;
            break;
        }
        if (pstPool->u32QueueCnt > 0 && pstPool->u32HeldCnt < pstChn->u32UsrDepth) {
            U32 u32Slot = pstPool->pu32Queue[pstPool->u32QueueHead];
            AiSlot *pstSlot = &pstPool->pstSlots[u32Slot];

            pstPool->u32QueueHead = (pstPool->u32QueueHead + 1) % pstPool->u32QueueCap;
            pstPool->u32QueueCnt--;
            ai_chn_sync_data_fd(pstChn);
            pstPool->u32HeldCnt++;
            pstSlot->eState = AI_SLOT_HELD;

            memset(pstFrame, 0, sizeof(*pstFrame));
            pstFrame->eBitWidth = pstChn->eBitWidth;
            pstFrame->eSoundMode = aio_sound_mode(pstChn->u32Channels);
            pstFrame->eSampleRate = (AudioSampleRate)pstChn->u32OutRate;
            pstFrame->s32Channels = (S32)pstChn->u32Channels;
            pstFrame->pu8Data = pstPool->pu8Mem + (size_t)u32Slot * pstPool->u32SlotBytes;
            pstFrame->u32Len = pstPool->u32SlotBytes;
            pstFrame->u64PTS = aio_ns_to_pts(pstSlot->u64PtsNs);
            pstFrame->u32Seq = pstSlot->u32Seq;
            pstFrame->u32SlotId = u32Slot;
            pstFrame->ePcmFormat = pstChn->eFormat;
            pstFrame->u32Flags = pstSlot->u32Flags;
            pstFrame->u64Epoch = pstPool->u64Epoch;
            if (pstAecFrame != NULL) {
                memset(pstAecFrame, 0, sizeof(*pstAecFrame));
                if (pstSlot->bRefValid && pstPool->pu8RefMem != NULL) {
                    AudioFrameS *pstRef = &pstAecFrame->stRefFrame;

                    pstRef->eBitWidth = pstChn->stAecGeom.eBitWidth;
                    pstRef->eSoundMode = pstChn->stAecGeom.eSoundMode;
                    pstRef->eSampleRate = (AudioSampleRate)pstChn->stAecGeom.u32Rate;
                    pstRef->s32Channels = (S32)pstChn->stAecGeom.u32Channels;
                    pstRef->pu8Data = pstPool->pu8RefMem + (size_t)u32Slot * pstPool->u32RefBytes;
                    pstRef->u32Len = pstSlot->u32RefLen;
                    pstRef->u64PTS = aio_ns_to_pts(pstSlot->u64RefPtsNs);
                    pstRef->u32Seq = pstSlot->u32RefSeq;
                    pstRef->u32SlotId = u32Slot;
                    pstRef->ePcmFormat = pstChn->stAecGeom.eFormat;
                    pstRef->u32Flags = 0;
                    pstRef->u64Epoch = pstSlot->u64RefEpoch;
                    pstAecFrame->bValid = MPP_TRUE;
                }
            }
            ret = SYS_ERR_OK;
            break;
        }
        if (pstChn->bLost) {
            ret = AI_ERR_ABORTED;
            break;
        }
        if (bTimedOut) {
            ret = SYS_ERR_TIMEOUT;
            break;
        }
        if (s32MilliSec == AIO_NO_BLOCK) {
            ret = AI_ERR_BUF_EMPTY;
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

S32 AI_ReleaseFrame(AI_DEV AiDev, AI_CHN AiChn, const AudioFrameS *pstFrame, const AecFrameS *pstAecFrame) {
    AiPool *pstPool, **ppstLink;
    AiChnCtx *pstChn;
    AiSlot *pstSlot;

    AI_CHECK_INIT();
    AI_CHECK_DEV(AiDev);
    AI_CHECK_CHN(AiChn);
    AI_CHECK_POINTER(pstFrame);
    pthread_once(&g_stAiOnce, ai_init_once);

    pstChn = &g_stAi.astDev[AiDev].astChn[AiChn];
    pthread_mutex_lock(&pstChn->stLock);
    ppstLink = NULL;
    pstPool = pstChn->pstPool;
    if (pstPool == NULL || pstPool->u64Epoch != pstFrame->u64Epoch) {
        for (ppstLink = &pstChn->pstOrphans; *ppstLink != NULL; ppstLink = &(*ppstLink)->pstNext) {
            if ((*ppstLink)->u64Epoch == pstFrame->u64Epoch)
                break;
        }
        pstPool = *ppstLink;
    }

    /* The whole descriptor has to match what AI_GetFrame handed out. */
    pstSlot = NULL;
    if (pstPool != NULL && pstFrame->u32SlotId < pstPool->u32SlotCnt)
        pstSlot = &pstPool->pstSlots[pstFrame->u32SlotId];
    if (pstSlot == NULL || pstSlot->eState != AI_SLOT_HELD || pstSlot->u32Seq != pstFrame->u32Seq ||
        pstFrame->pu8Data != pstPool->pu8Mem + (size_t)pstFrame->u32SlotId * pstPool->u32SlotBytes) {
        pthread_mutex_unlock(&pstChn->stLock);
        AI_LOG_ERR("dev %d chn %d: frame (slot %u, seq %u) is not on loan", AiDev, AiChn, pstFrame->u32SlotId,
            pstFrame->u32Seq);
        return SYS_ERR_INVAL;
    }
    if (pstAecFrame != NULL && pstAecFrame->bValid) {
        if (pstPool->pu8RefMem == NULL ||
            pstAecFrame->stRefFrame.pu8Data != pstPool->pu8RefMem +
                (size_t)pstFrame->u32SlotId * pstPool->u32RefBytes ||
            pstAecFrame->stRefFrame.u32SlotId != pstFrame->u32SlotId ||
            pstAecFrame->stRefFrame.u32Seq != pstSlot->u32RefSeq) {
            pthread_mutex_unlock(&pstChn->stLock);
            AI_LOG_ERR("dev %d chn %d: reference frame does not belong to frame seq %u", AiDev, AiChn,
                pstFrame->u32Seq);
            return SYS_ERR_INVAL;
        }
    }

    pstSlot->eState = AI_SLOT_FREE;
    pstPool->u32HeldCnt--;
    if (ppstLink != NULL) {
        if (pstPool->u32HeldCnt == 0) {
            *ppstLink = pstPool->pstNext;
            free(pstPool);
        }
    } else {
        /* A reader may be waiting for the held-frame limit to drop. */
        pthread_cond_broadcast(&pstChn->stCond);
    }
    pthread_mutex_unlock(&pstChn->stLock);

    return SYS_ERR_OK;
}

/* ======================== Resample ======================== */

S32 AI_EnableReSmp(AI_DEV AiDev, AI_CHN AiChn, AudioSampleRate eOutSampleRate) {
    AiChnCtx *pstChn;
    S32 ret;

    AI_CHECK_INIT();
    AI_CHECK_DEV(AiDev);
    AI_CHECK_CHN(AiChn);
    if (!aio_rate_valid(eOutSampleRate)) {
        AI_LOG_ERR("unsupported sample rate %d", (S32)eOutSampleRate);
        return SYS_ERR_INVAL;
    }
    ret = ai_ctl_enter();
    if (ret != SYS_ERR_OK)
        return ret;

    pstChn = &g_stAi.astDev[AiDev].astChn[AiChn];
    pthread_mutex_lock(&pstChn->stLock);
    if (pstChn->bEnabled) {
        AI_LOG_ERR("dev %d chn %d is enabled, call before AI_EnableChn", AiDev, AiChn);
        ret = SYS_ERR_INVAL;
    } else {
        pstChn->bReSmp = MPP_TRUE;
        pstChn->eReSmpRate = eOutSampleRate;
    }
    pthread_mutex_unlock(&pstChn->stLock);

    AI_CTL_LEAVE(ret);
}

S32 AI_DisableReSmp(AI_DEV AiDev, AI_CHN AiChn) {
    AiChnCtx *pstChn;
    S32 ret;

    AI_CHECK_INIT();
    AI_CHECK_DEV(AiDev);
    AI_CHECK_CHN(AiChn);
    ret = ai_ctl_enter();
    if (ret != SYS_ERR_OK)
        return ret;

    pstChn = &g_stAi.astDev[AiDev].astChn[AiChn];
    pthread_mutex_lock(&pstChn->stLock);
    if (pstChn->bEnabled) {
        AI_LOG_ERR("dev %d chn %d is enabled, disable the channel first", AiDev, AiChn);
        ret = SYS_ERR_INVAL;
    } else {
        pstChn->bReSmp = MPP_FALSE;
    }
    pthread_mutex_unlock(&pstChn->stLock);

    AI_CTL_LEAVE(ret);
}

/* The codec has no such control (as opposed to a failed setting). */
/* ======================== Encoder attachment API ======================== */

S32 AI_RegisterEncoder(S32 *ps32Handle, const AiEncoderS *pstEncoder) {
    S32 i, s32Free = -1;

    if (ps32Handle == NULL || pstEncoder == NULL)
        return SYS_ERR_INVAL;
    if (pstEncoder->eCodecType >= AUDIO_CODEC_MAX || aio_codec_builtin(pstEncoder->eCodecType) ||
        pstEncoder->u32MaxFrmLen == 0 || pstEncoder->u32MaxFrmLen > MAX_AUDIO_STREAM_LEN ||
        pstEncoder->pfnOpenEncoder == NULL || pstEncoder->pfnEncodeFrm == NULL ||
        pstEncoder->pfnCloseEncoder == NULL) {
        AI_LOG_ERR("invalid encoder plugin");
        return SYS_ERR_INVAL;
    }
    pthread_mutex_lock(&g_stAiEncLock);
    for (i = 0; i < (S32)AI_ENC_PLUGIN_MAX; i++) {
        if (g_astAiEnc[i].bUsed && g_astAiEnc[i].stDesc.eCodecType == pstEncoder->eCodecType) {
            pthread_mutex_unlock(&g_stAiEncLock);
            return SYS_ERR_EXIST;
        }
        if (!g_astAiEnc[i].bUsed && s32Free < 0)
            s32Free = i;
    }
    if (s32Free < 0) {
        pthread_mutex_unlock(&g_stAiEncLock);
        return SYS_ERR_FULL;
    }
    g_astAiEnc[s32Free].bUsed = MPP_TRUE;
    g_astAiEnc[s32Free].s32Handle = s32Free + 1;
    g_astAiEnc[s32Free].u32InUse = 0;
    g_astAiEnc[s32Free].stDesc = *pstEncoder;
    *ps32Handle = g_astAiEnc[s32Free].s32Handle;
    pthread_mutex_unlock(&g_stAiEncLock);

    return SYS_ERR_OK;
}

S32 AI_UnRegisterEncoder(S32 s32Handle) {
    S32 i;

    pthread_mutex_lock(&g_stAiEncLock);
    for (i = 0; i < (S32)AI_ENC_PLUGIN_MAX; i++) {
        if (g_astAiEnc[i].bUsed && g_astAiEnc[i].s32Handle == s32Handle) {
            if (g_astAiEnc[i].u32InUse > 0) {
                pthread_mutex_unlock(&g_stAiEncLock);
                return SYS_ERR_BUSY;
            }
            memset(&g_astAiEnc[i], 0, sizeof(g_astAiEnc[i]));
            pthread_mutex_unlock(&g_stAiEncLock);
            return SYS_ERR_OK;
        }
    }
    pthread_mutex_unlock(&g_stAiEncLock);

    return SYS_ERR_NOT_FOUND;
}

S32 AI_EnableEncChn(AI_DEV AiDev, AI_CHN AiChn, const AiEncChnAttrS *pstEncAttr) {
    AiDevCtx *pstDev;
    AiChnCtx *pstChn;
    AiEncoderS stDesc;
    S32 s32Handle = 0, ret;
    BOOL bBuiltin;
    U32 u32Option = AIO_CODEC_OPT_DEFAULT;
    U32 u32MaxFrm, u32QueueCap, u32BufSize;
    VOID *pEncCtx = NULL;
    AiStreamPool *pstPool = NULL;
    U8 *pu8EncOut = NULL, *pu8EncPcm = NULL;

    AI_CHECK_INIT();
    AI_CHECK_DEV(AiDev);
    AI_CHECK_CHN(AiChn);
    AI_CHECK_POINTER(pstEncAttr);
    if (pstEncAttr->eCodecType >= AUDIO_CODEC_MAX)
        return SYS_ERR_INVAL;
    ret = ai_ctl_enter();
    if (ret != SYS_ERR_OK)
        return ret;
    pstDev = &g_stAi.astDev[AiDev];
    pstChn = &pstDev->astChn[AiChn];
    pthread_mutex_lock(&pstChn->stLock);
    if (!pstChn->bEnabled) {
        pthread_mutex_unlock(&pstChn->stLock);
        AI_LOG_ERR("dev %d chn %d is not enabled", AiDev, AiChn);
        AI_CTL_LEAVE(SYS_ERR_NOT_INIT);
    }
    if (pstChn->bEncEnabled) {
        pthread_mutex_unlock(&pstChn->stLock);
        AI_CTL_LEAVE(SYS_ERR_BUSY);
    }
    if (pstEncAttr->u32PtNumPerFrm != pstDev->stAttr.u32PtNumPerFrm) {
        pthread_mutex_unlock(&pstChn->stLock);
        AI_LOG_ERR("chn %d: encoder points %u must equal the device points %u", AiChn,
            pstEncAttr->u32PtNumPerFrm, pstDev->stAttr.u32PtNumPerFrm);
        AI_CTL_LEAVE(SYS_ERR_INVAL);
    }
    bBuiltin = aio_codec_builtin(pstEncAttr->eCodecType);
    if (bBuiltin) {
        if (pstChn->eFormat != AUDIO_PCM_S16_LE || pstChn->u32OutChannels != 1) {
            pthread_mutex_unlock(&pstChn->stLock);
            AI_LOG_ERR("chn %d: built-in encoders need 16-bit mono output (format %d, %u channel(s))", AiChn,
                (S32)pstChn->eFormat, pstChn->u32OutChannels);
            AI_CTL_LEAVE(SYS_ERR_INVAL);
        }
        if (pstEncAttr->eCodecType == AUDIO_CODEC_G726 && pstEncAttr->pValue != NULL) {
            u32Option = (U32)((const AiEncAttrG726S *)pstEncAttr->pValue)->eG726Bps;
            if (u32Option >= G726_BPS_MAX) {
                pthread_mutex_unlock(&pstChn->stLock);
                AI_CTL_LEAVE(SYS_ERR_INVAL);
            }
        }
        if (pstEncAttr->eCodecType == AUDIO_CODEC_ADPCM && pstEncAttr->pValue != NULL) {
            u32Option = (U32)((const AiEncAttrAdpcmS *)pstEncAttr->pValue)->eAdpcmType;
            if (u32Option >= ADPCM_TYPE_MAX) {
                pthread_mutex_unlock(&pstChn->stLock);
                AI_CTL_LEAVE(SYS_ERR_INVAL);
            }
        }
        /* Frames handed over are the channel output frames (after resample). */
        ret = aio_codec_enc_open(&pstChn->stEncCodec, pstEncAttr->eCodecType, u32Option, pstChn->u32OutFrames);
        if (ret != SYS_ERR_OK) {
            pthread_mutex_unlock(&pstChn->stLock);
            AI_LOG_ERR("chn %d: codec %d cannot encode %u points per frame", AiChn, (S32)pstEncAttr->eCodecType,
                pstChn->u32OutFrames);
            AI_CTL_LEAVE(SYS_ERR_INVAL);
        }
        u32MaxFrm = aio_codec_enc_bytes(&pstChn->stEncCodec);
    } else {
        ret = ai_enc_plugin_acquire(pstEncAttr->eCodecType, &stDesc, &s32Handle);
        if (ret != SYS_ERR_OK) {
            pthread_mutex_unlock(&pstChn->stLock);
            AI_LOG_ERR("chn %d: no encoder registered for codec %d", AiChn, (S32)pstEncAttr->eCodecType);
            AI_CTL_LEAVE(SYS_ERR_NOT_FOUND);
        }
        ret = stDesc.pfnOpenEncoder(pstEncAttr->pValue, &pEncCtx);
        if (ret != SYS_ERR_OK) {
            ai_enc_plugin_release(s32Handle);
            pthread_mutex_unlock(&pstChn->stLock);
            AI_CTL_LEAVE(ret < 0 ? ret : SYS_ERR_INVAL);
        }
        u32MaxFrm = stDesc.u32MaxFrmLen;
    }
    if (u32MaxFrm == 0 || u32MaxFrm > MAX_AUDIO_STREAM_LEN) {
        if (!bBuiltin) {
            if (pEncCtx != NULL)
                (VOID)stDesc.pfnCloseEncoder(pEncCtx);
            ai_enc_plugin_release(s32Handle);
        }
        pthread_mutex_unlock(&pstChn->stLock);
        AI_CTL_LEAVE(SYS_ERR_INVAL);
    }
    u32BufSize = pstEncAttr->u32BufSize != 0 ? pstEncAttr->u32BufSize : 4 * u32MaxFrm;
    u32QueueCap = u32BufSize / u32MaxFrm;
    if (u32QueueCap == 0 || u32QueueCap > 64) {
        if (!bBuiltin) {
            if (pEncCtx != NULL)
                (VOID)stDesc.pfnCloseEncoder(pEncCtx);
            ai_enc_plugin_release(s32Handle);
        }
        pthread_mutex_unlock(&pstChn->stLock);
        AI_LOG_ERR("chn %d: stream buffer of %u bytes gives %u frames (1..64)", AiChn, u32BufSize, u32QueueCap);
        AI_CTL_LEAVE(SYS_ERR_INVAL);
    }
    pstPool = ai_stream_pool_create(u32QueueCap + pstChn->u32UsrDepth, u32QueueCap, u32MaxFrm, pstChn->u64Epoch,
        pstChn->u32StreamPoolGen++);
    pu8EncOut = (U8 *)calloc(1, u32MaxFrm);
    pu8EncPcm = (U8 *)calloc(1, pstChn->u32OutFrames * pstChn->u32OutChannels * aio_format_bytes(pstChn->eFormat));
    if (pstPool == NULL || pu8EncOut == NULL || pu8EncPcm == NULL) {
        if (!bBuiltin) {
            if (pEncCtx != NULL)
                (VOID)stDesc.pfnCloseEncoder(pEncCtx);
            ai_enc_plugin_release(s32Handle);
        }
        free(pstPool);
        free(pu8EncOut);
        free(pu8EncPcm);
        pthread_mutex_unlock(&pstChn->stLock);
        AI_CTL_LEAVE(SYS_ERR_NOMEM);
    }
    pstChn->bEncPlugin = !bBuiltin;
    pstChn->s32EncHandle = s32Handle;
    if (!bBuiltin)
        pstChn->stEncPlugin = stDesc;
    pstChn->pEncCtx = pEncCtx;
    pstChn->u32EncMaxFrm = u32MaxFrm;
    pstChn->pu8EncOut = pu8EncOut;
    pstChn->pu8EncPcm = pu8EncPcm;
    pstChn->pstStreamPool = pstPool;
    pstChn->u32StreamSeq = 0;
    pstChn->u32StreamUsrDepth = pstChn->u32UsrDepth;
    pstChn->bEncEnabled = MPP_TRUE;
    pthread_mutex_unlock(&pstChn->stLock);

    AI_CTL_LEAVE(SYS_ERR_OK);
}

S32 AI_DisableEncChn(AI_DEV AiDev, AI_CHN AiChn) {
    AiChnCtx *pstChn;
    S32 ret;

    AI_CHECK_INIT();
    AI_CHECK_DEV(AiDev);
    AI_CHECK_CHN(AiChn);
    ret = ai_ctl_enter();
    if (ret != SYS_ERR_OK)
        return ret;
    pstChn = &g_stAi.astDev[AiDev].astChn[AiChn];
    pthread_mutex_lock(&pstChn->stLock);
    if (!pstChn->bEnabled) {
        pthread_mutex_unlock(&pstChn->stLock);
        AI_CTL_LEAVE(SYS_ERR_NOT_INIT);
    }
    if (!pstChn->bEncEnabled) {
        pthread_mutex_unlock(&pstChn->stLock);
        AI_CTL_LEAVE(SYS_ERR_INVAL);
    }
    ai_enc_release_locked(pstChn);
    pthread_mutex_unlock(&pstChn->stLock);

    AI_CTL_LEAVE(SYS_ERR_OK);
}

S32 AI_GetStream(AI_DEV AiDev, AI_CHN AiChn, AudioStreamS *pstStream, S32 s32MilliSec) {
    struct timespec stDeadline;
    BOOL bTimedOut = MPP_FALSE;
    AiChnCtx *pstChn;
    U64 u64Epoch;
    S32 ret;

    AI_CHECK_INIT();
    AI_CHECK_DEV(AiDev);
    AI_CHECK_CHN(AiChn);
    AI_CHECK_POINTER(pstStream);
    if (s32MilliSec < AIO_BLOCK_INFINITE) {
        AI_LOG_ERR("invalid timeout %d", s32MilliSec);
        return SYS_ERR_INVAL;
    }
    pthread_once(&g_stAiOnce, ai_init_once);
    if (s32MilliSec > 0)
        aio_deadline(&stDeadline, s32MilliSec);
    pstChn = &g_stAi.astDev[AiDev].astChn[AiChn];
    pthread_mutex_lock(&pstChn->stLock);
    if (!pstChn->bEnabled) {
        pthread_mutex_unlock(&pstChn->stLock);
        AI_LOG_ERR("dev %d chn %d is not enabled", AiDev, AiChn);
        return SYS_ERR_NOT_INIT;
    }
    if (!pstChn->bEncEnabled) {
        pthread_mutex_unlock(&pstChn->stLock);
        AI_LOG_ERR("dev %d chn %d has no encoder attached", AiDev, AiChn);
        return SYS_ERR_NOT_INIT;
    }
    u64Epoch = pstChn->u64Epoch;
    pstChn->u32Waiters++;
    for (;;) {
        AiStreamPool *pstPool = pstChn->pstStreamPool;

        if (!pstChn->bEnabled || pstChn->u64Epoch != u64Epoch) {
            ret = AI_ERR_ABORTED;
            break;
        }
        if (!pstChn->bEncEnabled || pstPool == NULL) {
            ret = AI_ERR_ABORTED;
            break;
        }
        if (pstPool->u32QueueCnt > 0 && pstPool->u32HeldCnt < pstChn->u32StreamUsrDepth) {
            U32 u32Slot = pstPool->pu32Queue[pstPool->u32QueueHead];
            AiStreamSlot *pstSlot = &pstPool->pstSlots[u32Slot];

            pstPool->u32QueueHead = (pstPool->u32QueueHead + 1) % pstPool->u32QueueCap;
            pstPool->u32QueueCnt--;
            pstPool->u32HeldCnt++;
            pstSlot->eState = AI_SLOT_HELD;
            memset(pstStream, 0, sizeof(*pstStream));
            pstStream->pu8Data = pstPool->pu8Mem + (size_t)u32Slot * pstPool->u32SlotBytes;
            pstStream->u32Len = pstSlot->u32Len;
            pstStream->u64PTS = aio_ns_to_pts(pstSlot->u64PtsNs);
            pstStream->u32Seq = pstSlot->u32Seq;
            pstStream->u32SlotId = AI_STREAM_ID(pstPool->u32Gen, u32Slot);
            ret = SYS_ERR_OK;
            break;
        }
        if (pstChn->bLost) {
            ret = AI_ERR_ABORTED;
            break;
        }
        if (bTimedOut) {
            ret = SYS_ERR_TIMEOUT;
            break;
        }
        if (s32MilliSec == AIO_NO_BLOCK) {
            ret = AI_ERR_BUF_EMPTY;
            break;
        }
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

S32 AI_ReleaseStream(AI_DEV AiDev, AI_CHN AiChn, const AudioStreamS *pstStream) {
    AiStreamPool *pstPool = NULL, **ppstLink = NULL;
    AiChnCtx *pstChn;
    U32 u32SlotId = AI_STREAM_SLOT(pstStream->u32SlotId);
    U32 u32Gen = AI_STREAM_GEN(pstStream->u32SlotId);

    AI_CHECK_INIT();
    AI_CHECK_DEV(AiDev);
    AI_CHECK_CHN(AiChn);
    AI_CHECK_POINTER(pstStream);
    pthread_once(&g_stAiOnce, ai_init_once);
    pstChn = &g_stAi.astDev[AiDev].astChn[AiChn];
    pthread_mutex_lock(&pstChn->stLock);
    pstPool = pstChn->pstStreamPool;
    if (pstPool != NULL && (u32Gen != pstPool->u32Gen || u32SlotId >= pstPool->u32SlotCnt ||
        pstPool->pstSlots[u32SlotId].eState != AI_SLOT_HELD ||
        pstPool->pstSlots[u32SlotId].u32Seq != pstStream->u32Seq ||
        pstStream->pu8Data != pstPool->pu8Mem + (size_t)u32SlotId * pstPool->u32SlotBytes))
        pstPool = NULL;
    if (pstPool == NULL) {
        for (ppstLink = &pstChn->pstStreamOrphans; *ppstLink != NULL; ppstLink = &(*ppstLink)->pstNext) {
            AiStreamPool *pstCand = *ppstLink;

            if (u32Gen == pstCand->u32Gen && u32SlotId < pstCand->u32SlotCnt &&
                pstCand->pstSlots[u32SlotId].eState == AI_SLOT_HELD &&
                pstCand->pstSlots[u32SlotId].u32Seq == pstStream->u32Seq &&
                pstStream->pu8Data == pstCand->pu8Mem + (size_t)u32SlotId * pstCand->u32SlotBytes) {
                pstPool = pstCand;
                break;
            }
        }
    }
    if (pstPool == NULL) {
        pthread_mutex_unlock(&pstChn->stLock);
        AI_LOG_ERR("dev %d chn %d: stream (slot %u, seq %u) is not on loan", AiDev, AiChn, u32SlotId,
            pstStream->u32Seq);
        return SYS_ERR_INVAL;
    }
    pstPool->pstSlots[u32SlotId].eState = AI_SLOT_FREE;
    pstPool->u32HeldCnt--;
    if (ppstLink != NULL) {
        if (pstPool->u32HeldCnt == 0) {
            /* The retired pool held its last on-loan stream frame. */
            *ppstLink = pstPool->pstNext;
            free(pstPool);
        }
    } else {
        /* A reader may be waiting for the held-frame limit to drop. */
        pthread_cond_broadcast(&pstChn->stCond);
    }
    pthread_mutex_unlock(&pstChn->stLock);

    return SYS_ERR_OK;
}

/* ======================== AEC reference API ======================== */

S32 AI_EnableAecRef(AI_DEV AiDev, AI_CHN AiChn, AI_DEV AoDev, S32 AoChn) {
    AiChnCtx *pstChn;
    S32 ret;

    AI_CHECK_INIT();
    AI_CHECK_DEV(AiDev);
    AI_CHECK_CHN(AiChn);
    if (AoDev < 0 || AoDev >= AIO_MAX_DEV_NUM || AoChn < 0 || AoChn >= AIO_MAX_CHN_NUM) {
        AI_LOG_ERR("dev %d chn %d: invalid AEC reference AO dev %d chn %d", AiDev, AiChn, (S32)AoDev, AoChn);
        return SYS_ERR_INVAL;
    }
    ret = ai_ctl_enter();
    if (ret != SYS_ERR_OK)
        return ret;
    pstChn = &g_stAi.astDev[AiDev].astChn[AiChn];
    pthread_mutex_lock(&pstChn->stLock);
    if (pstChn->bEnabled) {
        pthread_mutex_unlock(&pstChn->stLock);
        AI_LOG_ERR("dev %d chn %d is enabled, call before AI_EnableChn", AiDev, AiChn);
        AI_CTL_LEAVE(SYS_ERR_INVAL);
    }
    pthread_mutex_unlock(&pstChn->stLock);
    if (!aio_ao_chn_enabled((S32)AoDev, AoChn)) {
        AI_LOG_ERR("dev %d chn %d: AEC reference AO dev %d chn %d is not enabled", AiDev, AiChn, (S32)AoDev, AoChn);
        AI_CTL_LEAVE(SYS_ERR_NOT_INIT);
    }
    pthread_mutex_lock(&pstChn->stLock);
    pstChn->bAecRefCfg = MPP_TRUE;
    pstChn->s32AecAoDev = (S32)AoDev;
    pstChn->s32AecAoChn = AoChn;
    pthread_mutex_unlock(&pstChn->stLock);
    AI_CTL_LEAVE(SYS_ERR_OK);
}

S32 AI_DisableAecRef(AI_DEV AiDev, AI_CHN AiChn) {
    AiChnCtx *pstChn;
    S32 ret;

    AI_CHECK_INIT();
    AI_CHECK_DEV(AiDev);
    AI_CHECK_CHN(AiChn);
    ret = ai_ctl_enter();
    if (ret != SYS_ERR_OK)
        return ret;
    pstChn = &g_stAi.astDev[AiDev].astChn[AiChn];
    pthread_mutex_lock(&pstChn->stLock);
    pstChn->bAecRefCfg = MPP_FALSE;
    if (pstChn->pstPool != NULL) {
        U32 i;

        for (i = 0; i < pstChn->pstPool->u32SlotCnt; i++)
            pstChn->pstPool->pstSlots[i].bRefValid = MPP_FALSE;
    }
    if (pstChn->bAecRefAttached) {
        aio_ref_detach(pstChn->s32AecAoDev, pstChn->s32AecAoChn);
        pstChn->bAecRefAttached = MPP_FALSE;
    }
    pthread_mutex_unlock(&pstChn->stLock);
    AI_CTL_LEAVE(SYS_ERR_OK);
}

static S32 ai_mixer_err(S32 s32AlErr) {
    return s32AlErr == AIO_AL_ERR_UNSUP ? SYS_ERR_NOT_FOUND : aio_backend_err_to_sys(s32AlErr);
}

/* ======================== Discovery / device diagnostics ======================== */

static U32 ai_dev_card(const AiDevCtx *pstDev) {
    return pstDev->bMicSet && pstDev->stMic.stMicAttr.s32Dev >= 0 ? (U32)pstDev->stMic.stMicAttr.s32Dev : 0;
}

S32 AI_EnumDevices(AioDeviceInfoS *pstDevices, U32 u32Capacity, U32 *pu32Count) {
    S32 ret, d;

    AI_CHECK_INIT();
    AI_CHECK_POINTER(pu32Count);
    ret = ai_ctl_enter();
    if (ret != SYS_ERR_OK)
        return ret;
    *pu32Count = AI_MAX_DEV_NUM;
    if (pstDevices == NULL)
        u32Capacity = 0;
    for (d = 0; d < AI_MAX_DEV_NUM && (U32)d < u32Capacity; d++) {
        AiDevCtx *pstDev = &g_stAi.astDev[d];

        memset(&pstDevices[d], 0, sizeof(pstDevices[d]));
        pstDevices[d].s32DevId = d;
        snprintf((char *)pstDevices[d].au8PcmName, AUDIO_DEVICE_NAME_BYTES, "hw:%u,0", ai_dev_card(pstDev));
        if (atomic_load(&pstDev->bLost))
            pstDevices[d].eState = AUDIO_DEV_DISCONNECTED;
        else if (pstDev->bEnabled)
            pstDevices[d].eState = AUDIO_DEV_ENABLED;
        else if (pstDev->bAttrSet)
            pstDevices[d].eState = AUDIO_DEV_PRESENT;
        else
            pstDevices[d].eState = AUDIO_DEV_UNKNOWN;
    }
    if (u32Capacity == 0) {
        AI_CTL_LEAVE(SYS_ERR_OK);
    }
    if (u32Capacity < AI_MAX_DEV_NUM)
        AI_CTL_LEAVE(SYS_ERR_FULL);
    AI_CTL_LEAVE(SYS_ERR_OK);
}

S32 AI_GetEventFd(AI_DEV AiDev) {
    AiDevCtx *pstDev;
    S32 ret, s32Fd;

    AI_CHECK_INIT();
    AI_CHECK_DEV(AiDev);
    ret = ai_ctl_enter();
    if (ret != SYS_ERR_OK)
        return ret;
    pstDev = &g_stAi.astDev[AiDev];
    if (!pstDev->bEnabled) {
        AI_LOG_ERR("dev %d is not enabled", AiDev);
        AI_CTL_LEAVE(SYS_ERR_NOT_INIT);
    }
    s32Fd = aio_event_fd(&pstDev->stEvents);
    AI_CTL_LEAVE(s32Fd >= 0 ? s32Fd : SYS_ERR_NOT_INIT);
}

S32 AI_GetEvent(AI_DEV AiDev, AudioEventS *pstEvent, S32 s32MilliSec) {
    AiDevCtx *pstDev;
    S32 ret;

    AI_CHECK_INIT();
    AI_CHECK_DEV(AiDev);
    AI_CHECK_POINTER(pstEvent);
    if (s32MilliSec < AIO_BLOCK_INFINITE) {
        AI_LOG_ERR("invalid timeout %d", s32MilliSec);
        return SYS_ERR_INVAL;
    }
    pthread_once(&g_stAiOnce, ai_init_once);
    pstDev = &g_stAi.astDev[AiDev];
    if (!pstDev->bEnabled) {
        AI_LOG_ERR("dev %d is not enabled", AiDev);
        return SYS_ERR_NOT_INIT;
    }
    ret = aio_event_wait(&pstDev->stEvents, pstEvent, s32MilliSec);
    if (ret == AIO_EVENT_CANCELED)
        ret = AI_ERR_ABORTED;

    return ret;
}

static U32 ai_caps_build(const AiDevCtx *pstDev, AudioControlCapsS *pstCaps, U32 u32Capacity) {
    AudioControlCapsS astCaps[6];
    U32 u32Cnt = 0;
    AudioAnalogGainS stRange;
    BOOL bHwMute = MPP_FALSE;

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
    memset(&stRange, 0, sizeof(stRange));
    if (g_stAi.pstOps->mixer_get_range != NULL &&
        g_stAi.pstOps->mixer_get_range((S32)ai_dev_card(pstDev), AIO_AL_DIR_CAPTURE, &stRange) == AIO_AL_OK) {
        if (stRange.s32MaxGain > stRange.s32MinGain) {
            astCaps[u32Cnt].eControlId = AUDIO_CTRL_HW_GAIN_DB;
            astCaps[u32Cnt].eUnit = AUDIO_UNIT_DB;
            astCaps[u32Cnt].s32MinValue = stRange.s32MinGain;
            astCaps[u32Cnt].s32MaxValue = stRange.s32MaxGain;
            astCaps[u32Cnt].s32Step = 1;
            astCaps[u32Cnt].bReadable = MPP_TRUE;
            astCaps[u32Cnt].bWritable = MPP_TRUE;
            astCaps[u32Cnt].bRuntimeWritable = MPP_TRUE;
            u32Cnt++;
        }
        if (g_stAi.pstOps->mixer_get_mute != NULL && g_stAi.pstOps->mixer_set_mute != NULL &&
            g_stAi.pstOps->mixer_get_mute((S32)ai_dev_card(pstDev), AIO_AL_DIR_CAPTURE, &bHwMute) == AIO_AL_OK) {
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
    if (pstCaps != NULL)
        memcpy(pstCaps, astCaps, sizeof(astCaps[0]) * (u32Cnt < u32Capacity ? u32Cnt : u32Capacity));

    return u32Cnt;
}


S32 AI_QueryControlCaps(AI_DEV AiDev, AudioControlCapsS *pstCaps, U32 u32Capacity, U32 *pu32Count) {
    AiDevCtx *pstDev;
    U32 u32Cnt;
    S32 ret;

    AI_CHECK_INIT();
    AI_CHECK_DEV(AiDev);
    AI_CHECK_POINTER(pu32Count);
    ret = ai_ctl_enter();
    if (ret != SYS_ERR_OK)
        return ret;
    pstDev = &g_stAi.astDev[AiDev];
    if (pstCaps == NULL)
        u32Capacity = 0;
    u32Cnt = ai_caps_build(pstDev, pstCaps, u32Capacity);
    *pu32Count = u32Cnt;
    if (u32Capacity == 0)
        AI_CTL_LEAVE(SYS_ERR_OK);
    if (u32Capacity < u32Cnt)
        AI_CTL_LEAVE(SYS_ERR_FULL);
    AI_CTL_LEAVE(SYS_ERR_OK);
}

/* ======================== Channel parameters / fd ======================== */

S32 AI_SetChnParam(AI_DEV AiDev, AI_CHN AiChn, const AiChnParamS *pstChnParam) {
    AiDevCtx *pstDev;
    AiChnCtx *pstChn;
    U32 i;
    S32 ret;

    AI_CHECK_INIT();
    AI_CHECK_DEV(AiDev);
    AI_CHECK_CHN(AiChn);
    AI_CHECK_POINTER(pstChnParam);
    ret = ai_ctl_enter();
    if (ret != SYS_ERR_OK)
        return ret;
    pstDev = &g_stAi.astDev[AiDev];
    pstChn = &pstDev->astChn[AiChn];
    if (pstChn->bEnabled) {
        AI_LOG_ERR("dev %d chn %d is enabled, parameters are fixed", AiDev, AiChn);
        AI_CTL_LEAVE(SYS_ERR_INVAL);
    }
    if (pstChnParam->u32UsrFrmDepth > 32 || pstChnParam->u32QueueFrames > 64 ||
        pstChnParam->eDropPolicy > AUDIO_DROP_NEWEST ||
        pstChnParam->u32MapCount > AUDIO_MAX_PCM_CHANNELS) {
        AI_LOG_ERR("dev %d chn %d: channel parameter out of range", AiDev, AiChn);
        AI_CTL_LEAVE(SYS_ERR_INVAL);
    }
    if (pstChnParam->u32MapCount != 0) {
        if (pstDev->eTrackMode != AUDIO_TRACK_NORMAL) {
            AI_LOG_ERR("dev %d chn %d: a channel map needs track mode NORMAL", AiDev, AiChn);
            AI_CTL_LEAVE(SYS_ERR_INVAL);
        }
        for (i = 0; i < pstChnParam->u32MapCount; i++) {
            S32 s32Idx = pstChnParam->as32ChannelMap[i];

            if (s32Idx < -1 || (pstDev->bAttrSet && s32Idx >= (S32)pstDev->stAttr.u32ChnCnt)) {
                AI_LOG_ERR("dev %d chn %d: map entry %u (%d) is out of range", AiDev, AiChn, i, s32Idx);
                AI_CTL_LEAVE(SYS_ERR_INVAL);
            }
        }
    }
    pthread_mutex_lock(&pstChn->stLock);
    pstChn->u32ParamUsrDepth = pstChnParam->u32UsrFrmDepth;
    pstChn->u32ParamQueueFrames = pstChnParam->u32QueueFrames;
    pstChn->eDropPolicy = pstChnParam->eDropPolicy;
    pstChn->u32MapCount = pstChnParam->u32MapCount;
    memset(pstChn->as32Map, 0, sizeof(pstChn->as32Map));
    for (i = 0; i < pstChnParam->u32MapCount; i++)
        pstChn->as32Map[i] = pstChnParam->as32ChannelMap[i];
    pthread_mutex_unlock(&pstChn->stLock);

    AI_CTL_LEAVE(SYS_ERR_OK);
}

S32 AI_GetChnParam(AI_DEV AiDev, AI_CHN AiChn, AiChnParamS *pstChnParam) {
    AiChnCtx *pstChn;
    U32 i;

    AI_CHECK_INIT();
    AI_CHECK_DEV(AiDev);
    AI_CHECK_CHN(AiChn);
    AI_CHECK_POINTER(pstChnParam);
    pthread_once(&g_stAiOnce, ai_init_once);
    pstChn = &g_stAi.astDev[AiDev].astChn[AiChn];
    pthread_mutex_lock(&pstChn->stLock);
    memset(pstChnParam, 0, sizeof(*pstChnParam));
    pstChnParam->u32UsrFrmDepth = pstChn->u32ParamUsrDepth != 0 ? pstChn->u32ParamUsrDepth : AIO_AI_USR_FRM_DEPTH;
    pstChnParam->u32QueueFrames =
        pstChn->u32ParamQueueFrames != 0 ? pstChn->u32ParamQueueFrames : pstChnParam->u32UsrFrmDepth;
    pstChnParam->eDropPolicy = pstChn->eDropPolicy;
    pstChnParam->u32MapCount = pstChn->u32MapCount;
    for (i = 0; i < pstChn->u32MapCount; i++)
        pstChnParam->as32ChannelMap[i] = pstChn->as32Map[i];
    pthread_mutex_unlock(&pstChn->stLock);

    return SYS_ERR_OK;
}

S32 AI_GetFd(AI_DEV AiDev, AI_CHN AiChn) {
    AiChnCtx *pstChn;
    S32 s32Fd;

    AI_CHECK_INIT();
    AI_CHECK_DEV(AiDev);
    AI_CHECK_CHN(AiChn);
    pthread_once(&g_stAiOnce, ai_init_once);
    pstChn = &g_stAi.astDev[AiDev].astChn[AiChn];
    pthread_mutex_lock(&pstChn->stLock);
    if (!pstChn->bEnabled) {
        pthread_mutex_unlock(&pstChn->stLock);
        AI_LOG_ERR("dev %d chn %d is not enabled", AiDev, AiChn);
        return SYS_ERR_NOT_INIT;
    }
    s32Fd = pstChn->s32DataFd;
    pthread_mutex_unlock(&pstChn->stLock);

    return s32Fd >= 0 ? s32Fd : SYS_ERR_NOT_INIT;
}

/* ======================== Volume / gain / mute / track ======================== */

S32 AI_SetVolume(AI_DEV AiDev, S32 s32VolumeDb) {
    AiDevCtx *pstDev;
    S32 ret;

    AI_CHECK_INIT();
    AI_CHECK_DEV(AiDev);
    if (s32VolumeDb < AIO_VOLUME_MIN_DB || s32VolumeDb > AIO_VOLUME_MAX_DB) {
        AI_LOG_ERR("volume %d dB out of range [%d, %d]", s32VolumeDb, AIO_VOLUME_MIN_DB, AIO_VOLUME_MAX_DB);
        return SYS_ERR_INVAL;
    }
    ret = ai_ctl_enter();
    if (ret != SYS_ERR_OK)
        return ret;
    pstDev = &g_stAi.astDev[AiDev];
    pthread_mutex_lock(&pstDev->stGainLock);
    pstDev->s32VolumeDb = s32VolumeDb;
    pthread_mutex_unlock(&pstDev->stGainLock);
    ai_dev_gain_target(pstDev, 0);

    AI_CTL_LEAVE(SYS_ERR_OK);
}

S32 AI_GetVolume(AI_DEV AiDev, S32 *ps32VolumeDb) {
    AI_CHECK_INIT();
    AI_CHECK_DEV(AiDev);
    AI_CHECK_POINTER(ps32VolumeDb);
    pthread_once(&g_stAiOnce, ai_init_once);
    pthread_mutex_lock(&g_stAi.astDev[AiDev].stGainLock);
    *ps32VolumeDb = g_stAi.astDev[AiDev].s32VolumeDb;
    pthread_mutex_unlock(&g_stAi.astDev[AiDev].stGainLock);

    return SYS_ERR_OK;
}

S32 AI_SetAnalogGain(AI_DEV AiDev, const AudioAnalogGainS *pstSetGain) {
    AiDevCtx *pstDev;
    S32 ret, s32AlRet;

    AI_CHECK_INIT();
    AI_CHECK_DEV(AiDev);
    AI_CHECK_POINTER(pstSetGain);
    ret = ai_ctl_enter();
    if (ret != SYS_ERR_OK)
        return ret;
    pstDev = &g_stAi.astDev[AiDev];
    if (g_stAi.pstOps->mixer_set_gain == NULL) {
        AI_LOG_ERR("dev %d: the capture card has no analog gain control", AiDev);
        AI_CTL_LEAVE(SYS_ERR_NOT_FOUND);
    }
    s32AlRet = g_stAi.pstOps->mixer_set_gain((S32)ai_dev_card(pstDev), AIO_AL_DIR_CAPTURE, pstSetGain);
    AI_CTL_LEAVE(ai_mixer_err(s32AlRet));
}

S32 AI_GetAnalogGain(AI_DEV AiDev, AudioAnalogGainS *pstGetGain) {
    AiDevCtx *pstDev;
    S32 ret, s32AlRet;

    AI_CHECK_INIT();
    AI_CHECK_DEV(AiDev);
    AI_CHECK_POINTER(pstGetGain);
    ret = ai_ctl_enter();
    if (ret != SYS_ERR_OK)
        return ret;
    pstDev = &g_stAi.astDev[AiDev];
    if (g_stAi.pstOps->mixer_get_gain == NULL) {
        AI_LOG_ERR("dev %d: the capture card has no analog gain control", AiDev);
        AI_CTL_LEAVE(SYS_ERR_NOT_FOUND);
    }
    s32AlRet = g_stAi.pstOps->mixer_get_gain((S32)ai_dev_card(pstDev), AIO_AL_DIR_CAPTURE, pstGetGain);
    AI_CTL_LEAVE(ai_mixer_err(s32AlRet));
}

S32 AI_SetMute(AI_DEV AiDev, BOOL bEnable, const AudioFadeS *pstFade) {
    AiDevCtx *pstDev;
    U32 u32Fade = 0;
    S32 ret;

    AI_CHECK_INIT();
    AI_CHECK_DEV(AiDev);
    ret = ai_ctl_enter();
    if (ret != SYS_ERR_OK)
        return ret;
    pstDev = &g_stAi.astDev[AiDev];
    pthread_mutex_lock(&pstDev->stGainLock);
    pstDev->bMute = bEnable ? MPP_TRUE : MPP_FALSE;
    if (pstFade != NULL) {
        pstDev->stFade = *pstFade;
        if (pstFade->bFade) {
            u32Fade = aio_fade_samples(bEnable ? pstFade->eFadeOutRate : pstFade->eFadeInRate);
        }
    } else {
        memset(&pstDev->stFade, 0, sizeof(pstDev->stFade));
    }
    pthread_mutex_unlock(&pstDev->stGainLock);
    ai_dev_gain_target(pstDev, u32Fade);

    AI_CTL_LEAVE(SYS_ERR_OK);
}

S32 AI_GetMute(AI_DEV AiDev, BOOL *pbEnable, AudioFadeS *pstFade) {
    AiDevCtx *pstDev;

    AI_CHECK_INIT();
    AI_CHECK_DEV(AiDev);
    AI_CHECK_POINTER(pbEnable);
    pthread_once(&g_stAiOnce, ai_init_once);
    pstDev = &g_stAi.astDev[AiDev];
    pthread_mutex_lock(&pstDev->stGainLock);
    *pbEnable = pstDev->bMute;
    if (pstFade != NULL)
        *pstFade = pstDev->stFade;
    pthread_mutex_unlock(&pstDev->stGainLock);

    return SYS_ERR_OK;
}

S32 AI_SetTrackMode(AI_DEV AiDev, AudioTrackMode eTrackMode) {
    AiDevCtx *pstDev;
    S32 c, ret;

    AI_CHECK_INIT();
    AI_CHECK_DEV(AiDev);
    if (eTrackMode < AUDIO_TRACK_NORMAL || eTrackMode >= AUDIO_TRACK_MAX) {
        AI_LOG_ERR("invalid track mode %d", (S32)eTrackMode);
        return SYS_ERR_INVAL;
    }
    ret = ai_ctl_enter();
    if (ret != SYS_ERR_OK)
        return ret;
    pstDev = &g_stAi.astDev[AiDev];
    if (eTrackMode != AUDIO_TRACK_NORMAL) {
        for (c = 0; c < AI_MAX_CHN_NUM; c++) {
            if (pstDev->astChn[c].bEnabled && pstDev->astChn[c].u32MapCount != 0) {
                AI_LOG_ERR("dev %d chn %d uses a channel map, track mode has to stay NORMAL", AiDev, c);
                AI_CTL_LEAVE(SYS_ERR_BUSY);
            }
        }
    }
    pthread_mutex_lock(&pstDev->stGainLock);
    pstDev->eTrackMode = eTrackMode;
    pthread_mutex_unlock(&pstDev->stGainLock);

    AI_CTL_LEAVE(SYS_ERR_OK);
}

S32 AI_GetTrackMode(AI_DEV AiDev, AudioTrackMode *peTrackMode) {
    AI_CHECK_INIT();
    AI_CHECK_DEV(AiDev);
    AI_CHECK_POINTER(peTrackMode);
    pthread_once(&g_stAiOnce, ai_init_once);
    pthread_mutex_lock(&g_stAi.astDev[AiDev].stGainLock);
    *peTrackMode = g_stAi.astDev[AiDev].eTrackMode;
    pthread_mutex_unlock(&g_stAi.astDev[AiDev].stGainLock);

    return SYS_ERR_OK;
}

/* ======================== VQE ======================== */

S32 AI_SetVqeAttr(AI_DEV AiDev, AI_CHN AiChn, AI_DEV AoDev, S32 AoChn, const AiVqeConfigS *pstVqeConfig) {
    AiChnCtx *pstChn;
    S32 ret;

    AI_CHECK_INIT();
    AI_CHECK_DEV(AiDev);
    AI_CHECK_CHN(AiChn);
    AI_CHECK_POINTER(pstVqeConfig);
    if (!aio_vqe_mask_supported(pstVqeConfig->u32OpenMask, MPP_TRUE)) {
        AI_LOG_ERR("dev %d chn %d: VQE mask 0x%x is not supported", AiDev, AiChn, pstVqeConfig->u32OpenMask);
        return SYS_ERR_INVAL;
    }
    {
        BOOL bAecMask = (pstVqeConfig->u32OpenMask & AIO_VQE_MASK_AEC) != 0;

        if (bAecMask) {
            if (AoDev < 0 || AoDev >= AIO_MAX_DEV_NUM || AoChn < 0 || AoChn >= AIO_MAX_CHN_NUM) {
                AI_LOG_ERR("dev %d chn %d: AEC needs a valid AO reference, got dev %d chn %d", AiDev, AiChn,
                    (S32)AoDev, AoChn);
                return SYS_ERR_INVAL;
            }
            if (!aio_ao_chn_enabled((S32)AoDev, AoChn)) {
                AI_LOG_ERR("dev %d chn %d: AEC reference AO dev %d chn %d is not enabled", AiDev, AiChn, (S32)AoDev,
                    AoChn);
                return SYS_ERR_NOT_INIT;
            }
        } else if (AoDev != AI_INVALID_DEV_ID || AoChn != AI_INVALID_CHN_ID) {
            AI_LOG_ERR("dev %d chn %d: an AO reference needs the AEC VQE mask", AiDev, AiChn);
            return SYS_ERR_INVAL;
        }
        ret = ai_ctl_enter();
        if (ret != SYS_ERR_OK)
            return ret;
        pstChn = &g_stAi.astDev[AiDev].astChn[AiChn];
        pthread_mutex_lock(&pstChn->stLock);
        if (pstChn->bEnabled) {
            pthread_mutex_unlock(&pstChn->stLock);
            AI_LOG_ERR("dev %d chn %d is enabled, call before AI_EnableChn", AiDev, AiChn);
            AI_CTL_LEAVE(SYS_ERR_INVAL);
        }
        pstChn->stVqeCfg = *pstVqeConfig;
        pstChn->bVqeCfg = MPP_TRUE;
        pstChn->bVqeAecCfg = bAecMask;
        pstChn->s32VqeAoDev = bAecMask ? (S32)AoDev : AI_INVALID_DEV_ID;
        pstChn->s32VqeAoChn = bAecMask ? AoChn : AI_INVALID_CHN_ID;
        pthread_mutex_unlock(&pstChn->stLock);
        AI_CTL_LEAVE(SYS_ERR_OK);
    }
}

S32 AI_GetVqeAttr(AI_DEV AiDev, AI_CHN AiChn, AiVqeConfigS *pstVqeConfig) {
    AiChnCtx *pstChn;

    AI_CHECK_INIT();
    AI_CHECK_DEV(AiDev);
    AI_CHECK_CHN(AiChn);
    AI_CHECK_POINTER(pstVqeConfig);
    pthread_once(&g_stAiOnce, ai_init_once);
    pstChn = &g_stAi.astDev[AiDev].astChn[AiChn];
    pthread_mutex_lock(&pstChn->stLock);
    memset(pstVqeConfig, 0, sizeof(*pstVqeConfig));
    if (pstChn->bVqeCfg)
        *pstVqeConfig = pstChn->stVqeCfg;
    pthread_mutex_unlock(&pstChn->stLock);

    return SYS_ERR_OK;
}

S32 AI_EnableVqe(AI_DEV AiDev, AI_CHN AiChn) {
    AiChnCtx *pstChn;
    U32 c;
    S32 ret;

    AI_CHECK_INIT();
    AI_CHECK_DEV(AiDev);
    AI_CHECK_CHN(AiChn);
    ret = ai_ctl_enter();
    if (ret != SYS_ERR_OK)
        return ret;
    pstChn = &g_stAi.astDev[AiDev].astChn[AiChn];
    pthread_mutex_lock(&pstChn->stLock);
    if (!pstChn->bEnabled || !pstChn->bVqeBuilt) {
        pthread_mutex_unlock(&pstChn->stLock);
        AI_LOG_ERR("dev %d chn %d: no VQE configuration or channel not enabled", AiDev, AiChn);
        AI_CTL_LEAVE(SYS_ERR_NOT_INIT);
    }
    for (c = 0; c < pstChn->u32Channels && c < AUDIO_MAX_PCM_CHANNELS; c++) {
        aio_vqe_reset(&pstChn->astVqe[c]);
        pstChn->astVqe[c].bEnabled = MPP_TRUE;
    }
    if (pstChn->bVqeRefBuilt)
        ai_ref_reset_vqe_rs(pstChn);
    pthread_mutex_unlock(&pstChn->stLock);

    AI_CTL_LEAVE(SYS_ERR_OK);
}

S32 AI_DisableVqe(AI_DEV AiDev, AI_CHN AiChn) {
    AiChnCtx *pstChn;
    U32 c;

    AI_CHECK_INIT();
    AI_CHECK_DEV(AiDev);
    AI_CHECK_CHN(AiChn);
    pthread_once(&g_stAiOnce, ai_init_once);
    pstChn = &g_stAi.astDev[AiDev].astChn[AiChn];
    pthread_mutex_lock(&pstChn->stLock);
    for (c = 0; c < AUDIO_MAX_PCM_CHANNELS; c++)
        pstChn->astVqe[c].bEnabled = MPP_FALSE;
    pthread_mutex_unlock(&pstChn->stLock);

    return SYS_ERR_OK;
}

/* ======================== Debug ======================== */

S32 AI_SaveFile(AI_DEV AiDev, AI_CHN AiChn, const AudioSaveFileInfoS *pstSaveFileInfo) {
    AiChnCtx *pstChn;
    char szPath[MAX_AUDIO_FILE_PATH_LEN + MAX_AUDIO_FILE_NAME_LEN + 2];
    S32 ret, c;

    AI_CHECK_INIT();
    AI_CHECK_DEV(AiDev);
    AI_CHECK_CHN(AiChn);
    AI_CHECK_POINTER(pstSaveFileInfo);
    ret = ai_ctl_enter();
    if (ret != SYS_ERR_OK)
        return ret;
    pstChn = &g_stAi.astDev[AiDev].astChn[AiChn];
    pthread_mutex_lock(&pstChn->stLock);
    if (!pstChn->bEnabled) {
        pthread_mutex_unlock(&pstChn->stLock);
        AI_LOG_ERR("dev %d chn %d is not enabled", AiDev, AiChn);
        AI_CTL_LEAVE(SYS_ERR_NOT_INIT);
    }
    if (!pstSaveFileInfo->bCfg) {
        if (pstChn->s32SaveFd >= 0) {
            close(pstChn->s32SaveFd);
            pstChn->s32SaveFd = -1;
        }
        pthread_mutex_unlock(&pstChn->stLock);
        AI_CTL_LEAVE(SYS_ERR_OK);
    }
    if (pstSaveFileInfo->szFilePath[0] == '\0' || pstSaveFileInfo->szFileName[0] == '\0') {
        pthread_mutex_unlock(&pstChn->stLock);
        AI_LOG_ERR("dev %d chn %d: save path or name is empty", AiDev, AiChn);
        AI_CTL_LEAVE(SYS_ERR_INVAL);
    }
    if (strnlen(pstSaveFileInfo->szFilePath, MAX_AUDIO_FILE_PATH_LEN) >= MAX_AUDIO_FILE_PATH_LEN ||
        strnlen(pstSaveFileInfo->szFileName, MAX_AUDIO_FILE_NAME_LEN) >= MAX_AUDIO_FILE_NAME_LEN) {
        pthread_mutex_unlock(&pstChn->stLock);
        AI_LOG_ERR("dev %d chn %d: save path is not terminated", AiDev, AiChn);
        AI_CTL_LEAVE(SYS_ERR_INVAL);
    }
    for (c = 0; c < AI_MAX_CHN_NUM; c++) {
        if (c != AiChn && g_stAi.astDev[AiDev].astChn[c].s32SaveFd >= 0) {
            pthread_mutex_unlock(&pstChn->stLock);
            AI_LOG_ERR("dev %d chn %d is already saving a file", AiDev, c);
            AI_CTL_LEAVE(SYS_ERR_BUSY);
        }
    }
    snprintf(szPath, sizeof(szPath), "%s/%s", pstSaveFileInfo->szFilePath, pstSaveFileInfo->szFileName);
    if (pstChn->s32SaveFd >= 0)
        close(pstChn->s32SaveFd);
    pstChn->s32SaveFd = open(szPath, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (pstChn->s32SaveFd < 0) {
        pthread_mutex_unlock(&pstChn->stLock);
        AI_LOG_ERR("dev %d chn %d: cannot open %s: %s", AiDev, AiChn, szPath, strerror(errno));
        AI_CTL_LEAVE(SYS_ERR_INVAL);
    }
    pstChn->u64SavedBytes = 0;
    pstChn->u32SaveLimit = pstSaveFileInfo->u32FileSize;
    pthread_mutex_unlock(&pstChn->stLock);

    AI_CTL_LEAVE(SYS_ERR_OK);
}

S32 AI_QueryFileStatus(AI_DEV AiDev, AI_CHN AiChn, AudioFileStatusS *pstFileStatus) {
    AiChnCtx *pstChn;

    AI_CHECK_INIT();
    AI_CHECK_DEV(AiDev);
    AI_CHECK_CHN(AiChn);
    AI_CHECK_POINTER(pstFileStatus);
    pthread_once(&g_stAiOnce, ai_init_once);
    pstChn = &g_stAi.astDev[AiDev].astChn[AiChn];
    pthread_mutex_lock(&pstChn->stLock);
    pstFileStatus->bSaving = pstChn->s32SaveFd >= 0 ? MPP_TRUE : MPP_FALSE;
    pthread_mutex_unlock(&pstChn->stLock);

    return SYS_ERR_OK;
}
