/*
 *------------------------------------------------------------------------------
 * Copyright (C) 2026 SpacemiT (Beijing) Technology Co. Ltd.
 * Use of this source code is governed by the MIT license
 * that can be found in the LICENSE file.
 *
 * @File      :    aio_dsp.c
 * @Brief     :    Gain, fades, track modes and the VQE chain, see aio_dsp.h.
 *------------------------------------------------------------------------------
 */

#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "aio_dsp.h"
#include "aio_internal.h"

#define DSP_PI 3.14159265358979323846f
/* Suppression floor of the noise reducer: -22 dB. */
#define ANR_GAIN_FLOOR 0.08f
#define ANR_OVER_SUB 4.0f

/* ======================== Gain and fades ======================== */

float aio_db_to_linear(S32 s32Db) {
    if (s32Db <= AIO_VOLUME_MIN_DB)
        return 0.0f;
    if (s32Db > AIO_VOLUME_MAX_DB)
        s32Db = AIO_VOLUME_MAX_DB;

    return powf(10.0f, (float)s32Db / 20.0f);
}

U32 aio_fade_samples(AudioFadeRate eRate) {
    U32 u32Shift;

    switch (eRate) {
        case AUDIO_FADE_RATE_1: u32Shift = 0; break;
        case AUDIO_FADE_RATE_2: u32Shift = 1; break;
        case AUDIO_FADE_RATE_4: u32Shift = 2; break;
        case AUDIO_FADE_RATE_8: u32Shift = 3; break;
        case AUDIO_FADE_RATE_16: u32Shift = 4; break;
        case AUDIO_FADE_RATE_32: u32Shift = 5; break;
        case AUDIO_FADE_RATE_64: u32Shift = 6; break;
        case AUDIO_FADE_RATE_128: u32Shift = 7; break;
        default:
            return 1;
    }
    u32Shift = AIO_FADE_BASE_SAMPLES >> u32Shift;

    return u32Shift > 0 ? u32Shift : 1;
}

VOID aio_gain_set(AioGain *pstGain, S32 s32TargetDb, U32 u32Samples) {
    pstGain->fTarget = aio_db_to_linear(s32TargetDb);
    if (u32Samples == 0) {
        pstGain->fCurrent = pstGain->fTarget;
        pstGain->fStep = 0.0f;
        pstGain->u32Remaining = 0;
        return;
    }
    pstGain->fStep = (pstGain->fTarget - pstGain->fCurrent) / (float)u32Samples;
    pstGain->u32Remaining = u32Samples;
}

VOID aio_gain_apply(AioGain *pstGain, float *pfBuf, U32 u32Samples, U32 u32Channels) {
    U32 i, c;

    if (u32Channels == 0)
        return;
    for (i = 0; i < u32Samples / u32Channels; i++) {
        float fGain = pstGain->fCurrent;

        /* Unity skips the multiply only; a pending fade still advances. */
        if (fGain != 1.0f) {
            for (c = 0; c < u32Channels; c++)
                pfBuf[(size_t)i * u32Channels + c] *= fGain;
        }
        if (pstGain->u32Remaining > 0) {
            pstGain->fCurrent += pstGain->fStep;
            if (--pstGain->u32Remaining == 0) {
                pstGain->fCurrent = pstGain->fTarget;
                pstGain->fStep = 0.0f;
            }
        }
    }
}

/* ======================== Track mode ======================== */

VOID aio_track_apply(AudioTrackMode eMode, float *pfBuf, U32 u32Frames, U32 u32Channels) {
    U32 i;

    if (eMode <= AUDIO_TRACK_NORMAL || eMode >= AUDIO_TRACK_MAX)
        return;
    for (i = 0; i < u32Frames; i++) {
        float *pf = pfBuf + (size_t)i * u32Channels;

        switch (eMode) {
            case AUDIO_TRACK_BOTH_LEFT:
                if (u32Channels >= 2)
                    pf[1] = pf[0];
                break;
            case AUDIO_TRACK_BOTH_RIGHT:
                if (u32Channels >= 2)
                    pf[0] = pf[1];
                break;
            case AUDIO_TRACK_EXCHANGE:
                if (u32Channels >= 2) {
                    float fTmp = pf[0];

                    pf[0] = pf[1];
                    pf[1] = fTmp;
                }
                break;
            case AUDIO_TRACK_MIX:
                if (u32Channels >= 2) {
                    float fMix = 0.5f * (pf[0] + pf[1]);

                    pf[0] = fMix;
                    pf[1] = fMix;
                }
                break;
            case AUDIO_TRACK_LEFT_MUTE:
                pf[0] = 0.0f;
                break;
            case AUDIO_TRACK_RIGHT_MUTE:
                if (u32Channels >= 2)
                    pf[1] = 0.0f;
                break;
            case AUDIO_TRACK_BOTH_MUTE:
                pf[0] = 0.0f;
                if (u32Channels >= 2)
                    pf[1] = 0.0f;
                break;
            default:
                break;
        }
    }
}

