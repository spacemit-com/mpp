/*
 * Copyright (C) 2026 SpacemiT (Beijing) Technology Co. Ltd.
 * MIT license.
 */

#include "demux.h"
#include "mux_writer.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x); exit(1); } } while (0)
#define CHECK_EQ(a, b) CHECK((a) == (b))

int main(int argc, char **argv) {
    CHECK(argc == 4 || argc == 5);
    BOOL reordered = argc == 5;
    DemuxCtx *ctx = Demux_Create(argv[1]);
    CHECK(ctx && Demux_Open(ctx, MPP_FALSE, 5000) == 0);
    DemuxStreamInfo info;
    CHECK_EQ(Demux_GetStreamInfoCtx(ctx, &info), 0);
    CHECK(info.u32Width == 320 && info.u32Height == 180);
    if (Demux_DetectProtocol(argv[1]) != DEMUX_PROTO_FILE_FLV)
        CHECK_EQ(info.u32Fps, 30);
    FILE *file = fopen(argv[2], "w+b");
    CHECK(file);
    if (!strcmp(argv[3], "mpeg4")) {
        CHECK(info.eCodecType == DEMUX_CODEC_MPEG4);
        DemuxPacket pkt;
        for (U32 i = 0; i < 36; ++i) {
            CHECK(Demux_ReadPacket(ctx, &pkt) == 0 && pkt.eCodecType == DEMUX_CODEC_MPEG4);
            CHECK(fwrite(pkt.pu8Data, 1, pkt.u32Size, file) == pkt.u32Size);
        }
        CHECK(Demux_ReadPacket(ctx, &pkt) == ERR_DEMUX_NO_STREAM);
        CHECK(Demux_Seek(ctx, 0) == 0 && Demux_ReadPacket(ctx, &pkt) == 0);
        CHECK(pkt.u64PTS == 0 && pkt.bKeyFrame);
        CHECK_EQ(fclose(file), 0);
        Demux_Destroy(ctx);
        return 0;
    }
    MuxWriter *writer = MuxWriter_Create(MUX_FILE_FMP4, file,
        info.eCodecType == DEMUX_CODEC_H265 ? MUX_CODEC_H265 : MUX_CODEC_H264, 320, 180, 30, atoi(argv[3]));
    CHECK(writer && MuxWriter_Start(writer) == 0);
    DemuxPacket pkt;
    S32 ret;
    U32 count = 0, keys = 0;
    U64 firstPts = 0;
    while ((ret = Demux_ReadPacket(ctx, &pkt)) == 0) {
        CHECK(pkt.u32Size && pkt.eCodecType == info.eCodecType);
        if (!count)
            firstPts = pkt.u64PTS;
        if (!reordered)
            CHECK(pkt.u64PTS + 1000 >= count * 1000000ULL / 30 && pkt.u64PTS <= count * 1000000ULL / 30 + 1000);
        CHECK_EQ(MuxWriter_Write(writer, pkt.pu8Data, pkt.u32Size, pkt.bKeyFrame, pkt.u64PTS), 0);
        count++;
        keys += pkt.bKeyFrame != 0;
    }
    CHECK(ret == ERR_DEMUX_NO_STREAM && count == 36 && (reordered ? keys > 0 : keys == 3));
    CHECK_EQ(MuxWriter_Finish(writer), 0);
    MuxWriter_Destroy(writer);
    CHECK_EQ(fclose(file), 0);
    if (Demux_DetectProtocol(argv[1]) != DEMUX_PROTO_FILE_FLV) {
        CHECK_EQ(Demux_Seek(ctx, reordered ? 0 : 710000), 0);
        CHECK_EQ(Demux_ReadPacket(ctx, &pkt), 0);
        CHECK(pkt.bKeyFrame && (reordered ? pkt.u64PTS == firstPts : pkt.u64PTS <= 710000));
    }
    Demux_Destroy(ctx);
    return 0;
}
