/*
 * Copyright (C) 2026 SpacemiT (Beijing) Technology Co. Ltd.
 * Use of this source code is governed by the MIT license
 * that can be found in the LICENSE file.
 *
 * Unit tests of the built-in codecs (mpi/aio/aio_codec.c): reference vectors
 * for every codec and rate (Python audioop for G.711 and IMA/DVI ADPCM,
 * FFmpeg for G.726), bit-exact round trips and argument checks. No backend.
 */

#include <limits.h>
#include <stdint.h>
#include <string.h>

#include "aio_codec.h"
#include "aio_test.h"
#include "sys_type.h"

#define SIG_LEN 8000

static S16 g_as16Sig[SIG_LEN];

/* Integer test signal, the same one the reference hashes were made from. */
static VOID make_sig(VOID) {
    U32 u32State = 12345U, i;

    for (i = 0; i < SIG_LEN; i++) {
        U32 u32P = i % 50U, u32Q = i % 13U;
        S32 s32Tri = (S32)(u32P < 25U ? u32P : 50U - u32P) * 400 - 5000;
        S32 s32Tri2 = (S32)(u32Q < 7U ? u32Q : 13U - u32Q) * 500 - 1500;
        S32 s32Val;

        u32State = (u32State * 1103515245U + 12345U) & 0x7FFFFFFFU;
        s32Val = s32Tri + s32Tri2 + (S32)((u32State >> 16) & 0x7FFU) - 1024;
        if ((i / 1000U) % 4U == 3U)
            s32Val *= 2;
        g_as16Sig[i] = (S16)s32Val;
    }
}

static U32 fnv1a(const U8 *pu8Data, U32 u32Len) {
    U32 u32Hash = 0x811C9DC5U, i;

    for (i = 0; i < u32Len; i++) {
        u32Hash ^= pu8Data[i];
        u32Hash *= 0x01000193U;
    }

    return u32Hash;
}

/* ======================== G.711 ======================== */

static VOID test_g711(VOID) {
    static U8 au8Code[65536], au8All[256];
    static S16 as16Out[65536];
    S32 v;
    U32 i;

    for (v = -32768; v <= 32767; v++)
        au8Code[v + 32768] = aio_g711_alaw_encode((S16)v);
    REQUIRE_EQ(fnv1a(au8Code, 65536), 0x826FE2C5U);
    for (i = 0; i < 256; i++)
        au8All[i] = (U8)i;
    for (i = 0; i < 256; i++)
        as16Out[i] = aio_g711_alaw_decode(au8All[i]);
    REQUIRE_EQ(fnv1a((const U8 *)as16Out, 512), 0x12FB6645U);

    for (v = -32768; v <= 32767; v++)
        au8Code[v + 32768] = aio_g711_ulaw_encode((S16)v);
    REQUIRE_EQ(fnv1a(au8Code, 65536), 0xF2471A71U);
    for (i = 0; i < 256; i++)
        as16Out[i] = aio_g711_ulaw_decode(au8All[i]);
    REQUIRE_EQ(fnv1a((const U8 *)as16Out, 512), 0x715D95A8U);

    /* The codecs keep working through the frame API. */
    {
        AioCodec stCodec;
        U8 au8Out[SIG_LEN];
        S16 as16Back[SIG_LEN];

        REQUIRE_EQ(aio_codec_enc_open(&stCodec, AUDIO_CODEC_G711A, AIO_CODEC_OPT_DEFAULT, 320), SYS_ERR_OK);
        REQUIRE_EQ(aio_codec_enc_bytes(&stCodec), 320);
        for (i = 0; i + 320 <= SIG_LEN; i += 320) {
            REQUIRE_EQ(aio_codec_encode(&stCodec, g_as16Sig + i, au8Out + i), 320);
        }
        REQUIRE_EQ(aio_codec_dec_open(&stCodec, AUDIO_CODEC_G711A, AIO_CODEC_OPT_DEFAULT, 0, MPP_TRUE), SYS_ERR_OK);
        REQUIRE_EQ(aio_codec_dec_samples(&stCodec, 320), 320);
        REQUIRE_EQ(aio_codec_decode(&stCodec, au8Out, 320, as16Back), 320);
        for (i = 0; i < 320; i++)
            REQUIRE_EQ(as16Back[i], aio_g711_alaw_decode(au8Out[i]));
    }
}