/* ======================== Biquads ======================== */

VOID aio_biquad_reset(AioBiquad *pstBq) {
    pstBq->fZ1 = 0.0f;
    pstBq->fZ2 = 0.0f;
}

VOID aio_biquad_hpf(AioBiquad *pstBq, U32 u32Rate, U32 u32Freq) {
    float fW0, fCos, fSin, fAlpha, fA0;

    memset(pstBq, 0, sizeof(*pstBq));
    if (u32Freq == 0 || u32Freq * 2 >= u32Rate) {
        pstBq->fB0 = 1.0f;
        return;
    }
    fW0 = 2.0f * DSP_PI * (float)u32Freq / (float)u32Rate;
    fCos = cosf(fW0);
    fSin = sinf(fW0);
    fAlpha = fSin / (2.0f * 0.70710678f);
    fA0 = 1.0f + fAlpha;
    pstBq->fB0 = ((1.0f + fCos) / 2.0f) / fA0;
    pstBq->fB1 = (-(1.0f + fCos)) / fA0;
    pstBq->fB2 = pstBq->fB0;
    pstBq->fA1 = (-2.0f * fCos) / fA0;
    pstBq->fA2 = (1.0f - fAlpha) / fA0;
}

VOID aio_biquad_peaking(AioBiquad *pstBq, U32 u32Rate, U32 u32Freq, S32 s32GainDb) {
    float fW0, fCos, fSin, fAlpha, fA, fA0;

    memset(pstBq, 0, sizeof(*pstBq));
    if (s32GainDb == 0 || u32Freq == 0 || u32Freq * 2 >= u32Rate) {
        pstBq->fB0 = 1.0f;
        return;
    }
    fW0 = 2.0f * DSP_PI * (float)u32Freq / (float)u32Rate;
    fCos = cosf(fW0);
    fSin = sinf(fW0);
    fAlpha = fSin / (2.0f * 1.4f);
    fA = powf(10.0f, (float)s32GainDb / 40.0f);
    fA0 = 1.0f + fAlpha / fA;
    pstBq->fB0 = (1.0f + fAlpha * fA) / fA0;
    pstBq->fB1 = (-2.0f * fCos) / fA0;
    pstBq->fB2 = (1.0f - fAlpha * fA) / fA0;
    pstBq->fA1 = (-2.0f * fCos) / fA0;
    pstBq->fA2 = (1.0f - fAlpha / fA) / fA0;
}

float aio_biquad_run(AioBiquad *pstBq, float fIn) {
    float fOut = pstBq->fB0 * fIn + pstBq->fZ1;

    pstBq->fZ1 = pstBq->fB1 * fIn - pstBq->fA1 * fOut + pstBq->fZ2;
    pstBq->fZ2 = pstBq->fB2 * fIn - pstBq->fA2 * fOut;

    return fOut;
}

/* ======================== FFT (radix 2) ======================== */

static VOID dsp_fft(float *pfRe, float *pfIm, const float *pfTwRe, const float *pfTwIm, const U32 *pu32Bitrev,
    U32 u32N) {
    U32 i, j, len;

    for (i = 0; i < u32N; i++) {
        j = pu32Bitrev[i];
        if (j > i) {
            float fTmp = pfRe[i];

            pfRe[i] = pfRe[j];
            pfRe[j] = fTmp;
            fTmp = pfIm[i];
            pfIm[i] = pfIm[j];
            pfIm[j] = fTmp;
        }
    }
    for (len = 2; len <= u32N; len <<= 1) {
        U32 u32Half = len >> 1;
        U32 u32Step = u32N / len;

        for (i = 0; i < u32N; i += len) {
            for (j = 0; j < u32Half; j++) {
                float fWr = pfTwRe[j * u32Step];
                float fWi = -pfTwIm[j * u32Step];
                U32 u32A = i + j;
                U32 u32B = u32A + u32Half;
                float fTr = pfRe[u32B] * fWr - pfIm[u32B] * fWi;
                float fTi = pfRe[u32B] * fWi + pfIm[u32B] * fWr;

                pfRe[u32B] = pfRe[u32A] - fTr;
                pfIm[u32B] = pfIm[u32A] - fTi;
                pfRe[u32A] += fTr;
                pfIm[u32A] += fTi;
            }
        }
    }
}

