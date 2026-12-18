/*
 *------------------------------------------------------------------------------
 * Copyright (C) 2026 SpacemiT (Beijing) Technology Co. Ltd.
 * Use of this source code is governed by the MIT license
 * that can be found in the LICENSE file.
 *
 * @File      :    aio_ref.h
 * @Brief     :    In-process shared ring from an AO playback channel to AI
 *                 capture channels: the far-end AEC reference. The AO
 *                 playback thread publishes every period it plays with the
 *                 time its first sample reaches the speaker; AI readers pick
 *                 the samples covering a capture time.
 *------------------------------------------------------------------------------
 */

#ifndef AIO_REF_H
#define AIO_REF_H

#include "aio_type.h"

/* Periods kept per AO channel. */
#define AIO_REF_SLOTS 32U

typedef struct _AioRefGeom {
    AudioPcmFormat eFormat;
    AudioBitWidth eBitWidth;
    AudioSoundMode eSoundMode;
    U32 u32Rate;
    U32 u32Channels;
    U32 u32Frames;    /* points per slot (AO device period) */
    U32 u32SlotBytes; /* bytes per slot */
} AioRefGeom;

/* ======================== Writer (AO channel) ======================== */

/* Enable the ring of an AO channel with the geometry of its device. */
VOID aio_ref_activate(S32 s32AoDev, S32 s32AoChn, const AioRefGeom *pstGeom);
/* Disable it: readers see no reference until it is activated again. */
VOID aio_ref_deactivate(S32 s32AoDev, S32 s32AoChn);
BOOL aio_ref_is_active(S32 s32AoDev, S32 s32AoChn);
BOOL aio_ref_get_geom(S32 s32AoDev, S32 s32AoChn, AioRefGeom *pstGeom);
BOOL aio_ref_has_readers(S32 s32AoDev, S32 s32AoChn);
/*
 * Publish one played period (u32Frames points in the geometry's format and
 * channels). u64PtsNs is the time the first sample reaches the speaker, on
 * the same clock as capture PTS. Does nothing when no reader is attached.
 */
VOID aio_ref_publish(S32 s32AoDev, S32 s32AoChn, const U8 *pu8Pcm, U64 u64PtsNs);

/* ======================== Reader (AI channel) ======================== */

/* Attach a reader; allocates the ring memory on the first reader. */
S32 aio_ref_attach(S32 s32AoDev, S32 s32AoChn);
VOID aio_ref_detach(S32 s32AoDev, S32 s32AoChn);
/*
 * Copy u32Count frames at the AO rate starting at time u64StartNs into
 * pu8Dst (interleaved, geometry format). pstExpect, when non-NULL, is the
 * geometry the caller buffer was sized for: a ring with another geometry
 * counts as unavailable, so a concurrent reconfiguration cannot overflow.
 * Returns MPP_TRUE when every sample is covered by the ring; otherwise
 * pu8Dst is filled with silence and MPP_FALSE is returned. *pu64Epoch
 * receives the ring generation.
 */
BOOL aio_ref_read(S32 s32AoDev, S32 s32AoChn, const AioRefGeom *pstExpect, U64 u64StartNs, U32 u32Count,
    U8 *pu8Dst, U64 *pu64Epoch);
/*
 * Copy the whole slot that covers time u64PtsNs into pu8Dst (capacity
 * u32Cap). pstExpect, when non-NULL, must match the ring geometry.
 * Returns MPP_TRUE when a slot covers the time and fits.
 */
BOOL aio_ref_slot_at(S32 s32AoDev, S32 s32AoChn, const AioRefGeom *pstExpect, U64 u64PtsNs, U8 *pu8Dst,
    U32 u32Cap, U32 *pu32Len, U64 *pu64PtsNs, U32 *pu32Seq, U64 *pu64Epoch);

#endif /* AIO_REF_H */
