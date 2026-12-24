#ifndef DOUYIN_PB_H
#define DOUYIN_PB_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    const uint8_t *p;
    size_t n;
} pb_view;

typedef struct {
    uint8_t *data;
    size_t len;
    size_t cap;
} pb_buf;

void pb_buf_init(pb_buf *b);
void pb_buf_free(pb_buf *b);
int pb_buf_add(pb_buf *b, const void *p, size_t n);

int pb_put_varint_field(pb_buf *b, uint32_t field, uint64_t value);
int pb_put_bytes_field(pb_buf *b, uint32_t field, const void *p, size_t n);

typedef struct {
    uint64_t log_id;
    char *payload_type;
    pb_view payload;
} pb_frame;

typedef struct {
    char *method;
    pb_view payload;
} pb_message;

typedef struct {
    pb_message *items;
    size_t count;
    char *cursor;
    char *internal_ext;
    char *push_server;
    char *route_params;
    int need_ack;
} pb_response;

void pb_frame_clear(pb_frame *f);
void pb_response_clear(pb_response *r);

int pb_parse_frame(const uint8_t *data, size_t n, pb_frame *out);
int pb_parse_response(const uint8_t *data, size_t n, pb_response *out);
int pb_chat_text(pb_view msg, char **nick, char **content, char **uid, int *level);
int pb_gift_text(pb_view msg, char **nick, char **uid, int *level, char **name,
                 unsigned long long *count, unsigned long long *diamond, int *repeat_end);
int pb_binding_gift(pb_view msg, pb_view *gift);
int pb_user_nick(pb_view user, char **nick);

#endif
