/* Copyright (C) 2026 SpacemiT (Beijing) Technology Co. Ltd. MIT license. */
#ifndef RTSP_SOCKET_H
#define RTSP_SOCKET_H
#include <arpa/inet.h>
#include <unistd.h>

/* Reserve the two adjacent ports before advertising either one in SETUP. */
static inline int RtspBindPair(int *rtp, int *rtcp, unsigned short ports[2]) {
    for (int i = 0; i < 32; ++i) {
        struct sockaddr_in local = {.sin_family = AF_INET};
        socklen_t size = sizeof(local);
        int first = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
        if (first < 0)
            return -1;
        if (bind(first, (struct sockaddr *)&local, size) || getsockname(first, (struct sockaddr *)&local, &size)) {
            close(first);
            return -1;
        }
        ports[0] = ntohs(local.sin_port);
        ports[1] = ports[0] + 1;
        if (!(ports[0] & 1)) {
            int second = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
            local.sin_port = htons(ports[1]);
            if (second >= 0 && !bind(second, (struct sockaddr *)&local, size)) {
                *rtp = first;
                *rtcp = second;
                return 0;
            }
            if (second >= 0)
                close(second);
        }
        close(first);
    }
    return -1;
}
#endif
