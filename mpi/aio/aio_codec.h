/*
 *------------------------------------------------------------------------------
 * Copyright (C) 2026 SpacemiT (Beijing) Technology Co. Ltd.
 * Use of this source code is governed by the MIT license
 * that can be found in the LICENSE file.
 *
 * @File      :    aio_codec.h
 * @Brief     :    Built-in voice codecs of AI/AO: G.711 A-law and mu-law,
 *                 G.726 at 16/24/32/40 kbit/s, IMA/DVI ADPCM and LPCM.
 *
 * The built-in codecs code one channel of 16-bit linear PCM. Bitstreams:
 *
 *   G711A / G711U  one byte per sample.
 *   LPCM           S16 little-endian samples.
 *   G726           one code word of 2..5 bits per sample, packed least
 *                  significant bit first (RFC 3551 "G726-xx" RTP payloads,
 *                  FFmpeg "g726le"). An encoded frame fills whole bytes.
 *   ADPCM ORG_DVI4 IMA/DVI ADPCM nibbles, first sample in the high nibble; no
 *                  header, the state carries over from frame to frame.
 *   ADPCM DVI4     RFC 3551 DVI4: a 4-byte header (predicted value as S16
 *                  big-endian, step index, 0) followed by the nibbles as for
 *                  ORG_DVI4. Every frame decodes on its own.
 *   ADPCM IMA      one IMA ADPCM block as in WAV files: a 4-byte header (first
 *                  sample as S16 little-endian, step index, 0) followed by the
 *                  other samples, first one in the low nibble. A frame has
 *                  8k + 1 points, the block size WAV readers accept.
 *
 * G.711 and IMA/DVI ADPCM follow the classic reference code (the one Python's
 * audioop and most telephony stacks are built on); G.726 follows the
 * computational details of ITU-T G.726 Section 4 the way FFmpeg's g726.c
 * computes them. FFmpeg's G.726 decoder wraps reconstructed samples above
 * full scale instead of clipping; this one saturates to [-32768, 32767].
 * test_aio_codec checks all of them bit for bit against those references.
 *------------------------------------------------------------------------------
 */

#ifndef AIO_CODEC_H
#define AIO_CODEC_H

#include "aio_type.h"

/* ======================== Core state machines ======================== */

/* 11-bit floating point of the standard: sign, 4-bit exponent, 6-bit mantissa. */
typedef struct _AioG726Float {
    U8 u8Sign;
    U8 u8Exp;
    U8 u8Mant;
} AioG726Float;

/* One G.726 coder state, following ITU-T G.726 Section 4. */
typedef struct _AioG726State {
    AioG726Float astSr[2]; /* last two reconstructed signals */
    AioG726Float astDq[6]; /* last six quantized differences */
    S32 as32A[2];  /* pole predictor coefficients */
    S32 as32B[6];  /* zero predictor coefficients */
    S32 as32Pk[2]; /* signs of the last two SEZ + DQ */
    S32 s32Ap;     /* scale factor control */
    S32 s32Yu;     /* fast scale factor */
    S32 s32Yl;     /* slow scale factor */
    S32 s32Dms;    /* short average of F(I) */
    S32 s32Dml;    /* long average of F(I) */
    S32 s32Td;     /* tone detect */
    S32 s32Se;     /* signal estimate */
    S32 s32Sez;    /* partial signal estimate */
    S32 s32Y;      /* quantizer scale factor for the next sample */
    S32 s32Re;     /* last reconstructed sample, 16-bit scale, not clipped */
    U32 u32Bits;   /* code word size, 2..5 */
} AioG726State;

typedef struct _AioAdpcmState {
    S32 s32Pred;  /* predicted value, -32768..32767 */
    S32 s32Index; /* step index, 0..88 */
} AioAdpcmState;

U8 aio_g711_alaw_encode(S16 s16Pcm);
S16 aio_g711_alaw_decode(U8 u8Code);
U8 aio_g711_ulaw_encode(S16 s16Pcm);
S16 aio_g711_ulaw_decode(U8 u8Code);

/* u32Bits is the code word size, 2..5 (16..40 kbit/s at 8 kHz). */
VOID aio_g726_init(AioG726State *pstState, U32 u32Bits);
U8 aio_g726_encode(AioG726State *pstState, S16 s16Pcm);
S16 aio_g726_decode(AioG726State *pstState, U8 u8Code);

VOID aio_adpcm_init(AioAdpcmState *pstState);
U8 aio_adpcm_encode(AioAdpcmState *pstState, S16 s16Pcm);
S16 aio_adpcm_decode(AioAdpcmState *pstState, U8 u8Code);

/* ======================== Frame codecs ======================== */

/* Codec types handled without a registered plugin. */
BOOL aio_codec_builtin(AudioCodecType eType);

/* u32Option of the open calls: G726Bps for G726, AdpcmType for ADPCM. */
#define AIO_CODEC_OPT_DEFAULT 0xFFFFFFFFU /* G726: 32 kbit/s, ADPCM: DVI4 */

typedef struct _AioCodec {
    AudioCodecType eType;
    U32 u32Option;  /* AdpcmType for ADPCM */
    U32 u32Points;  /* encoder: points per frame; decoder: IMA block points */
    U32 u32FrameBytes; /* decoder: IMA block bytes */
    U32 u32BitBuf;  /* decoder: input bits (G726) or byte (LPCM) not used yet */
    U32 u32BitCnt;
    AioG726State stG726;
    AioAdpcmState stAdpcm;
} AioCodec;

/*
 * Set up an encoder for frames of u32Points points. SYS_ERR_INVAL when the
 * codec, the option or the frame size cannot be used: G726 frames fill whole
 * bytes, DVI4 / ORG_DVI4 need an even number of points and IMA 8k + 1.
 */
S32 aio_codec_enc_open(AioCodec *pstCodec, AudioCodecType eType, U32 u32Option, U32 u32Points);
/* Encoded bytes of one frame. */
U32 aio_codec_enc_bytes(const AioCodec *pstCodec);
/* Encode one frame of u32Points samples; returns the bytes written. */
U32 aio_codec_encode(AioCodec *pstCodec, const S16 *ps16In, U8 *pu8Out);

/*
 * Set up a decoder. bStream is MPP_TRUE when the input arrives in pieces of
 * any length (AO_DEC_MODE_STREAM); DVI4 and IMA carry a header per frame and
 * refuse it. u32Points is the frame size in points for DVI4 (even) and IMA
 * (8k + 1), unused by the other codecs.
 */
S32 aio_codec_dec_open(AioCodec *pstCodec, AudioCodecType eType, U32 u32Option, U32 u32Points, BOOL bStream);
VOID aio_codec_dec_reset(AioCodec *pstCodec);
/*
 * Samples u32InLen more bytes decode to. DVI4 and IMA take exactly one frame
 * per call (4 + u32Points / 2 and 4 + (u32Points - 1) / 2 bytes); 0 means
 * u32InLen is not one.
 */
U32 aio_codec_dec_samples(const AioCodec *pstCodec, U32 u32InLen);
/*
 * Decode u32InLen bytes into ps16Out, which holds at least
 * aio_codec_dec_samples(u32InLen) samples; returns the samples written. G726
 * and LPCM keep an incomplete code word for the next call. DVI4 and IMA
 * return AIO_CODEC_ERR_DATA for input that is not one valid frame.
 */
#define AIO_CODEC_ERR_DATA (-1)
S32 aio_codec_decode(AioCodec *pstCodec, const U8 *pu8In, U32 u32InLen, S16 *ps16Out);

#endif /* AIO_CODEC_H */
