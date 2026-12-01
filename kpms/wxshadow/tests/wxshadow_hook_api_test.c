/*
 * wxshadow 多内核版本 hook API 兼容 host 测试。
 *
 * 覆盖 wxshadow-419-compat 的纯逻辑部分：
 *  - RESOLVE_CHAIN/RESOLVE_CHAIN_IDX 探测矩阵（优先级即链序、未来名插入）
 *  - 双 struct 布局 offsetof 断言（4.19 vs 5.10+ 不同构，fn 位置不同）
 *  - wx_quiesce_hooks 原子三态语义（0 none / 1 in-flight / 2 done）
 *  - exit 侧 quiesce 状态分发（done 跳过 / in-flight 跳过 / none 手动摘除+警告）
 *
 * 符号解析/hook 注册仍属内核逻辑，host 侧同步副本。
 */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <stddef.h>

/* ========== 内核类型/原语桩 ========== */
struct list_head { struct list_head *next, *prev; };
typedef unsigned short u16;
typedef unsigned int u32;
struct pt_regs;

typedef struct { volatile int counter; } atomic_t;
#define atomic_read(v) ((v)->counter)
#define atomic_set(v, i) ((v)->counter = (i))
#define atomic_cmpxchg(v, o, n) ({ int _old = (v)->counter; if (_old == (o)) (v)->counter = (n); _old; })
#define ATOMIC_INIT(i) { (i) }
#define smp_mb() do { } while (0)

/* 模拟 kallsyms 表：名字→地址（0=不存在） */
struct sym { const char *name; void *addr; };
static struct sym symtab[8];
static int nsyms;

static void symtab_reset(void) { nsyms = 0; memset(symtab, 0, sizeof(symtab)); }
static void sym_add(const char *name, void *addr)
{ symtab[nsyms].name = name; symtab[nsyms].addr = addr; nsyms++; }

static void *lookup_name_safe(const char *name)
{
    for (int i = 0; i < nsyms; i++)
        if (!strcmp(symtab[i].name, name))
            return symtab[i].addr;
    return 0;
}

/* ========== 副本：wxshadow_scan.c 的链探测宏 ========== */
#define RESOLVE_CHAIN_IDX(dest, idxvar, ...) do { \
    static const char *const _names[] = { __VA_ARGS__ }; \
    dest = 0; \
    idxvar = -1; \
    for (unsigned int _i = 0; _i < sizeof(_names)/sizeof(_names[0]); _i++) { \
        dest = (void *)lookup_name_safe(_names[_i]); \
        if (dest) { idxvar = (int)_i; break; } \
    } \
} while (0)

#define RESOLVE_CHAIN(dest, ...) do { \
    int _skip_idx; \
    RESOLVE_CHAIN_IDX(dest, _skip_idx, __VA_ARGS__); \
} while (0)

/* ========== 副本：resolve_symbols 的注册 API 段 ========== */
static void (*kfunc_register_user_break_hook)(void *hook);
static void (*kfunc_register_user_step_hook)(void *hook);
static void (*kfunc_unregister_user_break_hook)(void *hook);
static void (*kfunc_unregister_user_step_hook)(void *hook);
static int wx_break_layout_419;
static atomic_t wx_hooks_quiesced_atomic = ATOMIC_INIT(0);

static int wx_hooks_registered;
enum { HOOK_NONE, HOOK_DIRECT, HOOK_REGISTER };
static int hook_method = HOOK_REGISTER;

static int resolve_register_api(void)
{
    int _break_idx = -1;

    RESOLVE_CHAIN_IDX(kfunc_register_user_break_hook, _break_idx,
                      "register_user_break_hook", "register_break_hook");
    RESOLVE_CHAIN(kfunc_register_user_step_hook,
                  "register_user_step_hook", "register_step_hook");

    /* 布局只由 break 符号自身的链位决定 */
    wx_break_layout_419 = (_break_idx == 1);

    RESOLVE_CHAIN(kfunc_unregister_user_break_hook,
                  "unregister_user_break_hook", "unregister_break_hook");
    RESOLVE_CHAIN(kfunc_unregister_user_step_hook,
                  "unregister_user_step_hook", "unregister_step_hook");
    return 0;
}

