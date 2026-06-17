# Smart NVRAM Block Device Driver 


## Overview

**Smart NVRAM** (`smart_nvram`) is an advanced, high-performance, and crash-safe RAM-backed block device driver for Linux. It emulates Non-Volatile RAM (NVRAM) environments and implements a mathematically solid, atomic transactional protocol.

By employing a hybrid design of **Shadow Paging** and **Write-Ahead Logging (WAL)**, the driver guarantees high-speed I/O with 100% resistance against partial-write data corruption during unanticipated system power failures. 

---

##  Key Features & Protocol Highlights

1. **Guarantee of Atomicity (Transactions):**
   Writes are fundamentally transactional. Under no circumstance will a sudden shutdown leave partial blocks corrupting logical sectors. It either completes thoroughly or undergoes perfect rollback.
   
2. **Type-Dependent Cache-Flush Sequencing:**
   - **`M_CF` (Metadata Ordering):** Flushes 8-byte journal parameters using sequential `clflush` and `mfence`/`wmb()` barriers. Optimized for metadata writes to the journal.
   - **`M_NT` (Data Ordering):** Simulates Non-Temporal stores (Bulk `memcpy` + `clflush_cache_range` + `wmb()`) to stream massive 4KB data blocks directly bypassing CPU cache layers effectively.

3. **Dynamic Shadow Paging:**
   Employs out-of-place block updates mapping logical sectors dynamically to unused physical indices (Shadow Blocks Pool). This avoids corrupting executing transactions and prevents overwriting live data chunks before persistence.

4. **Crash Recovery State Machine:**
   Automatically engages during `insmod`. Uses an advanced two-status causal tracking approach (replicas `L1` and `L2`) to categorize incomplete operations and applies **UNDO** or **REDO** routines seamlessly.

5. **Fault Injection Hooks:**
   A built-in `/sys/` tuning parameter is intentionally supplied to simulate raw power loss during the most vulnerable state transitions to empirically prove the crash-recovery model works.

---

## Architecture & Memory Layout

The underlying pre-allocated RAM space acts perfectly as the device medium, fundamentally segmented into three tightly managed layouts:
1. **Journal Pipeline:** A Write-Ahead Logging (WAL) queue tracking intent across replica sets.
2. **Dynamic Mapping Table:** An indirection layer abstracting logical vectors from raw geometry.
3. **Shadow and Live Blocks:** Segregated data bounds enabling instantaneous rollback capabilities.

```mermaid
graph TD
    RAM[NVRAM Flat Memory Buffer] --> J[Journal Region]
    RAM --> M[Mapping Table]
    RAM --> D[Data Region]
    J --> J1[Shadow Meta: VPN, L1, L2]
    M --> M1[LBA -> Physical Block Mapping]
    D --> D1[Live User Data]
    D --> D2[Shadow Blocks Pool]
```

### The 5-Step Atomic Write Protocol
Every 4-KiB I/O operation traversing the Linux Block Layer (`blk-mq`) follows this sequence organically:
1. **Allocate:** Grab an available shadow block and journal slot.
2. **Update (`M_NT`):** Sink the new payload into the non-live shadow block.
3. **Journaling (`M_CF`):** Commit mapping intentions causality to the Journal (`L1` and `L2` states).
4. **Checkpoint (`M_CF`):** Flip the active Mapping Table to point the live LBA to the new shadow block safely.
5. **Clean-Up:** Erase the journal intent and recycle the orphaned live block into the free pool.


### Protocol Highlights
- **Shadow Paging Paradigm:** Out-of-place block updates dynamically route incoming data to unused physical indices to avoid corrupting executing transactions.
- **Hardware Barrier Ordering:** 
  - `M_CF` (Metadata Ordering): Flushes 8-byte journal parameters using sequential `clflush` and `wmb()` instructions.
  - `M_NT` (Data Ordering): Migrates heavy 4KiB data streams directly using non-temporal simulations to bypass generalized CPU caching layers.

## Quick Start Configuration

### 1. Compile Driver
```bash
make clean && make
```

### 2. Standard Deployment
An automated execution script is provided to safely initialize, clean old constraints, construct an `ext4` filesystem, and map out the parameters transparently:
```bash
sudo bash start.sh
```

### 3. Persistent Manual Reloading
By design, the driver dumps live active data into a tmpfs tracking file (`/tmp/nvram_data.img`) upon module removal. **You must strictly match the module capacity parameter upon loading to prevent mapping table offsets from blinding the ext4 superblock:**
```bash
# Correct teardown mechanism
sudo umount /mnt/snvram
sudo rmmod smart_nvram

# Bring the device back online mapped to correct block boundaries
sudo insmod smart_nvram.ko capacity_mb=32
sudo mount /dev/snvram /mnt/snvram
cat /mnt/snvram/test_file.txt
```

---


