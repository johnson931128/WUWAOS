#include "kernel/mm/vm.h"
#include "arch/riscv/hart.h"
#include "kernel/io/console.h"
#include "syscall_numbers.h"
#include "process_limits.h"
#include "thread_limits.h"
#include "kernel/mm/swap.h"
#include "kernel/proc/gate.h"
#include "kernel/proc/process.h"
#include "kernel/proc/spinlock.h"

#define PTE_V (1UL << 0)
#define PTE_R (1UL << 1)
#define PTE_W (1UL << 2)
#define PTE_X (1UL << 3)
#define PTE_U (1UL << 4)
#define PTE_A (1UL << 6)
#define PTE_D (1UL << 7)
#define PTE_COW (1UL << 8) /* Sv39 RSW[0], for originally writable user leaves. */
#define PTE_FLAGS ((1UL << 10) - 1)
#define PTE_LEAF (PTE_R | PTE_W | PTE_X)
#define KERNEL_BASE 0x80200000UL
#define UART_BASE 0x10000000UL
#define USER_LIMIT (1UL << 38)
#define ELF_IMAGE_PAGES ((USER_ELF_IMAGE_END - USER_ENTRY) / PAGE_SIZE)
#define FIXED_PAGES (ELF_IMAGE_PAGES + 1)
#define EXTRA_STACK_PAGES (THREAD_EXTRA_STACK_SLOTS * 8UL)
#define STACK_FIRST_PAGE FIXED_PAGES
#define HEAP_FIRST_PAGE (FIXED_PAGES + EXTRA_STACK_PAGES)
#define SPACE_PAGES (HEAP_FIRST_PAGE + USER_HEAP_PAGES)

typedef uint64_t PageTable[512];
_Static_assert(sizeof(PageTable) == PAGE_SIZE, "Sv39 table occupies one page");
typedef struct {
    uintptr_t physical;
    uint64_t arrival;
    unsigned int slot, pins;
    int dirty;
} VmPage;
typedef struct {
    SpinLock lock;
    uintptr_t root, heap_end;
    long program;
    size_t faults;
    unsigned char elf_permissions[ELF_IMAGE_PAGES];
    unsigned int stack_slots;
    VmPage pages[SPACE_PAGES];
} VmSpace;

/* Metadata only; physical user memory is never preallocated here. */
static VmSpace spaces[PROCESS_LIMIT + 1];
/* One reference per resident user mapping, under vm_gate. The allocator
   continues to manage page tables and other kernel allocations separately. */
static uint8_t frame_refs[(RAM_END - RAM_BASE) / PAGE_SIZE];
_Static_assert(PROCESS_LIMIT + 1 <= UINT8_MAX, "User frame reference capacity");
static uintptr_t kernel_root, mmio[16];
static uintptr_t kernel_guard_pages[THREAD_LIMIT + HART_LIMIT];
static size_t kernel_guard_count;
static size_t mmio_count, resident, frame_limit = VM_DEFAULT_FRAMES;
static uint64_t next_arrival;
static KernelGate vm_gate;
static unsigned vm_fast_active;
static unsigned vm_global_exclusive;
static unsigned vm_global_depth;
static uintptr_t hart_active_root[HART_LIMIT];
static const VmSpace *fork_source; /* Excluded from eviction until fork preparation ends. */
static struct {
    size_t faults, soft_loads, images, zeroes, ins, outs, drops, invalid, io_errors, copies;
    size_t shared_frames, fork_shared, cow_faults, cow_copyouts, cow_copies, cow_reuses;
    size_t shared_evictions, shared_rollbacks;
} stats;
static unsigned char clone_buffer[PAGE_SIZE] __attribute__((aligned(PAGE_SIZE)));
extern unsigned char __text_end[], __rodata_end[];
extern const unsigned char __user_image_start[], __user_image_end[];
extern const unsigned char __app_image_start[], __app_image_end[];
extern const unsigned char __fan_image_start[], __fan_image_end[];
extern const unsigned char __workstate_image_start[], __workstate_image_end[];

static _Noreturn void vm_panic(const char *message) {
    console_puts("[vm] "); console_puts(message); console_putc('\n'); kernel_idle();
}

static uint8_t *frame_ref(uintptr_t physical) {
    if (physical < RAM_BASE || physical >= RAM_END || (physical & (PAGE_SIZE - 1)))
        vm_panic("Invalid user frame address");
    return &frame_refs[(physical - RAM_BASE) / PAGE_SIZE];
}

static void retain_frame(uintptr_t physical) {
    uint8_t *refs = frame_ref(physical);
    if (*refs >= PROCESS_LIMIT + 1) vm_panic("User frame reference overflow");
    if ((*refs)++ == 0) ++resident;
    else if (*refs == 2) ++stats.shared_frames;
}

/* The caller has revoked the mapping and synchronized TLBs. */
static void release_frame(uintptr_t physical) {
    uint8_t *refs = frame_ref(physical);
    if (*refs == 0) vm_panic("Release of unowned user frame");
    if (*refs == 2) --stats.shared_frames;
    if (--*refs == 0) {
        --resident;
        page_free(physical);
    }
}

static void flush(void) {
    __asm__ volatile("fence rw, rw\nsfence.vma zero, zero" : : : "memory");
    hart_invalidate_remote_tlbs();
}

static void flush_space(uintptr_t root) {
    __asm__ volatile("fence rw, rw\nsfence.vma zero, zero" : : : "memory");
    const unsigned self = hart_id();
    const unsigned long online = hart_online_mask();
    unsigned long remote = 0;
    for (unsigned h = 0; h < HART_LIMIT; ++h) {
        if (h == self || !(online & (1UL << h))) continue;
        if (__atomic_load_n(&hart_active_root[h], __ATOMIC_SEQ_CST) == root) {
            remote |= (1UL << h);
        }
    }
    if (remote) hart_invalidate_remote_tlbs_mask(remote);
}

static uint64_t *vm_walk_noevict(uintptr_t root, uintptr_t address) {
    if (root == 0 || address >= USER_LIMIT) return 0;
    uint64_t *table = (uint64_t *)root;
    for (int level = 2; level > 0; --level) {
        uint64_t *entry = &table[(address >> (12 + 9 * level)) & 511];
        if ((*entry & PTE_V) == 0) {
            const uintptr_t child = page_alloc();
            if (child == 0) return 0;
            *entry = ((child >> 12) << 10) | PTE_V;
        } else if (*entry & PTE_LEAF) return 0;
        table = (uint64_t *)(((*entry) >> 10) << 12);
    }
    return &table[(address >> 12) & 511];
}
static uint64_t table_entry(uintptr_t table) { return ((table >> 12) << 10) | PTE_V; }
static uintptr_t entry_address(uint64_t entry) { return (entry >> 10) << 12; }
static int evict_one(void);

static uintptr_t table_alloc(void) {
    uintptr_t page = page_alloc();
    if (page == 0 && evict_one() == 0) page = page_alloc();
    return page;
}

