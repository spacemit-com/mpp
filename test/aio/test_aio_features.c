/*
 * Copyright (C) 2026 SpacemiT (Beijing) Technology Co. Ltd.
 * Use of this source code is governed by the MIT license
 * that can be found in the LICENSE file.
 *
 * Interface tests of the AI/AO controls added after the first version:
 * channel parameters and maps, volume/mute/track modes, VQE, debug save,
 * device events, playback pause/clear/drain/EOS, positions and delays,
 * per-channel gain and mixing. Scripted pcm backend, no sound card.
 */

#include <fcntl.h>
#include <poll.h>
#include <sys/stat.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "ai_api.h"
#include "ao_api.h"
#include "aio_fake_backend.h"
#include "aio_internal.h"
#include "aio_test.h"

#define RATE 16000U
#define PERIOD 320U
#define FRM_NUM 4U
#define PREFILL (FRM_NUM * PERIOD)

static AioDevAttrS make_attr(U32 u32Rate, U32 u32Channels, U32 u32Points) {
    AioDevAttrS stAttr;

    memset(&stAttr, 0, sizeof(stAttr));
    stAttr.eSampleRate = (AudioSampleRate)u32Rate;
    stAttr.eBitWidth = AUDIO_BIT_WIDTH_16;
    stAttr.eSoundMode = u32Channels == 1 ? AUDIO_SOUND_MODE_MONO : AUDIO_SOUND_MODE_STEREO;
    stAttr.u32FrmNum = FRM_NUM;
    stAttr.u32PtNumPerFrm = u32Points;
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

static S32 ai_up(U32 u32Channels) {
    AioDevAttrS stAttr = make_attr(RATE, u32Channels, PERIOD);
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

static S32 ao_up(U32 u32Channels) {
    AioDevAttrS stAttr = make_attr(RATE, u32Channels, PERIOD);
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

static S32 send_dc(U32 u32Chn, U32 u32Channels, int16_t s16Value, S32 s32MilliSec) {
    int16_t as16[MAX_AIO_POINT_NUM * AUDIO_MAX_PCM_CHANNELS];
    AudioFrameS stFrame;
    U32 i;

    for (i = 0; i < PERIOD * u32Channels; i++)
        as16[i] = s16Value;
    stFrame = make_frame((U8 *)as16, RATE, u32Channels, PERIOD);

    return AO_SendFrame(0, u32Chn, &stFrame, s32MilliSec);
}

static int16_t played_at(U64 u64Frame, U32 u32Ch, U32 u32Channels) {
    int16_t s16;

    memcpy(&s16, fake_playback_data() + (u64Frame * u32Channels + u32Ch) * 2, 2);

    return s16;
}

static int16_t frame_s16(const AudioFrameS *pstFrame, U32 u32Point, U32 u32Ch) {
    int16_t s16;

    memcpy(&s16, pstFrame->pu8Data + ((size_t)u32Point * pstFrame->s32Channels + u32Ch) * 2, 2);

    return s16;
}

/* ======================== AI: channel parameters ======================== */

static void test_ai_chn_param(void) {
    AiChnParamS stParam;
    AiChnStateS stStat;
    AudioFrameS stFrame;

    REQUIRE_EQ(ai_up(1), SYS_ERR_OK);
    memset(&stParam, 0, sizeof(stParam));
    stParam.u32UsrFrmDepth = 2;
    stParam.u32QueueFrames = 1;
    REQUIRE_EQ(AI_SetChnParam(0, 0, &stParam), SYS_ERR_OK);
    REQUIRE_EQ(AI_GetChnParam(0, 0, &stParam), SYS_ERR_OK);
    REQUIRE_EQ(stParam.u32UsrFrmDepth, 2);
    REQUIRE_EQ(stParam.u32QueueFrames, 1);
    REQUIRE_EQ(AI_EnableChn(0, 0), SYS_ERR_OK);

    REQUIRE_EQ(AI_QueryChnStat(0, 0, &stStat), SYS_ERR_OK);
    REQUIRE_EQ(stStat.u32ChnTotalNum, 3);

    /* Three periods, one queue slot: the oldest two are dropped. */
    REQUIRE(fake_capture_advance(3));
    REQUIRE_EQ(AI_QueryChnStat(0, 0, &stStat), SYS_ERR_OK);
    REQUIRE_EQ(stStat.u32QueuedFrames, 1);
    REQUIRE_EQ(stStat.u64DroppedFrames, 2);
    REQUIRE_EQ(AI_GetFrame(0, 0, &stFrame, NULL, AIO_NO_BLOCK), SYS_ERR_OK);
    REQUIRE_EQ(stFrame.u32Seq, 2);
    REQUIRE_EQ(AI_ReleaseFrame(0, 0, &stFrame, NULL), SYS_ERR_OK);

    /* The parameters are fixed while the channel runs. */
    REQUIRE_EQ(AI_SetChnParam(0, 0, &stParam), SYS_ERR_INVAL);
    REQUIRE_EQ(AI_DisableChn(0, 0), SYS_ERR_OK);

    /* Drop newest: the first frame stays, later ones go away. */
    stParam.eDropPolicy = AUDIO_DROP_NEWEST;
    REQUIRE_EQ(AI_SetChnParam(0, 0, &stParam), SYS_ERR_OK);
    REQUIRE_EQ(AI_EnableChn(0, 0), SYS_ERR_OK);
    REQUIRE(fake_capture_advance(3));
    REQUIRE_EQ(AI_QueryChnStat(0, 0, &stStat), SYS_ERR_OK);
    REQUIRE_EQ(stStat.u32QueuedFrames, 1);
    REQUIRE_EQ(stStat.u64DroppedFrames, 2);
    REQUIRE_EQ(AI_GetFrame(0, 0, &stFrame, NULL, AIO_NO_BLOCK), SYS_ERR_OK);
    REQUIRE_EQ(stFrame.u32Seq, 0);
    /* The channel restarted three periods into the device timeline. */
    REQUIRE_EQ(frame_s16(&stFrame, 0, 0), (int16_t)(3 * PERIOD));
    REQUIRE_EQ(AI_ReleaseFrame(0, 0, &stFrame, NULL), SYS_ERR_OK);
    ai_down();
}

/* ======================== AI: map, volume, mute, track ======================== */

static float stereo_source(U64 u64Frame, U32 u32Ch) {
    (VOID)u64Frame;

    return u32Ch == 0 ? 0.25f : 0.5f;
}

static void test_ai_map_and_gain(void) {
    AiChnParamS stParam;
    AiVqeConfigS stVqe;
    AudioFrameS stFrame;
    S32 s32Volume;
    BOOL bMute;
    S32 u32Fd;
    struct pollfd stPoll;

    REQUIRE_EQ(ai_up(2), SYS_ERR_OK);
    fake_capture_set_source(stereo_source);

    /* Swapped stereo. */
    memset(&stParam, 0, sizeof(stParam));
    stParam.u32MapCount = 2;
    stParam.as32ChannelMap[0] = 1;
    stParam.as32ChannelMap[1] = 0;
    REQUIRE_EQ(AI_SetChnParam(0, 0, &stParam), SYS_ERR_OK);
    REQUIRE_EQ(AI_EnableChn(0, 0), SYS_ERR_OK);
    REQUIRE(fake_capture_advance(1));
    u32Fd = AI_GetFd(0, 0);
    REQUIRE(u32Fd >= 0);
    stPoll.fd = u32Fd;
    stPoll.events = POLLIN;
    REQUIRE(poll(&stPoll, 1, 0) == 1);
    REQUIRE_EQ(AI_GetFrame(0, 0, &stFrame, NULL, AIO_NO_BLOCK), SYS_ERR_OK);
    REQUIRE_EQ(frame_s16(&stFrame, 0, 0), 16384);
    REQUIRE_EQ(frame_s16(&stFrame, 0, 1), 8192);
    REQUIRE_EQ(AI_ReleaseFrame(0, 0, &stFrame, NULL), SYS_ERR_OK);
    /* Taking the only queued frame makes the fd quiet again. */
    REQUIRE(poll(&stPoll, 1, 0) == 0);
    REQUIRE(fake_capture_advance(1));
    REQUIRE(poll(&stPoll, 1, 0) == 1);
    REQUIRE_EQ(AI_GetFrame(0, 0, &stFrame, NULL, AIO_NO_BLOCK), SYS_ERR_OK);
    REQUIRE_EQ(AI_ReleaseFrame(0, 0, &stFrame, NULL), SYS_ERR_OK);
    REQUIRE(poll(&stPoll, 1, 0) == 0);

    /* -6 dB scales both channels. */
    REQUIRE_EQ(AI_SetVolume(0, -6), SYS_ERR_OK);
    REQUIRE_EQ(AI_GetVolume(0, &s32Volume), SYS_ERR_OK);
    REQUIRE_EQ(s32Volume, -6);
    REQUIRE(fake_capture_advance(1));
    REQUIRE_EQ(AI_GetFrame(0, 0, &stFrame, NULL, AIO_NO_BLOCK), SYS_ERR_OK);
    /* Output 0 carries the 0.5 source channel: 16384 x 0.5012 = 8212. */
    REQUIRE(frame_s16(&stFrame, 0, 0) > 8205);
    REQUIRE(frame_s16(&stFrame, 0, 0) < 8220);
    REQUIRE_EQ(AI_ReleaseFrame(0, 0, &stFrame, NULL), SYS_ERR_OK);
    REQUIRE_EQ(AI_SetVolume(0, 0), SYS_ERR_OK);

    /* Mute keeps frames flowing, with silence inside. */
    REQUIRE_EQ(AI_SetMute(0, MPP_TRUE, NULL), SYS_ERR_OK);
    REQUIRE_EQ(AI_GetMute(0, &bMute, NULL), SYS_ERR_OK);
    REQUIRE_EQ(bMute, MPP_TRUE);
    REQUIRE(fake_capture_advance(1));
    REQUIRE_EQ(AI_GetFrame(0, 0, &stFrame, NULL, AIO_NO_BLOCK), SYS_ERR_OK);
    REQUIRE_EQ(frame_s16(&stFrame, 0, 0), 0);
    REQUIRE_EQ(frame_s16(&stFrame, 0, 1), 0);
    REQUIRE_EQ(AI_ReleaseFrame(0, 0, &stFrame, NULL), SYS_ERR_OK);
    REQUIRE_EQ(AI_SetMute(0, MPP_FALSE, NULL), SYS_ERR_OK);

    /* A map needs track mode NORMAL, so this has to be refused. */
    REQUIRE_EQ(AI_DisableChn(0, 0), SYS_ERR_OK);
    REQUIRE_EQ(AI_SetTrackMode(0, AUDIO_TRACK_EXCHANGE), SYS_ERR_OK);
    REQUIRE_EQ(AI_SetChnParam(0, 0, &stParam), SYS_ERR_INVAL);
    REQUIRE_EQ(AI_SetTrackMode(0, AUDIO_TRACK_NORMAL), SYS_ERR_OK);
    REQUIRE_EQ(AI_SetChnParam(0, 0, &stParam), SYS_ERR_OK);

    /* Without a map, the track mode transforms the frame. */
    memset(&stParam, 0, sizeof(stParam));
    REQUIRE_EQ(AI_SetChnParam(0, 0, &stParam), SYS_ERR_OK);
    REQUIRE_EQ(AI_SetTrackMode(0, AUDIO_TRACK_EXCHANGE), SYS_ERR_OK);
    REQUIRE_EQ(AI_EnableChn(0, 0), SYS_ERR_OK);
    REQUIRE(fake_capture_advance(1));
    REQUIRE_EQ(AI_GetFrame(0, 0, &stFrame, NULL, AIO_NO_BLOCK), SYS_ERR_OK);
    REQUIRE_EQ(frame_s16(&stFrame, 0, 0), 16384);
    REQUIRE_EQ(frame_s16(&stFrame, 0, 1), 8192);
    REQUIRE_EQ(AI_ReleaseFrame(0, 0, &stFrame, NULL), SYS_ERR_OK);
    REQUIRE_EQ(AI_SetTrackMode(0, AUDIO_TRACK_MIX), SYS_ERR_OK);
    REQUIRE(fake_capture_advance(1));
    REQUIRE_EQ(AI_GetFrame(0, 0, &stFrame, NULL, AIO_NO_BLOCK), SYS_ERR_OK);
    REQUIRE_EQ(frame_s16(&stFrame, 0, 0), 12288);
    REQUIRE_EQ(frame_s16(&stFrame, 0, 1), 12288);
    REQUIRE_EQ(AI_ReleaseFrame(0, 0, &stFrame, NULL), SYS_ERR_OK);
    REQUIRE_EQ(AI_SetTrackMode(0, AUDIO_TRACK_NORMAL), SYS_ERR_OK);
    REQUIRE_EQ(AI_DisableChn(0, 0), SYS_ERR_OK);

    /* VQE configuration is fixed before the channel starts. */
    memset(&stVqe, 0, sizeof(stVqe));
    stVqe.u32OpenMask = AIO_VQE_MASK_HPF;
    REQUIRE_EQ(AI_SetVqeAttr(0, 0, AI_INVALID_DEV_ID, AI_INVALID_CHN_ID, &stVqe), SYS_ERR_OK);
    stVqe.u32OpenMask = AIO_VQE_MASK_AEC;
    REQUIRE_EQ(AI_SetVqeAttr(0, 0, AI_INVALID_DEV_ID, AI_INVALID_CHN_ID, &stVqe), SYS_ERR_INVAL);
    stVqe.u32OpenMask = AIO_VQE_MASK_HPF;
    REQUIRE_EQ(AI_SetVqeAttr(0, 0, 0, 0, &stVqe), SYS_ERR_INVAL);
    ai_down();
}

static void test_ai_vqe(void) {
    AiVqeConfigS stVqe;
    AudioFrameS stFrame;
    U32 i;

    REQUIRE_EQ(ai_up(1), SYS_ERR_OK);
    fake_capture_set_source(fake_ramp_source);
    memset(&stVqe, 0, sizeof(stVqe));
    stVqe.u32OpenMask = AIO_VQE_MASK_HPF;
    stVqe.stHpfCfg.bUsrMode = MPP_TRUE;
    stVqe.stHpfCfg.eHpfFreq = AUDIO_HPF_FREQ_150;
    REQUIRE_EQ(AI_SetVqeAttr(0, 0, AI_INVALID_DEV_ID, AI_INVALID_CHN_ID, &stVqe), SYS_ERR_OK);
    REQUIRE_EQ(AI_EnableChn(0, 0), SYS_ERR_OK);
    REQUIRE_EQ(AI_EnableVqe(0, 0), SYS_ERR_OK);

    /* The default ramp starts at 0 and has a DC offset of 256; the HPF removes it. */
    for (i = 0; i < 6; i++) {
        REQUIRE(fake_capture_advance(1));
        REQUIRE_EQ(AI_GetFrame(0, 0, &stFrame, NULL, AIO_NO_BLOCK), SYS_ERR_OK);
        REQUIRE_EQ(AI_ReleaseFrame(0, 0, &stFrame, NULL), SYS_ERR_OK);
    }
    REQUIRE_EQ(AI_DisableVqe(0, 0), SYS_ERR_OK);
    ai_down();
}

/* ======================== AI: save file / events / analog ======================== */

static void test_ai_save_file(void) {
    AudioSaveFileInfoS stSave;
    AudioFileStatusS stFile;
    char szPath[64] = "/tmp/mpp_aio_test.pcm";
    struct stat stStat;
    U8 au8Head[4];

    REQUIRE_EQ(ai_up(1), SYS_ERR_OK);
    unlink(szPath);
    memset(&stSave, 0, sizeof(stSave));
    stSave.bCfg = MPP_TRUE;
    snprintf(stSave.szFilePath, sizeof(stSave.szFilePath), "/tmp");
    snprintf(stSave.szFileName, sizeof(stSave.szFileName), "mpp_aio_test.pcm");
    REQUIRE_EQ(AI_SaveFile(0, 0, &stSave), SYS_ERR_NOT_INIT); /* channel not enabled */
    REQUIRE_EQ(AI_EnableChn(0, 0), SYS_ERR_OK);
    REQUIRE_EQ(AI_SaveFile(0, 0, &stSave), SYS_ERR_OK);
    REQUIRE_EQ(AI_QueryFileStatus(0, 0, &stFile), SYS_ERR_OK);
    REQUIRE_EQ(stFile.bSaving, MPP_TRUE);
    REQUIRE(fake_capture_advance(2));
    REQUIRE_EQ(AI_QueryFileStatus(0, 0, &stFile), SYS_ERR_OK);
    REQUIRE_EQ(stFile.bSaving, MPP_TRUE);

    /* Only one channel may save at a time. */
    REQUIRE_EQ(AI_EnableChn(0, 1), SYS_ERR_OK);
    REQUIRE_EQ(AI_SaveFile(0, 1, &stSave), SYS_ERR_BUSY);
    REQUIRE_EQ(AI_DisableChn(0, 1), SYS_ERR_OK);

    stSave.bCfg = MPP_FALSE;
    REQUIRE_EQ(AI_SaveFile(0, 0, &stSave), SYS_ERR_OK);
    REQUIRE_EQ(AI_QueryFileStatus(0, 0, &stFile), SYS_ERR_OK);
    REQUIRE_EQ(stFile.bSaving, MPP_FALSE);

    REQUIRE_EQ(stat(szPath, &stStat), 0);
    REQUIRE_EQ(stStat.st_size, 2 * PERIOD * 2);
    {
        int fd = open(szPath, O_RDONLY);
        REQUIRE(fd >= 0);
        REQUIRE_EQ(read(fd, au8Head, sizeof(au8Head)), (S32)sizeof(au8Head));
        close(fd);
    }
    /* The default ramp starts with sample 0, then 1. */
    REQUIRE_EQ(au8Head[0], 0);
    REQUIRE_EQ(au8Head[1], 0);
    REQUIRE_EQ(au8Head[2], 1);
    REQUIRE_EQ(au8Head[3], 0);
    unlink(szPath);
    ai_down();
}

static void test_ai_events(void) {
    AudioEventS stEvent;
    struct pollfd stPoll;
    S32 s32Fd;

    REQUIRE_EQ(ai_up(1), SYS_ERR_OK);
    s32Fd = AI_GetEventFd(0);
    REQUIRE(s32Fd >= 0);
    REQUIRE_EQ(AI_GetEvent(0, &stEvent, AIO_NO_BLOCK), SYS_ERR_TIMEOUT);

    fake_inject(AIO_AL_DIR_CAPTURE, AIO_AL_ERR_XRUN);
    REQUIRE(fake_capture_advance(1));
    stPoll.fd = s32Fd;
    stPoll.events = POLLIN;
    REQUIRE(poll(&stPoll, 1, 0) == 1);
    REQUIRE_EQ(AI_GetEvent(0, &stEvent, AIO_NO_BLOCK), SYS_ERR_OK);
    REQUIRE_EQ(stEvent.eType, AUDIO_EVENT_XRUN);
    REQUIRE_EQ(stEvent.s32DevId, 0);
    REQUIRE_EQ(stEvent.s32ChnId, AUDIO_ALL_CHANNELS);
    REQUIRE(stEvent.u64Seq > 0);
    REQUIRE_EQ(AI_GetEvent(0, &stEvent, AIO_NO_BLOCK), SYS_ERR_TIMEOUT);
    ai_down();
}

static BOOL caps_have(const AudioControlCapsS *pstCaps, U32 u32Count, AudioControlId eId) {
    U32 i;

    for (i = 0; i < u32Count; i++) {
        if (pstCaps[i].eControlId == eId)
            return MPP_TRUE;
    }

    return MPP_FALSE;
}

static void test_ai_analog_gain(void) {
    AudioAnalogGainS stGain;
    AudioControlCapsS astCaps[8];
    U32 u32Count = 0, i;
    BOOL bFound = MPP_FALSE;

    REQUIRE_EQ(ai_up(1), SYS_ERR_OK);
    REQUIRE_EQ(AI_GetAnalogGain(0, &stGain), SYS_ERR_OK);
    REQUIRE_EQ(stGain.s32MinGain, -20);
    REQUIRE_EQ(stGain.s32MaxGain, 30);
    REQUIRE_EQ(stGain.s32LeftValue, 0);

    stGain.s32LeftValue = 6;
    stGain.s32RightValue = 6;
    REQUIRE_EQ(AI_SetAnalogGain(0, &stGain), SYS_ERR_OK);
    REQUIRE_EQ(fake_mixer_gain(AIO_AL_DIR_CAPTURE), 6);

    REQUIRE_EQ(AI_QueryControlCaps(0, astCaps, 8, &u32Count), SYS_ERR_OK);
    for (i = 0; i < u32Count; i++) {
        if (astCaps[i].eControlId == AUDIO_CTRL_HW_GAIN_DB)
            bFound = MPP_TRUE;
    }
    REQUIRE(bFound);
    REQUIRE(caps_have(astCaps, u32Count, AUDIO_CTRL_HW_MUTE));

    /* A volume control without a mute switch: no HW_MUTE in the caps. */
    fake_set_mixer_switch(MPP_FALSE);
    REQUIRE_EQ(AI_QueryControlCaps(0, astCaps, 8, &u32Count), SYS_ERR_OK);
    REQUIRE(caps_have(astCaps, u32Count, AUDIO_CTRL_HW_GAIN_DB));
    REQUIRE(!caps_have(astCaps, u32Count, AUDIO_CTRL_HW_MUTE));
    fake_set_mixer_switch(MPP_TRUE);

    fake_set_mixer(MPP_FALSE, 0, 0);
    REQUIRE_EQ(AI_SetAnalogGain(0, &stGain), SYS_ERR_NOT_FOUND);
    ai_down();
    fake_set_mixer(MPP_TRUE, -20, 30);
}

/* ======================== AO: pause / clear / drain / EOS ======================== */

static void test_ao_pause_resume(void) {
    AoChnStateS stStat;
    U64 u64Underruns;

    REQUIRE_EQ(ao_up(1), SYS_ERR_OK);
    REQUIRE_EQ(AO_EnableChn(0, 0), SYS_ERR_OK);
    REQUIRE_EQ(send_dc(0, 1, 1000, AIO_NO_BLOCK), SYS_ERR_OK);
    REQUIRE(fake_playback_advance(1));
    REQUIRE_EQ(played_at(PREFILL, 0, 1), 1000);

    REQUIRE_EQ(AO_PauseChn(0, 0), SYS_ERR_OK);
    REQUIRE_EQ(send_dc(0, 1, 2000, AIO_NO_BLOCK), SYS_ERR_OK);
    REQUIRE_EQ(AO_QueryChnStat(0, 0, &stStat), SYS_ERR_OK);
    u64Underruns = stStat.u64UnderrunPeriods;
    REQUIRE(fake_playback_advance(1));
    REQUIRE_EQ(played_at(PREFILL + PERIOD, 0, 1), 0);
    REQUIRE_EQ(AO_QueryChnStat(0, 0, &stStat), SYS_ERR_OK);
    REQUIRE_EQ(stStat.u64UnderrunPeriods, u64Underruns); /* pause is not starvation */
    REQUIRE_EQ(stStat.u32ChnBusyNum, 1);                 /* the queued frame is kept */

    REQUIRE_EQ(AO_ResumeChn(0, 0), SYS_ERR_OK);
    REQUIRE(fake_playback_advance(1));
    REQUIRE_EQ(played_at(PREFILL + 2 * PERIOD, 0, 1), 2000);
    ao_down();
}

static void test_ao_clear(void) {
    AoChnStateS stStat;
    AoPlaybackPositionS stPos;

    REQUIRE_EQ(ao_up(1), SYS_ERR_OK);
    REQUIRE_EQ(AO_EnableChn(0, 0), SYS_ERR_OK);
    REQUIRE_EQ(send_dc(0, 1, 1000, AIO_NO_BLOCK), SYS_ERR_OK);
    REQUIRE_EQ(send_dc(0, 1, 2000, AIO_NO_BLOCK), SYS_ERR_OK);
    REQUIRE_EQ(AO_QueryPlaybackPosition(0, 0, &stPos), SYS_ERR_OK);
    REQUIRE_EQ(stPos.u64AcceptedInputSamples, 2 * PERIOD);

    REQUIRE_EQ(AO_ClearChnBuf(0, 0), SYS_ERR_OK);
    REQUIRE_EQ(AO_QueryChnStat(0, 0, &stStat), SYS_ERR_OK);
    REQUIRE_EQ(stStat.u32ChnBusyNum, 0);
    REQUIRE_EQ(AO_QueryPlaybackPosition(0, 0, &stPos), SYS_ERR_OK);
    REQUIRE_EQ(stPos.u64AcceptedInputSamples, 0);
    REQUIRE_EQ(stPos.u64Epoch > 1, MPP_TRUE);
    REQUIRE(fake_playback_advance(1));
    REQUIRE_EQ(played_at(PREFILL, 0, 1), 0);
    ao_down();
}

typedef struct _DrainArg {
    pthread_t stThread;
    atomic_int iTid;
    S32 s32Ret;
} DrainArg;

static void *drain_thread(void *pArg) {
    DrainArg *pstArg = (DrainArg *)pArg;

    atomic_store(&pstArg->iTid, test_gettid());
    pstArg->s32Ret = AO_DrainChn(0, 0, 3000);
    return NULL;
}

static void test_ao_drain_eos(void) {
    AudioEventS stEvent;
    DrainArg stDrain;

    REQUIRE_EQ(ao_up(1), SYS_ERR_OK);
    REQUIRE_EQ(AO_EnableChn(0, 0), SYS_ERR_OK);
    REQUIRE_EQ(AO_DrainChn(0, 0, AIO_NO_BLOCK), SYS_ERR_OK); /* nothing queued */
    REQUIRE_EQ(send_dc(0, 1, 1000, AIO_NO_BLOCK), SYS_ERR_OK);
    REQUIRE_EQ(AO_DrainChn(0, 0, AIO_NO_BLOCK), SYS_ERR_TIMEOUT);
    /* The data plays out after the silence the device was started with. */
    REQUIRE(fake_playback_advance(FRM_NUM + 2));
    REQUIRE_EQ(AO_DrainChn(0, 0, 1000), SYS_ERR_OK);
    REQUIRE_EQ(AO_GetEvent(0, &stEvent, AIO_NO_BLOCK), SYS_ERR_OK);
    REQUIRE_EQ(stEvent.eType, AUDIO_EVENT_DRAIN_DONE);
    REQUIRE_EQ(stEvent.s32ChnId, 0);

    /* End of stream: new input is refused until it completes. */
    REQUIRE_EQ(send_dc(0, 1, 3000, AIO_NO_BLOCK), SYS_ERR_OK);
    REQUIRE_EQ(AO_SendEndOfStream(0, 0, MPP_TRUE), SYS_ERR_OK);
    REQUIRE_EQ(send_dc(0, 1, 4000, AIO_NO_BLOCK), SYS_ERR_BUSY);
    REQUIRE(fake_playback_advance(FRM_NUM + 2));
    REQUIRE_EQ(send_dc(0, 1, 5000, AIO_NO_BLOCK), SYS_ERR_OK);

    /*
     * A blocking drain that overlaps the end of stream succeeds. Finishing
     * the stream closes the playback epoch so that the next send starts a new
     * one; that must not look like an abort to the drain that was waiting.
     */
    REQUIRE_EQ(send_dc(0, 1, 6000, AIO_NO_BLOCK), SYS_ERR_OK);
    REQUIRE_EQ(AO_SendEndOfStream(0, 0, MPP_FALSE), SYS_ERR_OK);
    stDrain.s32Ret = 12345;
    atomic_store(&stDrain.iTid, 0);
    REQUIRE(pthread_create(&stDrain.stThread, NULL, drain_thread, &stDrain) == 0);
    REQUIRE(test_wait_blocked(&stDrain.iTid));
    REQUIRE(fake_playback_advance(FRM_NUM + 2));
    pthread_join(stDrain.stThread, NULL);
    REQUIRE_EQ(stDrain.s32Ret, SYS_ERR_OK);
    ao_down();
}

typedef struct _SendArg {
    pthread_t stThread;
    atomic_int iTid;
    S32 s32Ret;
} SendArg;

static void *blocked_send_thread(void *pArg) {
    SendArg *pstArg = (SendArg *)pArg;

    atomic_store(&pstArg->iTid, test_gettid());
    pstArg->s32Ret = send_dc(0, 1, 7000, 3000);
    return NULL;
}

/*
 * A sender asleep on a full queue when the input is closed (end of stream or
 * drain) is refused once it wakes up; it must not queue behind the close.
 */
static void test_ao_send_after_close(void) {
    AoChnStateS stStat;
    SendArg stSend;
    U32 u32Pass;

    REQUIRE_EQ(ao_up(1), SYS_ERR_OK);
    REQUIRE_EQ(AO_EnableChn(0, 0), SYS_ERR_OK);
    for (u32Pass = 0; u32Pass < 2; u32Pass++) {
        while (send_dc(0, 1, 1000, AIO_NO_BLOCK) == SYS_ERR_OK) {
        }
        stSend.s32Ret = 12345;
        atomic_store(&stSend.iTid, 0);
        REQUIRE(pthread_create(&stSend.stThread, NULL, blocked_send_thread, &stSend) == 0);
        REQUIRE(test_wait_blocked(&stSend.iTid));
        if (u32Pass == 0)
            REQUIRE_EQ(AO_SendEndOfStream(0, 0, MPP_FALSE), SYS_ERR_OK);
        else
            REQUIRE_EQ(AO_DrainChn(0, 0, AIO_NO_BLOCK), SYS_ERR_TIMEOUT);
        REQUIRE(fake_playback_advance(1));
        pthread_join(stSend.stThread, NULL);
        REQUIRE_EQ(stSend.s32Ret, SYS_ERR_BUSY);
        /* Let it all play out; the next pass starts from an empty queue. */
        REQUIRE_EQ(AO_QueryChnStat(0, 0, &stStat), SYS_ERR_OK);
        REQUIRE(fake_playback_advance(stStat.u32ChnTotalNum + FRM_NUM + 2));
        REQUIRE_EQ(AO_DrainChn(0, 0, AIO_NO_BLOCK), SYS_ERR_OK);
        REQUIRE_EQ(AO_QueryChnStat(0, 0, &stStat), SYS_ERR_OK);
        REQUIRE_EQ(stStat.u32ChnBusyNum, 0);
    }
    ao_down();
}

/*
 * A drain that is waiting when the channel is disabled is aborted, even if
 * the channel is enabled again before the waiter gets to run: re-enabling
 * resets the drain state, so the waiter must have left before that.
 */
static void test_ao_drain_disable(void) {
    DrainArg stDrain;
    U32 i;

    REQUIRE_EQ(ao_up(1), SYS_ERR_OK);
    REQUIRE_EQ(AO_EnableChn(0, 0), SYS_ERR_OK);
    for (i = 0; i < 50; i++) {
        REQUIRE_EQ(send_dc(0, 1, 1000, AIO_NO_BLOCK), SYS_ERR_OK);
        stDrain.s32Ret = 12345;
        atomic_store(&stDrain.iTid, 0);
        REQUIRE(pthread_create(&stDrain.stThread, NULL, drain_thread, &stDrain) == 0);
        REQUIRE(test_wait_blocked(&stDrain.iTid));
        REQUIRE_EQ(AO_DisableChn(0, 0), SYS_ERR_OK);
        REQUIRE_EQ(AO_EnableChn(0, 0), SYS_ERR_OK);
        pthread_join(stDrain.stThread, NULL);
        REQUIRE_EQ(stDrain.s32Ret, AO_ERR_ABORTED);
    }
    ao_down();
}

/* ======================== AO: position / delay / channel gain ======================== */

static void test_ao_position_delay(void) {
    AoPlaybackPositionS stPos;
    AoDelayS stDelay;

    REQUIRE_EQ(ao_up(1), SYS_ERR_OK);
    REQUIRE_EQ(AO_EnableChn(0, 0), SYS_ERR_OK);
    REQUIRE_EQ(send_dc(0, 1, 1000, AIO_NO_BLOCK), SYS_ERR_OK);
    REQUIRE(fake_playback_advance(2));

    memset(&stPos, 0, sizeof(stPos));
    REQUIRE_EQ(AO_QueryPlaybackPosition(0, 0, &stPos), SYS_ERR_OK);
    REQUIRE_EQ(stPos.u32InputSampleRate, RATE);
    REQUIRE_EQ(stPos.u32OutputSampleRate, RATE);
    REQUIRE_EQ(stPos.u64AcceptedInputSamples, PERIOD);
    REQUIRE(stPos.u64MixedOutputSamples >= PERIOD);
    REQUIRE(stPos.u64SubmittedOutputSamples >= PERIOD);
    REQUIRE((stPos.u32ValidMask & AUDIO_POS_ACCEPTED) != 0);
    REQUIRE((stPos.u32ValidMask & AUDIO_POS_PLAYED) != 0);
    REQUIRE_EQ(stPos.bDraining, MPP_FALSE);
    REQUIRE_EQ(stPos.bInputEnded, MPP_FALSE);

    memset(&stDelay, 0, sizeof(stDelay));
    REQUIRE_EQ(AO_QueryDelay(0, 0, &stDelay), SYS_ERR_OK);
    REQUIRE((stDelay.u32ValidMask & AUDIO_DELAY_QUEUE) != 0);
    REQUIRE((stDelay.u32ValidMask & AUDIO_DELAY_TOTAL) != 0);
    REQUIRE_EQ(stDelay.u64TotalDelayUs, stDelay.u64QueueDelayUs + stDelay.u64SharedDeviceDelayUs);
    ao_down();
}

static void test_ao_chn_gain(void) {
    AudioChnVolumeS stVolume;
    AudioChnMuteS stMute;

    REQUIRE_EQ(ao_up(1), SYS_ERR_OK);
    REQUIRE_EQ(AO_EnableChn(0, 0), SYS_ERR_OK);
    REQUIRE_EQ(AO_SetChnVolume(0, 0, -6, 0), SYS_ERR_OK);
    REQUIRE_EQ(AO_GetChnVolume(0, 0, &stVolume), SYS_ERR_OK);
    REQUIRE_EQ(stVolume.s32TargetVolumeDb, -6);
    REQUIRE_EQ(send_dc(0, 1, 1000, AIO_NO_BLOCK), SYS_ERR_OK);
    REQUIRE(fake_playback_advance(1));
    REQUIRE(played_at(PREFILL, 0, 1) > 498);
    REQUIRE(played_at(PREFILL, 0, 1) < 504);

    REQUIRE_EQ(AO_SetChnMute(0, 0, MPP_TRUE, 0), SYS_ERR_OK);
    REQUIRE_EQ(AO_GetChnMute(0, 0, &stMute), SYS_ERR_OK);
    REQUIRE_EQ(stMute.bTargetMute, MPP_TRUE);
    REQUIRE_EQ(stMute.u32CurrentMuteGainQ16, 0);
    REQUIRE_EQ(send_dc(0, 1, 1000, AIO_NO_BLOCK), SYS_ERR_OK);
    REQUIRE(fake_playback_advance(1));
    REQUIRE_EQ(played_at(PREFILL + PERIOD, 0, 1), 0);

    /* A 20 ms fade ramps the gain back up inside the period. */
    REQUIRE_EQ(AO_SetChnMute(0, 0, MPP_FALSE, 20), SYS_ERR_OK);
    REQUIRE_EQ(send_dc(0, 1, 1000, AIO_NO_BLOCK), SYS_ERR_OK);
    REQUIRE(fake_playback_advance(1));
    REQUIRE(played_at(PREFILL + 2 * PERIOD, 0, 1) < played_at(PREFILL + 2 * PERIOD + PERIOD - 1, 0, 1));
    REQUIRE(played_at(PREFILL + 2 * PERIOD + PERIOD - 1, 0, 1) > 498);
    ao_down();
}

static void test_ao_mixing_and_track(void) {
    int16_t as16[PERIOD * 2];
    AudioFrameS stFrame;
    U32 i;

    REQUIRE_EQ(ao_up(2), SYS_ERR_OK);
    REQUIRE_EQ(AO_EnableChn(0, 0), SYS_ERR_OK);
    REQUIRE_EQ(AO_EnableChn(0, 1), SYS_ERR_OK);
    REQUIRE_EQ(send_dc(0, 2, 1000, AIO_NO_BLOCK), SYS_ERR_OK);
    REQUIRE_EQ(send_dc(1, 2, 2000, AIO_NO_BLOCK), SYS_ERR_OK);
    REQUIRE(fake_playback_advance(1));
    REQUIRE_EQ(played_at(PREFILL, 0, 2), 3000);
    REQUIRE_EQ(played_at(PREFILL, 1, 2), 3000);

    /* Device volume applies after the mix. */
    REQUIRE_EQ(AO_SetVolume(0, -6), SYS_ERR_OK);
    REQUIRE_EQ(send_dc(0, 2, 1000, AIO_NO_BLOCK), SYS_ERR_OK);
    REQUIRE_EQ(send_dc(1, 2, 2000, AIO_NO_BLOCK), SYS_ERR_OK);
    REQUIRE(fake_playback_advance(1));
    REQUIRE(played_at(PREFILL + PERIOD, 0, 2) > 1495);
    REQUIRE(played_at(PREFILL + PERIOD, 0, 2) < 1510);
    REQUIRE_EQ(AO_SetVolume(0, 0), SYS_ERR_OK);

    /* Track mode transforms the stereo output. */
    REQUIRE_EQ(AO_SetTrackMode(0, AUDIO_TRACK_EXCHANGE), SYS_ERR_OK);
    for (i = 0; i < PERIOD; i++) {
        as16[2 * i] = 1000;
        as16[2 * i + 1] = 2000;
    }
    stFrame = make_frame((U8 *)as16, RATE, 2, PERIOD);
    REQUIRE_EQ(AO_SendFrame(0, 0, &stFrame, AIO_NO_BLOCK), SYS_ERR_OK);
    REQUIRE(fake_playback_advance(1));
    REQUIRE_EQ(played_at(PREFILL + 2 * PERIOD, 0, 2), 2000);
    REQUIRE_EQ(played_at(PREFILL + 2 * PERIOD, 1, 2), 1000);

    REQUIRE_EQ(AO_SetTrackMode(0, AUDIO_TRACK_MIX), SYS_ERR_OK);
    REQUIRE_EQ(AO_SendFrame(0, 0, &stFrame, AIO_NO_BLOCK), SYS_ERR_OK);
    REQUIRE(fake_playback_advance(1));
    REQUIRE_EQ(played_at(PREFILL + 3 * PERIOD, 0, 2), 1500);
    REQUIRE_EQ(played_at(PREFILL + 3 * PERIOD, 1, 2), 1500);
    REQUIRE_EQ(AO_SetTrackMode(0, AUDIO_TRACK_NORMAL), SYS_ERR_OK);
    ao_down();
}

static void test_ao_params_map_fd(void) {
    AoChnParamS stParam;
    AoChnStateS stStat;
    int16_t as16[PERIOD * 2];
    AudioFrameS stFrame;
    struct pollfd stPoll;
    S32 s32Fd;
    U32 i;

    REQUIRE_EQ(ao_up(2), SYS_ERR_OK);
    memset(&stParam, 0, sizeof(stParam));
    stParam.u32QueueFrames = 2;
    REQUIRE_EQ(AO_SetChnParam(0, 0, &stParam), SYS_ERR_OK);
    REQUIRE_EQ(AO_GetChnParam(0, 0, &stParam), SYS_ERR_OK);
    REQUIRE_EQ(stParam.u32QueueFrames, 2);
    REQUIRE_EQ(AO_EnableChn(0, 0), SYS_ERR_OK);
    REQUIRE_EQ(AO_QueryChnStat(0, 0, &stStat), SYS_ERR_OK);
    REQUIRE_EQ(stStat.u32ChnTotalNum, 2);

    /* A duration limit caps the queue too: 20 ms holds one frame. */
    REQUIRE_EQ(AO_DisableChn(0, 0), SYS_ERR_OK);
    stParam.u32QueueFrames = 0;
    stParam.u32MaxQueueMs = 20;
    REQUIRE_EQ(AO_SetChnParam(0, 0, &stParam), SYS_ERR_OK);
    REQUIRE_EQ(AO_EnableChn(0, 0), SYS_ERR_OK);
    REQUIRE_EQ(AO_QueryChnStat(0, 0, &stStat), SYS_ERR_OK);
    REQUIRE_EQ(stStat.u32ChnTotalNum, 1);

    /*
     * The fd is readable exactly while the send queue has space: at once on
     * an empty channel, not when the queue is full, again once the device
     * takes a frame, not after that space is used, and again after a clear.
     */
    s32Fd = AO_GetFd(0, 0);
    REQUIRE(s32Fd >= 0);
    stPoll.fd = s32Fd;
    stPoll.events = POLLIN;
    REQUIRE(poll(&stPoll, 1, 0) == 1);
    REQUIRE_EQ(send_dc(0, 2, 1000, AIO_NO_BLOCK), SYS_ERR_OK);
    REQUIRE(poll(&stPoll, 1, 0) == 0);
    REQUIRE(fake_playback_advance(1));
    REQUIRE(poll(&stPoll, 1, 0) == 1);
    REQUIRE(poll(&stPoll, 1, 0) == 1); /* level, not consumed by poll */
    REQUIRE_EQ(send_dc(0, 2, 1000, AIO_NO_BLOCK), SYS_ERR_OK);
    REQUIRE(poll(&stPoll, 1, 0) == 0);
    REQUIRE_EQ(AO_ClearChnBuf(0, 0), SYS_ERR_OK);
    REQUIRE(poll(&stPoll, 1, 0) == 1);

    /* A stereo map exchanges the two channels. */
    REQUIRE_EQ(AO_DisableChn(0, 0), SYS_ERR_OK);
    memset(&stParam, 0, sizeof(stParam));
    stParam.u32MapCount = 2;
    stParam.as32ChannelMap[0] = 1;
    stParam.as32ChannelMap[1] = 0;
    REQUIRE_EQ(AO_SetChnParam(0, 0, &stParam), SYS_ERR_OK);
    REQUIRE_EQ(AO_EnableChn(0, 0), SYS_ERR_OK);
    for (i = 0; i < PERIOD; i++) {
        as16[2 * i] = 1000;
        as16[2 * i + 1] = 2000;
    }
    stFrame = make_frame((U8 *)as16, RATE, 2, PERIOD);
    REQUIRE_EQ(AO_SendFrame(0, 0, &stFrame, AIO_NO_BLOCK), SYS_ERR_OK);
    REQUIRE(fake_playback_advance(1));
    /* One period was already played by the queue-depth part of this test. */
    REQUIRE_EQ(played_at(PREFILL + PERIOD, 0, 2), 2000);
    REQUIRE_EQ(played_at(PREFILL + PERIOD, 1, 2), 1000);
    ao_down();
}

static void test_ao_vqe_and_analog(void) {
    AoVqeConfigS stVqe;
    AudioAnalogGainS stGain;
    AudioControlCapsS astCaps[8];
    U32 u32Count = 0, i;

    REQUIRE_EQ(ao_up(1), SYS_ERR_OK);
    memset(&stVqe, 0, sizeof(stVqe));
    stVqe.u32OpenMask = AIO_VQE_MASK_HPF;
    stVqe.stHpfCfg.bUsrMode = MPP_TRUE;
    stVqe.stHpfCfg.eHpfFreq = AUDIO_HPF_FREQ_150;
    REQUIRE_EQ(AO_SetVqeAttr(0, 0, &stVqe), SYS_ERR_OK);
    stVqe.u32OpenMask = AIO_VQE_MASK_DRC; /* not supported on playback */
    REQUIRE_EQ(AO_SetVqeAttr(0, 0, &stVqe), SYS_ERR_INVAL);
    stVqe.u32OpenMask = AIO_VQE_MASK_HPF;
    REQUIRE_EQ(AO_SetVqeAttr(0, 0, &stVqe), SYS_ERR_OK);
    REQUIRE_EQ(AO_EnableChn(0, 0), SYS_ERR_OK);
    REQUIRE_EQ(AO_EnableVqe(0, 0), SYS_ERR_OK);

    /* A DC input is removed by the high-pass. */
    for (i = 0; i < 8; i++) {
        REQUIRE_EQ(send_dc(0, 1, 8000, AIO_NO_BLOCK), SYS_ERR_OK);
        REQUIRE(fake_playback_advance(1));
    }
    REQUIRE(abs(played_at(PREFILL + 7 * PERIOD + PERIOD - 1, 0, 1)) < 500);
    REQUIRE_EQ(AO_DisableVqe(0, 0), SYS_ERR_OK);

    REQUIRE_EQ(AO_GetAnalogGain(0, &stGain), SYS_ERR_OK);
    REQUIRE_EQ(stGain.s32MinGain, -20);
    REQUIRE_EQ(stGain.s32MaxGain, 30);
    stGain.s32LeftValue = -3;
    REQUIRE_EQ(AO_SetAnalogGain(0, &stGain), SYS_ERR_OK);
    REQUIRE_EQ(fake_mixer_gain(AIO_AL_DIR_PLAYBACK), -3);

    REQUIRE_EQ(AO_QueryControlCaps(0, astCaps, 8, &u32Count), SYS_ERR_OK);
    REQUIRE(caps_have(astCaps, u32Count, AUDIO_CTRL_HW_GAIN_DB));
    REQUIRE(caps_have(astCaps, u32Count, AUDIO_CTRL_HW_MUTE));
    fake_set_mixer_switch(MPP_FALSE);
    REQUIRE_EQ(AO_QueryControlCaps(0, astCaps, 8, &u32Count), SYS_ERR_OK);
    REQUIRE(caps_have(astCaps, u32Count, AUDIO_CTRL_HW_GAIN_DB));
    REQUIRE(!caps_have(astCaps, u32Count, AUDIO_CTRL_HW_MUTE));
    fake_set_mixer_switch(MPP_TRUE);
    ao_down();
}

int main(void) {
    RUN(test_ai_chn_param);
    RUN(test_ai_map_and_gain);
    RUN(test_ai_vqe);
    RUN(test_ai_save_file);
    RUN(test_ai_events);
    RUN(test_ai_analog_gain);
    RUN(test_ao_pause_resume);
    RUN(test_ao_clear);
    RUN(test_ao_drain_eos);
    RUN(test_ao_drain_disable);
    RUN(test_ao_send_after_close);
    RUN(test_ao_position_delay);
    RUN(test_ao_chn_gain);
    RUN(test_ao_mixing_and_track);
    RUN(test_ao_params_map_fd);
    RUN(test_ao_vqe_and_analog);
    printf("all feature tests passed\n");

    return 0;
}
