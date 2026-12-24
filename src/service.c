#include "service.h"
#include "voice.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#define CHAT_KEEP 40
#define CHAT_NICK 48
#define CHAT_TEXT 180
#define CHAT_SPEAK (CHAT_NICK + CHAT_TEXT + 8)
#define SEEN_KEEP 48

struct chat_item {
    char nick[CHAT_NICK];
    char text[CHAT_TEXT];
    char speak[CHAT_SPEAK];
    unsigned id;
    int level;
    int gift;
    unsigned long long gift_n;
    char tag[64];
};

struct seen_item {
    char who[48];
    char text[CHAT_TEXT];
};

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static char g_conf[256];
static char g_room[64];
static char g_state[128];
static unsigned g_gen;
static int g_http_started;
static struct chat_item g_chat[CHAT_KEEP];
static int g_chat_n;
static int g_chat_i;
static struct seen_item g_seen[SEEN_KEEP];
static int g_seen_n;
static int g_seen_i;
static int g_min_level;
static int g_dedupe;
static int g_gift_only;
static int g_auto_speak = 1;
static char g_tty[128];
static int g_baud = 115200;
static char g_cookie[COOKIE_MAX];
static unsigned g_speak_id;
static char g_log[16384];
static char g_speak[16384];
static char g_cookie_esc[COOKIE_MAX * 6];
static char g_page[65536];

static int utf8_next(const char *s, size_t *adv, unsigned *cp) {
    unsigned char c;
    unsigned v;
    int n;
    int i;
    if (!s || !s[0]) {
        return -1;
    }
    c = (unsigned char)s[0];
    if (c < 0x80) {
        n = 1;
        v = c;
    } else if ((c & 0xE0) == 0xC0) {
        n = 2;
        v = c & 0x1F;
    } else if ((c & 0xF0) == 0xE0) {
        n = 3;
        v = c & 0x0F;
    } else if ((c & 0xF8) == 0xF0) {
        n = 4;
        v = c & 0x07;
    } else {
        return -1;
    }
    for (i = 1; i < n; i++) {
        if (s[i] == '\0' || ((unsigned char)s[i] & 0xC0) != 0x80) {
            return -1;
        }
        v = (v << 6) | ((unsigned char)s[i] & 0x3F);
    }
    *adv = (size_t)n;
    *cp = v;
    return 0;
}

static void clip_repeat_text(const char *in, char *out, size_t n) {
    size_t o = 0;
    unsigned prev = 0;
    int run = 0;
    int have_prev = 0;
    if (!in) {
        in = "";
    }
    if (!n) {
        return;
    }
    while (*in && o + 1 < n) {
        size_t adv = 0;
        unsigned cp = 0;
        if (utf8_next(in, &adv, &cp) != 0) {
            while (*in && o + 1 < n) {
                out[o++] = *in++;
            }
            break;
        }
        if (have_prev && cp == prev) {
            run++;
        } else {
            prev = cp;
            have_prev = 1;
            run = 1;
        }
        if (run <= 3) {
            if (o + adv + 1 > n) {
                break;
            }
            memcpy(out + o, in, adv);
            o += adv;
        }
        in += adv;
    }
    out[o] = '\0';
}

static int emoji_span(const char *s, size_t *len) {
    size_t i;
    if (!s || s[0] != '[') {
        return 0;
    }
    for (i = 1; s[i] && s[i] != ']'; i++) {
        if (s[i] == '[') {
            return 0;
        }
    }
    if (s[i] != ']' || i == 1) {
        return 0;
    }
    *len = i + 1;
    return 1;
}

static void clip_repeat_emoji(const char *in, char *out, size_t n) {
    size_t o = 0;
    const char *prev = NULL;
    size_t prev_len = 0;
    if (!in) {
        in = "";
    }
    if (!n) {
        return;
    }
    while (*in && o + 1 < n) {
        size_t len = 0;
        size_t adv = 0;
        unsigned cp = 0;
        if (emoji_span(in, &len)) {
            if (prev && prev_len == len && memcmp(prev, in, len) == 0) {
                in += len;
                continue;
            }
            if (o + len + 1 > n) {
                break;
            }
            memcpy(out + o, in, len);
            o += len;
            prev = in;
            prev_len = len;
            in += len;
            continue;
        }
        prev = NULL;
        prev_len = 0;
        if (utf8_next(in, &adv, &cp) != 0) {
            adv = 1;
        }
        if (o + adv + 1 > n) {
            break;
        }
        memcpy(out + o, in, adv);
        o += adv;
        in += adv;
    }
    out[o] = '\0';
}

static void make_speak(char *out, size_t n, const char *nick, const char *text) {
    char collapsed[CHAT_TEXT];
    char clipped[CHAT_TEXT];
    clip_repeat_emoji(text, collapsed, sizeof collapsed);
    clip_repeat_text(collapsed, clipped, sizeof clipped);
    snprintf(out, n, "%s说%s", nick && nick[0] ? nick : "?", clipped);
}

