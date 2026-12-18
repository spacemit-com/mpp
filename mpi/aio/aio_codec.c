/*
 *------------------------------------------------------------------------------
 * Copyright (C) 2026 SpacemiT (Beijing) Technology Co. Ltd.
 * Use of this source code is governed by the MIT license
 * that can be found in the LICENSE file.
 *
 * @File      :    aio_codec.c
 * @Brief     :    Built-in voice codecs of AI/AO, see aio_codec.h.
 *------------------------------------------------------------------------------
 */

#include "aio_codec.h"

#include <stdint.h>
#include <string.h>

#include "sys_type.h"

/* ======================== G.711 ======================== */

/*
 * Segment ends of the 13-bit (A-law) and 14-bit (mu-law) magnitude, the
 * classic table-free formulation of ITU-T G.711.
 */
static const S16 g_as16SegAEnd[8] = {0x1F, 0x3F, 0x7F, 0xFF, 0x1FF, 0x3FF, 0x7FF, 0xFFF};
static const S16 g_as16SegUEnd[8] = {0x3F, 0x7F, 0xFF, 0x1FF, 0x3FF, 0x7FF, 0xFFF, 0x1FFF};

#define G711_ULAW_BIAS 0x84
#define G711_ULAW_CLIP 8159

static S32 g711_segment(S32 s32Val, const S16 *ps16End) {
    S32 i;

    for (i = 0; i < 8; i++) {
        if (s32Val <= ps16End[i])
            return i;
    }

    return 8;
}

U8 aio_g711_alaw_encode(S16 s16Pcm) {
    S32 s32Val = s16Pcm >> 3;
    S32 s32Mask, s32Seg;
    U8 u8Code;

    if (s32Val >= 0) {
        s32Mask = 0xD5;
    } else {
        s32Mask = 0x55;
        s32Val = -s32Val - 1;
    }
    s32Seg = g711_segment(s32Val, g_as16SegAEnd);
    if (s32Seg >= 8)
        return (U8)(0x7F ^ s32Mask);
    u8Code = (U8)(s32Seg << 4);
    u8Code |= (U8)((s32Seg < 2 ? s32Val >> 1 : s32Val >> s32Seg) & 0x0F);

    return (U8)(u8Code ^ s32Mask);
}

S16 aio_g711_alaw_decode(U8 u8Code) {
    S32 s32Seg, s32Val;

    u8Code ^= 0x55;
    s32Val = (u8Code & 0x0F) << 4;
    s32Seg = (u8Code & 0x70) >> 4;
    if (s32Seg == 0)
        s32Val += 8;
    else
        s32Val = (s32Val + 0x108) << (s32Seg - 1);

    return (S16)((u8Code & 0x80) ? s32Val : -s32Val);
}

U8 aio_g711_ulaw_encode(S16 s16Pcm) {
    S32 s32Val = s16Pcm >> 2;
    S32 s32Mask, s32Seg;

    if (s32Val < 0) {
        s32Val = -s32Val;
        s32Mask = 0x7F;
    } else {
        s32Mask = 0xFF;
    }
    if (s32Val > G711_ULAW_CLIP)
        s32Val = G711_ULAW_CLIP;
    s32Val += G711_ULAW_BIAS >> 2;
    s32Seg = g711_segment(s32Val, g_as16SegUEnd);
    if (s32Seg >= 8)
        return (U8)(0x7F ^ s32Mask);

    return (U8)(((s32Seg << 4) | ((s32Val >> (s32Seg + 1)) & 0x0F)) ^ s32Mask);
}

S16 aio_g711_ulaw_decode(U8 u8Code) {
    S32 s32Val;

    u8Code = (U8)~u8Code;
    s32Val = ((u8Code & 0x0F) << 3) + G711_ULAW_BIAS;
    s32Val <<= (u8Code & 0x70) >> 4;

    return (S16)((u8Code & 0x80) ? (G711_ULAW_BIAS - s32Val) : (s32Val - G711_ULAW_BIAS));
}

/* ======================== G.726 ======================== */

/*
 * ITU-T G.726 Section 4 "Computational details", in the arrangement FFmpeg's
 * g726.c uses: the state is updated right after a code word is known, so the
 * signal estimate and the scale factor of the next sample are ready when it
 * arrives. test_aio_codec holds all four rates bit for bit against FFmpeg.
 */

