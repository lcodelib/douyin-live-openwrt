#include "http.h"
#include "pb.h"
#include "service.h"
#include "sign.h"
#include "ws.h"

#include <curl/curl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <zlib.h>

#ifndef DEFAULT_SIGN_JS
#define DEFAULT_SIGN_JS "/home/max/DouyinBarrage/sign.js"
#endif

#define CAP_RETRY 0
#define CAP_OFFLINE 1
#define CAP_DROPPED 2
#define CAP_BLOCKED 3
#define CAP_SIGN_FAIL 4
#define UA_SWITCH_SEC 8
#define RECONNECT_BASE 8
#define RECONNECT_MAX 120

#define MATE_REFERER "https://www.douyin.com/"
#define MATE_QUERY \
    "aid=2079&app_name=webcast_mate&device_platform=windows&live_id=1" \
    "&version_code=2.2.9&webcast_sdk_version=1520&resolution=1920*1080" \
    "&os_version=10.0.19043&language=zh&channel=online&ac=wifi"

static const char *USER_AGENTS[] = {
    "Mozilla/5.0 (Windows NT 10.0; WOW64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/132.0.0.0 Safari/537.36",
    "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/131.0.0.0 Safari/537.36",
    "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/130.0.0.0 Safari/537.36",
    "Mozilla/5.0 (Windows NT 6.1; WOW64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/50.0.2661.87 Safari/537.36",
};
#define UA_COUNT ((int)(sizeof USER_AGENTS / sizeof USER_AGENTS[0]))

static char g_ua[192];
static char g_ua_version[32];
static time_t g_last_ua_switch;
static char g_ttwid[1024];
static int g_ttwid_refresh;
static char g_device_id[24];

static int cookie_value(const char *cookie, const char *key, char *out, size_t n);

static void rand_digits(char *out, int n) {
    FILE *f = fopen("/dev/urandom", "rb");
    int i;
    for (i = 0; i < n; i++) {
        unsigned char b = 0;
        if (!f || fread(&b, 1, 1, f) != 1) {
            b = (unsigned char)(rand() & 0xff);
        }
        out[i] = (char)('0' + (b % 10));
    }
    if (out[0] == '0') {
        out[0] = '1';
    }
    out[n] = '\0';
    if (f) {
        fclose(f);
    }
}

