# wxshadow 4.19 根因分析（explore，已用真机内核源核实）

> **状态：已修复**。按 openspec change `wxshadow-419-compat` 实现：符号 fallback 链（`RESOLVE_CHAIN`）+ 双 break_hook 布局（`wx_break_layout_419`）+ `PR_WXSHADOW_QUIESCE` 预卸载摘除。host 验证：`kpms/wxshadow/tests/wxshadow_hook_api_test.c`（36 断言）。已归档 `openspec/changes/archive/2026-11-27-wxshadow-419-compat`（双 reviewer round-2 均 PASS——mimo-v2.6-pro 与 swe-2-1）。

内核源：`/media/ethan/ethan_drive/rom/PHJ110/android_kernel_oppo_mt6833-oppo-mt6833_t_13.0_a58_5g`
版本：4.19.191（MT6833 / PHJ110, Android 13 平台但内核 4.19）。defconfig `k6833v1_64_k419_defconfig`：`KALLSYMS_ALL=y`、`KPROBES=y`。

## 结论 1：符号解析失败 = 名字错误（非 CONFIG 裁剪）

| wxshadow 查找 | 4.19 真实符号 | 状态 |
|---|---|---|
| `register_user_break_hook` | `register_break_hook`（debug-monitors.c:284） | **名字错**——`user_` 前缀是 5.10+ 改名（`register_user_break_hook`），4.19 无此前缀 |
| `register_user_step_hook` | `register_step_hook`（:174） | 同上 |
| `debug_hook_lock` | **不存在**——4.19 用 `step_hook_lock`/`break_hook_lock` 两个独立自旋锁（:172/:282） | 名字错 |
| `struct break_hook` | `{node, esr_val(u32), esr_mask(u32), fn}`——**fn 位置与 5.10+ 不同**（5.10+ 是 `{node, fn, imm(u16), mask(u16)}`） | 布局不同构，需双结构体 |
| `brk_handler` / `single_step_handler` | 存在但 **static**（:314/:234） | KP `kallsyms_on_each_symbol` 在 4.19 上查不到 static（或需 compat 路径）→ 返回 0 |
| `hook_debug_fault_code` | 存在（debug-monitors.c，fault 注册表） | **未被 wxshadow 尝试** |
| `call_break_hook` / `call_step_hook` | 存在（:297/:195），brk_handler 内部分发器 | 未被尝试 |

**verify**：`unregister_break_hook`/`unregister_step_hook`（4.19）内部直接调 `synchronize_rcu()`——确认这些就是 wxshadow 想要的 register API（对象对但名字错）。

**direct-hook 备选也不可解**：`brk_handler`/`single_step_handler` 是 static → 无 hook_wrap 地址。于是 `wxshadow: neither direct hook nor register API available` → init 返回 -1。

## 结论 2：4.19 struct 布局与 wxshadow 不同

4.19 `struct break_hook`：`{ node, esr_val, esr_mask, fn }`（无 `imm`/`mask`，叫 `esr_val`/`esr_mask`）。wxshadow `wx_break_hook` 用 `.imm/.mask`——语义可映射（imm→esr_val、mask→esr_mask）但字段名/类型需按 4.19 定义（`u32` 非 `u16`）。

## 结论 3：卸载竞态（与符号问题独立，pstore 实证）

`wx_unregister_brk_step_hooks` 手写 `list_del_rcu` 但**从不调 `synchronize_rcu`**（注释称 KP 持 rcu_read_lock 会死锁）。4.19 `unregister_*_hook` 却在 spinlock 后直接 `synchronize_rcu()`。竞态链：
1. `list_del_rcu` 摘除但 RCU grace period 未过 → 读者仍拿到节点（节点嵌在 KPM 模块内存）
2. `kp_free_exec` 回收模块内存
3. 延迟读者 call `hook->fn` → pc/lr=NULL、执行残留字节（x17=910003fda9024ff4=机器码）→ IABT

**修法（探索结论，未实施）**：
- 符号：`register_user_break_hook`→`register_break_hook`、`register_user_step_hook`→`register_step_hook`；锁改用 `step_hook_lock`+`break_hook_lock` 两个符号（或干脆用 `unregister_*_hook` 让内核自带 synchronize_rcu 完成摘除+grace）
- struct：按 4.19 `break_hook`/`step_hook` 布局定义 `wx_*_hook`（esr_val/esr_mask/u32 fn）
- 根治卸载：调用内核 `unregister_break_hook`/`unregister_step_hook`（自带 synchronize_rcu）而非手写 list_del_rcu；若 KP 锁仍死锁则节点动态分配 + `kfree_rcu`
- `wx_unloading` 短路标志（已提交 c61fe11）仅减少窗口，不能替代 RCU 回收