typedef struct _G726Tables {
    const S16 *ps16Quant;  /* decision levels of the log difference */
    U32 u32Levels;
    const S16 *ps16Iquant; /* reconstruction levels, by code word */
    const S16 *ps16W;      /* scale factor multipliers W(I) */
    const U8 *pu8F;        /* rate-of-change weights F(I) */
} G726Tables;

static const S16 g_as16Quant16[] = {260};
static const S16 g_as16Iquant16[] = {116, 365, 365, 116};
static const S16 g_as16W16[] = {-22, 439, 439, -22};
static const U8 g_au8F16[] = {0, 7, 7, 0};

static const S16 g_as16Quant24[] = {7, 217, 330};
static const S16 g_as16Iquant24[] = {INT16_MIN, 135, 273, 373, 373, 273, 135, INT16_MIN};
static const S16 g_as16W24[] = {-4, 30, 137, 582, 582, 137, 30, -4};
static const U8 g_au8F24[] = {0, 1, 2, 7, 7, 2, 1, 0};

static const S16 g_as16Quant32[] = {-125, 79, 177, 245, 299, 348, 399};
static const S16 g_as16Iquant32[] = {INT16_MIN, 4, 135, 213, 273, 323, 373, 425, 425, 373, 323, 273, 213, 135, 4,
    INT16_MIN};
static const S16 g_as16W32[] = {-12, 18, 41, 64, 112, 198, 355, 1122, 1122, 355, 198, 112, 64, 41, 18, -12};
static const U8 g_au8F32[] = {0, 0, 0, 1, 1, 1, 3, 7, 7, 3, 1, 1, 1, 0, 0, 0};

static const S16 g_as16Quant40[] = {-122, -16, 67, 138, 197, 249, 297, 338, 377, 412, 444, 474, 501, 527, 552};
static const S16 g_as16Iquant40[] = {INT16_MIN, -66, 28, 104, 169, 224, 274, 318, 358, 395, 429, 459, 488, 514, 539,
    566, 566, 539, 514, 488, 459, 429, 395, 358, 318, 274, 224, 169, 104, 28, -66, INT16_MIN};
static const S16 g_as16W40[] = {14, 14, 24, 39, 40, 41, 58, 100, 141, 179, 219, 280, 358, 440, 529, 696, 696, 529,
    440, 358, 280, 219, 179, 141, 100, 58, 41, 40, 39, 24, 14, 14};
static const U8 g_au8F40[] = {0, 0, 0, 0, 0, 1, 1, 1, 1, 1, 2, 3, 4, 5, 6, 6, 6, 6, 5, 4, 3, 2, 1, 1, 1, 1, 1, 0, 0,
    0, 0, 0};

static const G726Tables g_astG726[4] = {
    {g_as16Quant16, 1, g_as16Iquant16, g_as16W16, g_au8F16},
    {g_as16Quant24, 3, g_as16Iquant24, g_as16W24, g_au8F24},
    {g_as16Quant32, 7, g_as16Iquant32, g_as16W32, g_au8F32},
    {g_as16Quant40, 15, g_as16Iquant40, g_as16W40, g_au8F40},
};

/* floor(log2(v)) for v in 1..65535, 0 for 0. */
static S32 g726_log2(S32 s32Val) {
    S32 s32N = 0;

    while (s32N < 15 && (s32Val >> (s32N + 1)) != 0)
        s32N++;

    return s32N;
}

static S32 g726_clip(S32 s32Val, S32 s32Min, S32 s32Max) {
    return s32Val < s32Min ? s32Min : (s32Val > s32Max ? s32Max : s32Val);
}

static S32 g726_sgn(S32 s32Val) {
    return s32Val < 0 ? -1 : 1;
}

static VOID g726_to_float(S32 s32Val, AioG726Float *pstOut) {
    pstOut->u8Sign = s32Val < 0 ? 1 : 0;
    if (s32Val < 0)
        s32Val = -s32Val;
    pstOut->u8Exp = (U8)(g726_log2(s32Val) + (s32Val != 0 ? 1 : 0));
    pstOut->u8Mant = (U8)(s32Val != 0 ? (s32Val << 6) >> pstOut->u8Exp : 1 << 5);
}

/* FMULT. The result is a 16-bit quantity in the standard. */
static S32 g726_mult(const AioG726Float *pstA, const AioG726Float *pstB) {
    S32 s32Exp = pstA->u8Exp + pstB->u8Exp;
    S32 s32Res = ((pstA->u8Mant * pstB->u8Mant) + 0x30) >> 4;

    s32Res = s32Exp > 19 ? s32Res << (s32Exp - 19) : s32Res >> (19 - s32Exp);

    return (S16)((pstA->u8Sign ^ pstB->u8Sign) ? -s32Res : s32Res);
}

