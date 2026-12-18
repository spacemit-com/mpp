/*
 * Copyright (C) 2026 SpacemiT (Beijing) Technology Co. Ltd.
 * Use of this source code is governed by the MIT license
 * that can be found in the LICENSE file.
 *
 * Unit tests of the in-process audio processing (mpi/aio/aio_dsp.c):
 * gain and fades, track modes, the biquads, the noise reducer, AGC, DRC and
 * the whole VQE chain. Deterministic signals, no sound card involved.
 */

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "aio_dsp.h"
#include "aio_test.h"

#define TEST_RATE 48000
#define TEST_PI_F 3.14159265358979323846f

static double rms(const float *pf, U32 u32Len) {
    double dSum = 0.0;
    U32 i;

    for (i = 0; i < u32Len; i++)
        dSum += (double)pf[i] * pf[i];

    return sqrt(dSum / u32Len);
}

static double tone_amp(const float *pf, U32 u32Len, U32 u32Rate, double dHz) {
    double dRe = 0.0, dIm = 0.0;
    U32 i;

    for (i = 0; i < u32Len; i++) {
        double dPh = 2.0 * M_PI * dHz * i / u32Rate;

        dRe += pf[i] * cos(dPh);
        dIm -= pf[i] * sin(dPh);
    }

    return 2.0 * sqrt(dRe * dRe + dIm * dIm) / u32Len;
}

static float noise_sample(U32 u32Index) {
    /* Deterministic uniform noise in [-0.5, 0.5]. */
    U32 u32X = u32Index * 1664525U + 1013904223U;

    u32X ^= u32X >> 13;
    u32X *= 1274126177U;
    u32X ^= u32X >> 16;

    return (float)(u32X & 0xFFFF) / 65536.0f - 0.5f;
}

/* ======================== Gain and fades ======================== */

static void test_gain(void) {
    AioGain stGain = {1.0f, 1.0f, 0.0f, 0};
    float afBuf[8];
    U32 i;

    REQUIRE(fabsf(aio_db_to_linear(0) - 1.0f) < 1e-6f);
    REQUIRE(fabsf(aio_db_to_linear(-6) - 0.501187f) < 1e-5f);
    REQUIRE_EQ(aio_db_to_linear(AIO_VOLUME_MIN_DB), 0);
    REQUIRE_EQ(aio_db_to_linear(-1000), 0);

    REQUIRE_EQ(aio_fade_samples(AUDIO_FADE_RATE_1), 4096);
    REQUIRE_EQ(aio_fade_samples(AUDIO_FADE_RATE_128), 32);
    REQUIRE_EQ(aio_fade_samples(AUDIO_FADE_RATE_MAX), 1);

    for (i = 0; i < 8; i++)
        afBuf[i] = 1.0f;
    aio_gain_set(&stGain, -6, 0);
    REQUIRE_EQ(stGain.u32Remaining, 0);
    aio_gain_apply(&stGain, afBuf, 8, 1);
    REQUIRE(fabsf(afBuf[7] - 0.501187f) < 1e-5f);

    /* A ramp starts at the current gain and ends exactly at the target. */
    aio_gain_set(&stGain, 0, 100);
    for (i = 0; i < 100; i++)
        afBuf[0] = 1.0f, aio_gain_apply(&stGain, afBuf, 1, 1);
    REQUIRE_EQ(stGain.u32Remaining, 0);
    REQUIRE(fabsf(stGain.fCurrent - 1.0f) < 1e-6f);

    /*
     * Mono at unity gain still has to start a fade: from 0 dB down to
     * silence over 100 samples the last sample is silent and the ramp is
     * finished.
     */
    stGain.fCurrent = stGain.fTarget = 1.0f;
    stGain.fStep = 0.0f;
    stGain.u32Remaining = 0;
    aio_gain_set(&stGain, AIO_VOLUME_MIN_DB, 100);
    for (i = 0; i < 100; i++) {
        afBuf[0] = 1.0f;
        aio_gain_apply(&stGain, afBuf, 1, 1);
    }
    REQUIRE_EQ(stGain.u32Remaining, 0);
    REQUIRE_EQ(stGain.fCurrent, 0.0f);
    afBuf[0] = 1.0f;
    aio_gain_apply(&stGain, afBuf, 1, 1);
    REQUIRE_EQ(afBuf[0], 0.0f);

    /* Interleaved frames share one gain step. */
    aio_gain_set(&stGain, -120, 0);
    afBuf[0] = afBuf[1] = afBuf[2] = 1.0f;
    aio_gain_apply(&stGain, afBuf, 3, 3);
    REQUIRE_EQ(afBuf[0], 0.0f);
    REQUIRE_EQ(afBuf[2], 0.0f);
}

