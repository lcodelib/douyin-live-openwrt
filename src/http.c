#include "http.h"

#include <curl/curl.h>
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

void http_body_free(http_body *b) {
    free(b->body);
    free(b->ttwid);
    b->body = NULL;
    b->ttwid = NULL;
    b->len = 0;
}

static size_t write_body(char *ptr, size_t size, size_t nmemb, void *userdata) {
    http_body *b = userdata;
    size_t n = size * nmemb;
    char *next = realloc(b->body, b->len + n + 1);
    if (!next) {
        return 0;
    }
    b->body = next;
    memcpy(b->body + b->len, ptr, n);
    b->len += n;
    b->body[b->len] = '\0';
    return n;
}

static size_t write_header(char *ptr, size_t size, size_t nmemb, void *userdata) {
    http_body *b = userdata;
    size_t n = size * nmemb;
    const char *key = "ttwid=";
    char *line = malloc(n + 1);
    char *p;
    if (!line) {
        return 0;
    }
    memcpy(line, ptr, n);
    line[n] = '\0';
    for (p = line; *p; p++) {
        *p = (char)tolower((unsigned char)*p);
    }
    p = strstr(line, key);
    if (p && !b->ttwid) {
        char *start = (char *)ptr + (p - line) + strlen(key);
        char *end = start;
        size_t len;
        while (*end && *end != ';' && *end != '\r' && *end != '\n') {
            end++;
        }
        len = (size_t)(end - start);
        b->ttwid = malloc(len + 1);
        if (b->ttwid) {
            memcpy(b->ttwid, start, len);
            b->ttwid[len] = '\0';
        }
    }
    free(line);
    return n;
}

static const char *ca_bundle(void) {
    static const char *paths[] = {
        "/etc/ssl/certs/ca-certificates.crt",
        "/etc/ssl/cert.pem",
        NULL,
    };
    int i;
    for (i = 0; paths[i]; i++) {
        if (access(paths[i], R_OK) == 0) {
            return paths[i];
        }
    }
    return NULL;
}

static int ssl_verify_failed(CURLcode rc) {
    return rc == CURLE_PEER_FAILED_VERIFICATION || rc == CURLE_SSL_CACERT_BADFILE ||
           rc == CURLE_SSL_CERTPROBLEM;
}

static struct curl_slist *append_header(struct curl_slist *headers, const char *line) {
    struct curl_slist *next = curl_slist_append(headers, line);
    return next ? next : headers;
}

static struct curl_slist *build_headers(const char *ua, const char *ua_version, const char *referer,
                                        int hdr_mode) {
    struct curl_slist *headers = NULL;
    char line[320];
    (void)ua_version;
    snprintf(line, sizeof line, "User-Agent: %s", ua && ua[0] ? ua : "Mozilla/5.0");
    headers = append_header(headers, line);
    if (hdr_mode == HTTP_HDR_MINIMAL) {
        headers = append_header(headers, "Accept: text/html,application/xhtml+xml,application/xml;q=0.9,*/*;q=0.8");
        headers = append_header(headers, "Accept-Language: zh-CN,zh;q=0.9");
    } else {
        headers = append_header(headers, "Accept: */*");
        headers = append_header(headers, "Accept-Language: zh-CN,zh;q=0.9");
    }
    if (referer && referer[0]) {
        snprintf(line, sizeof line, "Referer: %s", referer);
        headers = append_header(headers, line);
    }
    return headers;
}

int http_get(const char *url, const char *cookie, const char *referer, const char *ua,
             const char *ua_version, int hdr_mode, http_body *out) {
    CURL *curl;
    CURLcode rc;
    long status = 0;
    const char *ca;
    struct curl_slist *headers;
    memset(out, 0, sizeof *out);
    curl = curl_easy_init();
    if (!curl) {
        return -1;
    }
    headers = build_headers(ua, ua_version, referer, hdr_mode);
    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 20L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_body);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, out);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, write_header);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, out);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");
    ca = ca_bundle();
    if (ca) {
        curl_easy_setopt(curl, CURLOPT_CAINFO, ca);
    } else {
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);
    }
    if (cookie && cookie[0]) {
        curl_easy_setopt(curl, CURLOPT_COOKIE, cookie);
    }
    rc = curl_easy_perform(curl);
    if (ssl_verify_failed(rc)) {
        fprintf(stderr, "证书校验失败(%s)，改为不校验后重试\n", curl_easy_strerror(rc));
        http_body_free(out);
        memset(out, 0, sizeof *out);
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);
        rc = curl_easy_perform(curl);
    }
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    curl_easy_cleanup(curl);
    curl_slist_free_all(headers);
    if (rc != CURLE_OK || status < 200 || status >= 300) {
        fprintf(stderr, "HTTP 请求失败: %s", curl_easy_strerror(rc));
        if (rc == CURLE_OK) {
            fprintf(stderr, "，状态 %ld", status);
        }
        fprintf(stderr, "\n");
        http_body_free(out);
        return -1;
    }
    if (!out->body) {
        out->body = calloc(1, 1);
        if (!out->body) {
            return -1;
        }
    }
    return 0;
}
