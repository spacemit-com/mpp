/*
 *------------------------------------------------------------------------------
 * Copyright (C) 2026 SpacemiT (Beijing) Technology Co. Ltd.
 * Use of this source code is governed by the MIT license
 * that can be found in the LICENSE file.
 *
 * @File      :    mux_rtsp.c
 * @Date      :    2026-04-15
 * @Author    :    rmwei(rongmin.wei@spacemit.com)
 * @Brief     :    Shared RTSP server for MUX module (multi-stream support).
 *
 * Architecture:
 *   - Single global server listening on one port (singleton)
 *   - Multiple streams registered with different paths (/live/0, /live/1, etc.)
 *   - Clients connect and request specific path, routed to correct stream
 *   - Standard MUX_* API unchanged, internal implementation handles sharing
 *------------------------------------------------------------------------------
 */

#include "log.h"
#include "mux_rtsp_server.h"
#include "rtsp-muxer.h"
#include "uri-parse.h"
#include "sdp-payload.h"
#include "rtp-profile.h"
#include "mpeg4-avc.h"
#include "mpeg4-hevc.h"
#include "adapter/rtsp_socket.h"
#include "mux_socket.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <netdb.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <netinet/tcp.h>
#include <time.h>
#include <unistd.h>

#define MUX_RTSP_LOGE(fmt, ...) MPP_LOG(MPP_LOG_ERROR, "mux", fmt, ##__VA_ARGS__)
#define MUX_RTSP_LOGI(fmt, ...) MPP_LOG(MPP_LOG_INFO, "mux", fmt, ##__VA_ARGS__)

/* ======================== Global Shared Server ======================== */

static MuxGlobalRtspServer g_stGlobalServer = {0};
/* Different MUX channels may start/stop concurrently. Serialize singleton
 * lifetime separately from the lock used by the I/O thread. */
static pthread_mutex_t g_server_lifecycle_lock = PTHREAD_MUTEX_INITIALIZER;
static U64 g_client_generation = 0;

static VOID mux_rtsp_wake(MuxGlobalRtspServer *server) {
    U64 value = 1;
    ssize_t result;
    do {
        result = write(server->s32WakeFd, &value, sizeof(value));
    } while (result < 0 && errno == EINTR);
    /* EAGAIN means a wakeup is already pending. */
}

static MuxRtspStream *mux_rtsp_find_stream_by_path(const CHAR *pszPath) {
    for (S32 i = 0; i < MUX_RTSP_MAX_STREAMS; i++) {
        if (g_stGlobalServer.astStreams[i].s32Used && strcmp(g_stGlobalServer.astStreams[i].szPath, pszPath) == 0) {
            return &g_stGlobalServer.astStreams[i];
        }
    }
    return NULL;
}

static MuxRtspStream *mux_rtsp_find_stream_by_chn(S32 s32ChnId) {
    for (S32 i = 0; i < MUX_RTSP_MAX_STREAMS; i++) {
        if (g_stGlobalServer.astStreams[i].s32Used && g_stGlobalServer.astStreams[i].s32ChnId == s32ChnId) {
            return &g_stGlobalServer.astStreams[i];
        }
    }
    return NULL;
}

static S32 mux_rtsp_parse_url(
    const CHAR *pszUrl, CHAR *pszHost, U32 u32HostLen, U16 *pu16Port, CHAR *pszPath, U32 u32PathLen) {
    if (!pszUrl || strncasecmp(pszUrl, "rtsp://", 7))
        return ERR_MUX_OPEN_FAIL;
    struct uri_t *uri = uri_parse(pszUrl, strlen(pszUrl));
    if (!uri)
        return ERR_MUX_OPEN_FAIL;
    S32 ret = ERR_MUX_OPEN_FAIL;
    const char *path = strchr(pszUrl + 7, '/') ? uri->path : "/live";
    if (uri->scheme && !strcasecmp(uri->scheme, "rtsp") && uri->host && strlen(uri->host) < u32HostLen &&
        strlen(path) < u32PathLen) {
        strcpy(pszHost, uri->host);
        strcpy(pszPath, path);
        *pu16Port = uri->port ? uri->port : 8554;
        ret = ERR_MUX_OK;
    }
    uri_free(uri);
    return ret;
}

