/*
 * Copyright (C) 2026 SpacemiT (Beijing) Technology Co. Ltd.
 * Use of this source code is governed by the MIT license
 * that can be found in the LICENSE file.
 *
 * Interface tests of the codec attachment (AI encoders, AO decoders) and the
 * AEC reference path on the scripted pcm backend: plugin registration,
 * built-in codecs end to end, stream queues, end of stream, error paths,
 * the shared AO -> AI reference ring and echo cancellation through VQE.
 */

#include <pthread.h>
#include <stdatomic.h>
#include <string.h>

#include "ai_api.h"
#include "ao_api.h"
#include "aio_codec.h"
#include "aio_fake_backend.h"
#include "aio_internal.h"
#include "aio_test.h"

#define RATE 16000U
#define PERIOD 320U
#define FRM_NUM 4U
#define PREFILL (FRM_NUM * PERIOD)

/* Field name of the points per frame in the device and encoder attributes. */
#define PF u32PtNumPerFrm

static AioDevAttrS make_attr(U32 u32Rate, U32 u32Channels, U32 u32Points, U32 u32FrmNum) {
    AioDevAttrS stAttr;

    memset(&stAttr, 0, sizeof(stAttr));
    stAttr.eSampleRate = (AudioSampleRate)u32Rate;
    stAttr.eBitWidth = AUDIO_BIT_WIDTH_16;
    stAttr.eSoundMode = u32Channels == 1 ? AUDIO_SOUND_MODE_MONO : AUDIO_SOUND_MODE_STEREO;
    stAttr.u32FrmNum = u32FrmNum;
    stAttr.PF = u32Points;
    stAttr.u32ChnCnt = u32Channels;
    stAttr.ePcmFormat = AUDIO_PCM_S16_LE;

    return stAttr;
}

static AudioFrameS make_frame(U8 *pu8Data, U32 u32Rate, U32 u32Channels, U32 u32Points) {
    AudioFrameS stFrame;

    memset(&stFrame, 0, sizeof(stFrame));
    stFrame.eBitWidth = AUDIO_BIT_WIDTH_16;
    stFrame.eSoundMode = u32Channels == 1 ? AUDIO_SOUND_MODE_MONO : AUDIO_SOUND_MODE_STEREO;
    stFrame.eSampleRate = (AudioSampleRate)u32Rate;
    stFrame.s32Channels = (S32)u32Channels;
    stFrame.pu8Data = pu8Data;
    stFrame.u32Len = u32Points * u32Channels * 2;

    return stFrame;
}

static S32 ai_up(U32 u32Rate, U32 u32Channels, U32 u32Points, U32 u32FrmNum) {
    AioDevAttrS stAttr = make_attr(u32Rate, u32Channels, u32Points, u32FrmNum);
    S32 ret;

    fake_reset();
    ret = AI_Init();
    if (ret != SYS_ERR_OK)
        return ret;
    ret = AI_SetDevAttr(0, &stAttr);
    if (ret != SYS_ERR_OK)
        return ret;

    return AI_EnableDev(0);
}

static void ai_down(void) {
    REQUIRE_EQ(AI_DisableDev(0), SYS_ERR_OK);
    REQUIRE_EQ(AI_DeInit(), SYS_ERR_OK);
}

static S32 ao_up(U32 u32Rate, U32 u32Channels, U32 u32Points, U32 u32FrmNum) {
    AioDevAttrS stAttr = make_attr(u32Rate, u32Channels, u32Points, u32FrmNum);
    S32 ret;

    fake_reset();
    ret = AO_Init();
    if (ret != SYS_ERR_OK)
        return ret;
    ret = AO_SetDevAttr(0, &stAttr);
    if (ret != SYS_ERR_OK)
        return ret;

    return AO_EnableDev(0);
}

static void ao_down(void) {
    REQUIRE_EQ(AO_DisableDev(0), SYS_ERR_OK);
    REQUIRE_EQ(AO_DeInit(), SYS_ERR_OK);
}

static int16_t frame_s16(const AudioFrameS *pstFrame, U32 u32Point, U32 u32Ch) {
    int16_t s16;

    memcpy(&s16, pstFrame->pu8Data + ((size_t)u32Point * pstFrame->s32Channels + u32Ch) * 2, 2);

    return s16;
}

static int16_t played_s16(U64 u64Frame, U32 u32Ch, U32 u32Channels) {
    int16_t s16;

    memcpy(&s16, fake_playback_data() + (u64Frame * u32Channels + u32Ch) * 2, 2);

    return s16;
}

/* The default fake source as the 16-bit sample it encodes to. */
static int16_t ramp_s16(U64 u64Sample, U32 u32Ch) {
    return (int16_t)(u64Sample + 1000ULL * u32Ch);
}

static S32 send_stream_frame(const U8 *pu8Data, U32 u32Len, U64 u64PtsMs, BOOL bBlock) {
    AudioStreamS stStream;

    memset(&stStream, 0, sizeof(stStream));
    stStream.pu8Data = (U8 *)pu8Data;
    stStream.u32Len = u32Len;
    stStream.u64PTS = u64PtsMs;

    return AO_SendStream(0, 0, &stStream, bBlock);
}

/* ======================== Test encoder plugin ======================== */

typedef struct _TestEncCfg {
    S32 s32FailAt; /* frame index whose encode fails, -1 none */
    BOOL bSilentFirst; /* frame 0 produces no output */
} TestEncCfg;

typedef struct _TestEnc {
    S32 s32FailAt;
    BOOL bSilentFirst;
    U32 u32Frame;
} TestEnc;

static U32 g_u32EncOpens, g_u32EncCloses, g_u32EncCalls;

static S32 test_enc_open(VOID *pAttr, VOID **ppEnc) {
    const TestEncCfg *pCfg = (const TestEncCfg *)pAttr;
    TestEnc *pstEnc = (TestEnc *)calloc(1, sizeof(TestEnc));

    if (pstEnc == NULL)
        return SYS_ERR_NOMEM;
    pstEnc->s32FailAt = pCfg != NULL ? pCfg->s32FailAt : -1;
    pstEnc->bSilentFirst = pCfg != NULL ? pCfg->bSilentFirst : MPP_FALSE;
    *ppEnc = pstEnc;
    g_u32EncOpens++;

    return SYS_ERR_OK;
}

static S32 test_enc_encode(VOID *pEnc, AudioFrameS *pstFrame, U8 *pu8Out, U32 *pu32OutLen) {
    TestEnc *pstEnc = (TestEnc *)pEnc;
    U16 u16First;

    g_u32EncCalls++;
    if (pstEnc->s32FailAt >= 0 && (S32)pstEnc->u32Frame == pstEnc->s32FailAt) {
        pstEnc->u32Frame++;
        return SYS_ERR_INVAL;
    }
    if (pstEnc->bSilentFirst && pstEnc->u32Frame == 0) {
        pstEnc->u32Frame++;
        *pu32OutLen = 0;
        return SYS_ERR_OK;
    }
    memcpy(&u16First, pstFrame->pu8Data, 2);
    /* [frame, frame, first sample, first sample, inlen, inlen] */
    pu8Out[0] = (U8)(pstEnc->u32Frame & 0xFF);
    pu8Out[1] = (U8)(pstEnc->u32Frame >> 8);
    pu8Out[2] = (U8)(u16First & 0xFF);
    pu8Out[3] = (U8)(u16First >> 8);
    pu8Out[4] = (U8)(pstFrame->u32Len & 0xFF);
    pu8Out[5] = (U8)(pstFrame->u32Len >> 8);
    *pu32OutLen = 6;
    pstEnc->u32Frame++;

    return SYS_ERR_OK;
}

static S32 test_enc_close(VOID *pEnc) {
    free(pEnc);
    g_u32EncCloses++;

    return SYS_ERR_OK;
}

static const AiEncoderS g_stTestEncoder = {
    .eCodecType = AUDIO_CODEC_AAC,
    .u32MaxFrmLen = 16,
    .szName = "testenc",
    .pfnOpenEncoder = test_enc_open,
    .pfnEncodeFrm = test_enc_encode,
    .pfnCloseEncoder = test_enc_close,
};

typedef struct _StreamArg {
    pthread_t stThread;
    atomic_int iTid;
    S32 s32Ret;
    AudioStreamS stStream;
} StreamArg;

static void *get_stream_thread(void *pArg) {
    StreamArg *pstArg = (StreamArg *)pArg;

    atomic_store(&pstArg->iTid, test_gettid());
    pstArg->s32Ret = AI_GetStream(0, 0, &pstArg->stStream, AIO_BLOCK_INFINITE);

    return NULL;
}

/* ======================== AI encoder ======================== */

static void test_ai_encoder_register(void) {
    AiEncChnAttrS stAttr;
    AiEncoderS stEnc = g_stTestEncoder;
    TestEncCfg stCfg = {-1, MPP_FALSE};
    S32 s32Handle = 0, ret;

    REQUIRE_EQ(ai_up(RATE, 1, PERIOD, FRM_NUM), SYS_ERR_OK);
    REQUIRE_EQ(AI_EnableChn(0, 0), SYS_ERR_OK);

    /* Bad plugin tables are refused. */
    REQUIRE_EQ(AI_RegisterEncoder(NULL, &stEnc), SYS_ERR_INVAL);
    REQUIRE_EQ(AI_RegisterEncoder(&s32Handle, NULL), SYS_ERR_INVAL);
    {
        AiEncoderS stBad;

        memset(&stBad, 0, sizeof(stBad));
        stBad.eCodecType = AUDIO_CODEC_AAC;
        REQUIRE_EQ(AI_RegisterEncoder(&s32Handle, &stBad), SYS_ERR_INVAL);
        stBad = g_stTestEncoder;
        stBad.eCodecType = AUDIO_CODEC_G711A; /* built in */
        REQUIRE_EQ(AI_RegisterEncoder(&s32Handle, &stBad), SYS_ERR_INVAL);
        stBad = g_stTestEncoder;
        stBad.u32MaxFrmLen = 0;
        REQUIRE_EQ(AI_RegisterEncoder(&s32Handle, &stBad), SYS_ERR_INVAL);
        stBad = g_stTestEncoder;
        stBad.u32MaxFrmLen = MAX_AUDIO_STREAM_LEN + 1;
        REQUIRE_EQ(AI_RegisterEncoder(&s32Handle, &stBad), SYS_ERR_INVAL);
        stBad = g_stTestEncoder;
        stBad.pfnEncodeFrm = NULL;
        REQUIRE_EQ(AI_RegisterEncoder(&s32Handle, &stBad), SYS_ERR_INVAL);
    }
    REQUIRE_EQ(AI_UnRegisterEncoder(12345), SYS_ERR_NOT_FOUND);

    /* A valid one registers once. */
    g_u32EncOpens = g_u32EncCloses = g_u32EncCalls = 0;
    REQUIRE_EQ(AI_RegisterEncoder(&s32Handle, &stEnc), SYS_ERR_OK);
    REQUIRE(s32Handle > 0);
    REQUIRE_EQ(AI_RegisterEncoder(&s32Handle, &stEnc), SYS_ERR_EXIST);

    /* Attach it to the enabled channel. */
    memset(&stAttr, 0, sizeof(stAttr));
    stAttr.eCodecType = AUDIO_CODEC_AAC;
    stAttr.PF = PERIOD + 1; /* does not match the device */
    stAttr.pValue = &stCfg;
    REQUIRE_EQ(AI_EnableEncChn(0, 0, &stAttr), SYS_ERR_INVAL);
    stAttr.PF = PERIOD;
    REQUIRE_EQ(AI_EnableEncChn(0, 0, &stAttr), SYS_ERR_OK);
    REQUIRE_EQ(g_u32EncOpens, 1);
    REQUIRE_EQ(AI_EnableEncChn(0, 0, &stAttr), SYS_ERR_BUSY);
    /* While attached the plugin cannot go and the channel cannot be disabled. */
    REQUIRE_EQ(AI_UnRegisterEncoder(s32Handle), SYS_ERR_BUSY);
    REQUIRE_EQ(AI_DisableChn(0, 0), SYS_ERR_BUSY);

    /* Frames come out encoded, PCM keeps working alongside. */
    REQUIRE(fake_capture_advance(1));
    {
        AudioFrameS stFrame;
        AudioStreamS stStream;

        REQUIRE_EQ(AI_GetFrame(0, 0, &stFrame, NULL, AIO_NO_BLOCK), SYS_ERR_OK);
        REQUIRE_EQ(AI_GetStream(0, 0, &stStream, AIO_NO_BLOCK), SYS_ERR_OK);
        REQUIRE_EQ(stStream.u32Len, 6);
        REQUIRE_EQ(stStream.u32Seq, 0);
        REQUIRE_EQ(stStream.u64PTS, stFrame.u64PTS);
        REQUIRE_EQ(stStream.pu8Data[0], 0); /* frame 0 */
        REQUIRE_EQ(stStream.pu8Data[2] | (stStream.pu8Data[3] << 8), (int16_t)ramp_s16(0, 0));
        REQUIRE_EQ(stStream.pu8Data[4] | (stStream.pu8Data[5] << 8), PERIOD * 2);
        REQUIRE_EQ(AI_ReleaseStream(0, 0, &stStream), SYS_ERR_OK);
        REQUIRE_EQ(AI_ReleaseFrame(0, 0, &stFrame, NULL), SYS_ERR_OK);
    }

    /* A frame the plugin does not encode produces no stream frame. */
    REQUIRE_EQ(AI_DisableEncChn(0, 0), SYS_ERR_OK);
    REQUIRE_EQ(g_u32EncCloses, 1);
    stCfg.s32FailAt = -1;
    stCfg.bSilentFirst = MPP_TRUE;
    REQUIRE_EQ(AI_EnableEncChn(0, 0, &stAttr), SYS_ERR_OK);
    REQUIRE(fake_capture_advance(2));
    {
        AudioStreamS stStream;

        REQUIRE_EQ(AI_GetStream(0, 0, &stStream, AIO_NO_BLOCK), SYS_ERR_OK);
        REQUIRE_EQ(stStream.u32Seq, 0); /* stream numbering counts produced frames */
        REQUIRE_EQ(stStream.pu8Data[0], 1); /* plugin frame 1: frame 0 was silent */
        REQUIRE_EQ(AI_ReleaseStream(0, 0, &stStream), SYS_ERR_OK);
    }

    /* A failing plugin is reported as an event; the other frames continue. */
    REQUIRE_EQ(AI_DisableEncChn(0, 0), SYS_ERR_OK);
    stCfg.bSilentFirst = MPP_FALSE;
    stCfg.s32FailAt = 0;
    REQUIRE_EQ(AI_EnableEncChn(0, 0, &stAttr), SYS_ERR_OK);
    REQUIRE(fake_capture_advance(2));
    {
        AudioStreamS stStream;
        AudioEventS stEvent;

        REQUIRE_EQ(AI_GetStream(0, 0, &stStream, AIO_NO_BLOCK), SYS_ERR_OK);
        REQUIRE_EQ(stStream.u32Seq, 0); /* stream numbering is per encoder */
        REQUIRE_EQ(AI_ReleaseStream(0, 0, &stStream), SYS_ERR_OK);
        REQUIRE_EQ(AI_GetEvent(0, &stEvent, AIO_NO_BLOCK), SYS_ERR_OK);
        REQUIRE_EQ(stEvent.eType, AUDIO_EVENT_ERROR);
        REQUIRE_EQ(stEvent.s32ChnId, 0);
        REQUIRE_EQ(stEvent.s32Reason, AI_ERR_ENCODER);
    }

    /* Disabling the device detaches the encoder implicitly. */
    REQUIRE_EQ(AI_DisableDev(0), SYS_ERR_OK);
    REQUIRE_EQ(g_u32EncCloses, 3);
    REQUIRE_EQ(AI_DeInit(), SYS_ERR_OK);
    /* The registry is empty after DeInit. */
    REQUIRE_EQ(AI_UnRegisterEncoder(s32Handle), SYS_ERR_NOT_FOUND);
}

