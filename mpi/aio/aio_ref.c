/*
 *------------------------------------------------------------------------------
 * Copyright (C) 2026 SpacemiT (Beijing) Technology Co. Ltd.
 * Use of this source code is governed by the MIT license
 * that can be found in the LICENSE file.
 *
 * @File      :    aio_ref.c
 * @Brief     :    AO -> AI far-end reference ring, see aio_ref.h.
 *------------------------------------------------------------------------------
 */

#include "aio_ref.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#include "ao_type.h"
#include "sys_type.h"

typedef struct _AioRefSlot {
    BOOL bValid;
    U64 u64PtsNs;
    U32 u32Seq;
} AioRefSlot;

typedef struct _AioRefRing {
    BOOL bActive;
    BOOL bGeomValid;
    AioRefGeom stGeom;
    U8 *pu8Mem; /* AIO_REF_SLOTS * u32SlotBytes when allocated */
    BOOL bAllocated;
    AioRefSlot astSlots[AIO_REF_SLOTS];
    U32 u32Next;
    U32 u32Seq;
    U64 u64Epoch;
    U32 u32Readers;
} AioRefRing;

/* One mutex for all rings: every operation is a short copy. */
static pthread_mutex_t g_stRefLock = PTHREAD_MUTEX_INITIALIZER;
static AioRefRing g_astRef[AO_MAX_DEV_NUM][AO_MAX_CHN_NUM];

static AioRefRing *ref_get(S32 s32AoDev, S32 s32AoChn) {
    if (s32AoDev < 0 || s32AoDev >= AO_MAX_DEV_NUM || s32AoChn < 0 || s32AoChn >= AO_MAX_CHN_NUM)
        return NULL;

    return &g_astRef[s32AoDev][s32AoChn];
}

static U64 ref_dur_ns(const AioRefGeom *pstGeom) {
    return (U64)pstGeom->u32Frames * 1000000000ULL / (U64)pstGeom->u32Rate;
}

static VOID ref_clear_slots(AioRefRing *pstRing) {
    memset(pstRing->astSlots, 0, sizeof(pstRing->astSlots));
    pstRing->u32Next = 0;
}

static BOOL ref_alloc(AioRefRing *pstRing) {
    size_t sz = (size_t)AIO_REF_SLOTS * pstRing->stGeom.u32SlotBytes;

    if (pstRing->bAllocated && pstRing->pu8Mem != NULL)
        return MPP_TRUE;
    pstRing->pu8Mem = (U8 *)calloc(1, sz);
    if (pstRing->pu8Mem == NULL) {
        pstRing->bAllocated = MPP_FALSE;
        return MPP_FALSE;
    }
    pstRing->bAllocated = MPP_TRUE;
    ref_clear_slots(pstRing);

    return MPP_TRUE;
}

static VOID ref_free(AioRefRing *pstRing) {
    free(pstRing->pu8Mem);
    pstRing->pu8Mem = NULL;
    pstRing->bAllocated = MPP_FALSE;
    ref_clear_slots(pstRing);
}

VOID aio_ref_activate(S32 s32AoDev, S32 s32AoChn, const AioRefGeom *pstGeom) {
    AioRefRing *pstRing = ref_get(s32AoDev, s32AoChn);
    BOOL bResize;

    if (pstRing == NULL || pstGeom == NULL || pstGeom->u32Rate == 0 || pstGeom->u32Frames == 0 ||
        pstGeom->u32SlotBytes == 0)
        return;
    pthread_mutex_lock(&g_stRefLock);
    bResize = !pstRing->bGeomValid || pstRing->stGeom.u32SlotBytes != pstGeom->u32SlotBytes ||
        pstRing->stGeom.u32Frames != pstGeom->u32Frames || pstRing->stGeom.u32Rate != pstGeom->u32Rate ||
        pstRing->stGeom.u32Channels != pstGeom->u32Channels || pstRing->stGeom.eFormat != pstGeom->eFormat;
    if (bResize && pstRing->bAllocated)
        ref_free(pstRing);
    pstRing->stGeom = *pstGeom;
    pstRing->bGeomValid = MPP_TRUE;
    pstRing->bActive = MPP_TRUE;
    pstRing->u64Epoch++;
    pstRing->u32Seq = 0;
    ref_clear_slots(pstRing);
    if (pstRing->u32Readers > 0 && bResize)
        (VOID)ref_alloc(pstRing);
    pthread_mutex_unlock(&g_stRefLock);
}

VOID aio_ref_deactivate(S32 s32AoDev, S32 s32AoChn) {
    AioRefRing *pstRing = ref_get(s32AoDev, s32AoChn);

    if (pstRing == NULL)
        return;
    pthread_mutex_lock(&g_stRefLock);
    pstRing->bActive = MPP_FALSE;
    ref_clear_slots(pstRing);
    pthread_mutex_unlock(&g_stRefLock);
}

