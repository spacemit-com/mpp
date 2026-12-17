/*
 *------------------------------------------------------------------------------
 * Copyright (C) 2026 SpacemiT (Beijing) Technology Co. Ltd.
 * Use of this source code is governed by the MIT license
 * that can be found in the LICENSE file.
 *
 * @File      :    aio_event.c
 * @Brief     :    Per-device audio event queue, see aio_event.h.
 *------------------------------------------------------------------------------
 */

#include <errno.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "aio_event.h"
#include "aio_internal.h"

S32 aio_event_open(AioEventQueue *pstQueue, U64 u64Epoch) {
    pthread_mutex_lock(&pstQueue->stLock);
    if (!pstQueue->bOpen) {
        pstQueue->s32Fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
        if (pstQueue->s32Fd < 0) {
            pthread_mutex_unlock(&pstQueue->stLock);
            return SYS_ERR_NOMEM;
        }
        pstQueue->bOpen = MPP_TRUE;
        pstQueue->u32Head = 0;
        pstQueue->u32Cnt = 0;
        pstQueue->u64Seq = 0;
        pstQueue->u64Dropped = 0;
        pstQueue->u64Epoch = u64Epoch;
    }
    pthread_mutex_unlock(&pstQueue->stLock);

    return SYS_ERR_OK;
}

VOID aio_event_close(AioEventQueue *pstQueue) {
    pthread_mutex_lock(&pstQueue->stLock);
    if (pstQueue->bOpen) {
        pstQueue->bOpen = MPP_FALSE;
        pstQueue->u32Cnt = 0;
        pthread_cond_broadcast(&pstQueue->stCond);
        if (pstQueue->s32Fd >= 0)
            close(pstQueue->s32Fd);
        pstQueue->s32Fd = -1;
    }
    pthread_mutex_unlock(&pstQueue->stLock);
}

VOID aio_event_set_epoch(AioEventQueue *pstQueue, U64 u64Epoch) {
    pthread_mutex_lock(&pstQueue->stLock);
    pstQueue->u64Epoch = u64Epoch;
    pthread_mutex_unlock(&pstQueue->stLock);
}

VOID aio_event_post(AioEventQueue *pstQueue, AudioEventType eType, S32 s32Dev, S32 s32Chn, U64 u64Value,
    S32 s32Reason) {
    AudioEventS *pstEvent;
    uint64_t u64One = 1;

    pthread_mutex_lock(&pstQueue->stLock);
    if (!pstQueue->bOpen) {
        pthread_mutex_unlock(&pstQueue->stLock);
        return;
    }
    if (pstQueue->u32Cnt == AIO_EVENT_QUEUE_LEN) {
        pstQueue->u32Head = (pstQueue->u32Head + 1) % AIO_EVENT_QUEUE_LEN;
        pstQueue->u32Cnt--;
        pstQueue->u64Dropped++;
    }
    pstEvent = &pstQueue->astRing[(pstQueue->u32Head + pstQueue->u32Cnt) % AIO_EVENT_QUEUE_LEN];
    memset(pstEvent, 0, sizeof(*pstEvent));
    pstEvent->eType = eType;
    pstEvent->s32DevId = s32Dev;
    pstEvent->s32ChnId = s32Chn;
    pstEvent->u64Seq = ++pstQueue->u64Seq;
    pstEvent->u64PTS = aio_ns_to_pts(aio_mono_ns());
    pstEvent->u64Epoch = pstQueue->u64Epoch;
    pstEvent->s32Reason = s32Reason;
    pstEvent->u64Value = u64Value;
    pstQueue->u32Cnt++;
    if (write(pstQueue->s32Fd, &u64One, sizeof(u64One)) < 0) {
        /* EAGAIN only means the counter is already saturated. */
    }
    pthread_cond_broadcast(&pstQueue->stCond);
    pthread_mutex_unlock(&pstQueue->stLock);
}

S32 aio_event_fd(AioEventQueue *pstQueue) {
    S32 s32Fd;

    pthread_mutex_lock(&pstQueue->stLock);
    s32Fd = pstQueue->bOpen ? pstQueue->s32Fd : -1;
    pthread_mutex_unlock(&pstQueue->stLock);

    return s32Fd;
}

S32 aio_event_wait(AioEventQueue *pstQueue, AudioEventS *pstEvent, S32 s32MilliSec) {
    struct timespec stDeadline;
    BOOL bTimedOut = MPP_FALSE;
    uint64_t u64Drain;
    S32 ret = SYS_ERR_TIMEOUT;

    if (s32MilliSec > 0)
        aio_deadline(&stDeadline, s32MilliSec);

    pthread_mutex_lock(&pstQueue->stLock);
    for (;;) {
        if (!pstQueue->bOpen) {
            ret = pstQueue->u32Cnt > 0 ? SYS_ERR_OK : AIO_EVENT_CANCELED;
            if (pstQueue->u32Cnt > 0)
                break;
            break;
        }
        if (pstQueue->u32Cnt > 0) {
            *pstEvent = pstQueue->astRing[pstQueue->u32Head];
            pstQueue->u32Head = (pstQueue->u32Head + 1) % AIO_EVENT_QUEUE_LEN;
            pstQueue->u32Cnt--;
            if (pstQueue->u32Cnt == 0) {
                /* Clear the readability the fd accumulated so far. */
                if (read(pstQueue->s32Fd, &u64Drain, sizeof(u64Drain)) < 0) {
                    /* Nothing to drain. */
                }
            }
            ret = SYS_ERR_OK;
            break;
        }
        if (bTimedOut) {
            ret = SYS_ERR_TIMEOUT;
            break;
        }
        if (s32MilliSec == AIO_NO_BLOCK) {
            ret = SYS_ERR_TIMEOUT;
            break;
        }
        if (s32MilliSec == AIO_BLOCK_INFINITE) {
            pthread_cond_wait(&pstQueue->stCond, &pstQueue->stLock);
        } else if (pthread_cond_timedwait(&pstQueue->stCond, &pstQueue->stLock, &stDeadline) == ETIMEDOUT) {
            bTimedOut = MPP_TRUE;
        }
    }
    pthread_mutex_unlock(&pstQueue->stLock);

    return ret;
}