/* ======================== G.726 ======================== */

static VOID test_g726_rate(U32 u32Bits, U32 u32EncHash, U32 u32DecHash) {
    static U8 au8Enc[SIG_LEN];
    static S16 as16Dec[SIG_LEN];
    AioCodec stCodec, stDec;
    U32 u32Len = SIG_LEN * u32Bits / 8, i;

    REQUIRE_EQ(aio_codec_enc_open(&stCodec, AUDIO_CODEC_G726, u32Bits - 2, 160), SYS_ERR_OK);
    REQUIRE_EQ(aio_codec_enc_bytes(&stCodec), 160 * u32Bits / 8);
    for (i = 0; i + 160 <= SIG_LEN; i += 160)
        REQUIRE_EQ(aio_codec_encode(&stCodec, g_as16Sig + i, au8Enc + i * u32Bits / 8), 160 * u32Bits / 8);
    REQUIRE_EQ(fnv1a(au8Enc, u32Len), u32EncHash);

    /* Decode the same bitstream in one go and in odd-sized pieces. */
    REQUIRE_EQ(aio_codec_dec_open(&stDec, AUDIO_CODEC_G726, u32Bits - 2, 0, MPP_TRUE), SYS_ERR_OK);
    REQUIRE_EQ(aio_codec_dec_samples(&stDec, u32Len), SIG_LEN);
    REQUIRE_EQ(aio_codec_decode(&stDec, au8Enc, u32Len, as16Dec), SIG_LEN);
    REQUIRE_EQ(fnv1a((const U8 *)as16Dec, sizeof(as16Dec)), u32DecHash);
    {
        S16 as16Piece[SIG_LEN];
        U32 u32Pos = 0, u32Out = 0;

        aio_codec_dec_reset(&stDec);
        while (u32Pos < u32Len) {
            U32 u32Chunk = u32Len - u32Pos < 37 ? u32Len - u32Pos : 37;
            S32 s32N = aio_codec_decode(&stDec, au8Enc + u32Pos, u32Chunk, as16Piece + u32Out);

            REQUIRE(s32N >= 0);
            u32Out += (U32)s32N;
            u32Pos += u32Chunk;
        }
        REQUIRE_EQ(u32Out, SIG_LEN);
        REQUIRE_EQ(memcmp(as16Piece, as16Dec, SIG_LEN * sizeof(S16)), 0);
    }
}

static VOID test_g726(VOID) {
    test_g726_rate(2, 0xEA1E8610U, 0x3942B9A7U); /* 16 kbit/s */
    test_g726_rate(3, 0x364A1684U, 0x42934DEFU); /* 24 kbit/s */
    test_g726_rate(4, 0x3BEB6C44U, 0x3A639123U); /* 32 kbit/s */
    test_g726_rate(5, 0xE54784DAU, 0x501C799CU); /* 40 kbit/s */

    /* Sign and magnitude of the first sample from a fresh state. */
    {
        AioG726State stState;

        aio_g726_init(&stState, 4);
        REQUIRE(aio_g726_decode(&stState, 7) > 0);
        aio_g726_init(&stState, 4);
        REQUIRE(aio_g726_decode(&stState, 8) < 0);
    }
}

/* ======================== ADPCM ======================== */