VOID aio_g726_init(AioG726State *pstState, U32 u32Bits) {
    S32 i;

    memset(pstState, 0, sizeof(*pstState));
    pstState->u32Bits = u32Bits;
    for (i = 0; i < 2; i++) {
        pstState->astSr[i].u8Mant = 1 << 5;
        pstState->as32Pk[i] = 1;
    }
    for (i = 0; i < 6; i++)
        pstState->astDq[i].u8Mant = 1 << 5;
    pstState->s32Yu = 544;
    pstState->s32Yl = 34816;
    pstState->s32Y = 544;
}

/* 4.2.2 adaptive quantizer: the code word of difference s32D. */
static U32 g726_quant(const AioG726State *pstState, S32 s32D) {
    const G726Tables *pstTab = &g_astG726[pstState->u32Bits - 2];
    const U32 u32Mask = (1U << pstState->u32Bits) - 1U;
    BOOL bNegative = s32D < 0;
    S32 s32Exp, s32Dln;
    U32 i = 0;

    if (bNegative)
        s32D = -s32D;
    s32Exp = g726_log2(s32D);
    s32Dln = ((s32Exp << 7) + (((s32D << 7) >> s32Exp) & 0x7F)) - (pstState->s32Y >> 2);
    while (i < pstTab->u32Levels && pstTab->ps16Quant[i] < s32Dln)
        i++;
    if (bNegative)
        i = ~i;
    /* Only 16 kbit/s has a zero code; elsewhere it goes as the all-ones one. */
    if (pstState->u32Bits != 2 && (i & u32Mask) == 0 && !bNegative)
        i = 0xFF;

    return i & u32Mask;
}

/* 4.2.3 inverse adaptive quantizer: magnitude of the quantized difference. */
static S32 g726_inverse_quant(const AioG726State *pstState, U32 u32I) {
    S32 s32Dql = g_astG726[pstState->u32Bits - 2].ps16Iquant[u32I] + (pstState->s32Y >> 2);
    S32 s32Dex = (s32Dql >> 7) & 0xF;
    S32 s32Dqt = (1 << 7) + (s32Dql & 0x7F);

    return (S16)(s32Dql < 0 ? 0 : ((s32Dqt << s32Dex) >> 7));
}

