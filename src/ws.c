#include "ws.h"

#include <openssl/ssl.h>
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

struct ws_conn {
    int fd;
    SSL_CTX *ctx;
    SSL *ssl;
    uint8_t *acc;
    size_t acc_len;
    size_t acc_cap;
    uint8_t *frag;
    size_t frag_len;
    size_t frag_cap;
    int frag_op;
};

static int tcp_connect(const char *host, const char *port) {
    struct addrinfo hints;
    struct addrinfo *res = NULL;
    struct addrinfo *it;
    int fd = -1;
    memset(&hints, 0, sizeof hints);
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_family = AF_UNSPEC;
    if (getaddrinfo(host, port, &hints, &res) != 0) {
        return -1;
    }
    for (it = res; it; it = it->ai_next) {
        fd = socket(it->ai_family, it->ai_socktype, it->ai_protocol);
        if (fd < 0) {
            continue;
        }
        if (connect(fd, it->ai_addr, it->ai_addrlen) == 0) {
            break;
        }
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    return fd;
}

static int parse_proxy(char *host, size_t host_n, char *port, size_t port_n) {
    const char *env = getenv("https_proxy");
    const char *p;
    const char *colon;
    const char *end;
    if (!env || !env[0]) {
        env = getenv("HTTPS_PROXY");
    }
    if (!env || !env[0]) {
        env = getenv("http_proxy");
    }
    if (!env || !env[0]) {
        env = getenv("HTTP_PROXY");
    }
    if (!env || !env[0]) {
        return 0;
    }
    p = strstr(env, "://");
    p = p ? p + 3 : env;
    end = strchr(p, '/');
    if (!end) {
        end = p + strlen(p);
    }
    colon = memchr(p, ':', (size_t)(end - p));
    if (!colon) {
        return -1;
    }
    if ((size_t)(colon - p) >= host_n || (size_t)(end - colon - 1) >= port_n) {
        return -1;
    }
    memcpy(host, p, (size_t)(colon - p));
    host[colon - p] = '\0';
    memcpy(port, colon + 1, (size_t)(end - colon - 1));
    port[end - colon - 1] = '\0';
    return 1;
}

static int proxy_connect(int fd, const char *host, const char *port) {
    char req[512];
    char buf[1024];
    size_t used = 0;
    int n = snprintf(req, sizeof req, "CONNECT %s:%s HTTP/1.1\r\nHost: %s:%s\r\n\r\n", host, port, host, port);
    if (n < 0 || send(fd, req, (size_t)n, 0) != n) {
        return -1;
    }
    while (used + 1 < sizeof buf) {
        ssize_t r = recv(fd, buf + used, sizeof buf - 1 - used, 0);
        if (r <= 0) {
            return -1;
        }
        used += (size_t)r;
        buf[used] = '\0';
        if (strstr(buf, "\r\n\r\n")) {
            return strncmp(buf, "HTTP/1.1 200", 12) == 0 || strncmp(buf, "HTTP/1.0 200", 12) == 0 ? 0 : -1;
        }
    }
    return -1;
}

static int b64(const uint8_t *in, size_t n, char *out, size_t out_n) {
    static const char tab[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t i = 0;
    size_t o = 0;
    while (i < n) {
        uint32_t v = (uint32_t)in[i++] << 16;
        int remain = 1;
        if (i < n) {
            v |= (uint32_t)in[i++] << 8;
            remain = 2;
        }
        if (i < n) {
            v |= in[i++];
            remain = 3;
        }
        if (o + 4 >= out_n) {
            return -1;
        }
        out[o++] = tab[(v >> 18) & 63];
        out[o++] = tab[(v >> 12) & 63];
        out[o++] = remain >= 2 ? tab[(v >> 6) & 63] : '=';
        out[o++] = remain == 3 ? tab[v & 63] : '=';
    }
    out[o] = '\0';
    return 0;
}

static int elapsed_ms(const struct timespec *start) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (int)((now.tv_sec - start->tv_sec) * 1000 + (now.tv_nsec - start->tv_nsec) / 1000000);
}

static int wait_fd(ws_conn *ws, short ev, int timeout_ms) {
    struct pollfd pfd;
    int pr;
    pfd.fd = ws->fd;
    pfd.events = ev;
    pr = poll(&pfd, 1, timeout_ms);
    if (pr == 0) {
        return 0;
    }
    if (pr < 0) {
        return errno == EINTR ? 0 : -1;
    }
    if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
        return -1;
    }
    return 1;
}

