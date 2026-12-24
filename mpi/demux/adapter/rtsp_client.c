/*
 * Copyright (C) 2026 SpacemiT (Beijing) Technology Co. Ltd.
 * MIT license.
 */

#include "rtsp_client.h"
#include "socket_utils.h"
#include "rtsp_socket.h"
#include "url_parser.h"
#include "video_sample.h"
#include "rtsp-client.h"
#include "rtsp-demuxer.h"
#include "avpkt2bs.h"
#include "sdp.h"
#include "rtsp-media.h"
#include <arpa/inet.h>
#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

#define RTSP_PENDING 64

/* Only the synchronous demux reader drives the upstream callbacks. A single
 * TCP read or jitter queue release can deliver several access units. */
struct _RtspClient {
    rtsp_client_t *session;
    struct rtsp_demuxer_t *demux;
    struct avpkt2bs_t bitstream;
    DemuxStreamInfo info;
    struct avpacket_t *pending[RTSP_PENDING];
    U32 head, count, timeout, keepalive;
    U64 nextKeepalive;
    S32 control, rtp, rtcp;
    struct sockaddr_in peer;
    BOOL tcp, playing;
    S32 error;
    U8 buffer[65536];
};

static U64 now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (U64)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int send_request(void *param, const char *uri, const void *data, size_t bytes) {
    RtspClient *client = param;
    return Socket_SendAll(client->control, data, bytes);
}

static int choose_transport(void *param, int media, const char *source, unsigned short port[2], char *ip, int len) {
    RtspClient *client = param;
    const char *encoding = rtsp_client_get_media_encoding(client->session, media);
    if (media != 0 || rtsp_client_get_media_type(client->session, media) != SDP_M_MEDIA_VIDEO || !encoding)
        return 0;
    if (!strcasecmp(encoding, "H264"))
        client->info.eCodecType = DEMUX_CODEC_H264;
    else if (!strcasecmp(encoding, "H265") || !strcasecmp(encoding, "HEVC"))
        client->info.eCodecType = DEMUX_CODEC_H265;
    else
        return 0;
    if (client->tcp) {
        port[0] = 0;
        port[1] = 1;
        return RTSP_TRANSPORT_RTP_TCP;
    }
    ip[0] = 0;
    if (RtspBindPair(&client->rtp, &client->rtcp, port))
        return -1;
    Socket_SetRecvBufSize(client->rtp, 2 * 1024 * 1024);
    return RTSP_TRANSPORT_RTP_UDP;
}

static int on_describe(void *param, const char *sdp, int len) {
    RtspClient *client = param;
    return rtsp_client_setup(client->session, sdp, len);
}

static int on_packet(void *param, struct avpacket_t *packet) {
    RtspClient *client = param;
    if (!packet || client->count == RTSP_PENDING) {
        client->error = ERR_DEMUX_READ_FAIL;
        return -1;
    }
    avpacket_addref(packet);
    client->pending[(client->head + client->count) % RTSP_PENDING] = packet;
    ++client->count;
    return 0;
}

static int on_setup(void *param, int timeout, int64_t duration) {
    RtspClient *client = param;
    rtsp_client_t *session = client->session;
    const struct rtsp_header_transport_t *transport = rtsp_client_get_media_transport(session, 0);
    if (!transport || transport->transport != (client->tcp ? RTSP_TRANSPORT_RTP_TCP : RTSP_TRANSPORT_RTP_UDP))
        return -1;
    if (!client->tcp) {
        socklen_t size = sizeof(client->peer);
        if (getpeername(client->control, (struct sockaddr *)&client->peer, &size))
            return -1;
        client->peer.sin_port = htons(transport->rtp.u.server_port2);
    }
    client->demux = rtsp_demuxer_create(0, client->tcp ? 0 : 100, on_packet, client);
    if (!client->demux || rtsp_demuxer_add_payload(client->demux, rtsp_client_get_media_rate(session, 0),
            rtsp_client_get_media_payload(session, 0), rtsp_client_get_media_encoding(session, 0),
            rtsp_client_get_media_fmtp(session, 0)))
        return -1;
    const struct rtsp_media_t *media = rtsp_client_get_media(session, 0);
    if (media && media->framerate > 0)
        client->info.u32Fps = media->framerate;
    const uint8_t *extra = NULL;
    int bytes = rtsp_demuxer_config(client->demux, &extra);
    if (bytes > 0)
        VideoSample_ParseSize(&client->info, extra, bytes);
    client->keepalive = timeout > 0 && timeout < 120 ? timeout * 500 : 30000;
    client->nextKeepalive = now_ms() + client->keepalive;
    return rtsp_client_play(session, NULL, NULL);
}

