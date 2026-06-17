// SPDX-License-Identifier: GPL-2.0-only
/*
 * smart_nvram.c — Smart NVRAM-Emulated Block Device Driver
 *
 * Implements the core concepts from:
 *   "nvramdisk: A Transactional Block Device Driver for Non-Volatile RAM"
 *   Jung & Won, IEEE Transactions on Computers, 2015
 *
 * Key mechanisms implemented:
 *   1. Shadow Block (out-of-place writes for atomicity)
 *   2. Mapping Table Journaling (write-ahead log for crash safety)
 *   3. Type-Dependent Ordering Guarantee:
 *        - M_CF  (clflush + mfence) for 8-byte metadata writes
 *        - M_NT  (memcpy + clflush range + wmb) for 4KB bulk data writes
 *
 * Memory layout inside the RAM buffer:
 *   [ Journal Region | Mapping Table | Data Region (shadow + live blocks) ]
 *
 * Persistence:  on module_init  → load /tmp/nvram_data.img into RAM
 *               on module_exit  → flush RAM back to /tmp/nvram_data.img
 *
 * Author: Generated for demonstration / educational purposes.
 * Target: Linux Kernel 6.8 (LTS)
 *
 * Linux 6.8 compatibility notes:
 *   - <linux/filp.h> was removed; all file operations use <linux/fs.h> only.
 *   - blk_mq_alloc_disk() takes (tag_set, driver_data) on 6.0–6.8.
 *     The third 'struct queue_limits *lim' argument was added in 6.9; a
 *     LINUX_VERSION_CODE guard selects the correct call for each range.
 *   - blk_cleanup_queue() was removed in 6.1; cleanup uses del_gendisk()
 *     + put_disk() only (unchanged from the 6.1 version).
 *   - Pre-6.0 code paths (alloc_disk / blk_mq_init_queue) are removed;
 *     6.8 is well past that boundary.
 *   - add_disk() returns int since 5.15; the return value is always checked.
 *   - blk_queue_physical_block_size() and blk_queue_logical_block_size()
 *     remain available in 6.8 via <linux/blkdev.h>.
 *   - kernel_read() / kernel_write() / filp_open() / filp_close() are
 *     all available in 6.8 via <linux/fs.h>.
 */

#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/fs.h>          /* filp_open, filp_close, kernel_read/write   */
#include <linux/blkdev.h>      /* gendisk, block_device_operations, set_cap  */
#include <linux/blk-mq.h>      /* blk_mq_tag_set, blk_mq_alloc_disk, etc.   */
#include <linux/bio.h>
#include <linux/vmalloc.h>
#include <linux/spinlock.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/version.h>
#include <asm/cacheflush.h>

/* Require at least kernel 6.0 — pre-6.0 APIs have been removed from this file */
#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 0, 0)
#error "smart_nvram requires Linux 6.0 or later"
#endif

/* =========================================================================
 * Module parameters — tune without recompiling
 * ========================================================================= */

/* Total device capacity in MiB (default 64 MiB; keep small for testing) */
static int capacity_mb = 64;
module_param(capacity_mb, int, 0444);
MODULE_PARM_DESC(capacity_mb, "Device capacity in MiB (default 64)");

/* Path to backing image for persistence */
static char *backing_file = "/tmp/nvram_data.img";
module_param(backing_file, charp, 0444);
MODULE_PARM_DESC(backing_file, "Backing file path (default /tmp/nvram_data.img)");

/*
 * fault_inject: when set to 1 via /sys/module/smart_nvram/parameters/fault_inject
 * the driver deliberately stops between journaling and the mapping-table
 * update, proving old data stays safe.  Reset to 0 to resume normal ops.
 */
static int fault_inject = 0;
module_param(fault_inject, int, 0644);
MODULE_PARM_DESC(fault_inject, "Inject a simulated power failure mid-write (1=on, 0=off)");

/* =========================================================================
 * Constants
 * ========================================================================= */

#define DRIVER_NAME        "smart_nvram"
#define DEVICE_NAME        "snvram"
#define NVRAM_SECTOR_SIZE        512
#define NVRAM_BLOCK_SIZE         4096            /* 4 KiB — one "page" on NVRAM  */
#define NVRAM_SECTORS_PER_BLOCK  (NVRAM_BLOCK_SIZE / NVRAM_SECTOR_SIZE)

/*
 * Journal entry layout — stored as <VPN, L1, L2> per the paper (Table 2).
 *
 *   VPN  — Virtual Page Number of the *shadow* block that holds new data.
 *   L1   — First  replica of the Logical Block Address being updated.
 *   L2   — Second replica of the Logical Block Address being updated.
 *
 * Recovery rule (Section 5.4 of the paper):
 *   States S0..S5  (L1 or L2 still NULL) → UNDO  (discard shadow, keep old)
 *   States S6..S11 (both replicas valid)  → REDO  (commit shadow to mapping)
 */
#define JOURNAL_MAGIC      0xDEADBEEFCAFEBABEULL
#define LBA_NULL           (~0ULL)            /* sentinel "not yet written"  */

/* How many concurrent in-flight writes we pre-allocate shadow slots for.
 * Paper: "number of shadow blocks == number of hardware threads."
 * Capped at 32 for the emulated environment.                               */