static VOID test_adpcm(VOID) {
    static U8 au8Enc[SIG_LEN * 2];
    static S16 as16Dec[SIG_LEN * 2];
    AioCodec stCodec, stDec;
    U32 i;

    /* ORG_DVI4: nibble stream without header, state carries over. */
    REQUIRE_EQ(aio_codec_enc_open(&stCodec, AUDIO_CODEC_ADPCM, ADPCM_TYPE_ORG_DVI4, 320), SYS_ERR_OK);
    REQUIRE_EQ(aio_codec_enc_bytes(&stCodec), 160);
    for (i = 0; i + 320 <= SIG_LEN; i += 320)
        REQUIRE_EQ(aio_codec_encode(&stCodec, g_as16Sig + i, au8Enc + i / 2), 160);
    REQUIRE_EQ(fnv1a(au8Enc, SIG_LEN / 2), 0xE63F31C5U);
    REQUIRE_EQ(aio_codec_dec_open(&stDec, AUDIO_CODEC_ADPCM, ADPCM_TYPE_ORG_DVI4, 0, MPP_TRUE), SYS_ERR_OK);
    REQUIRE_EQ(aio_codec_dec_samples(&stDec, SIG_LEN / 2), SIG_LEN);
    REQUIRE_EQ(aio_codec_decode(&stDec, au8Enc, SIG_LEN / 2, as16Dec), SIG_LEN);
    REQUIRE_EQ(fnv1a((const U8 *)as16Dec, SIG_LEN * 2), 0xCBB8AEFCU);
    {
        /* Any input split decodes the same. */
        S16 as16Piece[SIG_LEN];
        U32 u32Pos = 0, u32Out = 0;

        aio_codec_dec_reset(&stDec);
        while (u32Pos < SIG_LEN / 2) {
            U32 u32Chunk = SIG_LEN / 2 - u32Pos < 37 ? SIG_LEN / 2 - u32Pos : 37;
            S32 s32N = aio_codec_decode(&stDec, au8Enc + u32Pos, u32Chunk, as16Piece + u32Out);

            REQUIRE(s32N > 0);
            u32Out += (U32)s32N;
            u32Pos += u32Chunk;
        }
        REQUIRE_EQ(memcmp(as16Piece, as16Dec, SIG_LEN * sizeof(S16)), 0);
    }

    /* DVI4: one header per frame; each frame decodes on its own. */
    REQUIRE_EQ(aio_codec_enc_open(&stCodec, AUDIO_CODEC_ADPCM, ADPCM_TYPE_DVI4, 320), SYS_ERR_OK);
    REQUIRE_EQ(aio_codec_enc_bytes(&stCodec), 164);
    for (i = 0; i + 320 <= SIG_LEN; i += 320)
        REQUIRE_EQ(aio_codec_encode(&stCodec, g_as16Sig + i, au8Enc + i / 320 * 164), 164);
    REQUIRE_EQ(fnv1a(au8Enc, SIG_LEN / 320 * 164), 0xD940CF75U);
    REQUIRE_EQ(aio_codec_dec_open(&stDec, AUDIO_CODEC_ADPCM, ADPCM_TYPE_DVI4, 320, MPP_FALSE), SYS_ERR_OK);
    REQUIRE_EQ(aio_codec_dec_open(&stDec, AUDIO_CODEC_ADPCM, ADPCM_TYPE_DVI4, 320, MPP_TRUE), SYS_ERR_INVAL);
    REQUIRE_EQ(aio_codec_dec_open(&stDec, AUDIO_CODEC_ADPCM, ADPCM_TYPE_DVI4, 321, MPP_FALSE), SYS_ERR_INVAL);
    REQUIRE_EQ(aio_codec_dec_samples(&stDec, 164), 320);
    REQUIRE_EQ(aio_codec_dec_samples(&stDec, 3), 0);
    REQUIRE_EQ(aio_codec_dec_samples(&stDec, 328), 0);
    for (i = 0; i + 320 <= SIG_LEN; i += 320) {
        REQUIRE_EQ(aio_codec_decode(&stDec, au8Enc + i / 320 * 164, 164, as16Dec + i), 320);
    }
    REQUIRE_EQ(fnv1a((const U8 *)as16Dec, SIG_LEN * 2), 0xCBB8AEFCU);
    /* Broken frames are rejected. */
    {
        U8 au8Bad[164];

        memcpy(au8Bad, au8Enc, 164);
        au8Bad[2] = 99; /* step index out of range */
        REQUIRE_EQ(aio_codec_decode(&stDec, au8Bad, 164, as16Dec), AIO_CODEC_ERR_DATA);
        REQUIRE_EQ(aio_codec_decode(&stDec, au8Enc, 3, as16Dec), AIO_CODEC_ERR_DATA);
    }

    /* IMA: WAV blocks of 161 points (84 bytes), header per block. */
    REQUIRE_EQ(aio_codec_enc_open(&stCodec, AUDIO_CODEC_ADPCM, ADPCM_TYPE_IMA, 161), SYS_ERR_OK);
    REQUIRE_EQ(aio_codec_enc_bytes(&stCodec), 84);
    {
        U32 u32Blocks = SIG_LEN / 161;

        for (i = 0; i < u32Blocks; i++)
            REQUIRE_EQ(aio_codec_encode(&stCodec, g_as16Sig + i * 161, au8Enc + i * 84), 84);
        REQUIRE_EQ(fnv1a(au8Enc, u32Blocks * 84), 0x02750A07U);
        REQUIRE_EQ(aio_codec_dec_open(&stDec, AUDIO_CODEC_ADPCM, ADPCM_TYPE_IMA, 161, MPP_FALSE), SYS_ERR_OK);
        REQUIRE_EQ(aio_codec_dec_open(&stDec, AUDIO_CODEC_ADPCM, ADPCM_TYPE_IMA, 161, MPP_TRUE), SYS_ERR_INVAL);
        REQUIRE_EQ(aio_codec_dec_samples(&stDec, 84), 161);
        REQUIRE_EQ(aio_codec_dec_samples(&stDec, 83), 0);
        for (i = 0; i < u32Blocks; i++)
            REQUIRE_EQ(aio_codec_decode(&stDec, au8Enc + i * 84, 84, as16Dec + i * 161), 161);
        REQUIRE_EQ(fnv1a((const U8 *)as16Dec, u32Blocks * 161 * 2), 0x2E4BA984U);
        REQUIRE_EQ(aio_codec_decode(&stDec, au8Enc, 83, as16Dec), AIO_CODEC_ERR_DATA);
    }
}

