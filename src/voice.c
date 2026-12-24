#include "voice.h"
#include "gbk_table.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/time.h>
#include <termios.h>
#include <unistd.h>

#define VOICE_TEXT 256

struct voice_item {
    char text[VOICE_TEXT];
    struct voice_item *next;
};

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cv = PTHREAD_COND_INITIALIZER;
static char g_tty[128];
static int g_baud = 115200;
static struct voice_item *g_head;
static struct voice_item *g_tail;
static int g_q_n;
static unsigned g_q_gen;
static int g_started;
static int g_enabled = 1;
static int g_fd = -1;
static int g_warned;
static int g_chip_talks;

static speed_t baud_flag(int baud) {
    if (baud == 9600) {
        return B9600;
    }
    if (baud == 57600) {
        return B57600;
    }
    if (baud == 460800) {
#ifdef B460800
        return B460800;
#else
        return B115200;
#endif
    }
    return B115200;
}

static void queue_clear_locked(void) {
    while (g_head) {
        struct voice_item *next = g_head->next;
        free(g_head);
        g_head = next;
    }
    g_tail = NULL;
    g_q_n = 0;
}

static int queue_push_locked(const char *text, int front) {
    struct voice_item *item = malloc(sizeof *item);
    if (!item) {
        fprintf(stderr, "播报队列内存不足，本句未能入队\n");
        return -1;
    }
    strncpy(item->text, text, VOICE_TEXT - 1);
    item->text[VOICE_TEXT - 1] = '\0';
    item->next = NULL;
    if (!g_head) {
        g_head = g_tail = item;
    } else if (front) {
        item->next = g_head;
        g_head = item;
    } else {
        g_tail->next = item;
        g_tail = item;
    }
    g_q_n++;
    return 0;
}

static void voice_close(void) {
    if (g_fd >= 0) {
        close(g_fd);
        g_fd = -1;
    }
}

static int voice_open(void) {
    struct termios tio;
    speed_t speed;
    if (g_fd >= 0) {
        return 0;
    }
    if (!g_tty[0]) {
        return -1;
    }
    g_fd = open(g_tty, O_RDWR | O_NOCTTY | O_NONBLOCK);
    if (g_fd < 0) {
        if (!g_warned) {
            fprintf(stderr, "打开语音串口失败 %s: %s\n", g_tty, strerror(errno));
            g_warned = 1;
        }
        return -1;
    }
    if (tcgetattr(g_fd, &tio) != 0) {
        fprintf(stderr, "读取语音串口参数失败: %s\n", strerror(errno));
        voice_close();
        return -1;
    }
    cfmakeraw(&tio);
    tio.c_cflag |= (CLOCAL | CREAD);
    tio.c_cflag &= ~CSIZE;
    tio.c_cflag |= CS8;
    tio.c_cflag &= ~PARENB;
    tio.c_cflag &= ~CSTOPB;
    tio.c_cflag &= ~CRTSCTS;
    speed = baud_flag(g_baud);
    cfsetispeed(&tio, speed);
    cfsetospeed(&tio, speed);
    tio.c_cc[VMIN] = 0;
    tio.c_cc[VTIME] = 0;
    if (tcsetattr(g_fd, TCSANOW, &tio) != 0) {
        fprintf(stderr, "设置语音串口失败: %s\n", strerror(errno));
        voice_close();
        return -1;
    }
    tcflush(g_fd, TCIOFLUSH);
    g_warned = 0;
    g_chip_talks = 0;
    printf("语音串口 %s 波特率 %d\n", g_tty, g_baud);
    fflush(stdout);
    return 0;
}

static int write_all(const unsigned char *buf, int n) {
    int off = 0;
    while (off < n) {
        ssize_t w = write(g_fd, buf + off, (size_t)(n - off));
        if (w < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                usleep(10000);
                continue;
            }
            return -1;
        }
        off += (int)w;
    }
    return 0;
}

static int read_byte(unsigned char *out, int timeout_ms) {
    fd_set rfds;
    struct timeval tv;
    int rc;
    FD_ZERO(&rfds);
    FD_SET(g_fd, &rfds);
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    rc = select(g_fd + 1, &rfds, NULL, NULL, &tv);
    if (rc <= 0) {
        return -1;
    }
    if (read(g_fd, out, 1) != 1) {
        return -1;
    }
    return 0;
}

static long now_ms(void) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (long)tv.tv_sec * 1000L + tv.tv_usec / 1000L;
}

static int utf8_chars(const char *s) {
    int n = 0;
    if (!s) {
        return 0;
    }
    while (*s) {
        unsigned char c = (unsigned char)*s;
        if ((c & 0xC0) != 0x80) {
            n++;
        }
        s++;
    }
    return n;
}

static int estimate_ms(const char *text) {
    int ms = 600 + utf8_chars(text) * 400;
    if (ms < 1600) {
        ms = 1600;
    }
    if (ms > 60000) {
        ms = 60000;
    }
    return ms;
}

static int query_status(void) {
    unsigned char q[4] = {0xFD, 0x00, 0x01, 0x21};
    usleep(30000);
    return write_all(q, 4);
}