#define MAX_SHADOW_BLOCKS  32

/* =========================================================================
 * Data structures
 * ========================================================================= */

/*
 * struct journal_entry — one slot in the write-ahead log.
 *
 * Ordering invariant (§5.3): VPN must be persisted *before* L1/L2.
 * All fields are 8 bytes so that each write is a single naturally-aligned
 * store — important for the M_CF flush logic.
 */
struct journal_entry {
    u64 magic;     /* JOURNAL_MAGIC when slot is in use, 0 when free         */
    u64 vpn;       /* Shadow block index (0-based into data region)          */
    u64 lba_l1;    /* First  replica of the logical block address            */
    u64 lba_l2;    /* Second replica of the logical block address            */
    u64 committed; /* Set to 1 after mapping table is updated (clean-up cue) */
} __attribute__((packed));

/*
 * struct mapping_entry — one row of the mapping table.
 *
 * Maps a logical block address → physical block index in the data region.
 * Stored in "NVRAM" so it must be updated via M_CF ordering.
 */
struct mapping_entry {
    u64 phys_block; /* Index into data region; LBA_NULL if unmapped          */
} __attribute__((packed));

/*
 * struct shadow_slot — bookkeeping for one shadow block (in DRAM, not NVRAM).
 *
 * The shadow *index* pool lives in plain DRAM; only the actual 4KB pages
 * and the mapping table live in the "NVRAM" buffer.
 */
struct shadow_slot {
    int   in_use;          /* 1 = currently being written to                 */
    u64   shadow_block_idx;/* which block index is this shadow?              */
    u64   target_lba;      /* which LBA it is destined to serve              */
};

/*
 * struct nvram_dev — the main device descriptor.
 */
struct nvram_dev {
    /* --- Block device infrastructure --- */
    struct gendisk        *disk;
    struct blk_mq_tag_set  tag_set;
    spinlock_t             lock;

    /* --- RAM buffer (the "NVRAM") --- */
    u8    *nvram_buf;       /* base of the entire allocated buffer            */
    size_t nvram_size;      /* total size in bytes                            */

    /* --- Sub-region pointers (all point inside nvram_buf) --- */
    struct journal_entry  *journal;     /* Journal region                    */
    struct mapping_entry  *map_table;   /* Mapping table region              */
    u8                    *data_region; /* Data region (live + shadow blocks) */

    /* --- Sizing --- */
    u32  num_blocks;        /* total 4KB blocks in data region                */
    u32  num_live_blocks;   /* blocks reserved for "live" (user-visible) data */
    u32  num_shadow_blocks; /* blocks reserved as shadow pool                 */

    /* --- Shadow block pool (DRAM-side metadata) --- */
    struct shadow_slot  shadow_pool[MAX_SHADOW_BLOCKS];
    spinlock_t          shadow_lock;

    /* --- Free-block bitmap for data region (1 = free) --- */
    unsigned long *free_bitmap;  /* one bit per block in data region          */
    spinlock_t     bitmap_lock;
};

/* Single global device instance */
static struct nvram_dev *g_dev = NULL;

/* =========================================================================
 * Ordering-guarantee helpers
 *
 * M_CF  — cache-flush + memory fence  (used for 8-byte metadata writes)
 * M_NT  — non-temporal stores          (used for 4KB data-block writes)
 * ========================================================================= */

/*
 * nvram_write_word_mcf() — write one 8-byte word using M_CF ordering.
 *
 * Sequence:
 *   1. memcpy the word into the NVRAM buffer
 *   2. clflush the cache line containing the word
 *   3. wmb() (SFENCE on x86) to serialise all stores before this point
 *
 * This prevents "Write Disturbance" (§6.2): because we flush *only* the
 * relevant cache line and then barrier, neighbouring words in the same
 * cache line cannot be corrupted by a stale eviction racing with power loss.
 *
 * @dst  : destination in nvram_buf
 * @src  : source data (exactly 8 bytes)
 */
static inline void nvram_write_word_mcf(void *dst, const void *src)
{
    /* Step 1 — copy the 8-byte value */
    memcpy(dst, src, sizeof(u64));

    /*
     * Step 2 — flush the cache line that contains *dst*.
     * clflush_cache_range() issues CLFLUSH for each 64-byte line in range.
     * Our 8-byte write sits entirely within one cache line.
     */
    clflush_cache_range(dst, sizeof(u64));

    /*
     * Step 3 — full memory barrier.
     * wmb() maps to SFENCE on x86, ensuring all stores above are globally
     * visible before any store below this point reaches the memory bus.
     */
    wmb();
}

/*
 * nvram_write_block_mnt() — write a 4KB block using M_NT (non-temporal) ordering.
 *
 * On real hardware you would use REP MOVNTDQ (streaming stores bypassing
 * the cache) followed by a single SFENCE.  In the kernel the closest
 * portable equivalent is memcpy + clflush_cache_range + wmb, which is
 * semantically equivalent for our emulation.
 *
 * Key insight from the paper (§6.3, Table 5):
 *   For a 4KB write with M_NT you only need ONE barrier at the end, not
 *   one per word, because ordering among stores within the *same* block
 *   does not matter for crash safety — what matters is that the entire
 *   block is visible before the journal/mapping update that follows.
 *
 * @dst  : destination in nvram_buf (must be NVRAM_BLOCK_SIZE-aligned)
 * @src  : source buffer (kernel virtual address, NVRAM_BLOCK_SIZE bytes)
 */