/* Reconstruct the sample of code word u32I and adapt everything to it. */
static VOID g726_step(AioG726State *pstState, U32 u32I) {
    const G726Tables *pstTab = &g_astG726[pstState->u32Bits - 2];
    const BOOL bNegative = (u32I >> (pstState->u32Bits - 1)) != 0;
    S32 s32Dq = g726_inverse_quant(pstState, u32I);
    S32 s32Ylint = pstState->s32Yl >> 15;
    S32 s32Ylfrac = (pstState->s32Yl >> 10) & 0x1F;
    S32 s32Thr2 = s32Ylint > 9 ? 0x1F << 10 : (0x20 + s32Ylfrac) << s32Ylint;
    BOOL bTr = pstState->s32Td == 1 && s32Dq > ((3 * s32Thr2) >> 2);
    S32 s32Re, s32Pk0, s32Dq0, s32Al, i;
    AioG726Float stTmp;

    if (bNegative)
        s32Dq = -s32Dq;
    s32Re = (S16)(pstState->s32Se + s32Dq);

    /* 4.2.6 adaptive predictor. */
    s32Pk0 = (pstState->s32Sez + s32Dq) != 0 ? g726_sgn(pstState->s32Sez + s32Dq) : 0;
    s32Dq0 = s32Dq != 0 ? g726_sgn(s32Dq) : 0;
    if (bTr) {
        memset(pstState->as32A, 0, sizeof(pstState->as32A));
        memset(pstState->as32B, 0, sizeof(pstState->as32B));
    } else {
        /* The limit really is -256..255. */
        S32 s32Fa1 = g726_clip((-pstState->as32A[0] * pstState->as32Pk[0] * s32Pk0) >> 5, -256, 255);

        pstState->as32A[1] += 128 * s32Pk0 * pstState->as32Pk[1] + s32Fa1 - (pstState->as32A[1] >> 7);
        pstState->as32A[1] = g726_clip(pstState->as32A[1], -12288, 12288);
        pstState->as32A[0] += 64 * 3 * s32Pk0 * pstState->as32Pk[0] - (pstState->as32A[0] >> 8);
        pstState->as32A[0] = g726_clip(pstState->as32A[0], -(15360 - pstState->as32A[1]),
            15360 - pstState->as32A[1]);
        for (i = 0; i < 6; i++)
            pstState->as32B[i] += 128 * s32Dq0 * (pstState->astDq[i].u8Sign ? -1 : 1) - (pstState->as32B[i] >> 8);
    }

    pstState->as32Pk[1] = pstState->as32Pk[0];
    pstState->as32Pk[0] = s32Pk0 != 0 ? s32Pk0 : 1;
    pstState->astSr[1] = pstState->astSr[0];
    g726_to_float(s32Re, &pstState->astSr[0]);
    for (i = 5; i > 0; i--)
        pstState->astDq[i] = pstState->astDq[i - 1];
    g726_to_float(s32Dq, &pstState->astDq[0]);
    /* The sign of a zero difference is the sign of its code word. */
    pstState->astDq[0].u8Sign = bNegative ? 1 : 0;

    pstState->s32Td = pstState->as32A[1] < -11776 ? 1 : 0;

    /* 4.2.5 adaptation speed control. */
    pstState->s32Dms += (pstTab->pu8F[u32I] << 4) + ((-pstState->s32Dms) >> 5);
    pstState->s32Dml += (pstTab->pu8F[u32I] << 4) + ((-pstState->s32Dml) >> 7);
    if (bTr) {
        pstState->s32Ap = 256;
    } else {
        S32 s32Diff = (pstState->s32Dms << 2) - pstState->s32Dml;

        pstState->s32Ap += (-pstState->s32Ap) >> 4;
        if (pstState->s32Y <= 1535 || pstState->s32Td != 0 ||
            (s32Diff < 0 ? -s32Diff : s32Diff) >= (pstState->s32Dml >> 3))
            pstState->s32Ap += 0x20;
    }

    /* 4.2.4 quantizer scale factor adaptation. */
    pstState->s32Yu = g726_clip(pstState->s32Y + pstTab->ps16W[u32I] + ((-pstState->s32Y) >> 5), 544, 5120);
    pstState->s32Yl += pstState->s32Yu + ((-pstState->s32Yl) >> 6);
    s32Al = pstState->s32Ap >= 256 ? 1 << 6 : pstState->s32Ap >> 2;
    pstState->s32Y = (pstState->s32Yl + (pstState->s32Yu - (pstState->s32Yl >> 6)) * s32Al) >> 6;

    /* Signal estimate of the next sample. */
    pstState->s32Se = 0;
    for (i = 0; i < 6; i++) {
        g726_to_float(pstState->as32B[i] >> 2, &stTmp);
        pstState->s32Se += g726_mult(&stTmp, &pstState->astDq[i]);
    }
    pstState->s32Sez = pstState->s32Se >> 1;
    for (i = 0; i < 2; i++) {
        g726_to_float(pstState->as32A[i] >> 2, &stTmp);
        pstState->s32Se += g726_mult(&stTmp, &pstState->astSr[i]);
    }
    pstState->s32Se >>= 1;

    /* 14 bits back to 16. */
    pstState->s32Re = s32Re * 4;
}

U8 aio_g726_encode(AioG726State *pstState, S16 s16Pcm) {
    /* The coder works on 14-bit linear samples. */
    U32 u32I = g726_quant(pstState, s16Pcm / 4 - pstState->s32Se);

    g726_step(pstState, u32I);

    return (U8)u32I;
}

S16 aio_g726_decode(AioG726State *pstState, U8 u8Code) {
    g726_step(pstState, u8Code & ((1U << pstState->u32Bits) - 1U));

    return (S16)g726_clip(pstState->s32Re, -32768, 32767);
}

/* ======================== IMA / DVI ADPCM ======================== */

static const S32 g_as32AdpcmIndex[16] = {-1, -1, -1, -1, 2, 4, 6, 8, -1, -1, -1, -1, 2, 4, 6, 8};

static const S32 g_as32AdpcmStep[89] = {
    7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50, 55, 60, 66, 73, 80, 88, 97, 107,
    118, 130, 143, 157, 173, 190, 209, 230, 253, 279, 307, 337, 371, 408, 449, 494, 544, 598, 658, 724, 796, 876, 963,
    1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066, 2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358, 5894,
    6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794,
    32767};

VOID aio_adpcm_init(AioAdpcmState *pstState) {
    pstState->s32Pred = 0;
    pstState->s32Index = 0;
}

