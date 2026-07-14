#include "param.h"
#include "types.h"
#include "memlayout.h"
#include "elf.h"
#include "riscv.h"
#include "defs.h"
#include "spinlock.h"
#include "proc.h"
#include "fs.h"

/*
 * the kernel's page table.
 */
pagetable_t kernel_pagetable;

extern char etext[];  // kernel.ld sets this to end of kernel code.

extern char trampoline[]; // trampoline.S

// Make a direct-map page table for the kernel.
pagetable_t
kvmmake(void)
{
  pagetable_t kpgtbl;

  kpgtbl = (pagetable_t) kalloc();
  memset(kpgtbl, 0, PGSIZE);

  // uart registers
  kvmmap(kpgtbl, UART0, UART0, PGSIZE, PTE_R | PTE_W);

  // virtio mmio disk interface
  kvmmap(kpgtbl, VIRTIO0, VIRTIO0, PGSIZE, PTE_R | PTE_W);

#ifdef LAB_NET
  // PCI-E ECAM (configuration space), for pci.c
  kvmmap(kpgtbl, 0x30000000L, 0x30000000L, 0x10000000, PTE_R | PTE_W);

  // pci.c maps the e1000's registers here.
  kvmmap(kpgtbl, 0x40000000L, 0x40000000L, 0x20000, PTE_R | PTE_W);
#endif  

  // PLIC
  kvmmap(kpgtbl, PLIC, PLIC, 0x4000000, PTE_R | PTE_W);

  // map kernel text executable and read-only.
  kvmmap(kpgtbl, KERNBASE, KERNBASE, (uint64)etext-KERNBASE, PTE_R | PTE_X);

  // map kernel data and the physical RAM we'll make use of.
  kvmmap(kpgtbl, (uint64)etext, (uint64)etext, PHYSTOP-(uint64)etext, PTE_R | PTE_W);

  // map the trampoline for trap entry/exit to
  // the highest virtual address in the kernel.
  kvmmap(kpgtbl, TRAMPOLINE, (uint64)trampoline, PGSIZE, PTE_R | PTE_X);

  // allocate and map a kernel stack for each process.
  proc_mapstacks(kpgtbl);
  
  return kpgtbl;
}

// Initialize the kernel_pagetable, shared by all CPUs.
void
kvminit(void)
{
  kernel_pagetable = kvmmake();
}

// Switch the current CPU's h/w page table register to
// the kernel's page table, and enable paging.
void
kvminithart()
{
  // wait for any previous writes to the page table memory to finish.
  sfence_vma();

  w_satp(MAKE_SATP(kernel_pagetable));

  // flush stale entries from the TLB.
  sfence_vma();
}

// Walk the page table and return the relevant PTE.
// If a leaf is encountered early, levelp reports its level.
static pte_t *
walkpte(pagetable_t pagetable, uint64 va, int alloc, int *levelp)
{
  if(va >= MAXVA)
    panic("walk");

  for(int level = 2; level > 0; level--){
    pte_t *pte = &pagetable[PX(level, va)];

    if(*pte & PTE_V){
      // A leaf at level 1 is a 2-MiB superpage.
      if(PTE_LEAF(*pte)){
        if(levelp)
          *levelp = level;
        return pte;
      }

      pagetable = (pagetable_t)PTE2PA(*pte);
    } else {
      if(!alloc ||
         (pagetable = (pagetable_t)kalloc()) == 0)
        return 0;

      memset(pagetable, 0, PGSIZE);
      *pte = PA2PTE(pagetable) | PTE_V;
    }
  }

  if(levelp)
    *levelp = 0;

  return &pagetable[PX(0, va)];
}

pte_t *
walk(pagetable_t pagetable, uint64 va, int alloc)
{
  return walkpte(pagetable, va, alloc, 0);
}

// Return the PTE at target_level.
// target_level == 1 is used for 2-MiB mappings.
static pte_t *
walktolevel(pagetable_t pagetable, uint64 va,
            int alloc, int target_level)
{
  if(va >= MAXVA)
    panic("walktolevel");

  if(target_level < 0 || target_level > 2)
    panic("walktolevel: level");

  for(int level = 2; level > target_level; level--){
    pte_t *pte = &pagetable[PX(level, va)];

    if(*pte & PTE_V){
      // Cannot descend through an existing leaf mapping.
      if(PTE_LEAF(*pte))
        return 0;

      pagetable = (pagetable_t)PTE2PA(*pte);
    } else {
      if(!alloc ||
         (pagetable = (pagetable_t)kalloc()) == 0)
        return 0;

      memset(pagetable, 0, PGSIZE);
      *pte = PA2PTE(pagetable) | PTE_V;
    }
  }

  return &pagetable[PX(target_level, va)];
}