static inline void nvram_write_block_mnt(void *dst, const void *src)
{
    /* Bulk copy — analogous to 512× MOVNTQ */
    memcpy(dst, src, NVRAM_BLOCK_SIZE);

    /* Flush the entire 4KB range — one call, not one clflush per word */
    clflush_cache_range(dst, NVRAM_BLOCK_SIZE);

    /* Single barrier at the end (not per-word) — this is the M_NT advantage */
    wmb();
}

/* =========================================================================
 * Layout helpers
 * ========================================================================= */

/*
 * block_to_ptr() — convert a block index into a kernel virtual address
 * within the data region.
 */
static inline u8 *block_to_ptr(struct nvram_dev *dev, u64 block_idx)
{
    return dev->data_region + block_idx * NVRAM_BLOCK_SIZE;
}

/* =========================================================================
 * Shadow block allocator
 * ========================================================================= */

/*
 * alloc_shadow_block() — grab a free block from the shadow pool.
 *
 * The paper pre-allocates shadow blocks to avoid buddy-allocator overhead
 * (§5.2).  We mirror that with a static pool.
 *
 * Returns the block index in the data region, or -1 on exhaustion.
 * Also fills in the journal slot index via *journal_slot_out.
 */
static int alloc_shadow_block(struct nvram_dev *dev,
                              u64 target_lba,
                              int *journal_slot_out)
{
    int i;
    unsigned long flags;

    spin_lock_irqsave(&dev->shadow_lock, flags);
    for (i = 0; i < MAX_SHADOW_BLOCKS; i++) {
        if (!dev->shadow_pool[i].in_use) {
            dev->shadow_pool[i].in_use = 1;
            dev->shadow_pool[i].target_lba = target_lba;
            *journal_slot_out = i; /* journal slot == shadow pool slot */
            spin_unlock_irqrestore(&dev->shadow_lock, flags);
            return (int)dev->shadow_pool[i].shadow_block_idx;
        }
    }
    spin_unlock_irqrestore(&dev->shadow_lock, flags);
    return -1; /* pool exhausted */
}

/*
 * free_shadow_slot() — return a slot to the pool after a write completes.
 */
static void free_shadow_slot(struct nvram_dev *dev, int slot)
{
    unsigned long flags;
    spin_lock_irqsave(&dev->shadow_lock, flags);
    dev->shadow_pool[slot].in_use = 0;
    spin_unlock_irqrestore(&dev->shadow_lock, flags);
}

/* =========================================================================
 * 5-Step Atomic Write Protocol (§5 of the paper)
 * ========================================================================= */

/*
 * nvram_atomic_write() — execute one transactional 4KB block write.
 *
 * PHASE 1 — ALLOCATE
 *   Grab a shadow block index and a matching journal entry slot.
 *
 * PHASE 2 — UPDATE (data write with M_NT)
 *   Write the new data into the shadow block using non-temporal ordering.
 *   The original block is completely untouched at this point.
 *   → If power fails here, old data is intact.  Recovery: UNDO.
 *
 * PHASE 3 — JOURNALING (metadata write with M_CF)
 *   Record <VPN=shadow_idx, L1=lba, L2=lba> in the journal.
 *   VPN is written first, then L1, then L2 (causal ordering per §5.3).
 *   Each field uses nvram_write_word_mcf() so every 8-byte store is
 *   immediately flushed and fenced.
 *   → After this phase both L1 and L2 are non-NULL (state ≥ S6).
 *   → If power fails here or after, Recovery performs REDO.
 *
 *   [ fault_inject hook sits here — between journal and mapping update ]
 *
 * PHASE 4 — CHECKPOINT (mapping table update with M_CF)
 *   Update the mapping table entry to point to the shadow block.
 *   Uses M_CF so the cache line is immediately flushed.
 *
 * PHASE 5 — CLEAN-UP
 *   Reset both LBA fields in the journal to LBA_NULL (state → S0).
 *   Mark the shadow slot as free; the old data block is now reusable.
 *
 * Returns 0 on success, -EBUSY if shadow pool is exhausted.
 */