static void test_ai_encoder_builtin(void) {
    AiEncChnAttrS stAttr;
    AudioFrameS stFrame;
    AudioStreamS stStream;
    StreamArg stArg;
    U32 i;

    REQUIRE_EQ(ai_up(RATE, 1, PERIOD, FRM_NUM), SYS_ERR_OK);
    REQUIRE_EQ(AI_EnableChn(0, 0), SYS_ERR_OK);
    memset(&stAttr, 0, sizeof(stAttr));
    stAttr.eCodecType = AUDIO_CODEC_G711A;
    stAttr.PF = PERIOD;
    REQUIRE_EQ(AI_EnableEncChn(0, 0, &stAttr), SYS_ERR_OK);
    REQUIRE_EQ(AI_EnableEncChn(0, 0, &stAttr), SYS_ERR_BUSY);

    REQUIRE(fake_capture_advance(1));
    REQUIRE_EQ(AI_GetFrame(0, 0, &stFrame, NULL, AIO_NO_BLOCK), SYS_ERR_OK);
    REQUIRE_EQ(AI_GetStream(0, 0, &stStream, AIO_NO_BLOCK), SYS_ERR_OK);
    REQUIRE_EQ(stStream.u32Len, PERIOD);
    REQUIRE_EQ(stStream.u32Seq, 0);
    REQUIRE_EQ(stStream.u64PTS, stFrame.u64PTS);
    for (i = 0; i < PERIOD; i++)
        REQUIRE_EQ(stStream.pu8Data[i], aio_g711_alaw_encode(ramp_s16(i, 0)));
    REQUIRE_EQ(AI_ReleaseStream(0, 0, &stStream), SYS_ERR_OK);
    REQUIRE_EQ(AI_ReleaseFrame(0, 0, &stFrame, NULL), SYS_ERR_OK);

    /* Nothing queued: non-blocking empty, timed out, blocking waits for data. */
    REQUIRE_EQ(AI_GetStream(0, 0, &stStream, AIO_NO_BLOCK), AI_ERR_BUF_EMPTY);
    REQUIRE_EQ(AI_GetStream(0, 0, &stStream, 10), SYS_ERR_TIMEOUT);

    /* Releasing something that is not on loan is refused. */
    REQUIRE_EQ(AI_GetStream(0, 0, &stStream, 10), SYS_ERR_TIMEOUT);
    stStream.u32SlotId = 0;
    stStream.u32Seq = 99;
    stStream.pu8Data = NULL;
    REQUIRE_EQ(AI_ReleaseStream(0, 0, &stStream), SYS_ERR_INVAL);

    stArg.s32Ret = 12345;
    atomic_store(&stArg.iTid, 0);
    REQUIRE(pthread_create(&stArg.stThread, NULL, get_stream_thread, &stArg) == 0);
    REQUIRE(test_wait_blocked(&stArg.iTid));
    REQUIRE(fake_capture_advance(1));
    pthread_join(stArg.stThread, NULL);
    REQUIRE_EQ(stArg.s32Ret, SYS_ERR_OK);
    REQUIRE_EQ(stArg.stStream.u32Seq, 1);
    REQUIRE_EQ(AI_ReleaseStream(0, 0, &stArg.stStream), SYS_ERR_OK);

    /* Disabling the encoder wakes a blocked reader. */
    atomic_store(&stArg.iTid, 0);
    REQUIRE(pthread_create(&stArg.stThread, NULL, get_stream_thread, &stArg) == 0);
    REQUIRE(test_wait_blocked(&stArg.iTid));
    REQUIRE_EQ(AI_DisableEncChn(0, 0), SYS_ERR_OK);
    pthread_join(stArg.stThread, NULL);
    REQUIRE_EQ(stArg.s32Ret, AI_ERR_ABORTED);

    REQUIRE_EQ(AI_GetStream(0, 0, &stStream, AIO_NO_BLOCK), SYS_ERR_NOT_INIT);
    REQUIRE_EQ(AI_DisableEncChn(0, 0), SYS_ERR_INVAL);
    REQUIRE_EQ(AI_DisableChn(0, 0), SYS_ERR_OK);

    /* Attaching again on a new channel generation starts at seq 0. A stale
     * descriptor of the previous attachment cannot release the new frame. */
    REQUIRE_EQ(AI_EnableChn(0, 0), SYS_ERR_OK);
    REQUIRE_EQ(AI_EnableEncChn(0, 0, &stAttr), SYS_ERR_OK);
    REQUIRE(fake_capture_advance(1));
    REQUIRE_EQ(AI_GetStream(0, 0, &stStream, AIO_NO_BLOCK), SYS_ERR_OK);
    REQUIRE_EQ(stStream.u32Seq, 0);
    {
        AudioStreamS stOld = stStream, stNew;

        REQUIRE_EQ(AI_ReleaseStream(0, 0, &stOld), SYS_ERR_OK);
        REQUIRE_EQ(AI_DisableEncChn(0, 0), SYS_ERR_OK);
        REQUIRE_EQ(AI_EnableEncChn(0, 0, &stAttr), SYS_ERR_OK);
        REQUIRE(fake_capture_advance(1));
        REQUIRE_EQ(AI_GetStream(0, 0, &stNew, AIO_NO_BLOCK), SYS_ERR_OK);
        REQUIRE_EQ(stNew.u32Seq, 0);
        REQUIRE_EQ(AI_ReleaseStream(0, 0, &stOld), SYS_ERR_INVAL);
        REQUIRE_EQ(AI_ReleaseStream(0, 0, &stNew), SYS_ERR_OK);
    }
    REQUIRE_EQ(AI_DisableEncChn(0, 0), SYS_ERR_OK);
    REQUIRE_EQ(AI_DisableChn(0, 0), SYS_ERR_OK);

    /* A resampled channel hands its output frames to the encoder while the
     * attribute points still follow the device. */
    {
        AiEncChnAttrS stResAttr;
        AudioStreamS stRes;
        S32 s32Get = AI_ERR_BUF_EMPTY;
        U32 k;

        REQUIRE_EQ(AI_EnableReSmp(0, 0, AUDIO_SAMPLE_RATE_8000), SYS_ERR_OK);
        REQUIRE_EQ(AI_EnableChn(0, 0), SYS_ERR_OK);
        memset(&stResAttr, 0, sizeof(stResAttr));
        stResAttr.eCodecType = AUDIO_CODEC_G711A;
        stResAttr.PF = PERIOD;
        REQUIRE_EQ(AI_EnableEncChn(0, 0, &stResAttr), SYS_ERR_OK);
        for (k = 0; k < 6 && s32Get != SYS_ERR_OK; k++) {
            REQUIRE(fake_capture_advance(1));
            s32Get = AI_GetStream(0, 0, &stRes, AIO_NO_BLOCK);
            if (s32Get != SYS_ERR_OK)
                REQUIRE_EQ(s32Get, AI_ERR_BUF_EMPTY);
        }
        REQUIRE_EQ(s32Get, SYS_ERR_OK);
        REQUIRE_EQ(stRes.u32Len, PERIOD / 2);
        REQUIRE_EQ(AI_ReleaseStream(0, 0, &stRes), SYS_ERR_OK);
        REQUIRE_EQ(AI_DisableEncChn(0, 0), SYS_ERR_OK);
        REQUIRE_EQ(AI_DisableChn(0, 0), SYS_ERR_OK);
        REQUIRE_EQ(AI_DisableReSmp(0, 0), SYS_ERR_OK);
    }
    ai_down();
}

static void encoder_check(U32 u32Rate, U32 u32Channels, U32 u32Points, AudioCodecType eCodec,
    const VOID *pValue, U32 u32Option) {
    AiEncChnAttrS stAttr;
    AudioFrameS stFrame;
    AudioStreamS stStream;
    AioCodec stEnc, stDec;
    U8 au8Exp[MAX_AUDIO_STREAM_LEN];
    U32 u32ExpLen, i;
    BOOL bFramed = eCodec == AUDIO_CODEC_ADPCM && u32Option != ADPCM_TYPE_ORG_DVI4;

    REQUIRE_EQ(ai_up(u32Rate, u32Channels, u32Points, FRM_NUM), SYS_ERR_OK);
    REQUIRE_EQ(AI_EnableChn(0, 0), SYS_ERR_OK);
    memset(&stAttr, 0, sizeof(stAttr));
    stAttr.eCodecType = eCodec;
    stAttr.PF = u32Points;
    stAttr.pValue = (VOID *)pValue;
    REQUIRE_EQ(AI_EnableEncChn(0, 0, &stAttr), SYS_ERR_OK);
    REQUIRE(fake_capture_advance(1));
    REQUIRE_EQ(AI_GetFrame(0, 0, &stFrame, NULL, AIO_NO_BLOCK), SYS_ERR_OK);
    REQUIRE_EQ(AI_GetStream(0, 0, &stStream, AIO_NO_BLOCK), SYS_ERR_OK);
    REQUIRE_EQ(AI_ReleaseFrame(0, 0, &stFrame, NULL), SYS_ERR_OK);

    /* The stream frame is the codec's encoding of the PCM frame. */
    REQUIRE_EQ(aio_codec_enc_open(&stEnc, eCodec, u32Option, u32Points), SYS_ERR_OK);
    u32ExpLen = aio_codec_enc_bytes(&stEnc);
    REQUIRE_EQ(stStream.u32Len, u32ExpLen);
    REQUIRE_EQ(aio_codec_encode(&stEnc, (const S16 *)stFrame.pu8Data, au8Exp), u32ExpLen);
    REQUIRE_EQ(memcmp(stStream.pu8Data, au8Exp, u32ExpLen), 0);
    (VOID)stDec;
    (VOID)i;
    (VOID)bFramed;
    REQUIRE_EQ(AI_ReleaseStream(0, 0, &stStream), SYS_ERR_OK);
    REQUIRE_EQ(AI_DisableEncChn(0, 0), SYS_ERR_OK);
    REQUIRE_EQ(AI_DisableChn(0, 0), SYS_ERR_OK);
    ai_down();
}

