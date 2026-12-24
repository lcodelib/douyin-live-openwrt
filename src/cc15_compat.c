#include <stddef.h>

/* uClibc 0.9.33 没有 malloc_usable_size。QuickJS 用返回值做统计，返回 0 表示没有额外块大小。 */
size_t malloc_usable_size(void *ptr) {
    (void)ptr;
    return 0;
}