static uint64_t *vm_walk(uintptr_t root, uintptr_t address, int allocate) {
    if (root == 0 || address >= USER_LIMIT) return 0;
    uint64_t *table = (uint64_t *)root;
    for (int level = 2; level > 0; --level) {
        uint64_t *entry = &table[(address >> (12 + 9 * level)) & 511];
        if ((*entry & PTE_V) == 0) {
            if (!allocate) return 0;
            const uintptr_t child = table_alloc();
            if (child == 0) return 0;
            *entry = table_entry(child);
        } else if (*entry & PTE_LEAF) return 0;
        table = (uint64_t *)entry_address(*entry);
    }
    return &table[(address >> 12) & 511];
}

static int vm_map(uintptr_t root, uintptr_t virtual, uintptr_t physical, uint64_t permissions) {
    if (((virtual | physical) & (PAGE_SIZE - 1)) != 0) return -1;
    uint64_t *entry = vm_walk(root, virtual, 1);
    if (entry == 0 || (*entry & PTE_V)) return -1;
    *entry = ((physical >> 12) << 10) | permissions | PTE_V | PTE_A | PTE_D;
    return 0;
}

static VmSpace *find_space(uintptr_t root) {
    if (root == 0) return 0;
    for (size_t i = 0; i < PROCESS_LIMIT + 1; ++i) if (spaces[i].root == root) return &spaces[i];
    return 0;
}

static uintptr_t page_address(size_t index) {
    if (index < FIXED_PAGES - 1) return USER_ENTRY + index * PAGE_SIZE;
    if (index == FIXED_PAGES - 1) return USER_STACK;
    if (index < HEAP_FIRST_PAGE) {
        const size_t relative = index - STACK_FIRST_PAGE;
        const size_t slot = relative / 8;
        const size_t page = relative % 8;
        return USER_THREAD_STACK_BASE + slot * USER_THREAD_STACK_STRIDE + PAGE_SIZE + page * PAGE_SIZE;
    }
    return USER_HEAP_BASE + (index - HEAP_FIRST_PAGE) * PAGE_SIZE;
}