static int ssl_wait(ws_conn *ws, int err, int timeout_ms) {
    short ev = 0;
    if (err == SSL_ERROR_WANT_READ) {
        ev = POLLIN;
    } else if (err == SSL_ERROR_WANT_WRITE) {
        ev = POLLOUT;
    }
    if (!ev) {
        return -1;
    }
    return wait_fd(ws, ev, timeout_ms);
}

static int ssl_write_all(ws_conn *ws, const void *data, int len) {
    int off = 0;
    struct timespec start;
    clock_gettime(CLOCK_MONOTONIC, &start);
    while (off < len) {
        int w = SSL_write(ws->ssl, (const uint8_t *)data + off, len - off);
        int left;
        if (w > 0) {
            off += w;
            continue;
        }
        left = 10000 - elapsed_ms(&start);
        if (left <= 0 || ssl_wait(ws, SSL_get_error(ws->ssl, w), left) <= 0) {
            return -1;
        }
    }
    return 0;
}

static int ssl_read_some(ws_conn *ws, uint8_t *tmp, size_t tmp_n, int timeout_ms) {
    struct timespec start;
    clock_gettime(CLOCK_MONOTONIC, &start);
    for (;;) {
        int n = SSL_read(ws->ssl, tmp, (int)tmp_n);
        int left;
        if (n > 0) {
            return n;
        }
        left = timeout_ms - elapsed_ms(&start);
        if (left <= 0) {
            return 0;
        }
        left = ssl_wait(ws, SSL_get_error(ws->ssl, n), left);
        if (left < 0) {
            return -1;
        }
        if (left == 0) {
            return 0;
        }
    }
}

static int acc_add(ws_conn *ws, const uint8_t *p, size_t n) {
    if (ws->acc_len + n > ws->acc_cap) {
        size_t cap = ws->acc_cap ? ws->acc_cap : 4096;
        uint8_t *next;
        while (cap < ws->acc_len + n) {
            cap *= 2;
        }
        next = realloc(ws->acc, cap);
        if (!next) {
            return -1;
        }
        ws->acc = next;
        ws->acc_cap = cap;
    }
    memcpy(ws->acc + ws->acc_len, p, n);
    ws->acc_len += n;
    return 0;
}

static int parse_wss(const char *url, char *host, size_t host_n, char *path, size_t path_n) {
    const char *p;
    const char *slash;
    if (strncmp(url, "wss://", 6) != 0) {
        return -1;
    }
    p = url + 6;
    slash = strchr(p, '/');
    if (!slash) {
        return -1;
    }
    if ((size_t)(slash - p) >= host_n || strlen(slash) >= path_n) {
        return -1;
    }
    memcpy(host, p, (size_t)(slash - p));
    host[slash - p] = '\0';
    snprintf(path, path_n, "%s", slash);
    return 0;
}

