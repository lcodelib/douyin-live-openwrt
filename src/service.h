#ifndef DOUYIN_SERVICE_H
#define DOUYIN_SERVICE_H

#include <stddef.h>

#define SERVICE_HTTP_PORT 8888
#define SERVICE_CONF "douyin-live.conf"
#define COOKIE_MAX 8192

void service_init(const char *conf_path);
/* 空字符串表示清空房间。非法内容返回 -1，不改当前房间。 */
int service_set_room(const char *text);
void service_get_room(char *out, size_t out_n, unsigned *gen);
unsigned service_generation(void);
void service_set_state(const char *state);
void service_set_filter(int min_level, int dedupe, int gift_only);
void service_get_filter(int *min_level, int *dedupe, int *gift_only);
void service_set_cookie(const char *text);
void service_get_cookie(char *out, size_t out_n);
/* 等级不够、只要礼物时的普通弹幕，或同一人重复弹幕时返回 0。kind 1 为礼物，礼物不去重。 */
int service_allow_chat(const char *uid, const char *nick, const char *text, int level, int kind);
void service_add_chat(const char *nick, const char *text, int level, int kind);
/* 新的一行返回 1，同一人同一礼物连击数量升高时改写原行返回 0，丢掉返回 -1。相同数量的再次赠送算新消息。 */
int service_add_gift(const char *uid, const char *nick, const char *name, const char *text, int level,
                     unsigned long long count);
void service_start_http(int port);

#endif