static int on_play(void *param, int media, const uint64_t *start, const uint64_t *end, const double *scale,
    const struct rtsp_rtp_info_t *info, int count) {
    RtspClient *client = param;
    if (count)
        rtsp_demuxer_rtpinfo(client->demux, info[0].seq, info[0].time);
    client->playing = MPP_TRUE;
    return 0;
}

static void on_interleaved(void *param, uint8_t channel, const void *data, uint16_t bytes) {
    RtspClient *client = param;
    const struct rtsp_header_transport_t *transport = rtsp_client_get_media_transport(client->session, 0);
    if (client->tcp && client->demux && transport &&
        (channel == transport->interleaved1 || channel == transport->interleaved2) &&
        rtsp_demuxer_input(client->demux, data, bytes) < 0)
        client->error = ERR_DEMUX_READ_FAIL;
}

static int send_report(RtspClient *client) {
    U8 buf[1504];
    int bytes = rtsp_demuxer_rtcp(client->demux, buf + 4, sizeof(buf) - 4);
    if (bytes <= 0)
        return 0;
    if (client->tcp) {
        buf[0] = '$';
        buf[1] = rtsp_client_get_media_transport(client->session, 0)->interleaved2;
        buf[2] = bytes >> 8;
        buf[3] = bytes;
        return Socket_SendAll(client->control, buf, bytes + 4) == bytes + 4 ? 0 : -1;
    }
    if (client->peer.sin_port)
        sendto(client->rtcp, buf + 4, bytes, MSG_DONTWAIT, (struct sockaddr *)&client->peer, sizeof(client->peer));
    return 0;
}

static S32 receive_until(RtspClient *client, BOOL opening) {
    U64 deadline = now_ms() + client->timeout;
    while (opening ? !client->playing : !client->count) {
        U64 now = now_ms();
        if (now >= deadline)
            return ERR_DEMUX_NO_STREAM;
        U64 wait = deadline - now;
        if (client->playing) {
            if (now >= client->nextKeepalive) {
                if (rtsp_client_get_parameter(client->session, 0, ""))
                    return ERR_DEMUX_READ_FAIL;
                client->nextKeepalive = now + client->keepalive;
            }
            if (wait > client->nextKeepalive - now)
                wait = client->nextKeepalive - now;
        }
        struct pollfd fds[] = {{client->control, POLLIN, 0}, {client->rtp, POLLIN, 0}, {client->rtcp, POLLIN, 0}};
        int ready = poll(fds, client->tcp || opening ? 1 : 3, wait > INT_MAX ? INT_MAX : (int)wait);
        if (ready < 0 && errno != EINTR)
            return ERR_DEMUX_READ_FAIL;
        if (ready <= 0)
            continue;
        for (int i = 0; i < 3; ++i) {
            if (!fds[i].revents)
                continue;
            int n = recv(fds[i].fd, client->buffer, sizeof(client->buffer), MSG_DONTWAIT);
            if (n < 0 && (errno == EINTR || errno == EAGAIN))
                continue;
            if (n <= 0)
                return ERR_DEMUX_READ_FAIL;
            int ret = i == 0
                ? rtsp_client_input(client->session, client->buffer, n)
                : rtsp_demuxer_input(client->demux, client->buffer, n);
            if (ret < 0 || client->error)
                return ERR_DEMUX_READ_FAIL;
        }
        if (client->playing && send_report(client))
            return ERR_DEMUX_READ_FAIL;
    }
    return 0;
}

RtspClient *RtspClient_Create(VOID) {
    RtspClient *client = calloc(1, sizeof(*client));
    if (client)
        client->control = client->rtp = client->rtcp = -1;
    return client;
}

