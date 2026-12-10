/*
 * Measurement harness for the report (NOT part of the codebase).
 * Links the unmodified production sources (libmem.c, mm64.c, mm-memphy.c,
 * mm-vm.c, sys_mem.c, syscall.c ...) and counts, without touching them:
 *   - page-table walks  : acquisitions of a page-table root lock
 *                         (every pte_* / pt_reserve call locks the root of
 *                         the tree exactly once for one walk);
 *   - data accesses     : MEMPHY_read / MEMPHY_write calls, per device;
 *   - table nodes       : nodes present at each level (walk of the tree
 *                         using the private layout in src/mm64-internal.h).
 * Build: see run_measure.sh.  Results go to stderr; the syscall log on
 * stdout is discarded.
 */
#include "common.h"
#include "mm.h"
#include "mm64.h"
#include "mm64-internal.h"
#include "libmem.h"
#include "dma.h"

#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int pg_getpage(struct mm_struct *mm, addr_t pgn, int *fpn, struct pcb_t *caller);

int dma_submit(uint32_t pid, uint64_t s, uint64_t d, uint64_t l, dma_done_fn f, void *c)
{
  (void)pid; (void)s; (void)d; (void)l; (void)f; (void)c;
  return -1;
}

#define PG ((addr_t)PAGING64_PAGESZ)
#define UBASE PAGING64_USER_VMA0_START
#define PGN(a) ((addr_t)(a) >> PAGING64_ADDR_PT_SHIFT)

/* ---------------- counters ---------------- */
static int counting = 0;
static long walks = 0;
static long ram_rd = 0, ram_wr = 0, swp_rd = 0, swp_wr = 0;
#define MAXROOTS 16
static void *roots[MAXROOTS];
static int nroots = 0;

static struct memphy_struct ram, swp0;
static struct memphy_struct *swp_tbl[PAGING_MAX_MMSWP];
static struct krnl_t krnl;
static struct mm_struct kmm;
static pthread_mutex_t reg_lock = PTHREAD_MUTEX_INITIALIZER;

int __real_pthread_mutex_lock(pthread_mutex_t *m);
int __wrap_pthread_mutex_lock(pthread_mutex_t *m)
{
  if (counting)
    for (int i = 0; i < nroots; i++)
      if ((void *)m == roots[i]) { walks++; break; }
  return __real_pthread_mutex_lock(m);
}

int __real_MEMPHY_read(struct memphy_struct *mp, addr_t a, BYTE *v);
int __wrap_MEMPHY_read(struct memphy_struct *mp, addr_t a, BYTE *v)
{
  if (counting) { if (mp == &ram) ram_rd++; else swp_rd++; }
  return __real_MEMPHY_read(mp, a, v);
}
int __real_MEMPHY_write(struct memphy_struct *mp, addr_t a, BYTE v);
int __wrap_MEMPHY_write(struct memphy_struct *mp, addr_t a, BYTE v)
{
  if (counting) { if (mp == &ram) ram_wr++; else swp_wr++; }
  return __real_MEMPHY_write(mp, a, v);
}

static void reset(void) { walks = ram_rd = ram_wr = swp_rd = swp_wr = 0; }
static void track(struct mm_struct *mm) { roots[nroots++] = &mm->pgd->lock; }

/* ---------------- node census ---------------- */
struct census { long p4d, pud, pmd, leaf, ptes; };
static struct census count_nodes(struct mm_struct *mm)
{
  struct census c = {0};
  struct pt_pgd *r = mm->pgd;
  for (int a = 0; a < 512; a++) { struct pt_p4d *p4 = r->child[a]; if (!p4) continue; c.p4d++;
   for (int b = 0; b < 512; b++) { struct pt_pud *pu = p4->child[b]; if (!pu) continue; c.pud++;
    for (int d = 0; d < 512; d++) { struct pt_pmd *pm = pu->child[d]; if (!pm) continue; c.pmd++;
     for (int e = 0; e < 512; e++) { struct pt_leaf *l = pm->child[e]; if (!l) continue; c.leaf++;
      for (int f = 0; f < 512; f++) if (l->entry[f]) c.ptes++; }}}}
  return c;
}
static long host_bytes(struct census c)
{
  return (long)sizeof(struct pt_pgd) + (c.p4d) * (long)sizeof(struct pt_p4d) +
         c.pud * (long)sizeof(struct pt_pud) + c.pmd * (long)sizeof(struct pt_pmd) +
         c.leaf * (long)sizeof(struct pt_leaf);
}
/* Theoretical hardware model: every table is one 4 KiB frame
 * (512 entries x 8 bytes, as in x86-64 5-level paging). */