/* 副本：register 方法可用性（两指针皆非空才进 REGISTER 分支） */
static int register_method_available(void)
{
    return kfunc_register_user_break_hook && kfunc_register_user_step_hook;
}

/* ========== 副本：wx_quiesce_hooks 语义 ========== */
static int unreg_break_calls, unreg_step_calls;
static void fake_unreg_break(void *h) { (void)h; unreg_break_calls++; }
static void fake_unreg_step(void *h)  { (void)h; unreg_step_calls++;  }

static int wx_quiesce_hooks(void)
{
    int state;

    if (hook_method != HOOK_REGISTER || !wx_hooks_registered)
        return -22;

    if (!kfunc_unregister_user_step_hook || !kfunc_unregister_user_break_hook)
        return -38;

    state = atomic_cmpxchg(&wx_hooks_quiesced_atomic, 0, 1);
    if (state == 2)
        return 0;
    if (state == 1)
        return -16;

    kfunc_unregister_user_step_hook((void *)0x2222);
    kfunc_unregister_user_break_hook((void *)0x1111);

    smp_mb();
    atomic_set(&wx_hooks_quiesced_atomic, 2);
    return 0;
}

/* ========== 副本：exit 侧 quiesce 状态分发 ========== */
enum exit_action { EXIT_SKIP_DONE, EXIT_SKIP_INFLIGHT,
                   EXIT_KERNEL_UNREG, EXIT_MANUAL_DEL };

static enum exit_action exit_quiesce_dispatch(int may_wait_rcu)
{
    int qstate = atomic_read(&wx_hooks_quiesced_atomic);
    if (qstate == 2)
        return EXIT_SKIP_DONE;
    if (qstate == 1)
        return EXIT_SKIP_INFLIGHT;
    if (atomic_cmpxchg(&wx_hooks_quiesced_atomic, 0, 1) != 0)
        return EXIT_SKIP_DONE;
    if (may_wait_rcu && kfunc_unregister_user_step_hook &&
        kfunc_unregister_user_break_hook)
        return EXIT_KERNEL_UNREG;  /* init-failure path: synchronize_rcu safe */
    return EXIT_MANUAL_DEL;        /* exit path or missing symbols */
}

/* ========== 双布局结构体（副本 wxshadow.h） ========== */
struct wx_break_hook {              /* 5.10+ user_break_hook */
    struct list_head node;
    int (*fn)(struct pt_regs *, unsigned int);
    u16 imm;
    u16 mask;
};

struct wx_break_hook_419 {          /* 4.19 break_hook */
    struct list_head node;
    u32 esr_val;
    u32 esr_mask;
    int (*fn)(struct pt_regs *, unsigned int);
};

struct wx_step_hook {               /* 两版本一致 */
    struct list_head node;
    int (*fn)(struct pt_regs *, unsigned int);
};

/* ========== 测试 ========== */
static int failures;
#define CHECK(c, m) do { if (!(c)) { fprintf(stderr, "FAIL: %s\n", m); failures++; } \
                         else printf("ok: %s\n", m); } while (0)

