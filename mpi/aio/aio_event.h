/*
 *------------------------------------------------------------------------------
 * Copyright (C) 2026 SpacemiT (Beijing) Technology Co. Ltd.
 * Use of this source code is governed by the MIT license
 * that can be found in the LICENSE file.
 *
 * @File      :    aio_event.h
 * @Brief     :    Per-device audio event queue shared by AI and AO.
 *
 * Events are posted by the device threads (XRUN, device lost, drain done,
 * overflow); applications consume them with AI_GetEvent / AO_GetEvent and
 * can wait on the eventfd with select/poll/epoll.
 *------------------------------------------------------------------------------
 */

#ifndef AIO_EVENT_H
#define AIO_EVENT_H

#include <pthread.h>
#include <sys/eventfd.h>

#include "aio_type.h"

#define AIO_EVENT_QUEUE_LEN 16U

/* Result of aio_event_wait() when the queue is being closed. */
#define AIO_EVENT_CANCELED (-1)

typedef struct _AioEventQueue {
    pthread_mutex_t stLock;
    pthread_cond_t stCond;
    AudioEventS astRing[AIO_EVENT_QUEUE_LEN];
    U32 u32Head;
    U32 u32Cnt;
    S32 s32Fd;
    BOOL bOpen;
    U64 u64Seq;     /* sequence of the last posted event */
    U64 u64Epoch;   /* device generation the events belong to */
    U64 u64Dropped; /* events lost to a full queue */
} AioEventQueue;

/* Create the eventfd. Safe to call again after aio_event_close(). */
S32 aio_event_open(AioEventQueue *pstQueue, U64 u64Epoch);
/* Drop queued events and close the fd; wakes aio_event_wait() callers. */
VOID aio_event_close(AioEventQueue *pstQueue);
/* Device generation stamped into the events; call on every EnableDev. */
VOID aio_event_set_epoch(AioEventQueue *pstQueue, U64 u64Epoch);

/*
 * Post one event. s32Chn is AUDIO_ALL_CHANNELS for device-wide events.
 * A full queue drops its oldest event; the sequence number keeps gaps.
 * Called from the device thread or from a control path; never blocks.
 */
VOID aio_event_post(AioEventQueue *pstQueue, AudioEventType eType, S32 s32Dev, S32 s32Chn, U64 u64Value,
    S32 s32Reason);

/* eventfd for poll/epoll, owned by the queue; -1 while closed. */
S32 aio_event_fd(AioEventQueue *pstQueue);

/*
 * Pop one event. s32MilliSec follows the AIO blocking convention.
 * Returns SYS_ERR_OK, SYS_ERR_TIMEOUT, SYS_ERR_NOT_INIT (closed before the
 * call) or AIO_EVENT_CANCELED (closed while waiting).
 */
S32 aio_event_wait(AioEventQueue *pstQueue, AudioEventS *pstEvent, S32 s32MilliSec);

#endif /* AIO_EVENT_H */