static VOID mux_rtsp_make_session_id(CHAR *pszBuf, U32 u32BufLen) {
    unsigned int r = (unsigned int)rand();
    snprintf(pszBuf, u32BufLen, "%08x%08" PRIx64, r, (uint64_t)time(NULL));
}
static VOID mux_rtsp_client_close(MuxRtspClient *pstClient) {
    if (!pstClient || !pstClient->s32Used) {
        return;
    }

    if (pstClient->session)
        rtsp_server_destroy(pstClient->session);
    free(pstClient->interleaved.data);
    mux_rtsp_tx_clear(pstClient);
    if (pstClient->s32RtpSock >= 0) {
        close(pstClient->s32RtpSock);
    }
    if (pstClient->s32RtcpSock >= 0) {
        close(pstClient->s32RtcpSock);
    }
    if (pstClient->s32RtspFd >= 0) {
        close(pstClient->s32RtspFd);
    }
    memset(pstClient, 0, sizeof(*pstClient));
}

static MuxRtspClient *mux_rtsp_client_alloc(void) {
    for (S32 i = 0; i < MUX_RTSP_MAX_CLIENTS; ++i) {
        if (!g_stGlobalServer.astClients[i].s32Used) {
            MuxRtspClient *pClient = &g_stGlobalServer.astClients[i];
            memset(pClient, 0, sizeof(*pClient));
            pClient->s32Used = 1;
            pClient->u64Generation = ++g_client_generation;
            pClient->s32RtspFd = -1;
            pClient->s32RtpSock = -1;
            pClient->s32RtcpSock = -1;
            return pClient;
        }
    }
    return NULL;
}


static int queue_response(void *param, const void *data, size_t bytes) {
    MuxRtspClient *client = param;
    if (mux_rtsp_tx_begin(client) || mux_rtsp_tx_append(client, data, bytes))
        return -1;
    return mux_rtsp_tx_commit(client);
}

static MuxRtspStream *stream_for_path(const char *path) {
    MuxRtspStream *stream = mux_rtsp_find_stream_by_path(path);
    if (stream)
        return stream;
    const char *suffix = strrchr(path, '/');
    if (!suffix || (strcmp(suffix, "/trackID=0") && strcmp(suffix, "/track0") && suffix[1]))
        return NULL;
    size_t n = suffix - path;
    char base[128];
    if (n >= sizeof(base))
        return NULL;
    memcpy(base, path, n);
    base[n] = 0;
    return mux_rtsp_find_stream_by_path(base);
}

static MuxRtspStream *stream_for_uri(const char *url) {
    struct uri_t *uri = uri_parse(url, strlen(url));
    if (!uri)
        return NULL;
    MuxRtspStream *stream = stream_for_path(uri->path);
    uri_free(uri);
    return stream;
}

static int describe_stream(void *param, rtsp_server_t *session, const char *uri) {
    MuxRtspStream *stream = stream_for_uri(uri);
    if (!stream)
        return rtsp_server_reply_describe(session, 404, NULL);
    const char *media;
    int size;
    uint16_t seq;
    uint32_t timestamp;
    if (rtsp_muxer_getinfo(stream->muxer, 0, &seq, &timestamp, &media, &size))
        return rtsp_server_reply_describe(session, 500, NULL);
    if (stream->descriptionSize > 0) {
        media = (const char *)stream->description;
        size = stream->descriptionSize;
    }
    char sdp[MUX_RTSP_SDP_MAX_LEN];
    int n = snprintf(sdp, sizeof(sdp), "v=0\r\no=- %u 1 IN IP4 0.0.0.0\r\ns=MPP\r\nt=0 0\r\na=control:*\r\n"
        "%.*sa=control:trackID=0\r\na=framerate:%u\r\n", stream->u32Ssrc, size, media, stream->fps);
    if (n < 0 || n >= (int)sizeof(sdp))
        return rtsp_server_reply_describe(session, 500, NULL);
    return rtsp_server_reply_describe(session, 200, sdp);
}