int ws_connect(const char *wss_url, const char *cookie, const char *user_agent, ws_conn **out, char **fail) {
    char host[256];
    char path[16384];
    char phost[256];
    char pport[16];
    uint8_t rnd[16];
    char key[32];
    char req[20000];
    char hdr[8192];
    size_t hdr_len = 0;
    hdr[0] = '\0';
    FILE *urandom;
    int use_proxy;
    int nreq;
    ws_conn *ws;
    *out = NULL;
    *fail = NULL;
    if (parse_wss(wss_url, host, sizeof host, path, sizeof path) != 0) {
        *fail = strdup("弹幕地址无效");
        return -1;
    }
    urandom = fopen("/dev/urandom", "rb");
    if (!urandom || fread(rnd, 1, sizeof rnd, urandom) != sizeof rnd) {
        if (urandom) {
            fclose(urandom);
        }
        *fail = strdup("读取随机数失败");
        return -1;
    }
    fclose(urandom);
    if (b64(rnd, sizeof rnd, key, sizeof key) != 0) {
        return -1;
    }
    use_proxy = parse_proxy(phost, sizeof phost, pport, sizeof pport);
    ws = calloc(1, sizeof *ws);
    if (!ws) {
        return -1;
    }
    ws->fd = -1;
    ws->fd = use_proxy == 1 ? tcp_connect(phost, pport) : tcp_connect(host, "443");
    if (ws->fd < 0 || (use_proxy == 1 && proxy_connect(ws->fd, host, "443") != 0)) {
        *fail = strdup(use_proxy == 1 ? "通过代理连接直播服务器失败" : "连接直播服务器失败");
        ws_close(ws);
        return -1;
    }
    if (fcntl(ws->fd, F_SETFL, fcntl(ws->fd, F_GETFL, 0) | O_NONBLOCK) != 0) {
        *fail = strdup("设置连接超时失败");
        ws_close(ws);
        return -1;
    }
    SSL_library_init();
    ws->ctx = SSL_CTX_new(TLS_client_method());
    ws->ssl = ws->ctx ? SSL_new(ws->ctx) : NULL;
    if (!ws->ssl) {
        *fail = strdup("创建 TLS 连接失败");
        ws_close(ws);
        return -1;
    }
    SSL_set_fd(ws->ssl, ws->fd);
    SSL_set_tlsext_host_name(ws->ssl, host);
    {
        struct timespec start;
        clock_gettime(CLOCK_MONOTONIC, &start);
        for (;;) {
            int rc = SSL_connect(ws->ssl);
            int left;
            if (rc == 1) {
                break;
            }
            left = 15000 - elapsed_ms(&start);
            if (left <= 0 || ssl_wait(ws, SSL_get_error(ws->ssl, rc), left) <= 0) {
                *fail = strdup("TLS 握手失败");
                ws_close(ws);
                return -1;
            }
        }
    }
    nreq = snprintf(req, sizeof req,
                    "GET %s HTTP/1.1\r\n"
                    "Host: %s\r\n"
                    "Upgrade: websocket\r\n"
                    "Connection: Upgrade\r\n"
                    "Sec-WebSocket-Key: %s\r\n"
                    "Sec-WebSocket-Version: 13\r\n"
                    "Origin: https://www.douyin.com\r\n"
                    "Referer: https://www.douyin.com/\r\n"
                    "Accept-Language: zh-CN,zh;q=0.9\r\n"
                    "User-Agent: %s\r\n"
                    "Cookie: %s\r\n"
                    "\r\n",
                    path, host, key, user_agent, cookie);
    if (nreq < 0 || nreq >= (int)sizeof req || ssl_write_all(ws, req, nreq) != 0) {
        *fail = strdup("发送 WebSocket 握手失败");
        ws_close(ws);
        return -1;
    }
    while (!strstr(hdr, "\r\n\r\n")) {
        uint8_t tmp[1024];
        int n = ssl_read_some(ws, tmp, sizeof tmp, 15000);
        if (n <= 0 || hdr_len + (size_t)n >= sizeof hdr) {
            *fail = strdup("读取 WebSocket 握手响应失败");
            ws_close(ws);
            return -1;
        }
        memcpy(hdr + hdr_len, tmp, (size_t)n);
        hdr_len += (size_t)n;
        hdr[hdr_len] = '\0';
    }
    if (!strstr(hdr, " 101 ")) {
        char *msg = strstr(hdr, "Handshake-Msg:");
        char *status = strstr(hdr, "Handshake-Status:");
        char detail[256];
        snprintf(detail, sizeof detail, "握手被拒绝 %s %s",
                 status ? status : "", msg ? msg : hdr);
        for (nreq = 0; detail[nreq]; nreq++) {
            if (detail[nreq] == '\r' || detail[nreq] == '\n') {
                detail[nreq] = ' ';
            }
        }
        *fail = strdup(detail);
        ws_close(ws);
        if (strstr(hdr, "DEVICE_BLOCKED") || strstr(detail, "DEVICE_BLOCKED")) {
            return -2;
        }
        return -1;
    }
    {
        char *body = strstr(hdr, "\r\n\r\n");
        size_t skip = (size_t)(body + 4 - hdr);
        if (hdr_len > skip && acc_add(ws, (uint8_t *)hdr + skip, hdr_len - skip) != 0) {
            ws_close(ws);
            return -1;
        }
    }
    *out = ws;
    return 0;
}

