# WXSHADOW Changelog

## [1.1.0] - 2026-01-14

> **注**：本版本的 `PR_WXSHADOW_READ (0x57580006)` / `PR_WXSHADOW_ACTIVE (0x57580007)`
> 接口已被后续版本重定义/移除：当前 `0x57580006` 为 `PR_WXSHADOW_PATCH`（内核
> VA 写 shadow 页），`0x57580007` 未使用。client 的 `--read`/`--active` 选项同理
> 已移除。以 `wxshadow.h` 为准。

### Added - 新增自定义 Hook 接口

新增三个高级接口，允许用户自定义 hook 代码，而不是使用固定的 BRK 指令：

#### 1. READ 接口 (`PR_WXSHADOW_READ = 0x57580006`)
- 创建 shadow page 并复制原始内容
- 设置权限为 `rw-` (可读写，不可执行)
- 允许用户态程序通过 `/proc/pid/mem` 等方式写入自定义 hook 代码

#### 2. ACTIVE 接口 (`PR_WXSHADOW_ACTIVE = 0x57580007`)
- 将 shadow page 权限从 `rw-` 切换到 `--x` (只可执行)
- 刷新指令缓存，激活 hook
- 实现 hook 隐藏效果

#### 3. RELEASE 接口 (`PR_WXSHADOW_RELEASE = 0x57580008`)
- 恢复原始页面映射 (`r-x`)
- 释放 shadow page 内存
- 清理页面结构

### Changed - 修改

#### 页面状态
- 新增 `WX_STATE_SHADOW_RW` 状态，表示 shadow page 处于可写状态

#### 客户端
- 新增 `--read` 选项：准备 shadow page (rw-)
- 新增 `--active` 选项：激活 shadow page (--x)
- 新增 `--release` 选项：释放 shadow page

### Technical Details - 技术细节

#### 权限管理
- `rw-`: `PTE_USER | PTE_UXN` (可读写，不可执行)
- `--x`: `prot=0` (只可执行)
- `r-x`: `PTE_USER | PTE_RDONLY` (可读可执行)

#### 状态检查
- ACTIVE 只能在 `WX_STATE_SHADOW_RW` 状态下调用
- 自动处理 TLB 和指令缓存刷新

#### 内存管理
- 使用与 SET_BP 相同的页面分配和释放机制
- 支持页面复用（如果 page 已存在，直接切换权限）

### Usage - 使用方法

```bash
# 1. 准备 shadow page (rw-)
./wxshadow_client -p <pid> -a 0x7b5c001234 --read

# 2. 写入自定义 hook 代码 (通过 /proc/pid/mem 或其他方式)

# 3. 激活 shadow (--x)
./wxshadow_client -p <pid> -a 0x7b5c001234 --active

# 4. 释放 shadow
./wxshadow_client -p <pid> -a 0x7b5c001234 --release
```

### Files Modified - 修改的文件

- `wxshadow.h` - 添加新的 prctl 常量和状态
- `wxshadow_bp.c` - 实现三个新函数和 prctl 处理逻辑
- `wxshadow_internal.h` - 添加函数声明
- `wxshadow.c` - 更新初始化日志信息
- `wxshadow_client.c` - 添加客户端支持
- `CLAUDE.md` - 更新文档

### Documentation - 文档

- 新增 `README_NEW_INTERFACES.md` - 详细使用说明
- 更新 `CLAUDE.md` - 添加新接口说明

---

## [1.1.0] - 4.19 kernel compat (wxshadow-419-compat)

### Fixed
- **4.19 加载失败**：`register_user_break_hook` 等 `user_` 前缀名是 5.10+ 改名，4.19 无此前缀 → 改为 `RESOLVE_CHAIN` 版本无关符号 fallback 链（链序即优先级，无版本号硬编码）；未来内核再改名只需链中加一行。
- **4.19 break_hook 布局不同构**：4.19 `{node, esr_val, esr_mask, fn}` vs 5.10+ `{node, fn, imm, mask}`（fn 偏移 24 vs 16）→ 新增 `struct wx_break_hook_419`，由解析名索引选择。匹配语义同 uprobes `BRK64_ESR_MASK` 惯例（`esr_val=WXSHADOW_BRK_IMM, esr_mask=0xFFFF`）。
- **卸载 NULL pc 崩溃**：内核 unregister 自带 `synchronize_rcu` 但 KP exit 持 `rcu_read_lock` → 新增 `PR_WXSHADOW_QUIESCE`（0x57580009）+ client `-q`：用户态在卸载前触发内核 unregister 摘除 hook，exit 走短路径。混族符号命中（break 新名+step 旧名）按 break 链位决定布局，正常解析不拒载。

## [1.0.0] - Initial Release

### Features
- BRK 断点隐藏机制
- Shadow page 技术
- 寄存器修改支持
- 读取隐藏 (read fault handling)
- 单步执行支持
- 无锁页表操作
- TLB flush 多种方案支持
