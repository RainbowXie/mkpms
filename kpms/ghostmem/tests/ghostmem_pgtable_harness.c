/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * ghostmem_pgtable 逻辑宿主可执行测试（harness）。
 *
 * 用桩实现 kfunc 指针与 gh_* 助手，使 ghostmem_pgtable.c 的逻辑
 * （PTE 构建/解除/空表回收）可被真实执行验证——此前仅语法检查。
 *
 * 页表模拟：arm64 4 级（PGD/PUD/PMD/PTE 各 512 项）。
 * 关键桩语义：__get_free_pages 保证页对齐（host malloc 需 2x 对齐），
 * __GFP_ZERO 语义由 memset 模拟。
 *
 * 编译运行：
 *   gcc -DGHOSTMEM_PGTABLE_HARNESS -Ikpms/ghostmem -Ikpms/ghostmem/tests/shim \
 *       -o /tmp/pg_harness tests/ghostmem_pgtable_harness.c
 */

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- 桩：ghostmem_internal.h 需要的框架类型/函数 ---- */
#define _KPM_GHOSTMEM_INTERNAL_H_
#define __user
#define PAGE_SHIFT 12UL
#define PAGE_SIZE (1UL << PAGE_SHIFT)

#include "ghostmem.h"
#include "ghostmem_args.h"

/* kfunc 桩 */
void *(*kfunc_find_vma)(void *mm, unsigned long addr);
void *(*kfunc_get_task_mm)(void *task);
void (*kfunc_mmput)(void *mm);
void *kfunc_exit_mmap;
unsigned long (*kfunc___get_free_pages)(unsigned int gfp_mask, unsigned int order);
void (*kfunc_free_pages)(unsigned long addr, unsigned int order);
void *(*kfunc_kzalloc)(size_t size, unsigned int flags);
void (*kfunc_kfree)(void *ptr);
long (*kfunc_copy_from_kernel_nofault)(void *dst, const void *src, size_t size);
s64 *kvar_memstart_addr;
s64 *kvar_physvirt_offset;
unsigned long page_offset_base;
int gh_page_shift = 12;
int gh_page_level = 4;

/* ---- 页对齐分配器桩（模拟 __get_free_pages 的页对齐 + __GFP_ZERO） ---- */
static void *g_raw[256];
static int g_raw_count = 0;
static unsigned long g_pages = 0;

static void stub_register(unsigned long aligned, void *raw)
{
    if (g_raw_count < 256)
        g_raw[g_raw_count++] = raw;
    (void)aligned;
}