/* ======================== LPCM ======================== */

static VOID test_lpcm(VOID) {
    static U8 au8Enc[SIG_LEN * 2];
    static S16 as16Dec[SIG_LEN];
    AioCodec stCodec;
    U32 i;

    REQUIRE_EQ(aio_codec_enc_open(&stCodec, AUDIO_CODEC_LPCM, AIO_CODEC_OPT_DEFAULT, 320), SYS_ERR_OK);
    REQUIRE_EQ(aio_codec_enc_bytes(&stCodec), 640);
    for (i = 0; i + 320 <= SIG_LEN; i += 320)
        REQUIRE_EQ(aio_codec_encode(&stCodec, g_as16Sig + i, au8Enc + i * 2), 640);
    REQUIRE_EQ(memcmp(au8Enc, g_as16Sig, SIG_LEN * 2), 0);

    REQUIRE_EQ(aio_codec_dec_open(&stCodec, AUDIO_CODEC_LPCM, AIO_CODEC_OPT_DEFAULT, 0, MPP_TRUE), SYS_ERR_OK);
    REQUIRE_EQ(aio_codec_dec_samples(&stCodec, SIG_LEN * 2), SIG_LEN);
    REQUIRE_EQ(aio_codec_decode(&stCodec, au8Enc, SIG_LEN * 2, as16Dec), SIG_LEN);
    REQUIRE_EQ(memcmp(as16Dec, g_as16Sig, SIG_LEN * 2), 0);
    /* An odd byte at the end waits for its partner. */
    aio_codec_dec_reset(&stCodec);
    REQUIRE_EQ(aio_codec_dec_samples(&stCodec, 1), 0);
    REQUIRE_EQ(aio_codec_decode(&stCodec, au8Enc, 1, as16Dec), 0);
    REQUIRE_EQ(aio_codec_dec_samples(&stCodec, 1), 1);
    REQUIRE_EQ(aio_codec_decode(&stCodec, au8Enc + 1, 1, as16Dec), 1);
    REQUIRE_EQ(as16Dec[0], g_as16Sig[0]);
}

/* ======================== Argument checks ======================== */