// Look up a virtual address, return the physical address,
// or 0 if not mapped.
// Can only be used to look up user pages.
uint64
walkaddr(pagetable_t pagetable, uint64 va)
{
  pte_t *pte;
  uint64 pa;
  int level;

  if(va >= MAXVA)
    return 0;

  pte = walkpte(pagetable, va, 0, &level);
  if(pte == 0)
    return 0;

  if((*pte & PTE_V) == 0)
    return 0;

  if((*pte & PTE_U) == 0)
    return 0;

  pa = PTE2PA(*pte);

  // Return the physical base of the 4-KiB page containing va.
  // For a level-1 leaf, add va's offset inside the 2-MiB page.
  uint64 leafsize = 1L << PXSHIFT(level);
  pa += PGROUNDDOWN(va) & (leafsize - 1);

  return pa;
}


#if defined(LAB_PGTBL) || defined(SOL_MMAP) || defined(SOL_COW)

// Recursively print all valid PTEs in a three-level Sv39 page table.
//
// level:
//   2 = root page table
//   1 = middle page table
//   0 = bottom page table
//
// va stores the virtual-address prefix determined by upper levels.
static void
vmprintwalk(pagetable_t pagetable, int level, uint64 va)
{
  // Each page-table page contains 512 PTEs.
  for(int i = 0; i < 512; i++){
    pte_t pte = pagetable[i];

    // Ignore invalid PTEs.
    if((pte & PTE_V) == 0)
      continue;

    // Add this level's nine-bit index to the virtual address.
    uint64 pteva = va | ((uint64)i << PXSHIFT(level));

    // Level 2 prints one " ..";
    // level 1 prints two;
    // level 0 prints three.
    for(int depth = 0; depth < 3 - level; depth++)
      printf(" ..");

    printf("%p: pte %p pa %p\n",
       (void *)pteva,
       (void *)pte,
       (void *)PTE2PA(pte));

    // A non-leaf PTE points to the next-level page-table page.
    // Do not recurse below level 0.
    if(level > 0 && !PTE_LEAF(pte)){
      pagetable_t child =
        (pagetable_t)PTE2PA(pte);

      vmprintwalk(child, level - 1, pteva);
    }
  }
}

void
vmprint(pagetable_t pagetable)
{
  printf("page table %p\n", pagetable);
  vmprintwalk(pagetable, 2, 0);
}

#endif



// add a mapping to the kernel page table.
// only used when booting.
// does not flush TLB or enable paging.
void
kvmmap(pagetable_t kpgtbl, uint64 va, uint64 pa, uint64 sz, int perm)
{
  if(mappages(kpgtbl, va, sz, pa, perm) != 0)
    panic("kvmmap");
}

// Create PTEs for virtual addresses starting at va that refer to
// physical addresses starting at pa.
// va and size MUST be page-aligned.
// Returns 0 on success, -1 if walk() couldn't
// allocate a needed page-table page.
int
mappages(pagetable_t pagetable, uint64 va, uint64 size, uint64 pa, int perm)
{
  uint64 a, last;
  pte_t *pte;

  if((va % PGSIZE) != 0)
    panic("mappages: va not aligned");

  if((size % PGSIZE) != 0)
    panic("mappages: size not aligned");

  if(size == 0)
    panic("mappages: size");
  
  a = va;
  last = va + size - PGSIZE;
  for(;;){
    if((pte = walk(pagetable, a, 1)) == 0)
      return -1;
    if(*pte & PTE_V)
      panic("mappages: remap");
    *pte = PA2PTE(pa) | perm | PTE_V;
    if(a == last)
      break;
    a += PGSIZE;
    pa += PGSIZE;
  }
  return 0;
}

// Return non-zero if this page-table page has no valid entries.
static int
pagetableempty(pagetable_t pagetable)
{
  for(int i = 0; i < 512; i++){
    if(pagetable[i] & PTE_V)
      return 0;
  }

  return 1;
}

static int
supermappage(pagetable_t pagetable, uint64 va,
             uint64 pa, int perm)
{
  pte_t *pte;

  if((va % SUPERPGSIZE) != 0)
    panic("supermappage: va");

  if((pa % SUPERPGSIZE) != 0)
    panic("supermappage: pa");

  pte = walktolevel(pagetable, va, 1, 1);
  if(pte == 0)
    return -1;

  if(*pte & PTE_V)
    panic("supermappage: remap");

  // R/W/X makes this Level-1 PTE a leaf PTE.
  *pte = PA2PTE(pa) | perm | PTE_V;

  return 0;
}

