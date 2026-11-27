/*
 * wxshadow 多内核版本 hook API 兼容 host 测试。
 *
 * 覆盖 wxshadow-419-compat 的纯逻辑部分：
 *  - RESOLVE_CHAIN/RESOLVE_CHAIN_IDX 探测矩阵（优先级即链序、未来名插入）
 *  - 双 struct 布局 offsetof 断言（4.19 vs 5.10+ 不同构，fn 位置不同）
 *  - wx_quiesce_hooks 语义（kernel unregister 优先、缺失→ENOSYS、
 *    已 quiesce 幂等、exit 侧 quiesced 短路）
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
static int wx_hooks_quiesced;

enum { HOOK_NONE, HOOK_DIRECT, HOOK_REGISTER };
static int hook_method = HOOK_REGISTER;

static int resolve_register_api(void)
{
    int _break_idx = -1, _step_idx = -1;

    RESOLVE_CHAIN_IDX(kfunc_register_user_break_hook, _break_idx,
                      "register_user_break_hook", "register_break_hook");
    RESOLVE_CHAIN_IDX(kfunc_register_user_step_hook, _step_idx,
                      "register_user_step_hook", "register_step_hook");

    /* 混合族命中：内核只改了一半名——布局无法判定，拒绝 */
    if (_break_idx >= 0 && _step_idx >= 0 && _break_idx != _step_idx)
        return -1;
    wx_break_layout_419 = (_break_idx == 1 || _step_idx == 1);

    RESOLVE_CHAIN(kfunc_unregister_user_break_hook,
                  "unregister_user_break_hook", "unregister_break_hook");
    RESOLVE_CHAIN(kfunc_unregister_user_step_hook,
                  "unregister_user_step_hook", "unregister_step_hook");
    return 0;
}

/* ========== 副本：wx_quiesce_hooks 语义 ========== */
static int unreg_break_calls, unreg_step_calls;
static void fake_unreg_break(void *h) { (void)h; unreg_break_calls++; }
static void fake_unreg_step(void *h)  { (void)h; unreg_step_calls++;  }

static int wx_quiesce_hooks(void)
{
    if (wx_hooks_quiesced)
        return 0;
    if (hook_method != HOOK_REGISTER)
        return -22;
    if (!kfunc_unregister_user_step_hook || !kfunc_unregister_user_break_hook)
        return -38;
    kfunc_unregister_user_step_hook((void *)0x2222);
    kfunc_unregister_user_break_hook((void *)0x1111);
    wx_hooks_quiesced = 1;
    return 0;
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
    sym_add("register_break_hook", (void *)0x1001);          /* 旧名也在 */
    sym_add("register_user_break_hook", (void *)0x2001);
    sym_add("register_step_hook", (void *)0x1002);
    sym_add("register_user_step_hook", (void *)0x2002);
    CHECK(resolve_register_api() == 0, "both sim: resolve ok");
    CHECK(kfunc_register_user_break_hook == (void *)0x2001,
          "both sim: head-of-chain wins (5.10+ name)");
    CHECK(wx_break_layout_419 == 0, "both sim: modern layout");

    /* ---- (d) 混合族：break 新名 + step 旧名 → 拒绝 ---- */
    symtab_reset();
    sym_add("register_user_break_hook", (void *)0x2001);
    sym_add("register_step_hook", (void *)0x1002);
    CHECK(resolve_register_api() == -1,
          "mixed family: refuse (layout undecidable)");

    /* ---- (e) 未来名插入链中：三名单链正确命中 ---- */
    symtab_reset();
    sym_add("register_super_break_hook", (void *)0x3001);    /* 假想未来名 */
    {
        void *p; int idx;
        RESOLVE_CHAIN_IDX(p, idx,
            "register_user_break_hook",      /* 5.10+  */
            "register_super_break_hook",     /* future */
            "register_break_hook");          /* 4.19   */
        CHECK(p == (void *)0x3001 && idx == 1,
              "future name mid-chain: correct hit, priorities intact");
    }

    /* ---- quiesce 语义 ---- */
    symtab_reset();
    sym_add("unregister_user_break_hook", (void *)fake_unreg_break);
    sym_add("unregister_user_step_hook", (void *)fake_unreg_step);
    sym_add("register_user_break_hook", (void *)0x2001);
    sym_add("register_user_step_hook", (void *)0x2002);
    resolve_register_api();

    unreg_break_calls = unreg_step_calls = 0;
    wx_hooks_quiesced = 0; hook_method = HOOK_REGISTER;
    CHECK(wx_quiesce_hooks() == 0, "quiesce: kernel unregister called");
    CHECK(unreg_break_calls == 1 && unreg_step_calls == 1,
          "quiesce: both unregisters invoked exactly once");
    CHECK(wx_quiesce_hooks() == 0 && unreg_break_calls == 1,
          "quiesce: idempotent — second call no-ops");

    /* 符号缺失 → ENOSYS */
    symtab_reset();
    sym_add("register_user_break_hook", (void *)0x2001);
    sym_add("register_user_step_hook", (void *)0x2002);      /* 无 unregister */
    resolve_register_api();
    wx_hooks_quiesced = 0; hook_method = HOOK_REGISTER;
    CHECK(wx_quiesce_hooks() == -38, "quiesce: missing unregister -> ENOSYS");

    /* direct hook 方法 → EINVAL */
    wx_hooks_quiesced = 0; hook_method = HOOK_DIRECT;
    CHECK(wx_quiesce_hooks() == -22, "quiesce: direct method -> EINVAL");

    printf("failures=%d\n", failures);
    return failures ? 1 : 0;
}
