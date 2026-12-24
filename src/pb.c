#include "pb.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void pb_buf_init(pb_buf *b) {
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
}

void pb_buf_free(pb_buf *b) {
    free(b->data);
    b->data = NULL;
    b->len = b->cap = 0;
}

int pb_buf_add(pb_buf *b, const void *p, size_t n) {
    if (b->len + n > b->cap) {
        size_t cap = b->cap ? b->cap : 64;
        while (cap < b->len + n) {
            cap *= 2;
        }
        uint8_t *next = realloc(b->data, cap);
        if (!next) {
            return -1;
        }
        b->data = next;
        b->cap = cap;
    }
    if (n) {
        memcpy(b->data + b->len, p, n);
    }
    b->len += n;
    return 0;
}

static int put_varint(pb_buf *b, uint64_t v) {
    uint8_t tmp[10];
    size_t n = 0;
    do {
        uint8_t byte = v & 0x7f;
        v >>= 7;
        if (v) {
            byte |= 0x80;
        }
        tmp[n++] = byte;
    } while (v);
    return pb_buf_add(b, tmp, n);
}

int pb_put_varint_field(pb_buf *b, uint32_t field, uint64_t value) {
    if (put_varint(b, ((uint64_t)field << 3) | 0) != 0) {
        return -1;
    }
    return put_varint(b, value);
}

int pb_put_bytes_field(pb_buf *b, uint32_t field, const void *p, size_t n) {
    if (put_varint(b, ((uint64_t)field << 3) | 2) != 0) {
        return -1;
    }
    if (put_varint(b, n) != 0) {
        return -1;
    }
    return pb_buf_add(b, p, n);
}

static int take_varint(pb_view *b, uint64_t *out) {
    uint64_t v = 0;
    int shift = 0;
    while (b->n) {
        uint8_t byte = *b->p++;
        b->n--;
        v |= (uint64_t)(byte & 0x7f) << shift;
        if (!(byte & 0x80)) {
            *out = v;
            return 0;
        }
        shift += 7;
        if (shift > 63) {
            return -1;
        }
    }
    return -1;
}

static int take_len(pb_view *b, pb_view *slice) {
    uint64_t n = 0;
    if (take_varint(b, &n) != 0 || n > b->n) {
        return -1;
    }
    slice->p = b->p;
    slice->n = (size_t)n;
    b->p += n;
    b->n -= (size_t)n;
    return 0;
}

static int skip(pb_view *b, int wire) {
    uint64_t n = 0;
    pb_view slice;
    switch (wire) {
    case 0:
        return take_varint(b, &n);
    case 1:
        if (b->n < 8) {
            return -1;
        }
        b->p += 8;
        b->n -= 8;
        return 0;
    case 2:
        return take_len(b, &slice);
    case 5:
        if (b->n < 4) {
            return -1;
        }
        b->p += 4;
        b->n -= 4;
        return 0;
    default:
        return -1;
    }
}

static char *dup_view(pb_view v) {
    char *s = malloc(v.n + 1);
    if (!s) {
        return NULL;
    }
    if (v.n) {
        memcpy(s, v.p, v.n);
    }
    s[v.n] = '\0';
    return s;
}

static int field(pb_view *b, uint32_t *num, int *wire, pb_view *slice, uint64_t *varint) {
    uint64_t key = 0;
    if (take_varint(b, &key) != 0) {
        return -1;
    }
    *num = (uint32_t)(key >> 3);
    *wire = (int)(key & 7);
    if (*wire == 0) {
        return take_varint(b, varint);
    }
    if (*wire == 2) {
        return take_len(b, slice);
    }
    return skip(b, *wire);
}

void pb_frame_clear(pb_frame *f) {
    free(f->payload_type);
    f->payload_type = NULL;
}

void pb_response_clear(pb_response *r) {
    size_t i;
    for (i = 0; i < r->count; i++) {
        free(r->items[i].method);
    }
    free(r->items);
    free(r->cursor);
    free(r->internal_ext);
    free(r->push_server);
    free(r->route_params);
    memset(r, 0, sizeof *r);
}

static int append_text(char **buf, const char *extra) {
    size_t n = *buf ? strlen(*buf) : 0;
    size_t m = strlen(extra);
    char *next = realloc(*buf, n + m + 1);
    if (!next) {
        return -1;
    }
    memcpy(next + n, extra, m + 1);
    *buf = next;
    return 0;
}

static int route_pair(pb_view msg, char **key, char **val) {
    *key = NULL;
    *val = NULL;
    while (msg.n) {
        uint32_t num = 0;
        int wire = 0;
        pb_view slice = {0};
        uint64_t varint = 0;
        if (field(&msg, &num, &wire, &slice, &varint) != 0) {
            free(*key);
            free(*val);
            *key = *val = NULL;
            return -1;
        }
        if (num == 1 && wire == 2 && !*key) {
            *key = dup_view(slice);
        } else if (num == 2 && wire == 2 && !*val) {
            *val = dup_view(slice);
        }
    }
    return (*key && *val) ? 0 : -1;
}