static VOID adpcm_advance(AioAdpcmState *pstState, U8 u8Code, S32 s32Diff) {
    pstState->s32Pred += (u8Code & 8) ? -s32Diff : s32Diff;
    if (pstState->s32Pred > 32767)
        pstState->s32Pred = 32767;
    else if (pstState->s32Pred < -32768)
        pstState->s32Pred = -32768;
    pstState->s32Index += g_as32AdpcmIndex[u8Code & 0x0F];
    if (pstState->s32Index < 0)
        pstState->s32Index = 0;
    else if (pstState->s32Index > 88)
        pstState->s32Index = 88;
}

U8 aio_adpcm_encode(AioAdpcmState *pstState, S16 s16Pcm) {
    S32 s32Step = g_as32AdpcmStep[pstState->s32Index];
    S32 s32Diff = s16Pcm - pstState->s32Pred;
    S32 s32VpDiff = s32Step >> 3;
    U8 u8Code = 0;

    if (s32Diff < 0) {
        u8Code = 8;
        s32Diff = -s32Diff;
    }
    if (s32Diff >= s32Step) {
        u8Code |= 4;
        s32Diff -= s32Step;
        s32VpDiff += s32Step;
    }
    s32Step >>= 1;
    if (s32Diff >= s32Step) {
        u8Code |= 2;
        s32Diff -= s32Step;
        s32VpDiff += s32Step;
    }
    s32Step >>= 1;
    if (s32Diff >= s32Step) {
        u8Code |= 1;
        s32VpDiff += s32Step;
    }
    adpcm_advance(pstState, u8Code, s32VpDiff);

    return u8Code;
}

S16 aio_adpcm_decode(AioAdpcmState *pstState, U8 u8Code) {
    S32 s32Step = g_as32AdpcmStep[pstState->s32Index];
    S32 s32VpDiff = s32Step >> 3;

    u8Code &= 0x0F;
    if (u8Code & 4)
        s32VpDiff += s32Step;
    if (u8Code & 2)
        s32VpDiff += s32Step >> 1;
    if (u8Code & 1)
        s32VpDiff += s32Step >> 2;
    adpcm_advance(pstState, u8Code, s32VpDiff);

    return (S16)pstState->s32Pred;
}

/* ======================== Frame codecs ======================== */

#define ADPCM_HEADER_BYTES 4U

BOOL aio_codec_builtin(AudioCodecType eType) {
    return eType == AUDIO_CODEC_G711A || eType == AUDIO_CODEC_G711U || eType == AUDIO_CODEC_G726 ||
        eType == AUDIO_CODEC_ADPCM || eType == AUDIO_CODEC_LPCM;
}

static S32 codec_setup(AioCodec *pstCodec, AudioCodecType eType, U32 u32Option) {
    memset(pstCodec, 0, sizeof(*pstCodec));
    pstCodec->eType = eType;
    switch (eType) {
        case AUDIO_CODEC_G711A:
        case AUDIO_CODEC_G711U:
        case AUDIO_CODEC_LPCM:
            return SYS_ERR_OK;
        case AUDIO_CODEC_G726:
            if (u32Option == AIO_CODEC_OPT_DEFAULT)
                u32Option = G726_32K;
            if (u32Option >= G726_BPS_MAX)
                return SYS_ERR_INVAL;
            pstCodec->u32Option = u32Option;
            aio_g726_init(&pstCodec->stG726, u32Option + 2U);
            return SYS_ERR_OK;
        case AUDIO_CODEC_ADPCM:
            if (u32Option == AIO_CODEC_OPT_DEFAULT)
                u32Option = ADPCM_TYPE_DVI4;
            if (u32Option >= ADPCM_TYPE_MAX)
                return SYS_ERR_INVAL;
            pstCodec->u32Option = u32Option;
            aio_adpcm_init(&pstCodec->stAdpcm);
            return SYS_ERR_OK;
        default:
            return SYS_ERR_INVAL;
    }
}

S32 aio_codec_enc_open(AioCodec *pstCodec, AudioCodecType eType, U32 u32Option, U32 u32Points) {
    S32 ret = codec_setup(pstCodec, eType, u32Option);

    if (ret != SYS_ERR_OK)
        return ret;
    if (u32Points == 0 || u32Points > MAX_AIO_POINT_NUM)
        return SYS_ERR_INVAL;
    if (eType == AUDIO_CODEC_G726 && (u32Points * pstCodec->stG726.u32Bits) % 8 != 0)
        return SYS_ERR_INVAL;
    if (eType == AUDIO_CODEC_ADPCM) {
        if (pstCodec->u32Option == ADPCM_TYPE_IMA ? (u32Points % 8 != 1) : (u32Points % 2 != 0))
            return SYS_ERR_INVAL;
    }
    pstCodec->u32Points = u32Points;

    return SYS_ERR_OK;
}