static void test_ai_encoder_codecs(void) {
    AiEncAttrG726S stG726;
    AiEncAttrAdpcmS stAdpcm;

    encoder_check(RATE, 1, PERIOD, AUDIO_CODEC_G711A, NULL, AIO_CODEC_OPT_DEFAULT);
    encoder_check(RATE, 1, PERIOD, AUDIO_CODEC_G711U, NULL, AIO_CODEC_OPT_DEFAULT);
    encoder_check(RATE, 1, PERIOD, AUDIO_CODEC_LPCM, NULL, AIO_CODEC_OPT_DEFAULT);
    stG726.eG726Bps = G726_16K;
    encoder_check(RATE, 1, PERIOD, AUDIO_CODEC_G726, &stG726, G726_16K);
    stG726.eG726Bps = G726_24K;
    encoder_check(RATE, 1, PERIOD, AUDIO_CODEC_G726, &stG726, G726_24K);
    stG726.eG726Bps = G726_32K;
    encoder_check(RATE, 1, PERIOD, AUDIO_CODEC_G726, &stG726, G726_32K);
    stG726.eG726Bps = G726_40K;
    encoder_check(RATE, 1, PERIOD, AUDIO_CODEC_G726, &stG726, G726_40K);
    stAdpcm.eAdpcmType = ADPCM_TYPE_DVI4;
    encoder_check(RATE, 1, PERIOD, AUDIO_CODEC_ADPCM, &stAdpcm, ADPCM_TYPE_DVI4);
    stAdpcm.eAdpcmType = ADPCM_TYPE_ORG_DVI4;
    encoder_check(RATE, 1, PERIOD, AUDIO_CODEC_ADPCM, &stAdpcm, ADPCM_TYPE_ORG_DVI4);
    stAdpcm.eAdpcmType = ADPCM_TYPE_IMA;
    encoder_check(RATE, 1, 321, AUDIO_CODEC_ADPCM, &stAdpcm, ADPCM_TYPE_IMA);

    /* Built-in codecs are mono; stereo is refused, a one-channel map is not. */
    {
        AiEncChnAttrS stAttr;
        AiChnParamS stParam;
        AudioStreamS stStream;

        REQUIRE_EQ(ai_up(RATE, 2, PERIOD, FRM_NUM), SYS_ERR_OK);
        REQUIRE_EQ(AI_EnableChn(0, 0), SYS_ERR_OK);
        memset(&stAttr, 0, sizeof(stAttr));
        stAttr.eCodecType = AUDIO_CODEC_G711A;
        stAttr.PF = PERIOD;
        REQUIRE_EQ(AI_EnableEncChn(0, 0, &stAttr), SYS_ERR_INVAL);
        REQUIRE_EQ(AI_DisableChn(0, 0), SYS_ERR_OK);
        memset(&stParam, 0, sizeof(stParam));
        stParam.u32MapCount = 1;
        stParam.as32ChannelMap[0] = 0;
        REQUIRE_EQ(AI_SetChnParam(0, 0, &stParam), SYS_ERR_OK);
        REQUIRE_EQ(AI_EnableChn(0, 0), SYS_ERR_OK);
        REQUIRE_EQ(AI_EnableEncChn(0, 0, &stAttr), SYS_ERR_OK);
        REQUIRE(fake_capture_advance(1));
        REQUIRE_EQ(AI_GetStream(0, 0, &stStream, AIO_NO_BLOCK), SYS_ERR_OK);
        REQUIRE_EQ(stStream.u32Len, PERIOD);
        REQUIRE_EQ(stStream.pu8Data[1], aio_g711_alaw_encode(ramp_s16(1, 0)));
        REQUIRE_EQ(AI_ReleaseStream(0, 0, &stStream), SYS_ERR_OK);
        REQUIRE_EQ(AI_DisableEncChn(0, 0), SYS_ERR_OK);
        REQUIRE_EQ(AI_DisableChn(0, 0), SYS_ERR_OK);
        ai_down();
    }
    /* An unknown codec type or a bad option. */
    {
        AiEncChnAttrS stAttr;
        AiEncAttrG726S stBad;

        REQUIRE_EQ(ai_up(RATE, 1, PERIOD, FRM_NUM), SYS_ERR_OK);
        REQUIRE_EQ(AI_EnableChn(0, 0), SYS_ERR_OK);
        memset(&stAttr, 0, sizeof(stAttr));
        stAttr.eCodecType = AUDIO_CODEC_MAX;
        stAttr.PF = PERIOD;
        REQUIRE_EQ(AI_EnableEncChn(0, 0, &stAttr), SYS_ERR_INVAL);
        stAttr.eCodecType = AUDIO_CODEC_MP3;
        REQUIRE_EQ(AI_EnableEncChn(0, 0, &stAttr), SYS_ERR_NOT_FOUND);
        stAttr.eCodecType = AUDIO_CODEC_G726;
        stBad.eG726Bps = G726_BPS_MAX;
        stAttr.pValue = &stBad;
        REQUIRE_EQ(AI_EnableEncChn(0, 0, &stAttr), SYS_ERR_INVAL);
        REQUIRE_EQ(AI_DisableChn(0, 0), SYS_ERR_OK);
        ai_down();
    }
}

static void test_ai_encoder_queue(void) {
    AiEncChnAttrS stAttr;
    AiChnParamS stParam;
    AiChnStateS stStat;
    AudioStreamS stStream;
    AudioFrameS stFrame;
    U32 i;

    /* Default policy: drop oldest from both the PCM queue and the stream queue. */
    REQUIRE_EQ(ai_up(RATE, 1, PERIOD, FRM_NUM), SYS_ERR_OK);
    REQUIRE_EQ(AI_EnableChn(0, 0), SYS_ERR_OK);
    memset(&stAttr, 0, sizeof(stAttr));
    stAttr.eCodecType = AUDIO_CODEC_G711A;
    stAttr.PF = PERIOD;
    REQUIRE_EQ(AI_EnableEncChn(0, 0, &stAttr), SYS_ERR_OK);
    REQUIRE(fake_capture_advance(5));
    REQUIRE_EQ(AI_QueryChnStat(0, 0, &stStat), SYS_ERR_OK);
    REQUIRE_EQ(stStat.u64DroppedFrames, 1);
    for (i = 1; i <= 4; i++) {
        REQUIRE_EQ(AI_GetStream(0, 0, &stStream, AIO_NO_BLOCK), SYS_ERR_OK);
        REQUIRE_EQ(stStream.u32Seq, i);
        REQUIRE_EQ(stStream.pu8Data[0], aio_g711_alaw_encode(ramp_s16(i * PERIOD, 0)));
        REQUIRE_EQ(AI_ReleaseStream(0, 0, &stStream), SYS_ERR_OK);
    }
    REQUIRE_EQ(AI_GetStream(0, 0, &stStream, AIO_NO_BLOCK), AI_ERR_BUF_EMPTY);
    REQUIRE_EQ(AI_GetFrame(0, 0, &stFrame, NULL, AIO_NO_BLOCK), SYS_ERR_OK);
    REQUIRE_EQ(stFrame.u32Seq, 1);
    REQUIRE_EQ(AI_ReleaseFrame(0, 0, &stFrame, NULL), SYS_ERR_OK);
    REQUIRE_EQ(AI_DisableEncChn(0, 0), SYS_ERR_OK);
    REQUIRE_EQ(AI_DisableChn(0, 0), SYS_ERR_OK);
    ai_down();

    /* Drop newest on the PCM queue, with room for the stream frames: the
     * frame dropped from the PCM queue is still encoded. */
    REQUIRE_EQ(ai_up(RATE, 1, PERIOD, FRM_NUM), SYS_ERR_OK);
    memset(&stParam, 0, sizeof(stParam));
    stParam.eDropPolicy = AUDIO_DROP_NEWEST;
    REQUIRE_EQ(AI_SetChnParam(0, 0, &stParam), SYS_ERR_OK);
    REQUIRE_EQ(AI_EnableChn(0, 0), SYS_ERR_OK);
    memset(&stAttr, 0, sizeof(stAttr));
    stAttr.eCodecType = AUDIO_CODEC_G711A;
    stAttr.PF = PERIOD;
    stAttr.u32BufSize = 8 * PERIOD;
    REQUIRE_EQ(AI_EnableEncChn(0, 0, &stAttr), SYS_ERR_OK);
    REQUIRE(fake_capture_advance(5));
    REQUIRE_EQ(AI_QueryChnStat(0, 0, &stStat), SYS_ERR_OK);
    REQUIRE_EQ(stStat.u64DroppedFrames, 1);
    for (i = 0; i < 5; i++) {
        REQUIRE_EQ(AI_GetStream(0, 0, &stStream, AIO_NO_BLOCK), SYS_ERR_OK);
        REQUIRE_EQ(stStream.u32Seq, i);
        REQUIRE_EQ(stStream.pu8Data[0], aio_g711_alaw_encode(ramp_s16(i * PERIOD, 0)));
        REQUIRE_EQ(AI_ReleaseStream(0, 0, &stStream), SYS_ERR_OK);
    }
    REQUIRE_EQ(AI_GetFrame(0, 0, &stFrame, NULL, AIO_NO_BLOCK), SYS_ERR_OK);
    REQUIRE_EQ(stFrame.u32Seq, 0);
    REQUIRE_EQ(AI_ReleaseFrame(0, 0, &stFrame, NULL), SYS_ERR_OK);
    REQUIRE_EQ(AI_DisableEncChn(0, 0), SYS_ERR_OK);
    REQUIRE_EQ(AI_DisableChn(0, 0), SYS_ERR_OK);
    ai_down();

    /* The stream buffer size sets the stream queue depth. */
    REQUIRE_EQ(ai_up(RATE, 1, PERIOD, FRM_NUM), SYS_ERR_OK);
    REQUIRE_EQ(AI_EnableChn(0, 0), SYS_ERR_OK);
    memset(&stAttr, 0, sizeof(stAttr));
    stAttr.eCodecType = AUDIO_CODEC_G711A;
    stAttr.PF = PERIOD;
    stAttr.u32BufSize = 2 * PERIOD;
    REQUIRE_EQ(AI_EnableEncChn(0, 0, &stAttr), SYS_ERR_OK);
    REQUIRE(fake_capture_advance(3));
    for (i = 1; i <= 2; i++) {
        REQUIRE_EQ(AI_GetStream(0, 0, &stStream, AIO_NO_BLOCK), SYS_ERR_OK);
        REQUIRE_EQ(stStream.u32Seq, i);
        REQUIRE_EQ(AI_ReleaseStream(0, 0, &stStream), SYS_ERR_OK);
    }
    REQUIRE_EQ(AI_GetStream(0, 0, &stStream, AIO_NO_BLOCK), AI_ERR_BUF_EMPTY);
    REQUIRE_EQ(AI_DisableEncChn(0, 0), SYS_ERR_OK);
    REQUIRE_EQ(AI_DisableChn(0, 0), SYS_ERR_OK);
    ai_down();
}

/* ======================== Test decoder plugin ======================== */

typedef struct _TestDec {
    U32 u32Resets;
    U32 u32Calls;
} TestDec;

static U32 g_u32DecOpens, g_u32DecCloses, g_u32DecResets;

static S32 test_dec_open(VOID *pAttr, VOID **ppDec) {
    TestDec *pstDec = (TestDec *)calloc(1, sizeof(TestDec));

    (VOID)pAttr;
    if (pstDec == NULL)
        return SYS_ERR_NOMEM;
    *ppDec = pstDec;
    g_u32DecOpens++;

    return SYS_ERR_OK;
}

/*
 * Packets of 5 bytes: [points low, points high, value low, value high, flags].
 * flags bit 0: fail; bit 1: report two channels.
 */
static S32 test_dec_decode(VOID *pDec, U8 **ppu8InBuf, S32 *ps32LeftByte, U16 *pu16OutBuf, U32 *pu32OutLen,
    U32 *pu32Chns) {
    TestDec *pstDec = (TestDec *)pDec;
    const U8 *pu8In = *ppu8InBuf;
    U32 u32Points, i;
    S16 s16Value;

    pstDec->u32Calls++;
    if (*ps32LeftByte < 5)
        return AO_ERR_BUF_LACK;
    if ((pu8In[4] & 1U) != 0)
        return SYS_ERR_INVAL;
    u32Points = pu8In[0] | ((U32)pu8In[1] << 8);
    s16Value = (S16)(pu8In[2] | ((U16)pu8In[3] << 8));
    for (i = 0; i < u32Points; i++)
        pu16OutBuf[i] = (U16)s16Value;
    *pu32OutLen = u32Points;
    *pu32Chns = (pu8In[4] & 2U) != 0 ? 2 : 1;
    *ppu8InBuf += 5;
    *ps32LeftByte -= 5;

    return SYS_ERR_OK;
}

static S32 test_dec_reset(VOID *pDec) {
    TestDec *pstDec = (TestDec *)pDec;

    pstDec->u32Resets++;
    g_u32DecResets++;

    return SYS_ERR_OK;
}

static S32 test_dec_close(VOID *pDec) {
    free(pDec);
    g_u32DecCloses++;

    return SYS_ERR_OK;
}

static const AoDecoderS g_stTestDecoder = {
    .eCodecType = AUDIO_CODEC_AAC,
    .szName = "testdec",
    .pfnOpenDecoder = test_dec_open,
    .pfnDecodeFrm = test_dec_decode,
    .pfnGetFrmInfo = NULL,
    .pfnCloseDecoder = test_dec_close,
    .pfnResetDecoder = test_dec_reset,
};

static void make_packet(U8 *pu8Out, U32 u32Points, S16 s16Value, U8 u8Flags) {
    pu8Out[0] = (U8)(u32Points & 0xFF);
    pu8Out[1] = (U8)(u32Points >> 8);
    pu8Out[2] = (U8)((U16)s16Value & 0xFF);
    pu8Out[3] = (U8)((U16)s16Value >> 8);
    pu8Out[4] = u8Flags;
}

/* ======================== AO decoder ======================== */

