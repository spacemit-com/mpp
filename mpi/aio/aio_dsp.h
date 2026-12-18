/*
 *------------------------------------------------------------------------------
 * Copyright (C) 2026 SpacemiT (Beijing) Technology Co. Ltd.
 * Use of this source code is governed by the MIT license
 * that can be found in the LICENSE file.
 *
 * @File      :    aio_dsp.h
 * @Brief     :    In-process audio processing shared by AI and AO: digital
 *                 gain and fades, channel track modes, and the VQE chain
 *                 (HPF -> ANR -> AGC -> EQ -> DRC).
 *
 * All processing works on interleaved float samples in [-1, 1]. Rates and
 * frame sizes are fixed for the lifetime of one channel generation.
 *------------------------------------------------------------------------------
 */

#ifndef AIO_DSP_H
#define AIO_DSP_H

#include "aio_type.h"
#include "ai_type.h"
#include "ao_type.h"

/* Lowest gain the digital volume accepts; it means silence. */
#define AIO_VOLUME_MIN_DB (-120)
#define AIO_VOLUME_MAX_DB 0

/* ======================== Gain and fades ======================== */

/*
 * Linear gain with a linear ramp. A fade rate of 2^k finishes in
 * AIO_FADE_BASE_SAMPLES >> k samples (at least one), which at 48 kHz is
 * 85 ms for AUDIO_FADE_RATE_1 down to 0.7 ms for AUDIO_FADE_RATE_128.
 */
#define AIO_FADE_BASE_SAMPLES 4096U

typedef struct _AioGain {
    float fCurrent;
    float fTarget;
    float fStep;
    U32 u32Remaining;
} AioGain;

float aio_db_to_linear(S32 s32Db);
/* Start a ramp to s32TargetDb; u32Samples == 0 applies it immediately. */
VOID aio_gain_set(AioGain *pstGain, S32 s32TargetDb, U32 u32Samples);
/* Number of samples a fade rate stands for, 1 for an invalid rate. */
U32 aio_fade_samples(AudioFadeRate eRate);
/* Advance in place over u32Samples interleaved samples; returns unity when
 * no ramp is pending. */
VOID aio_gain_apply(AioGain *pstGain, float *pfBuf, U32 u32Samples, U32 u32Channels);

/* ======================== Track mode ======================== */

/*
 * Apply an AudioTrackMode to an interleaved frame in place. Only the first
 * two channels take part; further channels pass through unchanged. Modes
 * that need stereo are ignored on a mono frame.
 */
VOID aio_track_apply(AudioTrackMode eMode, float *pfBuf, U32 u32Frames, U32 u32Channels);

/* ======================== VQE ======================== */

typedef struct _AioBiquad {
    float fB0;
    float fB1;
    float fB2;
    float fA1;
    float fA2;
    float fZ1;
    float fZ2;
} AioBiquad;

/* Second-order Butterworth high-pass at u32Rate. */
VOID aio_biquad_hpf(AioBiquad *pstBq, U32 u32Rate, U32 u32Freq);
/* Peaking EQ section with gain s32GainDb at u32Freq (Q = 1.4). */
VOID aio_biquad_peaking(AioBiquad *pstBq, U32 u32Rate, U32 u32Freq, S32 s32GainDb);
VOID aio_biquad_reset(AioBiquad *pstBq);
float aio_biquad_run(AioBiquad *pstBq, float fIn);

/* ---- Noise reduction (spectral subtraction) ---- */

#define AIO_ANR_FFT_SIZE 256U
#define AIO_ANR_HOP (AIO_ANR_FFT_SIZE / 2U)

typedef struct _AioAnr {
    U32 u32Rate;
    U32 u32FftSize;
    U32 u32Hop;
    /* Bumped on every reset so the FFT tables are built once. */
    BOOL bReady;
    float *pfWindow;
    float *pfTwiddleRe;
    float *pfTwiddleIm;
    U32 *pu32Bitrev;
    float *pfInFifo;   /* analysis window, u32FftSize samples */
    float *pfTail;     /* overlap-add tail of the previous block */
    float *pfNew;      /* new samples of the current hop */
    float *pfOutFifo;  /* processed samples not consumed yet */
    U32 u32FifoLen;    /* new samples collected so far */
    U32 u32OutLen;
    U32 u32OutHead;
    float *pfNoise;    /* per-bin noise estimate, one channel at a time */
    float *pfSmooth;   /* smoothed suppression gain */
    float *pfRe;
    float *pfIm;
    float *pfMag;
    float *pfTmp;
    U32 u32NoiseFrames;
    BOOL bPrimed;
    float fMinFrame; /* running minimum frame energy, for the VAD */
} AioAnr;

S32 aio_anr_init(AioAnr *pstAnr, U32 u32Rate);
VOID aio_anr_destroy(AioAnr *pstAnr);
VOID aio_anr_reset(AioAnr *pstAnr);
/*
 * Process u32Frames samples of ONE channel in place (stride 1). The output
 * lags the input by one hop; the first hop of output is silence. Returns
 * SYS_ERR_* only on misuse.
 */
S32 aio_anr_process(AioAnr *pstAnr, float *pfBuf, U32 u32Frames);

/* ---- Automatic gain control ---- */

