#ifndef UCLIBC_COMPAT_FENV_H
#define UCLIBC_COMPAT_FENV_H

/* Luckfox uClibc 没有 fenv.h。QuickJS 只包含这个头，签名计算不改舍入模式。 */
typedef struct { int dummy; } fenv_t;

#define FE_TONEAREST  0
#define FE_DOWNWARD   1
#define FE_UPWARD     2
#define FE_TOWARDZERO 3
#define FE_ALL_EXCEPT 0

static inline int feclearexcept(int excepts) { (void)excepts; return 0; }
static inline int fegetexceptflag(int *flagp, int excepts) { (void)flagp; (void)excepts; return 0; }
static inline int feraiseexcept(int excepts) { (void)excepts; return 0; }
static inline int fesetexceptflag(const int *flagp, int excepts) { (void)flagp; (void)excepts; return 0; }
static inline int fetestexcept(int excepts) { (void)excepts; return 0; }
static inline int fegetround(void) { return FE_TONEAREST; }
static inline int fesetround(int mode) { (void)mode; return 0; }
static inline int fegetenv(fenv_t *envp) { (void)envp; return 0; }
static inline int feholdexcept(fenv_t *envp) { (void)envp; return 0; }
static inline int fesetenv(const fenv_t *envp) { (void)envp; return 0; }
static inline int feupdateenv(const fenv_t *envp) { (void)envp; return 0; }

#endif