static long hw_bytes(struct census c)
{
  return 4096L * (1 + c.p4d + c.pud + c.pmd + c.leaf);
}

/* ---------------- environment ---------------- */
static void setup(int ram_frames, int swp_frames)
{
  memset(&krnl, 0, sizeof(krnl));
  memset(&kmm, 0, sizeof(kmm));
  memset(swp_tbl, 0, sizeof(swp_tbl));
  assert(init_memphy(&ram, (addr_t)ram_frames * PG, 1) == 0);
  assert(init_memphy(&swp0, (addr_t)swp_frames * PG, 1) == 0);
  swp_tbl[0] = &swp0;
  krnl.mram = &ram; krnl.mswp = swp_tbl;
  krnl.active_mswp = &swp0; krnl.active_mswp_id = 0;
  krnl.registry_lock = &reg_lock;
  assert(init_mm(&kmm, NULL) == 0);
  krnl.mm = &kmm;
  nroots = 0;
}
static void free_dev(struct memphy_struct *mp)
{
  struct framephy_struct *lists[] = {mp->free_fp_list, mp->used_fp_list};
  for (int i = 0; i < 2; i++) {
    struct framephy_struct *f = lists[i];
    while (f) { struct framephy_struct *n = f->fp_next; free(f); f = n; }
  }
  free(mp->storage);
}
static void teardown(void)
{
  while (kmm.mmap) {
    struct vm_area_struct *v = kmm.mmap;
    while (v->vm_freerg_list) {
      struct vm_rg_struct *n = v->vm_freerg_list->rg_next;
      free(v->vm_freerg_list);
      v->vm_freerg_list = n;
    }
    kmm.mmap = v->vm_next;
    free(v);
  }
  mm64_pgd_destroy(&kmm);
  free_dev(&ram);
  free_dev(&swp0);
}
static void new_proc(struct pcb_t *p, struct mm_struct *mm, uint32_t pid)
{
  memset(p, 0, sizeof(*p)); memset(mm, 0, sizeof(*mm));
  p->pid = pid; p->krnl = &krnl; p->mm = mm;
  for (int k = 0; k < PAGING_MAX_SYMTBL_SZ; k++) p->kmap_slot[k] = -1;
  assert(init_mm(mm, p) == 0);
  for (int j = 0; j < MAX_PROCESS_REGISTRY; j++)
    if (!krnl.proc_registry[j]) { krnl.proc_registry[j] = p; break; }
  track(mm);
}
static int count_fp(struct framephy_struct *fp) { int n = 0; for (; fp; fp = fp->fp_next) n++; return n; }

#define OUT(...) fprintf(stderr, __VA_ARGS__)

/* E1: cost of one byte access to a resident page */
static void e1_resident(void)
{
  struct pcb_t p; struct mm_struct mm; addr_t a; BYTE v;
  setup(16, 16); new_proc(&p, &mm, 1);
  assert(__alloc(&p, 0, 0, 3 * PG, &a) == 0);
  const int N = 300;
  reset(); counting = 1;
  for (int i = 0; i < N; i++) assert(__write(&p, 0, 0, (addr_t)(i * 37) % (3 * PG), (BYTE)i) == 0);
  counting = 0;
  OUT("E1 write: accesses=%d walks=%ld ram_rd=%ld ram_wr=%ld -> walks/access=%.2f data/access=%.2f\n",
      N, walks, ram_rd, ram_wr, (double)walks / N, (double)(ram_rd + ram_wr) / N);
  reset(); counting = 1;
  for (int i = 0; i < N; i++) assert(__read(&p, 0, 0, (addr_t)(i * 37) % (3 * PG), &v) == 0 && v == (BYTE)i);
  counting = 0;
  OUT("E1 read : accesses=%d walks=%ld ram_rd=%ld ram_wr=%ld -> walks/access=%.2f data/access=%.2f\n",
      N, walks, ram_rd, ram_wr, (double)walks / N, (double)(ram_rd + ram_wr) / N);
  /* cost of mapping one page through __alloc (free RAM) */
  reset(); counting = 1;
  assert(__alloc(&p, 0, 1, PG, &a) == 0);
  counting = 0;
  OUT("E1 alloc 1 page (free RAM): walks=%ld\n", walks);
  struct census c = count_nodes(&mm);
  OUT("E1 tree after 4 pages: p4d=%ld pud=%ld pmd=%ld leaf=%ld ptes=%ld\n", c.p4d, c.pud, c.pmd, c.leaf, c.ptes);
  /* cross-check with the simulator's own counters (mm64_pt_get_stats):
   * they count every walk of this tree since init_mm, harness included */
  struct mm64_pt_stats st;
  assert(mm64_pt_get_stats(&mm, &st) == 0);
  OUT("E1 built-in counters: walks=%lu level_reads=%lu (%.2f per walk) tables=%lu+%lu+%lu+%lu+%lu bytes=%lu\n",
      st.walks, st.level_reads, st.walks ? (double)st.level_reads / st.walks : 0.0,
      st.tables[0], st.tables[1], st.tables[2], st.tables[3], st.tables[4], st.table_bytes);
  assert(free_pcb_memph(&p) == 0);
  teardown();
}