U32 aio_codec_enc_bytes(const AioCodec *pstCodec) {
    const U32 u32Points = pstCodec->u32Points;

    switch (pstCodec->eType) {
        case AUDIO_CODEC_G711A:
        case AUDIO_CODEC_G711U:
            return u32Points;
        case AUDIO_CODEC_LPCM:
            return u32Points * 2;
        case AUDIO_CODEC_G726:
            return u32Points * pstCodec->stG726.u32Bits / 8;
        case AUDIO_CODEC_ADPCM:
            if (pstCodec->u32Option == ADPCM_TYPE_ORG_DVI4)
                return u32Points / 2;
            if (pstCodec->u32Option == ADPCM_TYPE_DVI4)
                return ADPCM_HEADER_BYTES + u32Points / 2;
            return ADPCM_HEADER_BYTES + (u32Points - 1) / 2;
        default:
            return 0;
    }
}

/* Nibbles of the DVI family: first sample in the high nibble. */
static U32 codec_dvi_encode(AioAdpcmState *pstState, const S16 *ps16In, U32 u32Points, U8 *pu8Out) {
    U32 i;

    for (i = 0; i + 1 < u32Points; i += 2) {
        U8 u8Hi = aio_adpcm_encode(pstState, ps16In[i]);

        pu8Out[i / 2] = (U8)((u8Hi << 4) | aio_adpcm_encode(pstState, ps16In[i + 1]));
    }

    return u32Points / 2;
}

U32 aio_codec_encode(AioCodec *pstCodec, const S16 *ps16In, U8 *pu8Out) {
    const U32 u32Points = pstCodec->u32Points;
    U32 i;

    switch (pstCodec->eType) {
        case AUDIO_CODEC_G711A:
            for (i = 0; i < u32Points; i++)
                pu8Out[i] = aio_g711_alaw_encode(ps16In[i]);
            return u32Points;
        case AUDIO_CODEC_G711U:
            for (i = 0; i < u32Points; i++)
                pu8Out[i] = aio_g711_ulaw_encode(ps16In[i]);
            return u32Points;
        case AUDIO_CODEC_LPCM:
            for (i = 0; i < u32Points; i++) {
                pu8Out[2 * i] = (U8)((U16)ps16In[i] & 0xFF);
                pu8Out[2 * i + 1] = (U8)((U16)ps16In[i] >> 8);
            }
            return u32Points * 2;
        case AUDIO_CODEC_G726: {
            const U32 u32Bits = pstCodec->stG726.u32Bits;
            U32 u32Acc = 0, u32Cnt = 0, u32Len = 0;

            for (i = 0; i < u32Points; i++) {
                u32Acc |= (U32)aio_g726_encode(&pstCodec->stG726, ps16In[i]) << u32Cnt;
                u32Cnt += u32Bits;
                while (u32Cnt >= 8) {
                    pu8Out[u32Len++] = (U8)(u32Acc & 0xFF);
                    u32Acc >>= 8;
                    u32Cnt -= 8;
                }
            }
            return u32Len;
        }
        case AUDIO_CODEC_ADPCM: {
            AioAdpcmState *pstState = &pstCodec->stAdpcm;

            if (pstCodec->u32Option == ADPCM_TYPE_ORG_DVI4)
                return codec_dvi_encode(pstState, ps16In, u32Points, pu8Out);
            if (pstCodec->u32Option == ADPCM_TYPE_DVI4) {
                /* The state the decoder starts this frame from. */
                pu8Out[0] = (U8)(((U32)pstState->s32Pred >> 8) & 0xFF);
                pu8Out[1] = (U8)((U32)pstState->s32Pred & 0xFF);
                pu8Out[2] = (U8)pstState->s32Index;
                pu8Out[3] = 0;
                return ADPCM_HEADER_BYTES + codec_dvi_encode(pstState, ps16In, u32Points, pu8Out + 4);
            }
            /* IMA block: the first sample is sent as is and predicts the rest. */
            pstState->s32Pred = ps16In[0];
            pu8Out[0] = (U8)((U16)ps16In[0] & 0xFF);
            pu8Out[1] = (U8)((U16)ps16In[0] >> 8);
            pu8Out[2] = (U8)pstState->s32Index;
            pu8Out[3] = 0;
            for (i = 1; i + 1 < u32Points; i += 2) {
                U8 u8Lo = aio_adpcm_encode(pstState, ps16In[i]);

                pu8Out[ADPCM_HEADER_BYTES + (i - 1) / 2] =
                    (U8)(u8Lo | (aio_adpcm_encode(pstState, ps16In[i + 1]) << 4));
            }
            return ADPCM_HEADER_BYTES + (u32Points - 1) / 2;
        }
        default:
            return 0;
    }
}