static VOID dsp_ifft(float *pfRe, float *pfIm, const float *pfTwRe, const float *pfTwIm, const U32 *pu32Bitrev,
    U32 u32N) {
    U32 i;

    for (i = 0; i < u32N; i++)
        pfIm[i] = -pfIm[i];
    dsp_fft(pfRe, pfIm, pfTwRe, pfTwIm, pu32Bitrev, u32N);
    for (i = 0; i < u32N; i++) {
        pfRe[i] /= (float)u32N;
        pfIm[i] = -pfIm[i] / (float)u32N;
    }
}

/* ======================== Noise reduction ======================== */

VOID aio_anr_reset(AioAnr *pstAnr) {
    if (pstAnr->pfInFifo != NULL)
        memset(pstAnr->pfInFifo, 0, pstAnr->u32FftSize * sizeof(float));
    if (pstAnr->pfTail != NULL)
        memset(pstAnr->pfTail, 0, pstAnr->u32Hop * sizeof(float));
    if (pstAnr->pfNew != NULL)
        memset(pstAnr->pfNew, 0, pstAnr->u32Hop * sizeof(float));
    if (pstAnr->pfOutFifo != NULL)
        memset(pstAnr->pfOutFifo, 0, pstAnr->u32FftSize * sizeof(float));
    if (pstAnr->pfNoise != NULL)
        memset(pstAnr->pfNoise, 0, (pstAnr->u32FftSize / 2 + 1) * sizeof(float));
    if (pstAnr->pfSmooth != NULL) {
        U32 i;

        for (i = 0; i <= pstAnr->u32FftSize / 2; i++)
            pstAnr->pfSmooth[i] = 1.0f;
    }
    pstAnr->u32FifoLen = 0;
    pstAnr->u32OutLen = 0;
    pstAnr->u32OutHead = 0;
    pstAnr->u32NoiseFrames = 0;
    pstAnr->bPrimed = MPP_FALSE;
    pstAnr->fMinFrame = 0.0f;
}

S32 aio_anr_init(AioAnr *pstAnr, U32 u32Rate) {
    U32 u32N = AIO_ANR_FFT_SIZE;
    U32 u32Bins = u32N / 2 + 1;
    U32 i;

    memset(pstAnr, 0, sizeof(*pstAnr));
    pstAnr->u32Rate = u32Rate;
    pstAnr->u32FftSize = u32N;
    pstAnr->u32Hop = AIO_ANR_HOP;
    pstAnr->pfWindow = (float *)calloc(u32N, sizeof(float));
    pstAnr->pfTwiddleRe = (float *)calloc(u32N / 2, sizeof(float));
    pstAnr->pfTwiddleIm = (float *)calloc(u32N / 2, sizeof(float));
    pstAnr->pu32Bitrev = (U32 *)calloc(u32N, sizeof(U32));
    pstAnr->pfInFifo = (float *)calloc(u32N, sizeof(float));
    pstAnr->pfTail = (float *)calloc(pstAnr->u32Hop, sizeof(float));
    pstAnr->pfNew = (float *)calloc(pstAnr->u32Hop, sizeof(float));
    pstAnr->pfOutFifo = (float *)calloc(u32N, sizeof(float));
    pstAnr->pfNoise = (float *)calloc(u32Bins, sizeof(float));
    pstAnr->pfSmooth = (float *)calloc(u32Bins, sizeof(float));
    pstAnr->pfRe = (float *)calloc(u32N, sizeof(float));
    pstAnr->pfIm = (float *)calloc(u32N, sizeof(float));
    if (pstAnr->pfWindow == NULL || pstAnr->pfTwiddleRe == NULL || pstAnr->pfTwiddleIm == NULL ||
        pstAnr->pu32Bitrev == NULL || pstAnr->pfInFifo == NULL || pstAnr->pfTail == NULL ||
        pstAnr->pfNew == NULL || pstAnr->pfOutFifo == NULL || pstAnr->pfNoise == NULL || pstAnr->pfSmooth == NULL ||
        pstAnr->pfRe == NULL || pstAnr->pfIm == NULL) {
        aio_anr_destroy(pstAnr);
        return SYS_ERR_NOMEM;
    }
    for (i = 0; i < u32N; i++)
        pstAnr->pfWindow[i] = 0.5f * (1.0f - cosf(2.0f * DSP_PI * (float)i / (float)u32N));
    for (i = 0; i < u32N / 2; i++) {
        pstAnr->pfTwiddleRe[i] = cosf(2.0f * DSP_PI * (float)i / (float)u32N);
        pstAnr->pfTwiddleIm[i] = sinf(2.0f * DSP_PI * (float)i / (float)u32N);
    }
    for (i = 0; i < u32N; i++) {
        U32 u32V = i, u32R = 0, u32Bit;

        for (u32Bit = 0; (1U << u32Bit) < u32N; u32Bit++) {
            u32R = (u32R << 1) | (u32V & 1U);
            u32V >>= 1;
        }
        pstAnr->pu32Bitrev[i] = u32R;
    }
    aio_anr_reset(pstAnr);
    pstAnr->bReady = MPP_TRUE;

    return SYS_ERR_OK;
}

