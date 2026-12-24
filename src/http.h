#ifndef DOUYIN_HTTP_H
#define DOUYIN_HTTP_H

#include <stddef.h>

#define HTTP_HDR_CHROME 0
#define HTTP_HDR_MINIMAL 1

typedef struct {
    char *body;
    size_t len;
    char *ttwid;
} http_body;

void http_body_free(http_body *b);
int http_get(const char *url, const char *cookie, const char *referer, const char *ua,
             const char *ua_version, int hdr_mode, http_body *out);

#endif
