/*
 * Copyright (C) 2026 SpacemiT (Beijing) Technology Co. Ltd.
 * MIT license.
 */

#include "hls_client.h"
#include "http_client.h"
#include "ts_demuxer.h"
#include "hls-parser.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <unistd.h>

struct _HlsClient {
    U32 timeout;
    TsDemuxer *ts;
    struct hls_playlist_t *list;
    CHAR url[DEMUX_URL_MAX_LEN];
    uint64_t next;
    BOOL flushed;
    S32 segmentError;
};

static S32 refresh(HlsClient *p) {
    HttpClient *http = HttpClient_Open(p->url, p->timeout);
    if (!http)
        return ERR_DEMUX_OPEN_FAIL;
    struct hls_playlist_t *list = NULL;
    const int limit = 32 * 1024 * 1024;
    int size = 0;
    char *data = NULL;
    int ret = -1;
    for (int cap = 16384; cap <= limit; cap *= 2) {
        char *next = realloc(data, cap + 1);
        if (!next)
            break;
        data = next;
        int n = HttpClient_Read(http, data + size, cap + 1 - size);
        if (n < 0)
            break;
        size += n;
        if (size <= cap) {
            data[size] = 0;
            ret = hls_playlist_parse(&list, data, size);
            break;
        }
    }
    free(data);
    HttpClient_Close(http);
    if (ret || !list || !list->count) {
        if (list)
            hls_playlist_free(&list);
        return ERR_DEMUX_OPEN_FAIL;
    }
    if (p->list)
        hls_playlist_free(&p->list);
    p->list = list;
    if (p->next < list->media_sequence)
        p->next = list->media_sequence;
    return ERR_DEMUX_OK;
}

HlsClient *HlsClient_Create(VOID) {
    HlsClient *p = calloc(1, sizeof(*p));
    if (!p)
        return NULL;
    p->ts = TsDemuxer_Create();
    if (!p->ts) {
        HlsClient_Destroy(p);
        return NULL;
    }
    return p;
}

VOID HlsClient_Close(HlsClient *p) {
    if (!p)
        return;
    if (p->list)
        hls_playlist_free(&p->list);
    TsDemuxer_Close(p->ts);
    p->list = NULL;
    p->next = 0;
    p->flushed = MPP_FALSE;
    p->segmentError = 0;
}

VOID HlsClient_Destroy(HlsClient *p) {
    if (!p)
        return;
    HlsClient_Close(p);
    TsDemuxer_Destroy(p->ts);
    free(p);
}

S32 HlsClient_Open(HlsClient *p, const CHAR *url, U32 timeout) {
    if (!p || !url)
        return ERR_DEMUX_NULL_PTR;
    HlsClient_Close(p);
    if (strncasecmp(url, "http://", 7) || !strchr(url + 7, '/') || strlen(url) >= sizeof(p->url))
        return ERR_DEMUX_UNSUPPORTED;
    strcpy(p->url, url);
    p->timeout = timeout;
    return refresh(p);
}

S32 HlsClient_GetStreamInfo(HlsClient *p, DemuxStreamInfo *info) {
    if (!p || !info)
        return ERR_DEMUX_NULL_PTR;
    return TsDemuxer_GetStreamInfo(p->ts, info);
}

static S32 feed_segment(HlsClient *p, const struct hls_segment_t *seg) {
    CHAR url[1024];
    if (!seg->uri || seg->map.uri || (seg->key.method && strcmp(seg->key.method, "NONE")))
        return ERR_DEMUX_UNSUPPORTED;
    const CHAR *path = strchr(p->url + 7, '/');
    int prefix = 0;
    if (strncasecmp(seg->uri, "http://", 7)) {
        prefix = path - p->url;
        if (seg->uri[0] != '/') {
            const char *end = path + strcspn(path, "?#");
            while (end > path && end[-1] != '/')
                --end;
            prefix = end - p->url;
        }
    }
    if (!strncasecmp(seg->uri, "https://", 8) ||
        snprintf(url, sizeof(url), "%.*s%s", prefix, p->url, seg->uri) >= (int)sizeof(url))
        return ERR_DEMUX_UNSUPPORTED;
    HttpClient *http = HttpClient_Open(url, p->timeout);
    if (!http)
        return ERR_DEMUX_READ_FAIL;
    U8 data[16384];
    S32 ret = ERR_DEMUX_READ_FAIL;
    int n;
    while ((n = HttpClient_Read(http, data, sizeof(data))) > 0) {
        ret = TsDemuxer_FeedData(p->ts, data, n);
        if (ret)
            break;
    }
    HttpClient_Close(http);
    if (n < 0)
        return ERR_DEMUX_READ_FAIL;
    return ret;
}

S32 HlsClient_ReadPacket(HlsClient *p, DemuxPacket *pkt) {
    if (!p || !pkt)
        return ERR_DEMUX_NULL_PTR;
    if (!p->list)
        return ERR_DEMUX_NOT_STARTED;
    /* A partially consumed segment cannot be replayed into the same PES state. */
    if (p->segmentError)
        return p->segmentError;
    for (int retry = 0; ; ) {
        S32 ret = TsDemuxer_ReadPacket(p->ts, pkt);
        if (ret != ERR_DEMUX_NOT_STARTED)
            return ret;
        uint64_t index = p->next - p->list->media_sequence;
        if (index < p->list->count) {
            p->segmentError = feed_segment(p, &p->list->segments[index]);
            if (p->segmentError)
                return p->segmentError;
            p->next++;
        } else if (p->list->endlist) {
            if (p->flushed)
                return ERR_DEMUX_NO_STREAM;
            p->flushed = MPP_TRUE;
            ret = TsDemuxer_FeedData(p->ts, NULL, 0);
            if (ret)
                return ret;
        } else {
            if (++retry > 30)
                return ERR_DEMUX_READ_FAIL;
            usleep(200000);
            if (refresh(p))
                return ERR_DEMUX_READ_FAIL;
        }
    }
}