static void test_ao_decoder_register(void) {
    AoDecChnAttrS stAttr;
    AoDecoderS stDec = g_stTestDecoder;
    S32 s32Handle = 0;

    REQUIRE_EQ(ao_up(RATE, 1, PERIOD, FRM_NUM), SYS_ERR_OK);
    /* Nothing on a disabled channel. */
    memset(&stAttr, 0, sizeof(stAttr));
    stAttr.eCodecType = AUDIO_CODEC_G711A;
    REQUIRE_EQ(AO_EnableDecChn(0, 0, &stAttr), SYS_ERR_NOT_INIT);
    REQUIRE_EQ(AO_DisableDecChn(0, 0), SYS_ERR_NOT_INIT);
    REQUIRE_EQ(AO_EnableChn(0, 0), SYS_ERR_OK);
    REQUIRE_EQ(AO_DisableDecChn(0, 0), SYS_ERR_INVAL);

    REQUIRE_EQ(AO_RegisterDecoder(NULL, &stDec), SYS_ERR_INVAL);
    REQUIRE_EQ(AO_RegisterDecoder(&s32Handle, NULL), SYS_ERR_INVAL);
    {
        AoDecoderS stBad;

        memset(&stBad, 0, sizeof(stBad));
        stBad.eCodecType = AUDIO_CODEC_AAC;
        REQUIRE_EQ(AO_RegisterDecoder(&s32Handle, &stBad), SYS_ERR_INVAL);
        stBad = g_stTestDecoder;
        stBad.eCodecType = AUDIO_CODEC_G711A;
        REQUIRE_EQ(AO_RegisterDecoder(&s32Handle, &stBad), SYS_ERR_INVAL);
        stBad = g_stTestDecoder;
        stBad.pfnDecodeFrm = NULL;
        REQUIRE_EQ(AO_RegisterDecoder(&s32Handle, &stBad), SYS_ERR_INVAL);
    }
    REQUIRE_EQ(AO_UnRegisterDecoder(12345), SYS_ERR_NOT_FOUND);
    g_u32DecOpens = g_u32DecCloses = g_u32DecResets = 0;
    REQUIRE_EQ(AO_RegisterDecoder(&s32Handle, &stDec), SYS_ERR_OK);
    REQUIRE(s32Handle > 0);
    REQUIRE_EQ(AO_RegisterDecoder(&s32Handle, &stDec), SYS_ERR_EXIST);

    memset(&stAttr, 0, sizeof(stAttr));
    stAttr.eCodecType = AUDIO_CODEC_AAC;
    REQUIRE_EQ(AO_EnableDecChn(0, 0, &stAttr), SYS_ERR_OK);
    REQUIRE_EQ(g_u32DecOpens, 1);
    REQUIRE_EQ(AO_EnableDecChn(0, 0, &stAttr), SYS_ERR_BUSY);
    REQUIRE_EQ(AO_UnRegisterDecoder(s32Handle), SYS_ERR_BUSY);
    REQUIRE_EQ(AO_DisableChn(0, 0), SYS_ERR_BUSY);
    /* PCM frames are refused while a decoder is attached. */
    {
        int16_t as16[PERIOD];
        AudioFrameS stFrame = make_frame((U8 *)as16, RATE, 1, PERIOD);

        memset(as16, 0, sizeof(as16));
        REQUIRE_EQ(AO_SendFrame(0, 0, &stFrame, AIO_NO_BLOCK), SYS_ERR_INVAL);
    }
    REQUIRE_EQ(AO_DisableDecChn(0, 0), SYS_ERR_OK);
    REQUIRE_EQ(g_u32DecCloses, 1);
    REQUIRE_EQ(AO_DisableDecChn(0, 0), SYS_ERR_INVAL);
    REQUIRE_EQ(AO_UnRegisterDecoder(s32Handle), SYS_ERR_OK);
    /* With the decoder gone PCM works again. */
    {
        int16_t as16[PERIOD];
        AudioFrameS stFrame = make_frame((U8 *)as16, RATE, 1, PERIOD);

        memset(as16, 0, sizeof(as16));
        REQUIRE_EQ(AO_SendFrame(0, 0, &stFrame, AIO_NO_BLOCK), SYS_ERR_OK);
    }
    REQUIRE_EQ(AO_DisableChn(0, 0), SYS_ERR_OK);
    REQUIRE_EQ(AO_DisableDev(0), SYS_ERR_OK);
    REQUIRE_EQ(AO_DeInit(), SYS_ERR_OK);
}

/* Encode n frames of a ramp signal with the given codec. */
static U32 encode_frames(AudioCodecType eCodec, U32 u32Option, U32 u32Points, U32 u32Frames, U8 *pu8Out,
    S16 *ps16In) {
    AioCodec stEnc;
    U32 u32Pos = 0, i;

    for (i = 0; i < u32Points * u32Frames; i++)
        ps16In[i] = (S16)(i * 7 - 3000);
    REQUIRE_EQ(aio_codec_enc_open(&stEnc, eCodec, u32Option, u32Points), SYS_ERR_OK);
    for (i = 0; i < u32Frames; i++)
        u32Pos += aio_codec_encode(&stEnc, ps16In + i * u32Points, pu8Out + u32Pos);

    return u32Pos;
}

static U32 decode_expected(AudioCodecType eCodec, U32 u32Option, U32 u32Points, U32 u32Frames,
    const U8 *pu8Coded, U32 u32Len, S16 *ps16Out) {
    AioCodec stDec;
    BOOL bFramed = eCodec == AUDIO_CODEC_ADPCM && u32Option != ADPCM_TYPE_ORG_DVI4;
    U32 u32Pos = 0, u32Out = 0;

    REQUIRE_EQ(aio_codec_dec_open(&stDec, eCodec, u32Option, u32Points, !bFramed), SYS_ERR_OK);
    if (!bFramed) {
        S32 s32N = aio_codec_decode(&stDec, pu8Coded, u32Len, ps16Out);

        REQUIRE(s32N > 0);
        u32Out = (U32)s32N;
    } else {
        AioCodec stEnc;
        U32 u32FrameBytes;

        REQUIRE_EQ(aio_codec_enc_open(&stEnc, eCodec, u32Option, u32Points), SYS_ERR_OK);
        u32FrameBytes = aio_codec_enc_bytes(&stEnc);
        while (u32Pos < u32Len) {
            S32 s32N = aio_codec_decode(&stDec, pu8Coded + u32Pos, u32FrameBytes, ps16Out + u32Out);

            REQUIRE(s32N > 0);
            u32Out += (U32)s32N;
            u32Pos += u32FrameBytes;
        }
    }
    REQUIRE_EQ(u32Out, u32Points * u32Frames);

    return u32Out;
}

static void decoder_check(AudioCodecType eCodec, U32 u32Option, U32 u32Points, BOOL bStream) {
    static U8 au8Coded[4096];
    static S16 as16In[4 * 512], as16Exp[4 * 512];
    AoDecChnAttrS stAttr;
    AoChnStateS stStat;
    AoPlaybackPositionS stPos;
    U32 u32Frames = 4, u32Len, u32FrameBytes, i, j;
    U32 u32Prefill = FRM_NUM * u32Points;
    const VOID *pValue = NULL;
    AiEncAttrG726S stG726;
    AiEncAttrAdpcmS stAdpcm;

    if (eCodec == AUDIO_CODEC_G726) {
        stG726.eG726Bps = (G726Bps)u32Option;
        pValue = &stG726;
    } else if (eCodec == AUDIO_CODEC_ADPCM) {
        stAdpcm.eAdpcmType = (AdpcmType)u32Option;
        pValue = &stAdpcm;
    }
    u32Len = encode_frames(eCodec, u32Option, u32Points, u32Frames, au8Coded, as16In);
    decode_expected(eCodec, u32Option, u32Points, u32Frames, au8Coded, u32Len, as16Exp);

    REQUIRE_EQ(ao_up(RATE, 1, u32Points, FRM_NUM), SYS_ERR_OK);
    REQUIRE_EQ(AO_EnableChn(0, 0), SYS_ERR_OK);
    memset(&stAttr, 0, sizeof(stAttr));
    stAttr.eCodecType = eCodec;
    stAttr.eMode = bStream ? AO_DEC_MODE_STREAM : AO_DEC_MODE_PACK;
    stAttr.pValue = (VOID *)pValue;
    REQUIRE_EQ(AO_EnableDecChn(0, 0, &stAttr), SYS_ERR_OK);

    if (!bStream) {
        AioCodec stEnc;

        REQUIRE_EQ(aio_codec_enc_open(&stEnc, eCodec, u32Option, u32Points), SYS_ERR_OK);
        u32FrameBytes = aio_codec_enc_bytes(&stEnc);
        for (i = 0; i < u32Frames; i++)
            REQUIRE_EQ(send_stream_frame(au8Coded + i * u32FrameBytes, u32FrameBytes, i * 20, MPP_TRUE),
                SYS_ERR_OK);
    } else {
        /* Odd chunk sizes across frames. */
        U32 u32Pos = 0;

        while (u32Pos < u32Len) {
            U32 u32Chunk = u32Len - u32Pos < 37 ? u32Len - u32Pos : 37;
            U32 u32Consumed = 0;
            AudioStreamS stStream;

            memset(&stStream, 0, sizeof(stStream));
            stStream.pu8Data = au8Coded + u32Pos;
            stStream.u32Len = u32Chunk;
            stStream.u64PTS = 0;
            REQUIRE_EQ(AO_SendStreamEx(0, 0, &stStream, AIO_NO_BLOCK, &u32Consumed), SYS_ERR_OK);
            REQUIRE_EQ(u32Consumed, u32Chunk);
            u32Pos += u32Chunk;
        }
    }
    REQUIRE_EQ(AO_QueryChnStat(0, 0, &stStat), SYS_ERR_OK);
    REQUIRE_EQ(stStat.u32ChnBusyNum, u32Frames);
    REQUIRE_EQ(AO_QueryPlaybackPosition(0, 0, &stPos), SYS_ERR_OK);
    REQUIRE_EQ(stPos.u64AcceptedInputSamples, (U64)u32Points * u32Frames);

    REQUIRE(fake_playback_advance(FRM_NUM + u32Frames));
    for (i = 0; i < u32Frames; i++) {
        for (j = 0; j < u32Points; j++)
            REQUIRE_EQ(played_s16(u32Prefill + i * u32Points + j, 0, 1), as16Exp[i * u32Points + j]);
    }
    /* Everything was played: a drain completes without waiting. */
    REQUIRE_EQ(AO_DrainChn(0, 0, AIO_NO_BLOCK), SYS_ERR_OK);
    REQUIRE_EQ(AO_DisableDecChn(0, 0), SYS_ERR_OK);
    REQUIRE_EQ(AO_DisableChn(0, 0), SYS_ERR_OK);
    ao_down();
}

static void test_ao_decoder_codecs(void) {
    decoder_check(AUDIO_CODEC_G711A, AIO_CODEC_OPT_DEFAULT, PERIOD, MPP_FALSE);
    decoder_check(AUDIO_CODEC_G711A, AIO_CODEC_OPT_DEFAULT, PERIOD, MPP_TRUE);
    decoder_check(AUDIO_CODEC_G711U, AIO_CODEC_OPT_DEFAULT, PERIOD, MPP_FALSE);
    decoder_check(AUDIO_CODEC_LPCM, AIO_CODEC_OPT_DEFAULT, PERIOD, MPP_FALSE);
    decoder_check(AUDIO_CODEC_LPCM, AIO_CODEC_OPT_DEFAULT, PERIOD, MPP_TRUE);
    decoder_check(AUDIO_CODEC_G726, G726_16K, PERIOD, MPP_FALSE);
    decoder_check(AUDIO_CODEC_G726, G726_24K, PERIOD, MPP_TRUE);
    decoder_check(AUDIO_CODEC_G726, G726_32K, PERIOD, MPP_FALSE);
    decoder_check(AUDIO_CODEC_G726, G726_40K, PERIOD, MPP_TRUE);
    decoder_check(AUDIO_CODEC_ADPCM, ADPCM_TYPE_DVI4, PERIOD, MPP_FALSE);
    decoder_check(AUDIO_CODEC_ADPCM, ADPCM_TYPE_ORG_DVI4, PERIOD, MPP_FALSE);
    decoder_check(AUDIO_CODEC_ADPCM, ADPCM_TYPE_ORG_DVI4, PERIOD, MPP_TRUE);
    decoder_check(AUDIO_CODEC_ADPCM, ADPCM_TYPE_IMA, 321, MPP_FALSE);

    /* A PACK call may carry several DVI4 frames at once, and a packet that
     * stops inside a frame is rejected. */
    {
        static U8 au8Coded[4096];
        static S16 as16In[4 * 512], as16Exp[4 * 512];
        AoDecChnAttrS stAttr;
        AoChnStateS stStat;
        AiEncAttrAdpcmS stAdpcm;
        U32 u32Len, i, j, u32Points = PERIOD, u32Frames = 4;
        U32 u32Prefill = FRM_NUM * u32Points;

        u32Len = encode_frames(AUDIO_CODEC_ADPCM, ADPCM_TYPE_DVI4, u32Points, u32Frames, au8Coded, as16In);
        decode_expected(AUDIO_CODEC_ADPCM, ADPCM_TYPE_DVI4, u32Points, u32Frames, au8Coded, u32Len, as16Exp);
        stAdpcm.eAdpcmType = ADPCM_TYPE_DVI4;
        REQUIRE_EQ(ao_up(RATE, 1, u32Points, FRM_NUM), SYS_ERR_OK);
        REQUIRE_EQ(AO_EnableChn(0, 0), SYS_ERR_OK);
        memset(&stAttr, 0, sizeof(stAttr));
        stAttr.eCodecType = AUDIO_CODEC_ADPCM;
        stAttr.eMode = AO_DEC_MODE_PACK;
        stAttr.pValue = &stAdpcm;
        REQUIRE_EQ(AO_EnableDecChn(0, 0, &stAttr), SYS_ERR_OK);
        REQUIRE_EQ(send_stream_frame(au8Coded, u32Len, 0, MPP_TRUE), SYS_ERR_OK);
        REQUIRE_EQ(AO_QueryChnStat(0, 0, &stStat), SYS_ERR_OK);
        REQUIRE_EQ(stStat.u32ChnBusyNum, u32Frames);
        REQUIRE(fake_playback_advance(FRM_NUM + u32Frames));
        for (i = 0; i < u32Frames; i++) {
            for (j = 0; j < u32Points; j++)
                REQUIRE_EQ(played_s16(u32Prefill + i * u32Points + j, 0, 1), as16Exp[i * u32Points + j]);
        }
        REQUIRE_EQ(AO_DrainChn(0, 0, AIO_NO_BLOCK), SYS_ERR_OK);
        REQUIRE_EQ(send_stream_frame(au8Coded, 164 + 5, 40, MPP_TRUE), AO_ERR_DECODER);
        REQUIRE_EQ(AO_DisableDecChn(0, 0), SYS_ERR_OK);
        REQUIRE_EQ(AO_DisableChn(0, 0), SYS_ERR_OK);
        ao_down();
    }

    /* DVI4 and IMA have a header per frame and refuse STREAM mode. */
    {
        AoDecChnAttrS stAttr;

        REQUIRE_EQ(ao_up(RATE, 1, PERIOD, FRM_NUM), SYS_ERR_OK);
        REQUIRE_EQ(AO_EnableChn(0, 0), SYS_ERR_OK);
        memset(&stAttr, 0, sizeof(stAttr));
        stAttr.eCodecType = AUDIO_CODEC_ADPCM;
        stAttr.eMode = AO_DEC_MODE_STREAM;
        REQUIRE_EQ(AO_EnableDecChn(0, 0, &stAttr), SYS_ERR_INVAL);
        stAttr.eMode = AO_DEC_MODE_PACK;
        REQUIRE_EQ(AO_EnableDecChn(0, 0, &stAttr), SYS_ERR_OK);
        REQUIRE_EQ(AO_DisableDecChn(0, 0), SYS_ERR_OK);
        REQUIRE_EQ(AO_DisableChn(0, 0), SYS_ERR_OK);
        ao_down();
    }
    /* Built-in decoders are mono: a stereo channel is refused. */
    {
        AoDecChnAttrS stAttr;

        REQUIRE_EQ(ao_up(RATE, 2, PERIOD, FRM_NUM), SYS_ERR_OK);
        REQUIRE_EQ(AO_EnableChn(0, 0), SYS_ERR_OK);
        memset(&stAttr, 0, sizeof(stAttr));
        stAttr.eCodecType = AUDIO_CODEC_G711A;
        REQUIRE_EQ(AO_EnableDecChn(0, 0, &stAttr), SYS_ERR_INVAL);
        REQUIRE_EQ(AO_DisableChn(0, 0), SYS_ERR_OK);
        ao_down();
    }
    /* An unknown codec or no registered plugin. */
    {
        AoDecChnAttrS stAttr;

        REQUIRE_EQ(ao_up(RATE, 1, PERIOD, FRM_NUM), SYS_ERR_OK);
        REQUIRE_EQ(AO_EnableChn(0, 0), SYS_ERR_OK);
        memset(&stAttr, 0, sizeof(stAttr));
        stAttr.eCodecType = AUDIO_CODEC_MAX;
        REQUIRE_EQ(AO_EnableDecChn(0, 0, &stAttr), SYS_ERR_INVAL);
        stAttr.eCodecType = AUDIO_CODEC_AAC;
        REQUIRE_EQ(AO_EnableDecChn(0, 0, &stAttr), SYS_ERR_NOT_FOUND);
        REQUIRE_EQ(AO_DisableChn(0, 0), SYS_ERR_OK);
        ao_down();
    }
}

