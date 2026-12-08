/*
 *------------------------------------------------------------------------------
 * Copyright (C) 2026 SpacemiT (Beijing) Technology Co. Ltd.
 * Use of this source code is governed by the MIT license
 * that can be found in the LICENSE file.
 *
 * @File      :    ao_stub.c
 * @Date      :    2026-11-24
 * @Author    :    SPACEMIT
 * @Brief     :    AO interfaces that are declared in ao_api.h but not
 *                 implemented yet. Only decoder attachment remains; it fails
 *                 with SYS_ERR_INVAL, the code the audio headers use for
 *                 unsupported capabilities, so applications written against
 *                 the full header still link. Move a function to ao.c when it
 *                 gets implemented.
 *------------------------------------------------------------------------------
 */

#include "ao_api.h"
#include "log.h"

#define AO_NOT_IMPLEMENTED()                                                            \
    do {                                                                                \
        MPP_LOG(MPP_LOG_ERROR, "ao", "%s is not implemented in this version", __func__); \
        return SYS_ERR_INVAL;                                                           \
    } while (0)

/* ======================== Decoder attachment ======================== */

S32 AO_RegisterDecoder(S32 *ps32Handle, const AoDecoderS *pstDecoder) {
    AO_NOT_IMPLEMENTED();
}

S32 AO_UnRegisterDecoder(S32 s32Handle) {
    AO_NOT_IMPLEMENTED();
}

S32 AO_EnableDecChn(AO_DEV AoDev, AO_CHN AoChn, const AoDecChnAttrS *pstDecAttr) {
    AO_NOT_IMPLEMENTED();
}

S32 AO_DisableDecChn(AO_DEV AoDev, AO_CHN AoChn) {
    AO_NOT_IMPLEMENTED();
}

S32 AO_SendStream(AO_DEV AoDev, AO_CHN AoChn, const AudioStreamS *pstStream, BOOL bBlock) {
    AO_NOT_IMPLEMENTED();
}

S32 AO_SendStreamEx(AO_DEV AoDev, AO_CHN AoChn, const AudioStreamS *pstStream, S32 s32MilliSec,
    U32 *pu32ConsumedBytes) {
    AO_NOT_IMPLEMENTED();
}