/* 等到芯片空闲。没有回传时按句子长度等待，避免下一句打断当前播报。 */
static int wait_until_idle(int estimate, int query_if_silent) {
    long start = now_ms();
    long hard = start + 60000;
    long next_query = start + 400;
    int ack = 0;
    int busy = 0;
    int any = 0;
    while (now_ms() < hard) {
        unsigned char b = 0;
        long now;
        if (read_byte(&b, 50) == 0) {
            any = 1;
            g_chip_talks = 1;
            if (b == 0x41) {
                ack = 1;
            } else if (b == 0x4E) {
                busy = 1;
            } else if (b == 0x4F) {
                usleep(30000);
                return 0;
            } else if (b == 0x45) {
                fprintf(stderr, "语音模块返回 0x45，本句未合成\n");
                usleep(30000);
                return 0;
            }
            continue;
        }
        now = now_ms();
        if (!any && now >= start + estimate) {
            if (query_if_silent) {
                fprintf(stderr, "语音模块未确认接收\n");
            }
            usleep(30000);
            return 0;
        }
        if ((ack || busy || g_chip_talks) && now >= next_query) {
            if (query_status() != 0) {
                return -1;
            }
            next_query = now + 400;
        }
    }
    fprintf(stderr, "语音模块未回报播放结束\n");
    usleep(30000);
    return 0;
}

/* 0 已发出，1 本句无法合成，-1 串口失败，需要留在队列里重试。 */
static int speak_one(const char *text) {
    unsigned char gbk[512];
    unsigned char frame[520];
    int n;
    int data_len;
    int estimate;
    if (voice_open() != 0) {
        return -1;
    }
    n = utf8_to_gbk(text, gbk, (int)sizeof gbk);
    if (n <= 0) {
        return 1;
    }
    if (n > 4000) {
        n = 4000;
    }
    estimate = estimate_ms(text);
    if (g_chip_talks) {
        if (query_status() != 0) {
            fprintf(stderr, "语音串口发送失败: %s\n", strerror(errno));
            voice_close();
            return -1;
        }
        if (wait_until_idle(estimate, 0) < 0) {
            voice_close();
            return -1;
        }
    }
    data_len = n + 2;
    frame[0] = 0xFD;
    frame[1] = (unsigned char)((data_len >> 8) & 0xFF);
    frame[2] = (unsigned char)(data_len & 0xFF);
    frame[3] = 0x01;
    frame[4] = 0x01;
    memcpy(frame + 5, gbk, (size_t)n);
    if (write_all(frame, n + 5) != 0) {
        fprintf(stderr, "语音串口发送失败: %s\n", strerror(errno));
        voice_close();
        return -1;
    }
    printf("[播报] %s\n", text);
    fflush(stdout);
    if (wait_until_idle(estimate, 1) < 0) {
        voice_close();
        return -1;
    }
    return 0;
}

static void *voice_thread(void *arg) {
    (void)arg;
    for (;;) {
        char text[VOICE_TEXT];
        unsigned gen;
        int rc;
        pthread_mutex_lock(&g_mu);
        while (g_q_n == 0) {
            pthread_cond_wait(&g_cv, &g_mu);
        }
        memcpy(text, g_head->text, VOICE_TEXT);
        gen = g_q_gen;
        pthread_mutex_unlock(&g_mu);
        rc = speak_one(text);
        pthread_mutex_lock(&g_mu);
        if (g_q_gen != gen) {
            pthread_mutex_unlock(&g_mu);
            continue;
        }
        if (rc < 0) {
            pthread_mutex_unlock(&g_mu);
            usleep(200000);
            continue;
        }
        if (g_head) {
            struct voice_item *done = g_head;
            g_head = done->next;
            if (!g_head) {
                g_tail = NULL;
            }
            free(done);
            if (g_q_n > 0) {
                g_q_n--;
            }
        }
        pthread_mutex_unlock(&g_mu);
    }
    return NULL;
}

void voice_start(const char *tty, int baud) {
    pthread_t th;
    if (g_started) {
        return;
    }
    if (tty) {
        strncpy(g_tty, tty, sizeof g_tty - 1);
        g_tty[sizeof g_tty - 1] = '\0';
    }
    if (baud == 9600 || baud == 57600 || baud == 115200 || baud == 460800) {
        g_baud = baud;
    }
    if (!g_tty[0]) {
        printf("未配置语音串口，串口播报关闭\n");
        fflush(stdout);
        g_started = 1;
        return;
    }
    if (pthread_create(&th, NULL, voice_thread, NULL) != 0) {
        fprintf(stderr, "无法启动语音播报线程\n");
        return;
    }
    pthread_detach(th);
    g_started = 1;
}

void voice_say(const char *text) {
    if (!g_started || !g_enabled || !g_tty[0] || !text || !text[0]) {
        return;
    }
    pthread_mutex_lock(&g_mu);
    if (queue_push_locked(text, 0) == 0) {
        pthread_cond_signal(&g_cv);
    }
    pthread_mutex_unlock(&g_mu);
}

void voice_clear(void) {
    pthread_mutex_lock(&g_mu);
    g_q_gen++;
    queue_clear_locked();
    pthread_mutex_unlock(&g_mu);
}

void voice_set_enabled(int on) {
    g_enabled = on ? 1 : 0;
    if (!g_enabled) {
        voice_clear();
    }
}

int voice_enabled(void) {
    return g_enabled;
}
