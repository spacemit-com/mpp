/*
 * Copyright (C) 2026 SpacemiT (Beijing) Technology Co. Ltd.
 * MIT license.
 */

#include "http_client.h"
#include "socket_utils.h"
#include "url_parser.h"
#include "http-client.h"
#include "http-transport.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>

struct _HttpClient {
    struct http_transport_t transport;
    http_client_t *http;
    int fd;
    int status;
    U8 buffer[16384];
};

static void *connect_http(struct http_transport_t *transport, const char *scheme, const char *host, int port) {
    HttpClient *client = transport->priv;
    int timeout = transport->connect_timeout;
    client->fd = Socket_TcpConnect(host, port, timeout);
    if (client->fd < 0)
        return NULL;
    if (Socket_SetSendTimeout(client->fd, timeout) || Socket_SetRecvTimeout(client->fd, timeout)) {
        Socket_Close(client->fd);
        return NULL;
    }
    return client;
}

static int close_http(void *param) {
    HttpClient *client = param;
    Socket_Close(client->fd);
    return 0;
}

static int send_http(void *param, const char *request, int len, const void *body, int bytes,
    void (*sent)(void *, int), void *arg) {
    HttpClient *client = param;
    if (bytes || Socket_SendAll(client->fd, (const U8 *)request, len) != len)
        return -EIO;
    sent(arg, 0);
    return 0;
}

static int recv_http(void *param, void (*received)(void *, int, const void *, int), void *arg) {
    HttpClient *client = param;
    ssize_t n;
    do {
        n = recv(client->fd, client->buffer, sizeof(client->buffer), 0);
    } while (n < 0 && errno == EINTR);
    if (n < 0)
        return -errno;
    received(arg, 0, client->buffer, n);
    return 0;
}

static void on_response(void *param, int error, int status, int64_t length) {
    HttpClient *client = param;
    client->status = error ? 0 : status;
}

HttpClient *HttpClient_Open(const CHAR *url, U32 timeout) {
    static const struct http_header_t headers[] = {{"Connection", "close"}};
    UrlInfo addr;
    if (Url_Parse(url, &addr) || strcasecmp(addr.szScheme, "http"))
        return NULL;
    HttpClient *client = calloc(1, sizeof(*client));
    if (!client)
        return NULL;
    client->transport = (struct http_transport_t){
        .priv = client, .connect_timeout = timeout ? timeout : 5000,
        .connect = connect_http, .close = close_http, .send = send_http, .recv = recv_http,
    };
    client->http = http_client_create(&client->transport, "http", addr.szHost, addr.u16Port);
    if (!client->http || http_client_get(client->http, addr.szPath, headers, 1, on_response, client) ||
        client->status != 200) {
        HttpClient_Close(client);
        return NULL;
    }
    return client;
}

static void on_read(void *param, int error, void *data, size_t bytes) {
    int *result = param;
    *result = error ? -1 : (int)bytes;
}

/* flv_reader requires an entire header or tag, even across HTTP chunks. */
int HttpClient_Read(void *param, void *data, int bytes) {
    HttpClient *client = param;
    int result = -1;
    if (!bytes)
        return 0;
    if (bytes < 0 || http_client_read(client->http, data, bytes, HTTP_READ_FLAGS_WHOLE, on_read, &result))
        return -1;
    return result;
}

void HttpClient_Close(HttpClient *client) {
    if (client && client->http)
        http_client_destroy(client->http);
    free(client);
}
