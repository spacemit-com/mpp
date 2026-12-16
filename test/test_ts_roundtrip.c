/*
 * Copyright (C) 2026 SpacemiT (Beijing) Technology Co. Ltd.
 * MIT license.
 */

#include "adapter/ts_demuxer.h"
#include "demux.h"
#include "mux/mux_api.h"
#include "mux_writer.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "line %d: %s\n", __LINE__, #expr); exit(1); } } while (0)
#define CHECK_EQ(a, b) CHECK((a) == (b))

static TsDemuxer *feed_file(const char *path, S32 expected) {
    FILE *file = fopen(path, "rb");
    TsDemuxer *ts = TsDemuxer_Create();
    CHECK(file && ts);
    U8 buf[997];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), file)) > 0)
        CHECK_EQ(TsDemuxer_FeedData(ts, buf, n), 0);
    CHECK(feof(file));
    fclose(file);
    CHECK(TsDemuxer_FeedData(ts, NULL, 0) == expected);
    return ts;
}

static void check_write_error(const MuxPacket *pkt) {
    FILE *file = fopen("/dev/full", "wb");
    if (!file)
        return;
    char buffer[65536];
    CHECK_EQ(setvbuf(file, buffer, _IOFBF, sizeof(buffer)), 0);
    MuxWriter *writer = MuxWriter_Create(MUX_FILE_TS, file, pkt->eCodecType, 320, 180, 25, 0);
    CHECK(writer && MuxWriter_Start(writer) == 0);
    CHECK(MuxWriter_Write(writer, pkt->pu8Data, pkt->u32Size, MPP_TRUE, pkt->u64PTS) == ERR_MUX_WRITE_FAIL);
    MuxWriter_Destroy(writer);
    fclose(file);
}

int main(int argc, char **argv) {
    CHECK(argc == 3 || argc == 4);
    DemuxCtx *ctx = Demux_Create(argv[1]);
    CHECK(ctx);
    if (strcmp(argv[2], "--truncated") == 0) {
        CHECK(Demux_Open(ctx, MPP_FALSE, 0) == ERR_DEMUX_READ_FAIL);
        Demux_Destroy(ctx);
        TsDemuxer *partial = feed_file(argv[1], ERR_DEMUX_READ_FAIL);
        DemuxPacket pkt;
        CHECK(TsDemuxer_ReadPacket(partial, &pkt) == ERR_DEMUX_READ_FAIL);
        TsDemuxer_Destroy(partial);
        return 0;
    }
    CHECK_EQ(Demux_Open(ctx, MPP_FALSE, 0), 0);
    DemuxStreamInfo info;
    CHECK_EQ(Demux_GetStreamInfoCtx(ctx, &info), 0);
    CHECK(info.u32Width && info.u32Height);
    TsDemuxer *ts = feed_file(argv[1], ERR_DEMUX_OK);
    FILE *es = argc == 4 ? fopen(argv[3], "wb") : NULL;
    CHECK(argc == 3 || es);
    MuxChnAttr attr = {0};
    attr.eOutputType = MUX_OUTPUT_FILE;
    attr.stSegment.eFileFormat = MUX_FILE_TS;
    attr.stStreamAttr.eCodecType = info.eCodecType == DEMUX_CODEC_H265 ? MUX_CODEC_H265 : MUX_CODEC_H264;
    attr.stStreamAttr.u32Width = info.u32Width;
    attr.stStreamAttr.u32Height = info.u32Height;
    attr.stStreamAttr.u32Fps = info.u32Fps;
    CHECK(strlen(argv[2]) < sizeof(attr.stSegment.szPattern));
    strcpy(attr.stSegment.szPattern, argv[2]);
    CHECK(MUX_Init() == 0 && MUX_CreateChn(0, &attr) == 0 && MUX_StartChn(0) == 0);

    DemuxPacket pkt, fed;
    U64 first = 0, lastKey = 0;
    U32 count = 0;
    S32 ret;
    while ((ret = Demux_ReadPacket(ctx, &pkt)) == 0) {
        CHECK_EQ(TsDemuxer_ReadPacket(ts, &fed), 0);
        CHECK(pkt.u32Size == fed.u32Size && memcmp(pkt.pu8Data, fed.pu8Data, pkt.u32Size) == 0);
        CHECK(pkt.eCodecType == info.eCodecType && fed.eCodecType == info.eCodecType);
        CHECK(pkt.u64PTS == fed.u64PTS && pkt.bKeyFrame == fed.bKeyFrame);
        if (es)
            CHECK(fwrite(pkt.pu8Data, 1, pkt.u32Size, es) == pkt.u32Size);
        if (pkt.bKeyFrame)
            lastKey = pkt.u64PTS;
        MuxPacket out = {
            .pu8Data = pkt.pu8Data,
            .u32Size = pkt.u32Size,
            .bKeyFrame = pkt.bKeyFrame,
            .u64PTS = pkt.u64PTS,
            .eCodecType = attr.stStreamAttr.eCodecType,
        };
        if (!count) {
            CHECK(pkt.bKeyFrame);
            first = pkt.u64PTS;
            check_write_error(&out);
        }
        if (count == 5 && strstr(argv[2], "%d"))
            CHECK_EQ(MUX_SplitFile(0), 0);
        CHECK_EQ(MUX_SendPacket(0, &out), 0);
        printf("frame %" PRIu64 " %d %u %u\n", (uint64_t)pkt.u64PTS, pkt.bKeyFrame, pkt.u32Width, pkt.u32Height);
        ++count;
    }
    CHECK(count && ret == ERR_DEMUX_NO_STREAM && Demux_ReadPacket(ctx, &pkt) == ERR_DEMUX_NO_STREAM);
    CHECK(TsDemuxer_ReadPacket(ts, &fed) == ERR_DEMUX_NO_STREAM);
    TsDemuxer_Destroy(ts);
    if (es)
        CHECK_EQ(fclose(es), 0);
    MuxChnStat statInfo;
    struct stat st;
    CHECK(MUX_GetChnStat(0, &statInfo) == 0 && stat(statInfo.szCurFile, &st) == 0);
    CHECK(statInfo.u64CurFileBytes == (U64)st.st_size && st.st_size > 0 && st.st_size % 188 == 0);
    CHECK(MUX_StopChn(0) == 0 && MUX_DestroyChn(0) == 0 && MUX_Exit() == 0);
    CHECK(Demux_Seek(ctx, lastKey + 1000) == 0 && Demux_ReadPacket(ctx, &pkt) == 0);
    CHECK(pkt.bKeyFrame && pkt.u64PTS == lastKey);
    CHECK(Demux_Seek(ctx, 0) == 0 && Demux_ReadPacket(ctx, &pkt) == 0 && pkt.u64PTS == first);
    Demux_Close(ctx);
    CHECK(Demux_Open(ctx, MPP_FALSE, 0) == 0 && Demux_ReadPacket(ctx, &pkt) == 0 && pkt.u64PTS == first);
    Demux_Destroy(ctx);
    return 0;
}
