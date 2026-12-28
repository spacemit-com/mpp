/*
 * Copyright (C) 2026 SpacemiT (Beijing) Technology Co. Ltd.
 * MIT license.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "mov-writer.h"
#include "mov-format.h"

static unsigned allocation_calls;
static int fail_allocation;

static void *test_realloc(void *ptr, size_t size) {
    ++allocation_calls;
    return fail_allocation ? NULL : realloc(ptr, size);
}

#define realloc test_realloc
#include "../mpi/demux/adapter/video_sample.c"
#include "../mpi/demux/adapter/mp4_demuxer.c"
#undef realloc

#define CHECK(x)                                                                                             \
    do {                                                                                                     \
        if (!(x)) {                                                                                          \
            fprintf(stderr, "FAIL %d: %s\n", __LINE__, #x);                                                  \
            exit(1);                                                                                         \
        }                                                                                                    \
    } while (0)
#define CHECK_EQ(a, b) CHECK((a) == (b))
#define CHECK_GE(a, b) CHECK((a) >= (b))
#define CHECK_LT(a, b) CHECK((a) < (b))


static int write_data(void *param, const void *data, uint64_t size) {
    return fwrite(data, 1, size, param) == size ? 0 : -1;
}

static Mp4Demuxer *make_reader(const U32 *sizes, U32 count, U8 **expected) {
    static const struct mov_buffer_t io = {VideoFile_Read, write_data, VideoFile_Seek, VideoFile_Tell};
    char path[] = "buffer-test-XXXXXX";
    int fd = mkstemp(path);
    CHECK_GE(fd, 0);
    FILE *file = fdopen(fd, "w+b");
    CHECK(file);
    mov_writer_t *writer = mov_writer_create(&io, file, 0);
    CHECK(writer);
    int track = mov_writer_add_video(writer, MOV_OBJECT_JPEG, 4000, 1200, NULL, 0);
    CHECK_GE(track, 0);
    for (U32 i = 0; i < count; ++i) {
        CHECK_GE(sizes[i], 4);
        expected[i] = (U8 *)malloc(sizes[i]);
        CHECK(expected[i] != NULL);
        for (U32 j = 0; j < sizes[i]; ++j)
            expected[i][j] = (U8)(j * 17U + i);
        expected[i][0] = 0xff;
        expected[i][1] = 0xd8;
        expected[i][sizes[i] - 2] = 0xff;
        expected[i][sizes[i] - 1] = 0xd9;
        CHECK_EQ(mov_writer_write(writer, track, expected[i], sizes[i], i * 33, i * 33, MOV_AV_FLAG_KEYFREAME), 0);
    }
    mov_writer_destroy(writer);
    CHECK_EQ(fclose(file), 0);
    Mp4Demuxer *reader = Mp4Demuxer_Create();
    CHECK(reader);
    S32 ret = Mp4Demuxer_Open(reader, path);
    CHECK_EQ(unlink(path), 0);
    CHECK_EQ(ret, 0);
    return reader;
}

static void test_growth_seek_and_close(void) {
    const U32 sizes[] = {16, 524288, 524289, 649848, 1114788, 16};
    const U32 count = sizeof(sizes) / sizeof(sizes[0]);
    U8 *expected[sizeof(sizes) / sizeof(sizes[0])];
    Mp4Demuxer *reader = make_reader(sizes, count, expected);
    DemuxPacket packet = {0};
    allocation_calls = 0;
    for (U32 i = 0; i < count; ++i) {
        CHECK_EQ(Mp4Demuxer_ReadPacket(reader, &packet), ERR_DEMUX_OK);
        CHECK_EQ(packet.u32Size, sizes[i]);
        CHECK_EQ(memcmp(packet.pu8Data, expected[i], sizes[i]), 0);
        CHECK_EQ(packet.eCodecType, DEMUX_CODEC_MJPEG);
        CHECK_EQ(packet.u64PTS, (U64)i * 33000);
        CHECK_EQ(packet.u32Width, 4000);
        CHECK_EQ(packet.u32Height, 1200);
    }
    CHECK_EQ(allocation_calls, 3);
    CHECK_EQ(Mp4Demuxer_ReadPacket(reader, &packet), ERR_DEMUX_NO_STREAM);
    CHECK_EQ(Mp4Demuxer_Seek(reader, 0), ERR_DEMUX_OK);
    CHECK_EQ(Mp4Demuxer_ReadPacket(reader, &packet), ERR_DEMUX_OK);
    CHECK_EQ(memcmp(packet.pu8Data, expected[0], sizes[0]), 0);
    CHECK_EQ(allocation_calls, 3);
    Mp4Demuxer_Close(reader);
    CHECK(reader->stSample.pu8Data == NULL);
    CHECK_EQ(reader->stSample.u32Capacity, 0);
    Mp4Demuxer_Close(reader);
    Mp4Demuxer_Destroy(reader);
    for (U32 i = 0; i < count; ++i)
        free(expected[i]);
}

static void test_allocation_failure_and_limits(void) {
    const U32 sizes[] = {16, 524289};
    U8 *expected[2];
    Mp4Demuxer *reader = make_reader(sizes, 2, expected);
    DemuxPacket packet = {0};
    fail_allocation = 1;
    CHECK_EQ(Mp4Demuxer_ReadPacket(reader, &packet), ERR_DEMUX_NOMEM);
    CHECK(reader->stSample.pu8Data == NULL);
    fail_allocation = 0;
    CHECK_EQ(Mp4Demuxer_ReadPacket(reader, &packet), ERR_DEMUX_OK);
    CHECK_EQ(packet.u32Size, sizes[0]);
    U8 *original = reader->stSample.pu8Data;
    U32 capacity = reader->stSample.u32Capacity;
    fail_allocation = 1;
    CHECK_EQ(Mp4Demuxer_ReadPacket(reader, &packet), ERR_DEMUX_NOMEM);

    CHECK(reader->stSample.pu8Data == original);
    CHECK_EQ(reader->stSample.u32Capacity, capacity);
    CHECK_EQ(memcmp(reader->stSample.pu8Data, expected[0], sizes[0]), 0);
    fail_allocation = 0;
    CHECK_EQ(Mp4Demuxer_ReadPacket(reader, &packet), ERR_DEMUX_OK);
    CHECK_EQ(memcmp(packet.pu8Data, expected[1], sizes[1]), 0);
    CHECK_EQ(packet.u32Size, sizes[1]);
    CHECK_EQ(memcmp(packet.pu8Data, expected[1], sizes[1]), 0);
    allocation_calls = 0;
    CHECK_EQ(VideoSample_Reserve(&reader->stSample.pu8Data, &reader->stSample.u32Capacity, VIDEO_MAX_SAMPLE_SIZE + 1), ERR_DEMUX_UNSUPPORTED);
    CHECK_EQ(VideoSample_Reserve(&reader->stSample.pu8Data, &reader->stSample.u32Capacity, 0xffffffffU), ERR_DEMUX_UNSUPPORTED);
    CHECK_EQ(allocation_calls, 0);
    CHECK_EQ(VideoSample_Reserve(&reader->stSample.pu8Data, &reader->stSample.u32Capacity, VIDEO_MAX_SAMPLE_SIZE), ERR_DEMUX_OK);
    CHECK_EQ(reader->stSample.u32Capacity, VIDEO_MAX_SAMPLE_SIZE);
    Mp4Demuxer_Destroy(reader);
    free(expected[0]);
    free(expected[1]);
}


static void test_non_mjpeg_and_short_read(void) {
    VideoSample sample = {0};
    const U8 avcc[] = {0, 0, 0, 4, 0x41, 1, 2, 3};
    const U8 annexb[] = {0, 0, 0, 1, 0x41, 1, 2, 3};
    sample.stInfo.eCodecType = DEMUX_CODEC_H264;
    sample.config.avc.nalu = 4;
    U8 *data = VideoSample_Alloc(&sample, 0, sizeof(avcc), 33333, 33333, 0);
    CHECK(data);
    memcpy(data, avcc, sizeof(avcc));
    DemuxPacket packet = {0};
    CHECK_EQ(VideoSample_Output(&sample, &packet), ERR_DEMUX_OK);
    CHECK_EQ(packet.eCodecType, DEMUX_CODEC_H264);
    CHECK_EQ(packet.u64PTS, 33333);
    CHECK_EQ(packet.u32Size, sizeof(annexb));
    CHECK_EQ(memcmp(packet.pu8Data, annexb, sizeof(annexb)), 0);
    FILE *file = tmpfile();
    CHECK(file);
    CHECK_EQ(fwrite(avcc, 1, sizeof(avcc), file), sizeof(avcc));
    rewind(file);
    CHECK_LT(VideoFile_Read(file, data, sizeof(avcc) + 1), 0);
    fclose(file);
    VideoSample_Clear(&sample);
}

int main(void) {
    test_growth_seek_and_close();
    test_allocation_failure_and_limits();
    test_non_mjpeg_and_short_read();
    puts("PASS: large MP4 MJPEG samples, reuse, seek, OOM, bounds, close and H.264");
    return 0;
}