static int page_index(const VmSpace *space, uintptr_t address) {
    if (space == 0) return -1;
    const uintptr_t image_end = space->program == PROGRAM_ELF ? USER_ELF_IMAGE_END : USER_DATA + PAGE_SIZE;
    if (address >= USER_ENTRY && address < image_end) {
        const int index = (int)((address - USER_ENTRY) / PAGE_SIZE);
        if (space->program == PROGRAM_ELF && !space->elf_permissions[index]) return -1;
        return index;
    }
    if (address >= USER_STACK && address < USER_STACK_TOP) return FIXED_PAGES - 1;
    if (address >= USER_THREAD_STACK_BASE) {
        const uintptr_t relative = address - USER_THREAD_STACK_BASE;
        const size_t slot = relative / USER_THREAD_STACK_STRIDE;
        const uintptr_t within = relative % USER_THREAD_STACK_STRIDE;
        if (slot < THREAD_EXTRA_STACK_SLOTS && within >= PAGE_SIZE &&
            within < USER_THREAD_STACK_STRIDE && (space->stack_slots & (1U << slot)))
            return (int)(STACK_FIRST_PAGE + slot * 8 + (within - PAGE_SIZE) / PAGE_SIZE);
    }
    /* Hardware mappings expose the rounded last page, as with a conventional brk. */
    const uintptr_t heap_top = (space->heap_end + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
    if (address >= USER_HEAP_BASE && address < heap_top) {
        return (int)(HEAP_FIRST_PAGE + (address - USER_HEAP_BASE) / PAGE_SIZE);
    }
    return -1;
}

static uint64_t permissions(const VmSpace *space, size_t index) {
    if (space->program == PROGRAM_ELF && index < ELF_IMAGE_PAGES)
        return space->elf_permissions[index];
    return PTE_U | PTE_R | (index < USER_CODE_SIZE / PAGE_SIZE ? PTE_X : PTE_W);
}

static int running_remotely(uintptr_t root) {
    int running = 0;
    proc_lock_acquire();
    for (int i = 0; i < THREAD_LIMIT; ++i) {
        const Thread *thread = thread_slot(i);
        if (thread->state == THREAD_RUNNING && thread->last_hart != hart_id() &&
            thread->process->page_table == root) {
            running = 1;
            break;
        }
    }
    proc_lock_release();
    return running;
}

typedef struct {
    VmPage *page;
    uint64_t *entry;
    uint64_t saved;
    unsigned int slot;
    int dirty;
} EvictionMapping;

/* Fork shares a frame only at the same page index in each address space. */
static size_t collect_eviction_mappings(uintptr_t physical, size_t index, EvictionMapping *mappings) {
    size_t count = 0;
    for (size_t s = 0; s < PROCESS_LIMIT + 1; ++s) {
        VmSpace *space = &spaces[s];
        VmPage *page = &space->pages[index];
        if (!space->root || page->physical != physical) continue;
        if (page->pins || space == fork_source || running_remotely(space->root)) return 0;
        uint64_t *entry = vm_walk(space->root, page_address(index), 0);
        if (!entry || !(*entry & PTE_V) || entry_address(*entry) != physical)
            vm_panic("Resident metadata/PTE mismatch");
        const uint64_t saved = *entry;
        mappings[count++] = (EvictionMapping){
            .page = page, .entry = entry, .saved = saved, .slot = page->slot,
            .dirty = page->dirty || (saved & PTE_D),
        };
    }
    if (count != *frame_ref(physical)) vm_panic("Resident frame reference mismatch");
    return count;
}

static void release_new_eviction_slots(const EvictionMapping *mappings, size_t count) {
    for (size_t i = 0; i < count; ++i)
        if (mappings[i].slot && mappings[i].slot != mappings[i].page->slot)
            swap_free(mappings[i].slot);
}

static int evict_frame(uintptr_t physical, EvictionMapping *mappings, size_t count) {
    int needs_io = 0;
    for (size_t i = 0; i < count; ++i) {
        EvictionMapping *mapping = &mappings[i];
        if (!mapping->dirty) continue;
        needs_io = 1;
        if (!mapping->slot) mapping->slot = swap_alloc();
        if (!mapping->slot) {
            release_new_eviction_slots(mappings, count);
            return ERR_NO_MEMORY;
        }
    }

    /* Keep the VM gate across I/O. Faults on revoked mappings wait until
       the entire operation commits or rolls back, including on other harts. */
    if (needs_io) {
        const int error = thread_cancel_defer_enter();
        if (error < 0) {
            release_new_eviction_slots(mappings, count);
            return error;
        }
    }
    for (size_t i = 0; i < count; ++i) *mappings[i].entry = 0;
    flush();

    int result = 0;
    for (size_t i = 0; i < count; ++i) {
        if (mappings[i].dirty && swap_write(mappings[i].slot, physical) < 0) {
            ++stats.io_errors;
            result = ERR_IO;
            break;
        }
    }
    if (result < 0) {
        if (count > 1) ++stats.shared_rollbacks;
        /* A prior slot may be partially overwritten. The restored RAM
           mapping remains dirty and authoritative until a full write. */
        for (size_t i = 0; i < count; ++i) *mappings[i].entry = mappings[i].saved;
        flush();
        release_new_eviction_slots(mappings, count);
    } else {
        if (count > 1) ++stats.shared_evictions;
        for (size_t i = 0; i < count; ++i) {
            const EvictionMapping *mapping = &mappings[i];
            if (mapping->dirty) ++stats.outs;
            else ++stats.drops;
            mapping->page->slot = mapping->slot;
            mapping->page->physical = 0;
            mapping->page->dirty = 0;
            release_frame(physical);
        }
    }
    if (needs_io && thread_cancel_defer_leave() < 0) vm_panic("Cancel defer imbalance after swap-out");
    return result;
}

/* FIFO among eligible frames. Shared mappings have the same arrival. */
static int evict_one(void) {
    if (thread_runtime_nonblocking()) return ERR_BUSY;
    uint64_t after = 0;
    int error = ERR_NO_MEMORY;
    for (;;) {
        VmPage *victim = 0;
        size_t selected = 0;
        for (size_t s = 0; s < PROCESS_LIMIT + 1; ++s) {
            if (spaces[s].root == 0 || &spaces[s] == fork_source || running_remotely(spaces[s].root)) continue;
            for (size_t i = 0; i < SPACE_PAGES; ++i) {
                VmPage *page = &spaces[s].pages[i];
                if (page->physical && !page->pins && page->arrival > after &&
                    (victim == 0 || page->arrival < victim->arrival)) {
                    victim = page;
                    selected = i;
                }
            }
        }
        if (victim == 0) return error;
        after = victim->arrival;
        const uintptr_t physical = victim->physical;
        EvictionMapping mappings[PROCESS_LIMIT + 1];
        const size_t count = collect_eviction_mappings(physical, selected, mappings);
        if (!count) continue;
        const int result = evict_frame(physical, mappings, count);
        if (result == ERR_IO) error = ERR_IO;
        else if (result != ERR_NO_MEMORY) return result;
    }
}

static int obtain_frame(uintptr_t *result) {
    if (resident >= frame_limit) {
        const int error = evict_one();
        if (error < 0) return error;
    }
    *result = page_alloc();
    if (*result != 0) return 0;
    const int error = evict_one();
    if (error < 0) return error;
    *result = page_alloc();
    return *result == 0 ? ERR_NO_MEMORY : 0;
}

static void image_for(long program, const unsigned char **start, size_t *length) {
    if (program == PROGRAM_ELF) { *start = 0; *length = 0; return; }
    *start = program == 0 ? __user_image_start :
        program == PROGRAM_FAN ? __fan_image_start :
        program == PROGRAM_WORKSTATE ? __workstate_image_start : __app_image_start;
    const unsigned char *end = program == 0 ? __user_image_end :
        program == PROGRAM_FAN ? __fan_image_end :
        program == PROGRAM_WORKSTATE ? __workstate_image_end : __app_image_end;
    *length = (uintptr_t)end - (uintptr_t)*start;
}

static int resolve_cow(VmPage *page, uint64_t *entry, uintptr_t *physical) {
    const uintptr_t source = page->physical;
    const unsigned int refs = *frame_ref(source);
    if (!refs) vm_panic("COW source has no references");
    uintptr_t target = source;
    if (refs > 1) {
        ++page->pins;
        const int error = obtain_frame(&target);
        --page->pins;
        if (error < 0) return error;
        for (size_t i = 0; i < PAGE_SIZE; ++i)
            ((unsigned char *)target)[i] = ((const unsigned char *)source)[i];
        retain_frame(target);
        page->physical = target;
        page->arrival = ++next_arrival;
    }
    page->dirty = 1;
    const uint64_t flags = (*entry & PTE_FLAGS & ~PTE_COW) | PTE_W | PTE_A | PTE_D;
    *entry = ((target >> 12) << 10) | flags;
    flush();
    if (target != source) {
        release_frame(source);
        ++stats.cow_copies;
    } else ++stats.cow_reuses;
    *physical = target;
    return 0;
}

typedef enum { PAGE_READ, PAGE_STORE, PAGE_COPYOUT, PAGE_INITIALIZE } PageAccess;

static int resident_page(VmSpace *space, size_t index, PageAccess access, uintptr_t *physical) {
    VmPage *page = &space->pages[index];
    uint64_t *entry = vm_walk(space->root, page_address(index), 1);
    if (entry == 0) return ERR_NO_MEMORY;
    const uint64_t old_entry = *entry;
    const int write = access != PAGE_READ;
    if (write && page->physical) {
        if (old_entry & PTE_COW) {
            if (!(permissions(space, index) & PTE_W)) return ERR_ADDRESS;
            if (access == PAGE_STORE) ++stats.cow_faults;
            if (access == PAGE_COPYOUT) ++stats.cow_copyouts;
            return resolve_cow(page, entry, physical);
        }
        /* The ELF loader can initialize read-only leaves of its private image. */
        if (*frame_ref(page->physical) != 1) return ERR_ADDRESS;
    }
    if (page->physical == 0) {
        uintptr_t frame;
        const int error = obtain_frame(&frame);
        if (error < 0) return error;
        if (page->slot != 0) {
            if (swap_read(page->slot, frame) < 0) {
                page_free(frame);
                ++stats.io_errors;
                return ERR_IO;
            }
            ++stats.ins;
        } else if (index < FIXED_PAGES - 1) {
            const unsigned char *image;
            size_t size;
            image_for(space->program, &image, &size);
            const size_t offset = index * PAGE_SIZE;
            size_t amount = offset < size ? size - offset : 0;
            if (amount > PAGE_SIZE) amount = PAGE_SIZE;
            for (size_t i = 0; i < amount; ++i) ((unsigned char *)frame)[i] = image[offset + i];
            ++stats.images;
        } else ++stats.zeroes;
        page->physical = frame;
        page->arrival = ++next_arrival;
        page->dirty = 0;
        retain_frame(frame);
        *entry = ((frame >> 12) << 10) | permissions(space, index) | PTE_V | PTE_A;
    }
    if (write) { page->dirty = 1; *entry |= PTE_D; }
    *entry |= PTE_A;
    *physical = page->physical;
    if (*entry != old_entry) flush();
    return 0;
}

static int vm_handle_fault_impl(uintptr_t root, uintptr_t address, unsigned long cause, uintptr_t pc) {
    ++stats.faults;
    VmSpace *space = find_space(root);
    const int index = page_index(space, address);
    const uint64_t needed = cause == 12 ? PTE_X : cause == 13 ? PTE_R : PTE_W;
    if (index < 0 || (permissions(space, (size_t)index) & needed) != needed) {
        ++stats.invalid;
        return ERR_ADDRESS;
    }
    ++space->faults;
    /* Keep both possible instruction fragments while installing its missing operand.
       Otherwise a full swap disk can cause code/data faults to evict each other forever. */
    const int instruction = page_index(space, pc);
    const int fragment = pc <= UINTPTR_MAX - 3 ? page_index(space, pc + 3) : -1;
    VmPage *first = instruction >= 0 && (permissions(space, (size_t)instruction) & PTE_X)
        ? &space->pages[instruction] : 0;
    VmPage *second = fragment >= 0 && fragment != instruction && (permissions(space, (size_t)fragment) & PTE_X)
        ? &space->pages[fragment] : 0;
    if (first != 0) ++first->pins;
    if (second != 0) ++second->pins;
    uintptr_t physical;
    const int error = resident_page(space, (size_t)index, cause == 15 ? PAGE_STORE : PAGE_READ, &physical);
    if (first != 0) --first->pins;
    if (second != 0) --second->pins;
    return error;
}

void vm_map_mmio(uintptr_t base) {
    if (base == 0 || base == UART_BASE) return;
    for (size_t i = 0; i < mmio_count; ++i) if (mmio[i] == base) return;
    if (mmio_count == sizeof(mmio) / sizeof(mmio[0])) vm_panic("Too many VirtIO MMIO pages");
    mmio[mmio_count++] = base;
}

void vm_enable(uintptr_t root) {
    const unsigned id = hart_id();
    if (id < HART_LIMIT) __atomic_store_n(&hart_active_root[id], root, __ATOMIC_SEQ_CST);
    const uint64_t satp = (8UL << 60) | (root >> 12);
    __asm__ volatile("csrw satp, %0\nsfence.vma zero, zero\nfence.i" : : "r"(satp) : "memory");
}
void vm_use_kernel(void) { vm_enable(kernel_root); }

int vm_unmap_kernel_guard(uintptr_t address) {
    if (kernel_root == 0 || (address & (PAGE_SIZE - 1)) != 0 ||
        address < KERNEL_BASE || address >= RAM_END ||
        kernel_guard_count == sizeof(kernel_guard_pages) / sizeof(kernel_guard_pages[0]))
        return ERR_INVALID;
    for (size_t i = 0; i < kernel_guard_count; ++i)
        if (kernel_guard_pages[i] == address) return ERR_INVALID;
    const int enter_error = vm_scope_enter();
    if (enter_error < 0) return enter_error;
    uint64_t *entry = vm_walk(kernel_root, address, 0);
    if (entry == 0 || !(*entry & PTE_V) || !(*entry & PTE_LEAF) ||
        entry_address(*entry) != address) {
        (void)vm_scope_leave();
        return ERR_INVALID;
    }
    *entry = 0;
    kernel_guard_pages[kernel_guard_count++] = address;
    flush(); /* Kernel branches are shared directly by every process root. */
    return vm_scope_leave();
}

int vm_is_kernel_guard(uintptr_t address) {
    const uintptr_t page = address & ~(PAGE_SIZE - 1);
    for (size_t i = 0; i < kernel_guard_count; ++i)
        if (kernel_guard_pages[i] == page) return 1;
    return 0;
}

void vm_init(const void *fdt) {
    for (size_t i = 0; i < PROCESS_LIMIT + 1; ++i) spinlock_init(&spaces[i].lock, "vm_space");
    for (long program = 0; program <= PROGRAM_WORKSTATE; ++program) {
        const unsigned char *image;
        size_t size;
        image_for(program, &image, &size);
        if (size > USER_CODE_SIZE + PAGE_SIZE) vm_panic("Embedded image too large");
    }
    page_init(fdt);
    kernel_root = page_alloc();
    if (kernel_root == 0) vm_panic("Cannot allocate kernel root");
    for (uintptr_t address = KERNEL_BASE; address < RAM_END; address += PAGE_SIZE) {
        uint64_t flags = PTE_R | PTE_W;
        if (address < (uintptr_t)__text_end) flags = PTE_R | PTE_X;
        else if (address < (uintptr_t)__rodata_end) flags = PTE_R;
        if (vm_map(kernel_root, address, address, flags) < 0) vm_panic("Cannot map kernel RAM");
    }
    if (vm_map(kernel_root, UART_BASE, UART_BASE, PTE_R | PTE_W) < 0) vm_panic("Cannot map UART");
    for (size_t i = 0; i < mmio_count; ++i) {
        if (vm_map(kernel_root, mmio[i], mmio[i], PTE_R | PTE_W) < 0) vm_panic("Cannot map VirtIO MMIO");
    }
    vm_use_kernel();
    swap_init();
    console_puts("[vm] Sv39 L2 -> L1 -> L0; demand paging; global FIFO; user frame budget=");
    console_number((long)frame_limit);
    console_puts("\n[vm] User code RX; data/stack/heap RW; kernel/RAM/MMIO supervisor-only\n");
    page_print_stats();
}

static void release_page(VmSpace *space, size_t index) {
    VmPage *page = &space->pages[index];
    if (page->pins) vm_panic("Release of pinned page");
    if (page->physical) {
        uint64_t *entry = vm_walk(space->root, page_address(index), 0);
        if (entry == 0) vm_panic("Missing resident PTE");
        *entry = 0;
        flush_space(space->root);
        release_frame(page->physical);
    }
    if (page->slot) swap_free(page->slot);
    *page = (VmPage){0};
}

/* User frames were released through metadata; shared kernel branches stay alive. */
static void free_table(uintptr_t address, uintptr_t shared, int level) {
    const uint64_t *table = (const uint64_t *)address;
    const uint64_t *template = (const uint64_t *)shared;
    for (size_t i = 0; i < 512; ++i) {
        const uint64_t entry = table[i], common = template != 0 ? template[i] : 0;
        if (!(entry & PTE_V) || entry == common || (entry & PTE_LEAF)) continue;
        if (level == 0) vm_panic("Non-leaf at L0");
        const uintptr_t child = (common & PTE_V) && !(common & PTE_LEAF) ? entry_address(common) : 0;
        free_table(entry_address(entry), child, level - 1);
    }
    page_free(address);
}

static void vm_destroy_impl(uintptr_t root) {
    if (root == 0) return;
    uintptr_t satp;
    __asm__ volatile("csrr %0, satp" : "=r"(satp));
    if (root == kernel_root || (((satp & ((1UL << 44) - 1)) << 12) == root)) vm_panic("Destroy active root");
    VmSpace *space = find_space(root);
    if (space == 0) vm_panic("Unknown address space");
    for (size_t i = 0; i < SPACE_PAGES; ++i) release_page(space, i);
    free_table(root, kernel_root, 2);
    space->root = 0;
}

static uintptr_t vm_create_impl(long program) {
    VmSpace *space = 0;
    for (size_t i = 0; i < PROCESS_LIMIT + 1; ++i) if (spaces[i].root == 0) { space = &spaces[i]; break; }
    if (space == 0) return 0;
    unsigned char *bytes = (unsigned char *)space;
    for (size_t i = 0; i < sizeof(*space); ++i) bytes[i] = 0;
    spinlock_init(&space->lock, "vm_space");
    const uintptr_t root = table_alloc();
    if (root == 0) return 0;
    space->root = root;
    space->program = program;
    space->heap_end = USER_HEAP_BASE;
    uint64_t *table = (uint64_t *)root;
    const uint64_t *common = (const uint64_t *)kernel_root;
    for (size_t i = 0; i < 512; ++i) table[i] = common[i];
    table[0] = 0;
    const uintptr_t low = table_alloc();
    if (low == 0) { vm_destroy_impl(root); return 0; }
    const uint64_t *shared_low = (const uint64_t *)entry_address(common[0]);
    for (size_t i = 0; i < 512; ++i) ((uint64_t *)low)[i] = shared_low[i];
    table[0] = table_entry(low);
    return root;
}

static int vm_clone_impl(VmSpace *to, VmSpace *from) {
    to->heap_end = from->heap_end;
    for (size_t i = 0; i < ELF_IMAGE_PAGES; ++i)
        to->elf_permissions[i] = from->elf_permissions[i];
    to->stack_slots = from->stack_slots;
    for (size_t i = 0; i < SPACE_PAGES; ++i) {
        const VmPage *page = &from->pages[i];
        if (page->physical) {
            if (!vm_walk(to->root, page_address(i), 1)) return ERR_NO_MEMORY;
        } else if (page->slot) {
            const unsigned int slot = swap_alloc();
            if (slot == 0) return ERR_NO_MEMORY;
            if (swap_read(page->slot, (uintptr_t)clone_buffer) < 0 ||
                swap_write(slot, (uintptr_t)clone_buffer) < 0) {
                swap_free(slot);
                ++stats.io_errors;
                return ERR_IO;
            }
            to->pages[i].slot = slot;
            ++stats.copies;
        }
    }
    if (thread_current()->kill_pending) return ERR_INTERRUPTED;

    /* All operations that can fail or block precede the PTE commit. */
    int downgraded = 0;
    for (size_t i = 0; i < SPACE_PAGES; ++i) {
        const VmPage *page = &from->pages[i];
        if (!page->physical) continue;
        const uintptr_t address = page_address(i);
        uint64_t *source = vm_walk(from->root, address, 0);
        uint64_t *destination = vm_walk(to->root, address, 0);
        if (!source || !(*source & PTE_V) || entry_address(*source) != page->physical ||
            !destination || *destination || !*frame_ref(page->physical))
            vm_panic("Invalid resident fork mapping");
        const uint64_t saved = *source;
        uint64_t shared = saved;
        if (permissions(from, i) & PTE_W) shared = (saved & ~PTE_W) | PTE_COW;
        if (shared != saved) {
            *source = shared;
            downgraded = 1;
        }
        retain_frame(page->physical);
        ++stats.fork_shared;
        to->pages[i] = (VmPage){
            .physical = page->physical,
            .arrival = page->arrival,
            /* The child has no slot backing any data inherited from swap. */
            .dirty = page->dirty || (saved & PTE_D) || page->slot,
        };
        *destination = shared;
    }
    if (downgraded) flush();
    return 0;
}

/* Install only validated ELF pages; private bytes are marked dirty so eviction
   preserves them in swap even if the original file is changed or removed. */
static int vm_elf_allow_impl(uintptr_t root, uintptr_t address, size_t length, unsigned flags) {
    VmSpace *space = find_space(root);
    if (!space || space->program != PROGRAM_ELF || !length || address < USER_ENTRY ||
        address >= USER_ELF_IMAGE_END || length > USER_ELF_IMAGE_END - address) return ERR_ADDRESS;
    size_t first = (address - USER_ENTRY) / PAGE_SIZE;
    size_t last = (address + length - 1 - USER_ENTRY) / PAGE_SIZE;
    unsigned flags_pte = PTE_U | PTE_R;
    if (flags & VM_ELF_WRITE) flags_pte |= PTE_W;
    if (flags & VM_ELF_EXEC) flags_pte |= PTE_X;
    for (size_t i = first; i <= last; ++i)
        if (space->elf_permissions[i]) return ERR_INVALID;
    for (size_t i = first; i <= last; ++i)
        space->elf_permissions[i] = (unsigned char)flags_pte;
    return 0;
}

static int vm_elf_write_impl(uintptr_t root, uintptr_t address, const void *buffer, size_t length) {
    VmSpace *space = find_space(root);
    if (!space || space->program != PROGRAM_ELF) return ERR_ADDRESS;
    size_t copied = 0;
    while (copied < length) {
        int index = page_index(space, address + copied);
        if (index < 0 || (size_t)index >= FIXED_PAGES - 1) return ERR_ADDRESS;
        uintptr_t physical;
        int result = resident_page(space, (size_t)index, PAGE_INITIALIZE, &physical);
        if (result < 0) return result;
        size_t offset = (address + copied) & (PAGE_SIZE - 1);
        size_t amount = PAGE_SIZE - offset;
        if (amount > length - copied) amount = length - copied;
        for (size_t i = 0; i < amount; ++i)
            ((unsigned char *)physical)[offset + i] = ((const unsigned char *)buffer)[copied + i];
        copied += amount;
    }
    return 0;
}

static long vm_sbrk_impl(uintptr_t root, long increment) {
    VmSpace *space = find_space(root);
    if (space == 0) return ERR_ADDRESS;
    const uintptr_t old = space->heap_end;
    uintptr_t next;
    if (increment >= 0) {
        if ((uintptr_t)increment > USER_HEAP_BASE + USER_HEAP_PAGES * PAGE_SIZE - old) return ERR_NO_MEMORY;
        next = old + (uintptr_t)increment;
    } else {
        const uintptr_t amount = 0UL - (uintptr_t)increment;
        if (amount > old - USER_HEAP_BASE) return ERR_INVALID;
        next = old - amount;
    }
    if (next < old) {
        for (uintptr_t at = (next + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1); at < old; at += PAGE_SIZE) {
            release_page(space, HEAP_FIRST_PAGE + (at - USER_HEAP_BASE) / PAGE_SIZE);
        }
    }
    space->heap_end = next;
    return (long)old;
}

static int accessible_space(const VmSpace *space, uintptr_t address, size_t length, uint64_t permission) {
    if (length == 0) return 1;
    if (length - 1 > UINTPTR_MAX - address) return 0;
    if (space == 0) return 0;
    const uintptr_t last = address + length - 1;
    for (;;) {
        const int index = page_index(space, address);
        if (index < 0 || (permissions(space, (size_t)index) & permission) != permission) return 0;
        if ((address >> 12) == (last >> 12)) return 1;
        address = (address & ~(PAGE_SIZE - 1)) + PAGE_SIZE;
    }
}

static int accessible(uintptr_t root, uintptr_t address, size_t length, uint64_t permission) {
    return accessible_space(find_space(root), address, length, permission);
}
static int user_readable_impl(uintptr_t root, uintptr_t address, size_t length) { return accessible(root, address, length, PTE_R); }
static int user_writable_impl(uintptr_t root, uintptr_t address, size_t length) { return accessible(root, address, length, PTE_R | PTE_W); }

static int copy_user(uintptr_t root, uintptr_t user, void *buffer, size_t length, int write) {
    if (!accessible(root, user, length, write ? PTE_R | PTE_W : PTE_R)) return ERR_ADDRESS;
    VmSpace *space = find_space(root);
    size_t copied = 0;
    while (copied < length) {
        const int index = page_index(space, user + copied);
        if (!space->pages[index].physical) ++stats.soft_loads;
        uintptr_t physical;
        const int error = resident_page(space, (size_t)index, write ? PAGE_COPYOUT : PAGE_READ, &physical);
        if (error < 0) return error;
        const size_t offset = (user + copied) & (PAGE_SIZE - 1);
        size_t amount = PAGE_SIZE - offset;
        if (amount > length - copied) amount = length - copied;
        unsigned char *bytes = (unsigned char *)buffer;
        for (size_t i = 0; i < amount; ++i) {
            if (write) ((unsigned char *)physical)[offset + i] = bytes[copied + i];
            else bytes[copied + i] = ((unsigned char *)physical)[offset + i];
        }
        copied += amount;
    }
    return 0;
}
static int user_copy_from_impl(uintptr_t root, void *to, uintptr_t from, size_t length) { return copy_user(root, from, to, length, 0); }
static int user_copy_to_impl(uintptr_t root, uintptr_t to, const void *from, size_t length) { return copy_user(root, to, (void *)from, length, 1); }

static long vm_control_impl(long limit) {
    if (limit != 0) {
        if (limit < (long)VM_MIN_FRAMES || limit > (long)(RAM_END - RAM_BASE) / (long)PAGE_SIZE) return ERR_INVALID;
        while (resident > (size_t)limit) {
            const int error = evict_one();
            if (error < 0) return error;
        }
        frame_limit = (size_t)limit;
    }
    console_puts("VM FIFO: resident="); console_number((long)resident);
    console_puts(" limit="); console_number((long)frame_limit);
    console_puts(" swap_slots="); console_number(swap_used()); console_putc('/'); console_number(swap_total());
    console_puts("\nfaults="); console_number((long)stats.faults);
    console_puts(" kernel_loads="); console_number((long)stats.soft_loads);
    console_puts(" image="); console_number((long)stats.images);
    console_puts(" zero="); console_number((long)stats.zeroes);
    console_puts("\nswap_in="); console_number((long)stats.ins);
    console_puts(" swap_out="); console_number((long)stats.outs);
    console_puts(" clean_drop="); console_number((long)stats.drops);
    console_puts(" swap_fork_copies="); console_number((long)stats.copies);
    console_puts("\ninvalid_faults="); console_number((long)stats.invalid);
    console_puts(" io_errors="); console_number((long)stats.io_errors); console_putc('\n');
    size_t free_pages, pool_pages;
    page_get_stats(&free_pages, &pool_pages);
    console_puts("free_frames="); console_number((long)free_pages);
    console_puts(" shared_frames="); console_number((long)stats.shared_frames);
    console_puts(" fork_shared="); console_number((long)stats.fork_shared);
    console_puts(" cow_faults="); console_number((long)stats.cow_faults);
    console_puts(" cow_copyouts="); console_number((long)stats.cow_copyouts);
    console_puts(" cow_copies="); console_number((long)stats.cow_copies);
    console_puts(" cow_reuses="); console_number((long)stats.cow_reuses);
    console_puts(" shared_evictions="); console_number((long)stats.shared_evictions);
    console_puts(" shared_rollbacks="); console_number((long)stats.shared_rollbacks); console_putc('\n');
    return 0;
}

static void vm_print_space_impl(uintptr_t root) {
    VmSpace *space = find_space(root);
    if (space == 0) return;
    size_t in_ram = 0, on_disk = 0;
    for (size_t i = 0; i < SPACE_PAGES; ++i) {
        in_ram += space->pages[i].physical != 0;
        on_disk += !space->pages[i].physical && space->pages[i].slot != 0;
    }
    console_puts("VM resident="); console_number((long)in_ram);
    console_puts(" swapped="); console_number((long)on_disk);
    console_puts(" heap_bytes="); console_number((long)(space->heap_end - USER_HEAP_BASE));
    console_puts(" faults="); console_number((long)space->faults); console_putc('\n');
}

static void vm_get_usage_impl(uintptr_t root, VmUsage *usage) {
    *usage = (VmUsage){0};
    const VmSpace *space = find_space(root);
    if (space == 0) return;
    for (size_t i = 0; i < SPACE_PAGES; ++i) {
        usage->resident_pages += space->pages[i].physical != 0;
        usage->swapped_pages += !space->pages[i].physical && space->pages[i].slot != 0;
    }
    usage->heap_bytes = space->heap_end - USER_HEAP_BASE;
}

int vm_scope_enter(void) {
    const int error = kernel_gate_enter(&vm_gate);
    if (error < 0) return error;
    if (vm_global_depth++ == 0) {
        __atomic_store_n(&vm_global_exclusive, 1U, __ATOMIC_SEQ_CST);
        while (__atomic_load_n(&vm_fast_active, __ATOMIC_ACQUIRE) != 0) {}
    }
    return 0;
}

static int vm_scope_try_enter(void) {
    const int error = kernel_gate_try_enter(&vm_gate);
    if (error < 0) return error;
    if (vm_global_depth++ == 0) {
        __atomic_store_n(&vm_global_exclusive, 1U, __ATOMIC_SEQ_CST);
        while (__atomic_load_n(&vm_fast_active, __ATOMIC_ACQUIRE) != 0) {}
    }
    return 0;
}

int vm_scope_leave(void) {
    if (vm_global_depth == 0) vm_panic("VM global depth underflow");
    if (--vm_global_depth == 0) {
        __atomic_store_n(&vm_global_exclusive, 0U, __ATOMIC_RELEASE);
    }
    return kernel_gate_leave(&vm_gate);
}

static VmSpace *vm_fast_try_enter(uintptr_t root) {
    if (!root) return 0;
    if (__atomic_load_n(&vm_global_exclusive, __ATOMIC_ACQUIRE) != 0) return 0;
    __atomic_fetch_add(&vm_fast_active, 1U, __ATOMIC_ACQ_REL);
    if (__atomic_load_n(&vm_global_exclusive, __ATOMIC_ACQUIRE) != 0) {
        __atomic_fetch_sub(&vm_fast_active, 1U, __ATOMIC_RELEASE);
        return 0;
    }
    VmSpace *space = find_space(root);
    if (!space) {
        __atomic_fetch_sub(&vm_fast_active, 1U, __ATOMIC_RELEASE);
        return 0;
    }
    spinlock_acquire(&space->lock);
    if (space->root != root) {
        spinlock_release(&space->lock);
        __atomic_fetch_sub(&vm_fast_active, 1U, __ATOMIC_RELEASE);
        return 0;
    }
    return space;
}

static void vm_fast_leave(VmSpace *space) {
    spinlock_release(&space->lock);
    __atomic_fetch_sub(&vm_fast_active, 1U, __ATOMIC_RELEASE);
}

uintptr_t vm_create(long program) {
    if (vm_scope_enter() < 0) return 0;
    const uintptr_t root = vm_create_impl(program);
    const int error = vm_scope_leave();
    return error < 0 ? 0 : root;
}

int vm_destroy(uintptr_t root) {
    if (!root) return 0;
    int error = thread_cancel_defer_enter();
    if (error < 0) return error;
    error = vm_scope_enter();
    if (error < 0) {
        (void)thread_cancel_defer_leave();
        return error;
    }
    vm_destroy_impl(root);
    error = vm_scope_leave();
    const int defer_error = thread_cancel_defer_leave();
    return error < 0 ? error : defer_error;
}

int vm_try_destroy(uintptr_t root) {
    if (!root) return 0;
    const int error = vm_scope_try_enter();
    if (error < 0) return error;
    vm_destroy_impl(root);
    return vm_scope_leave();
}

int vm_handle_fault(uintptr_t root, uintptr_t address, unsigned long cause, uintptr_t pc) {
    VmSpace *space = vm_fast_try_enter(root);
    if (space) {
        const int index = page_index(space, address);
        const uint64_t needed = cause == 12 ? PTE_X : cause == 13 ? PTE_R : PTE_W;
        if (index < 0 || (permissions(space, (size_t)index) & needed) != needed) {
            __atomic_fetch_add(&stats.faults, 1, __ATOMIC_RELAXED);
            __atomic_fetch_add(&stats.invalid, 1, __ATOMIC_RELAXED);
            vm_fast_leave(space);
            return ERR_ADDRESS;
        }
        VmPage *page = &space->pages[index];
        if (page->physical == 0 && page->slot == 0) {
            size_t current_res = __atomic_load_n(&resident, __ATOMIC_RELAXED);
            int reserved = 0;
            while (current_res < frame_limit) {
                if (__atomic_compare_exchange_n(&resident, &current_res, current_res + 1, 0,
                                                __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
                    reserved = 1;
                    break;
                }
            }
            if (reserved) {
                uint64_t *entry = vm_walk_noevict(space->root, page_address((size_t)index));
                uintptr_t frame = entry ? page_alloc() : 0;
                if (entry && frame) {
                    if ((size_t)index < FIXED_PAGES - 1) {
                        const unsigned char *image;
                        size_t size;
                        image_for(space->program, &image, &size);
                        const size_t offset = (size_t)index * PAGE_SIZE;
                        size_t amount = offset < size ? size - offset : 0;
                        if (amount > PAGE_SIZE) amount = PAGE_SIZE;
                        for (size_t i = 0; i < amount; ++i)
                            ((unsigned char *)frame)[i] = image[offset + i];
                        __atomic_fetch_add(&stats.images, 1, __ATOMIC_RELAXED);
                    } else {
                        __atomic_fetch_add(&stats.zeroes, 1, __ATOMIC_RELAXED);
                    }
                    *frame_ref(frame) = 1;
                    page->physical = frame;
                    page->arrival = __atomic_fetch_add(&next_arrival, 1, __ATOMIC_RELAXED) + 1;
                    page->dirty = cause == 15 ? 1 : 0;
                    *entry = ((frame >> 12) << 10) | permissions(space, (size_t)index) |
                             PTE_V | PTE_A | (cause == 15 ? PTE_D : 0);
                    __asm__ volatile("fence rw, rw\nsfence.vma zero, zero" : : : "memory");
                    __atomic_fetch_add(&stats.faults, 1, __ATOMIC_RELAXED);
                    ++space->faults;
                    vm_fast_leave(space);
                    return 0;
                }
                if (frame) page_free(frame);
                __atomic_fetch_sub(&resident, 1, __ATOMIC_RELAXED);
            }
        }
        vm_fast_leave(space);
    }

    const int error = vm_scope_enter();
    if (error < 0) return error;
    const int result = vm_handle_fault_impl(root, address, cause, pc);
    const int leave_error = vm_scope_leave();
    return leave_error < 0 ? leave_error : result;
}

int vm_fork(uintptr_t source, uintptr_t *destination) {
    const int error = vm_scope_enter();
    if (error < 0) return error;
    VmSpace *from = find_space(source);
    int result = ERR_ADDRESS;
    if (from) {
        fork_source = from;
        const uintptr_t root = vm_create_impl(from->program);
        if (thread_current()->kill_pending) result = ERR_INTERRUPTED;
        else result = root ? vm_clone_impl(find_space(root), from) : ERR_NO_MEMORY;
        fork_source = 0;
        if (result < 0) vm_destroy_impl(root);
        else *destination = root;
    }
    if (vm_scope_leave() < 0) vm_panic("Fork VM scope imbalance");
    return result;
}

int vm_elf_allow(uintptr_t root, uintptr_t address, size_t length, unsigned flags) {
    const int error = vm_scope_enter();
    if (error < 0) return error;
    const int result = vm_elf_allow_impl(root, address, length, flags);
    const int leave_error = vm_scope_leave();
    return leave_error < 0 ? leave_error : result;
}

int vm_elf_write(uintptr_t root, uintptr_t address, const void *buffer, size_t length) {
    const int error = vm_scope_enter();
    if (error < 0) return error;
    const int result = vm_elf_write_impl(root, address, buffer, length);
    const int leave_error = vm_scope_leave();
    return leave_error < 0 ? leave_error : result;
}

static int vm_thread_stack_reserve_impl(uintptr_t root, int slot) {
    VmSpace *space = find_space(root);
    if (!space || slot < 0 || slot >= (int)THREAD_EXTRA_STACK_SLOTS) return ERR_INVALID;
    const unsigned int bit = 1U << slot;
    if (space->stack_slots & bit) return ERR_BUSY;
    space->stack_slots |= bit;
    return 0;
}

static int vm_thread_stack_prepare_impl(uintptr_t root, int slot) {
    VmSpace *space = find_space(root);
    if (!space || slot < 0 || slot >= (int)THREAD_EXTRA_STACK_SLOTS ||
        !(space->stack_slots & (1U << slot))) return ERR_INVALID;
    uintptr_t physical;
    return resident_page(space, STACK_FIRST_PAGE + (size_t)slot * 8 + 7, PAGE_INITIALIZE, &physical);
}

static int vm_thread_stack_release_impl(uintptr_t root, int slot) {
    VmSpace *space = find_space(root);
    if (!space || slot < 0 || slot >= (int)THREAD_EXTRA_STACK_SLOTS ||
        !(space->stack_slots & (1U << slot))) return ERR_INVALID;
    const size_t first = STACK_FIRST_PAGE + (size_t)slot * 8;
    for (size_t i = first; i < first + 8; ++i) release_page(space, i);
    space->stack_slots &= ~(1U << slot);
    return 0;
}

static int vm_user_executable_impl(uintptr_t root, uintptr_t address, size_t length) {
    return length && !(address & 1U) && accessible(root, address, length, PTE_X);
}

int vm_thread_stack_reserve(uintptr_t root, int slot) {
    int error = vm_scope_enter(); if (error < 0) return error;
    int result = vm_thread_stack_reserve_impl(root, slot);
    int leave = vm_scope_leave(); return leave < 0 ? leave : result;
}
int vm_thread_stack_prepare(uintptr_t root, int slot) {
    int error = vm_scope_enter(); if (error < 0) return error;
    int result = vm_thread_stack_prepare_impl(root, slot);
    int leave = vm_scope_leave(); return leave < 0 ? leave : result;
}
int vm_thread_stack_release(uintptr_t root, int slot) {
    int error = vm_scope_enter(); if (error < 0) return error;
    int result = vm_thread_stack_release_impl(root, slot);
    int leave = vm_scope_leave(); return leave < 0 ? leave : result;
}
int vm_user_executable(uintptr_t root, uintptr_t address, size_t length) {
    VmSpace *space = vm_fast_try_enter(root);
    if (space) {
        const int result = length && !(address & 1U) && accessible_space(space, address, length, PTE_X);
        vm_fast_leave(space);
        return result;
    }
    int error = vm_scope_enter(); if (error < 0) return error;
    int result = vm_user_executable_impl(root, address, length);
    int leave = vm_scope_leave(); return leave < 0 ? leave : result;
}

long vm_sbrk(uintptr_t root, long increment) {
    VmSpace *space = vm_fast_try_enter(root);
    if (space) {
        const uintptr_t old = space->heap_end;
        uintptr_t next;
        if (increment >= 0) {
            if ((uintptr_t)increment > USER_HEAP_BASE + USER_HEAP_PAGES * PAGE_SIZE - old) {
                vm_fast_leave(space);
                return ERR_NO_MEMORY;
            }
            next = old + (uintptr_t)increment;
            space->heap_end = next;
            vm_fast_leave(space);
            return (long)old;
        }
        const uintptr_t amount = 0UL - (uintptr_t)increment;
        if (amount > old - USER_HEAP_BASE) {
            vm_fast_leave(space);
            return ERR_INVALID;
        }
        next = old - amount;
        const uintptr_t start = (next + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
        int fast_ok = 1;
        for (uintptr_t at = start; at < old; at += PAGE_SIZE) {
            const size_t idx = HEAP_FIRST_PAGE + (at - USER_HEAP_BASE) / PAGE_SIZE;
            const VmPage *page = &space->pages[idx];
            if (page->slot != 0 || page->pins != 0 ||
                (page->physical != 0 && *frame_ref(page->physical) != 1)) {
                fast_ok = 0;
                break;
            }
        }
        if (fast_ok) {
            int need_flush = 0;
            for (uintptr_t at = start; at < old; at += PAGE_SIZE) {
                const size_t idx = HEAP_FIRST_PAGE + (at - USER_HEAP_BASE) / PAGE_SIZE;
                VmPage *page = &space->pages[idx];
                if (page->physical) {
                    uint64_t *entry = vm_walk(space->root, page_address(idx), 0);
                    if (entry == 0) vm_panic("Missing resident PTE");
                    *entry = 0;
                    need_flush = 1;
                }
            }
            if (need_flush) flush_space(space->root);
            for (uintptr_t at = start; at < old; at += PAGE_SIZE) {
                const size_t idx = HEAP_FIRST_PAGE + (at - USER_HEAP_BASE) / PAGE_SIZE;
                VmPage *page = &space->pages[idx];
                if (page->physical) {
                    const uintptr_t phys = page->physical;
                    *frame_ref(phys) = 0;
                    __atomic_fetch_sub(&resident, 1, __ATOMIC_RELAXED);
                    page_free(phys);
                    *page = (VmPage){0};
                }
            }
            space->heap_end = next;
            vm_fast_leave(space);
            return (long)old;
        }
        vm_fast_leave(space);
    }

    const int error = vm_scope_enter();
    if (error < 0) return error;
    const long result = vm_sbrk_impl(root, increment);
    const int leave_error = vm_scope_leave();
    return leave_error < 0 ? leave_error : result;
}

int user_readable(uintptr_t root, uintptr_t address, size_t length) {
    VmSpace *space = vm_fast_try_enter(root);
    if (space) {
        const int result = accessible_space(space, address, length, PTE_R);
        vm_fast_leave(space);
        return result;
    }
    if (vm_scope_enter() < 0) return 0;
    const int result = user_readable_impl(root, address, length);
    return vm_scope_leave() < 0 ? 0 : result;
}

int user_writable(uintptr_t root, uintptr_t address, size_t length) {
    VmSpace *space = vm_fast_try_enter(root);
    if (space) {
        const int result = accessible_space(space, address, length, PTE_R | PTE_W);
        vm_fast_leave(space);
        return result;
    }
    if (vm_scope_enter() < 0) return 0;
    const int result = user_writable_impl(root, address, length);
    return vm_scope_leave() < 0 ? 0 : result;
}

static int copy_user_fast(uintptr_t root, uintptr_t user, void *buffer, size_t length, int write, int *handled) {
    *handled = 0;
    VmSpace *space = vm_fast_try_enter(root);
    if (!space) return 0;
    if (!accessible_space(space, user, length, write ? PTE_R | PTE_W : PTE_R)) {
        vm_fast_leave(space);
        *handled = 1;
        return ERR_ADDRESS;
    }
    if (length == 0) {
        vm_fast_leave(space);
        *handled = 1;
        return 0;
    }
    /* Verify all touched pages are already resident and non-COW before copying. */
    size_t checked = 0;
    while (checked < length) {
        const int index = page_index(space, user + checked);
        const VmPage *page = &space->pages[index];
        if (!page->physical) {
            vm_fast_leave(space);
            return 0;
        }
        if (write) {
            uint64_t *entry = vm_walk(space->root, page_address((size_t)index), 0);
            if (!entry || !(*entry & PTE_V) || (*entry & PTE_COW) || *frame_ref(page->physical) != 1) {
                vm_fast_leave(space);
                return 0;
            }
        }
        const size_t offset = (user + checked) & (PAGE_SIZE - 1);
        size_t amount = PAGE_SIZE - offset;
        if (amount > length - checked) amount = length - checked;
        checked += amount;
    }
    size_t copied = 0;
    int need_flush = 0;
    unsigned char *bytes = (unsigned char *)buffer;
    while (copied < length) {
        const int index = page_index(space, user + copied);
        VmPage *page = &space->pages[index];
        const uintptr_t physical = page->physical;
        const size_t offset = (user + copied) & (PAGE_SIZE - 1);
        size_t amount = PAGE_SIZE - offset;
        if (amount > length - copied) amount = length - copied;
        for (size_t i = 0; i < amount; ++i) {
            if (write) ((unsigned char *)physical)[offset + i] = bytes[copied + i];
            else bytes[copied + i] = ((unsigned char *)physical)[offset + i];
        }
        if (write) {
            page->dirty = 1;
            uint64_t *entry = vm_walk(space->root, page_address((size_t)index), 0);
            if (entry && !(*entry & PTE_D)) {
                *entry |= PTE_D | PTE_A;
                need_flush = 1;
            }
        }
        copied += amount;
    }
    if (need_flush) flush_space(space->root);
    vm_fast_leave(space);
    *handled = 1;
    return 0;
}

int user_copy_from(uintptr_t root, void *to, uintptr_t from, size_t length) {
    int handled = 0;
    const int fast = copy_user_fast(root, from, to, length, 0, &handled);
    if (handled) return fast;
    const int error = vm_scope_enter();
    if (error < 0) return error;
    const int result = user_copy_from_impl(root, to, from, length);
    const int leave_error = vm_scope_leave();
    return leave_error < 0 ? leave_error : result;
}

int user_copy_to(uintptr_t root, uintptr_t to, const void *from, size_t length) {
    int handled = 0;
    const int fast = copy_user_fast(root, to, (void *)from, length, 1, &handled);
    if (handled) return fast;
    const int error = vm_scope_enter();
    if (error < 0) return error;
    const int result = user_copy_to_impl(root, to, from, length);
    const int leave_error = vm_scope_leave();
    return leave_error < 0 ? leave_error : result;
}

int user_read_byte(uintptr_t root, uintptr_t address, unsigned char *result) {
    return user_copy_from(root, result, address, 1);
}

int user_write_long(uintptr_t root, uintptr_t address, long value) {
    return user_copy_to(root, address, &value, sizeof(value));
}

int user_write_byte(uintptr_t root, uintptr_t address, unsigned char value) {
    return user_copy_to(root, address, &value, 1);
}

long vm_control(long limit) {
    const int error = vm_scope_enter();
    if (error < 0) return error;
    const long result = vm_control_impl(limit);
    const int leave_error = vm_scope_leave();
    return leave_error < 0 ? leave_error : result;
}

void vm_print_space(uintptr_t root) {
    if (vm_scope_enter() < 0) return;
    vm_print_space_impl(root);
    (void)vm_scope_leave();
}

int vm_get_usage(uintptr_t root, VmUsage *usage) {
    if (!usage) return ERR_INVALID;
    const int error = vm_scope_enter();
    if (error < 0) return error;
    vm_get_usage_impl(root, usage);
    return vm_scope_leave();
}