/* ======================== Track modes ======================== */

static void test_track(void) {
    float afBuf[8] = {0.1f, 0.2f, 0.3f, 0.4f, 0.5f, 0.6f, 0.7f, 0.8f};

    aio_track_apply(AUDIO_TRACK_EXCHANGE, afBuf, 4, 2);
    REQUIRE(fabsf(afBuf[0] - 0.2f) < 1e-7f);
    REQUIRE(fabsf(afBuf[1] - 0.1f) < 1e-7f);

    memcpy(afBuf, (float[]){0.1f, 0.2f, 0.3f, 0.4f}, sizeof(float) * 4);
    aio_track_apply(AUDIO_TRACK_BOTH_LEFT, afBuf, 2, 2);
    REQUIRE(fabsf(afBuf[1] - 0.1f) < 1e-7f);
    REQUIRE(fabsf(afBuf[3] - 0.3f) < 1e-7f);

    memcpy(afBuf, (float[]){0.1f, 0.3f, 0.5f, 0.7f}, sizeof(float) * 4);
    aio_track_apply(AUDIO_TRACK_MIX, afBuf, 2, 2);
    REQUIRE(fabsf(afBuf[0] - 0.2f) < 1e-7f);
    REQUIRE(fabsf(afBuf[1] - 0.2f) < 1e-7f);
    REQUIRE(fabsf(afBuf[2] - 0.6f) < 1e-7f);

    memcpy(afBuf, (float[]){0.1f, 0.3f}, sizeof(float) * 2);
    aio_track_apply(AUDIO_TRACK_LEFT_MUTE, afBuf, 1, 2);
    REQUIRE_EQ(afBuf[0], 0.0f);
    REQUIRE(fabsf(afBuf[1] - 0.3f) < 1e-7f);

    memcpy(afBuf, (float[]){0.1f, 0.3f}, sizeof(float) * 2);
    aio_track_apply(AUDIO_TRACK_BOTH_MUTE, afBuf, 1, 2);
    REQUIRE_EQ(afBuf[0], 0.0f);
    REQUIRE_EQ(afBuf[1], 0.0f);

    /* Unknown and NORMAL modes leave the buffer alone. */
    memcpy(afBuf, (float[]){0.1f, 0.3f}, sizeof(float) * 2);
    aio_track_apply(AUDIO_TRACK_NORMAL, afBuf, 1, 2);
    REQUIRE(fabsf(afBuf[0] - 0.1f) < 1e-7f);
}

/* ======================== Biquads / EQ ======================== */

static void test_hpf(void) {
    AioBiquad stBq;
    float afBuf[4096];
    double dAmp;
    U32 i;

    aio_biquad_hpf(&stBq, TEST_RATE, 120);
    for (i = 0; i < 4096; i++)
        afBuf[i] = aio_biquad_run(&stBq, 1.0f);
    REQUIRE(fabsf(afBuf[4095]) < 0.01f);

    aio_biquad_hpf(&stBq, TEST_RATE, 120);
    for (i = 0; i < 4096; i++)
        afBuf[i] = aio_biquad_run(&stBq, sinf(2.0f * TEST_PI_F * 1000.0f * i / TEST_RATE));
    dAmp = tone_amp(afBuf + 1024, 3072, TEST_RATE, 1000.0);
    REQUIRE(fabs(dAmp - 1.0) < 0.01);
}