BOOL aio_ref_is_active(S32 s32AoDev, S32 s32AoChn) {
    AioRefRing *pstRing = ref_get(s32AoDev, s32AoChn);
    BOOL bActive;

    if (pstRing == NULL)
        return MPP_FALSE;
    pthread_mutex_lock(&g_stRefLock);
    bActive = pstRing->bActive;
    pthread_mutex_unlock(&g_stRefLock);

    return bActive;
}

BOOL aio_ref_get_geom(S32 s32AoDev, S32 s32AoChn, AioRefGeom *pstGeom) {
    AioRefRing *pstRing = ref_get(s32AoDev, s32AoChn);
    BOOL bOk;

    if (pstRing == NULL || pstGeom == NULL)
        return MPP_FALSE;
    pthread_mutex_lock(&g_stRefLock);
    bOk = pstRing->bGeomValid;
    if (bOk)
        *pstGeom = pstRing->stGeom;
    pthread_mutex_unlock(&g_stRefLock);

    return bOk;
}

BOOL aio_ref_has_readers(S32 s32AoDev, S32 s32AoChn) {
    AioRefRing *pstRing = ref_get(s32AoDev, s32AoChn);
    BOOL bHas;

    if (pstRing == NULL)
        return MPP_FALSE;
    pthread_mutex_lock(&g_stRefLock);
    bHas = pstRing->u32Readers > 0;
    pthread_mutex_unlock(&g_stRefLock);

    return bHas;
}

VOID aio_ref_publish(S32 s32AoDev, S32 s32AoChn, const U8 *pu8Pcm, U64 u64PtsNs) {
    AioRefRing *pstRing = ref_get(s32AoDev, s32AoChn);
    AioRefSlot *pstSlot;
    U32 u32Last;

    if (pstRing == NULL || pu8Pcm == NULL)
        return;
    pthread_mutex_lock(&g_stRefLock);
    if (!pstRing->bActive || !pstRing->bAllocated || pstRing->u32Readers == 0) {
        pthread_mutex_unlock(&g_stRefLock);
        return;
    }
    /* Keep the slot times strictly increasing and not overlapping. */
    u32Last = (pstRing->u32Next + AIO_REF_SLOTS - 1) % AIO_REF_SLOTS;
    if (pstRing->astSlots[u32Last].bValid && pstRing->astSlots[u32Last].u32Seq == pstRing->u32Seq - 1) {
        U64 u64Min = pstRing->astSlots[u32Last].u64PtsNs + ref_dur_ns(&pstRing->stGeom);

        if (u64PtsNs < u64Min)
            u64PtsNs = u64Min;
    }
    pstSlot = &pstRing->astSlots[pstRing->u32Next];
    memcpy(pstRing->pu8Mem + (size_t)pstRing->u32Next * pstRing->stGeom.u32SlotBytes, pu8Pcm,
        pstRing->stGeom.u32SlotBytes);
    pstSlot->bValid = MPP_TRUE;
    pstSlot->u64PtsNs = u64PtsNs;
    pstSlot->u32Seq = pstRing->u32Seq++;
    pstRing->u32Next = (pstRing->u32Next + 1) % AIO_REF_SLOTS;
    pthread_mutex_unlock(&g_stRefLock);
}

S32 aio_ref_attach(S32 s32AoDev, S32 s32AoChn) {
    AioRefRing *pstRing = ref_get(s32AoDev, s32AoChn);

    if (pstRing == NULL)
        return SYS_ERR_INVAL;
    pthread_mutex_lock(&g_stRefLock);
    if (!pstRing->bGeomValid) {
        pthread_mutex_unlock(&g_stRefLock);
        return SYS_ERR_NOT_INIT;
    }
    if (!ref_alloc(pstRing)) {
        pthread_mutex_unlock(&g_stRefLock);
        return SYS_ERR_NOMEM;
    }
    pstRing->u32Readers++;
    pthread_mutex_unlock(&g_stRefLock);

    return SYS_ERR_OK;
}

VOID aio_ref_detach(S32 s32AoDev, S32 s32AoChn) {
    AioRefRing *pstRing = ref_get(s32AoDev, s32AoChn);

    if (pstRing == NULL)
        return;
    pthread_mutex_lock(&g_stRefLock);
    if (pstRing->u32Readers > 0)
        pstRing->u32Readers--;
    if (pstRing->u32Readers == 0)
        ref_free(pstRing);
    pthread_mutex_unlock(&g_stRefLock);
}