static void test_ao_decoder_plugin(void) {
    AoDecChnAttrS stAttr;
    AoDecoderS stDec = g_stTestDecoder;
    AoChnStateS stStat;
    S32 s32Handle = 0;
    U8 au8Packets[16];
    U32 u32Consumed = 0;
    U64 u64At;
    AudioStreamS stStream;

    REQUIRE_EQ(ao_up(RATE, 1, PERIOD, FRM_NUM), SYS_ERR_OK);
    REQUIRE_EQ(AO_EnableChn(0, 0), SYS_ERR_OK);
    g_u32DecOpens = g_u32DecCloses = g_u32DecResets = 0;
    REQUIRE_EQ(AO_RegisterDecoder(&s32Handle, &stDec), SYS_ERR_OK);
    memset(&stAttr, 0, sizeof(stAttr));
    stAttr.eCodecType = AUDIO_CODEC_AAC;
    stAttr.eMode = AO_DEC_MODE_PACK;
    REQUIRE_EQ(AO_EnableDecChn(0, 0, &stAttr), SYS_ERR_OK);

    /* Two packets in one call: each becomes one frame of the send queue. */
    make_packet(au8Packets, PERIOD, 1234, 0);
    make_packet(au8Packets + 5, PERIOD, -5000, 0);
    memset(&stStream, 0, sizeof(stStream));
    stStream.pu8Data = au8Packets;
    stStream.u32Len = 10;
    stStream.u64PTS = 100;
    REQUIRE_EQ(AO_SendStreamEx(0, 0, &stStream, AIO_NO_BLOCK, &u32Consumed), SYS_ERR_OK);
    REQUIRE_EQ(u32Consumed, 10);
    u64At = fake_playback_frames();
    REQUIRE(fake_playback_advance(FRM_NUM + 2));
    REQUIRE_EQ(played_s16(u64At, 0, 1), 1234);
    REQUIRE_EQ(played_s16(u64At + PERIOD, 0, 1), -5000);

    /* In PACK mode a packet must be whole: an incomplete one is a decoder
     * error and leaves nothing behind for the next packet. */
    REQUIRE_EQ(send_stream_frame(au8Packets, 3, 0, MPP_TRUE), AO_ERR_DECODER);
    u64At = fake_playback_frames();
    REQUIRE_EQ(send_stream_frame(au8Packets, 5, 0, MPP_TRUE), SYS_ERR_OK);
    REQUIRE(fake_playback_advance(FRM_NUM + 1));
    REQUIRE_EQ(played_s16(u64At, 0, 1), 1234);

    /* STREAM mode with arbitrary pieces. */
    REQUIRE_EQ(AO_DisableDecChn(0, 0), SYS_ERR_OK);
    REQUIRE_EQ(g_u32DecCloses, 1);
    stAttr.eMode = AO_DEC_MODE_STREAM;
    REQUIRE_EQ(AO_EnableDecChn(0, 0, &stAttr), SYS_ERR_OK);
    make_packet(au8Packets, PERIOD, 777, 0);
    stStream.pu8Data = au8Packets;
    stStream.u32Len = 2;
    REQUIRE_EQ(AO_SendStreamEx(0, 0, &stStream, AIO_NO_BLOCK, &u32Consumed), SYS_ERR_OK);
    REQUIRE_EQ(u32Consumed, 2);
    stStream.pu8Data = au8Packets + 2;
    stStream.u32Len = 3;
    REQUIRE_EQ(AO_SendStreamEx(0, 0, &stStream, AIO_NO_BLOCK, &u32Consumed), SYS_ERR_OK);
    REQUIRE_EQ(u32Consumed, 3);
    u64At = fake_playback_frames();
    REQUIRE(fake_playback_advance(FRM_NUM + 1));
    REQUIRE_EQ(played_s16(u64At, 0, 1), 777);

    /* A failing packet is a decoder error; the bad bytes are consumed. */
    make_packet(au8Packets, PERIOD, 1, 1);
    stStream.pu8Data = au8Packets;
    stStream.u32Len = 5;
    REQUIRE_EQ(AO_SendStreamEx(0, 0, &stStream, AIO_NO_BLOCK, &u32Consumed), AO_ERR_DECODER);
    REQUIRE_EQ(u32Consumed, 5);
    /* Clear drops it and resets the decoder. */
    {
        U32 u32Resets = g_u32DecResets;

        REQUIRE_EQ(AO_ClearChnBuf(0, 0), SYS_ERR_OK);
        REQUIRE_EQ(g_u32DecResets, u32Resets + 1);
    }
    /* A packet reporting the wrong channel count is a decoder error. */
    make_packet(au8Packets, PERIOD, 1, 2);
    stStream.pu8Data = au8Packets;
    stStream.u32Len = 5;
    REQUIRE_EQ(AO_SendStreamEx(0, 0, &stStream, AIO_NO_BLOCK, &u32Consumed), AO_ERR_DECODER);
    REQUIRE_EQ(AO_ClearChnBuf(0, 0), SYS_ERR_OK);

    /* Partial acceptance: the decoder input buffer (40 bytes) is smaller
     * than the payload, and the send queue is full. */
    REQUIRE_EQ(AO_DisableDecChn(0, 0), SYS_ERR_OK);
    stAttr.eMode = AO_DEC_MODE_STREAM;
    stAttr.u32BufSize = 40;
    REQUIRE_EQ(AO_EnableDecChn(0, 0, &stAttr), SYS_ERR_OK);
    {
        U8 au8Big[80];
        U32 i, u32Frame;

        /* 16 packets fill the send queue (4 * FRM_NUM frames). */
        for (i = 0; i < 16; i++) {
            make_packet(au8Big, PERIOD, 100 + (S16)i, 0);
            stStream.pu8Data = au8Big;
            stStream.u32Len = 5;
            REQUIRE_EQ(AO_SendStreamEx(0, 0, &stStream, AIO_NO_BLOCK, &u32Consumed), SYS_ERR_OK);
            REQUIRE_EQ(u32Consumed, 5);
        }
        REQUIRE_EQ(AO_QueryChnStat(0, 0, &stStat), SYS_ERR_OK);
        REQUIRE_EQ(stStat.u32ChnBusyNum, 16);
        /* 12 packets (60 bytes): one packet is decoded into the full queue
         * and the 40-byte buffer takes 8 more; the rest is left to the caller. */
        for (i = 0; i < 12; i++)
            make_packet(au8Big + i * 5, PERIOD, 200 + (S16)i, 0);
        stStream.pu8Data = au8Big;
        stStream.u32Len = 60;
        REQUIRE_EQ(AO_SendStreamEx(0, 0, &stStream, AIO_NO_BLOCK, &u32Consumed), SYS_ERR_TIMEOUT);
        REQUIRE_EQ(u32Consumed, 45);
        /* No room in the buffer: a new payload takes nothing. */
        REQUIRE_EQ(AO_SendStreamEx(0, 0, &stStream, AIO_NO_BLOCK, &u32Consumed), SYS_ERR_TIMEOUT);
        REQUIRE_EQ(u32Consumed, 0);
        /* Playback drains the queue; the suffix goes in once there is room. */
        for (u32Frame = 0; u32Frame < 16; u32Frame++)
            REQUIRE(fake_playback_advance(1));
        stStream.pu8Data = au8Big + 45;
        stStream.u32Len = 15;
        REQUIRE_EQ(AO_SendStreamEx(0, 0, &stStream, AIO_NO_BLOCK, &u32Consumed), SYS_ERR_OK);
        REQUIRE_EQ(u32Consumed, 15);
        for (u32Frame = 0; u32Frame < 40; u32Frame++) {
            REQUIRE(fake_playback_advance(1));
            if (AO_DrainChn(0, 0, AIO_NO_BLOCK) == SYS_ERR_OK)
                break;
        }
        REQUIRE_EQ(AO_QueryChnStat(0, 0, &stStat), SYS_ERR_OK);
        REQUIRE_EQ(stStat.u32ChnBusyNum, 0);
    }
    REQUIRE_EQ(AO_DisableDecChn(0, 0), SYS_ERR_OK);
    REQUIRE_EQ(AO_DisableChn(0, 0), SYS_ERR_OK);
    REQUIRE_EQ(AO_UnRegisterDecoder(s32Handle), SYS_ERR_OK);
    REQUIRE_EQ(AO_UnRegisterDecoder(s32Handle), SYS_ERR_NOT_FOUND);
    REQUIRE_EQ(AO_DisableDev(0), SYS_ERR_OK);
    REQUIRE_EQ(AO_DeInit(), SYS_ERR_OK);
}