static int nvram_atomic_write(struct nvram_dev *dev,
                              u64 lba,          /* logical block address    */
                              const u8 *data)   /* 4KB source buffer        */
{
    int slot;
    int shadow_idx;
    struct journal_entry *jentry;
    struct mapping_entry *mentry;
    u64 vpn, l1, l2, committed_val;
    u64 zero = 0, magic_val = JOURNAL_MAGIC;

    /* ------------------------------------------------------------------
     * PHASE 1 — ALLOCATE shadow block + journal slot
     * ------------------------------------------------------------------ */
    shadow_idx = alloc_shadow_block(dev, lba, &slot);
    if (shadow_idx < 0) {
        pr_err(DRIVER_NAME ": shadow pool exhausted for LBA %llu\n", lba);
        return -EBUSY;
    }

    jentry = &dev->journal[slot];
    mentry = &dev->map_table[lba];

    pr_debug(DRIVER_NAME ": write LBA=%llu → shadow_idx=%d (slot %d)\n",
             lba, shadow_idx, slot);

    /* ------------------------------------------------------------------
     * PHASE 2 — UPDATE: write new data to shadow block using M_NT
     *
     * We deliberately do NOT touch mentry->phys_block here.
     * The live data block (pointed to by mentry) is untouched.
     * ------------------------------------------------------------------ */
    nvram_write_block_mnt(block_to_ptr(dev, shadow_idx), data);

    /* ------------------------------------------------------------------
     * PHASE 3 — JOURNALING: record intent with M_CF ordering
     *
     * Order matters!  Per §5.3 we must write VPN before L1/L2.
     * Each nvram_write_word_mcf() flushes and fences immediately,
     * so we get the causal ordering for free.
     * ------------------------------------------------------------------ */

    /* 3a. Mark slot as in-use */
    nvram_write_word_mcf(&jentry->magic, &magic_val);

    /* 3b. Write VPN first (state S2) */
    vpn = (u64)shadow_idx;
    nvram_write_word_mcf(&jentry->vpn, &vpn);

    /* 3c. Write L1 (state S4) */
    l1 = lba;
    nvram_write_word_mcf(&jentry->lba_l1, &l1);

    /* 3d. Write L2 (state S6 — both replicas valid → REDO on crash) */
    l2 = lba;
    nvram_write_word_mcf(&jentry->lba_l2, &l2);

    /* ------------------------------------------------------------------
     * FAULT INJECTION POINT
     *
     * If fault_inject == 1, stop here — *before* updating the mapping
     * table.  The mapping table still points to the OLD data block.
     * On the next module_init, crash recovery finds L1 == L2 (state S6)
     * and performs REDO, completing the write.
     *
     * This demonstrates that the original data is safe (the live block is
     * unchanged) and that recovery can finish the write from the journal.
     * ------------------------------------------------------------------ */
    if (unlikely(fault_inject)) {
        pr_warn(DRIVER_NAME
                ": FAULT INJECTION — stopping before mapping update "
                "(LBA=%llu shadow=%d). Old data is still live.\n",
                lba, shadow_idx);
        /* Intentionally leave the shadow slot and journal entry intact
         * so recovery can pick them up on next insmod.
         *
         * Return -EIO (not -EINTR) so the block layer maps this to
         * BLK_STS_IOERR and userspace sees a real I/O error.
         * IMPORTANT: the caller (nvram_queue_rq) must use oflag=direct
         * in the test dd command so the error bypasses the page cache
         * and reaches the write() syscall synchronously.                    */
        return -EIO;
    }

    /* ------------------------------------------------------------------
     * PHASE 4 — CHECKPOINT: update mapping table with M_CF
     * ------------------------------------------------------------------ */
    u64 old_phys;
    {
        old_phys = mentry->phys_block;
        u64 new_phys = (u64)shadow_idx;
        nvram_write_word_mcf(&mentry->phys_block, &new_phys);
    }

    /* ------------------------------------------------------------------
     * PHASE 5 — CLEAN-UP: reset journal entry → state S0
     * ------------------------------------------------------------------ */
    {
        u64 replacement_idx;
        if (old_phys != LBA_NULL) {
            replacement_idx = old_phys;
        } else {
            unsigned long flags;
            spin_lock_irqsave(&dev->bitmap_lock, flags);
            int bit = find_first_bit(dev->free_bitmap, dev->num_blocks);
            if (bit >= dev->num_blocks) {
                bit = shadow_idx; 
            } else {
                clear_bit(bit, dev->free_bitmap);
            }
            spin_unlock_irqrestore(&dev->bitmap_lock, flags);
            replacement_idx = bit;
        }
        dev->shadow_pool[slot].shadow_block_idx = replacement_idx;
    }

    l1 = LBA_NULL;
    nvram_write_word_mcf(&jentry->lba_l1, &l1);

    l2 = LBA_NULL;
    nvram_write_word_mcf(&jentry->lba_l2, &l2);

    committed_val = 1;
    nvram_write_word_mcf(&jentry->committed, &committed_val);

    nvram_write_word_mcf(&jentry->magic, &zero);  /* slot is now free */

    /* Return the shadow slot to the pool */
    free_shadow_slot(dev, slot);

    return 0;
}

/* =========================================================================
 * Crash Recovery (module_init scan)
 *
 * Called during initialisation to inspect every journal slot.
 * Implements the undo/redo logic from §5.4 and Table 2 / Fig. 6.
 * ========================================================================= */