// create an empty user page table.
// returns 0 if out of memory.
pagetable_t
uvmcreate()
{
  pagetable_t pagetable;
  pagetable = (pagetable_t) kalloc();
  if(pagetable == 0)
    return 0;
  memset(pagetable, 0, PGSIZE);
  return pagetable;
}

static int
demotesuperpage(pagetable_t pagetable, uint64 va)
{
  pte_t *pte;
  pte_t oldpte;
  pagetable_t lower;
  uint64 oldpa;
  uint flags;
  int level;
  int i;

  pte = walkpte(pagetable, va, 0, &level);

  if(pte == 0 ||
     (*pte & PTE_V) == 0 ||
     level != 1 ||
     !PTE_LEAF(*pte))
    return -1;

  oldpte = *pte;
  oldpa = PTE2PA(oldpte);
  flags = PTE_FLAGS(oldpte);

  // Allocate the new level-0 page table.
  lower = (pagetable_t)kalloc();
  if(lower == 0)
    return -1;

  memset(lower, 0, PGSIZE);

  // Allocate and copy all 512 ordinary pages.
  for(i = 0; i < 512; i++){
    char *mem = (char*)kalloc();

    if(mem == 0)
      goto bad;

    memmove(
      mem,
      (void*)(oldpa + (uint64)i * PGSIZE),
      PGSIZE
    );

    lower[i] =
      PA2PTE((uint64)mem) |
      flags;
  }

  // The old level-1 leaf now points to a level-0 page table.
  *pte = PA2PTE((uint64)lower) | PTE_V;

  // The data has been copied into ordinary pages.
  superfree((void*)oldpa);

  return 0;

bad:
  // Release ordinary pages allocated before the failure.
  for(int j = 0; j < i; j++){
    if(lower[j] & PTE_V)
      kfree((void*)PTE2PA(lower[j]));
  }

  kfree((void*)lower);
  return -1;
}

// Remove npages of mappings starting from va. va must be
// page-aligned. It's OK if the mappings don't exist.
// Optionally free the physical memory.
void
uvmunmap(pagetable_t pagetable, uint64 va,
         uint64 npages, int do_free)
{
  uint64 a;
  uint64 end;

  if((va % PGSIZE) != 0)
    panic("uvmunmap: not aligned");

  a = va;
  end = va + npages * PGSIZE;

  while(a < end){
    pte_t *pte;
    int level;

    pte = walkpte(pagetable, a, 0, &level);

    if(pte == 0 || (*pte & PTE_V) == 0){
      a += PGSIZE;
      continue;
    }

    if(!PTE_LEAF(*pte))
      panic("uvmunmap: not a leaf");

    if(level == 1){
      uint64 superva = SUPERPGROUNDDOWN(a);

      // The removal range contains the complete superpage.
      if(a == superva && end - a >= SUPERPGSIZE){
        if(do_free)
          superfree((void*)PTE2PA(*pte));

        *pte = 0;
        a += SUPERPGSIZE;
        continue;
      }

      // Only part of the superpage is being removed.
      if(demotesuperpage(pagetable, a) < 0)
        panic("uvmunmap: demote");

      // Retry the same virtual address. It is now a level-0 mapping.
      continue;
    }

    if(level == 0){
      uint64 pageva = a;

      if(do_free)
        kfree((void*)PTE2PA(*pte));

      // Remove the level-0 leaf mapping.
      *pte = 0;

      // Find the level-1 PTE that points to this level-0 table.
      pte_t *l1pte =
        walktolevel(pagetable, pageva, 0, 1);

      if(l1pte != 0 &&
        (*l1pte & PTE_V) &&
        !PTE_LEAF(*l1pte)){

        pagetable_t lower =
          (pagetable_t)PTE2PA(*l1pte);

        // If all 512 level-0 entries have now been removed,
        // free the empty level-0 page table and clear its
        // parent level-1 PTE.
        if(pagetableempty(lower)){
          kfree((void*)lower);
          *l1pte = 0;
        }
      }

      a += PGSIZE;
      continue;
    }
    panic("uvmunmap: unsupported leaf");
  }
}