void ws_close(ws_conn *ws) {
    if (!ws) {
        return;
    }
    if (ws->ssl) {
        SSL_shutdown(ws->ssl);
        SSL_free(ws->ssl);
    }
    if (ws->ctx) {
        SSL_CTX_free(ws->ctx);
    }
    if (ws->fd >= 0) {
        close(ws->fd);
    }
    free(ws->acc);
    free(ws->frag);
    free(ws);
}

int ws_send_binary(ws_conn *ws, const uint8_t *data, size_t n) {
    uint8_t hdr[14];
    uint8_t mask[4];
    uint8_t *frame;
    size_t hlen = 0;
    size_t i;
    FILE *urandom = fopen("/dev/urandom", "rb");
    int wr;
    if (!urandom || fread(mask, 1, 4, urandom) != 4) {
        if (urandom) {
            fclose(urandom);
        }
        return -1;
    }
    fclose(urandom);
    hdr[hlen++] = 0x82;
    if (n < 126) {
        hdr[hlen++] = 0x80 | (uint8_t)n;
    } else if (n <= 65535) {
        hdr[hlen++] = 0x80 | 126;
        hdr[hlen++] = (uint8_t)(n >> 8);
        hdr[hlen++] = (uint8_t)n;
    } else {
        hdr[hlen++] = 0x80 | 127;
        for (i = 0; i < 8; i++) {
            hdr[hlen++] = (uint8_t)(n >> (56 - 8 * i));
        }
    }
    memcpy(hdr + hlen, mask, 4);
    hlen += 4;
    frame = malloc(hlen + n);
    if (!frame) {
        return -1;
    }
    memcpy(frame, hdr, hlen);
    for (i = 0; i < n; i++) {
        frame[hlen + i] = data[i] ^ mask[i & 3];
    }
    wr = ssl_write_all(ws, frame, (int)(hlen + n));
    free(frame);
    return wr;
}

static int append_frag(ws_conn *ws, const uint8_t *p, size_t n) {
    size_t cap = ws->frag_cap ? ws->frag_cap : 4096;
    uint8_t *next;
    while (cap < ws->frag_len + n + 1) {
        cap *= 2;
    }
    if (cap != ws->frag_cap) {
        next = realloc(ws->frag, cap);
        if (!next) {
            return -1;
        }
        ws->frag = next;
        ws->frag_cap = cap;
    }
    if (n) {
        memcpy(ws->frag + ws->frag_len, p, n);
    }
    ws->frag_len += n;
    ws->frag[ws->frag_len] = '\0';
    return 0;
}