VOID aio_anr_destroy(AioAnr *pstAnr) {
    free(pstAnr->pfWindow);
    free(pstAnr->pfTwiddleRe);
    free(pstAnr->pfTwiddleIm);
    free(pstAnr->pu32Bitrev);
    free(pstAnr->pfInFifo);
    free(pstAnr->pfTail);
    free(pstAnr->pfNew);
    free(pstAnr->pfOutFifo);
    free(pstAnr->pfNoise);
    free(pstAnr->pfSmooth);
    free(pstAnr->pfRe);
    free(pstAnr->pfIm);
    memset(pstAnr, 0, sizeof(*pstAnr));
}

static VOID anr_block(AioAnr *pstAnr) {
    const U32 u32N = pstAnr->u32FftSize;
    const U32 u32Hop = pstAnr->u32Hop;
    const U32 u32Bins = u32N / 2 + 1;
    float fFrame = 0.0f;
    BOOL bSpeech = MPP_FALSE;
    U32 i, k;

    for (i = 0; i < u32N; i++) {
        pstAnr->pfRe[i] = pstAnr->pfInFifo[i] * pstAnr->pfWindow[i];
        pstAnr->pfIm[i] = 0.0f;
    }
    dsp_fft(pstAnr->pfRe, pstAnr->pfIm, pstAnr->pfTwiddleRe, pstAnr->pfTwiddleIm, pstAnr->pu32Bitrev, u32N);

    /*
     * Speech detection from the frame energy against a slowly rising
     * running minimum. The per-bin floor is a low quantile of the noise and
     * cannot be compared with the frame energy directly.
     */
    for (k = 0; k < u32Bins; k++)
        fFrame += pstAnr->pfRe[k] * pstAnr->pfRe[k] + pstAnr->pfIm[k] * pstAnr->pfIm[k];
    if (!pstAnr->bPrimed || pstAnr->fMinFrame <= 0.0f) {
        pstAnr->fMinFrame = fFrame;
    } else if (fFrame < pstAnr->fMinFrame) {
        pstAnr->fMinFrame = 0.9f * pstAnr->fMinFrame + 0.1f * fFrame;
    } else {
        /* Let the minimum rise slowly, so a change of the noise floor is followed. */
        pstAnr->fMinFrame *= 1.0005f;
        if (pstAnr->fMinFrame > fFrame)
            pstAnr->fMinFrame = fFrame;
    }
    bSpeech = pstAnr->bPrimed && fFrame > 3.0f * pstAnr->fMinFrame;

    for (k = 0; k < u32Bins; k++) {
        float fP = pstAnr->pfRe[k] * pstAnr->pfRe[k] + pstAnr->pfIm[k] * pstAnr->pfIm[k];
        float fSnr, fGain;
        U32 u32Mirror = (k == 0 || k == u32N / 2) ? k : u32N - k;

        if (!pstAnr->bPrimed) {
            pstAnr->pfNoise[k] = fP;
        } else if (fP < pstAnr->pfNoise[k]) {
            pstAnr->pfNoise[k] = 0.7f * pstAnr->pfNoise[k] + 0.3f * fP;
        } else if (!bSpeech) {
            /* Track the floor upwards only while no speech is present. */
            pstAnr->pfNoise[k] = 0.995f * pstAnr->pfNoise[k] + 0.005f * fP;
        }
        fSnr = fP / (pstAnr->pfNoise[k] + 1e-12f);
        fGain = 1.0f - ANR_OVER_SUB / (fSnr + 1e-6f);
        if (fGain < ANR_GAIN_FLOOR)
            fGain = ANR_GAIN_FLOOR;
        else if (fGain > 1.0f)
            fGain = 1.0f;
        pstAnr->pfSmooth[k] = 0.6f * pstAnr->pfSmooth[k] + 0.4f * fGain;
        fGain = pstAnr->pfSmooth[k];
        pstAnr->pfRe[k] *= fGain;
        pstAnr->pfIm[k] *= fGain;
        if (u32Mirror != k) {
            pstAnr->pfRe[u32Mirror] *= fGain;
            pstAnr->pfIm[u32Mirror] *= fGain;
        }
    }
    pstAnr->bPrimed = MPP_TRUE;
    pstAnr->u32NoiseFrames++;

    dsp_ifft(pstAnr->pfRe, pstAnr->pfIm, pstAnr->pfTwiddleRe, pstAnr->pfTwiddleIm, pstAnr->pu32Bitrev, u32N);
    /* Drop the part the caller already took before appending the new hop. */
    if (pstAnr->u32OutHead > 0) {
        memmove(pstAnr->pfOutFifo, pstAnr->pfOutFifo + pstAnr->u32OutHead,
            (pstAnr->u32OutLen - pstAnr->u32OutHead) * sizeof(float));
        pstAnr->u32OutLen -= pstAnr->u32OutHead;
        pstAnr->u32OutHead = 0;
    }
    for (i = 0; i < u32Hop; i++) {
        pstAnr->pfOutFifo[pstAnr->u32OutLen++] = pstAnr->pfRe[i] + pstAnr->pfTail[i];
    }
    for (i = 0; i < u32Hop; i++)
        pstAnr->pfTail[i] = pstAnr->pfRe[u32Hop + i];
}