/* E2: cyclic access over 2R pages with R RAM frames (every access faults
 * under FIFO).  Reports walks and data accesses per fault, and verifies
 * every byte read back. */
static void e2_fault(int R)
{
  struct pcb_t p; struct mm_struct mm; addr_t a; BYTE v;
  int P = 2 * R;
  setup(R, P + 4); new_proc(&p, &mm, 1);
  for (int r = 0; r < P; r++) {
    assert(__alloc(&p, 0, r, PG, &a) == 0);
    assert(__write(&p, 0, r, 100, (BYTE)(r * 7 + 3)) == 0);
  }
  int rounds = 3, faults = 0, acc = 0, bad = 0;
  reset();
  for (int k = 0; k < rounds; k++)
    for (int r = 0; r < P; r++) {
      addr_t pte = pte_get_entry(&mm, PGN(mm.symrgtbl[r].rg_start), NULL); /* not counted */
      if (pte & PAGING_PTE_SWAPPED_MASK) faults++;
      counting = 1;
      int rc = __read(&p, 0, r, 100, &v);
      counting = 0;
      acc++;
      if (rc != 0 || v != (BYTE)(r * 7 + 3)) bad++;
    }
  OUT("E2 R=%d frames P=%d pages accesses=%d faults=%d corrupt=%d walks=%ld walks/fault=%.2f "
      "ram_rd=%ld ram_wr=%ld swp_rd=%ld swp_wr=%ld data/fault=%.1f\n",
      R, P, acc, faults, bad, walks, faults ? (double)walks / faults : 0.0,
      ram_rd, ram_wr, swp_rd, swp_wr,
      faults ? (double)(ram_rd + ram_wr + swp_rd + swp_wr) / faults : 0.0);
  assert(free_pcb_memph(&p) == 0);
  OUT("E2 R=%d after exit: ram_used=%d swp_used=%d\n", R, count_fp(ram.used_fp_list), count_fp(swp0.used_fp_list));
  teardown();
}

/* E3: storage of the tree for typical layouts (PTE values written directly,
 * no frames needed: we measure the table structure only). */
static void e3_layout(const char *name, addr_t base, addr_t stride, int n)
{
  struct mm_struct mm; memset(&mm, 0, sizeof(mm));
  assert(mm64_pgd_create(&mm) == 0);
  for (int i = 0; i < n; i++)
    assert(pte_set_fpn(&mm, PGN(base + (addr_t)i * stride), (addr_t)(i % 65536), NULL) == 0);
  struct census c = count_nodes(&mm);
  OUT("E3 %-28s pages=%5d p4d=%ld pud=%ld pmd=%ld leaf=%ld nodes=%ld host_bytes=%ld hw_bytes=%ld bytes/page_host=%.0f\n",
      name, n, c.p4d, c.pud, c.pmd, c.leaf, 1 + c.p4d + c.pud + c.pmd + c.leaf,
      host_bytes(c), hw_bytes(c), (double)host_bytes(c) / n);
  mm64_pgd_destroy(&mm);
}

/* E4: a course program (p0s: alloc 300, alloc 300, alloc 100) through the
 * real user path, plus one kmalloc in the shared kernel tree. */