int main(void)
{
    /* ---- 布局断言：两结构体 fn 偏移不同（不同构的证据） ---- */
    CHECK(offsetof(struct wx_break_hook, fn) == 16,
          "5.10+ wx_break_hook: fn @16 (node16, imm24, mask26)");
    CHECK(offsetof(struct wx_break_hook, imm) == 24 &&
          offsetof(struct wx_break_hook, mask) == 26,
          "5.10+ wx_break_hook: imm @24 / mask @26");
    CHECK(offsetof(struct wx_break_hook_419, fn) == 24,
          "4.19 break_hook: fn @24 (esr_val16, esr_mask20)");
    CHECK(offsetof(struct wx_break_hook_419, esr_val) == 16 &&
          offsetof(struct wx_break_hook_419, esr_mask) == 20,
          "4.19 break_hook: esr_val @16 / esr_mask @20");
    CHECK(offsetof(struct wx_step_hook, fn) == 16,
          "step_hook: fn @16 两版本一致");
    CHECK(offsetof(struct wx_break_hook, fn) !=
          offsetof(struct wx_break_hook_419, fn),
          "layouts NOT byte-identical — 双结构体必需");
    /* list_head 在两布局同偏移 0 —— list_for_each_entry_rcu container_of 前提 */
    CHECK(offsetof(struct wx_break_hook, node) == 0 &&
          offsetof(struct wx_break_hook_419, node) == 0,
          "node @0 in both layouts (list traversal precondition)");

    /* ---- (a) 仅链尾名存在（4.19）：选链尾 + 419 布局 ---- */
    symtab_reset();
    sym_add("register_break_hook", (void *)0x1001);
    sym_add("register_step_hook", (void *)0x1002);
    sym_add("unregister_break_hook", (void *)0x1003);
    sym_add("unregister_step_hook", (void *)0x1004);
    CHECK(resolve_register_api() == 0, "4.19 sim: resolve ok");
    CHECK(kfunc_register_user_break_hook == (void *)0x1001,
          "4.19 sim: break -> register_break_hook");
    CHECK(wx_break_layout_419 == 1, "4.19 sim: layout flag = 419");
    CHECK(register_method_available(), "4.19 sim: REGISTER method available");

    /* ---- (b) 仅链首名存在（5.10+）：选链首 + 非 419 ---- */
    symtab_reset();
    sym_add("register_user_break_hook", (void *)0x2001);
    sym_add("register_user_step_hook", (void *)0x2002);
    sym_add("unregister_user_break_hook", (void *)0x2003);
    sym_add("unregister_user_step_hook", (void *)0x2004);
    CHECK(resolve_register_api() == 0, "5.10+ sim: resolve ok");
    CHECK(kfunc_register_user_break_hook == (void *)0x2001,
          "5.10+ sim: break -> register_user_break_hook");
    CHECK(wx_break_layout_419 == 0, "5.10+ sim: layout flag = modern");

    /* ---- (c) 全存：链首优先（顺序即优先级，行为不变） ---- */
    symtab_reset();
    sym_add("register_break_hook", (void *)0x1001);
    sym_add("register_user_break_hook", (void *)0x2001);
    sym_add("register_step_hook", (void *)0x1002);
    sym_add("register_user_step_hook", (void *)0x2002);
    CHECK(resolve_register_api() == 0, "both sim: resolve ok");
    CHECK(kfunc_register_user_break_hook == (void *)0x2001,
          "both sim: head-of-chain wins (5.10+ name)");
    CHECK(wx_break_layout_419 == 0, "both sim: modern layout");

    /* ---- (d) 全缺：两指针皆空 → REGISTER 不可用（init 失败前置条件） ---- */
    symtab_reset();
    CHECK(resolve_register_api() == 0, "none sim: resolve itself succeeds");
    CHECK(!register_method_available(),
          "none sim: REGISTER unavailable -> init must fail");

    /* ---- (d2) 半改名内核：break 新名 + step 旧名 → 正确解析不误拒 ---- */
    symtab_reset();
    sym_add("register_user_break_hook", (void *)0x2001);  /* 新名 */
    sym_add("register_step_hook", (void *)0x1002);        /* 旧名 */
    CHECK(resolve_register_api() == 0, "half-renamed: resolve ok");
    CHECK(wx_break_layout_419 == 0, "half-renamed: modern layout (break chain decides)");
    CHECK(register_method_available(), "half-renamed: REGISTER available");

    /* ---- (d3) 单成员解析：仅 break 命中（step 无）→ REGISTER 不可用 ---- */
    symtab_reset();
    sym_add("register_break_hook", (void *)0x1001);
    resolve_register_api();
    CHECK(!register_method_available(),
          "break-only: no registration under partial resolve");
    /* step-only 同构：亦不可用 */
    symtab_reset();
    sym_add("register_step_hook", (void *)0x1002);
    resolve_register_api();
    CHECK(!register_method_available(),
          "step-only: no registration under partial resolve");

    /* ---- (e) 未来名插入链中：三名单链正确命中 ---- */
    symtab_reset();
    sym_add("register_super_break_hook", (void *)0x3001);
    {
        void *p; int idx;
        RESOLVE_CHAIN_IDX(p, idx,
            "register_user_break_hook",
            "register_super_break_hook",
            "register_break_hook");
        CHECK(p == (void *)0x3001 && idx == 1,
              "future name mid-chain: correct hit, priorities intact");
    }

    /* ---- quiesce 原子三态语义 ---- */
    symtab_reset();
    sym_add("unregister_user_break_hook", (void *)fake_unreg_break);
    sym_add("unregister_user_step_hook", (void *)fake_unreg_step);
    sym_add("register_user_break_hook", (void *)0x2001);
    sym_add("register_user_step_hook", (void *)0x2002);
    resolve_register_api();

    unreg_break_calls = unreg_step_calls = 0;
    atomic_set(&wx_hooks_quiesced_atomic, 0); hook_method = HOOK_REGISTER; wx_hooks_registered = 1;
    CHECK(wx_quiesce_hooks() == 0, "quiesce: kernel unregister called");
    CHECK(unreg_break_calls == 1 && unreg_step_calls == 1,
          "quiesce: both unregisters invoked exactly once");
    CHECK(wx_quiesce_hooks() == 0 && unreg_break_calls == 1,
          "quiesce: idempotent — second call no-ops");

    /* 并发竞态：in-flight 状态下的第二个调用者被拒 EBUSY，无双删 */
    atomic_set(&wx_hooks_quiesced_atomic, 1);
    CHECK(wx_quiesce_hooks() == -16 && unreg_break_calls == 1,
          "quiesce race: concurrent caller -> EBUSY, no double unregister");

    /* 符号缺失 → ENOSYS */
    symtab_reset();
    sym_add("register_user_break_hook", (void *)0x2001);
    sym_add("register_user_step_hook", (void *)0x2002);
    resolve_register_api();
    atomic_set(&wx_hooks_quiesced_atomic, 0); hook_method = HOOK_REGISTER; wx_hooks_registered = 1;
    CHECK(wx_quiesce_hooks() == -38, "quiesce: missing unregister -> ENOSYS");

    /* direct hook 方法 → EINVAL */
    atomic_set(&wx_hooks_quiesced_atomic, 0); hook_method = HOOK_DIRECT; wx_hooks_registered = 0;
    CHECK(wx_quiesce_hooks() == -22, "quiesce: direct method -> EINVAL");

    /* ---- exit/init-failure 侧 quiesce 状态分发 ---- */
    /* 上一例把 unregister 链解析为空——恢复符号并重解析 */
    symtab_reset();
    sym_add("unregister_user_break_hook", (void *)fake_unreg_break);
    sym_add("unregister_user_step_hook", (void *)fake_unreg_step);
    sym_add("register_user_break_hook", (void *)0x2001);
    sym_add("register_user_step_hook", (void *)0x2002);
    resolve_register_api();
    atomic_set(&wx_hooks_quiesced_atomic, 2);
    CHECK(exit_quiesce_dispatch(0) == EXIT_SKIP_DONE,
          "exit: quiesce done -> skip unlink entirely");
    atomic_set(&wx_hooks_quiesced_atomic, 1);
    CHECK(exit_quiesce_dispatch(0) == EXIT_SKIP_INFLIGHT,
          "exit: quiesce in-flight -> skip, warn (no double list_del)");
    atomic_set(&wx_hooks_quiesced_atomic, 0);
    CHECK(exit_quiesce_dispatch(0) == EXIT_MANUAL_DEL,
          "exit: no quiesce -> manual list_del fallback + pr_err");
    /* init-failure path: unregister 符号已解析 → 用内核 unregister */
    atomic_set(&wx_hooks_quiesced_atomic, 0);
    CHECK(exit_quiesce_dispatch(1) == EXIT_KERNEL_UNREG,
          "init-fail: no rcu_lock held -> kernel unregister usable");
    /* init-fail 但 unregister 符号缺失 → 手动兜底 */
    {
        void (*saved_u)(void *) = kfunc_unregister_user_step_hook;
        kfunc_unregister_user_step_hook = 0;
        atomic_set(&wx_hooks_quiesced_atomic, 0);
        CHECK(exit_quiesce_dispatch(1) == EXIT_MANUAL_DEL,
              "init-fail no unreg symbols -> manual fallback");
        kfunc_unregister_user_step_hook = saved_u;
    }

    printf("failures=%d\n", failures);
    return failures ? 1 : 0;
}
