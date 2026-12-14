/*
 *------------------------------------------------------------------------------
 * Copyright (C) 2026 SpacemiT (Beijing) Technology Co. Ltd.
 * Use of this source code is governed by the MIT license
 * that can be found in the LICENSE file.
 *
 * @File      :    mux_rtsp_server.h
 * @Date      :    2026-04-15
 * @Author    :    rmwei(rongmin.wei@spacemit.com)
 * @Brief     :    Internal RTSP server declarations for MUX module.
 *
 * Architecture (Shared RTSP Server):
 *   - Single global server listening on one port
 *   - Multiple streams registered with different paths (/live/0, /live/1, etc.)
 *   - Clients connect and request specific path, routed to correct stream
 *   - Standard MUX_* API unchanged, internal implementation handles sharing
 *------------------------------------------------------------------------------
 */

#ifndef MUX_RTSP_SERVER_H
#define MUX_RTSP_SERVER_H

#include "rtp-over-rtsp.h"
#include "rtsp-server.h"
#include <netinet/in.h>
#include <pthread.h>
#include <stddef.h>

#include "mux/mux_type.h"
#include "sys/sys_type.h"

#ifdef __cplusplus
#if __cplusplus
extern "C" {
#endif
#endif /* __cplusplus */

#define MUX_RTSP_MAX_CLIENTS 16
#define MUX_RTSP_SESSION_ID_LEN 32
#define MUX_RTSP_SDP_MAX_LEN 4096
#define MUX_RTSP_RECV_BUF_SIZE 4096
#define MUX_RTSP_MAX_STREAMS 32

/* Forward declaration */
typedef struct _MuxRtspStream MuxRtspStream;

/* Owned by one client, protected by the global server lock. Network waits
 * happen in the I/O thread outside that lock. One buffer is a complete TCP
 * access unit (including interleaved headers), or a complete RTSP response. */
typedef struct _MuxRtspTxBuffer {
    struct _MuxRtspTxBuffer *pNext;
    U8 *pu8Data;
    size_t uSize;
    size_t uOffset;
    size_t uCapacity;
    U64 u64DeadlineNs;
} MuxRtspTxBuffer;

typedef enum _MuxRtspClientState {
    MUX_RTSP_CLIENT_INIT = 0,
    MUX_RTSP_CLIENT_READY,
    MUX_RTSP_CLIENT_PLAYING,
} MuxRtspClientState;

/* Client connected to a specific stream */
typedef struct _MuxRtspClient {
    S32 s32Used;
    S32 s32RtspFd;
    struct sockaddr_in stPeerAddr;
    MuxRtspClientState eState;
    BOOL bInterleaved;
    rtsp_server_t *session;
    struct rtp_over_rtsp_t interleaved;
    BOOL partial;
    BOOL waitingForKeyframe;
    U8 u8RtpChannel;
    U8 u8RtcpChannel;
    U16 u16ClientRtpPort;
    U16 u16ClientRtcpPort;
    S32 s32RtpSock;
    S32 s32RtcpSock;
    struct sockaddr_in stClientRtpAddr;
    struct sockaddr_in stClientRtcpAddr;
    CHAR szSessionId[MUX_RTSP_SESSION_ID_LEN];
    CHAR szRecvBuf[MUX_RTSP_RECV_BUF_SIZE];
    MuxRtspStream *pStream; /* Stream this client is subscribed to */
    U64 u64Generation; /* Reject stale poll entries after a client slot is reused. */
    MuxRtspTxBuffer *pTxHead;
    MuxRtspTxBuffer *pTxTail;
    MuxRtspTxBuffer *pTxBuilding;
    size_t uTxBytes;
    U32 u32TxCount;
} MuxRtspClient;

/* Stream registered with the shared server (one per MuxChannel) */
struct _MuxRtspStream {
    S32 s32Used;
    S32 s32ChnId;
    CHAR szPath[128]; /* e.g., "/live/0" */
    MuxCodecType eCodecType;
    U32 fps;
    U32 u32Ssrc;
    struct rtsp_muxer_t *muxer;
    U8 description[4096];
    S32 descriptionSize;
    S32 sendError;
    /* Statistics */
    U64 u64TotalPkts;
    U64 u64TotalBytes;
};

/* Global shared RTSP server (singleton) */
typedef struct _MuxGlobalRtspServer {
    S32 s32Inited;
    S32 s32Running;
    S32 s32ListenFd;
    S32 s32WakeFd;
    U16 u16Port;
    pthread_t tidAccept;
    pthread_mutex_t lock; /* Global lock for streams/clients arrays */
    MuxRtspStream astStreams[MUX_RTSP_MAX_STREAMS];
    MuxRtspClient astClients[MUX_RTSP_MAX_CLIENTS];
    U32 u32StreamCount;
    U32 u32RefCount; /* Reference count for init/deinit */
} MuxGlobalRtspServer;

typedef struct _MuxRtspServer {
    U64 u64TotalPkts;
    U64 u64TotalBytes;
    U32 u32ActiveClients;
} MuxRtspServer;

typedef struct _MuxChannel {
    S32 s32Created;
    S32 s32State;
    S32 s32ChnId;
    S32 s32StopWorker;
    S32 s32WorkerStarted; /* Successful pthread_create, cleared only after join. */
    pthread_t tidWorker;
    pthread_mutex_t lock;
    pthread_mutex_t lifecycleLock; /* Serialize start/stop/destroy across join. */
    MuxChnAttr stAttr;
    MppNode stSinkNode;
    MuxRtspServer stRtspServer;
    /* Non-RTSP output backend context (set per eOutputType). Stored as void*
     * to keep this shared header free of backend-specific includes. The actual
     * type is determined by eOutputType: MuxFile* or MuxRtmp*. */
    void *pOutputCtx;
} MuxChannel;

S32 mux_rtsp_server_start(MuxChannel *pstChn);
VOID mux_rtsp_server_stop(MuxChannel *pstChn);
S32 mux_rtsp_server_send_packet(MuxChannel *pstChn, const MuxPacket *pstPkt);

/* Caller holds the server lock. Deadlines include queueing and partial writes. */
U64 mux_rtsp_monotonic_ns(VOID);
S32 mux_rtsp_tx_begin(MuxRtspClient *pstClient);
S32 mux_rtsp_tx_append(MuxRtspClient *pstClient, const U8 *pu8Data, size_t uSize);
S32 mux_rtsp_tx_commit(MuxRtspClient *pstClient);
VOID mux_rtsp_tx_clear(MuxRtspClient *pstClient);
S32 mux_rtsp_tx_flush(MuxRtspClient *pstClient);

#ifdef __cplusplus
#if __cplusplus
}
#endif
#endif /* __cplusplus */

#endif /* __MUX_RTSP_SERVER_H__ */