static void test_eq(void) {
    AioEq stEq;
    S8 as8Gain[VQE_EQ_BAND_NUM] = {0};
    float afBuf[4096];
    double dAmp;
    U32 i;

    aio_eq_init(&stEq, TEST_RATE, as8Gain);
    for (i = 0; i < 4096; i++)
        afBuf[i] = sinf(2.0f * TEST_PI_F * 1000.0f * i / TEST_RATE);
    aio_eq_process(&stEq, afBuf, 4096);
    dAmp = tone_amp(afBuf + 1024, 3072, TEST_RATE, 1000.0);
    REQUIRE(fabs(dAmp - 1.0) < 0.01);

    as8Gain[5] = 12; /* 1 kHz band */
    aio_eq_init(&stEq, TEST_RATE, as8Gain);
    for (i = 0; i < 4096; i++)
        afBuf[i] = sinf(2.0f * TEST_PI_F * 1000.0f * i / TEST_RATE);
    aio_eq_process(&stEq, afBuf, 4096);
    dAmp = tone_amp(afBuf + 1024, 3072, TEST_RATE, 1000.0);
    REQUIRE(dAmp > 3.6);
    REQUIRE(dAmp < 4.4);
}

/* ======================== AGC / DRC / ANR ======================== */

static void test_agc(void) {
    AioAgc stAgc;
    float afBuf[480];
    double dRms;
    U32 i, b;

    aio_agc_init(&stAgc, TEST_RATE, -3, 30);
    for (b = 0; b < 100; b++) {
        for (i = 0; i < 480; i++)
            afBuf[i] = 0.01f * sinf(2.0f * TEST_PI_F * 440.0f * (b * 480 + i) / TEST_RATE);
        aio_agc_process(&stAgc, afBuf, 480);
    }
    dRms = rms(afBuf, 480);
    /* 0.01 amplitude is amplified, but by no more than the 30 dB cap. */
    REQUIRE(dRms > 0.15);
    REQUIRE(dRms < 0.25);
}

static void test_drc(void) {
    AioDrc stDrc;
    S16 as16Lev[VQE_DRC_SEC_NUM] = {-20, -20, -20, -20, -20};
    float afBuf[480];
    double dRms;
    U32 i, b;

    aio_drc_init(&stDrc, TEST_RATE, as16Lev, 5, 50);
    for (b = 0; b < 100; b++) {
        for (i = 0; i < 480; i++)
            afBuf[i] = 0.9f * sinf(2.0f * TEST_PI_F * 440.0f * (b * 480 + i) / TEST_RATE);
        aio_drc_process(&stDrc, afBuf, 480);
    }
    dRms = rms(afBuf, 480);
    /* A -3 dBFS sine is pulled down towards the -20 dB control points. */
    REQUIRE(dRms < 0.15);
    REQUIRE(dRms > 0.05);

    /* All-zero levels mean no processing. */
    memset(as16Lev, 0, sizeof(as16Lev));
    aio_drc_init(&stDrc, TEST_RATE, as16Lev, 5, 50);
    for (i = 0; i < 480; i++)
        afBuf[i] = 0.9f;
    aio_drc_process(&stDrc, afBuf, 480);
    REQUIRE(fabsf(afBuf[0] - 0.9f) < 1e-6f);
}