static void make_gift_speak(char *out, size_t n, const char *nick, const char *name) {
    char collapsed[CHAT_TEXT];
    char clipped[CHAT_TEXT];
    clip_repeat_emoji(name, collapsed, sizeof collapsed);
    clip_repeat_text(collapsed, clipped, sizeof clipped);
    snprintf(out, n, "%s送出了%s", nick && nick[0] ? nick : "?", clipped[0] ? clipped : "礼物");
}

static void copy_str(char *dst, size_t n, const char *src) {
    size_t i = 0;
    if (!src) {
        src = "";
    }
    while (src[i] && i + 1 < n) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
}

static void normalize_room(const char *in, char *out, size_t out_n) {
    const char *p = in ? in : "";
    const char *mark = strstr(p, "live.douyin.com/");
    size_t n = 0;
    if (mark) {
        p = mark + strlen("live.douyin.com/");
    }
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
        p++;
    }
    while (*p >= '0' && *p <= '9' && n + 1 < out_n) {
        out[n++] = *p++;
    }
    out[n] = '\0';
}

static int text_has_token(const char *in) {
    const char *p = in ? in : "";
    while (*p) {
        if (*p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') {
            return 1;
        }
        p++;
    }
    return 0;
}

static int parse_level(const char *s) {
    int v = 0;
    int any = 0;
    if (!s) {
        return 0;
    }
    while (*s == ' ' || *s == '\t') {
        s++;
    }
    while (*s >= '0' && *s <= '9') {
        any = 1;
        if (v > 99) {
            return 999;
        }
        v = v * 10 + (*s - '0');
        s++;
    }
    if (v > 999) {
        return 999;
    }
    return any ? v : 0;
}

static void normalize_cookie(const char *text, char *out, size_t n) {
    const char *p = text ? text : "";
    size_t i = 0;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
        p++;
    }
    if ((p[0] == 'C' || p[0] == 'c') && strncasecmp(p, "cookie:", 7) == 0) {
        p += 7;
        while (*p == ' ' || *p == '\t') {
            p++;
        }
    }
    while (*p && i + 1 < n) {
        if (*p == '\r' || *p == '\n') {
            p++;
            continue;
        }
        out[i++] = *p++;
    }
    while (i > 0 && (out[i - 1] == ' ' || out[i - 1] == '\t' || out[i - 1] == ';')) {
        i--;
    }
    out[i] = '\0';
}

static void save_conf(const char *room, int min_level, int dedupe, int gift_only) {
    FILE *f;
    if (!g_conf[0]) {
        return;
    }
    f = fopen(g_conf, "w");
    if (!f) {
        fprintf(stderr, "写入配置失败 %s\n", g_conf);
        return;
    }
    fprintf(f, "room=%s\nmin_level=%d\ndedupe=%d\ngift_only=%d\ntty=%s\nbaud=%d\nauto_speak=%d\ncookie=%s\n", room,
            min_level, dedupe ? 1 : 0, gift_only ? 1 : 0, g_tty, g_baud, g_auto_speak ? 1 : 0, g_cookie);
    fclose(f);
}

static void load_conf(void) {
    FILE *f = fopen(g_conf, "r");
    char line[COOKIE_MAX + 32];
    if (!f) {
        return;
    }
    while (fgets(line, sizeof line, f)) {
        char *p = line;
        char room[64];
        while (*p == ' ' || *p == '\t') {
            p++;
        }
        if (strncmp(p, "room=", 5) == 0) {
            p += 5;
            normalize_room(p, room, sizeof room);
            copy_str(g_room, sizeof g_room, room);
        } else if (strncmp(p, "min_level=", 10) == 0) {
            g_min_level = parse_level(p + 10);
        } else if (strncmp(p, "dedupe=", 7) == 0) {
            p += 7;
            while (*p == ' ' || *p == '\t') {
                p++;
            }
            g_dedupe = *p == '1';
        } else if (strncmp(p, "gift_only=", 10) == 0) {
            p += 10;
            while (*p == ' ' || *p == '\t') {
                p++;
            }
            g_gift_only = *p == '1';
        } else if (strncmp(p, "tty=", 4) == 0) {
            char *end;
            p += 4;
            while (*p == ' ' || *p == '\t') {
                p++;
            }
            end = p + strlen(p);
            while (end > p && (end[-1] == '\n' || end[-1] == '\r' || end[-1] == ' ' || end[-1] == '\t')) {
                *--end = '\0';
            }
            copy_str(g_tty, sizeof g_tty, p);
        } else if (strncmp(p, "baud=", 5) == 0) {
            int baud = atoi(p + 5);
            if (baud == 9600 || baud == 57600 || baud == 115200 || baud == 460800) {
                g_baud = baud;
            }
        } else if (strncmp(p, "auto_speak=", 11) == 0) {
            g_auto_speak = p[11] != '0';
        } else if (strncmp(p, "cookie=", 7) == 0) {
            char cookie[COOKIE_MAX];
            normalize_cookie(p + 7, cookie, sizeof cookie);
            copy_str(g_cookie, sizeof g_cookie, cookie);
        }
    }
    fclose(f);
}