S32 aio_codec_dec_open(AioCodec *pstCodec, AudioCodecType eType, U32 u32Option, U32 u32Points, BOOL bStream) {
    S32 ret;
    U32 u32Opt = u32Option;

    /* Resolve the default first: the checks below look at the real option. */
    if (eType == AUDIO_CODEC_ADPCM && u32Opt == AIO_CODEC_OPT_DEFAULT)
        u32Opt = ADPCM_TYPE_DVI4;
    /* Check everything before touching the codec: a refused call leaves it as it was. */
    if (bStream && eType == AUDIO_CODEC_ADPCM && u32Opt != ADPCM_TYPE_ORG_DVI4)
        return SYS_ERR_INVAL;
    if (eType == AUDIO_CODEC_ADPCM && u32Opt == ADPCM_TYPE_IMA &&
        (u32Points == 0 || u32Points > MAX_AIO_POINT_NUM || u32Points % 8 != 1))
        return SYS_ERR_INVAL;
    if (eType == AUDIO_CODEC_ADPCM && u32Opt == ADPCM_TYPE_DVI4 &&
        (u32Points == 0 || u32Points > MAX_AIO_POINT_NUM || u32Points % 2 != 0))
        return SYS_ERR_INVAL;
    if (eType == AUDIO_CODEC_ADPCM && u32Opt == ADPCM_TYPE_ORG_DVI4 && !bStream && u32Points > 0 &&
        (u32Points > MAX_AIO_POINT_NUM || u32Points % 2 != 0))
        return SYS_ERR_INVAL;
    if (eType == AUDIO_CODEC_G726) {
        U32 u32Bits;

        if (u32Opt != AIO_CODEC_OPT_DEFAULT && u32Opt >= G726_BPS_MAX)
            return SYS_ERR_INVAL;
        u32Bits = (u32Opt == AIO_CODEC_OPT_DEFAULT ? G726_32K : u32Opt) + 2U;
        if (u32Points > MAX_AIO_POINT_NUM || (!bStream && u32Points > 0 && (u32Points * u32Bits) % 8 != 0))
            return SYS_ERR_INVAL;
    }
    ret = codec_setup(pstCodec, eType, u32Option);
    if (ret != SYS_ERR_OK)
        return ret;
    if (eType == AUDIO_CODEC_ADPCM && pstCodec->u32Option == ADPCM_TYPE_IMA) {
        pstCodec->u32Points = u32Points;
        pstCodec->u32FrameBytes = ADPCM_HEADER_BYTES + (u32Points - 1) / 2;
    } else if (eType == AUDIO_CODEC_ADPCM && pstCodec->u32Option == ADPCM_TYPE_DVI4) {
        pstCodec->u32Points = u32Points;
        pstCodec->u32FrameBytes = ADPCM_HEADER_BYTES + u32Points / 2;
    }

    return SYS_ERR_OK;
}

VOID aio_codec_dec_reset(AioCodec *pstCodec) {
    pstCodec->u32BitBuf = 0;
    pstCodec->u32BitCnt = 0;
    if (pstCodec->eType == AUDIO_CODEC_G726)
        aio_g726_init(&pstCodec->stG726, pstCodec->stG726.u32Bits);
    else if (pstCodec->eType == AUDIO_CODEC_ADPCM)
        aio_adpcm_init(&pstCodec->stAdpcm);
}

U32 aio_codec_dec_samples(const AioCodec *pstCodec, U32 u32InLen) {
    switch (pstCodec->eType) {
        case AUDIO_CODEC_G711A:
        case AUDIO_CODEC_G711U:
            return u32InLen;
        case AUDIO_CODEC_LPCM:
            return (pstCodec->u32BitCnt + u32InLen) / 2;
        case AUDIO_CODEC_G726:
            return (U32)(((U64)pstCodec->u32BitCnt + (U64)u32InLen * 8) / pstCodec->stG726.u32Bits);
        case AUDIO_CODEC_ADPCM:
            if (pstCodec->u32Option == ADPCM_TYPE_ORG_DVI4)
                return u32InLen * 2;
            return u32InLen == pstCodec->u32FrameBytes ? pstCodec->u32Points : 0;
        default:
            return 0;
    }
}