static void test_anr(void) {
    AioAnr stAnr;
    float afIn[480];
    float afBuf[480];
    double dNoiseIn = 0.0, dNoiseOut = 0.0, dToneOut;
    U32 i, b;

    REQUIRE_EQ(aio_anr_init(&stAnr, TEST_RATE), SYS_ERR_OK);
    /*
     * Speech-like bursts (250 ms of 1 kHz tone, 250 ms pause) over a steady
     * noise floor. The reducer should learn the floor from the pauses and
     * keep the bursts. 300 blocks cover 3 s.
     */
    for (b = 0; b < 300; b++) {
        U32 u32Frame = b * 480;

        for (i = 0; i < 480; i++) {
            U32 u32Index = u32Frame + i;
            U32 u32Phase = u32Index % (TEST_RATE / 2);
            float fTone = u32Phase < TEST_RATE / 4 ?
                0.5f * sinf(2.0f * TEST_PI_F * 1000.0f * u32Index / TEST_RATE) : 0.0f;

            afIn[i] = fTone + 0.05f * noise_sample(u32Index);
        }
        memcpy(afBuf, afIn, sizeof(afBuf));
        aio_anr_process(&stAnr, afBuf, 480);
        /* The pause of the last cycle (110400..115200), after it settled. */
        if (b >= 230 && b < 240) {
            for (i = 0; i < 480; i++) {
                dNoiseIn += (double)afIn[i] * afIn[i];
                dNoiseOut += (double)afBuf[i] * afBuf[i];
            }
        }
    }
    dNoiseIn = sqrt(dNoiseIn / (10 * 480));
    dNoiseOut = sqrt(dNoiseOut / (10 * 480));
    REQUIRE(dNoiseOut < dNoiseIn * 0.5);

    /* A later burst is still passed through. */
    for (b = 0; b < 20; b++) {
        U32 u32Frame = (U32)b * 480;

        for (i = 0; i < 480; i++) {
            U32 u32Index = u32Frame + i;

            afIn[i] = 0.5f * sinf(2.0f * TEST_PI_F * 1000.0f * u32Index / TEST_RATE) +
                0.05f * noise_sample(200000 + u32Index);
        }
        memcpy(afBuf, afIn, sizeof(afBuf));
        aio_anr_process(&stAnr, afBuf, 480);
    }
    dToneOut = tone_amp(afBuf, 480, TEST_RATE, 1000.0);
    REQUIRE(dToneOut > 0.38);
    REQUIRE(dToneOut < 0.6);

    aio_anr_destroy(&stAnr);
}

/* ======================== VQE chain ======================== */

static void test_vqe_chain(void) {
    AiVqeConfigS stCfg;
    AioVqe stVqe;
    float afBuf[480];
    U32 i, b;

    memset(&stCfg, 0, sizeof(stCfg));
    stCfg.u32OpenMask = AIO_VQE_MASK_HPF | AIO_VQE_MASK_AGC | AIO_VQE_MASK_EQ;
    stCfg.stHpfCfg.bUsrMode = MPP_TRUE;
    stCfg.stHpfCfg.eHpfFreq = AUDIO_HPF_FREQ_120;

    REQUIRE_EQ(aio_vqe_init(&stVqe, TEST_RATE, stCfg.u32OpenMask, &stCfg), SYS_ERR_OK);
    REQUIRE(stVqe.bHpf);
    REQUIRE(stVqe.bAgc);
    REQUIRE(!stVqe.bAnr);
    stVqe.bEnabled = MPP_TRUE;

    /* DC is removed by the HPF even at the end of the chain. */
    for (b = 0; b < 50; b++) {
        for (i = 0; i < 480; i++)
            afBuf[i] = 1.0f;
        aio_vqe_process(&stVqe, afBuf, 480);
    }
    REQUIRE(fabsf(afBuf[479]) < 0.1f);

    /* AEC is capture only; unknown bits are rejected; playback is narrower. */
    REQUIRE(aio_vqe_mask_supported(AIO_VQE_MASK_AEC, MPP_TRUE));
    REQUIRE(!aio_vqe_mask_supported(AIO_VQE_MASK_AEC, MPP_FALSE));
    REQUIRE(aio_vqe_mask_supported(AIO_VQE_MASK_ANR | AIO_VQE_MASK_DRC, MPP_TRUE));
    REQUIRE(!aio_vqe_mask_supported(AIO_VQE_MASK_DRC, MPP_FALSE));
    REQUIRE(aio_vqe_mask_supported(AIO_VQE_MASK_HPF | AIO_VQE_MASK_EQ, MPP_FALSE));
    aio_vqe_destroy(&stVqe);
}

int main(void) {
    RUN(test_gain);
    RUN(test_track);
    RUN(test_hpf);
    RUN(test_eq);
    RUN(test_agc);
    RUN(test_drc);
    RUN(test_anr);
    RUN(test_vqe_chain);
    printf("all dsp tests passed\n");

    return 0;
}
