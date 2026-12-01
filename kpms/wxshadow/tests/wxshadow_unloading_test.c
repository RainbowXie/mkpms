#include <stdio.h>
#include <stdint.h>

/* 原子桩 */
typedef struct { volatile int counter; } atomic_t;
static atomic_t wx_unloading = { 0 };
#define atomic_read(v) ((v)->counter)
#define atomic_set(v, i) ((v)->counter = (i))

/* wx_unloading 短路语义（同步自修改后的 wxshadow.c） */
static int brk_hook_fn_with_short(int state_before)
{
    if (atomic_read(&wx_unloading))
        return 0;
    return state_before ? 1 : -1; /* 模拟真 handler */
}

static int failures = 0;
#define CHECK(c, m) do { if (!(c)) { fprintf(stderr, "FAIL: %s\n", m); failures++; } \
                         else { printf("ok: %s\n", m); } } while (0)

int main(void)
{
    /* 1. 未卸载：handler 正常处理 */
    atomic_set(&wx_unloading, 0);
    CHECK(brk_hook_fn_with_short(1) == 1, "loaded: handler processes");

    /* 2. 置卸载标志：handler 短路返回 0（不触达状态） */
    atomic_set(&wx_unloading, 1);
    CHECK(brk_hook_fn_with_short(1) == 0, "unloading: short-circuit to 0");
    CHECK(brk_hook_fn_with_short(0) == 0, "unloading: no state access");

    /* 3. 未卸载时负数返回保留 */
    atomic_set(&wx_unloading, 0);
    CHECK(brk_hook_fn_with_short(0) == -1, "loaded: error propagate");

    printf("failures=%d\n", failures);
    return failures ? 1 : 0;
}