BOOL aio_ref_read(S32 s32AoDev, S32 s32AoChn, const AioRefGeom *pstExpect, U64 u64StartNs, U32 u32Count,
    U8 *pu8Dst, U64 *pu64Epoch) {
    AioRefRing *pstRing = ref_get(s32AoDev, s32AoChn);
    U32 u32FrameBytes = 0, u32Copied = 0, i;
    U64 u64DurNs;
    BOOL bMatch;

    if (pstRing == NULL || pu8Dst == NULL)
        return MPP_FALSE;
    if (pstExpect != NULL && (pstExpect->u32Frames == 0 || pstExpect->u32Rate == 0))
        return MPP_FALSE;
    pthread_mutex_lock(&g_stRefLock);
    if (pu64Epoch != NULL)
        *pu64Epoch = pstRing->u64Epoch;
    bMatch = pstRing->bGeomValid &&
        (pstExpect == NULL || memcmp(&pstRing->stGeom, pstExpect, sizeof(*pstExpect)) == 0);
    if (pstExpect != NULL)
        u32FrameBytes = pstExpect->u32SlotBytes / pstExpect->u32Frames;
    else if (pstRing->bGeomValid)
        u32FrameBytes = pstRing->stGeom.u32SlotBytes / pstRing->stGeom.u32Frames;
    if (!bMatch || !pstRing->bActive || !pstRing->bAllocated || pstRing->u32Readers == 0) {
        pthread_mutex_unlock(&g_stRefLock);
        if (u32FrameBytes > 0)
            memset(pu8Dst, 0, (size_t)u32Count * u32FrameBytes);
        return MPP_FALSE;
    }
    u64DurNs = ref_dur_ns(&pstRing->stGeom);
    while (u32Copied < u32Count) {
        U64 u64T = u64StartNs + (U64)u32Copied * 1000000000ULL / (U64)pstRing->stGeom.u32Rate;
        U32 u32Found = AIO_REF_SLOTS, u32Off, u32Take;
        BOOL bOk = MPP_FALSE;

        for (i = 0; i < AIO_REF_SLOTS; i++) {
            const AioRefSlot *pstSlot = &pstRing->astSlots[i];

            if (pstSlot->bValid && u64T >= pstSlot->u64PtsNs && u64T < pstSlot->u64PtsNs + u64DurNs) {
                u32Found = i;
                bOk = MPP_TRUE;
                break;
            }
        }
        if (!bOk)
            break;
        u32Off = (U32)((u64T - pstRing->astSlots[u32Found].u64PtsNs) * pstRing->stGeom.u32Rate / 1000000000ULL);
        if (u32Off >= pstRing->stGeom.u32Frames)
            u32Off = pstRing->stGeom.u32Frames - 1;
        u32Take = pstRing->stGeom.u32Frames - u32Off;
        if (u32Take > u32Count - u32Copied)
            u32Take = u32Count - u32Copied;
        memcpy(pu8Dst + (size_t)u32Copied * u32FrameBytes,
            pstRing->pu8Mem + (size_t)u32Found * pstRing->stGeom.u32SlotBytes + (size_t)u32Off * u32FrameBytes,
            (size_t)u32Take * u32FrameBytes);
        u32Copied += u32Take;
    }
    pthread_mutex_unlock(&g_stRefLock);
    if (u32Copied < u32Count) {
        memset(pu8Dst, 0, (size_t)u32Count * u32FrameBytes);
        return MPP_FALSE;
    }

    return MPP_TRUE;
}

BOOL aio_ref_slot_at(S32 s32AoDev, S32 s32AoChn, const AioRefGeom *pstExpect, U64 u64PtsNs, U8 *pu8Dst,
    U32 u32Cap, U32 *pu32Len, U64 *pu64PtsNs, U32 *pu32Seq, U64 *pu64Epoch) {
    AioRefRing *pstRing = ref_get(s32AoDev, s32AoChn);
    U32 i;
    BOOL bOk = MPP_FALSE;
    U64 u64DurNs;

    if (pstRing == NULL || pu8Dst == NULL)
        return MPP_FALSE;
    pthread_mutex_lock(&g_stRefLock);
    if (pu64Epoch != NULL)
        *pu64Epoch = pstRing->u64Epoch;
    if (!pstRing->bGeomValid ||
        (pstExpect != NULL && memcmp(&pstRing->stGeom, pstExpect, sizeof(*pstExpect)) != 0) ||
        u32Cap < pstRing->stGeom.u32SlotBytes) {
        pthread_mutex_unlock(&g_stRefLock);
        return MPP_FALSE;
    }
    u64DurNs = ref_dur_ns(&pstRing->stGeom);
    if (pstRing->bActive && pstRing->bAllocated && pstRing->u32Readers > 0) {
        for (i = 0; i < AIO_REF_SLOTS; i++) {
            const AioRefSlot *pstSlot = &pstRing->astSlots[i];

            if (pstSlot->bValid && u64PtsNs >= pstSlot->u64PtsNs && u64PtsNs < pstSlot->u64PtsNs + u64DurNs) {
                memcpy(pu8Dst, pstRing->pu8Mem + (size_t)i * pstRing->stGeom.u32SlotBytes,
                    pstRing->stGeom.u32SlotBytes);
                if (pu32Len != NULL)
                    *pu32Len = pstRing->stGeom.u32SlotBytes;
                if (pu64PtsNs != NULL)
                    *pu64PtsNs = pstSlot->u64PtsNs;
                if (pu32Seq != NULL)
                    *pu32Seq = pstSlot->u32Seq;
                bOk = MPP_TRUE;
                break;
            }
        }
    }
    pthread_mutex_unlock(&g_stRefLock);

    return bOk;
}