S32 aio_anr_process(AioAnr *pstAnr, float *pfBuf, U32 u32Frames) {
    U32 i;

    if (pstAnr == NULL || !pstAnr->bReady)
        return SYS_ERR_INVAL;
    for (i = 0; i < u32Frames; i++) {
        float fOut;

        if (pstAnr->u32OutLen > pstAnr->u32OutHead) {
            fOut = pstAnr->pfOutFifo[pstAnr->u32OutHead++];
        } else {
            fOut = 0.0f;
            pstAnr->u32OutHead = 0;
            pstAnr->u32OutLen = 0;
        }
        pstAnr->pfNew[pstAnr->u32FifoLen++] = pfBuf[i];
        pfBuf[i] = fOut;
        if (pstAnr->u32FifoLen == pstAnr->u32Hop) {
            memmove(pstAnr->pfInFifo, pstAnr->pfInFifo + pstAnr->u32Hop,
                (pstAnr->u32FftSize - pstAnr->u32Hop) * sizeof(float));
            memcpy(pstAnr->pfInFifo + pstAnr->u32FftSize - pstAnr->u32Hop, pstAnr->pfNew,
                pstAnr->u32Hop * sizeof(float));
            pstAnr->u32FifoLen = 0;
            anr_block(pstAnr);
        }
    }

    return SYS_ERR_OK;
}

/* ======================== AGC / DRC / EQ ======================== */

VOID aio_agc_init(AioAgc *pstAgc, U32 u32Rate, S32 s32TargetDbfs, S32 s32MaxGainDb) {
    memset(pstAgc, 0, sizeof(*pstAgc));
    pstAgc->u32Rate = u32Rate;
    if (s32TargetDbfs > 0)
        s32TargetDbfs = 0;
    if (s32TargetDbfs < -60)
        s32TargetDbfs = -60;
    if (s32MaxGainDb < 0)
        s32MaxGainDb = 0;
    if (s32MaxGainDb > 30)
        s32MaxGainDb = 30;
    pstAgc->fTargetLevel = powf(10.0f, (float)s32TargetDbfs / 20.0f);
    pstAgc->fMaxGain = powf(10.0f, (float)s32MaxGainDb / 20.0f);
    pstAgc->fMinGain = 0.01f;
    pstAgc->fAttack = expf(-1.0f / (0.010f * (float)u32Rate));
    pstAgc->fRelease = expf(-1.0f / (0.200f * (float)u32Rate));
    pstAgc->fGain = 1.0f;
}

VOID aio_agc_reset(AioAgc *pstAgc) {
    pstAgc->fGain = 1.0f;
    pstAgc->bPrimed = MPP_FALSE;
}