static int setup_stream(void *param, rtsp_server_t *session, const char *uri, const char *id,
                        const struct rtsp_header_transport_t transports[], size_t count) {
    MuxRtspClient *client = param;
    MuxRtspStream *stream = stream_for_uri(uri);
    if (!stream)
        return rtsp_server_reply_setup(session, 404, NULL, NULL);
    if (client->pStream)
        return rtsp_server_reply_setup(session, 455, NULL, NULL);
    char header[192] = {0};
    for (size_t i = 0; i < count; ++i) {
        const struct rtsp_header_transport_t *tr = transports + i;
        if (tr->multicast)
            continue;
        if (tr->transport == RTSP_TRANSPORT_RTP_TCP) {
            client->bInterleaved = MPP_TRUE;
            client->u8RtpChannel = tr->interleaved1;
            client->u8RtcpChannel = tr->interleaved2;
            snprintf(header, sizeof(header), "RTP/AVP/TCP;unicast;interleaved=%u-%u", client->u8RtpChannel,
                client->u8RtcpChannel);
            break;
        }
        if (tr->transport == RTSP_TRANSPORT_RTP_UDP && tr->rtp.u.client_port1) {
            client->u16ClientRtpPort = tr->rtp.u.client_port1;
            client->u16ClientRtcpPort = tr->rtp.u.client_port2;
            unsigned short ports[2];
            if (RtspBindPair(&client->s32RtpSock, &client->s32RtcpSock, ports))
                return rtsp_server_reply_setup(session, 500, NULL, NULL);
            client->stClientRtpAddr = client->stPeerAddr;
            client->stClientRtpAddr.sin_port = htons(client->u16ClientRtpPort);
            client->stClientRtcpAddr = client->stPeerAddr;
            client->stClientRtcpAddr.sin_port = htons(client->u16ClientRtcpPort);
            snprintf(header, sizeof(header), "RTP/AVP;unicast;client_port=%u-%u;server_port=%u-%u",
                client->u16ClientRtpPort, client->u16ClientRtcpPort, ports[0], ports[1]);
            break;
        }
    }
    if (!header[0])
        return rtsp_server_reply_setup(session, 461, NULL, NULL);
    client->pStream = stream;
    client->eState = MUX_RTSP_CLIENT_READY;
    mux_rtsp_make_session_id(client->szSessionId, sizeof(client->szSessionId));
    rtsp_server_set_session_timeout(session, 60);
    return rtsp_server_reply_setup(session, 200, client->szSessionId, header);
}

static BOOL valid_session(MuxRtspClient *client, const char *id) {
    return client->pStream && id && !strcmp(id, client->szSessionId);
}

static int play_stream(void *param, rtsp_server_t *session, const char *uri, const char *id,
    const int64_t *start, const double *scale) {
    MuxRtspClient *client = param;
    if (!valid_session(client, id))
        return rtsp_server_reply_play(session, 454, NULL, NULL, NULL);
    if (client->eState != MUX_RTSP_CLIENT_PLAYING)
        client->waitingForKeyframe = MPP_TRUE;
    client->eState = MUX_RTSP_CLIENT_PLAYING;
    return rtsp_server_reply_play(session, 200, NULL, NULL, NULL);
}

static int pause_stream(void *param, rtsp_server_t *session, const char *uri, const char *id, const int64_t *start) {
    MuxRtspClient *client = param;
    if (!valid_session(client, id))
        return rtsp_server_reply_pause(session, 454);
    client->eState = MUX_RTSP_CLIENT_READY;
    return rtsp_server_reply_pause(session, 200);
}

static int teardown_stream(void *param, rtsp_server_t *session, const char *uri, const char *id) {
    MuxRtspClient *client = param;
    if (!valid_session(client, id))
        return rtsp_server_reply_teardown(session, 454);
    client->eState = MUX_RTSP_CLIENT_INIT;
    client->pStream = NULL;
    if (client->s32RtpSock >= 0)
        close(client->s32RtpSock);
    if (client->s32RtcpSock >= 0)
        close(client->s32RtcpSock);
    client->s32RtpSock = client->s32RtcpSock = -1;
    client->bInterleaved = MPP_FALSE;
    return rtsp_server_reply_teardown(session, 200);
}

static int get_parameter(void *param, rtsp_server_t *session, const char *uri, const char *id,
    const void *body, int bytes) {
    return rtsp_server_reply_get_parameter(session, 200, NULL, 0);
}

static int set_parameter(void *param, rtsp_server_t *session, const char *uri, const char *id,
    const void *body, int bytes) {
    return rtsp_server_reply_set_parameter(session, 200);
}

static struct rtsp_handler_t handlers = {
    .send = queue_response, .ondescribe = describe_stream, .onsetup = setup_stream, .onplay = play_stream,
    .onpause = pause_stream, .onteardown = teardown_stream, .ongetparameter = get_parameter,
    .onsetparameter = set_parameter,
};

static void receive_report(void *param, uint8_t channel, const void *data, uint16_t bytes) {
    MuxRtspClient *client = param;
    if (client->pStream && channel == client->u8RtcpChannel)
        rtsp_muxer_onrtcp(client->pStream->muxer, 0, data, bytes);
}