static VOID test_validation(VOID) {
    AioCodec stCodec;

    REQUIRE(aio_codec_builtin(AUDIO_CODEC_G711A));
    REQUIRE(aio_codec_builtin(AUDIO_CODEC_G711U));
    REQUIRE(aio_codec_builtin(AUDIO_CODEC_G726));
    REQUIRE(aio_codec_builtin(AUDIO_CODEC_ADPCM));
    REQUIRE(aio_codec_builtin(AUDIO_CODEC_LPCM));
    REQUIRE(!aio_codec_builtin(AUDIO_CODEC_AAC));
    REQUIRE(!aio_codec_builtin(AUDIO_CODEC_MP3));
    REQUIRE(!aio_codec_builtin(AUDIO_CODEC_MAX));

    REQUIRE_EQ(aio_codec_enc_open(&stCodec, AUDIO_CODEC_AAC, AIO_CODEC_OPT_DEFAULT, 320), SYS_ERR_INVAL);
    REQUIRE_EQ(aio_codec_enc_open(&stCodec, AUDIO_CODEC_G726, 4, 320), SYS_ERR_INVAL);
    REQUIRE_EQ(aio_codec_enc_open(&stCodec, AUDIO_CODEC_G726, AIO_CODEC_OPT_DEFAULT, 3), SYS_ERR_INVAL);
    REQUIRE_EQ(aio_codec_enc_open(&stCodec, AUDIO_CODEC_G726, G726_16K, 4), SYS_ERR_OK);
    REQUIRE_EQ(aio_codec_enc_open(&stCodec, AUDIO_CODEC_ADPCM, ADPCM_TYPE_MAX, 320), SYS_ERR_INVAL);
    REQUIRE_EQ(aio_codec_enc_open(&stCodec, AUDIO_CODEC_ADPCM, ADPCM_TYPE_DVI4, 321), SYS_ERR_INVAL);
    REQUIRE_EQ(aio_codec_enc_open(&stCodec, AUDIO_CODEC_ADPCM, ADPCM_TYPE_DVI4, 320), SYS_ERR_OK);
    REQUIRE_EQ(aio_codec_enc_open(&stCodec, AUDIO_CODEC_ADPCM, ADPCM_TYPE_ORG_DVI4, 3), SYS_ERR_INVAL);
    REQUIRE_EQ(aio_codec_enc_open(&stCodec, AUDIO_CODEC_ADPCM, ADPCM_TYPE_ORG_DVI4, 4), SYS_ERR_OK);
    REQUIRE_EQ(aio_codec_enc_open(&stCodec, AUDIO_CODEC_ADPCM, ADPCM_TYPE_IMA, 320), SYS_ERR_INVAL);
    REQUIRE_EQ(aio_codec_enc_open(&stCodec, AUDIO_CODEC_ADPCM, ADPCM_TYPE_IMA, 161), SYS_ERR_OK);
    REQUIRE_EQ(aio_codec_enc_open(&stCodec, AUDIO_CODEC_LPCM, AIO_CODEC_OPT_DEFAULT, 0), SYS_ERR_INVAL);
    REQUIRE_EQ(aio_codec_enc_open(&stCodec, AUDIO_CODEC_LPCM, AIO_CODEC_OPT_DEFAULT, MAX_AIO_POINT_NUM + 1),
        SYS_ERR_INVAL);

    REQUIRE_EQ(aio_codec_dec_open(&stCodec, AUDIO_CODEC_AAC, AIO_CODEC_OPT_DEFAULT, 0, MPP_FALSE), SYS_ERR_INVAL);
    REQUIRE_EQ(aio_codec_dec_open(&stCodec, AUDIO_CODEC_ADPCM, ADPCM_TYPE_IMA, 160, MPP_FALSE), SYS_ERR_INVAL);
    REQUIRE_EQ(aio_codec_dec_open(&stCodec, AUDIO_CODEC_ADPCM, ADPCM_TYPE_IMA, 161, MPP_FALSE), SYS_ERR_OK);
    REQUIRE_EQ(aio_codec_dec_open(&stCodec, AUDIO_CODEC_ADPCM, ADPCM_TYPE_DVI4, 0, MPP_FALSE), SYS_ERR_INVAL);
    REQUIRE_EQ(aio_codec_dec_open(&stCodec, AUDIO_CODEC_ADPCM, ADPCM_TYPE_DVI4, 321, MPP_FALSE), SYS_ERR_INVAL);
    REQUIRE_EQ(aio_codec_dec_open(&stCodec, AUDIO_CODEC_ADPCM, ADPCM_TYPE_DVI4, 320, MPP_FALSE), SYS_ERR_OK);
    REQUIRE_EQ(aio_codec_dec_open(&stCodec, AUDIO_CODEC_ADPCM, ADPCM_TYPE_ORG_DVI4, 0, MPP_TRUE), SYS_ERR_OK);
    REQUIRE_EQ(aio_codec_dec_open(&stCodec, AUDIO_CODEC_G726, 4, 0, MPP_TRUE), SYS_ERR_INVAL);
}

int main(VOID) {
    make_sig();
    RUN(test_g711);
    RUN(test_g726);
    RUN(test_adpcm);
    RUN(test_lpcm);
    RUN(test_validation);
    printf("all codec tests passed\n");

    return 0;
}