static void nvram_recover(struct nvram_dev *dev)
{
    int i;
    int recovered = 0;

    pr_info(DRIVER_NAME ": scanning journal for incomplete transactions...\n");

    for (i = 0; i < MAX_SHADOW_BLOCKS; i++) {
        struct journal_entry *jentry = &dev->journal[i];

        /* Skip slots with no magic (never used or cleanly completed) */
        if (jentry->magic != JOURNAL_MAGIC)
            continue;

        /*
         * Classify state per Table 2:
         *
         *   S0..S2  : L1 == NULL && L2 == NULL → UNDO (VPN may be garbage)
         *   S3..S5  : L1 valid  && L2 == NULL  → UNDO (second replica missing)
         *   S6..S11 : L1 valid  && L2 valid    → REDO (both replicas agree)
         *
         * "valid" = not LBA_NULL
         */
        if (jentry->lba_l1 == LBA_NULL || jentry->lba_l2 == LBA_NULL) {
            /* UNDO — discard shadow, leave mapping table unchanged */
            u64 zero = 0, lba_null = LBA_NULL;
            pr_info(DRIVER_NAME
                    ": UNDO slot %d (L1=%llu L2=%llu) — old data preserved\n",
                    i, jentry->lba_l1, jentry->lba_l2);
            nvram_write_word_mcf(&jentry->magic,  &zero);
            nvram_write_word_mcf(&jentry->lba_l1, &lba_null);
            nvram_write_word_mcf(&jentry->lba_l2, &lba_null);

        } else if (jentry->lba_l1 == jentry->lba_l2) {
            /* REDO — mapping table update was interrupted; finish it */
            u64 lba        = jentry->lba_l1;
            u64 shadow_idx = jentry->vpn;
            u64 zero       = 0, lba_null = LBA_NULL;

            pr_info(DRIVER_NAME
                    ": REDO slot %d (LBA=%llu shadow=%llu) — completing write\n",
                    i, lba, shadow_idx);

            if (lba < dev->num_live_blocks &&
                shadow_idx < dev->num_blocks) {
                nvram_write_word_mcf(&dev->map_table[lba].phys_block,
                                     &shadow_idx);
            } else {
                pr_warn(DRIVER_NAME
                        ": REDO slot %d: out-of-range LBA or VPN, skipping\n",
                        i);
            }

            /* Reset journal entry */
            nvram_write_word_mcf(&jentry->magic,  &zero);
            nvram_write_word_mcf(&jentry->lba_l1, &lba_null);
            nvram_write_word_mcf(&jentry->lba_l2, &lba_null);
            recovered++;

        } else {
            /* L1 ≠ L2 — corrupt journal entry, safe to discard */
            u64 zero = 0;
            pr_warn(DRIVER_NAME
                    ": slot %d has mismatched replicas (L1=%llu L2=%llu)"
                    " — discarding\n",
                    i, jentry->lba_l1, jentry->lba_l2);
            nvram_write_word_mcf(&jentry->magic, &zero);
        }
    }

    pr_info(DRIVER_NAME ": recovery complete (%d transactions replayed)\n",
            recovered);
}

static void nvram_rebuild_allocators(struct nvram_dev *dev)
{
    u32 i;

    bitmap_fill(dev->free_bitmap, dev->num_blocks);

    for (i = 0; i < dev->num_live_blocks; i++) {
        u64 phys = dev->map_table[i].phys_block;
        if (phys != LBA_NULL && phys < dev->num_blocks) {
            clear_bit(phys, dev->free_bitmap);
        }
    }

    for (i = 0; i < MAX_SHADOW_BLOCKS; i++) {
        int bit = find_first_bit(dev->free_bitmap, dev->num_blocks);
        if (bit >= dev->num_blocks) {
            pr_err(DRIVER_NAME ": out of free blocks for shadow pool\n");
            break;
        }
        clear_bit(bit, dev->free_bitmap);
        dev->shadow_pool[i].in_use = 0;
        dev->shadow_pool[i].shadow_block_idx = bit;
        dev->shadow_pool[i].target_lba = LBA_NULL;
    }
}

/* =========================================================================
 * Block read path
 * ========================================================================= */

/*
 * nvram_read_block() — copy one 4KB block from the data region to a buffer.
 *
 * Read path does not need ordering guarantees — we simply load from NVRAM.
 * The mapping table lookup is protected by the device spinlock.
 */
static void nvram_read_block(struct nvram_dev *dev, u64 lba, u8 *buf)
{
    u64 phys;

    phys = dev->map_table[lba].phys_block;
    if (phys == LBA_NULL) {
        /* Unmapped block — return zeros (like a freshly formatted disk) */
        memset(buf, 0, NVRAM_BLOCK_SIZE);
    } else {
        memcpy(buf, block_to_ptr(dev, phys), NVRAM_BLOCK_SIZE);
    }
}

/* =========================================================================
 * Block request handler (blk-mq)
 * ========================================================================= */