static void e4_course(void)
{
  struct pcb_t p; struct mm_struct mm; addr_t a;
  setup(64, 64); new_proc(&p, &mm, 1);
  /* the real instruction path: liballoc picks the zone by size class */
  assert(liballoc(&p, 300, 0) == 0);
  assert(liballoc(&p, 300, 4) == 0);
  assert(libfree(&p, 0) == 0);
  assert(liballoc(&p, 100, 1) == 0);
  struct census c = count_nodes(&mm);
  OUT("E4 p0s user tree: ptes=%ld p4d=%ld pud=%ld pmd=%ld leaf=%ld host_bytes=%ld hw_bytes=%ld sbrk-vm_start=%lu\n",
      c.ptes, c.p4d, c.pud, c.pmd, c.leaf, host_bytes(c), hw_bytes(c),
      (unsigned long)(mm.mmap->sbrk - mm.mmap->vm_start));
  OUT("E4 p0s regions: rg4=[0x%lx,0x%lx) rg1=[0x%lx,0x%lx)\n",
      (unsigned long)mm.symrgtbl[4].rg_start, (unsigned long)mm.symrgtbl[4].rg_end,
      (unsigned long)mm.symrgtbl[1].rg_start, (unsigned long)mm.symrgtbl[1].rg_end);
  assert(__kmalloc(&p, 0, 0, 100, &a) == 0);
  struct census k = count_nodes(&kmm);
  OUT("E4 kernel tree after kmalloc(100): addr=0x%lx ptes=%ld p4d=%ld pud=%ld pmd=%ld leaf=%ld host_bytes=%ld\n",
      (unsigned long)a, k.ptes, k.p4d, k.pud, k.pmd, k.leaf, host_bytes(k));
  struct census c2 = count_nodes(&mm);
  OUT("E4 user tree unchanged by kmalloc: ptes=%ld\n", c2.ptes);
  OUT("E4 sizeof pt_pgd=%zu pt_p4d=%zu pt_pud=%zu pt_pmd=%zu pt_leaf=%zu mm_pte_t=%zu\n",
      sizeof(struct pt_pgd), sizeof(struct pt_p4d), sizeof(struct pt_pud),
      sizeof(struct pt_pmd), sizeof(struct pt_leaf), sizeof(mm_pte_t));
  assert(__kfree(&p, 0, 0) == 0);
  assert(free_pcb_memph(&p) == 0);
  teardown();
}

/* E5: worked translation example (one user VA) */
static void e5_example(void)
{
  struct pcb_t p; struct mm_struct mm; addr_t a;
  setup(8, 8); new_proc(&p, &mm, 1);
  assert(__alloc(&p, 0, 0, 300, &a) == 0);
  assert(__alloc(&p, 0, 1, 2 * PG, &a) == 0);  /* region 1 spans pages */
  addr_t va = mm.symrgtbl[1].rg_start + 0x1234;
  addr_t i5, i4, i3, i2, i1;
  get_pd_from_address(va, &i5, &i4, &i3, &i2, &i1);
  addr_t pte = pte_get_entry(&mm, PGN(va), NULL);
  OUT("E5 region1=[0x%lx,0x%lx) va=0x%lx pgn=0x%lx idx PGD=%lu P4D=%lu PUD=%lu PMD=%lu PT=%lu off=0x%lx pte=0x%08lx fpn=%lu pa=0x%lx\n",
      (unsigned long)mm.symrgtbl[1].rg_start, (unsigned long)mm.symrgtbl[1].rg_end,
      (unsigned long)va, (unsigned long)PGN(va), i5, i4, i3, i2, i1,
      (unsigned long)(va & (PG - 1)), (unsigned long)pte, (unsigned long)PAGING_FPN(pte),
      (unsigned long)(PAGING_FPN(pte) * PG + (va & (PG - 1))));
  assert(free_pcb_memph(&p) == 0);
  teardown();
}

/* E6: spec example address mapped through the real pte_* API */
static void e6_spec_example(void)
{
  struct mm_struct mm; memset(&mm, 0, sizeof(mm));
  assert(mm64_pgd_create(&mm) == 0);
  const addr_t va = 0x39ffe1d9c9abcULL;
  addr_t i5, i4, i3, i2, i1;
  get_pd_from_address(va, &i5, &i4, &i3, &i2, &i1);
  assert(pte_set_fpn(&mm, PGN(va), 42, NULL) == 0);
  addr_t pte = pte_get_entry(&mm, PGN(va), NULL);
  struct census c = count_nodes(&mm);
  OUT("E6 va=0x%lx pgn=0x%lx PGD=0x%lx P4D=0x%lx PUD=0x%lx PMD=0x%lx PT=0x%lx off=0x%lx pte=0x%08lx fpn=%lu pa=0x%lx nodes=%ld\n",
      (unsigned long)va, (unsigned long)PGN(va), i5, i4, i3, i2, i1, (unsigned long)(va & (PG - 1)),
      (unsigned long)pte, (unsigned long)PAGING_FPN(pte),
      (unsigned long)(PAGING_FPN(pte) * PG + (va & (PG - 1))), 1 + c.p4d + c.pud + c.pmd + c.leaf);
  /* non-canonical address is refused, kernel bottom goes to PGD 256 */
  addr_t bad = PGN(0x0100000000000000ULL);
  OUT("E6 non-canonical set rc=%d get=0x%lx\n", pte_set_fpn(&mm, bad, 1, NULL), (unsigned long)pte_get_entry(&mm, bad, NULL));
  get_pd_from_address(0xff00000000000000ULL, &i5, &i4, &i3, &i2, &i1);
  OUT("E6 kernel VA 0xff00000000000000 -> PGD=%lu P4D=%lu PUD=%lu PMD=%lu PT=%lu\n", i5, i4, i3, i2, i1);
  addr_t sw; init_pte(&sw, 0, 0, 0, 1, 1, 77);
  OUT("E6 swapped pte(type=1,off=77)=0x%08lx  present pte(fpn=42)=0x%08lx\n", (unsigned long)sw, (unsigned long)pte);
  mm64_pgd_destroy(&mm);
}