VOID aio_agc_process(AioAgc *pstAgc, float *pfBuf, U32 u32Frames) {
    float fSum = 0.0f, fRms, fDesired, fCoef;
    U32 i;

    if (u32Frames == 0)
        return;
    for (i = 0; i < u32Frames; i++)
        fSum += pfBuf[i] * pfBuf[i];
    fRms = sqrtf(fSum / (float)u32Frames);
    if (fRms < 1e-7f)
        return;
    fDesired = pstAgc->fTargetLevel / fRms;
    if (fDesired > pstAgc->fMaxGain)
        fDesired = pstAgc->fMaxGain;
    else if (fDesired < pstAgc->fMinGain)
        fDesired = pstAgc->fMinGain;
    if (!pstAgc->bPrimed) {
        pstAgc->fGain = fDesired;
        pstAgc->bPrimed = MPP_TRUE;
    }
    /* The coefficients are per sample; this call covers u32Frames of them. */
    fCoef = powf(fDesired < pstAgc->fGain ? pstAgc->fAttack : pstAgc->fRelease, (float)u32Frames);
    pstAgc->fGain = fCoef * pstAgc->fGain + (1.0f - fCoef) * fDesired;
    for (i = 0; i < u32Frames; i++)
        pfBuf[i] *= pstAgc->fGain;
}

VOID aio_drc_init(AioDrc *pstDrc, U32 u32Rate, const S16 s16LevDb[VQE_DRC_SEC_NUM], S16 s16AttackMs,
    S16 s16ReleaseMs) {
    S32 i;
    BOOL bAny = MPP_FALSE;

    memset(pstDrc, 0, sizeof(*pstDrc));
    pstDrc->u32Rate = u32Rate;
    for (i = 0; i < VQE_DRC_SEC_NUM; i++) {
        pstDrc->fThresholdDb[i] = (float)s16LevDb[i];
        if (s16LevDb[i] != 0)
            bAny = MPP_TRUE;
    }
    pstDrc->bEnabled = bAny;
    if (s16AttackMs <= 0)
        s16AttackMs = 5;
    if (s16ReleaseMs <= 0)
        s16ReleaseMs = 100;
    pstDrc->fAttack = expf(-1.0f / (0.001f * (float)s16AttackMs * (float)u32Rate));
    pstDrc->fRelease = expf(-1.0f / (0.001f * (float)s16ReleaseMs * (float)u32Rate));
    pstDrc->fEnvDb = -120.0f;
    pstDrc->fGainDb = 0.0f;
}

VOID aio_drc_reset(AioDrc *pstDrc) {
    pstDrc->fEnvDb = -120.0f;
    pstDrc->fGainDb = 0.0f;
}

/*
 * The five levels are the output levels of the static curve at input levels
 * of 0, -12, -24, -36 and -48 dBFS, clamped so the curve never expands.
 * Attack and release smooth the resulting gain.
 */
static float drc_static_gain(const AioDrc *pstDrc, float fInDb) {
    static const float afInDb[VQE_DRC_SEC_NUM] = {0.0f, -12.0f, -24.0f, -36.0f, -48.0f};
    float fOutDb;
    U32 i;

    if (fInDb >= afInDb[0]) {
        fOutDb = pstDrc->fThresholdDb[0] + (fInDb - afInDb[0]);
    } else if (fInDb <= afInDb[VQE_DRC_SEC_NUM - 1]) {
        fOutDb = pstDrc->fThresholdDb[VQE_DRC_SEC_NUM - 1] + (fInDb - afInDb[VQE_DRC_SEC_NUM - 1]);
    } else {
        for (i = 0; i + 1 < VQE_DRC_SEC_NUM; i++) {
            if (fInDb <= afInDb[i] && fInDb >= afInDb[i + 1]) {
                float fT = (fInDb - afInDb[i]) / (afInDb[i + 1] - afInDb[i]);

                fOutDb = pstDrc->fThresholdDb[i] +
                    fT * (pstDrc->fThresholdDb[i + 1] - pstDrc->fThresholdDb[i]);
                break;
            }
        }
        if (i + 1 >= VQE_DRC_SEC_NUM)
            fOutDb = fInDb;
    }
    if (fOutDb > fInDb)
        fOutDb = fInDb;

    return fOutDb - fInDb;
}