// Allocate PTEs and physical memory to grow process from oldsz to
// newsz, which need not be page aligned.  Returns new size or 0 on error.
uint64
uvmalloc(pagetable_t pagetable, uint64 oldsz,
         uint64 newsz, int xperm)
{
  char *mem;
  uint64 a;
  uint64 allocsz;
  int mapped;

  if(newsz < oldsz)
    return oldsz;

  oldsz = PGROUNDUP(oldsz);

  for(a = oldsz; a < newsz; a += allocsz){
    int use_superpage =
      (a % SUPERPGSIZE) == 0 &&
      newsz - a >= SUPERPGSIZE;

    if(use_superpage){
      allocsz = SUPERPGSIZE;
      mem = (char*)superalloc();
    } else {
      allocsz = PGSIZE;
      mem = (char*)kalloc();
    }

    if(mem == 0){
      uvmdealloc(pagetable, a, oldsz);
      return 0;
    }

#ifndef LAB_SYSCALL
    memset(mem, 0, allocsz);
#endif

    if(use_superpage){
      mapped = supermappage(
        pagetable,
        a,
        (uint64)mem,
        PTE_R | PTE_U | xperm
      );
    } else {
      mapped = mappages(
        pagetable,
        a,
        PGSIZE,
        (uint64)mem,
        PTE_R | PTE_U | xperm
      );
    }

    if(mapped != 0){
      if(use_superpage)
        superfree(mem);
      else
        kfree(mem);

      uvmdealloc(pagetable, a, oldsz);
      return 0;
    }
  }

  return newsz;
}

// Deallocate user pages to bring the process size from oldsz to
// newsz.  oldsz and newsz need not be page-aligned, nor does newsz
// need to be less than oldsz.  oldsz can be larger than the actual
// process size.  Returns the new process size.
uint64
uvmdealloc(pagetable_t pagetable, uint64 oldsz, uint64 newsz)
{
  if(newsz >= oldsz)
    return oldsz;

  if(PGROUNDUP(newsz) < PGROUNDUP(oldsz)){
    int npages = (PGROUNDUP(oldsz) - PGROUNDUP(newsz)) / PGSIZE;
    uvmunmap(pagetable, PGROUNDUP(newsz), npages, 1);
  }

  return newsz;
}

// Recursively free page-table pages.
// All leaf mappings must already have been removed.
void
freewalk(pagetable_t pagetable)
{
  // there are 2^9 = 512 PTEs in a page table.
  for(int i = 0; i < 512; i++){
    pte_t pte = pagetable[i];
    if((pte & PTE_V) && (pte & (PTE_R|PTE_W|PTE_X)) == 0){
      // this PTE points to a lower-level page table.
      uint64 child = PTE2PA(pte);
      freewalk((pagetable_t)child);
      pagetable[i] = 0;
    } else if(pte & PTE_V){
      // backtrace();
      panic("freewalk: leaf");
    }
  }
  kfree((void*)pagetable);
}

// Free user memory pages,
// then free page-table pages.
void
uvmfree(pagetable_t pagetable, uint64 sz)
{
  if(sz > 0)
    uvmunmap(pagetable, 0, PGROUNDUP(sz)/PGSIZE, 1);
  freewalk(pagetable);
}

// Given a parent process's page table, copy
// its memory into a child's page table.
// Copies both the page table and the
// physical memory.
// returns 0 on success, -1 on failure.
// frees any allocated pages on failure.
int
uvmcopy(pagetable_t old, pagetable_t new, uint64 sz)
{
  pte_t *pte;
  uint64 pa;
  uint64 i;
  uint flags;
  char *mem;
  uint64 szinc;

  for(i = 0; i < sz; i += szinc){
    int level;

    // Reset before any possible continue.
    szinc = PGSIZE;

    pte = walkpte(old, i, 0, &level);
    if(pte == 0)
      continue;

    if((*pte & PTE_V) == 0)
      continue;

    pa = PTE2PA(*pte);
    flags = PTE_FLAGS(*pte);

    if(level == 1){
      if((i % SUPERPGSIZE) != 0)
        panic("uvmcopy: super alignment");

      if(i + SUPERPGSIZE > sz)
        panic("uvmcopy: partial superpage");

      szinc = SUPERPGSIZE;

      mem = (char*)superalloc();
      if(mem == 0){
        printf("uvmcopy: superalloc failed at va %p\n",
              (void*)i);
        goto err;
      }

      memmove(mem, (void*)pa, SUPERPGSIZE);

      if(supermappage(new, i, (uint64)mem, flags) != 0){
        printf("uvmcopy: supermappage failed at va %p\n",
              (void*)i);
        superfree(mem);
        goto err;
      }

      continue;
    }

    if(level == 0){
      mem = (char*)kalloc();
      if(mem == 0)
        goto err;

      memmove(mem, (void*)pa, PGSIZE);

      if(mappages(
           new,
           i,
           PGSIZE,
           (uint64)mem,
           flags
         ) != 0){
        kfree(mem);
        goto err;
      }

      continue;
    }

    panic("uvmcopy: unsupported leaf");
  }

  return 0;

err:
  uvmunmap(new, 0, i / PGSIZE, 1);
  return -1;
}