void service_init(const char *conf_path) {
    pthread_mutex_lock(&g_mu);
    copy_str(g_conf, sizeof g_conf, conf_path ? conf_path : SERVICE_CONF);
    g_room[0] = '\0';
    copy_str(g_state, sizeof g_state, "未配置房间");
    pthread_mutex_unlock(&g_mu);
    load_conf();
    voice_start(g_tty, g_baud);
    voice_set_enabled(g_auto_speak);
}

int service_set_room(const char *text) {
    char room[64];
    char prev[64];
    int min_level;
    int dedupe;
    int gift_only;
    normalize_room(text, room, sizeof room);
    if (text_has_token(text) && !room[0]) {
        service_set_state("房间号无效");
        fprintf(stderr, "房间号无效\n");
        return -1;
    }
    pthread_mutex_lock(&g_mu);
    copy_str(prev, sizeof prev, g_room);
    copy_str(g_room, sizeof g_room, room);
    if (strcmp(prev, room) != 0) {
        g_gen++;
        g_chat_n = 0;
        g_chat_i = 0;
        g_seen_n = 0;
        g_seen_i = 0;
        if (room[0]) {
            copy_str(g_state, sizeof g_state, "房间已更新，正在切换");
        } else {
            copy_str(g_state, sizeof g_state, "未配置房间");
        }
    }
    min_level = g_min_level;
    dedupe = g_dedupe;
    gift_only = g_gift_only;
    pthread_mutex_unlock(&g_mu);
    save_conf(room, min_level, dedupe, gift_only);
    if (strcmp(prev, room) != 0) {
        voice_clear();
        printf("房间号设为 %s\n", room[0] ? room : "(空)");
        fflush(stdout);
    }
    return 0;
}

void service_get_room(char *out, size_t out_n, unsigned *gen) {
    pthread_mutex_lock(&g_mu);
    copy_str(out, out_n, g_room);
    if (gen) {
        *gen = g_gen;
    }
    pthread_mutex_unlock(&g_mu);
}

unsigned service_generation(void) {
    unsigned gen;
    pthread_mutex_lock(&g_mu);
    gen = g_gen;
    pthread_mutex_unlock(&g_mu);
    return gen;
}

void service_set_state(const char *state) {
    pthread_mutex_lock(&g_mu);
    copy_str(g_state, sizeof g_state, state ? state : "");
    pthread_mutex_unlock(&g_mu);
}

static void service_set_auto_speak(int on) {
    char room[64];
    int min_level;
    int dedupe;
    int gift_only;
    pthread_mutex_lock(&g_mu);
    g_auto_speak = on ? 1 : 0;
    copy_str(room, sizeof room, g_room);
    min_level = g_min_level;
    dedupe = g_dedupe;
    gift_only = g_gift_only;
    pthread_mutex_unlock(&g_mu);
    voice_set_enabled(g_auto_speak);
    save_conf(room, min_level, dedupe, gift_only);
}

void service_set_filter(int min_level, int dedupe, int gift_only) {
    char room[64];
    int prev_dedupe;
    if (min_level < 0) {
        min_level = 0;
    }
    if (min_level > 999) {
        min_level = 999;
    }
    dedupe = dedupe ? 1 : 0;
    gift_only = gift_only ? 1 : 0;
    pthread_mutex_lock(&g_mu);
    prev_dedupe = g_dedupe;
    g_min_level = min_level;
    g_dedupe = dedupe;
    g_gift_only = gift_only;
    if (prev_dedupe != dedupe) {
        g_seen_n = 0;
        g_seen_i = 0;
    }
    copy_str(room, sizeof room, g_room);
    pthread_mutex_unlock(&g_mu);
    save_conf(room, min_level, dedupe, gift_only);
}

void service_set_cookie(const char *text) {
    char cookie[COOKIE_MAX];
    char room[64];
    int min_level;
    int dedupe;
    int gift_only;
    int changed;
    normalize_cookie(text, cookie, sizeof cookie);
    pthread_mutex_lock(&g_mu);
    changed = strcmp(g_cookie, cookie) != 0;
    if (changed) {
        copy_str(g_cookie, sizeof g_cookie, cookie);
        g_gen++;
        g_chat_n = 0;
        g_chat_i = 0;
        g_seen_n = 0;
        g_seen_i = 0;
        if (g_room[0]) {
            copy_str(g_state, sizeof g_state, "身份已更新，正在重连");
        }
    }
    copy_str(room, sizeof room, g_room);
    min_level = g_min_level;
    dedupe = g_dedupe;
    gift_only = g_gift_only;
    pthread_mutex_unlock(&g_mu);
    save_conf(room, min_level, dedupe, gift_only);
    if (changed) {
        voice_clear();
        printf("身份 Cookie %s，重新连接\n", cookie[0] ? "已更新" : "已清空");
        fflush(stdout);
    }
}