static int process_input(MuxRtspClient *client, size_t bytes) {
    const uint8_t *data = (const uint8_t *)client->szRecvBuf;
    const uint8_t *end = data + bytes;
    while (data < end) {
        const uint8_t *prev = data;
        if (client->interleaved.state || (!client->partial && *data == '$')) {
            data = rtp_over_rtsp(&client->interleaved, data, end);
        } else {
            size_t remaining = end - data;
            int r = rtsp_server_input(client->session, data, &remaining);
            if (r < 0 || r > 2)
                return -1;
            client->partial = r != 0;
            data = end - remaining;
        }
        if (data <= prev)
            return -1;
    }
    return 0;
}

/* A channel packetizes once. Each connection owns its delivery queue and its
 * negotiated transport. One slow receiver must not stall other clients. */
static int distribute(MuxRtspStream *stream, const void *data, int bytes, BOOL report) {
    for (int i = 0; i < MUX_RTSP_MAX_CLIENTS; ++i) {
        MuxRtspClient *client = &g_stGlobalServer.astClients[i];
        if (client->pStream != stream || client->eState != MUX_RTSP_CLIENT_PLAYING || client->waitingForKeyframe)
            continue;
        if (client->bInterleaved) {
            U8 header[] = {'$', report ? client->u8RtcpChannel : client->u8RtpChannel, bytes >> 8, bytes};
            if ((!client->pTxBuilding && mux_rtsp_tx_begin(client)) ||
                mux_rtsp_tx_append(client, header, sizeof(header)) || mux_rtsp_tx_append(client, data, bytes)) {
                mux_rtsp_client_close(client);
                stream->sendError = ERR_MUX_BUSY;
            }
        } else {
            int fd = report ? client->s32RtcpSock : client->s32RtpSock;
            struct sockaddr_in *addr = report ? &client->stClientRtcpAddr : &client->stClientRtpAddr;
            if (sendto(fd, data, bytes, MSG_DONTWAIT | MSG_NOSIGNAL, (struct sockaddr *)addr, sizeof(*addr)) < 0 && !report)
                stream->sendError = ERR_MUX_OPEN_FAIL;
        }
    }
    return 0;
}

static int on_rtp(void *param, int pid, const void *data, int bytes, uint32_t timestamp, int flags) {
    return distribute(param, data, bytes, MPP_FALSE);
}

static int start_muxer(MuxRtspStream *stream) {
    BOOL hevc = stream->eCodecType == MUX_CODEC_H265;
    stream->muxer = rtsp_muxer_create(on_rtp, stream);
    if (!stream->muxer || rtsp_muxer_add_payload(stream->muxer, "RTP/AVP", 90000, 96,
            hevc ? "H265" : "H264", 1, stream->u32Ssrc, 0, NULL, 0) < 0 ||
        rtsp_muxer_add_media(stream->muxer, 0, hevc ? RTP_PAYLOAD_H265 : RTP_PAYLOAD_H264, NULL, 0) < 0) {
        rtsp_muxer_destroy(stream->muxer);
        return -1;
    }
    return 0;
}

static void update_description(MuxRtspStream *stream, const MuxPacket *packet) {
    U8 extra[4096];
    int n;
    if (stream->eCodecType == MUX_CODEC_H265) {
        struct mpeg4_hevc_t hevc = {0};
        h265_annexbtomp4(&hevc, packet->pu8Data, packet->u32Size, NULL, 0, NULL, NULL);
        if (hevc.numOfArrays < 2)
            return;
        n = mpeg4_hevc_decoder_configuration_record_save(&hevc, extra, sizeof(extra));
    } else {
        struct mpeg4_avc_t avc = {0};
        h264_annexbtomp4(&avc, packet->pu8Data, packet->u32Size, NULL, 0, NULL, NULL);
        if (!avc.nb_sps || !avc.nb_pps)
            return;
        n = mpeg4_avc_decoder_configuration_record_save(&avc, extra, sizeof(extra));
    }
    if (n > 0)
        stream->descriptionSize = sdp_payload_video(stream->description, sizeof(stream->description),
            stream->eCodecType == MUX_CODEC_H265 ? RTP_PAYLOAD_H265 : RTP_PAYLOAD_H264,
            "RTP/AVP", 0, 96, 90000, extra, n);
}

/* One socket owner drains bounded queues fairly. poll() is the only network
 * wait and runs without the server/channel locks. All recv/send calls made
 * under the server lock are nonblocking, preserving fd/slot ownership. */