VOID RtspClient_Disconnect(RtspClient *client) {
    if (!client)
        return;
    if (client->playing)
        rtsp_client_teardown(client->session);
    if (client->session)
        rtsp_client_destroy(client->session);
    for (U32 i = 0; i < client->count; ++i)
        avpacket_release(client->pending[(client->head + i) % RTSP_PENDING]);
    rtsp_demuxer_destroy(client->demux);
    avpkt2bs_destroy(&client->bitstream);
    if (client->control >= 0)
        close(client->control);
    if (client->rtp >= 0)
        close(client->rtp);
    if (client->rtcp >= 0)
        close(client->rtcp);
    memset(client, 0, sizeof(*client));
    client->control = client->rtp = client->rtcp = -1;
}

VOID RtspClient_Destroy(RtspClient *client) {
    RtspClient_Disconnect(client);
    free(client);
}

S32 RtspClient_Connect(RtspClient *client, const CHAR *url, BOOL tcp, U32 timeout) {
    static const struct rtsp_client_handler_t handlers = {
        .send = send_request, .rtpport = choose_transport, .ondescribe = on_describe,
        .onsetup = on_setup, .onplay = on_play, .onrtp = on_interleaved,
    };
    if (!client || !url)
        return ERR_DEMUX_NULL_PTR;
    RtspClient_Disconnect(client);
    UrlInfo addr = {0};
    if (Url_Parse(url, &addr))
        return ERR_DEMUX_OPEN_FAIL;
    char uri[256];
    int n = snprintf(uri, sizeof(uri), "rtsp://%s:%u%s", addr.szHost, addr.u16Port, addr.szPath);
    if (n <= 0 || n >= (int)sizeof(uri) - 1 || strlen(addr.szUser) >= 127)
        return ERR_DEMUX_OPEN_FAIL;
    client->tcp = tcp;
    client->timeout = timeout ? timeout : 5000;
    client->info.u32Fps = 25;
    client->control = Socket_TcpConnect(addr.szHost, addr.u16Port, client->timeout);
    if (client->control < 0)
        return ERR_DEMUX_OPEN_FAIL;
    Socket_SetSendTimeout(client->control, client->timeout);
    client->session = rtsp_client_create(uri, addr.szUser, addr.szPass, &handlers, client);
    if (!client->session || avpkt2bs_create(&client->bitstream) || rtsp_client_describe(client->session) ||
        receive_until(client, MPP_TRUE)) {
        RtspClient_Disconnect(client);
        return ERR_DEMUX_OPEN_FAIL;
    }
    return 0;
}

BOOL RtspClient_IsConnected(RtspClient *client) { return client && client->playing; }

S32 RtspClient_GetStreamInfo(RtspClient *client, DemuxStreamInfo *info) {
    if (!client || !info)
        return ERR_DEMUX_NULL_PTR;
    *info = client->info;
    return 0;
}

S32 RtspClient_ReadPacket(RtspClient *client, DemuxPacket *dst) {
    if (!client || !dst)
        return ERR_DEMUX_NULL_PTR;
    if (!client->playing)
        return ERR_DEMUX_NOT_STARTED;
    S32 ret = receive_until(client, MPP_FALSE);
    if (ret)
        return ret;
    struct avpacket_t *pkt = client->pending[client->head];
    client->head = (client->head + 1) % RTSP_PENDING;
    --client->count;
    int bytes = avpkt2bs_input(&client->bitstream, pkt);
    if (bytes > 0) {
        if (pkt->flags & AVPACKET_FLAG_KEY)
            VideoSample_ParseSize(&client->info, client->bitstream.ptr, bytes);
        *dst = (DemuxPacket){.pu8Data = client->bitstream.ptr, .u32Size = bytes,
            .u64PTS = pkt->pts > 0 ? (U64)pkt->pts * 1000 : 0, .bKeyFrame = !!(pkt->flags & AVPACKET_FLAG_KEY),
            .eCodecType = client->info.eCodecType, .u32Width = client->info.u32Width, .u32Height = client->info.u32Height};
    }
    avpacket_release(pkt);
    return bytes > 0 ? 0 : ERR_DEMUX_READ_FAIL;
}