static void append_route(char **out, pb_view entry) {
    char *key = NULL;
    char *val = NULL;
    char *piece;
    size_t i;
    if (route_pair(entry, &key, &val) != 0) {
        free(key);
        free(val);
        return;
    }
    piece = malloc(strlen(key) * 3 + strlen(val) * 3 + 3);
    if (!piece) {
        free(key);
        free(val);
        return;
    }
    piece[0] = '\0';
    if (*out && (*out)[0]) {
        strcat(piece, "&");
    }
    strcat(piece, key);
    strcat(piece, "=");
    i = strlen(piece);
    {
        const char *s = val;
        while (*s && i + 4 < strlen(key) * 3 + strlen(val) * 3 + 3) {
            unsigned char c = (unsigned char)*s++;
            if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                c == '.' || c == '_' || c == '-' || c == '~') {
                piece[i++] = (char)c;
            } else {
                snprintf(piece + i, 4, "%%%02X", c);
                i += 3;
            }
        }
        piece[i] = '\0';
    }
    append_text(out, piece);
    free(piece);
    free(key);
    free(val);
}

int pb_parse_frame(const uint8_t *data, size_t n, pb_frame *out) {
    pb_view b = {data, n};
    memset(out, 0, sizeof *out);
    while (b.n) {
        uint32_t num = 0;
        int wire = 0;
        pb_view slice = {0};
        uint64_t varint = 0;
        if (field(&b, &num, &wire, &slice, &varint) != 0) {
            pb_frame_clear(out);
            return -1;
        }
        if (num == 2 && wire == 0) {
            out->log_id = varint;
        } else if (num == 7 && wire == 2) {
            free(out->payload_type);
            out->payload_type = dup_view(slice);
        } else if (num == 8 && wire == 2) {
            out->payload = slice;
        }
    }
    return 0;
}

int pb_parse_response(const uint8_t *data, size_t n, pb_response *out) {
    pb_view b = {data, n};
    memset(out, 0, sizeof *out);
    while (b.n) {
        uint32_t num = 0;
        int wire = 0;
        pb_view slice = {0};
        uint64_t varint = 0;
        if (field(&b, &num, &wire, &slice, &varint) != 0) {
            pb_response_clear(out);
            return -1;
        }
        if (num == 1 && wire == 2) {
            pb_view msg = slice;
            char *method = NULL;
            pb_view payload = {0};
            int saw_payload = 0;
            while (msg.n) {
                uint32_t mnum = 0;
                int mwire = 0;
                pb_view mslice = {0};
                uint64_t mv = 0;
                if (field(&msg, &mnum, &mwire, &mslice, &mv) != 0) {
                    free(method);
                    pb_response_clear(out);
                    return -1;
                }
                if (mnum == 1 && mwire == 2) {
                    free(method);
                    method = dup_view(mslice);
                } else if (mnum == 2 && mwire == 2) {
                    payload = mslice;
                    saw_payload = 1;
                }
            }
            pb_message *next = realloc(out->items, (out->count + 1) * sizeof *next);
            if (!next) {
                free(method);
                pb_response_clear(out);
                return -1;
            }
            out->items = next;
            out->items[out->count].method = method;
            out->items[out->count].payload = saw_payload ? payload : (pb_view){0};
            out->count++;
        } else if (num == 2 && wire == 2) {
            free(out->cursor);
            out->cursor = dup_view(slice);
        } else if (num == 5 && wire == 2) {
            free(out->internal_ext);
            out->internal_ext = dup_view(slice);
        } else if (num == 7 && wire == 2) {
            append_route(&out->route_params, slice);
        } else if (num == 9 && wire == 0) {
            out->need_ack = varint != 0;
        } else if (num == 10 && wire == 2) {
            free(out->push_server);
            out->push_server = dup_view(slice);
        }
    }
    return 0;
}

static int nested_string(pb_view msg, uint32_t want, char **out) {
    while (msg.n) {
        uint32_t num = 0;
        int wire = 0;
        pb_view slice = {0};
        uint64_t varint = 0;
        if (field(&msg, &num, &wire, &slice, &varint) != 0) {
            return -1;
        }
        if (num == want && wire == 2) {
            *out = dup_view(slice);
            return *out ? 0 : -1;
        }
    }
    return 0;
}

int pb_user_nick(pb_view user, char **nick) {
    *nick = NULL;
    return nested_string(user, 3, nick);
}

static void chat_clear(char **nick, char **content, char **uid, int *level) {
    free(*nick);
    free(*content);
    free(*uid);
    *nick = *content = *uid = NULL;
    *level = 0;
}

static int grade_level(pb_view grade, int *level) {
    while (grade.n) {
        uint32_t num = 0;
        int wire = 0;
        pb_view slice = {0};
        uint64_t varint = 0;
        if (field(&grade, &num, &wire, &slice, &varint) != 0) {
            return -1;
        }
        if (num == 6 && wire == 0 && varint <= 100000) {
            *level = (int)varint;
        }
    }
    return 0;
}

