#ifndef DOUYIN_WS_H
#define DOUYIN_WS_H

#include <stddef.h>
#include <stdint.h>

typedef struct ws_conn ws_conn;

/* 0 成功，-1 失败，-2 握手返回 DEVICE_BLOCKED。 */
int ws_connect(const char *wss_url, const char *cookie, const char *user_agent, ws_conn **out, char **fail);
void ws_close(ws_conn *ws);
int ws_send_binary(ws_conn *ws, const uint8_t *data, size_t n);
/* 1 收到一帧，0 超时，-1 错误或关闭。opcode 为 WebSocket opcode。 */
int ws_recv(ws_conn *ws, int timeout_ms, int *opcode, uint8_t **data, size_t *n);

#endif