static void test_ao_decoder_eos(void) {
    AoDecChnAttrS stAttr;
    AiEncAttrG726S stG726 = {G726_32K};
    AioCodec stEnc;
    S16 as16A[4 * PERIOD], as16B[4 * PERIOD];
    U8 au8A[4 * 160], au8B[4 * 160];
    S16 as16ExpA[4 * PERIOD], as16ExpB[4 * PERIOD];
    U32 i, j, u32Pos = 0;
    U64 u64At;

    for (i = 0; i < 4 * PERIOD; i++) {
        as16A[i] = (S16)(i * 5 - 2000);
        as16B[i] = (S16)((i & 1) ? 8000 : -8000);
    }
    REQUIRE_EQ(aio_codec_enc_open(&stEnc, AUDIO_CODEC_G726, G726_32K, PERIOD), SYS_ERR_OK);
    for (i = 0; i < 4; i++)
        u32Pos += aio_codec_encode(&stEnc, as16A + i * PERIOD, au8A + u32Pos);
    REQUIRE_EQ(u32Pos, 4 * 160);
    REQUIRE_EQ(aio_codec_enc_open(&stEnc, AUDIO_CODEC_G726, G726_32K, PERIOD), SYS_ERR_OK);
    u32Pos = 0;
    for (i = 0; i < 4; i++)
        u32Pos += aio_codec_encode(&stEnc, as16B + i * PERIOD, au8B + u32Pos);
    decode_expected(AUDIO_CODEC_G726, G726_32K, PERIOD, 4, au8A, 4 * 160, as16ExpA);
    decode_expected(AUDIO_CODEC_G726, G726_32K, PERIOD, 4, au8B, 4 * 160, as16ExpB);

    REQUIRE_EQ(ao_up(RATE, 1, PERIOD, FRM_NUM), SYS_ERR_OK);
    REQUIRE_EQ(AO_EnableChn(0, 0), SYS_ERR_OK);
    memset(&stAttr, 0, sizeof(stAttr));
    stAttr.eCodecType = AUDIO_CODEC_G726;
    stAttr.eMode = AO_DEC_MODE_PACK;
    stAttr.pValue = &stG726;
    REQUIRE_EQ(AO_EnableDecChn(0, 0, &stAttr), SYS_ERR_OK);

    /* Stream A, end of stream: input is closed until the stream drained. */
    for (i = 0; i < 4; i++)
        REQUIRE_EQ(send_stream_frame(au8A + i * 160, 160, 0, MPP_TRUE), SYS_ERR_OK);
    REQUIRE_EQ(AO_SendEndOfStream(0, 0, MPP_FALSE), SYS_ERR_OK);
    REQUIRE_EQ(AO_SendEndOfStream(0, 0, MPP_FALSE), SYS_ERR_BUSY);
    REQUIRE_EQ(send_stream_frame(au8A, 160, 0, MPP_TRUE), SYS_ERR_BUSY);
    u64At = fake_playback_frames();
    REQUIRE(fake_playback_advance(FRM_NUM + 4));
    REQUIRE_EQ(AO_DrainChn(0, 0, AIO_NO_BLOCK), SYS_ERR_OK);
    for (i = 0; i < 4 * PERIOD; i++)
        REQUIRE_EQ(played_s16(u64At + i, 0, 1), as16ExpA[i]);

    /* Stream B in the new epoch starts from a reset decoder. */
    u64At = fake_playback_frames();
    for (i = 0; i < 4; i++)
        REQUIRE_EQ(send_stream_frame(au8B + i * 160, 160, 0, MPP_TRUE), SYS_ERR_OK);
    REQUIRE(fake_playback_advance(FRM_NUM + 4));
    for (i = 0; i < 4; i++) {
        for (j = 0; j < PERIOD; j++)
            REQUIRE_EQ(played_s16(u64At + i * PERIOD + j, 0, 1), as16ExpB[i * PERIOD + j]);
    }

    /* Instant end of stream drops the queue at once. */
    for (i = 0; i < 4; i++)
        REQUIRE_EQ(send_stream_frame(au8A + i * 160, 160, 0, MPP_TRUE), SYS_ERR_OK);
    REQUIRE_EQ(AO_SendEndOfStream(0, 0, MPP_TRUE), SYS_ERR_OK);
    {
        AoChnStateS stStat;

        REQUIRE_EQ(AO_QueryChnStat(0, 0, &stStat), SYS_ERR_OK);
        REQUIRE_EQ(stStat.u32ChnBusyNum, 0);
    }
    REQUIRE(fake_playback_advance(FRM_NUM + 4));
    /* The new epoch accepts input again and decodes it fresh. */
    u64At = fake_playback_frames();
    for (i = 0; i < 4; i++)
        REQUIRE_EQ(send_stream_frame(au8B + i * 160, 160, 0, MPP_TRUE), SYS_ERR_OK);
    REQUIRE(fake_playback_advance(FRM_NUM + 4));
    for (i = 0; i < 4; i++) {
        for (j = 0; j < PERIOD; j++)
            REQUIRE_EQ(played_s16(u64At + i * PERIOD + j, 0, 1), as16ExpB[i * PERIOD + j]);
    }

    /* Clear resets the decoder state as well. */
    for (i = 0; i < 2; i++)
        REQUIRE_EQ(send_stream_frame(au8A + i * 160, 160, 0, MPP_TRUE), SYS_ERR_OK);
    REQUIRE_EQ(AO_ClearChnBuf(0, 0), SYS_ERR_OK);
    u64At = fake_playback_frames();
    for (i = 0; i < 4; i++)
        REQUIRE_EQ(send_stream_frame(au8B + i * 160, 160, 0, MPP_TRUE), SYS_ERR_OK);
    REQUIRE(fake_playback_advance(FRM_NUM + 4));
    for (i = 0; i < 4; i++) {
        for (j = 0; j < PERIOD; j++)
            REQUIRE_EQ(played_s16(u64At + i * PERIOD + j, 0, 1), as16ExpB[i * PERIOD + j]);
    }
    /* Non-instant EOS keeps undecoded data: fill the queue, one more frame
     * waits in the decoder, all 17 frames play out and the next epoch takes
     * the new stream's PTS. */
    {
        static S16 as16C[17 * PERIOD], as16ExpC[17 * PERIOD];
        static U8 au8C[17 * 160];
        AioCodec stEncC;
        AoChnStateS stStat;
        AoPlaybackPositionS stPos;
        U32 i2;

        for (i2 = 0; i2 < 17 * PERIOD; i2++)
            as16C[i2] = (S16)((i2 % PERIOD) + 300);
        REQUIRE_EQ(aio_codec_enc_open(&stEncC, AUDIO_CODEC_G726, G726_32K, PERIOD), SYS_ERR_OK);
        u32Pos = 0;
        for (i2 = 0; i2 < 17; i2++)
            u32Pos += aio_codec_encode(&stEncC, as16C + i2 * PERIOD, au8C + u32Pos);
        REQUIRE_EQ(u32Pos, 17 * 160);
        decode_expected(AUDIO_CODEC_G726, G726_32K, PERIOD, 17, au8C, 17 * 160, as16ExpC);
        /* Fresh decoder state for stream C. */
        REQUIRE_EQ(AO_ClearChnBuf(0, 0), SYS_ERR_OK);
        for (i2 = 0; i2 < 17; i2++)
            REQUIRE_EQ(send_stream_frame(au8C + i2 * 160, 160, 200, MPP_FALSE), SYS_ERR_OK);
        REQUIRE_EQ(AO_SendEndOfStream(0, 0, MPP_FALSE), SYS_ERR_OK);
        u64At = fake_playback_frames();
        REQUIRE(fake_playback_advance(16));
        {
            U32 k;

            for (k = 0; k < FRM_NUM + 3; k++) {
                if (AO_DrainChn(0, 0, AIO_NO_BLOCK) == SYS_ERR_OK)
                    break;
                REQUIRE(fake_playback_advance(1));
            }
            REQUIRE_EQ(AO_DrainChn(0, 0, AIO_NO_BLOCK), SYS_ERR_OK);
        }
        REQUIRE_EQ(AO_QueryChnStat(0, 0, &stStat), SYS_ERR_OK);
        REQUIRE_EQ(stStat.u32ChnBusyNum, 0);
        for (i2 = 0; i2 < 17 * PERIOD; i2++)
            REQUIRE_EQ(played_s16(u64At + i2, 0, 1), as16ExpC[i2]);

        u64At = fake_playback_frames();
        REQUIRE_EQ(send_stream_frame(au8B, 160, 700, MPP_TRUE), SYS_ERR_OK);
        REQUIRE(fake_playback_advance(FRM_NUM + 1));
        REQUIRE_EQ(AO_QueryPlaybackPosition(0, 0, &stPos), SYS_ERR_OK);
        REQUIRE(stPos.u64PlayedPTS >= 700 && stPos.u64PlayedPTS < 1000);
    }

    REQUIRE_EQ(AO_DisableDecChn(0, 0), SYS_ERR_OK);
    REQUIRE_EQ(AO_DisableChn(0, 0), SYS_ERR_OK);
    ao_down();
}

static void test_ao_decoder_stream_rules(void) {
    AoDecChnAttrS stAttr;
    U8 au8Buf[2000];
    U8 au8Big[5000];
    AudioStreamS stStream;
    U32 u32Consumed = 0;
    AoChnStateS stStat;
    AioCodec stEnc;
    U32 i;
    U64 u64At;

    REQUIRE_EQ(ao_up(RATE, 1, PERIOD, FRM_NUM), SYS_ERR_OK);
    REQUIRE_EQ(AO_EnableChn(0, 0), SYS_ERR_OK);
    memset(&stAttr, 0, sizeof(stAttr));
    stAttr.eCodecType = AUDIO_CODEC_G711A;
    stAttr.eMode = AO_DEC_MODE_PACK;
    REQUIRE_EQ(AO_EnableDecChn(0, 0, &stAttr), SYS_ERR_OK);

    /* A payload bigger than the decoder buffer is refused without consuming. */
    memset(au8Big, 0x55, sizeof(au8Big));
    memset(&stStream, 0, sizeof(stStream));
    stStream.pu8Data = au8Big;
    stStream.u32Len = sizeof(au8Big);
    REQUIRE_EQ(AO_SendStream(0, 0, &stStream, MPP_FALSE), SYS_ERR_INVAL);
    REQUIRE_EQ(AO_SendStream(0, 0, &stStream, MPP_TRUE), SYS_ERR_INVAL);
    /* A zero-length stream is accepted and does nothing. */
    stStream.u32Len = 0;
    REQUIRE_EQ(AO_SendStream(0, 0, &stStream, MPP_FALSE), SYS_ERR_OK);

    /* Two frames in one call. */
    REQUIRE_EQ(aio_codec_enc_open(&stEnc, AUDIO_CODEC_G711A, AIO_CODEC_OPT_DEFAULT, PERIOD), SYS_ERR_OK);
    for (i = 0; i < 2 * PERIOD; i++)
        au8Buf[i] = aio_g711_alaw_encode((S16)(i * 3 - 1000));
    stStream.pu8Data = au8Buf;
    stStream.u32Len = 2 * PERIOD;
    REQUIRE_EQ(AO_SendStreamEx(0, 0, &stStream, AIO_NO_BLOCK, &u32Consumed), SYS_ERR_OK);
    REQUIRE_EQ(u32Consumed, 2 * PERIOD);
    REQUIRE_EQ(AO_QueryChnStat(0, 0, &stStat), SYS_ERR_OK);
    REQUIRE_EQ(stStat.u32ChnBusyNum, 2);

    /* Fill the send queue (16 frames), then one more frame is accepted into
     * the decoder but cannot enter the queue yet. */
    for (i = 0; i < 14; i++) {
        stStream.u32Len = PERIOD;
        REQUIRE_EQ(AO_SendStream(0, 0, &stStream, MPP_TRUE), SYS_ERR_OK);
    }
    REQUIRE_EQ(AO_QueryChnStat(0, 0, &stStat), SYS_ERR_OK);
    REQUIRE_EQ(stStat.u32ChnBusyNum, 16);
    stStream.u32Len = PERIOD;
    REQUIRE_EQ(AO_SendStream(0, 0, &stStream, MPP_FALSE), SYS_ERR_OK);
    /* The queue is full: draining cannot decode the pending frame yet. */
    REQUIRE_EQ(AO_DrainChn(0, 0, AIO_NO_BLOCK), SYS_ERR_TIMEOUT);
    /* 16 periods play the 16 queued frames out; the drain now decodes the
     * pending frame into the empty queue, and it is played by one more. */
    REQUIRE(fake_playback_advance(16));
    /* The pending drain decodes the staged frame as soon as the queue empties. */
    REQUIRE_EQ(AO_QueryChnStat(0, 0, &stStat), SYS_ERR_OK);
    REQUIRE_EQ(stStat.u32ChnBusyNum, 1);
    REQUIRE_EQ(AO_DrainChn(0, 0, AIO_NO_BLOCK), SYS_ERR_TIMEOUT);
    REQUIRE_EQ(AO_QueryChnStat(0, 0, &stStat), SYS_ERR_OK);
    REQUIRE_EQ(stStat.u32ChnBusyNum, 1);
    /* Play it out: one period leaves the queue, the device buffer (FRM_NUM
     * periods) holds the rest; the playback thread completes the drain. */
    REQUIRE(fake_playback_advance(FRM_NUM + 1));
    REQUIRE_EQ(AO_DrainChn(0, 0, 1000), SYS_ERR_OK);

    /* A PACK call that does not hold whole frames is a decoder error. */
    stStream.pu8Data = au8Buf;
    stStream.u32Len = 100;
    REQUIRE_EQ(AO_SendStreamEx(0, 0, &stStream, AIO_NO_BLOCK, &u32Consumed), AO_ERR_DECODER);
    REQUIRE_EQ(u32Consumed, 100);
    REQUIRE_EQ(AO_QueryChnStat(0, 0, &stStat), SYS_ERR_OK);
    REQUIRE_EQ(stStat.u32ChnBusyNum, 0);

    /* STREAM: decoded samples shorter than a frame do not block a drain and
     * are completed by the next bytes. */
    REQUIRE_EQ(AO_DisableDecChn(0, 0), SYS_ERR_OK);
    stAttr.eMode = AO_DEC_MODE_STREAM;
    REQUIRE_EQ(AO_EnableDecChn(0, 0, &stAttr), SYS_ERR_OK);
    stStream.pu8Data = au8Buf;
    stStream.u32Len = 100;
    REQUIRE_EQ(AO_SendStreamEx(0, 0, &stStream, AIO_NO_BLOCK, &u32Consumed), SYS_ERR_OK);
    REQUIRE_EQ(u32Consumed, 100);
    REQUIRE_EQ(AO_QueryChnStat(0, 0, &stStat), SYS_ERR_OK);
    REQUIRE_EQ(stStat.u32ChnBusyNum, 0);
    REQUIRE_EQ(AO_DrainChn(0, 0, 100), SYS_ERR_OK);
    {
        U32 u32Pos = 100, k;

        while (u32Pos < PERIOD) {
            U32 u32Chunk = PERIOD - u32Pos < 37 ? PERIOD - u32Pos : 37;

            stStream.pu8Data = au8Buf + u32Pos;
            stStream.u32Len = u32Chunk;
            REQUIRE_EQ(AO_SendStreamEx(0, 0, &stStream, AIO_NO_BLOCK, &u32Consumed), SYS_ERR_OK);
            REQUIRE_EQ(u32Consumed, u32Chunk);
            u32Pos += u32Chunk;
        }
        REQUIRE_EQ(AO_QueryChnStat(0, 0, &stStat), SYS_ERR_OK);
        REQUIRE_EQ(stStat.u32ChnBusyNum, 1);
        u64At = fake_playback_frames();
        REQUIRE(fake_playback_advance(FRM_NUM + 1));
        for (k = 0; k < PERIOD; k++)
            REQUIRE_EQ(played_s16(u64At + k, 0, 1), aio_g711_alaw_decode(au8Buf[k]));
    }

    REQUIRE_EQ(AO_DisableDecChn(0, 0), SYS_ERR_OK);
    REQUIRE_EQ(AO_DisableChn(0, 0), SYS_ERR_OK);
    ao_down();
}

