/*
 * Copyright (C) 2026 SpacemiT (Beijing) Technology Co. Ltd.
 * MIT license.
 */

#include "demux.h"
#include "mux_rtmp.h"
#include "rtmp-server.h"
#include "flv-reader.h"
#include <sys/socket.h>
#include <arpa/inet.h>
#include "mux/mux_api.h"
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x); exit(1); } } while (0)
#define CHECK_EQ(a, b) CHECK((a) == (b))
#define CHECK_GE(a, b) CHECK((a) >= (b))

typedef struct {
    int fd;
    int ready;
} TestServer;

static int server_send(void *param, const void *header, size_t len, const void *payload, size_t bytes) {
    TestServer *server = param;
    if (send(server->fd, header, len, MSG_NOSIGNAL) != (ssize_t)len ||
        (bytes && send(server->fd, payload, bytes, MSG_NOSIGNAL) != (ssize_t)bytes))
        return -1;
    return len + bytes;
}

static int server_play(void *param, const char *app, const char *stream, double start, double duration, uint8_t reset) {
    TestServer *server = param;
    CHECK(!strcmp(app, "live"));
    CHECK(!strcmp(stream, "camera/test?key=a+b%2Fc"));
    server->ready = 1;
    return 0;
}

static int serve(const char *path) {
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    socklen_t len = sizeof(addr);
    CHECK(fd >= 0 && bind(fd, (struct sockaddr *)&addr, len) == 0 && listen(fd, 1) == 0);
    CHECK_EQ(getsockname(fd, (struct sockaddr *)&addr, &len), 0);
    printf("%u\n", ntohs(addr.sin_port));
    fflush(stdout);
    TestServer server = {.fd = accept(fd, NULL, NULL)};
    CHECK_GE(server.fd, 0);
    struct rtmp_server_handler_t handler = {.send = server_send, .onplay = server_play};
    rtmp_server_t *rtmp = rtmp_server_create(&server, &handler);
    CHECK(rtmp);
    U8 buffer[65536];
    while (!server.ready) {
        ssize_t n = recv(server.fd, buffer, sizeof(buffer), 0);
        CHECK(n > 0 && rtmp_server_input(rtmp, buffer, n) == 0);
    }
    void *flv = flv_reader_create(path);
    CHECK(flv);
    int type;
    uint32_t timestamp;
    size_t bytes;
    while (flv_reader_read(flv, &type, &timestamp, &bytes, buffer, sizeof(buffer)) == 1) {
        if (type == 9)
            CHECK_EQ(rtmp_server_send_video(rtmp, buffer, bytes, timestamp), 0);
    }
    shutdown(server.fd, SHUT_WR);
    while (recv(server.fd, buffer, sizeof(buffer), 0) > 0) {}
    flv_reader_destroy(flv);
    rtmp_server_destroy(rtmp);
    close(server.fd);
    close(fd);
    return 0;
}

int main(int argc, char **argv) {
    if (argc == 3 && !strcmp(argv[1], "--serve"))
        return serve(argv[2]);
    CHECK(argc == 3 || argc == 5);
    DemuxCtx *ctx = Demux_Create(argv[1]);
    CHECK(ctx && Demux_Open(ctx, MPP_TRUE, 5000) == 0);
    MuxStreamAttr attr = {.eCodecType = MUX_CODEC_H264, .u32Width = 320, .u32Height = 180, .u32Fps = 30};
    if (argc == 5) {
        DemuxStreamInfo info;
        CHECK_EQ(Demux_GetStreamInfoCtx(ctx, &info), 0);
        attr.eCodecType = info.eCodecType == DEMUX_CODEC_H265 ? MUX_CODEC_H265 : MUX_CODEC_H264;
        MuxChnAttr chn = {.eOutputType = MUX_OUTPUT_RTSP, .stStreamAttr = attr};
        snprintf(chn.szUrl, sizeof(chn.szUrl), "%s", argv[2]);
        CHECK_EQ(MUX_Init(), 0);
        CHECK_EQ(MUX_CreateChn(0, &chn), 0);
        CHECK_EQ(MUX_StartChn(0), 0);
        DemuxCtx *pull = Demux_Create(argv[2]);
        CHECK(pull && Demux_Open(pull, !strcmp(argv[3], "tcp"), 3000) == 0);
        FILE *dump = fopen(argv[4], "wb");
        CHECK(dump);
        for (int i = 0; i < 36; ++i) {
            DemuxPacket src, dst;
            CHECK_EQ(Demux_ReadPacket(ctx, &src), 0);
            MuxPacket packet = {.pu8Data = src.pu8Data, .u32Size = src.u32Size, .u64PTS = src.u64PTS,
                                .bKeyFrame = src.bKeyFrame, .eCodecType = attr.eCodecType};
            CHECK_EQ(MUX_SendPacket(0, &packet), 0);
            CHECK_EQ(Demux_ReadPacket(pull, &dst), 0);
            CHECK(src.bKeyFrame == dst.bKeyFrame && src.eCodecType == dst.eCodecType);
            CHECK(dst.u32Width == 320 && dst.u32Height == 180);
            CHECK(fwrite(dst.pu8Data, 1, dst.u32Size, dump) == dst.u32Size);
        }
        CHECK_EQ(fclose(dump), 0);
        Demux_Destroy(pull);
        CHECK_EQ(MUX_StopChn(0), 0);
        CHECK_EQ(MUX_DestroyChn(0), 0);
        CHECK_EQ(MUX_Exit(), 0);
        Demux_Destroy(ctx);
        return 0;
    }
    MuxRtmp *out = NULL;
    FILE *file = NULL;
    if (!strncmp(argv[2], "rtmp://", 7)) {
        out = MuxRtmp_Create(argv[2], &attr);
        CHECK(out);
    } else {
        file = fopen(argv[2], "wb");
        CHECK(file);
    }
    DemuxPacket pkt;
    for (int i = 0; i < 36; ++i) {
        CHECK_EQ(Demux_ReadPacket(ctx, &pkt), 0);
        CHECK(pkt.eCodecType == DEMUX_CODEC_H264 && pkt.u32Size);
        CHECK(pkt.u32Width == 320 && pkt.u32Height == 180);
        if (out)
            CHECK_EQ(MuxRtmp_Write(out, pkt.pu8Data, pkt.u32Size, pkt.bKeyFrame, pkt.u64PTS), 0);
        else
            CHECK(fwrite(pkt.pu8Data, 1, pkt.u32Size, file) == pkt.u32Size);
    }
    if (!strncmp(argv[1], "http://", 7) && !strstr(argv[1], "/live.flv"))
        CHECK(Demux_ReadPacket(ctx, &pkt) == ERR_DEMUX_NO_STREAM);
    if (file)
        CHECK_EQ(fclose(file), 0);
    MuxRtmp_Destroy(out);
    Demux_Destroy(ctx);
    return 0;
}
