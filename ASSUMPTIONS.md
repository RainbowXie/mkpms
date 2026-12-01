# ASSUMPTIONS

本仓库 Nightmanager/开发循环中记录的假设（无法验证时做出的合理默认，供后续修正）。

## 环境与验证

- **无真机验证环境**：`aarch64-linux-gnu-gcc` 未安装、`.kp` submodule 未初始化，无法交叉编译/真机测试内核模块。验证方式 = **host gcc -fsyntax-only + 真实 KernelPatch 框架头**（`scripts/kernel_syntax_check.sh`，**14 个 KPM 源文件全部通过**）+ host 侧单元测试 + 执行级 harness + 代码审查。
- **执行级 harness 抓出 3 个语法检查发现不了的真 bug**（Iteration 28-30）：`ghostmem_make_pte` 漏 `PTE_USER`（用户进程无法访问）、`do_alloc` prot==0 默认 RWX 语义缺失、harness 页对齐桩需模拟 `__get_free_pages` 语义。均已在主干修复。
- **验证体系单命令化**（Iteration 34）：根构建 `ctest` 统一跑 6 套件（81 断言）；KPM 模块 target 需交叉编译器（预期失败，host 测试 target 不受影响）。
- KernelPatch 源码本地副本位于 `/mnt/data/Work/Projects/KernelPatch`（脚本需指定其路径或初始化 submodule）。
- **宿主测试平台 = x86_64**：ghostlinker 的目标平台是 ARM64（Android），但 host gcc 产出 x86_64 ELF。为能在宿主机验证加载/重定位逻辑，ghostlinker 额外支持 `R_X86_64_*` 重定位类型（仅测试用途，非生产目标）。
- **x86_64 RELA 格式**：假定 `gcc -shared` 产出纯 RELA（addend 在 `r_addend`，slot 初始为 0）。已用 readelf/实测确认。

## ghostlinker v1 语义

- **外部符号缺失不致命**：未解析的外部符号 slot 置 0 并继续加载（打印警告）。只有内部符号解析失败才是硬错误。对应"v1 支持无外部依赖 payload"的范围。
- **不调用含外部依赖的导出函数**：PLT stub 未填充是 v1 非目标，测试只验证数据重定位与符号寻址，不跨外部依赖调用。
- **符号表条目数** = `(DT_STRTAB - DT_SYMTAB) / sizeof(Elf64_Sym)`，避免越界读 strtab（DT_HASH/DT_GNU_HASH 未实现）。

## ghostmem 内核模块

- **VMA 空洞扫描基址** = 4GB（`GHOSTMEM_SCAN_BASE`），上限 448GB：假设 Android 应用 mmap 区（~32GB+ 起）与堆（<4GB）之间的巨大空洞长期空闲。
- **fork 不继承幽灵映射**（无 VMA，子进程全新 mm）：符合预期，未做 dup_mmap 钩子。
- **无 mmap_read_lock**：`find_vma` 调用不持锁（wxshadow 同款 lockless 设计），存在与并发 mmap 的竞态窗口，已记录在 docs/ghostmem.md 限制节。

## 并发

- 仓库内存在用户自己的 codex 后台进程，可能并发提交。策略：不做 rebase/force-push，保留其提交（如 `ee0734e`）于历史中，工作树以我方版本为准。

## 构建与测试（Iteration 36 后新增）

- **host 模式 CMake**（Iteration 64）：`add_kpm_module` 探测编译器，非 aarch64 时跳过 KPM 目标生成（host 测试/客户端照常）——`cmake .. && cmake --build . && ctest` 单命令全仓验证。设备构建加 `-DCMAKE_C_COMPILER=aarch64-linux-gnu-gcc` 恢复。
- **rustFrida host 测试副本**（Iteration 61-62）：`host-tests/src/` 与 `trace-decoder/src/lz4_block.rs` 是 agent 模块的**同步副本**（独立 `[workspace]` + 子目录 `.cargo/config.toml` 覆盖根 android target）。agent 侧修改后须运行 `host-tests/sync.sh` 同步，否则副本漂移。
- **trace-decoder 独立于 workspace**（Iteration 61）：从根 workspace members 移除，避免根 `.cargo/config.toml` 的 `[build] target = aarch64-linux-android` 强制 NDK linker。
- **prctl 常量四副本**（内核头/client/ghostlinker/rustFrida）：ABI 测试自动锁定（ghostmem_abi_test 17 断言 + wxshadow_abi_test 8 断言）。
- **可复现性已验证**（Iteration 92）：`git archive` 全新检出后一键测试全绿（mkpms 19 套件 + rustFrida host-tests 10）——不依赖本地陈旧构建产物。

## ghostmem 偶发 map pages ENOMEM（pmd is SECT）— 2026-11-30 真机调查

现象：PHJ110/4.19.191 上 `ghostmem_client -a` 偶发 `-ENOMEM`，dmesg `pmd is SECT va=0x100000000 pmd_val=0xffffffd2fdcd2048`——但 `pmd_val` 是**内核 VA**（非 SECT 描述符，低 2 位 00 而非 01），说明读到的 pmd 槽内容根本非法。

已排除（200+ alloc/free + 4 并发 worker 零复现）：
- gh_page_level 检测正确（VA39/4K/3 级）
- gh_find_hole 恒定返回 0x100000000
- reclaim_tables 正确清零父槽（*pmd=0/*pgd=0）
- exit 完整 free_blocks_for_mm + reclaim，无泄漏残留（INFO blocks=0）
- physvirt_offset 不存在属正常（4.19 用 memstart 模式，转换 roundtrip 正确——首次 alloc 成功即证）

根因候选（未证实，低复现难抓）：
- 失败中途的块若 free 不完整 → pgd/pmd 槽留指针指向已回收页 → 该页被内核重用后槽读成任意 KVA（与观察吻合）。但残留已查无。
- 表页 alloc/free 与硬件页表 walker 并发——理论上 ARM walker 一致性由内核保证，不应。

处置：pgtable.c 所有 get_or_create_pte 失败分支已加 `pr_err` 插桩（pgd/mm/pgd_val/pmd/pmd_val 全打）。下复现即拿全态判决。独立 change 跟进，不阻塞主链路。
