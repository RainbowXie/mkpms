# mkpms 全模块 4.19 内核兼容性审计

> 审计基准：4.19.191（MT6833/PHJ110，OPPO Android 13 平台但内核 4.19），源码 `/media/ethan/ethan_drive/rom/PHJ110/android_kernel_oppo_mt6833-oppo-mt6833_t_13.0_a58_5g`。逐符号核实而非版本猜测——与 `docs/coexistence.md` 的 fallback 链规程一致：feature detection 优先于 version check。

## 结论一览

| 模块 | 4.19 状态 | 依据 |
|---|---|---|
| **wxshadow** | ✅ 已修复并归档 | openspec `wxshadow-419-compat`：符号 fallback 链 + 双 break_hook 布局 + `PR_WXSHADOW_QUIESCE` 预卸载摘除。双 reviewer 两轮 PASS |
| **ghostmem** | ✅ 无需代码改动 | 12 符号后备链全部可命中（见 `docs/ghostmem.md` 兼容性节） |
| **hide-maps** | ⚠️ `show_map_vma` 不可解析 | 4.19 `fs/proc/task_mmu.c:349` 为 `static void show_map_vma`——kallsyms 查不到；模块当前行为是打印 `fail` 而非拒绝加载（见下） |
| **anti-detect** | ✅ 后备链正确 | `__arch_copy_from_user` 兜底在 arm64 4.19 命中（`arch/arm64/lib/copy_from_user.S:66`） |
| **demo-*/common** | N/A | 演示/共享代码，无内核符号探测 |

## hide-maps：`show_map_vma` 在 4.19 是 static

**事实**：4.19 `fs/proc/task_mmu.c:348-352`——`static void show_map_vma(struct seq_file *m, struct vm_area_struct *vma)`（与 5.10+ 同：该函数在 mainline 一直 static）。KP `kallsyms_lookup_name` 对 static 符号返回 0。

**当前行为**（`kpms/hide-maps/hidemaps.c:76-82`）：解析失败时打印 `test_hide show_map_vma fail` 并继续——不会 init -1，但 hook 不生效，隐藏功能静默失效。

**影响面**：hide-maps 是#5「maps 隐藏」的实现载体，依赖 hook `show_map_vma` 拦截 maps 输出。static 符号在所有 mainline 内核（4.19/5.10/6.x 一致）都不可经 kallsyms 解析——**这不是 4.19 特有缺陷，而是模块设计本身的固有盲区**：任何内核版本上此 hook 都不会 fire。

**修复路径**（未实施，记入待办）：
1. 若目标只是隐藏 VMA 行：改 hook 非 static 的调用方（`show_map`/`m_show`/`seq_operations`），或用 `kprobe` 挂到函数内联边界——KP 的 `kallsyms_on_each_symbol` 对 static 在含 CONFIG_KALLSYMS_ALL 的内核上仍可能可见（取决于 KP 实现版本，需实测）。
2. 若追求与 wxshadow 一致的无痕路线：复用 ghostmem 的 VMA-less 策略——目标内存根本没有 VMA，`show_map_vma` 自然枚举不到，不需要 hook 它。
3. 短期可用缓解：将解析失败从 `pr_info fail` 升级为 `pr_warn` + 明确语义（"hook 未挂上，hide 不生效"），避免静默失效误判为"已隐藏"。

## anti-detect：链验证细节

`kpms/anti-detect/anti-detect.c:180-185` 的 `_copy_from_user → copy_from_user → __arch_copy_from_user` 三段链：

| 候选 | 4.19 arm64 状态 |
|---|---|
| `_copy_from_user` | 不存在——`lib/usercopy.c:5` `#ifndef INLINE_COPY_FROM_USER` 在 arm64 被跳过（`arch/arm64/include/asm/uaccess.h:429 #define INLINE_COPY_FROM_USER`） |
| `copy_from_user` | 不存在——`include/linux/uaccess.h` 纯 inline 宏，无独立符号 |
| `__arch_copy_from_user` | ✅ 存在（`arch/arm64/lib/copy_from_user.S:66 ENTRY(__arch_copy_from_user)`） |

链正确落到第三候选——与 wxshadow fallback 规程同构（多候选、首命中、无版本分支）。

`kmalloc → __kmalloc` 同：arm64 4.19 `kmalloc` 为 slab.h inline，`__kmalloc`（`mm/slab.c:3735`/`slub.c:3926`）命中。

## 关联

- `docs/coexistence.md`（fallback 链规程）
- `docs/ghostmem.md` 兼容性节（逐符号表）
- `openspec/changes/archive/2026-11-27-wxshadow-419-compat/`（wxshadow 修复全貌）
