// Physical memory allocator, for user processes,
// kernel stacks, page-table pages,
// and pipe buffers. Allocates whole 4096-byte pages.

#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "spinlock.h"
#include "riscv.h"
#include "defs.h"

void freerange(void *pa_start, void *pa_end);

extern char end[]; // first address after kernel.
                   // defined by kernel.ld.

struct run {
  struct run *next;
};

struct {
  struct spinlock lock;
  struct run *freelist;
} kmem;

// PART 2 - COW
static uint page_refs[(PHYSTOP - KERNBASE) / PGSIZE];

static uint
page_index(void *pa)
{
  return ((uint64)pa - KERNBASE) / PGSIZE;
}
//

void
kinit()
{
  initlock(&kmem.lock, "kmem");
  freerange(end, (void *)PHYSTOP);
}

void
freerange(void *pa_start, void *pa_end)
{
  char *p;
  p = (char *)PGROUNDUP((uint64)pa_start);
  for (; p + PGSIZE <= (char *)pa_end; p += PGSIZE) {
    page_refs[page_index(p)] = 1;
    kfree(p);
  }
}

// Free the page of physical memory pointed at by pa,
// which normally should have been returned by a
// call to kalloc().  (The exception is when
// initializing the allocator; see kinit above.)
void
kfree(void *pa)
{
  struct run *r;
  uint index;

  if (((uint64)pa % PGSIZE) != 0 || (char *)pa < end || (uint64)pa >= PHYSTOP)
    panic("kfree");

  index = page_index(pa);

  acquire(&kmem.lock);

  if (page_refs[index] == 0)
    panic("kfree: zero refcount");

  page_refs[index]--;

  if (page_refs[index] != 0) {
    release(&kmem.lock);
    return;
  }

  // Fill with junk only after the last reference is gone.
  memset(pa, 1, PGSIZE);

  r = (struct run *)pa;
  r->next = kmem.freelist;
  kmem.freelist = r;

  release(&kmem.lock);
}

// Allocate one 4096-byte page of physical memory.
// Returns a pointer that the kernel can use.
// Returns 0 if the memory cannot be allocated.
void *
kalloc(void)
{
  struct run *r;

  acquire(&kmem.lock);
  r = kmem.freelist;
  if (r) {
    kmem.freelist = r->next;
    page_refs[page_index(r)] = 1;
  }
  release(&kmem.lock);

  if (r)
    memset((char *)r, 5, PGSIZE); // fill with junk
  return (void *)r;
}

void
kaddref(void *pa)
{
  uint index = page_index(pa);

  acquire(&kmem.lock);
  if (page_refs[index] == 0)
    panic("kaddref: zero refcount");
  page_refs[index]++;
  release(&kmem.lock);
}