static char *ms_token(void) {
    static const char tab[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/=";
    char *s = malloc(185);
    FILE *f = fopen("/dev/urandom", "rb");
    int i;
    if (!s) {
        if (f) {
            fclose(f);
        }
        return NULL;
    }
    for (i = 0; i < 182; i++) {
        unsigned char b = 0;
        if (!f || fread(&b, 1, 1, f) != 1) {
            b = (unsigned char)(rand() & 0xff);
        }
        s[i] = tab[b % (sizeof tab - 1)];
    }
    memcpy(s + 182, "=_", 3);
    if (f) {
        fclose(f);
    }
    return s;
}

static int json_str(const char *body, const char *key, char *out, size_t out_n) {
    char pat[64];
    const char *p;
    size_t n = 0;
    snprintf(pat, sizeof pat, "\"%s\":\"", key);
    p = strstr(body, pat);
    if (!p) {
        snprintf(pat, sizeof pat, "\"%s\": \"", key);
        p = strstr(body, pat);
    }
    if (!p) {
        return -1;
    }
    p += strlen(pat);
    while (*p && *p != '"' && n + 1 < out_n) {
        if (*p == '\\' && p[1]) {
            p++;
        }
        out[n++] = *p++;
    }
    out[n] = '\0';
    return *p == '"' ? 0 : -1;
}

static int escaped_str_after(const char *body, const char *anchor, const char *key, char *out, size_t out_n) {
    const char *p = anchor ? strstr(body, anchor) : body;
    char pat[80];
    size_t n = 0;
    if (!p) {
        return -1;
    }
    snprintf(pat, sizeof pat, "\\\"%s\\\":\\\"", key);
    p = strstr(p, pat);
    if (!p) {
        return -1;
    }
    p += strlen(pat);
    while (*p && !(p[0] == '\\' && p[1] == '"') && n + 1 < out_n) {
        if (p[0] == '\\' && p[1]) {
            p++;
        }
        out[n++] = *p++;
    }
    out[n] = '\0';
    return n ? 0 : -1;
}

static int escaped_int_after(const char *body, const char *anchor, const char *key) {
    const char *p = anchor ? strstr(body, anchor) : body;
    char pat[80];
    if (!p) {
        return -1;
    }
    snprintf(pat, sizeof pat, "\\\"%s\\\":", key);
    p = strstr(p, pat);
    if (!p) {
        return -1;
    }
    p += strlen(pat);
    return atoi(p);
}

static int parse_page_room(const char *body, char *room_id, size_t room_n, int *status,
                           char *anchor, size_t anchor_n, char *title, size_t title_n) {
    const char *store;
    if (!body) {
        return -1;
    }
    store = strstr(body, "roomStore");
    if (!store) {
        store = body;
    }
    if (escaped_str_after(store, "\\\"room\\\":", "id_str", room_id, room_n) != 0 &&
        escaped_str_after(store, "roomInfo", "id_str", room_id, room_n) != 0) {
        return -1;
    }
    *status = escaped_int_after(store, room_id, "status");
    anchor[0] = title[0] = '\0';
    escaped_str_after(store, room_id, "title", title, title_n);
    escaped_str_after(store, "\\\"owner\\\":", "nickname", anchor, anchor_n);
    return room_id[0] ? 0 : -1;
}

static int json_int_after(const char *body, const char *anchor, const char *key) {
    const char *p = anchor ? strstr(body, anchor) : body;
    char pat[64];
    if (!p) {
        p = body;
    }
    snprintf(pat, sizeof pat, "\"%s\":", key);
    p = strstr(p, pat);
    if (!p) {
        return -1;
    }
    p += strlen(pat);
    while (*p == ' ') {
        p++;
    }
    return atoi(p);
}

static int gunzip(const uint8_t *in, size_t n, uint8_t **out, size_t *out_n) {
    z_stream strm;
    size_t cap = n * 4 + 64;
    int rc;
    memset(&strm, 0, sizeof strm);
    *out = malloc(cap);
    if (!*out) {
        return -1;
    }
    strm.next_in = (Bytef *)in;
    strm.avail_in = (uInt)n;
    if (inflateInit2(&strm, 16 + MAX_WBITS) != Z_OK) {
        free(*out);
        return -1;
    }
    for (;;) {
        strm.next_out = *out + strm.total_out;
        strm.avail_out = (uInt)(cap - strm.total_out);
        rc = inflate(&strm, Z_NO_FLUSH);
        if (rc == Z_STREAM_END) {
            break;
        }
        if (rc != Z_OK) {
            inflateEnd(&strm);
            free(*out);
            return -1;
        }
        if (strm.avail_out == 0) {
            cap *= 2;
            uint8_t *next = realloc(*out, cap);
            if (!next) {
                inflateEnd(&strm);
                free(*out);
                return -1;
            }
            *out = next;
        }
    }
    *out_n = strm.total_out;
    inflateEnd(&strm);
    return 0;
}

static unsigned rand_u32(void) {
    unsigned v = 0;
    FILE *f = fopen("/dev/urandom", "rb");
    if (!f || fread(&v, 1, sizeof v, f) != sizeof v) {
        v = (unsigned)rand();
    }
    if (f) {
        fclose(f);
    }
    return v;
}

static void extract_ua_version(const char *ua, char *out, size_t n) {
    const char *p = ua ? strstr(ua, "Chrome/") : NULL;
    size_t i = 0;
    if (!p) {
        snprintf(out, n, "Chrome/132.0.0.0");
        return;
    }
    while (p[i] && p[i] != ' ' && i + 1 < n) {
        out[i] = p[i];
        i++;
    }
    out[i] = '\0';
}

static void set_ua(const char *ua) {
    snprintf(g_ua, sizeof g_ua, "%s", ua);
    extract_ua_version(g_ua, g_ua_version, sizeof g_ua_version);
}

static void pick_ua(void) {
    set_ua(USER_AGENTS[rand_u32() % (unsigned)UA_COUNT]);
}

static void rotate_ua(void) {
    time_t now = time(NULL);
    int i;
    int pick;
    int seen = 0;
    if (g_last_ua_switch && now - g_last_ua_switch < UA_SWITCH_SEC) {
        return;
    }
    pick = (int)(rand_u32() % (unsigned)(UA_COUNT - 1));
    for (i = 0; i < UA_COUNT; i++) {
        if (strcmp(USER_AGENTS[i], g_ua) == 0) {
            continue;
        }
        if (seen == pick) {
            printf("重连前更换 User-Agent\n");
            fflush(stdout);
            set_ua(USER_AGENTS[i]);
            g_last_ua_switch = now;
            return;
        }
        seen++;
    }
}

static int contains_ci(const char *hay, const char *needle) {
    size_t nlen;
    size_t i;
    if (!hay || !needle || !needle[0]) {
        return 0;
    }
    nlen = strlen(needle);
    for (; *hay; hay++) {
        for (i = 0; i < nlen; i++) {
            unsigned char a = (unsigned char)hay[i];
            unsigned char b = (unsigned char)needle[i];
            if (!hay[i]) {
                return 0;
            }
            if (a >= 'A' && a <= 'Z') {
                a = (unsigned char)(a - 'A' + 'a');
            }
            if (b >= 'A' && b <= 'Z') {
                b = (unsigned char)(b - 'A' + 'a');
            }
            if (a != b) {
                break;
            }
        }
        if (i == nlen) {
            return 1;
        }
    }
    return 0;
}

static int json_true_after(const char *body, const char *anchor, const char *key) {
    const char *p = anchor ? strstr(body, anchor) : body;
    char pat[64];
    if (!p) {
        return 0;
    }
    snprintf(pat, sizeof pat, "%s", key);
    p = strstr(p, pat);
    if (!p) {
        return 0;
    }
    p += strlen(pat);
    while (*p && *p != 't' && *p != 'f' && *p != 'T' && *p != 'F') {
        p++;
    }
    return strncmp(p, "true", 4) == 0 || strncmp(p, "True", 4) == 0;
}

static void parse_login_state(const char *body, int *is_login, char *nick, size_t nick_n) {
    const char *p;
    *is_login = 0;
    nick[0] = '\0';
    if (!body) {
        return;
    }
    p = strstr(body, "defaultHeaderUserInfo");
    if (!p) {
        return;
    }
    *is_login = json_true_after(body, "defaultHeaderUserInfo", "isLogin");
    if (json_str(p, "nickname", nick, nick_n) != 0) {
        nick[0] = '\0';
    }
}

static void log_login_state(const char *ident, int is_login, const char *nick) {
    int has_session = cookie_value(ident, "sessionid", (char[8]){0}, 8) == 0 ||
                      cookie_value(ident, "sessionid_ss", (char[8]){0}, 8) == 0;
    if (is_login) {
        printf("登录态有效%s%s\n", nick && nick[0] ? "，账号 " : "", nick && nick[0] ? nick : "");
    } else if (has_session) {
        printf("Cookie 中有 sessionid，但页面显示未登录，Cookie 可能已过期\n");
    } else if (ident && ident[0]) {
        printf("已配置 Cookie，但没有登录凭证，按游客连接\n");
    } else {
        printf("未配置登录 Cookie，按游客连接\n");
    }
    fflush(stdout);
}

static int reconnect_delay_ms(int reconnect_count) {
    int shift = reconnect_count > 1 ? reconnect_count - 1 : 0;
    int delay;
    if (shift > 6) {
        shift = 6;
    }
    delay = RECONNECT_BASE * (1 << shift);
    if (delay > RECONNECT_MAX) {
        delay = RECONNECT_MAX;
    }
    return delay * 1000 + (int)(rand_u32() % 2001);
}

static int build_wss(const char *room_id, const char *uid, const char *cursor, const char *internal_ext,
                      const char *signature, const char *push_server, const char *route_params,
                      const char *ua_version, char **url) {
    char browser[128];
    int n;
    char *buf;
    const char *src = ua_version && ua_version[0] ? ua_version : "Chrome/131.0.0.0";
    size_t i = 0;
    size_t o = 0;
    while (src[i] && o + 3 < sizeof browser) {
        if ((src[i] >= 'A' && src[i] <= 'Z') || (src[i] >= 'a' && src[i] <= 'z') ||
            (src[i] >= '0' && src[i] <= '9') || src[i] == '.' || src[i] == '_' || src[i] == '-') {
            browser[o++] = src[i++];
        } else {
            snprintf(browser + o, sizeof browser - o, "%%%02X", (unsigned char)src[i]);
            o += 3;
            i++;
        }
    }
    browser[o] = '\0';
    const char *base = (push_server && strncmp(push_server, "wss://", 6) == 0)
                           ? push_server
                           : "wss://webcast100-ws-web-hl.douyin.com/webcast/im/push/v2/";
    const char *join = strchr(base, '?') ? "&" : "?";
    const char *route = (route_params && route_params[0]) ? route_params : "";
    const char *route_join = route[0] ? "&" : "";
    buf = malloc(32768);
    if (!buf) {
        return -1;
    }
    n = snprintf(buf, 32768,
                 "%s%s"
                 MATE_QUERY
                 "&device_id=%s"
                 "&compress=gzip&cookie_enabled=true"
                 "&browser_language=zh-CN&browser_platform=Win32&browser_name=Mozilla"
                 "&browser_version=%s&browser_online=true&tz_name=Asia/Shanghai"
                 "&cursor=%s&internal_ext=%s&host=https://live.douyin.com"
                 "&did_rule=3&endpoint=live_pc&support_wrds=1"
                 "&user_unique_id=%s&im_path=/webcast/im/fetch/&identity=audience"
                 "&need_persist_msg_count=15&insert_task_id=&live_reason=&room_id=%s"
                 "&heartbeatDuration=0&signature=%s%s%s",
                 base, join, g_device_id, browser, cursor, internal_ext, uid, room_id, signature, route_join, route);
    if (n < 0 || n >= 32768) {
        free(buf);
        return -1;
    }
    *url = buf;
    return 0;
}

static int cookie_value(const char *cookie, const char *key, char *out, size_t n) {
    size_t klen = strlen(key);
    const char *p = cookie ? cookie : "";
    while (*p) {
        size_t i = 0;
        while (*p == ' ' || *p == ';') {
            p++;
        }
        if (strncmp(p, key, klen) == 0 && p[klen] == '=') {
            p += klen + 1;
            while (*p && *p != ';' && i + 1 < n) {
                out[i++] = *p++;
            }
            while (i > 0 && out[i - 1] == ' ') {
                i--;
            }
            out[i] = '\0';
            return out[0] ? 0 : -1;
        }
        p = strchr(p, ';');
        if (!p) {
            break;
        }
    }
    return -1;
}

static char *join_cookie(const char *ident, const char *ttwid) {
    char *out;
    size_t n;
    if (!ident || !ident[0]) {
        out = malloc(strlen(ttwid) + 8);
        if (out) {
            sprintf(out, "ttwid=%s", ttwid);
        }
        return out;
    }
    if (cookie_value(ident, "ttwid", (char[8]){0}, 8) == 0 || !ttwid || !ttwid[0]) {
        return strdup(ident);
    }
    n = strlen(ident) + strlen(ttwid) + 16;
    out = malloc(n);
    if (out) {
        snprintf(out, n, "%s; ttwid=%s", ident, ttwid);
    }
    return out;
}

static void emit_line(const char *nick, const char *uid, const char *text, int level) {
    const char *who = nick && nick[0] ? nick : "?";
    if (!text || !text[0] || !service_allow_chat(uid, nick, text, level, 0)) {
        return;
    }
    printf("[弹幕] Lv%d %s: %s\n", level, who, text);
    fflush(stdout);
    service_add_chat(nick, text, level, 0);
}

static void print_chat(pb_view payload) {
    char *nick = NULL;
    char *content = NULL;
    char *uid = NULL;
    int level = 0;
    if (pb_chat_text(payload, &nick, &content, &uid, &level) == 0) {
        emit_line(nick, uid, content, level);
    }
    free(nick);
    free(content);
    free(uid);
}

static void print_gift(pb_view payload) {
    char *nick = NULL;
    char *uid = NULL;
    char *name = NULL;
    char text[180];
    int level = 0;
    int repeat_end = 0;
    int n;
    int added;
    unsigned long long count = 1;
    unsigned long long diamond = 0;
    unsigned long long total;
    if (pb_gift_text(payload, &nick, &uid, &level, &name, &count, &diamond, &repeat_end) != 0 || !name || !name[0]) {
        free(nick);
        free(uid);
        free(name);
        return;
    }
    (void)repeat_end;
    total = diamond * (count ? count : 1);
    if (total > 0) {
        n = snprintf(text, sizeof text, "送出 %s x%llu（%llu钻石）", name, count, total);
    } else {
        n = snprintf(text, sizeof text, "送出 %s x%llu", name, count);
    }
    if (n > 0) {
        added = service_add_gift(uid, nick, name, text, level, count);
        if (added == 1) {
            printf("[礼物] Lv%d %s: %s\n", level, nick && nick[0] ? nick : "?", text);
            fflush(stdout);
        }
    }
    free(nick);
    free(uid);
    free(name);
}

static void print_message(const char *method, pb_view payload) {
    pb_view nested;
    if (!method) {
        return;
    }
    if (strcmp(method, "WebcastChatMessage") == 0) {
        print_chat(payload);
    } else if (strcmp(method, "WebcastGiftMessage") == 0) {
        print_gift(payload);
    } else if (strcmp(method, "WebcastBindingGiftMessage") == 0 && pb_binding_gift(payload, &nested) == 0) {
        print_gift(nested);
    }
}

static int send_hb(ws_conn *ws) {
    pb_buf buf;
    int rc;
    pb_buf_init(&buf);
    rc = pb_put_bytes_field(&buf, 7, "hb", 2);
    if (rc == 0) {
        rc = ws_send_binary(ws, buf.data, buf.len);
    }
    pb_buf_free(&buf);
    return rc;
}

static int send_ack(ws_conn *ws, uint64_t log_id, const char *internal_ext) {
    pb_buf buf;
    int rc;
    pb_buf_init(&buf);
    rc = pb_put_varint_field(&buf, 2, log_id);
    if (rc == 0) {
        rc = pb_put_bytes_field(&buf, 7, "ack", 3);
    }
    if (rc == 0 && internal_ext) {
        rc = pb_put_bytes_field(&buf, 8, internal_ext, strlen(internal_ext));
    }
    if (rc == 0) {
        rc = ws_send_binary(ws, buf.data, buf.len);
    }
    pb_buf_free(&buf);
    return rc;
}

static void handle_frame(ws_conn *ws, const uint8_t *data, size_t n) {
    pb_frame frame;
    uint8_t *raw = NULL;
    size_t raw_n = 0;
    pb_response resp;
    size_t i;
    if (pb_parse_frame(data, n, &frame) != 0) {
        return;
    }
    if (frame.payload_type && strcmp(frame.payload_type, "hb") == 0) {
        pb_frame_clear(&frame);
        return;
    }
    if (!frame.payload.n) {
        pb_frame_clear(&frame);
        return;
    }
    if (gunzip(frame.payload.p, frame.payload.n, &raw, &raw_n) != 0) {
        pb_frame_clear(&frame);
        return;
    }
    if (pb_parse_response(raw, raw_n, &resp) != 0) {
        free(raw);
        pb_frame_clear(&frame);
        return;
    }
    if (resp.need_ack) {
        send_ack(ws, frame.log_id, resp.internal_ext ? resp.internal_ext : "");
    }
    for (i = 0; i < resp.count; i++) {
        if (resp.items[i].method) {
            print_message(resp.items[i].method, resp.items[i].payload);
        }
    }
    pb_response_clear(&resp);
    free(raw);
    pb_frame_clear(&frame);
}

static void sleep_until_change(unsigned gen, int seconds) {
    int i;
    for (i = 0; i < seconds; i++) {
        if (service_generation() != gen) {
            return;
        }
        sleep(1);
    }
}

static void sleep_until_change_ms(unsigned gen, int ms) {
    while (ms > 0) {
        int slice = ms > 200 ? 200 : ms;
        if (service_generation() != gen) {
            return;
        }
        usleep((useconds_t)slice * 1000);
        ms -= slice;
    }
}

static int capture_once(const char *rid, const char *sign_js, unsigned gen) {
    char *cookie = NULL;
    char referer[128];
    char enter_url[1024];
    char fetch_url[4096];
    char uid[24];
    char r1[24];
    char r2[24];
    char local_cursor[128];
    char local_ext[512];
    char *cursor = NULL;
    char *internal_ext = NULL;
    char *push_server = NULL;
    char *route_params = NULL;
    char *signature = NULL;
    char *wss = NULL;
    char *token = NULL;
    char *ws_cookie = NULL;
    char *fail = NULL;
    http_body page = {0};
    http_body enter = {0};
    http_body fetch = {0};
    ws_conn *ws = NULL;
    char ident[COOKIE_MAX];
    char room_id[64];
    char anchor[128];
    char title[256];
    int status;
    int result = CAP_RETRY;
    int is_login = 0;
    int ws_rc;
    long long now;
    time_t last_hb;
    char login_nick[64];

    service_set_state("正在查询直播间");
    printf("打开直播间 %s\n", rid);
    fflush(stdout);
    snprintf(referer, sizeof referer, "%s", MATE_REFERER);
    service_get_cookie(ident, sizeof ident);
    if (ident[0]) {
        printf("已配置身份 Cookie，按登录身份连接\n");
        fflush(stdout);
    }
    if (g_ttwid_refresh) {
        printf("签名校验失败，重连前刷新 ttwid\n");
        fflush(stdout);
        g_ttwid[0] = '\0';
        g_ttwid_refresh = 0;
    }
    {
        char live_url[128];
        snprintf(live_url, sizeof live_url, "https://live.douyin.com/%s", rid);
        if (http_get(live_url, ident[0] ? ident : NULL, MATE_REFERER, g_ua, g_ua_version,
                     HTTP_HDR_MINIMAL, &page) != 0) {
            fprintf(stderr, "获取 ttwid 失败，稍后重试\n");
            service_set_state("获取 ttwid 失败，稍后重试");
            goto out;
        }
    }
    parse_login_state(page.body, &is_login, login_nick, sizeof login_nick);
    log_login_state(ident, is_login, login_nick);
    if (!page.ttwid) {
        char saved[1024];
        if (g_ttwid[0]) {
            page.ttwid = strdup(g_ttwid);
        } else if (cookie_value(ident, "ttwid", saved, sizeof saved) == 0) {
            page.ttwid = strdup(saved);
        }
    }
    if (!page.ttwid) {
        fprintf(stderr, "获取 ttwid 失败，稍后重试\n");
        service_set_state("获取 ttwid 失败，稍后重试");
        goto out;
    }
    snprintf(g_ttwid, sizeof g_ttwid, "%s", page.ttwid);
    if (service_generation() != gen) {
        goto out;
    }
    cookie = join_cookie(ident, page.ttwid);
    if (!cookie) {
        goto out;
    }
    snprintf(enter_url, sizeof enter_url,
             "https://live.douyin.com/webcast/room/web/enter/?" MATE_QUERY
             "&device_id=%s&web_rid=%s&msToken=",
             g_device_id, rid);
    room_id[0] = '\0';
    status = -1;
    anchor[0] = title[0] = '\0';
    if (http_get(enter_url, cookie, referer, g_ua, g_ua_version, HTTP_HDR_CHROME, &enter) == 0 && enter.body) {
        if (json_str(enter.body, "id_str", room_id, sizeof room_id) != 0) {
            json_str(enter.body, "room_id_str", room_id, sizeof room_id);
        }
        if (room_id[0]) {
            status = json_int_after(enter.body, room_id, "status");
            json_str(enter.body, "nickname", anchor, sizeof anchor);
            json_str(enter.body, "title", title, sizeof title);
        }
    }
    if (!room_id[0]) {
        if (parse_page_room(page.body, room_id, sizeof room_id, &status, anchor, sizeof anchor,
                            title, sizeof title) != 0) {
            fprintf(stderr, "响应里没有 room_id，稍后重试\n");
            service_set_state("响应里没有 room_id，稍后重试");
            goto out;
        }
        printf("进房接口未返回 room_id，改从直播页读取\n");
        fflush(stdout);
    }
    printf("直播间 %s roomId=%s 状态=%d 标题=%s\n", anchor[0] ? anchor : rid, room_id, status, title);
    fflush(stdout);
    if (status != 2) {
        printf("主播未开播，继续等待\n");
        fflush(stdout);
        service_set_state("主播未开播，继续等待");
        result = CAP_OFFLINE;
        goto out;
    }
    if (service_generation() != gen) {
        goto out;
    }
    rand_digits(uid, 19);
    printf("本次 user_unique_id %s\n", uid);
    fflush(stdout);
    now = (long long)time(NULL) * 1000;
    rand_digits(r1, 19);
    rand_digits(r2, 19);
    snprintf(local_cursor, sizeof local_cursor, "t-%lld_r-%s_d-1_u-1_h-%s", now, r1, r2);
    snprintf(local_ext, sizeof local_ext,
             "internal_src:dim|wss_push_room_id:%s|wss_push_did:%s|first_req_ms:%lld|fetch_time:%lld|seq:1|wss_info:0-%lld-0-0|wrds_v:%s",
             room_id, uid, now, now, now, r1);
    snprintf(fetch_url, sizeof fetch_url,
             "https://live.douyin.com/webcast/im/fetch/?resp_content_type=protobuf&did_rule=3"
             "&device_id=%s&" MATE_QUERY
             "&endpoint=live_pc&support_wrds=1&user_unique_id=%s"
             "&identity=audience&need_persist_msg_count=15&room_id=%s"
             "&last_rtt=0&fetch_rule=1&cursor=&internal_ext="
             "&cookie_enabled=true&browser_language=zh-CN"
             "&browser_platform=Win32&browser_name=Mozilla&browser_version=%s"
             "&browser_online=true&tz_name=Asia/Shanghai",
             g_device_id, uid, room_id, g_ua_version);
    if (http_get(fetch_url, cookie, MATE_REFERER, g_ua, g_ua_version, HTTP_HDR_CHROME, &fetch) == 0 &&
        fetch.body && fetch.len > 5) {
        pb_response fetched;
        if (pb_parse_response((uint8_t *)fetch.body, fetch.len, &fetched) == 0) {
            if (fetched.cursor && fetched.cursor[0]) {
                cursor = strdup(fetched.cursor);
            }
            if (fetched.internal_ext && fetched.internal_ext[0]) {
                internal_ext = strdup(fetched.internal_ext);
            }
            if (fetched.push_server && fetched.push_server[0]) {
                push_server = strdup(fetched.push_server);
            }
            if (fetched.route_params && fetched.route_params[0]) {
                route_params = strdup(fetched.route_params);
            }
            pb_response_clear(&fetched);
        }
    }
    if (!cursor) {
        cursor = strdup(local_cursor);
    }
    if (!internal_ext) {
        internal_ext = strdup(local_ext);
    }
    if (!cursor || !internal_ext || service_generation() != gen) {
        goto out;
    }
    printf("生成签名\n");
    fflush(stdout);
    service_set_state("正在生成签名");
    if (sign_xbogus(sign_js, room_id, uid, &signature) != 0) {
        fprintf(stderr, "签名失败，确认 %s 可用，稍后重试\n", sign_js);
        service_set_state("签名失败，稍后重试");
        goto out;
    }
    if (push_server && push_server[0]) {
        printf("弹幕服务器 %s\n", push_server);
        fflush(stdout);
    }
    if (build_wss(room_id, uid, cursor, internal_ext, signature, push_server, route_params, g_ua_version, &wss) != 0) {
        fprintf(stderr, "拼接弹幕地址失败，稍后重试\n");
        service_set_state("拼接弹幕地址失败，稍后重试");
        goto out;
    }
    token = ms_token();
    if (!token) {
        goto out;
    }
    ws_cookie = malloc(strlen(cookie) + strlen(token) + 16);
    if (!ws_cookie) {
        goto out;
    }
    sprintf(ws_cookie, "%s; msToken=%s", cookie, token);
    printf("连接弹幕通道\n");
    fflush(stdout);
    service_set_state("正在连接弹幕");
    ws_rc = ws_connect(wss, ws_cookie, g_ua, &ws, &fail);
    if (ws_rc != 0) {
        if (ws_rc == -2 || (fail && contains_ci(fail, "DEVICE_BLOCKED"))) {
            fprintf(stderr, "DEVICE_BLOCKED，握手被拒。请检查 sign.js 是否过期，或更换弹幕端点\n");
            service_set_state("DEVICE_BLOCKED，请检查 sign.js 或换端点");
            result = CAP_BLOCKED;
            goto out;
        }
        fprintf(stderr, "%s，稍后重试\n", fail ? fail : "连接失败");
        service_set_state("连接弹幕失败，稍后重试");
        if (fail && (contains_ci(fail, "sign check") || contains_ci(fail, "signature"))) {
            g_ttwid_refresh = 1;
            result = CAP_SIGN_FAIL;
        }
        goto out;
    }
    printf("已连接，开始打印弹幕\n");
    fflush(stdout);
    service_set_state("已连接，接收弹幕");
    result = CAP_DROPPED;
    last_hb = time(NULL);
    for (;;) {
        int opcode = 0;
        uint8_t *data = NULL;
        size_t n = 0;
        int rc;
        if (service_generation() != gen) {
            printf("房间号已更改，重新连接\n");
            fflush(stdout);
            break;
        }
        rc = ws_recv(ws, 1000, &opcode, &data, &n);
        if (rc < 0 || opcode == 0x8) {
            printf("连接关闭，继续等待\n");
            fflush(stdout);
            service_set_state("连接关闭，继续等待");
            if (data && (contains_ci((char *)data, "sign check") || contains_ci((char *)data, "signature") ||
                         contains_ci((char *)data, "DEVICE_BLOCKED"))) {
                if (contains_ci((char *)data, "DEVICE_BLOCKED")) {
                    fprintf(stderr, "DEVICE_BLOCKED，握手被拒。请检查 sign.js 是否过期，或更换弹幕端点\n");
                    service_set_state("DEVICE_BLOCKED，请检查 sign.js 或换端点");
                    result = CAP_BLOCKED;
                } else {
                    g_ttwid_refresh = 1;
                    result = CAP_SIGN_FAIL;
                }
            }
            free(data);
            break;
        }
        if (rc > 0 && (opcode == 0x1 || opcode == 0x2)) {
            handle_frame(ws, data, n);
        }
        free(data);
        if (time(NULL) - last_hb >= 5) {
            if (send_hb(ws) != 0) {
                fprintf(stderr, "发送心跳失败，继续等待\n");
                service_set_state("心跳失败，继续等待");
                break;
            }
            last_hb = time(NULL);
        }
    }
out:
    ws_close(ws);
    free(cookie);
    free(cursor);
    free(internal_ext);
    free(push_server);
    free(route_params);
    free(signature);
    free(wss);
    free(token);
    free(ws_cookie);
    free(fail);
    http_body_free(&page);
    http_body_free(&enter);
    http_body_free(&fetch);
    return result;
}

int main(int argc, char **argv) {
    const char *sign_js = getenv("DOUYIN_SIGN_JS");
    char rid[64];
    unsigned gen = 0;
    unsigned seen_gen = 0;
    int reconnect_count = 0;
    int blocked = 0;
    int cap;

    signal(SIGPIPE, SIG_IGN);
    if (!sign_js || !sign_js[0]) {
        sign_js = argc >= 3 ? argv[2] : DEFAULT_SIGN_JS;
    }
    srand((unsigned)time(NULL) ^ (unsigned)getpid());
    pick_ua();
    rand_digits(g_device_id, 19);
    service_init(SERVICE_CONF);
    if (argc >= 2 && argv[1][0]) {
        service_set_room(argv[1]);
    }
    curl_global_init(CURL_GLOBAL_DEFAULT);
    service_start_http(SERVICE_HTTP_PORT);
    service_get_room(rid, sizeof rid, &gen);
    seen_gen = gen;
    printf("弹幕服务已启动，配置文件 %s\n", SERVICE_CONF);
    if (rid[0]) {
        printf("当前房间 %s\n", rid);
    } else {
        printf("尚未配置房间，打开 http://<设备IP>:%d/ 填写\n", SERVICE_HTTP_PORT);
    }
    fflush(stdout);
    for (;;) {
        int delay_ms;
        service_get_room(rid, sizeof rid, &gen);
        if (gen != seen_gen) {
            seen_gen = gen;
            reconnect_count = 0;
            blocked = 0;
            g_ttwid[0] = '\0';
            g_ttwid_refresh = 0;
        }
        if (!rid[0]) {
            sleep_until_change(gen, 2);
            continue;
        }
        if (blocked) {
            sleep_until_change(gen, 2);
            continue;
        }
        cap = capture_once(rid, sign_js, gen);
        if (service_generation() != gen) {
            continue;
        }
        if (cap == CAP_BLOCKED) {
            blocked = 1;
            continue;
        }
        if (cap == CAP_OFFLINE) {
            reconnect_count = 0;
            sleep_until_change(gen, 10);
            continue;
        }
        if (cap == CAP_DROPPED) {
            reconnect_count = 0;
        }
        reconnect_count++;
        rotate_ua();
        delay_ms = reconnect_delay_ms(reconnect_count);
        printf("重连等待 %.1f 秒（第 %d 次）\n", delay_ms / 1000.0, reconnect_count);
        fflush(stdout);
        sleep_until_change_ms(gen, delay_ms);
    }
}
