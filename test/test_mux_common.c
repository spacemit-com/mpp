/*
 *------------------------------------------------------------------------------
 * Copyright (C) 2026 SpacemiT (Beijing) Technology Co. Ltd.
 * Use of this source code is governed by the MIT license
 * that can be found in the LICENSE file.
 *------------------------------------------------------------------------------
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mpeg4-avc.h"
#include "mux_writer.h"

#define CHECK_TRUE(cond) \
    do { \
        if (!(cond)) { \
            fprintf(stderr, "CHECK failed at %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            return 1; \
        } \
    } while (0)

struct nal_list {
    int count;
    U8 type[3];
    size_t bytes[3];
};

static void record_nal(void *param, const uint8_t *data, size_t bytes) {
    struct nal_list *list = param;
    if (list->count < 3 && bytes) {
        list->type[list->count] = data[0] & 31;
        list->bytes[list->count] = bytes;
    }
    ++list->count;
}

static int test_annexb_prefixes(void) {
    const U8 data[] = {0, 0, 0, 1, 0x67, 0x11, 0, 0, 0, 0, 1, 0x68, 0x22, 0, 0, 1, 0x65, 0x33};
    struct nal_list list = {0};
    mpeg4_h264_annexb_nalu(data, sizeof(data), record_nal, &list);
    CHECK_TRUE(list.count == 3);
    CHECK_TRUE(list.type[0] == 7 && list.type[1] == 8 && list.type[2] == 5);
    CHECK_TRUE(list.bytes[0] == 2 && list.bytes[1] == 2 && list.bytes[2] == 2);
    return 0;
}

static U32 read_be32(const U8 *pData) {
    return ((U32)pData[0] << 24) | ((U32)pData[1] << 16) |
        ((U32)pData[2] << 8) | pData[3];
}

static int find_box(const U8 *pData, U32 u32Start, U32 u32End,
    U32 u32Type, U32 *pu32Offset, U32 *pu32Size) {
    U32 u32Pos = u32Start;

    while (u32End - u32Pos >= 8) {
        U32 u32Size = read_be32(pData + u32Pos);
        U32 u32BoxType = read_be32(pData + u32Pos + 4);
        if (u32Size < 8 || u32Size > u32End - u32Pos)
            return -1;
        if (u32BoxType == u32Type) {
            *pu32Offset = u32Pos;
            *pu32Size = u32Size;
            return 0;
        }
        u32Pos += u32Size;
    }
    return -1;
}

static int test_mp4_trun_flags_match_serialized_fields(void) {
    static const U8 au8KeyFrame[] = {
        0x00, 0x00, 0x00, 0x01, 0x67, 0x42, 0xc0, 0x1e, 0xda, 0x02,
        0x80, 0xf6, 0xc0, 0x44, 0x00, 0x00, 0x03, 0x00, 0x04, 0x00,
        0x00, 0x03, 0x00, 0xf0, 0x3c, 0x58, 0xba, 0x80, 0x00, 0x00,
        0x00, 0x01, 0x68, 0xce, 0x0f, 0xc8,
        0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x84,
    };
    FILE *pFile = tmpfile();
    MuxWriter *pWriter;
    U8 *pData;
    off_t off;
    U32 u32MoofOff, u32MoofSize;
    U32 u32TrafOff, u32TrafSize;
    U32 u32TrunOff, u32TrunSize;
    U32 u32Flags, u32SampleCount;
    U32 u32ExpectedSize = 16;
    U32 u32FieldsPerSample = 0;

    CHECK_TRUE(pFile != NULL);
    pWriter = MuxWriter_Create(MUX_FILE_FMP4, pFile, MUX_CODEC_H264,
        640, 480, 30, 0);
    CHECK_TRUE(pWriter != NULL);
    CHECK_TRUE(MuxWriter_Start(pWriter) == 0);
    CHECK_TRUE(MuxWriter_Write(pWriter, au8KeyFrame, sizeof(au8KeyFrame),
        MPP_TRUE, 0) == 0);
    CHECK_TRUE(MuxWriter_Finish(pWriter) == 0);
    CHECK_TRUE(fflush(pFile) == 0);
    off = ftello(pFile);
    CHECK_TRUE(off > 0);
    CHECK_TRUE(fseek(pFile, 0, SEEK_SET) == 0);
    pData = (U8 *)malloc((size_t)off);
    CHECK_TRUE(pData != NULL);
    CHECK_TRUE(fread(pData, 1, (size_t)off, pFile) ==
        (size_t)off);

    CHECK_TRUE(find_box(pData, 0, (U32)off,
        read_be32((const U8 *)"moof"), &u32MoofOff, &u32MoofSize) == 0);
    CHECK_TRUE(find_box(pData, u32MoofOff + 8, u32MoofOff + u32MoofSize,
        read_be32((const U8 *)"traf"), &u32TrafOff, &u32TrafSize) == 0);
    CHECK_TRUE(find_box(pData, u32TrafOff + 8, u32TrafOff + u32TrafSize,
        read_be32((const U8 *)"trun"), &u32TrunOff, &u32TrunSize) == 0);

    u32Flags = read_be32(pData + u32TrunOff + 8) & 0x00ffffff;
    u32SampleCount = read_be32(pData + u32TrunOff + 12);
    if (u32Flags & 0x000001)
        u32ExpectedSize += 4;
    if (u32Flags & 0x000004)
        u32ExpectedSize += 4;
    if (u32Flags & 0x000100)
        u32FieldsPerSample++;
    if (u32Flags & 0x000200)
        u32FieldsPerSample++;
    if (u32Flags & 0x000400)
        u32FieldsPerSample++;
    if (u32Flags & 0x000800)
        u32FieldsPerSample++;
    u32ExpectedSize += u32SampleCount * u32FieldsPerSample * 4;
    CHECK_TRUE(u32TrunSize == u32ExpectedSize);

    free(pData);
    MuxWriter_Destroy(pWriter);
    fclose(pFile);
    return 0;
}

int main(void) {
    CHECK_TRUE(test_annexb_prefixes() == 0);
    CHECK_TRUE(test_mp4_trun_flags_match_serialized_fields() == 0);
    return 0;
}