/* ======================== AEC reference ======================== */

static void test_aec_ref(void) {
    AoChnStateS stStat;
    AudioFrameS stFrame;
    AecFrameS stAec;
    AioDevAttrS stAttr = make_attr(RATE, 1, PERIOD, FRM_NUM);
    U32 k;

    fake_reset();
    REQUIRE_EQ(AI_Init(), SYS_ERR_OK);
    REQUIRE_EQ(AO_Init(), SYS_ERR_OK);
    REQUIRE_EQ(AI_SetDevAttr(0, &stAttr), SYS_ERR_OK);
    REQUIRE_EQ(AO_SetDevAttr(0, &stAttr), SYS_ERR_OK);
    REQUIRE_EQ(AI_EnableDev(0), SYS_ERR_OK);
    /* The AO channel has to be enabled first. */
    REQUIRE_EQ(AI_EnableAecRef(0, 0, 0, 0), SYS_ERR_NOT_INIT);
    REQUIRE_EQ(AO_EnableDev(0), SYS_ERR_OK);
    REQUIRE_EQ(AO_EnableChn(0, 0), SYS_ERR_OK);
    REQUIRE_EQ(AI_EnableAecRef(0, 0, 5, 0), SYS_ERR_INVAL);
    REQUIRE_EQ(AI_EnableAecRef(0, 0, 0, -1), SYS_ERR_INVAL);
    REQUIRE_EQ(AI_EnableAecRef(0, 0, 0, 0), SYS_ERR_OK);
    REQUIRE_EQ(AI_EnableChn(0, 0), SYS_ERR_OK);
    REQUIRE_EQ(AI_EnableAecRef(0, 0, 0, 0), SYS_ERR_INVAL); /* too late */

    /* Play four frames of 1000: device frames 0..PREFILL-1 are the prefill
     * silence, PREFILL..PREFILL+4*PERIOD the tone, then silence again. */
    for (k = 0; k < 4; k++) {
        int16_t as16[PERIOD];
        AudioFrameS stOut;

        for (U32 j = 0; j < PERIOD; j++)
            as16[j] = 1000;
        stOut = make_frame((U8 *)as16, RATE, 1, PERIOD);
        REQUIRE_EQ(AO_SendFrame(0, 0, &stOut, AIO_NO_BLOCK), SYS_ERR_OK);
    }
    REQUIRE(fake_playback_advance(8));

    /* One capture period at a time: the channel queue holds 4 frames, reading
     * late would drop the earlier ones. */
    for (k = 0; k < 12; k++) {
        REQUIRE(fake_capture_advance(1));
        memset(&stAec, 0xAA, sizeof(stAec));
        REQUIRE_EQ(AI_GetFrame(0, 0, &stFrame, &stAec, AIO_NO_BLOCK), SYS_ERR_OK);
        if (k < 4) {
            /* The prefill was never published: no reference exists. */
            REQUIRE(stAec.bValid == MPP_FALSE);
        } else {
            const AudioFrameS *pstRef = &stAec.stRefFrame;
            U32 u32Period = k - 4;
            int16_t s16Expect = k < 8 ? 1000 : 0;

            REQUIRE(stAec.bValid == MPP_TRUE);
            REQUIRE_EQ(pstRef->eSampleRate, RATE);
            REQUIRE_EQ(pstRef->s32Channels, 1);
            REQUIRE_EQ(pstRef->eBitWidth, AUDIO_BIT_WIDTH_16);
            REQUIRE_EQ(pstRef->ePcmFormat, AUDIO_PCM_S16_LE);
            REQUIRE_EQ(pstRef->u32Len, PERIOD * 2);
            REQUIRE_EQ(pstRef->u64PTS, stFrame.u64PTS);
            REQUIRE_EQ(pstRef->u32Seq, u32Period);
            REQUIRE_EQ(pstRef->u32SlotId, stFrame.u32SlotId);
            {
                int16_t as16Ref[PERIOD];
                U32 j;

                memcpy(as16Ref, pstRef->pu8Data, sizeof(as16Ref));
                for (j = 0; j < PERIOD; j++)
                    REQUIRE_EQ(as16Ref[j], s16Expect);
            }
            /* A tampered reference frame is refused; the right one releases. */
            {
                AecFrameS stBad = stAec;

                stBad.stRefFrame.u32Seq++;
                REQUIRE_EQ(AI_ReleaseFrame(0, 0, &stFrame, &stBad), SYS_ERR_INVAL);
                stBad = stAec;
                stBad.stRefFrame.pu8Data = NULL;
                REQUIRE_EQ(AI_ReleaseFrame(0, 0, &stFrame, &stBad), SYS_ERR_INVAL);
                stBad = stAec;
                stBad.stRefFrame.u32SlotId++;
                REQUIRE_EQ(AI_ReleaseFrame(0, 0, &stFrame, &stBad), SYS_ERR_INVAL);
            }
            REQUIRE_EQ(AI_ReleaseFrame(0, 0, &stFrame, &stAec), SYS_ERR_OK);
        }
        if (k < 4) {
            /* Passing bValid false (or NULL) releases the PCM frame. */
            REQUIRE_EQ(AI_ReleaseFrame(0, 0, &stFrame, NULL), SYS_ERR_OK);
        }
    }

    /* Turning the reference off: new frames carry none. */
    REQUIRE_EQ(AI_DisableAecRef(0, 0), SYS_ERR_OK);
    REQUIRE(fake_capture_advance(1));
    memset(&stAec, 0xAA, sizeof(stAec));
    REQUIRE_EQ(AI_GetFrame(0, 0, &stFrame, &stAec, AIO_NO_BLOCK), SYS_ERR_OK);
    REQUIRE(stAec.bValid == MPP_FALSE);
    REQUIRE_EQ(AI_ReleaseFrame(0, 0, &stFrame, NULL), SYS_ERR_OK);

    /* The AO channel goes away: the reference becomes invalid, and comes
     * back when the channel is enabled again. */
    REQUIRE_EQ(AI_DisableChn(0, 0), SYS_ERR_OK);
    REQUIRE_EQ(AI_EnableAecRef(0, 0, 0, 0), SYS_ERR_OK);
    REQUIRE_EQ(AI_EnableChn(0, 0), SYS_ERR_OK);
    REQUIRE_EQ(AO_DisableChn(0, 0), SYS_ERR_OK);
    REQUIRE(fake_capture_advance(1));
    memset(&stAec, 0xAA, sizeof(stAec));
    REQUIRE_EQ(AI_GetFrame(0, 0, &stFrame, &stAec, AIO_NO_BLOCK), SYS_ERR_OK);
    REQUIRE(stAec.bValid == MPP_FALSE);
    REQUIRE_EQ(AI_ReleaseFrame(0, 0, &stFrame, NULL), SYS_ERR_OK);

    REQUIRE_EQ(AO_EnableChn(0, 0), SYS_ERR_OK);
    /* The capture side moved two periods ahead while the reference was off;
     * bring the playback clock to the same point (240, 260 ms). */
    REQUIRE(fake_playback_advance(2));
    {
        int16_t as16[PERIOD];
        AudioFrameS stOut;

        for (U32 j = 0; j < PERIOD; j++)
            as16[j] = 2000;
        stOut = make_frame((U8 *)as16, RATE, 1, PERIOD);
        REQUIRE_EQ(AO_SendFrame(0, 0, &stOut, AIO_NO_BLOCK), SYS_ERR_OK);
    }
    REQUIRE(fake_playback_advance(1));
    REQUIRE(fake_capture_advance(1));
    memset(&stAec, 0xAA, sizeof(stAec));
    REQUIRE_EQ(AI_GetFrame(0, 0, &stFrame, &stAec, AIO_NO_BLOCK), SYS_ERR_OK);
    REQUIRE(stAec.bValid == MPP_TRUE);
    {
        int16_t s16First;

        memcpy(&s16First, stAec.stRefFrame.pu8Data, 2);
        REQUIRE_EQ(s16First, 2000);
    }
    REQUIRE_EQ(AI_ReleaseFrame(0, 0, &stFrame, &stAec), SYS_ERR_OK);
    (VOID)stStat;
    REQUIRE_EQ(AI_DisableChn(0, 0), SYS_ERR_OK);
    REQUIRE_EQ(AO_DisableChn(0, 0), SYS_ERR_OK);
    REQUIRE_EQ(AI_DisableDev(0), SYS_ERR_OK);
    REQUIRE_EQ(AO_DisableDev(0), SYS_ERR_OK);
    REQUIRE_EQ(AI_DeInit(), SYS_ERR_OK);
    REQUIRE_EQ(AO_DeInit(), SYS_ERR_OK);
}

/* ======================== VQE echo cancellation ======================== */

static U32 g_u32EchoPrefill;
static U32 g_u32EchoDelay;  /* echo delay in playback samples */
static U32 g_u32EchoRateA;  /* capture rate */
static U32 g_u32EchoRateB;  /* playback rate */
static U32 g_u32EchoPeriodB; /* playback frame points */

static S16 echo_tone(U32 u32Rate, U64 u64Sample) {
    return (S16)(8000.0 * sin(2.0 * TEST_PI * 500.0 * (double)u64Sample / (double)u32Rate));
}

/* Capture source: half of what the speaker played 25 ms earlier. */
static float echo_source(U64 u64Frame, U32 u32Ch) {
    U64 u64T = u64Frame * ((U64)g_u32EchoRateB / g_u32EchoRateA);
    S16 s16Played = 0;

    (VOID)u32Ch;
    if (u64T >= g_u32EchoDelay) {
        U64 u64F = u64T - g_u32EchoDelay;

        if (u64F >= g_u32EchoPrefill) {
            U64 u64Rel = u64F - g_u32EchoPrefill;
            U64 u64J = u64Rel / g_u32EchoPeriodB;
            U64 u64Rem = u64Rel % g_u32EchoPeriodB;

            s16Played = echo_tone(g_u32EchoRateB, u64J * g_u32EchoPeriodB + u64Rem);
        }
    }

    return (float)s16Played * (0.5f / 32768.0f);
}

static double aec_run(U32 u32RateA, U32 u32PeriodA, U32 u32RateB, U32 u32PeriodB, U32 u32DelayB,
    U32 u32Iterations, U32 u32Warmup) {
    AioDevAttrS stAttrA = make_attr(u32RateA, 1, u32PeriodA, FRM_NUM);
    AioDevAttrS stAttrB = make_attr(u32RateB, 1, u32PeriodB, FRM_NUM);
    AiVqeConfigS stVqe;
    U32 i, k;
    double dOutSq = 0.0, dMicSq;
    U32 u32OutSamples = 0;
    S16 as16Out[1024];

    fake_reset();
    g_u32EchoPrefill = FRM_NUM * u32PeriodB;
    g_u32EchoDelay = u32DelayB;
    g_u32EchoRateA = u32RateA;
    g_u32EchoRateB = u32RateB;
    g_u32EchoPeriodB = u32PeriodB;
    fake_capture_set_source(echo_source);
    REQUIRE_EQ(AI_Init(), SYS_ERR_OK);
    REQUIRE_EQ(AO_Init(), SYS_ERR_OK);
    REQUIRE_EQ(AI_SetDevAttr(0, &stAttrA), SYS_ERR_OK);
    REQUIRE_EQ(AO_SetDevAttr(0, &stAttrB), SYS_ERR_OK);
    REQUIRE_EQ(AO_EnableDev(0), SYS_ERR_OK);
    REQUIRE_EQ(AO_EnableChn(0, 0), SYS_ERR_OK);
    REQUIRE_EQ(AI_EnableDev(0), SYS_ERR_OK);

    memset(&stVqe, 0, sizeof(stVqe));
    stVqe.u32OpenMask = AIO_VQE_MASK_AEC;
    REQUIRE_EQ(AI_SetVqeAttr(0, 0, 0, 0, &stVqe), SYS_ERR_OK);
    REQUIRE_EQ(AI_EnableChn(0, 0), SYS_ERR_OK);
    REQUIRE_EQ(AI_EnableVqe(0, 0), SYS_ERR_OK);

    for (i = 0; i < u32Iterations; i++) {
        AudioFrameS stOut;
        S16 as16In[1024];
        AudioFrameS stFrame;

        for (k = 0; k < u32PeriodB; k++)
            as16In[k] = echo_tone(u32RateB, (U64)i * u32PeriodB + k);
        stOut = make_frame((U8 *)as16In, u32RateB, 1, u32PeriodB);
        REQUIRE_EQ(AO_SendFrame(0, 0, &stOut, AIO_NO_BLOCK), SYS_ERR_OK);
        REQUIRE(fake_playback_advance(1));
        REQUIRE(fake_capture_advance(1));
        for (;;) {
            S32 ret = AI_GetFrame(0, 0, &stFrame, NULL, AIO_NO_BLOCK);

            if (ret != SYS_ERR_OK)
                break;
            if (i >= u32Warmup) {
                for (k = 0; k < u32PeriodA; k++) {
                    as16Out[k] = frame_s16(&stFrame, k, 0);
                    dOutSq += (double)as16Out[k] * as16Out[k];
                    u32OutSamples++;
                }
            }
            REQUIRE_EQ(AI_ReleaseFrame(0, 0, &stFrame, NULL), SYS_ERR_OK);
        }
    }
    REQUIRE_EQ(AI_DisableVqe(0, 0), SYS_ERR_OK);
    REQUIRE_EQ(AI_DisableChn(0, 0), SYS_ERR_OK);
    REQUIRE_EQ(AI_DisableDev(0), SYS_ERR_OK);
    REQUIRE_EQ(AO_DisableChn(0, 0), SYS_ERR_OK);
    REQUIRE_EQ(AO_DisableDev(0), SYS_ERR_OK);
    REQUIRE_EQ(AI_DeInit(), SYS_ERR_OK);
    REQUIRE_EQ(AO_DeInit(), SYS_ERR_OK);

    REQUIRE(u32OutSamples > 0);
    /* The microphone signal is half of an 8000 amplitude tone. */
    dMicSq = 0.25 * 8000.0 * 8000.0 / 2.0;

    return 10.0 * log10(dMicSq / (dOutSq / u32OutSamples + 1e-9));
}