S32 aio_codec_decode(AioCodec *pstCodec, const U8 *pu8In, U32 u32InLen, S16 *ps16Out) {
    AioAdpcmState *pstState = &pstCodec->stAdpcm;
    U32 i, u32Out = 0;

    switch (pstCodec->eType) {
        case AUDIO_CODEC_G711A:
            for (i = 0; i < u32InLen; i++)
                ps16Out[i] = aio_g711_alaw_decode(pu8In[i]);
            return (S32)u32InLen;
        case AUDIO_CODEC_G711U:
            for (i = 0; i < u32InLen; i++)
                ps16Out[i] = aio_g711_ulaw_decode(pu8In[i]);
            return (S32)u32InLen;
        case AUDIO_CODEC_LPCM:
            for (i = 0; i < u32InLen; i++) {
                if (pstCodec->u32BitCnt == 0) {
                    pstCodec->u32BitBuf = pu8In[i];
                    pstCodec->u32BitCnt = 1;
                } else {
                    ps16Out[u32Out++] = (S16)(U16)(pstCodec->u32BitBuf | ((U32)pu8In[i] << 8));
                    pstCodec->u32BitCnt = 0;
                }
            }
            return (S32)u32Out;
        case AUDIO_CODEC_G726: {
            const U32 u32Bits = pstCodec->stG726.u32Bits;
            const U32 u32Mask = (1U << u32Bits) - 1U;

            for (i = 0; i < u32InLen; i++) {
                pstCodec->u32BitBuf |= (U32)pu8In[i] << pstCodec->u32BitCnt;
                pstCodec->u32BitCnt += 8;
                while (pstCodec->u32BitCnt >= u32Bits) {
                    ps16Out[u32Out++] = aio_g726_decode(&pstCodec->stG726, (U8)(pstCodec->u32BitBuf & u32Mask));
                    pstCodec->u32BitBuf >>= u32Bits;
                    pstCodec->u32BitCnt -= u32Bits;
                }
            }
            return (S32)u32Out;
        }
        case AUDIO_CODEC_ADPCM:
            if (pstCodec->u32Option == ADPCM_TYPE_ORG_DVI4) {
                for (i = 0; i < u32InLen; i++) {
                    ps16Out[u32Out++] = aio_adpcm_decode(pstState, (U8)(pu8In[i] >> 4));
                    ps16Out[u32Out++] = aio_adpcm_decode(pstState, (U8)(pu8In[i] & 0x0F));
                }
                return (S32)u32Out;
            }
            if (pstCodec->u32Option == ADPCM_TYPE_DVI4) {
                if (u32InLen != pstCodec->u32FrameBytes || pu8In[2] > 88)
                    return AIO_CODEC_ERR_DATA;
                pstState->s32Index = pu8In[2];
                pstState->s32Pred = (S16)(U16)(((U32)pu8In[0] << 8) | pu8In[1]);
                for (i = ADPCM_HEADER_BYTES; i < u32InLen; i++) {
                    ps16Out[u32Out++] = aio_adpcm_decode(pstState, (U8)(pu8In[i] >> 4));
                    ps16Out[u32Out++] = aio_adpcm_decode(pstState, (U8)(pu8In[i] & 0x0F));
                }
                return (S32)u32Out;
            }
            if (u32InLen != pstCodec->u32FrameBytes || pu8In[2] > 88)
                return AIO_CODEC_ERR_DATA;
            pstState->s32Index = pu8In[2];
            pstState->s32Pred = (S16)(U16)(pu8In[0] | ((U32)pu8In[1] << 8));
            ps16Out[u32Out++] = (S16)pstState->s32Pred;
            for (i = ADPCM_HEADER_BYTES; i < u32InLen; i++) {
                ps16Out[u32Out++] = aio_adpcm_decode(pstState, (U8)(pu8In[i] & 0x0F));
                ps16Out[u32Out++] = aio_adpcm_decode(pstState, (U8)(pu8In[i] >> 4));
            }
            return (S32)u32Out;
        default:
            return AIO_CODEC_ERR_DATA;
    }
}