static int user_fields(pb_view user, char **nick, char **uid, int *level) {
    uint64_t id = 0;
    int saw_id = 0;
    *nick = NULL;
    *uid = NULL;
    *level = 0;
    while (user.n) {
        uint32_t num = 0;
        int wire = 0;
        pb_view slice = {0};
        uint64_t varint = 0;
        if (field(&user, &num, &wire, &slice, &varint) != 0) {
            free(*nick);
            free(*uid);
            *nick = *uid = NULL;
            *level = 0;
            return -1;
        }
        if (num == 1 && wire == 0) {
            id = varint;
            saw_id = 1;
        } else if (num == 3 && wire == 2 && !*nick) {
            *nick = dup_view(slice);
            if (!*nick) {
                free(*uid);
                *uid = NULL;
                return -1;
            }
        } else if (num == 23 && wire == 2) {
            if (grade_level(slice, level) != 0) {
                free(*nick);
                free(*uid);
                *nick = *uid = NULL;
                return -1;
            }
        } else if (num == 1028 && wire == 2) {
            free(*uid);
            *uid = dup_view(slice);
            if (!*uid) {
                free(*nick);
                *nick = NULL;
                return -1;
            }
        }
    }
    if ((!*uid || !(*uid)[0]) && saw_id && id) {
        char buf[32];
        free(*uid);
        snprintf(buf, sizeof buf, "%llu", (unsigned long long)id);
        *uid = strdup(buf);
        if (!*uid) {
            free(*nick);
            *nick = NULL;
            return -1;
        }
    }
    return 0;
}

int pb_chat_text(pb_view msg, char **nick, char **content, char **uid, int *level) {
    *nick = NULL;
    *content = NULL;
    *uid = NULL;
    *level = 0;
    while (msg.n) {
        uint32_t num = 0;
        int wire = 0;
        pb_view slice = {0};
        uint64_t varint = 0;
        if (field(&msg, &num, &wire, &slice, &varint) != 0) {
            chat_clear(nick, content, uid, level);
            return -1;
        }
        if (num == 2 && wire == 2 && !*nick && !*uid) {
            if (user_fields(slice, nick, uid, level) != 0) {
                free(*content);
                *content = NULL;
                return -1;
            }
        } else if (num == 3 && wire == 2 && !*content) {
            *content = dup_view(slice);
            if (!*content) {
                chat_clear(nick, content, uid, level);
                return -1;
            }
        }
    }
    return 0;
}

static int gift_fields(pb_view gift, char **name, unsigned long long *diamond) {
    *name = NULL;
    *diamond = 0;
    while (gift.n) {
        uint32_t num = 0;
        int wire = 0;
        pb_view slice = {0};
        uint64_t varint = 0;
        if (field(&gift, &num, &wire, &slice, &varint) != 0) {
            free(*name);
            *name = NULL;
            return -1;
        }
        if (num == 12 && wire == 0) {
            *diamond = varint;
        } else if (num == 16 && wire == 2 && !*name) {
            *name = dup_view(slice);
            if (!*name) {
                return -1;
            }
        }
    }
    return 0;
}

int pb_gift_text(pb_view msg, char **nick, char **uid, int *level, char **name,
                 unsigned long long *count, unsigned long long *diamond, int *repeat_end) {
    unsigned long long combo = 0;
    unsigned long long total = 0;
    unsigned long long repeat = 0;
    *nick = NULL;
    *uid = NULL;
    *name = NULL;
    *level = 0;
    *count = 1;
    *diamond = 0;
    *repeat_end = 0;
    while (msg.n) {
        uint32_t num = 0;
        int wire = 0;
        pb_view slice = {0};
        uint64_t varint = 0;
        if (field(&msg, &num, &wire, &slice, &varint) != 0) {
            chat_clear(nick, name, uid, level);
            return -1;
        }
        if (num == 5 && wire == 0) {
            repeat = varint;
        } else if (num == 6 && wire == 0) {
            combo = varint;
        } else if (num == 7 && wire == 2 && !*nick && !*uid) {
            if (user_fields(slice, nick, uid, level) != 0) {
                free(*name);
                *name = NULL;
                return -1;
            }
        } else if (num == 9 && wire == 0) {
            *repeat_end = varint ? 1 : 0;
        } else if (num == 15 && wire == 2 && !*name) {
            if (gift_fields(slice, name, diamond) != 0) {
                chat_clear(nick, name, uid, level);
                return -1;
            }
        } else if (num == 29 && wire == 0) {
            total = varint;
        } else if (num == 44 && wire == 0) {
            if (!repeat) {
                repeat = varint;
            }
        }
    }
    if (combo) {
        *count = combo;
    } else if (total) {
        *count = total;
    } else if (repeat) {
        *count = repeat;
    }
    return 0;
}

int pb_binding_gift(pb_view msg, pb_view *gift) {
    *gift = (pb_view){0};
    while (msg.n) {
        uint32_t num = 0;
        int wire = 0;
        pb_view slice = {0};
        uint64_t varint = 0;
        if (field(&msg, &num, &wire, &slice, &varint) != 0) {
            return -1;
        }
        if (num == 1 && wire == 2 && slice.n) {
            *gift = slice;
            return 0;
        }
    }
    return -1;
}
