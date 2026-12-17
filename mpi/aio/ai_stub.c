/*
 *------------------------------------------------------------------------------
 * Copyright (C) 2026 SpacemiT (Beijing) Technology Co. Ltd.
 * Use of this source code is governed by the MIT license
 * that can be found in the LICENSE file.
 *
 * @File      :    ai_stub.c
 * @Date      :    2026-11-24
 * @Author    :    SPACEMIT
 * @Brief     :    AI interfaces that are declared in ai_api.h but not
 *                 implemented yet. Only the encoder attachment and the AEC
 *                 reference path remain; both fail with SYS_ERR_INVAL, the
 *                 code the audio headers use for unsupported capabilities,
 *                 so applications written against the full header still link.
 *                 Move a function to ai.c when it gets implemented.
 *------------------------------------------------------------------------------
 */

#include "ai_api.h"
#include "log.h"

#define AI_NOT_IMPLEMENTED()                                                            \
    do {                                                                                \
        MPP_LOG(MPP_LOG_ERROR, "ai", "%s is not implemented in this version", __func__); \
        return SYS_ERR_INVAL;                                                           \
    } while (0)

/* ======================== Encoder attachment ======================== */

S32 AI_RegisterEncoder(S32 *ps32Handle, const AiEncoderS *pstEncoder) {
    AI_NOT_IMPLEMENTED();
}

S32 AI_UnRegisterEncoder(S32 s32Handle) {
    AI_NOT_IMPLEMENTED();
}

S32 AI_EnableEncChn(AI_DEV AiDev, AI_CHN AiChn, const AiEncChnAttrS *pstEncAttr) {
    AI_NOT_IMPLEMENTED();
}

S32 AI_DisableEncChn(AI_DEV AiDev, AI_CHN AiChn) {
    AI_NOT_IMPLEMENTED();
}

S32 AI_GetStream(AI_DEV AiDev, AI_CHN AiChn, AudioStreamS *pstStream, S32 s32MilliSec) {
    AI_NOT_IMPLEMENTED();
}

S32 AI_ReleaseStream(AI_DEV AiDev, AI_CHN AiChn, const AudioStreamS *pstStream) {
    AI_NOT_IMPLEMENTED();
}

/* ======================== AEC reference ======================== */

S32 AI_EnableAecRef(AI_DEV AiDev, AI_CHN AiChn, AI_DEV AoDev, S32 AoChn) {
    AI_NOT_IMPLEMENTED();
}

S32 AI_DisableAecRef(AI_DEV AiDev, AI_CHN AiChn) {
    AI_NOT_IMPLEMENTED();
}
