/*
 *------------------------------------------------------------------------------
 * Copyright (C) 2026 SpacemiT (Beijing) Technology Co. Ltd.
 * MIT license.
 *------------------------------------------------------------------------------
 */

#include "url_parser.h"
#include "uri-parse.h"
#include <string.h>

S32 Url_Parse(const CHAR *url, UrlInfo *info) {
    if (!url || !info || strpbrk(url, "\r\n"))
        return -1;
    struct uri_t *uri = uri_parse(url, strlen(url));
    if (!uri)
        return -1;
    int ret = -1;
    uri->fragment = NULL;
    if (uri->scheme && strlen(uri->scheme) < sizeof(info->szScheme) && uri->host && *uri->host &&
        strlen(uri->host) < sizeof(info->szHost) && uri_path(uri, info->szPath, sizeof(info->szPath)) >= 0) {
        strcpy(info->szScheme, uri->scheme);
        strcpy(info->szHost, uri->host);
        info->u16Port = uri->port ? uri->port : Url_DefaultPort(uri->scheme);
        ret = uri_userinfo(uri, info->szUser, sizeof(info->szUser), info->szPass, sizeof(info->szPass));
    }
    uri_free(uri);
    return ret;
}

U16 Url_DefaultPort(const CHAR *pszScheme) {
    if (strcasecmp(pszScheme, "rtsp") == 0)
        return 554;
    if (strcasecmp(pszScheme, "rtmp") == 0)
        return 1935;
    if (strcasecmp(pszScheme, "http") == 0)
        return 80;
    if (strcasecmp(pszScheme, "https") == 0)
        return 443;
    return 0;
}

BOOL Url_IsFile(const CHAR *pszUrl) {
    if (strncasecmp(pszUrl, "file://", 7) == 0)
        return MPP_TRUE;
    /* Any URL carrying a network scheme ("scheme://") is not a local file. */
    if (strstr(pszUrl, "://") != NULL)
        return MPP_FALSE;
    /* No scheme present: treat it as a local path. This covers absolute
     * paths ("/a/b.mp4"), explicit relative paths ("./a.mp4", "../a.mp4")
     * and plain relative paths ("a.mp4", "dir/a.mp4"). */
    return MPP_TRUE;
}

const CHAR *Url_GetExtension(const CHAR *pszUrl) {
    /* Locate the extension within the path only, i.e. before any query ('?')
     * or fragment ('#'); otherwise "video.m3u8?token=a.b" would pick the dot
     * in the query and return "b". The returned pointer still points into the
     * original string, so a trailing query/fragment (if any) remains attached;
     * callers must compare with a query-aware bound (see ext_matches). */
    size_t pathLen = strcspn(pszUrl, "?#");
    const CHAR *pDot = NULL;
    size_t i;
    for (i = 0; i < pathLen; i++) {
        if (pszUrl[i] == '.')
            pDot = pszUrl + i;
    }
    if (pDot) {
        return pDot + 1;
    }
    return "";
}