typedef struct _AioAgc {
    U32 u32Rate;
    float fTargetLevel; /* linear RMS target */
    float fMaxGain;     /* linear */
    float fMinGain;
    float fAttack;
    float fRelease;
    float fGain;
    BOOL bPrimed;
} AioAgc;

VOID aio_agc_init(AioAgc *pstAgc, U32 u32Rate, S32 s32TargetDbfs, S32 s32MaxGainDb);
VOID aio_agc_reset(AioAgc *pstAgc);
VOID aio_agc_process(AioAgc *pstAgc, float *pfBuf, U32 u32Frames);

/* ---- Dynamics (DRC) ---- */

typedef struct _AioDrc {
    U32 u32Rate;
    BOOL bEnabled;
    float fAttack;
    float fRelease;
    float fThresholdDb[VQE_DRC_SEC_NUM];
    float fEnvDb;
    float fGainDb;
} AioDrc;

VOID aio_drc_init(AioDrc *pstDrc, U32 u32Rate, const S16 s16LevDb[VQE_DRC_SEC_NUM], S16 s16AttackMs,
    S16 s16ReleaseMs);
VOID aio_drc_reset(AioDrc *pstDrc);
VOID aio_drc_process(AioDrc *pstDrc, float *pfBuf, U32 u32Frames);

/* ---- Equalizer ---- */

typedef struct _AioEq {
    U32 u32Bands;
    U32 u32Freq[VQE_EQ_BAND_NUM];
    AioBiquad astBq[VQE_EQ_BAND_NUM];
} AioEq;

VOID aio_eq_init(AioEq *pstEq, U32 u32Rate, const S8 s8GainDb[VQE_EQ_BAND_NUM]);
VOID aio_eq_reset(AioEq *pstEq);
VOID aio_eq_process(AioEq *pstEq, float *pfBuf, U32 u32Frames);

/* ---- Whole VQE chain of one channel ---- */

/* ---- Echo canceller (AEC) ---- */

#define AIO_AEC_MAX_PARTS 8

/*
 * Partitioned block frequency-domain adaptive filter (PBFDAF). One block of
 * u32Block samples is transformed with a u32Fft-point FFT (twice the block);
 * the filter has u32Parts partitions of u32Block taps each, so the echo tail
 * it models is u32Parts * u32Block samples (64 ms or more at every rate).
 */
typedef struct _AioAec {
    U32 u32Rate;
    U32 u32Block;
    U32 u32Fft;
    U32 u32Parts;
    BOOL bReady;
    float *pfTwRe;
    float *pfTwIm;
    U32 *pu32Bitrev;
    float *pfWre;    /* filter weights, u32Parts spectra */
    float *pfWim;
    float *pfXre;    /* spectra of the last u32Parts reference blocks */
    float *pfXim;
    U32 u32XCur;
    float *pfPwr;    /* smoothed reference power per bin */
    float *pfRefPrev;
    float *pfMicFifo;
    float *pfRefFifo;
    U32 u32InLen;
    float *pfOutFifo;
    U32 u32OutLen;
    U32 u32OutHead;
    U64 u64OutTotal;
    U64 u64Produced;
    float *pfTmpRe;
    float *pfTmpIm;
    float *pfYre;
    float *pfYim;
    float *pfEre;
    float *pfEim;
} AioAec;

S32 aio_aec_init(AioAec *pstAec, U32 u32Rate);
VOID aio_aec_destroy(AioAec *pstAec);
VOID aio_aec_reset(AioAec *pstAec);
/*
 * Process u32Frames samples of ONE channel in place (stride 1). pfRef is the
 * far-end reference for the same span, or NULL when there is none (the signal
 * passes through; the filter is fed zeros). The output lags the input by one
 * block, u32Block samples; the first u32Block outputs are silence.
 */
VOID aio_aec_process(AioAec *pstAec, float *pfBuf, const float *pfRef, U32 u32Frames);

typedef struct _AioVqe {
    BOOL bEnabled;
    U32 u32Mask;
    U32 u32Rate;
    AioBiquad stHpf;
    BOOL bHpf;
    AioAnr stAnr;
    BOOL bAnr;
    AioAec stAec;
    BOOL bAec;
    AioAgc stAgc;
    BOOL bAgc;
    AioEq stEq;
    BOOL bEq;
    AioDrc stDrc;
    BOOL bDrc;
} AioVqe;

/* bEnabled starts MPP_FALSE; call aio_vqe_configure() then enable it. */
S32 aio_vqe_init(AioVqe *pstVqe, U32 u32Rate, U32 u32Mask, const AiVqeConfigS *pstCfg);
S32 aio_vqe_init_ao(AioVqe *pstVqe, U32 u32Rate, U32 u32Mask, const AoVqeConfigS *pstCfg);
VOID aio_vqe_destroy(AioVqe *pstVqe);
VOID aio_vqe_reset(AioVqe *pstVqe);
VOID aio_vqe_process(AioVqe *pstVqe, float *pfBuf, U32 u32Frames);
/* Same, with the far-end reference for the AEC stage (NULL: none). */
VOID aio_vqe_process_ref(AioVqe *pstVqe, float *pfBuf, U32 u32Frames, const float *pfRef);
BOOL aio_vqe_mask_supported(U32 u32Mask, BOOL bCapture);

#endif /* AIO_DSP_H */