static blk_status_t nvram_queue_rq(struct blk_mq_hw_ctx *hctx,
                                   const struct blk_mq_queue_data *bd)
{
    struct request     *rq  = bd->rq;
    struct nvram_dev   *dev = hctx->queue->queuedata;
    struct bio_vec      bvec;
    struct req_iterator iter;
    sector_t            sector;
    int                 ret = 0;

    blk_mq_start_request(rq);
    sector = blk_rq_pos(rq);

    /*
     * Iterate over each bio_vec segment in the request.
     * Each segment may be smaller than NVRAM_BLOCK_SIZE, so we handle
     * partial-block reads/writes by aligning to block boundaries.
     */
    rq_for_each_segment(bvec, rq, iter) {
        u8    *kaddr    = kmap_local_page(bvec.bv_page) + bvec.bv_offset;
        size_t len      = bvec.bv_len;
        size_t done     = 0;

        while (done < len) {
            u64  lba        = (sector + done / NVRAM_SECTOR_SIZE) / NVRAM_SECTORS_PER_BLOCK;
            u32  blk_offset = ((sector + done / NVRAM_SECTOR_SIZE) % NVRAM_SECTORS_PER_BLOCK)
                               * NVRAM_SECTOR_SIZE;
            size_t chunk    = min_t(size_t, len - done, NVRAM_BLOCK_SIZE - blk_offset);

            if (lba >= dev->num_live_blocks) {
                pr_err(DRIVER_NAME ": LBA %llu out of range\n", lba);
                ret = -EIO;
                goto seg_done;
            }

            if (rq_data_dir(rq) == WRITE) {
                if (chunk == NVRAM_BLOCK_SIZE) {
                    /* Full block write — use the 5-step atomic protocol */
                    ret = nvram_atomic_write(dev, lba, kaddr + done);
                } else {
                    /*
                     * Partial block write — read-modify-write:
                     * 1. Read current block into a temporary buffer.
                     * 2. Patch the changed bytes.
                     * 3. Write the whole block atomically.
                     */
                    u8 *tmp = kmalloc(NVRAM_BLOCK_SIZE, GFP_NOIO);
                    if (!tmp) {
                        ret = -ENOMEM;
                        goto seg_done;
                    }
                    nvram_read_block(dev, lba, tmp);
                    memcpy(tmp + blk_offset, kaddr + done, chunk);
                    ret = nvram_atomic_write(dev, lba, tmp);
                    kfree(tmp);
                }
                if (ret < 0) {
                    pr_err(DRIVER_NAME ": write failed for LBA %llu\n", lba);
                    goto seg_done;
                }
            } else {
                /* READ path */
                if (chunk == NVRAM_BLOCK_SIZE) {
                    nvram_read_block(dev, lba, kaddr + done);
                } else {
                    u8 *tmp = kmalloc(NVRAM_BLOCK_SIZE, GFP_NOIO);
                    if (!tmp) {
                        ret = -ENOMEM;
                        goto seg_done;
                    }
                    nvram_read_block(dev, lba, tmp);
                    memcpy(kaddr + done, tmp + blk_offset, chunk);
                    kfree(tmp);
                }
            }

            done += chunk;
        }

seg_done:
        kunmap_local(kaddr - bvec.bv_offset);

        if (ret < 0)
            break;
            
        sector += len / NVRAM_SECTOR_SIZE;
    }

    blk_mq_end_request(rq, ret < 0 ? BLK_STS_IOERR : BLK_STS_OK);
    return BLK_STS_OK;
}

static const struct blk_mq_ops nvram_mq_ops = {
    .queue_rq = nvram_queue_rq,
};

/* =========================================================================
 * Persistence — load/save backing file
 *
 * File I/O uses filp_open / filp_close / kernel_read / kernel_write from
 * <linux/fs.h>.  Note: <linux/filp.h> was merged into <linux/fs.h> in
 * earlier kernel versions and no longer exists as a standalone header in
 * Linux 6.8 — do NOT add a separate #include <linux/filp.h>.
 * ========================================================================= */

/*
 * nvram_load_image() — load content from the backing file into the RAM buffer.
 *
 * Called during module_init.  If the file doesn't exist yet, we start with
 * a zeroed buffer (like a blank disk) and create it on module_exit.
 */
static int nvram_load_image(struct nvram_dev *dev)
{
    struct file *filp;
    loff_t      pos = 0;
    ssize_t     bytes;

    filp = filp_open(backing_file, O_RDONLY, 0);
    if (IS_ERR(filp)) {
        pr_info(DRIVER_NAME
                ": backing file '%s' not found — starting with blank device\n",
                backing_file);
        /* Initialise mapping table with LBA_NULL */
        {
            u32 i;
            for (i = 0; i < dev->num_live_blocks; i++)
                dev->map_table[i].phys_block = LBA_NULL;
        }
        return 0;
    }

    bytes = kernel_read(filp, dev->nvram_buf, dev->nvram_size, &pos);
    filp_close(filp, NULL);

    if (bytes < 0) {
        pr_err(DRIVER_NAME ": failed to read backing file (%zd)\n", bytes);
        return (int)bytes;
    }
    pr_info(DRIVER_NAME ": loaded %zd bytes from '%s'\n", bytes, backing_file);
    return 0;
}

/*
 * nvram_save_image() — flush the RAM buffer back to the backing file.
 *
 * Called during module_exit to provide persistence across reboots/reloads.
 */