VOID aio_drc_process(AioDrc *pstDrc, float *pfBuf, U32 u32Frames) {
    float fSum = 0.0f, fLevelDb, fTarget, fCoef, fGainLin;
    U32 i;

    if (!pstDrc->bEnabled || u32Frames == 0)
        return;
    for (i = 0; i < u32Frames; i++)
        fSum += pfBuf[i] * pfBuf[i];
    fLevelDb = 10.0f * log10f(fSum / (float)u32Frames + 1e-12f);
    /* The coefficients are per sample; this call covers u32Frames of them. */
    fCoef = powf(fLevelDb > pstDrc->fEnvDb ? pstDrc->fAttack : pstDrc->fRelease, (float)u32Frames);
    pstDrc->fEnvDb = fCoef * pstDrc->fEnvDb + (1.0f - fCoef) * fLevelDb;
    fTarget = drc_static_gain(pstDrc, pstDrc->fEnvDb);
    pstDrc->fGainDb = fCoef * pstDrc->fGainDb + (1.0f - fCoef) * fTarget;
    fGainLin = powf(10.0f, pstDrc->fGainDb / 20.0f);
    for (i = 0; i < u32Frames; i++)
        pfBuf[i] *= fGainLin;
}

VOID aio_eq_init(AioEq *pstEq, U32 u32Rate, const S8 s8GainDb[VQE_EQ_BAND_NUM]) {
    static const U32 au32Freq[VQE_EQ_BAND_NUM] = {31, 62, 125, 250, 500, 1000, 2000, 4000, 8000, 16000};
    U32 i;

    memset(pstEq, 0, sizeof(*pstEq));
    pstEq->u32Bands = VQE_EQ_BAND_NUM;
    for (i = 0; i < VQE_EQ_BAND_NUM; i++) {
        S32 s32Gain = s8GainDb[i];

        if (s32Gain > 12)
            s32Gain = 12;
        else if (s32Gain < -12)
            s32Gain = -12;
        pstEq->u32Freq[i] = au32Freq[i];
        aio_biquad_peaking(&pstEq->astBq[i], u32Rate, au32Freq[i], s32Gain);
    }
}

VOID aio_eq_reset(AioEq *pstEq) {
    U32 i;

    for (i = 0; i < VQE_EQ_BAND_NUM; i++)
        aio_biquad_reset(&pstEq->astBq[i]);
}

VOID aio_eq_process(AioEq *pstEq, float *pfBuf, U32 u32Frames) {
    U32 i, b;

    for (i = 0; i < u32Frames; i++) {
        float fSample = pfBuf[i];

        for (b = 0; b < pstEq->u32Bands; b++)
            fSample = aio_biquad_run(&pstEq->astBq[b], fSample);
        pfBuf[i] = fSample;
    }
}

/* ======================== VQE chain ======================== */

BOOL aio_vqe_mask_supported(U32 u32Mask, BOOL bCapture) {
    U32 u32Allowed = bCapture ?
        (AIO_VQE_MASK_ANR | AIO_VQE_MASK_AGC | AIO_VQE_MASK_EQ | AIO_VQE_MASK_HPF | AIO_VQE_MASK_HDR |
            AIO_VQE_MASK_DRC | AIO_VQE_MASK_RNR | AIO_VQE_MASK_VAD) :
        (AIO_VQE_MASK_ANR | AIO_VQE_MASK_AGC | AIO_VQE_MASK_EQ | AIO_VQE_MASK_HPF);

    return (u32Mask & ~u32Allowed) == 0;
}

VOID aio_vqe_reset(AioVqe *pstVqe) {
    if (pstVqe->bHpf)
        aio_biquad_reset(&pstVqe->stHpf);
    if (pstVqe->bAnr)
        aio_anr_reset(&pstVqe->stAnr);
    if (pstVqe->bAgc)
        aio_agc_reset(&pstVqe->stAgc);
    if (pstVqe->bEq)
        aio_eq_reset(&pstVqe->stEq);
    if (pstVqe->bDrc)
        aio_drc_reset(&pstVqe->stDrc);
}

VOID aio_vqe_destroy(AioVqe *pstVqe) {
    if (pstVqe->bAnr)
        aio_anr_destroy(&pstVqe->stAnr);
    memset(pstVqe, 0, sizeof(*pstVqe));
}