static VOID *mux_rtsp_accept_thread(VOID *arg) {
    MuxGlobalRtspServer *pServer = &g_stGlobalServer;
    (void)arg;

    for (;;) {
        struct pollfd fds[2 * MUX_RTSP_MAX_CLIENTS + 2] = {0};
        S32 slots[2 * MUX_RTSP_MAX_CLIENTS + 2] = {0};
        U64 generations[2 * MUX_RTSP_MAX_CLIENTS + 2] = {0};
        nfds_t count = 2;
        S32 timeout = 1000;
        U64 now = mux_rtsp_monotonic_ns();
        pthread_mutex_lock(&pServer->lock);
        if (!pServer->s32Running) {
            pthread_mutex_unlock(&pServer->lock);
            break;
        }
        fds[0] = (struct pollfd){pServer->s32ListenFd, POLLIN, 0};
        fds[1] = (struct pollfd){pServer->s32WakeFd, POLLIN, 0};
        for (S32 i = 0; i < MUX_RTSP_MAX_CLIENTS; ++i) {
            MuxRtspClient *client = &pServer->astClients[i];
            if (!client->s32Used)
                continue;
            fds[count] = (struct pollfd){client->s32RtspFd, POLLIN, 0};
            slots[count] = i;
            generations[count] = client->u64Generation;
            if (client->pTxHead) {
                fds[count].events |= POLLOUT;
                U64 deadline = client->pTxHead->u64DeadlineNs;
                S32 remaining = !now || now >= deadline ? 0 :
                    (S32)((deadline - now + 999999ULL) / 1000000ULL);
                if (remaining < timeout)
                    timeout = remaining;
            }
            ++count;
            if (client->s32RtcpSock >= 0) {
                fds[count] = (struct pollfd){client->s32RtcpSock, POLLIN, 0};
                slots[count] = i;
                generations[count++] = client->u64Generation;
            }
        }
        pthread_mutex_unlock(&pServer->lock);

        int ready = poll(fds, count, timeout);
        if (ready < 0 && errno == EINTR)
            continue;
        if (ready < 0) {
            MUX_RTSP_LOGE("socket poll failed: %s", strerror(errno));
            break;
        }

        pthread_mutex_lock(&pServer->lock);
        if (!pServer->s32Running) {
            pthread_mutex_unlock(&pServer->lock);
            break;
        }
        if (fds[1].revents & POLLIN) {
            U64 value;
            ssize_t consumed = read(pServer->s32WakeFd, &value, sizeof(value));
            (void)consumed;
        }
        if (fds[0].revents & POLLIN) {
            struct sockaddr_in peer;
            socklen_t len = sizeof(peer);
            S32 fd = accept(pServer->s32ListenFd, (struct sockaddr *)&peer, &len);
            if (fd >= 0) {
                S32 nonblock = fcntl(fd, F_SETFL, O_NONBLOCK);
                S32 cloexec = fcntl(fd, F_SETFD, FD_CLOEXEC);
                if (nonblock < 0 || cloexec < 0) {
                    close(fd);
                    fd = -1;
                }
            }
            if (fd >= 0) {
                /* Keep one complete 4 Mbps IDR burst in the TCP queue.  The
                 * kernel may cap this to net.core.wmem_max; either value is
                 * substantially larger than the default observed on K1. */
                S32 send_buffer = 1024 * 1024;
                S32 no_delay = 1;
                (void)setsockopt(fd, SOL_SOCKET, SO_SNDBUF,
                    &send_buffer, sizeof(send_buffer));
                (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY,
                    &no_delay, sizeof(no_delay));
                MuxRtspClient *pstClient = mux_rtsp_client_alloc();
                if (pstClient) {
                    pstClient->s32RtspFd = fd;
                    pstClient->stPeerAddr = peer;
                    char ip[65] = {0};
                    inet_ntop(AF_INET, &peer.sin_addr, ip, sizeof(ip));
                    pstClient->session = rtsp_server_create(ip, ntohs(peer.sin_port), &handlers, pstClient, pstClient);
                    if (!pstClient->session) {
                        mux_rtsp_client_close(pstClient);
                        pthread_mutex_unlock(&pServer->lock);
                        continue;
                    }
                    pstClient->interleaved.param = pstClient;
                    pstClient->interleaved.onrtp = receive_report;
                    pstClient->eState = MUX_RTSP_CLIENT_INIT;
                    MUX_RTSP_LOGI("client connected: %s:%d", inet_ntoa(peer.sin_addr), ntohs(peer.sin_port));
                } else {
                    close(fd);
                    MUX_RTSP_LOGE("no free client slots");
                }
            }
        }

        for (nfds_t i = 2; i < count; ++i) {
            MuxRtspClient *pstClient = &pServer->astClients[slots[i]];
            /* A producer/stop may close a client while poll sleeps. Never
             * apply readiness for an old fd to a newly allocated client. */
            if (!pstClient->s32Used || pstClient->u64Generation != generations[i])
                continue;
            if (fds[i].fd == pstClient->s32RtcpSock) {
                if (fds[i].revents & POLLIN) {
                    struct sockaddr_in from = {0};
                    socklen_t len = sizeof(from);
                    ssize_t n = recvfrom(fds[i].fd, pstClient->szRecvBuf, sizeof(pstClient->szRecvBuf),
                        MSG_DONTWAIT, (struct sockaddr *)&from, &len);
                    if (n > 0 && from.sin_addr.s_addr == pstClient->stPeerAddr.sin_addr.s_addr &&
                        from.sin_port == pstClient->stClientRtcpAddr.sin_port)
                        receive_report(pstClient, pstClient->u8RtcpChannel, pstClient->szRecvBuf, n);
                }
                continue;
            }
            if (pstClient->s32RtspFd != fds[i].fd)
                continue;
            if (fds[i].revents & (POLLERR | POLLHUP | POLLNVAL)) {
                mux_rtsp_client_close(pstClient);
                continue;
            }
            if (fds[i].revents & POLLIN) {
                ssize_t rd = recv(pstClient->s32RtspFd, pstClient->szRecvBuf,
                    sizeof(pstClient->szRecvBuf) - 1, MSG_DONTWAIT);
                if (rd == 0 || (rd < 0 && errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK)) {
                    mux_rtsp_client_close(pstClient);
                    continue;
                }
                if (rd > 0) {
                    if (process_input(pstClient, rd) != 0) {
                        mux_rtsp_client_close(pstClient);
                        continue;
                    }
                }
            }
            now = mux_rtsp_monotonic_ns();
            if (pstClient->pTxHead && ((fds[i].revents & POLLOUT) || !now ||
                    now >= pstClient->pTxHead->u64DeadlineNs)) {
                if (mux_rtsp_tx_flush(pstClient) != 0) {
                    MUX_RTSP_LOGE("client send failed or exceeded frame deadline: fd=%d", pstClient->s32RtspFd);
                    mux_rtsp_client_close(pstClient);
                }
            }
        }
        pthread_mutex_unlock(&pServer->lock);
    }

    return NULL;
}