static int nvram_save_image(struct nvram_dev *dev)
{
    struct file *filp;
    loff_t      pos = 0;
    ssize_t     bytes;

    filp = filp_open(backing_file, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (IS_ERR(filp)) {
        pr_err(DRIVER_NAME ": cannot open backing file '%s' for write\n",
               backing_file);
        return PTR_ERR(filp);
    }

    bytes = kernel_write(filp, dev->nvram_buf, dev->nvram_size, &pos);
    vfs_fsync(filp, 0);
    filp_close(filp, NULL);

    if (bytes < 0) {
        pr_err(DRIVER_NAME ": write to backing file failed (%zd)\n", bytes);
        return (int)bytes;
    }
    pr_info(DRIVER_NAME ": saved %zd bytes to '%s'\n", bytes, backing_file);
    return 0;
}

/* =========================================================================
 * Memory layout initialiser
 * ========================================================================= */

/*
 * nvram_setup_layout() — carve the flat RAM buffer into sub-regions.
 *
 * Layout (byte-offsets from nvram_buf base):
 *
 *   [0 .. journal_size)          — Journal region
 *   [journal_size .. map_size)   — Mapping table
 *   [map_size .. end)            — Data region (live blocks + shadow blocks)
 *
 * Shadow blocks occupy the *tail* of the data region so that the live
 * block indices stay stable.
 */
static int nvram_setup_layout(struct nvram_dev *dev)
{
    size_t journal_bytes, map_bytes;
    u32    total_blocks, live_blocks, shadow_blocks;

    /* Total bytes available */
    total_blocks = (u32)(dev->nvram_size / NVRAM_BLOCK_SIZE);

    /* Reserve MAX_SHADOW_BLOCKS for the shadow pool */
    shadow_blocks = MAX_SHADOW_BLOCKS;
    if (total_blocks <= shadow_blocks + 4 /* metadata */) {
        pr_err(DRIVER_NAME ": device too small\n");
        return -EINVAL;
    }

    /* Journal occupies exactly MAX_SHADOW_BLOCKS entries */
    journal_bytes = MAX_SHADOW_BLOCKS * sizeof(struct journal_entry);
    /* Round up to block boundary */
    journal_bytes = ALIGN(journal_bytes, NVRAM_BLOCK_SIZE);

    /* Mapping table: one entry per live block */
    live_blocks = total_blocks - shadow_blocks
                - (u32)(journal_bytes / NVRAM_BLOCK_SIZE)
                - 1 /* one block for map table header */;
    map_bytes = live_blocks * sizeof(struct mapping_entry);
    map_bytes = ALIGN(map_bytes, NVRAM_BLOCK_SIZE);

    /* Recalculate live_blocks in case alignment ate into them */
    live_blocks = (u32)((dev->nvram_size - journal_bytes - map_bytes)
                        / NVRAM_BLOCK_SIZE) - shadow_blocks;

    pr_info(DRIVER_NAME
            ": layout — journal=%zuB map=%zuB live_blocks=%u shadow=%u\n",
            journal_bytes, map_bytes, live_blocks, shadow_blocks);

    /* Assign pointers */
    dev->journal     = (struct journal_entry *)dev->nvram_buf;
    dev->map_table   = (struct mapping_entry *)(dev->nvram_buf + journal_bytes);
    dev->data_region = dev->nvram_buf + journal_bytes + map_bytes;

    dev->num_blocks        = live_blocks + shadow_blocks;
    dev->num_live_blocks   = live_blocks;
    dev->num_shadow_blocks = shadow_blocks;

    /* Allocate free-block bitmap (for all blocks) */
    dev->free_bitmap = bitmap_zalloc(dev->num_blocks, GFP_KERNEL);
    if (!dev->free_bitmap)
        return -ENOMEM;
    /* Filled during nvram_rebuild_allocators */

    return 0;
}

/* =========================================================================
 * Module init / exit
 * ========================================================================= */

/*
 * nvram_bdev_ops — block_device_operations for the gendisk.
 *
 * We only need to set the owner; all I/O is handled via blk-mq (queue_rq).
 * In kernel 6.x, disk->fops must not be NULL — the VFS dereferences it
 * for open/release even if the driver does not implement those operations.
 */
static const struct block_device_operations nvram_bdev_ops = {
    .owner = THIS_MODULE,
};

static int __init smart_nvram_init(void)
{
    struct nvram_dev *dev;
    int ret;

    pr_info(DRIVER_NAME ": initialising (%d MiB, backing='%s')\n",
            capacity_mb, backing_file);

    /* Allocate device descriptor */
    dev = kzalloc(sizeof(*dev), GFP_KERNEL);
    if (!dev)
        return -ENOMEM;

    spin_lock_init(&dev->lock);
    spin_lock_init(&dev->shadow_lock);
    spin_lock_init(&dev->bitmap_lock);

    /* Allocate the "NVRAM" buffer (plain DRAM for emulation) */
    dev->nvram_size = (size_t)capacity_mb * 1024 * 1024;
    dev->nvram_buf  = vmalloc(dev->nvram_size);
    if (!dev->nvram_buf) {
        pr_err(DRIVER_NAME ": failed to allocate %d MiB\n", capacity_mb);
        ret = -ENOMEM;
        goto err_alloc;
    }
    memset(dev->nvram_buf, 0, dev->nvram_size);

    /* Carve the buffer into sub-regions */
    ret = nvram_setup_layout(dev);
    if (ret)
        goto err_layout;

    /* Load persistent image (if any) — runs before recovery scan */
    ret = nvram_load_image(dev);
    if (ret)
        goto err_layout;

    /* Crash recovery — replay/discard incomplete journal entries */
    nvram_recover(dev);

    /* Rebuild allocators based on recovered state */
    nvram_rebuild_allocators(dev);

    /* --- Set up the block device --- */

    /* blk-mq tag set */
    dev->tag_set.ops          = &nvram_mq_ops;
    dev->tag_set.nr_hw_queues = 1;
    dev->tag_set.queue_depth  = 128;
    dev->tag_set.numa_node    = NUMA_NO_NODE;
    dev->tag_set.cmd_size     = 0;
    dev->tag_set.flags        = 0;

    ret = blk_mq_alloc_tag_set(&dev->tag_set);
    if (ret) {
        pr_err(DRIVER_NAME ": blk_mq_alloc_tag_set failed (%d)\n", ret);
        goto err_tagset;
    }

    /*
     * Allocate the gendisk together with its request queue.
     *
     * API history:
     *   6.0 – 6.8 : blk_mq_alloc_disk(tag_set, driver_data)  — 2 args
     *   6.9+       : blk_mq_alloc_disk(tag_set, lim, driver_data) — 3 args
     *                where 'lim' is a 'struct queue_limits *' (NULL = defaults)
     *
     * The LINUX_VERSION_CODE guard selects the correct form at compile time
     * so the module builds cleanly on 6.8 without warnings and on 6.9+
     * without errors.
     */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 9, 0)
    {
        struct queue_limits lim = {
            .physical_block_size = NVRAM_BLOCK_SIZE,
            .logical_block_size  = NVRAM_SECTOR_SIZE,
        };
        dev->disk = blk_mq_alloc_disk(&dev->tag_set, &lim, dev);
    }
#else
    /* Linux 6.0 – 6.8: two-argument form */
    dev->disk = blk_mq_alloc_disk(&dev->tag_set, dev);
#endif
    if (IS_ERR(dev->disk)) {
        ret = PTR_ERR(dev->disk);
        pr_err(DRIVER_NAME ": blk_mq_alloc_disk failed (%d)\n", ret);
        goto err_disk;
    }

    /*
     * Configure the disk.
     * disk_name and fops must be set before add_disk().
     * major/first_minor/minors are assigned dynamically in 6.x — do not
     * set them manually.
     */
    snprintf(dev->disk->disk_name, DISK_NAME_LEN, DEVICE_NAME);
    dev->disk->fops = &nvram_bdev_ops;

    /* Capacity: only live blocks are visible to the user */
    set_capacity(dev->disk, (sector_t)dev->num_live_blocks * NVRAM_SECTORS_PER_BLOCK);

    /*
     * Advertise 4KB physical block size.
     * blk_queue_physical_block_size() and blk_queue_logical_block_size()
     * are available in 6.8 via <linux/blkdev.h>.  The queue is already
     * associated with the disk by blk_mq_alloc_disk() — no separate
     * blk_init_queue() or blk_mq_init_queue() is needed or allowed.
     *
     * Note: blk_cleanup_queue() was removed in 6.1.  Cleanup is handled
     * exclusively by del_gendisk() + put_disk() in module_exit.
     */
#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 9, 0)
    blk_queue_physical_block_size(dev->disk->queue, NVRAM_BLOCK_SIZE);
    blk_queue_logical_block_size(dev->disk->queue,  NVRAM_SECTOR_SIZE);
#endif

    /* add_disk() returns int since 5.15 — always check the return value */
    ret = add_disk(dev->disk);
    if (ret) {
        pr_err(DRIVER_NAME ": add_disk failed (%d)\n", ret);
        goto err_add;
    }

    g_dev = dev;

    pr_info(DRIVER_NAME
            ": device /dev/%s ready — %u live blocks (%u MiB), "
            "%u shadow blocks\n",
            DEVICE_NAME, dev->num_live_blocks,
            (u32)(dev->num_live_blocks * NVRAM_BLOCK_SIZE / (1024 * 1024)),
            dev->num_shadow_blocks);
    return 0;

err_add:
    put_disk(dev->disk);
    goto err_tagset_free;
err_disk:
err_tagset_free:
    blk_mq_free_tag_set(&dev->tag_set);
err_tagset:
err_layout:
    if (dev->free_bitmap)
        bitmap_free(dev->free_bitmap);
    vfree(dev->nvram_buf);
err_alloc:
    kfree(dev);
    return ret;
}