static S32 vqe_build(AioVqe *pstVqe, U32 u32Rate, U32 u32Mask, BOOL bCapture, const AudioHpfConfigS *pHpf,
    const AudioAgcConfigS *pAgc, const AudioEqConfigS *pEq, const S16 *pDrcLev, S16 s16Attack, S16 s16Release) {
    S32 ret;

    memset(pstVqe, 0, sizeof(*pstVqe));
    pstVqe->u32Rate = u32Rate;
    pstVqe->u32Mask = u32Mask;

    if ((u32Mask & AIO_VQE_MASK_HPF) != 0) {
        U32 u32Freq = 120;

        if (pHpf != NULL && pHpf->bUsrMode) {
            switch (pHpf->eHpfFreq) {
                case AUDIO_HPF_FREQ_80: u32Freq = 80; break;
                case AUDIO_HPF_FREQ_100: u32Freq = 100; break;
                case AUDIO_HPF_FREQ_120: u32Freq = 120; break;
                case AUDIO_HPF_FREQ_150: u32Freq = 150; break;
                default: u32Freq = 120; break;
            }
        }
        aio_biquad_hpf(&pstVqe->stHpf, u32Rate, u32Freq);
        pstVqe->bHpf = MPP_TRUE;
    }
    if ((u32Mask & (AIO_VQE_MASK_ANR | AIO_VQE_MASK_RNR)) != 0) {
        ret = aio_anr_init(&pstVqe->stAnr, u32Rate);
        if (ret != SYS_ERR_OK)
            return ret;
        pstVqe->bAnr = MPP_TRUE;
    }
    if ((u32Mask & (AIO_VQE_MASK_AGC | AIO_VQE_MASK_HDR)) != 0) {
        S32 s32Target = -3, s32Max = 20;

        if (pAgc != NULL && pAgc->bUsrMode) {
            if (pAgc->s16TargetLevel >= 0 && pAgc->s16TargetLevel <= 31)
                s32Target = -(S32)pAgc->s16TargetLevel;
            if (pAgc->s16MaxGain >= 0 && pAgc->s16MaxGain <= 30)
                s32Max = pAgc->s16MaxGain;
        }
        aio_agc_init(&pstVqe->stAgc, u32Rate, s32Target, s32Max);
        pstVqe->bAgc = MPP_TRUE;
    }
    if ((u32Mask & AIO_VQE_MASK_EQ) != 0 && pEq != NULL) {
        aio_eq_init(&pstVqe->stEq, u32Rate, pEq->s8GainDb);
        pstVqe->bEq = MPP_TRUE;
    }
    if (bCapture && (u32Mask & AIO_VQE_MASK_DRC) != 0 && pDrcLev != NULL) {
        aio_drc_init(&pstVqe->stDrc, u32Rate, pDrcLev, s16Attack, s16Release);
        pstVqe->bDrc = MPP_TRUE;
    }

    return SYS_ERR_OK;
}

S32 aio_vqe_init(AioVqe *pstVqe, U32 u32Rate, U32 u32Mask, const AiVqeConfigS *pstCfg) {
    return vqe_build(pstVqe, u32Rate, u32Mask, MPP_TRUE, &pstCfg->stHpfCfg, &pstCfg->stAgcCfg, &pstCfg->stEqCfg,
        pstCfg->stDrcCfg.s16LevDb, pstCfg->stDrcCfg.s16AttackTime, pstCfg->stDrcCfg.s16ReleaseTime);
}

S32 aio_vqe_init_ao(AioVqe *pstVqe, U32 u32Rate, U32 u32Mask, const AoVqeConfigS *pstCfg) {
    return vqe_build(pstVqe, u32Rate, u32Mask, MPP_FALSE, &pstCfg->stHpfCfg, &pstCfg->stAgcCfg, &pstCfg->stEqCfg,
        NULL, 0, 0);
}

VOID aio_vqe_process(AioVqe *pstVqe, float *pfBuf, U32 u32Frames) {
    if (!pstVqe->bEnabled || u32Frames == 0)
        return;
    if (pstVqe->bHpf) {
        U32 i;

        for (i = 0; i < u32Frames; i++)
            pfBuf[i] = aio_biquad_run(&pstVqe->stHpf, pfBuf[i]);
    }
    if (pstVqe->bAnr)
        (VOID)aio_anr_process(&pstVqe->stAnr, pfBuf, u32Frames);
    if (pstVqe->bAgc)
        aio_agc_process(&pstVqe->stAgc, pfBuf, u32Frames);
    if (pstVqe->bEq)
        aio_eq_process(&pstVqe->stEq, pfBuf, u32Frames);
    if (pstVqe->bDrc)
        aio_drc_process(&pstVqe->stDrc, pfBuf, u32Frames);
}