/* ======================== Global Server Init/Deinit ======================== */

static S32 mux_rtsp_global_server_init(U16 u16Port) {
    MuxGlobalRtspServer *pServer = &g_stGlobalServer;
    struct sockaddr_in addr;
    S32 opt = 1;

    if (pServer->s32Inited) {
        pServer->u32RefCount++;
        return ERR_MUX_OK; /* Already initialized */
    }

    memset(pServer, 0, sizeof(*pServer));
    pthread_mutex_init(&pServer->lock, NULL);
    pServer->u16Port = u16Port;
    pServer->s32WakeFd = -1;

    pServer->s32ListenFd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (pServer->s32ListenFd < 0) {
        pthread_mutex_destroy(&pServer->lock);
        return ERR_MUX_OPEN_FAIL;
    }
    pServer->s32WakeFd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (pServer->s32WakeFd < 0) {
        close(pServer->s32ListenFd);
        pthread_mutex_destroy(&pServer->lock);
        return ERR_MUX_OPEN_FAIL;
    }

    setsockopt(pServer->s32ListenFd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(u16Port);
    addr.sin_addr.s_addr = INADDR_ANY;

    if (bind(pServer->s32ListenFd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        MUX_RTSP_LOGE("bind port %u failed: %s", u16Port, strerror(errno));
        close(pServer->s32ListenFd);
        close(pServer->s32WakeFd);
        pthread_mutex_destroy(&pServer->lock);
        return ERR_MUX_OPEN_FAIL;
    }

    if (listen(pServer->s32ListenFd, MUX_RTSP_MAX_CLIENTS) < 0) {
        close(pServer->s32ListenFd);
        close(pServer->s32WakeFd);
        pthread_mutex_destroy(&pServer->lock);
        return ERR_MUX_OPEN_FAIL;
    }

    pServer->s32Running = 1;
    pServer->s32Inited = 1;
    pServer->u32RefCount = 1;

    if (pthread_create(&pServer->tidAccept, NULL, mux_rtsp_accept_thread, NULL) != 0) {
        close(pServer->s32ListenFd);
        close(pServer->s32WakeFd);
        pthread_mutex_destroy(&pServer->lock);
        pServer->s32Inited = 0;
        pServer->s32Running = 0;
        pServer->u32RefCount = 0;
        return ERR_MUX_OPEN_FAIL;
    }

    MUX_RTSP_LOGI("Shared RTSP server started on port %u", u16Port);
    return ERR_MUX_OK;
}

static VOID mux_rtsp_global_server_deinit(void) {
    MuxGlobalRtspServer *pServer = &g_stGlobalServer;

    if (!pServer->s32Inited) {
        return;
    }

    pServer->u32RefCount--;
    if (pServer->u32RefCount > 0) {
        return; /* Still referenced */
    }

    pthread_mutex_lock(&pServer->lock);
    pServer->s32Running = 0;
    mux_rtsp_wake(pServer);
    pthread_mutex_unlock(&pServer->lock);
    pthread_join(pServer->tidAccept, NULL);
    close(pServer->s32ListenFd);
    close(pServer->s32WakeFd);

    pthread_mutex_lock(&pServer->lock);
    for (S32 i = 0; i < MUX_RTSP_MAX_CLIENTS; ++i) {
        mux_rtsp_client_close(&pServer->astClients[i]);
    }
    pthread_mutex_unlock(&pServer->lock);
    pthread_mutex_destroy(&pServer->lock);

    memset(pServer, 0, sizeof(*pServer));
    MUX_RTSP_LOGI("Shared RTSP server stopped");
}

/* ======================== Stream Registration ======================== */

static S32 mux_rtsp_server_start_locked(MuxChannel *pstChn) {
    MuxGlobalRtspServer *pServer = &g_stGlobalServer;
    MuxRtspStream *pStream = NULL;
    CHAR szHost[64];
    U16 u16Port;
    CHAR szPath[128];
    S32 ret;

    if (!pstChn) {
        return ERR_MUX_NULL_PTR;
    }

    /* Parse URL to get port and path */
    ret = mux_rtsp_parse_url(pstChn->stAttr.szUrl, szHost, sizeof(szHost), &u16Port, szPath, sizeof(szPath));
    if (ret != ERR_MUX_OK) {
        return ret;
    }

    /* The lifecycle lock covers this check, init and insertion. When the
     * server is not initialized there cannot be an existing stream; another
     * channel cannot register one until this function returns. */
    if (pServer->s32Inited) {
        if (pServer->u16Port != u16Port) {
            MUX_RTSP_LOGE("RTSP server already listens on port %u", pServer->u16Port);
            return ERR_MUX_BUSY;
        }
        pthread_mutex_lock(&pServer->lock);
        pStream = mux_rtsp_find_stream_by_chn(pstChn->s32ChnId);
        if (pStream) {
            S32 samePath = strcmp(pStream->szPath, szPath) == 0;
            pthread_mutex_unlock(&pServer->lock);
            return samePath ? ERR_MUX_OK : ERR_MUX_BUSY;
        }
        pStream = mux_rtsp_find_stream_by_path(szPath);
        pthread_mutex_unlock(&pServer->lock);
        if (pStream) {
            MUX_RTSP_LOGE("RTSP path '%s' is already registered", szPath);
            return ERR_MUX_BUSY;
        }
    }

    /* Initialize global server if needed */
    ret = mux_rtsp_global_server_init(u16Port);
    if (ret != ERR_MUX_OK) {
        return ret;
    }

    /* Register stream with global server */
    pthread_mutex_lock(&pServer->lock);

    /* Find free slot */
    for (S32 i = 0; i < MUX_RTSP_MAX_STREAMS; i++) {
        if (!pServer->astStreams[i].s32Used) {
            pStream = &pServer->astStreams[i];
            break;
        }
    }

    if (!pStream) {
        pthread_mutex_unlock(&pServer->lock);
        MUX_RTSP_LOGE("No free stream slots");
        /* init acquired one extra reference. Existing streams retain their
         * own references, so releasing this one cannot stop their server. */
        mux_rtsp_global_server_deinit();
        return ERR_MUX_BUSY;
    }

    /* Initialize stream */
    memset(pStream, 0, sizeof(*pStream));
    pStream->s32Used = 1;
    pStream->s32ChnId = pstChn->s32ChnId;
    snprintf(pStream->szPath, sizeof(pStream->szPath), "%s", szPath);
    pStream->eCodecType = pstChn->stAttr.stStreamAttr.eCodecType;
    pStream->fps = pstChn->stAttr.stStreamAttr.u32Fps;
    pStream->u32Ssrc = (U32)rand();
    if (start_muxer(pStream)) {
        memset(pStream, 0, sizeof(*pStream));
        pthread_mutex_unlock(&pServer->lock);
        mux_rtsp_global_server_deinit();
        return ERR_MUX_OPEN_FAIL;
    }
    pServer->u32StreamCount++;

    pthread_mutex_unlock(&pServer->lock);

    MUX_RTSP_LOGI("Stream registered: chn=%d path='%s' codec=%d", pstChn->s32ChnId, szPath, pStream->eCodecType);
    return ERR_MUX_OK;
}

static VOID mux_rtsp_server_stop_locked(MuxChannel *pstChn) {
    MuxGlobalRtspServer *pServer = &g_stGlobalServer;
    MuxRtspStream *pStream;

    if (!pstChn || !pServer->s32Inited) {
        return;
    }

    pthread_mutex_lock(&pServer->lock);

    pStream = mux_rtsp_find_stream_by_chn(pstChn->s32ChnId);
    if (pStream) {
        /* Disconnect all clients watching this stream */
        for (S32 i = 0; i < MUX_RTSP_MAX_CLIENTS; i++) {
            if (pServer->astClients[i].s32Used && pServer->astClients[i].pStream == pStream) {
                mux_rtsp_client_close(&pServer->astClients[i]);
            }
        }

        MUX_RTSP_LOGI("Stream unregistered: chn=%d path='%s'", pstChn->s32ChnId, pStream->szPath);
        rtsp_muxer_destroy(pStream->muxer);
        memset(pStream, 0, sizeof(*pStream));
        pServer->u32StreamCount--;
    }

    pthread_mutex_unlock(&pServer->lock);

    /* Deinit global server if no more streams */
    if (pStream) {
        mux_rtsp_wake(pServer);
        mux_rtsp_global_server_deinit();
    }
}

S32 mux_rtsp_server_start(MuxChannel *pstChn) {
    pthread_mutex_lock(&g_server_lifecycle_lock);
    S32 result = mux_rtsp_server_start_locked(pstChn);
    pthread_mutex_unlock(&g_server_lifecycle_lock);
    return result;
}

VOID mux_rtsp_server_stop(MuxChannel *pstChn) {
    pthread_mutex_lock(&g_server_lifecycle_lock);
    mux_rtsp_server_stop_locked(pstChn);
    pthread_mutex_unlock(&g_server_lifecycle_lock);
}

S32 mux_rtsp_server_send_packet(MuxChannel *pstChn, const MuxPacket *pstPkt) {
    MuxGlobalRtspServer *pServer = &g_stGlobalServer;
    MuxRtspStream *pStream;
    S32 ret = ERR_MUX_OK;
    BOOL wake = MPP_FALSE;

    if (!pstChn || !pstPkt) {
        return ERR_MUX_NULL_PTR;
    }

    if (!pServer->s32Inited) {
        return ERR_MUX_NOT_INIT;
    }

    /* Find stream for this channel */
    pthread_mutex_lock(&pServer->lock);
    pStream = mux_rtsp_find_stream_by_chn(pstChn->s32ChnId);
    if (!pStream) {
        pthread_mutex_unlock(&pServer->lock);
        return ERR_MUX_INVALID_CHN;
    }

    if (pstPkt->bKeyFrame) {
        update_description(pStream, pstPkt);
        /* A late joiner needs a random access point even with SDP parameter sets. */
        for (int i = 0; i < MUX_RTSP_MAX_CLIENTS; ++i) {
            MuxRtspClient *client = &pServer->astClients[i];
            if (client->pStream == pStream && client->eState == MUX_RTSP_CLIENT_PLAYING)
                client->waitingForKeyframe = MPP_FALSE;
        }
    }
    pStream->sendError = 0;
    int64_t pts = pstPkt->u64PTS / 1000;
    if (rtsp_muxer_input(pStream->muxer, 0, pts, pts, pstPkt->pu8Data, pstPkt->u32Size, pstPkt->bKeyFrame) < 0)
        ret = ERR_MUX_OPEN_FAIL;
    U8 report[1500];
    int size = rtsp_muxer_rtcp(pStream->muxer, 0, report, sizeof(report));
    if (size > 0)
        distribute(pStream, report, size, MPP_TRUE);
    for (int i = 0; i < MUX_RTSP_MAX_CLIENTS; ++i) {
        MuxRtspClient *client = &pServer->astClients[i];
        if (client->pStream != pStream || !client->pTxBuilding)
            continue;
        if (ret || mux_rtsp_tx_commit(client)) {
            mux_rtsp_client_close(client);
            pStream->sendError = ERR_MUX_OPEN_FAIL;
        }
        wake = MPP_TRUE;
    }
    if (pStream->sendError)
        ret = pStream->sendError;

    pStream->u64TotalPkts++;
    pStream->u64TotalBytes += pstPkt->u32Size;
    if (wake)
        mux_rtsp_wake(pServer);
    pthread_mutex_unlock(&pServer->lock);

    return ret;
}