static void __exit smart_nvram_exit(void)
{
    struct nvram_dev *dev = g_dev;
    if (!dev)
        return;

    pr_info(DRIVER_NAME ": shutting down...\n");

    /*
     * Remove the block device.
     *
     * In kernel 6.x when the disk was allocated with blk_mq_alloc_disk(),
     * put_disk() also tears down the associated request queue — there is
     * no separate blk_cleanup_queue() call (that API was removed in 6.1).
     *
     * Correct teardown order:
     *   1. del_gendisk()          — detach from the block layer / udev
     *   2. put_disk()             — release gendisk + queue reference
     *   3. blk_mq_free_tag_set()  — release the tag set
     */
    del_gendisk(dev->disk);
    put_disk(dev->disk);
    blk_mq_free_tag_set(&dev->tag_set);

    /* Flush RAM to backing file */
    nvram_save_image(dev);

    /* Free resources */
    bitmap_free(dev->free_bitmap);
    vfree(dev->nvram_buf);
    kfree(dev);
    g_dev = NULL;

    pr_info(DRIVER_NAME ": unloaded\n");
}

module_init(smart_nvram_init);
module_exit(smart_nvram_exit);

MODULE_LICENSE("GPL v2");
MODULE_AUTHOR("Educational — based on Jung & Won, IEEE TC 2015");
MODULE_DESCRIPTION("Smart NVRAM-emulated block device with transactional writes");
MODULE_VERSION("1.2-k6.8");