void service_get_cookie(char *out, size_t out_n) {
    pthread_mutex_lock(&g_mu);
    copy_str(out, out_n, g_cookie);
    pthread_mutex_unlock(&g_mu);
}

void service_get_filter(int *min_level, int *dedupe, int *gift_only) {
    pthread_mutex_lock(&g_mu);
    if (min_level) {
        *min_level = g_min_level;
    }
    if (dedupe) {
        *dedupe = g_dedupe;
    }
    if (gift_only) {
        *gift_only = g_gift_only;
    }
    pthread_mutex_unlock(&g_mu);
}

int service_allow_chat(const char *uid, const char *nick, const char *text, int level, int kind) {
    char who[48];
    char body[CHAT_TEXT];
    int allow = 1;
    int i;
    pthread_mutex_lock(&g_mu);
    if (g_gift_only && !kind) {
        allow = 0;
    } else if (g_min_level > 0 && level < g_min_level) {
        allow = 0;
    } else if (g_dedupe && !kind) {
        int start = (g_seen_i - g_seen_n + SEEN_KEEP) % SEEN_KEEP;
        copy_str(who, sizeof who, uid && uid[0] ? uid : (nick && nick[0] ? nick : "?"));
        copy_str(body, sizeof body, text ? text : "");
        for (i = 0; i < g_seen_n; i++) {
            struct seen_item *s = &g_seen[(start + i) % SEEN_KEEP];
            if (strcmp(s->who, who) == 0 && strcmp(s->text, body) == 0) {
                allow = 0;
                break;
            }
        }
        if (allow) {
            copy_str(g_seen[g_seen_i].who, sizeof g_seen[0].who, who);
            copy_str(g_seen[g_seen_i].text, sizeof g_seen[0].text, body);
            g_seen_i = (g_seen_i + 1) % SEEN_KEEP;
            if (g_seen_n < SEEN_KEEP) {
                g_seen_n++;
            }
        }
    }
    pthread_mutex_unlock(&g_mu);
    return allow;
}

void service_add_chat(const char *nick, const char *text, int level, int kind) {
    char speak[CHAT_SPEAK];
    pthread_mutex_lock(&g_mu);
    copy_str(g_chat[g_chat_i].nick, CHAT_NICK, nick && nick[0] ? nick : "?");
    copy_str(g_chat[g_chat_i].text, CHAT_TEXT, text ? text : "");
    make_speak(g_chat[g_chat_i].speak, sizeof g_chat[0].speak, g_chat[g_chat_i].nick, g_chat[g_chat_i].text);
    copy_str(speak, sizeof speak, g_chat[g_chat_i].speak);
    g_speak_id++;
    g_chat[g_chat_i].id = g_speak_id;
    g_chat[g_chat_i].level = level < 0 ? 0 : level;
    g_chat[g_chat_i].gift = kind ? 1 : 0;
    g_chat[g_chat_i].gift_n = 0;
    g_chat[g_chat_i].tag[0] = '\0';
    g_chat_i = (g_chat_i + 1) % CHAT_KEEP;
    if (g_chat_n < CHAT_KEEP) {
        g_chat_n++;
    }
    pthread_mutex_unlock(&g_mu);
    voice_say(speak);
}

static void gift_tag(char *dst, size_t n, const char *uid, const char *nick, const char *name) {
    const char *who = uid && uid[0] ? uid : (nick && nick[0] ? nick : "?");
    snprintf(dst, n, "%s|%s", who, name ? name : "");
}

int service_add_gift(const char *uid, const char *nick, const char *name, const char *text, int level,
                     unsigned long long count) {
    char tag[64];
    char speak[CHAT_SPEAK];
    int k;
    int idx;
    if (!text || !text[0]) {
        return -1;
    }
    gift_tag(tag, sizeof tag, uid, nick, name);
    pthread_mutex_lock(&g_mu);
    idx = (g_chat_i - 1 + CHAT_KEEP) % CHAT_KEEP;
    for (k = 0; k < g_chat_n; k++) {
        if (g_chat[idx].gift && strcmp(g_chat[idx].tag, tag) == 0) {
            if (count > g_chat[idx].gift_n) {
                copy_str(g_chat[idx].text, CHAT_TEXT, text);
                make_gift_speak(g_chat[idx].speak, sizeof g_chat[idx].speak, g_chat[idx].nick, name);
                g_chat[idx].level = level < 0 ? 0 : level;
                g_chat[idx].gift_n = count;
                pthread_mutex_unlock(&g_mu);
                return 0;
            }
            break;
        }
        idx = (idx - 1 + CHAT_KEEP) % CHAT_KEEP;
    }
    pthread_mutex_unlock(&g_mu);
    if (!service_allow_chat(uid, nick, text, level, 1)) {
        return -1;
    }
    pthread_mutex_lock(&g_mu);
    copy_str(g_chat[g_chat_i].nick, CHAT_NICK, nick && nick[0] ? nick : "?");
    copy_str(g_chat[g_chat_i].text, CHAT_TEXT, text);
    make_gift_speak(g_chat[g_chat_i].speak, sizeof g_chat[0].speak, g_chat[g_chat_i].nick, name);
    copy_str(speak, sizeof speak, g_chat[g_chat_i].speak);
    copy_str(g_chat[g_chat_i].tag, sizeof g_chat[0].tag, tag);
    g_speak_id++;
    g_chat[g_chat_i].id = g_speak_id;
    g_chat[g_chat_i].level = level < 0 ? 0 : level;
    g_chat[g_chat_i].gift = 1;
    g_chat[g_chat_i].gift_n = count;
    g_chat_i = (g_chat_i + 1) % CHAT_KEEP;
    if (g_chat_n < CHAT_KEEP) {
        g_chat_n++;
    }
    pthread_mutex_unlock(&g_mu);
    voice_say(speak);
    return 1;
}

