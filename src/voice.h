#ifndef DOUYIN_VOICE_H
#define DOUYIN_VOICE_H

void voice_start(const char *tty, int baud);
void voice_say(const char *text);
void voice_clear(void);
void voice_set_enabled(int on);
int voice_enabled(void);

#endif