static void test_aec_vqe(void) {
    double dErle;

    /* Same rate both ways: the echo is cancelled by more than 15 dB. */
    dErle = aec_run(RATE, PERIOD, RATE, PERIOD, 400, 260, 80);
    REQUIRE(dErle > 15.0);

    /* 48 kHz playback, 16 kHz capture: the reference is resampled. */
    dErle = aec_run(16000, 320, 48000, 960, 1200, 260, 80);
    REQUIRE(dErle > 10.0);
}


/* ======================== Decoder non-blocking recovery ======================== */

/*
 * P1 ao.c:2956 — After the send queue fills up, non-blocking sends keep
 * flowing once the playback thread drains frames, without any Drain or
 * end-of-stream call.  ao_chn_pop pumps the decoder, so every played period
 * admits exactly one more packet.
 */
static void test_ao_decoder_nonblock_recovery(void) {
    AoDecChnAttrS stAttr;
    U8 au8Buf[PERIOD];
    AudioStreamS stStream;
    AoChnStateS stStat;
    U32 i;

    REQUIRE_EQ(ao_up(RATE, 1, PERIOD, FRM_NUM), SYS_ERR_OK);
    REQUIRE_EQ(AO_EnableChn(0, 0), SYS_ERR_OK);
    memset(&stAttr, 0, sizeof(stAttr));
    stAttr.eCodecType = AUDIO_CODEC_G711A;
    stAttr.eMode = AO_DEC_MODE_PACK;
    REQUIRE_EQ(AO_EnableDecChn(0, 0, &stAttr), SYS_ERR_OK);

    for (i = 0; i < PERIOD; i++)
        au8Buf[i] = aio_g711_alaw_encode((S16)(i * 5));
    memset(&stStream, 0, sizeof(stStream));
    stStream.pu8Data = au8Buf;
    stStream.u32Len = PERIOD;

    /* Fill the send queue (16 frames). */
    for (i = 0; i < 16; i++)
        REQUIRE_EQ(AO_SendStream(0, 0, &stStream, MPP_TRUE), SYS_ERR_OK);
    REQUIRE_EQ(AO_QueryChnStat(0, 0, &stStat), SYS_ERR_OK);
    REQUIRE_EQ(stStat.u32ChnBusyNum, 16);

    /* Packet 17 decodes into the stage; packet 18 lands in the decoder input
     * buffer: the state that used to wedge every further non-blocking send. */
    REQUIRE_EQ(AO_SendStream(0, 0, &stStream, MPP_FALSE), SYS_ERR_OK);
    REQUIRE_EQ(AO_SendStream(0, 0, &stStream, MPP_FALSE), SYS_ERR_OK);

    /* Recovery: each played period frees room for one more packet, with no
     * drain and no end-of-stream anywhere in this loop. */
    for (i = 0; i < 8; i++) {
        REQUIRE(fake_playback_advance(1));
        REQUIRE_EQ(AO_SendStream(0, 0, &stStream, MPP_FALSE), SYS_ERR_OK);
        REQUIRE_EQ(AO_QueryChnStat(0, 0, &stStat), SYS_ERR_OK);
        REQUIRE(stStat.u32ChnBusyNum > 0);
    }

    REQUIRE_EQ(AO_ClearChnBuf(0, 0), SYS_ERR_OK);
    REQUIRE_EQ(AO_DisableDecChn(0, 0), SYS_ERR_OK);
    REQUIRE_EQ(AO_DisableChn(0, 0), SYS_ERR_OK);
    ao_down();
}

/* ======================== Decoder PTS not set by rejected packet ======================== */

/*
 * P2 ao.c:2814 — A packet rejected before any data is accepted must not
 * anchor the playback PTS: the next valid packet anchors it instead.
 */
static void test_ao_decoder_pts_on_reject(void) {
    AoDecChnAttrS stAttr;
    U8 au8Buf[5000];
    U8 au8Good[PERIOD];
    AudioStreamS stStream;
    AoPlaybackPositionS stPos;
    U32 i;

    REQUIRE_EQ(ao_up(RATE, 1, PERIOD, FRM_NUM), SYS_ERR_OK);
    REQUIRE_EQ(AO_EnableChn(0, 0), SYS_ERR_OK);
    memset(&stAttr, 0, sizeof(stAttr));
    stAttr.eCodecType = AUDIO_CODEC_G711A;
    stAttr.eMode = AO_DEC_MODE_PACK;
    REQUIRE_EQ(AO_EnableDecChn(0, 0, &stAttr), SYS_ERR_OK);

    for (i = 0; i < PERIOD; i++)
        au8Good[i] = aio_g711_alaw_encode((S16)(i * 3));

    /* Oversized packet: rejected with INVAL, nothing consumed; PTS=100 must
     * not be committed. */
    memset(au8Buf, 0, sizeof(au8Buf));
    memset(&stStream, 0, sizeof(stStream));
    stStream.pu8Data = au8Buf;
    stStream.u32Len = sizeof(au8Buf);
    stStream.u64PTS = 100;
    REQUIRE_EQ(AO_SendStream(0, 0, &stStream, MPP_TRUE), SYS_ERR_INVAL);

    /* Valid packet with PTS=700 anchors playback instead. */
    stStream.pu8Data = au8Good;
    stStream.u32Len = PERIOD;
    stStream.u64PTS = 700;
    REQUIRE_EQ(AO_SendStream(0, 0, &stStream, MPP_TRUE), SYS_ERR_OK);

    REQUIRE(fake_playback_advance(FRM_NUM + 1));
    REQUIRE_EQ(AO_DrainChn(0, 0, 1000), SYS_ERR_OK);

    REQUIRE_EQ(AO_QueryPlaybackPosition(0, 0, &stPos), SYS_ERR_OK);
    REQUIRE(stPos.u64PlayedPTS >= 700 && stPos.u64PlayedPTS < 1000);

    REQUIRE_EQ(AO_DisableDecChn(0, 0), SYS_ERR_OK);
    REQUIRE_EQ(AO_DisableChn(0, 0), SYS_ERR_OK);
    ao_down();
}

/* ======================== AEC reference track/gain ======================== */

/*
 * P1 ao.c:1099 — The AEC reference must carry the device-level track mode
 * and gain: muted playback publishes an all-zero reference, and a BOTH_RIGHT
 * track publishes the right channel on both reference channels.
 */
static void test_aec_ref_track_gain(void) {
    AioDevAttrS stAttr2ch = make_attr(RATE, 2, PERIOD, FRM_NUM);
    AudioFrameS stFrame;
    AecFrameS stAec;
    AudioFrameS stOut;
    int16_t as16Both[PERIOD * 2];
    AudioFadeS stFade;
    BOOL bHit;
    U32 j, k;

    fake_reset();
    REQUIRE_EQ(AI_Init(), SYS_ERR_OK);
    REQUIRE_EQ(AO_Init(), SYS_ERR_OK);
    REQUIRE_EQ(AI_SetDevAttr(0, &stAttr2ch), SYS_ERR_OK);
    REQUIRE_EQ(AO_SetDevAttr(0, &stAttr2ch), SYS_ERR_OK);
    REQUIRE_EQ(AI_EnableDev(0), SYS_ERR_OK);
    REQUIRE_EQ(AO_EnableDev(0), SYS_ERR_OK);
    REQUIRE_EQ(AO_EnableChn(0, 0), SYS_ERR_OK);
    REQUIRE_EQ(AI_EnableAecRef(0, 0, 0, 0), SYS_ERR_OK);
    REQUIRE_EQ(AI_EnableChn(0, 0), SYS_ERR_OK);

    for (j = 0; j < PERIOD; j++) {
        as16Both[j * 2] = 1000;
        as16Both[j * 2 + 1] = -1000;
    }
    stOut = make_frame((U8 *)as16Both, RATE, 2, PERIOD);
    memset(&stFade, 0, sizeof(stFade));

    /* Muted device: every published reference period must be zero. */
    REQUIRE_EQ(AO_SetMute(0, MPP_TRUE, &stFade), SYS_ERR_OK);
    bHit = MPP_FALSE;
    for (k = 0; k < 40 && !bHit; k++) {
        REQUIRE_EQ(AO_SendFrame(0, 0, &stOut, AIO_NO_BLOCK), SYS_ERR_OK);
        REQUIRE(fake_playback_advance(1));
        REQUIRE(fake_capture_advance(1));
        memset(&stAec, 0xAA, sizeof(stAec));
        REQUIRE_EQ(AI_GetFrame(0, 0, &stFrame, &stAec, AIO_NO_BLOCK), SYS_ERR_OK);
        if (stAec.bValid) {
            int16_t as16Ref[PERIOD * 2];

            memcpy(as16Ref, stAec.stRefFrame.pu8Data, sizeof(as16Ref));
            for (j = 0; j < PERIOD * 2u; j++)
                REQUIRE_EQ(as16Ref[j], 0);
            REQUIRE_EQ(AI_ReleaseFrame(0, 0, &stFrame, &stAec), SYS_ERR_OK);
            bHit = MPP_TRUE;
        } else {
            REQUIRE_EQ(AI_ReleaseFrame(0, 0, &stFrame, NULL), SYS_ERR_OK);
        }
    }
    REQUIRE(bHit == MPP_TRUE);

    /* BOTH_RIGHT track: both reference channels carry the right value.
     * Skip all-zero reference periods (silence / underrun) which carry
     * no channel data to verify. */
    REQUIRE_EQ(AO_SetMute(0, MPP_FALSE, &stFade), SYS_ERR_OK);
    REQUIRE_EQ(AO_SetTrackMode(0, AUDIO_TRACK_BOTH_RIGHT), SYS_ERR_OK);
    bHit = MPP_FALSE;
    for (k = 0; k < 40 && !bHit; k++) {
        REQUIRE_EQ(AO_SendFrame(0, 0, &stOut, AIO_NO_BLOCK), SYS_ERR_OK);
        REQUIRE(fake_playback_advance(1));
        REQUIRE(fake_capture_advance(1));
        memset(&stAec, 0xAA, sizeof(stAec));
        REQUIRE_EQ(AI_GetFrame(0, 0, &stFrame, &stAec, AIO_NO_BLOCK), SYS_ERR_OK);
        if (stAec.bValid) {
            int16_t as16Ref[PERIOD * 2];

            memcpy(as16Ref, stAec.stRefFrame.pu8Data, sizeof(as16Ref));
            /* Only verify periods that actually carried our audio frame; a
             * silence/underrun period from the queue being empty is all zeros
             * and does not exercise the track-mode path. */
            if (as16Ref[1] != 0) {
                for (j = 0; j < PERIOD; j++) {
                    REQUIRE_EQ(as16Ref[j * 2], -1000);
                    REQUIRE_EQ(as16Ref[j * 2 + 1], -1000);
                }
                REQUIRE_EQ(AI_ReleaseFrame(0, 0, &stFrame, &stAec), SYS_ERR_OK);
                bHit = MPP_TRUE;
            } else {
                REQUIRE_EQ(AI_ReleaseFrame(0, 0, &stFrame, &stAec), SYS_ERR_OK);
            }
        } else {
            REQUIRE_EQ(AI_ReleaseFrame(0, 0, &stFrame, NULL), SYS_ERR_OK);
        }
    }
    REQUIRE(bHit == MPP_TRUE);

    REQUIRE_EQ(AI_DisableChn(0, 0), SYS_ERR_OK);
    REQUIRE_EQ(AO_DisableChn(0, 0), SYS_ERR_OK);
    REQUIRE_EQ(AI_DisableDev(0), SYS_ERR_OK);
    REQUIRE_EQ(AO_DisableDev(0), SYS_ERR_OK);
    REQUIRE_EQ(AI_DeInit(), SYS_ERR_OK);
    REQUIRE_EQ(AO_DeInit(), SYS_ERR_OK);
}

int main(void) {
    RUN(test_ai_encoder_register);
    RUN(test_ai_encoder_builtin);
    RUN(test_ai_encoder_codecs);
    RUN(test_ai_encoder_queue);
    RUN(test_ao_decoder_register);
    RUN(test_ao_decoder_codecs);
    RUN(test_ao_decoder_plugin);
    RUN(test_ao_decoder_eos);
    RUN(test_ao_decoder_stream_rules);
    RUN(test_aec_ref);
    RUN(test_aec_vqe);
    RUN(test_ao_decoder_nonblock_recovery);
    RUN(test_ao_decoder_pts_on_reject);
    RUN(test_aec_ref_track_gain);
    printf("all media tests passed\n");

    return 0;
}