// mark a PTE invalid for user access.
// used by exec for the user stack guard page.
void
uvmclear(pagetable_t pagetable, uint64 va)
{
  pte_t *pte;
  
  pte = walk(pagetable, va, 0);
  if(pte == 0)
    panic("uvmclear");
  *pte &= ~PTE_U;
}

// Copy from kernel to user.
// Copy len bytes from src to virtual address dstva in a given page table.
// Return 0 on success, -1 on error.
int
copyout(pagetable_t pagetable, uint64 dstva, char *src, uint64 len)
{
  uint64 n, va0, pa0;
  pte_t *pte;

  while(len > 0){
    va0 = PGROUNDDOWN(dstva);
    if (va0 >= MAXVA)
      return -1;

    pa0 = walkaddr(pagetable, va0);
    if(pa0 == 0) {
      if((pa0 = vmfault(pagetable, va0, 0)) == 0) {
        return -1;
      }
    }

    if((pte = walk(pagetable, va0, 0)) == 0) {
      // printf("copyout: pte should exist %lx %ld\n", dstva, len);
      return -1;
    }


    // forbid copyout over read-only user text pages.
    if((*pte & PTE_W) == 0)
      return -1;
    
    n = PGSIZE - (dstva - va0);
    if(n > len)
      n = len;
    memmove((void *)(pa0 + (dstva - va0)), src, n);

    len -= n;
    src += n;
    dstva = va0 + PGSIZE;
  }
  return 0;
}

// Copy from user to kernel.
// Copy len bytes to dst from virtual address srcva in a given page table.
// Return 0 on success, -1 on error.
int
copyin(pagetable_t pagetable, char *dst, uint64 srcva, uint64 len)
{
  uint64 n, va0, pa0;
  
  while(len > 0){
    va0 = PGROUNDDOWN(srcva);
    pa0 = walkaddr(pagetable, va0);
    if(pa0 == 0) {
      if((pa0 = vmfault(pagetable, va0, 0)) == 0) {
        return -1;
      }
    }
    n = PGSIZE - (srcva - va0);
    if(n > len)
      n = len;
    memmove(dst, (void *)(pa0 + (srcva - va0)), n);

    len -= n;
    dst += n;
    srcva = va0 + PGSIZE;
  }
  return 0;
}

// Copy a null-terminated string from user to kernel.
// Copy bytes to dst from virtual address srcva in a given page table,
// until a '\0', or max.
// Return 0 on success, -1 on error.
int
copyinstr(pagetable_t pagetable, char *dst, uint64 srcva, uint64 max)
{
  uint64 n, va0, pa0;
  int got_null = 0;

  while(got_null == 0 && max > 0){
    va0 = PGROUNDDOWN(srcva);
    pa0 = walkaddr(pagetable, va0);
    if(pa0 == 0)
      return -1;
    n = PGSIZE - (srcva - va0);
    if(n > max)
      n = max;

    char *p = (char *) (pa0 + (srcva - va0));
    while(n > 0){
      if(*p == '\0'){
        *dst = '\0';
        got_null = 1;
        break;
      } else {
        *dst = *p;
      }
      --n;
      --max;
      p++;
      dst++;
    }

    srcva = va0 + PGSIZE;
  }
  if(got_null){
    return 0;
  } else {
    return -1;
  }
}




// allocate and map user memory if process is referencing a page
// that was lazily allocated in sys_sbrk().
// returns 0 if va is invalid or already mapped, or if
// out of physical memory, and physical address if successful.
uint64
vmfault(pagetable_t pagetable, uint64 va, int read)
{
  uint64 mem;
  struct proc *p = myproc();
  

  if (va >= p->sz)
    return 0;
  va = PGROUNDDOWN(va);
  if(ismapped(pagetable, va)) {
    return 0;
  }
  mem = (uint64) kalloc();
  if(mem == 0)
    return 0;
  memset((void *) mem, 0, PGSIZE);
  if (mappages(p->pagetable, va, PGSIZE, mem, PTE_W|PTE_U|PTE_R) != 0) {
    kfree((void *)mem);
    return 0;
  }
  return mem;
}

int
ismapped(pagetable_t pagetable, uint64 va) {
  pte_t *pte = walk(pagetable, va, 0);
  if (pte == 0) {
    return 0;
  }
  if (*pte & PTE_V){
    return 1;
  }
  return 0;
}



#ifdef LAB_PGTBL
pte_t*
pgpte(pagetable_t pagetable, uint64 va) {
  return walk(pagetable, va, 0);
}
#endif