static int take_frame(ws_conn *ws, int *opcode, uint8_t **data, size_t *n) {
    for (;;) {
        uint64_t len;
        size_t need;
        size_t i;
        uint8_t *payload;
        int fin;
        int op;
        if (ws->acc_len < 2) {
            return 0;
        }
        len = ws->acc[1] & 0x7f;
        need = 2;
        if (len == 126) {
            need += 2;
        } else if (len == 127) {
            need += 8;
        }
        if (ws->acc[1] & 0x80) {
            need += 4;
        }
        if (ws->acc_len < need) {
            return 0;
        }
        if ((ws->acc[1] & 0x7f) == 126) {
            len = ((uint64_t)ws->acc[2] << 8) | ws->acc[3];
        } else if ((ws->acc[1] & 0x7f) == 127) {
            len = 0;
            for (i = 0; i < 8; i++) {
                len = (len << 8) | ws->acc[2 + i];
            }
        }
        if (len > 4 * 1024 * 1024) {
            return -1;
        }
        need += (size_t)len;
        if (ws->acc_len < need) {
            return 0;
        }
        fin = (ws->acc[0] & 0x80) != 0;
        op = ws->acc[0] & 0x0f;
        payload = malloc((size_t)len + 1);
        if (!payload) {
            return -1;
        }
        memcpy(payload, ws->acc + (need - (size_t)len), (size_t)len);
        payload[len] = '\0';
        if (ws->acc[1] & 0x80) {
            const uint8_t *mask = ws->acc + (need - (size_t)len - 4);
            for (i = 0; i < len; i++) {
                payload[i] ^= mask[i & 3];
            }
        }
        memmove(ws->acc, ws->acc + need, ws->acc_len - need);
        ws->acc_len -= need;
        if (op == 0x8 || op == 0x9 || op == 0xA) {
            *opcode = op;
            *data = payload;
            *n = (size_t)len;
            return 1;
        }
        if (op != 0) {
            free(ws->frag);
            ws->frag = payload;
            ws->frag_len = (size_t)len;
            ws->frag_cap = (size_t)len + 1;
            ws->frag_op = op;
        } else if (append_frag(ws, payload, (size_t)len) != 0) {
            free(payload);
            return -1;
        } else {
            free(payload);
        }
        if (!fin) {
            continue;
        }
        *opcode = ws->frag_op;
        *data = ws->frag;
        *n = ws->frag_len;
        ws->frag = NULL;
        ws->frag_len = 0;
        ws->frag_cap = 0;
        return 1;
    }
}

static int send_pong(ws_conn *ws, const uint8_t *data, size_t n) {
    uint8_t hdr[14];
    uint8_t mask[4];
    uint8_t *frame;
    size_t hlen = 2;
    size_t i;
    FILE *urandom = fopen("/dev/urandom", "rb");
    int rc;
    if (!urandom || fread(mask, 1, 4, urandom) != 4) {
        if (urandom) {
            fclose(urandom);
        }
        return -1;
    }
    fclose(urandom);
    hdr[0] = 0x8A;
    hdr[1] = 0x80 | (uint8_t)(n < 126 ? n : 126);
    if (n >= 126) {
        return -1;
    }
    memcpy(hdr + hlen, mask, 4);
    hlen += 4;
    frame = malloc(hlen + n);
    if (!frame) {
        return -1;
    }
    memcpy(frame, hdr, hlen);
    for (i = 0; i < n; i++) {
        frame[hlen + i] = data[i] ^ mask[i & 3];
    }
    rc = ssl_write_all(ws, frame, (int)(hlen + n));
    free(frame);
    return rc;
}

int ws_recv(ws_conn *ws, int timeout_ms, int *opcode, uint8_t **data, size_t *n) {
    struct timespec start;
    uint8_t tmp[8192];
    clock_gettime(CLOCK_MONOTONIC, &start);
    for (;;) {
        int ready = take_frame(ws, opcode, data, n);
        int left;
        int got;
        if (ready < 0) {
            return -1;
        }
        if (ready > 0) {
            if (*opcode == 0x9) {
                int pr = send_pong(ws, *data, *n);
                free(*data);
                *data = NULL;
                if (pr != 0) {
                    return -1;
                }
                continue;
            }
            return 1;
        }
        left = timeout_ms - elapsed_ms(&start);
        if (left <= 0) {
            return 0;
        }
        got = ssl_read_some(ws, tmp, sizeof tmp, left);
        if (got < 0) {
            return -1;
        }
        if (got == 0) {
            return 0;
        }
        if (acc_add(ws, tmp, (size_t)got) != 0) {
            return -1;
        }
    }
}