static unsigned long stub_get_free_pages(unsigned int gfp, unsigned int order)
{
    (void)gfp;
    size_t sz = (PAGE_SIZE << order) + PAGE_SIZE;
    unsigned char *raw = malloc(sz);
    if (!raw)
        return 0;
    unsigned long aligned = ((unsigned long)raw + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
    memset((void *)aligned, 0, PAGE_SIZE << order);
    stub_register(aligned, raw);
    g_pages++;
    return aligned;
}

static void stub_free_pages(unsigned long addr, unsigned int order)
{
    (void)order;
    for (int i = 0; i < g_raw_count; i++) {
        if ((unsigned long)g_raw[i] <= addr &&
            (unsigned long)g_raw[i] + 2 * PAGE_SIZE > addr) {
            free(g_raw[i]);
            g_raw[i] = g_raw[--g_raw_count];
            g_pages--;
            return;
        }
    }
}

#define kfunc___get_free_pages stub_get_free_pages
#define kfunc_free_pages stub_free_pages
#define kfunc_kzalloc(n, f) calloc(1, n)
#define kfunc_kfree free
#define kfunc_get_task_mm stub_gtm
#define kfunc_mmput stub_mmput
#define kfunc_copy_from_kernel_nofault NULL
#define kvar_memstart_addr NULL
#define kvar_physvirt_offset NULL
#define page_offset_base 0
#define kfunc_exit_mmap NULL
/* pgtable.c 诊断插桩在 harness 中降级为空操作（诊断价值属于内核态） */
#define pr_err(...) do {} while (0)
#define pr_warn(...) do {} while (0)
#define pr_info(...) do {} while (0)
static void *g_current_mm = NULL;
static void *stub_gtm(void *t) { (void)t; return g_current_mm; }
static void stub_mmput(void *m) { (void)m; }

/* gh_* 助手（harness：物理地址 == 指针值，单地址空间） */
#define gh_is_kva(a) ((a) != 0)
#define gh_safe_read_u64(a, o) (*(o) = *(volatile u64 *)(a), 1)
typedef struct { u64 *pgd; } stub_mm;
#define gh_mm_pgd(mm) (((stub_mm *)mm)->pgd)
static inline unsigned long gh_kaddr_to_phys(unsigned long va) { return va; }
static inline unsigned long gh_phys_to_virt(unsigned long pa) { return pa; }
static inline unsigned long gh_kaddr_to_pfn(unsigned long va) { return va >> 12; }
static inline void *gh_pfn_to_kaddr(unsigned long pfn) { return (void *)(pfn << 12); }
#define gh_lock() do {} while (0)
#define gh_unlock() do {} while (0)

/* 索引助手（与内核一致，4 级 4K） */
static inline unsigned long gh_pgd_index(unsigned long a) {
    int b = 12 - 3, s = 12 + (4 - 1) * b;
    return (a >> s) & ((1UL << b) - 1);
}
static inline unsigned long gh_pud_index(unsigned long a) {
    int b = 12 - 3, s = 12 + 2 * b;
    return (a >> s) & ((1UL << b) - 1);
}
static inline unsigned long gh_pmd_index(unsigned long a) {
    int b = 12 - 3, s = 12 + b;
    return (a >> s) & ((1UL << b) - 1);
}
static inline unsigned long gh_pte_index(unsigned long a) {
    return (a >> PAGE_SHIFT) & 511;
}
static inline unsigned long gh_pxd_page_vaddr(u64 v) {
    return v & 0x0000FFFFFFFFF000UL;
}

/* PTE 位（与内核一致） */
#define PTE_VALID (1UL << 0)
#define PTE_TYPE_PAGE (3UL << 0)
#define PTE_USER (1UL << 6)
#define PTE_RDONLY (1UL << 7)
#define PTE_SHARED (3UL << 8)
#define PTE_AF (1UL << 10)
#define PTE_NG (1UL << 11)
#define PTE_UXN (1UL << 54)
#define PTE_ATTRINDX_NORMAL (0UL << 2)
#define PTE_TABLE_BIT (1UL << 1)
#define GH_PXD_TYPE_TABLE 0x3UL

#include <errno.h>
extern void *g_current_mm;
#define current (g_current_mm)
#include "ghostmem_pgtable.c"

/* ---- 测试 ---- */
static int failures = 0;
#define CHECK(cond, msg) \
    do { if (!(cond)) { fprintf(stderr, "FAIL: %s\n", msg); failures++; } \
         else { printf("ok: %s\n", msg); } } while (0)

static unsigned long page_count(void) { return g_pages; }

int main(void)
{
    stub_mm mm;
    u64 pgd[512];
    unsigned long pfns[4];
    unsigned long va = 0x100000000UL; /* 4GB，2MB 对齐 */
    u64 *ptep;
    int i;

    memset(pgd, 0, sizeof(pgd));
    mm.pgd = pgd;

    /* 数据页 */
    for (i = 0; i < 4; i++)
        pfns[i] = gh_kaddr_to_pfn(stub_get_free_pages(0, 0));
    g_pages = 0; /* 只统计表页 */

    /* 1. map 4 页 RWX（prot=7） */
    CHECK(ghostmem_map_pages(&mm, va, pfns, 4, 7) == 0, "map 4 pages RWX");

    /* 2. PTE 内容：pfn + 权限 */
    ptep = ghostmem_get_pte(&mm, va);
    CHECK(ptep != NULL && (*ptep & PTE_VALID), "PTE present");
    CHECK(ptep && ((*ptep >> 12) & 0xFFFFFFFFFUL) == pfns[0], "PTE pfn matches");
    CHECK(ptep && (*ptep & PTE_USER), "PTE user");
    CHECK(ptep && !(*ptep & PTE_RDONLY), "PTE writable (RWX)");
    CHECK(ptep && !(*ptep & PTE_UXN), "PTE executable (RWX)");

    /* 3. 中间表页已分配 */
    CHECK(page_count() >= 1, "intermediate table pages allocated");

    /* 4. 末页 pfn */
    ptep = ghostmem_get_pte(&mm, va + 3 * PAGE_SIZE);
    CHECK(ptep && ((*ptep >> 12) & 0xFFFFFFFFFUL) == pfns[3], "PTE[3] pfn matches");

    /* 5. unmap：PTE 清除 + 空表回收（页计数归零 = 无泄漏） */
    ghostmem_unmap_pages(&mm, va, 4);
    ptep = ghostmem_get_pte(&mm, va);
    CHECK(ptep == NULL || !(*ptep & PTE_VALID), "PTE cleared after unmap");
    CHECK(page_count() == 0, "table pages reclaimed (no leak)");

    /* 6. 再 map/unmap（可重复性） */
    CHECK(ghostmem_map_pages(&mm, va, pfns, 4, 7) == 0, "re-map ok");
    ghostmem_unmap_pages(&mm, va, 4);
    CHECK(page_count() == 0, "re-unmap reclaims (no leak)");

    /* 8. copy_to_user_via_pte：向当前进程的用户缓冲页写数据 */
    {
        /* 模拟"用户缓冲页"：在 g_current_mm 里 map 一页（视为用户空间） */
        stub_mm cur_mm;
        u64 cur_pgd[512];
        unsigned long buf_pfn = gh_kaddr_to_pfn(stub_get_free_pages(0, 0));
        unsigned long buf_va = 0x20000000UL; /* 2GB，作为用户缓冲 */
        const char payload[] = "GHOSTMEM-PTE-COPY";
        char verify[32] = {0};
        u64 *ptep;

        memset(cur_pgd, 0, sizeof(cur_pgd));
        cur_mm.pgd = cur_pgd;
        g_current_mm = &cur_mm;

        /* 用户缓冲页有 PTE（可写） */
        CHECK(ghostmem_map_pages(&cur_mm, buf_va, &buf_pfn, 1, 7) == 0,
              "map user buffer page");

        /* 拷贝到用户缓冲中间偏移 */
        CHECK(ghostmem_copy_to_user_via_pte((void *)(buf_va + 8), payload,
                                            sizeof(payload)) == 0,
              "copy_to_user_via_pte ok");

        /* 验证字节落地（经物理页读回——用户 VA 在 harness 是模拟地址） */
        memcpy(verify, (void *)((buf_pfn << 12) + 8), sizeof(payload));
        CHECK(memcmp(verify, payload, sizeof(payload)) == 0,
              "payload landed in user buffer");

        /* 越界拒绝：跨页 */
        CHECK(ghostmem_copy_to_user_via_pte((void *)(buf_va + PAGE_SIZE - 4),
                                            payload, sizeof(payload)) == -EINVAL,
              "cross-page copy rejected");

        /* 未映射地址拒绝 */
        CHECK(ghostmem_copy_to_user_via_pte((void *)0x50000000UL, payload,
                                            sizeof(payload)) == -EFAULT,
              "unmapped buffer rejected");

        /* 无 current mm：返回 -ESRCH */
        g_current_mm = NULL;
        CHECK(ghostmem_copy_to_user_via_pte((void *)(buf_va + 8), payload,
                                            sizeof(payload)) == -ESRCH,
              "no current mm rejected");
        g_current_mm = &cur_mm;

        /* 清理 */
        ghostmem_unmap_pages(&cur_mm, buf_va, 1);
        ptep = ghostmem_get_pte(&cur_mm, buf_va);
        CHECK(ptep == NULL || !(*ptep & PTE_VALID), "buffer page cleared");
        stub_free_pages(buf_pfn << 12, 0);
    }

    /* 7. 只读映射权限 */
    CHECK(ghostmem_map_pages(&mm, va, pfns, 1, GHOSTMEM_PROT_READ) == 0, "map RO");
    ptep = ghostmem_get_pte(&mm, va);
    CHECK(ptep && (*ptep & PTE_RDONLY), "RO PTE has RDONLY");
    CHECK(ptep && (*ptep & PTE_UXN), "RO PTE has UXN (no exec)");
    ghostmem_unmap_pages(&mm, va, 1);

    /* 8. 双块共享 PUD 表：块 A 释放不误回收 B 的表页 */
    {
        unsigned long va2 = 0x10001000UL; /* 同 2MB 组，跨 PTE 表? 否——同组 */
        unsigned long pfns_b[2];
        pfns_b[0] = gh_kaddr_to_pfn(stub_get_free_pages(0, 0));
        pfns_b[1] = gh_kaddr_to_pfn(stub_get_free_pages(0, 0));
        CHECK(ghostmem_map_pages(&mm, va, pfns, 2, 7) == 0, "block A map");
        CHECK(ghostmem_map_pages(&mm, va2, pfns_b, 2, 7) == 0, "block B map");
        unsigned long before = page_count();
        ghostmem_unmap_pages(&mm, va, 2);
        CHECK(page_count() < before, "A unmap frees some tables");
        ghostmem_unmap_pages(&mm, va2, 2);
        {
            /* 找残留：检查各级表 */
            u64 *pgd_e = mm.pgd + gh_pgd_index(va);
            fprintf(stderr, "  [dbg] pgd entry: %lx\n", (unsigned long)*pgd_e);
            if (*pgd_e & 0x3UL) {
                u64 *pud_e = (u64 *)gh_pxd_page_vaddr(*pgd_e) + gh_pud_index(va);
                if (*pud_e & 0x3UL) {
                    u64 *pmd_e = (u64 *)gh_pxd_page_vaddr(*pud_e) + gh_pmd_index(va);
                    if (*pmd_e & 0x3UL) {
                        u64 *pte = (u64 *)gh_pxd_page_vaddr(*pmd_e);
                        int nz = 0;
                        for (int k = 0; k < 512; k++) if (pte[k]) nz++;
                        (void)nz;
                    }
                }
            }
        }
        /* 表结构干净 = pgd 槽清空（表页全回收）；数据页在真实路径由
         * block 释放，harness 手动 free 仅避免泄漏。 */
        u64 *pgd_e = mm.pgd + gh_pgd_index(va);
        CHECK(*pgd_e == 0, "B unmap reclaims all tables");
        for (int di = 0; di < 4; di++)
            stub_free_pages(pfns[di] << 12, 0);
        stub_free_pages(pfns_b[0] << 12, 0);
        stub_free_pages(pfns_b[1] << 12, 0);
    }

    /* 9. ghostmem_read/write_pages：跨进程 PTE 读写幽灵内存 */
    {
        unsigned long pfns_r[2];
        unsigned long va_r = 0x30000000UL; /* 3GB，2MB 对齐 */
        unsigned char wbuf[20], rbuf[20];
        u64 *ptep;

        pfns_r[0] = gh_kaddr_to_pfn(stub_get_free_pages(0, 0));
        pfns_r[1] = gh_kaddr_to_pfn(stub_get_free_pages(0, 0));
        CHECK(ghostmem_map_pages(&mm, va_r, pfns_r, 2, 7) == 0, "rw map 2 pages");

        /* 写入（经 PTE 到物理页） */
        memcpy(wbuf, "RW-TEST-PAYLOAD", 15);
        CHECK(ghostmem_write_pages(&mm, va_r + 5, wbuf, 15) == 0, "write_pages ok");

        /* 读回（跨页边界 5..20 落在页内；验证字节） */
        memset(rbuf, 0, sizeof(rbuf));
        CHECK(ghostmem_read_pages(&mm, va_r + 5, rbuf, 15) == 0, "read_pages ok");
        CHECK(memcmp(rbuf, wbuf, 15) == 0, "rw roundtrip matches");

        /* 跨页写（写 3 页长度 → 应拒绝？不——逐页处理支持跨页） */
        {
            unsigned char big[5000];
            memset(big, 0xAB, sizeof(big));
            CHECK(ghostmem_write_pages(&mm, va_r, big, sizeof(big)) == 0,
                  "write_pages cross-page ok");
            memset(rbuf, 0, sizeof(rbuf));
            CHECK(ghostmem_read_pages(&mm, va_r + 4096 - 2, rbuf, 4) == 0,
                  "read cross-page boundary");
            CHECK(rbuf[0] == 0xAB && rbuf[2] == 0xAB, "cross-page data matches");
        }

        /* 未映射地址拒绝 */
        CHECK(ghostmem_read_pages(&mm, 0x50000000UL, rbuf, 4) == -EFAULT,
              "read unmapped rejected");
        CHECK(ghostmem_write_pages(&mm, 0x50000000UL, wbuf, 4) == -EFAULT,
              "write unmapped rejected");

        /* 清理 */
        ghostmem_unmap_pages(&mm, va_r, 2);
        ptep = ghostmem_get_pte(&mm, va_r);
        CHECK(ptep == NULL || !(*ptep & PTE_VALID), "rw pages cleared");
        stub_free_pages(pfns_r[0] << 12, 0);
        stub_free_pages(pfns_r[1] << 12, 0);
    }

    printf("failures=%d\n", failures);
    return failures ? 1 : 0;
}