/* E7: macOS-style zones. One process allocates in SMALL, MEDIUM and LARGE
 * through liballoc; report addresses, page-table nodes and whether the
 * LARGE region got physically contiguous frames. */
static void e7_zones(void)
{
  struct pcb_t p; struct mm_struct mm;
  setup(64, 64); new_proc(&p, &mm, 1);
  const addr_t sizes[3] = {100, 4096, 64 * 1024};
  for (int r = 0; r < 3; r++) {
    assert(liballoc(&p, sizes[r], (uint32_t)r) == 0);
    struct vm_rg_struct *rg = &mm.symrgtbl[r];
    addr_t i5, i4, i3, i2, i1;
    get_pd_from_address(rg->rg_start, &i5, &i4, &i3, &i2, &i1);
    OUT("E7 size=%lu zone=%s rg=[0x%lx,0x%lx) block=%lu idx PGD=%lu P4D=%lu PUD=%lu PMD=%lu PT=%lu\n",
        (unsigned long)sizes[r], mm64_zone_name(rg->vmaid),
        (unsigned long)rg->rg_start, (unsigned long)rg->rg_end,
        (unsigned long)mm64_zone_block(rg->vmaid, sizes[r]), i5, i4, i3, i2, i1);
  }
  /* LARGE region: are its frames consecutive? */
  struct vm_rg_struct *lg = &mm.symrgtbl[2];
  addr_t first = PAGING_FPN(pte_get_entry(&mm, PGN(lg->rg_start), NULL));
  int npg = (int)((lg->rg_end - lg->rg_start) / PG), contig = 1;
  for (int i = 1; i < npg; i++)
    if (PAGING_FPN(pte_get_entry(&mm, PGN(lg->rg_start) + i, NULL)) != first + (addr_t)i)
      contig = 0;
  struct census c = count_nodes(&mm);
  OUT("E7 LARGE %d pages, frames %lu..%lu contiguous=%d\n", npg, (unsigned long)first,
      (unsigned long)(first + npg - 1), contig);
  OUT("E7 tree with 3 zones: ptes=%ld p4d=%ld pud=%ld pmd=%ld leaf=%ld nodes=%ld host_bytes=%ld hw_bytes=%ld\n",
      c.ptes, c.p4d, c.pud, c.pmd, c.leaf, 1 + c.p4d + c.pud + c.pmd + c.leaf,
      host_bytes(c), hw_bytes(c));
  assert(free_pcb_memph(&p) == 0);
  OUT("E7 after exit: ram_used=%d\n", count_fp(ram.used_fp_list));
  teardown();
}

int main(void)
{
  if (!freopen("/dev/null", "w", stdout)) return 1;
  e1_resident();
  e2_fault(2); e2_fault(8); e2_fault(15);
  e3_layout("1 page", UBASE, PG, 1);
  e3_layout("contiguous 1 MiB", UBASE, PG, 256);
  e3_layout("contiguous 2 MiB+4K (513 pg)", UBASE, PG, 513);
  e3_layout("contiguous 64 MiB", UBASE, PG, 16384);
  e3_layout("sparse 64 pages / 2 MiB", UBASE, (addr_t)1 << 21, 64);
  e3_layout("sparse 64 pages / 1 GiB", UBASE, (addr_t)1 << 30, 64);
  e3_layout("sparse 64 pages / 512 GiB", UBASE, (addr_t)1 << 39, 64);
  e4_course();
  e5_example();
  e6_spec_example();
  e7_zones();
  OUT("DONE\n");
  return 0;
}