static void html_escape(const char *s, char *out, size_t n) {
    size_t o = 0;
    if (!s) {
        s = "";
    }
    while (*s && o + 8 < n) {
        const char *rep = NULL;
        if (*s == '&') {
            rep = "&amp;";
        } else if (*s == '<') {
            rep = "&lt;";
        } else if (*s == '>') {
            rep = "&gt;";
        } else if (*s == '"') {
            rep = "&quot;";
        }
        if (rep) {
            size_t k = strlen(rep);
            memcpy(out + o, rep, k);
            o += k;
        } else {
            out[o++] = *s;
        }
        s++;
    }
    out[o] = '\0';
}

static int hex_nibble(char c) {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

static void url_decode(char *s) {
    char *r = s;
    char *w = s;
    while (*r) {
        if (*r == '+' ) {
            *w++ = ' ';
            r++;
        } else if (*r == '%' && hex_nibble(r[1]) >= 0 && hex_nibble(r[2]) >= 0) {
            *w++ = (char)((hex_nibble(r[1]) << 4) | hex_nibble(r[2]));
            r += 3;
        } else {
            *w++ = *r++;
        }
    }
    *w = '\0';
}

static void send_all(int fd, const char *data, size_t n) {
    size_t off = 0;
    while (off < n) {
        ssize_t w = send(fd, data + off, n - off, MSG_NOSIGNAL);
        if (w <= 0) {
            return;
        }
        off += (size_t)w;
    }
}

static void send_text(int fd, int code, const char *reason, const char *ctype, const char *extra_hdr, const char *body) {
    char hdr[512];
    int n = snprintf(hdr, sizeof hdr,
                     "HTTP/1.1 %d %s\r\n"
                     "Content-Type: %s\r\n"
                     "Content-Length: %u\r\n"
                     "Connection: close\r\n"
                     "%s"
                     "\r\n",
                     code, reason, ctype ? ctype : "text/html; charset=utf-8",
                     body ? (unsigned)strlen(body) : 0, extra_hdr ? extra_hdr : "");
    if (n > 0 && n < (int)sizeof hdr) {
        send_all(fd, hdr, (size_t)n);
    }
    if (body) {
        send_all(fd, body, strlen(body));
    }
}

static int append_text(char *out, size_t n, size_t *used, const char *s) {
    size_t k = strlen(s);
    if (*used + k + 1 > n) {
        return -1;
    }
    memcpy(out + *used, s, k);
    *used += k;
    out[*used] = '\0';
    return 0;
}

static void copy_state_line(char *out, size_t n, size_t *used, const char *state) {
    const char *p;
    for (p = state; *p && *used + 2 < n; p++) {
        if (*p == '\r' || *p == '\n') {
            continue;
        }
        out[(*used)++] = *p;
    }
    out[(*used)++] = '\n';
    out[*used] = '\0';
}

static void log_fill(void) {
    char state[128];
    static char speak_esc[CHAT_SPEAK * 6];
    static char tag_esc[64 * 6];
    static char line[2048];
    size_t used = 0;
    int count;
    int idx;
    int k;
    g_log[0] = '\0';
    pthread_mutex_lock(&g_mu);
    copy_str(state, sizeof state, g_state);
    count = g_chat_n;
    idx = (g_chat_i - 1 + CHAT_KEEP) % CHAT_KEEP;
    copy_state_line(g_log, sizeof g_log, &used, state);
    if (count == 0) {
        append_text(g_log, sizeof g_log, &used, "<div class=\"ln empty\">暂无弹幕</div>");
    }
    for (k = 0; k < count; k++) {
        int m;
        html_escape(g_chat[idx].speak, speak_esc, sizeof speak_esc);
        if (g_chat[idx].gift) {
            html_escape(g_chat[idx].tag, tag_esc, sizeof tag_esc);
            m = snprintf(line, sizeof line, "<div class=\"ln\" data-k=\"%s\">%s</div>", tag_esc, speak_esc);
        } else {
            m = snprintf(line, sizeof line, "<div class=\"ln\">%s</div>", speak_esc);
        }
        if (m > 0 && m < (int)sizeof line && append_text(g_log, sizeof g_log, &used, line) != 0) {
            break;
        }
        idx = (idx - 1 + CHAT_KEEP) % CHAT_KEEP;
    }
    pthread_mutex_unlock(&g_mu);
}

static void speak_fill(void) {
    char state[128];
    char line[CHAT_SPEAK + 32];
    size_t used = 0;
    int count;
    int idx;
    int k;
    const char *p;
    g_speak[0] = '\0';
    pthread_mutex_lock(&g_mu);
    copy_str(state, sizeof state, g_state);
    count = g_chat_n;
    idx = (g_chat_i - 1 + CHAT_KEEP) % CHAT_KEEP;
    copy_state_line(g_speak, sizeof g_speak, &used, state);
    snprintf(line, sizeof line, "%u\n", g_speak_id);
    append_text(g_speak, sizeof g_speak, &used, line);
    for (k = 0; k < count; k++) {
        size_t o = 0;
        o += (size_t)snprintf(line, sizeof line, "%u\t", g_chat[idx].id);
        for (p = g_chat[idx].speak; *p && o + 2 < sizeof line; p++) {
            if (*p == '\r' || *p == '\n' || *p == '\t') {
                line[o++] = ' ';
            } else {
                line[o++] = *p;
            }
        }
        line[o++] = '\n';
        line[o] = '\0';
        if (append_text(g_speak, sizeof g_speak, &used, line) != 0) {
            break;
        }
        idx = (idx - 1 + CHAT_KEEP) % CHAT_KEEP;
    }
    pthread_mutex_unlock(&g_mu);
}

static void page_html(char *out, size_t n) {
    char room[64];
    char state[128];
    char room_esc[128];
    char state_esc[256];
    char cookie[COOKIE_MAX];
    int min_level = 0;
    int dedupe = 0;
    int gift_only = 0;
    int auto_speak = 1;
    unsigned gen = 0;
    const char *checked;
    const char *gift_checked;
    const char *auto_label;
    service_get_room(room, sizeof room, &gen);
    pthread_mutex_lock(&g_mu);
    copy_str(state, sizeof state, g_state);
    min_level = g_min_level;
    dedupe = g_dedupe;
    gift_only = g_gift_only;
    auto_speak = g_auto_speak;
    copy_str(cookie, sizeof cookie, g_cookie);
    pthread_mutex_unlock(&g_mu);
    checked = dedupe ? " checked" : "";
    gift_checked = gift_only ? " checked" : "";
    auto_label = auto_speak ? "关闭自动播报" : "开启自动播报";
    html_escape(room, room_esc, sizeof room_esc);
    html_escape(state, state_esc, sizeof state_esc);
    html_escape(cookie, g_cookie_esc, sizeof g_cookie_esc);
    snprintf(out, n,
             "<!DOCTYPE html><html lang=\"zh-CN\"><head><meta charset=\"utf-8\">"
             "<meta name=\"viewport\" content=\"width=device-width, initial-scale=1\">"
             "<title>直播间配置</title><style>"
             "body{margin:0;font:16px/1.5 system-ui,sans-serif;background:#f3f5f7;color:#1c2430}"
             "main{max-width:26rem;margin:1.5rem auto;padding:1.4rem 1.3rem;background:#fff;border:1px solid #e6eaee;border-radius:12px}"
             "h1{margin:0 0 .8rem;font-size:1.2rem}"
             "h2{margin:1.1rem 0 0;font-size:.95rem;color:#5c6773;font-weight:600}"
             ".st{margin:0 0 1rem;padding:.55rem .75rem;background:#f4f7fb;border-radius:8px}"
             "label{display:block;margin:.75rem 0 .35rem;color:#5c6773;font-size:.92rem}"
             "input[name=room],input[name=min_level],textarea[name=cookie]{width:100%%;box-sizing:border-box;padding:.55rem .7rem;border:1px solid #d5dbe3;border-radius:8px;font:inherit}"
             "textarea[name=cookie]{min-height:5.5rem;resize:vertical}"
             "label.chk{display:flex;align-items:center;gap:.45rem;margin:.85rem 0 0;color:#1c2430;font-size:.95rem}"
             "label.chk input{width:auto;margin:0}"
             "button{width:100%%;box-sizing:border-box;margin-top:.75rem;padding:.5rem 1.1rem;border:0;border-radius:8px;background:#1677ff;color:#fff;font:inherit}"
             "button.tts{background:#fff;color:#1677ff;border:1px solid #1677ff}"
             ".log{height:16rem;overflow:auto;margin-top:.35rem;padding:.35rem .7rem;background:#f8fafc;border:1px solid #e6eaee;border-radius:8px}"
             ".ln{padding:.2rem 0;border-bottom:1px solid #eef1f4;word-break:break-word}"
             ".lv{color:#8b95a1;margin-right:.35rem;font-size:.85rem}"
             ".gf{color:#d46b08;margin-right:.35rem;font-size:.85rem}"
             ".ln b{color:#1677ff;font-weight:600;margin-right:.4rem}"
             ".empty{color:#98a2b3}"
             "</style></head><body><main>"
             "<h1>直播间配置</h1>"
             "<p class=\"st\">状态：%s</p>"
             "<form method=\"post\" action=\"/\">"
             "<label>房间号或直播间链接</label>"
             "<input name=\"room\" value=\"%s\">"
             "<label>最低等级</label>"
             "<input name=\"min_level\" value=\"%d\">"
             "<label class=\"chk\"><input type=\"checkbox\" name=\"dedupe\" value=\"1\"%s>过滤同一人重复弹幕</label>"
             "<label class=\"chk\"><input type=\"checkbox\" name=\"gift_only\" value=\"1\"%s>只输出礼物信息</label>"
             "<label>身份 Cookie</label>"
             "<textarea name=\"cookie\">%s</textarea>"
             "<button type=\"submit\">保存</button>"
             "</form>"
             "<h2>弹幕</h2><button type=\"button\" id=\"tts\" class=\"tts\" onclick=\"toggleAuto()\">%s</button><div id=\"log\" class=\"log\"></div>"
             "<script>var autoOn=%d;"
             "function showAuto(){document.getElementById('tts').textContent=autoOn?'关闭自动播报':'开启自动播报';}"
             "function toggleAuto(){var x=new XMLHttpRequest();x.open('POST','/voice',true);"
             "x.setRequestHeader('Content-Type','application/x-www-form-urlencoded');"
             "x.onload=function(){if(x.status!=200)return;autoOn=x.responseText=='1'?1:0;showAuto();};"
             "x.send(autoOn?'on=0':'on=1');}"
             "function pull(){var x=new XMLHttpRequest();x.open('GET','/speak',true);"
             "x.onload=function(){if(x.status!=200)return;var rows=x.responseText.split('\\n'),box=document.getElementById('log'),i,p;"
             "if(rows.length<2)return;document.querySelector('.st').textContent='状态：'+rows[0];"
             "box.innerHTML='';"
             "for(i=2;i<rows.length;i++){if(!rows[i])continue;p=rows[i].indexOf('\\t');if(p<1)continue;"
             "var text=rows[i].slice(p+1),ln=document.createElement('div');"
             "ln.className='ln';ln.textContent=text;box.appendChild(ln);}"
             "if(!box.firstChild){var empty=document.createElement('div');empty.className='ln empty';empty.textContent='暂无弹幕';box.appendChild(empty);}"
             "var v=new XMLHttpRequest();v.open('GET','/voice',true);"
             "v.onload=function(){if(v.status!=200)return;autoOn=v.responseText=='1'?1:0;showAuto();};v.send();};x.send();}"
             "setInterval(pull,2000);pull();</script>"
             "</main></body></html>",
             state_esc, room_esc, min_level, checked, gift_checked, g_cookie_esc, auto_label, auto_speak);
}

static int header_len_of(const char *req, int *content_len) {
    const char *p = strstr(req, "\r\n\r\n");
    const char *cl;
    *content_len = 0;
    if (!p) {
        return -1;
    }
    cl = strstr(req, "Content-Length:");
    if (!cl) {
        cl = strstr(req, "content-length:");
    }
    if (cl && cl < p) {
        cl += strlen("Content-Length:");
        while (*cl == ' ') {
            cl++;
        }
        *content_len = atoi(cl);
    }
    return (int)(p + 4 - req);
}

static void form_get(const char *body, const char *key, char *out, size_t n) {
    size_t klen = strlen(key);
    const char *p = body ? body : "";
    char *tmp;
    size_t cap;
    out[0] = '\0';
    if (n < 2) {
        return;
    }
    cap = n * 3 + 8;
    tmp = malloc(cap);
    if (!tmp) {
        return;
    }
    while (*p) {
        if ((p == body || p[-1] == '&') && strncmp(p, key, klen) == 0 && p[klen] == '=') {
            size_t i = 0;
            p += klen + 1;
            while (*p && *p != '&' && i + 1 < cap) {
                tmp[i++] = *p++;
            }
            tmp[i] = '\0';
            url_decode(tmp);
            copy_str(out, n, tmp);
            free(tmp);
            return;
        }
        p++;
    }
    free(tmp);
}

static void handle_client(int fd) {
    char *req = malloc(65536);
    size_t n = 0;
    int content_len = 0;
    int head = 0;
    struct timeval tv;
    if (!req) {
        return;
    }
    tv.tv_sec = 5;
    tv.tv_usec = 0;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    while (n + 1 < 65536) {
        ssize_t r = recv(fd, req + n, 65536 - 1 - n, 0);
        if (r <= 0) {
            break;
        }
        n += (size_t)r;
        req[n] = '\0';
        head = header_len_of(req, &content_len);
        if (head >= 0 && (int)n >= head + content_len) {
            break;
        }
        if (head >= 0 && content_len > 60000) {
            break;
        }
    }
    if (n == 0) {
        free(req);
        return;
    }
    req[n] = '\0';
    if (strncmp(req, "GET /voice", 10) == 0 && (req[10] == ' ' || req[10] == '?')) {
        send_text(fd, 200, "OK", "text/plain; charset=utf-8", "Cache-Control: no-store\r\n", voice_enabled() ? "1" : "0");
        free(req);
        return;
    }
    if (strncmp(req, "POST /voice", 11) == 0 && (req[11] == ' ' || req[11] == '?')) {
        char *body;
        char on[8];
        head = header_len_of(req, &content_len);
        if (head < 0) {
            send_text(fd, 400, "Bad Request", "text/html; charset=utf-8", NULL, "bad request");
            free(req);
            return;
        }
        body = req + head;
        form_get(body, "on", on, sizeof on);
        service_set_auto_speak(on[0] == '1');
        send_text(fd, 200, "OK", "text/plain; charset=utf-8", "Cache-Control: no-store\r\n", voice_enabled() ? "1" : "0");
        free(req);
        return;
    }
    if (strncmp(req, "GET /speak", 10) == 0 && (req[10] == ' ' || req[10] == '?')) {
        speak_fill();
        send_text(fd, 200, "OK", "text/plain; charset=utf-8", "Cache-Control: no-store\r\n", g_speak);
        free(req);
        return;
    }
    if (strncmp(req, "GET /log", 8) == 0 && (req[8] == ' ' || req[8] == '?')) {
        log_fill();
        send_text(fd, 200, "OK", "text/html; charset=utf-8", "Cache-Control: no-store\r\n", g_log);
        free(req);
        return;
    }
    if (strncmp(req, "GET /", 5) == 0 && (req[5] == ' ' || req[5] == '?')) {
        page_html(g_page, sizeof g_page);
        send_text(fd, 200, "OK", "text/html; charset=utf-8", NULL, g_page);
        free(req);
        return;
    }
    if (strncmp(req, "POST /", 6) == 0 && (req[6] == ' ' || req[6] == '?')) {
        char *body;
        char room[128];
        char level[16];
        char dedupe[8];
        char gift_only[8];
        char *cookie = malloc(COOKIE_MAX);
        head = header_len_of(req, &content_len);
        if (head < 0 || !cookie) {
            free(cookie);
            send_text(fd, 400, "Bad Request", "text/html; charset=utf-8", NULL, "bad request");
            free(req);
            return;
        }
        body = req + head;
        form_get(body, "room", room, sizeof room);
        form_get(body, "min_level", level, sizeof level);
        form_get(body, "dedupe", dedupe, sizeof dedupe);
        form_get(body, "gift_only", gift_only, sizeof gift_only);
        form_get(body, "cookie", cookie, COOKIE_MAX);
        service_set_room(room);
        service_set_filter(parse_level(level), dedupe[0] == '1', gift_only[0] == '1');
        service_set_cookie(cookie);
        free(cookie);
        send_text(fd, 303, "See Other", "text/html; charset=utf-8", "Location: /\r\n", "");
        free(req);
        return;
    }
    send_text(fd, 404, "Not Found", "text/html; charset=utf-8", NULL, "not found");
    free(req);
}

static void *http_thread(void *arg) {
    int port = *(int *)arg;
    free(arg);
    for (;;) {
        int srv;
        int on = 1;
        struct sockaddr_in addr;
        srv = socket(AF_INET, SOCK_STREAM, 0);
        if (srv < 0) {
            sleep(3);
            continue;
        }
        setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on);
        memset(&addr, 0, sizeof addr);
        addr.sin_family = AF_INET;
        addr.sin_port = htons((unsigned short)port);
        addr.sin_addr.s_addr = htonl(INADDR_ANY);
        if (bind(srv, (struct sockaddr *)&addr, sizeof addr) != 0 || listen(srv, 8) != 0) {
            fprintf(stderr, "配置端口 %d 绑定失败: %s，3 秒后重试\n", port, strerror(errno));
            close(srv);
            sleep(3);
            continue;
        }
        printf("配置页面 http://0.0.0.0:%d/\n", port);
        fflush(stdout);
        for (;;) {
            int c = accept(srv, NULL, NULL);
            if (c < 0) {
                if (errno == EINTR) {
                    continue;
                }
                fprintf(stderr, "配置端口接受连接失败: %s\n", strerror(errno));
                break;
            }
            handle_client(c);
            close(c);
        }
        close(srv);
    }
    return NULL;
}

void service_start_http(int port) {
    pthread_t th;
    int *arg;
    if (g_http_started) {
        return;
    }
    arg = malloc(sizeof *arg);
    if (!arg) {
        fprintf(stderr, "无法启动配置端口\n");
        return;
    }
    *arg = port;
    if (pthread_create(&th, NULL, http_thread, arg) != 0) {
        fprintf(stderr, "无法启动配置端口\n");
        free(arg);
        return;
    }
    pthread_detach(th);
    g_http_started = 1;
}
