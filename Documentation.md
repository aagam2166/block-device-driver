# Smart NVRAM Usage & Execution Documentation

This guide provides a comprehensive breakdown of how to run, test, and validate the `smart_nvram` kernel module. To simplify the execution process, we have heavily automated the lifecycle using a robust execution script (`start.sh`). 

---

## The Automated Kickstart Method
The easiest way to correctly clear legacy builds, compile the kernel module, wipe interference files, format, mount, and test the block device is via the provided `start.sh` entrypoint.

### 0. Move to the target directory nvram which contains the code files:

### 1. Run the script:
From the root of where `smart_nvram.c` resides, simply run:
```bash
sudo bash start.sh
```

*(Note: `sudo` is strictly required since inserting kernel modules, creating mountpoints, and dispatching `mkfs` interacts directly with Linux kernel limits).*




You must unmount the device and remove the existing module before attempting a new load:
```bash
# 1. Unmount the folder so the module isn't "busy"
sudo umount /mnt/snvram 2>/dev/null || true

# 2. Remove the module from the kernel
sudo rmmod smart_nvram

# 3. Now proceed with your intended load command
```


## Power Failure & Recovery Testing
The `smart_nvram` driver includes a **Fault Injection** mode to simulate a power failure during a write operation. This proves the atomicity of the Shadow Paging and Journaling system.



### 1. Trigger a Simulated Crash
Load the module with fault injection enabled. This tells the driver to stop mid-write after journaling but before updating the mapping table.
```bash
sudo make load-fault
```

### 2. Execute the "Failing" Write
Perform a direct write to the device using `oflag=direct` to bypass system caching.
```bash
echo "CRASH_DATA_TEST" | sudo dd of=/dev/snvram bs=4096 count=1 oflag=direct
```
* **Expected Result**: The terminal should return `dd: fsync failed: Input/output error`. This confirms the driver successfully interrupted the write to simulate a crash.

### 3. Perform Recovery
Simulate a reboot by unloading the "crashed" state and reloading the driver normally. The driver will scan the journal and automatically complete the interrupted write (**REDO**).
```bash
sudo make unload
sudo make load
```

### 4. Verify the Results
Check the kernel logs to see the recovery "REDO" message. Note that `dmesg` often requires `sudo` permissions.
```bash
# Check logs for the "REDO" completion message
sudo dmesg | grep "smart_nvram" | tail -n 15

# Verify the data was successfully recovered
sudo dd if=/dev/snvram bs=4096 count=1 2>/dev/null | strings
```

---

## Step-by-Step Breakdown
Below is the precise linear order of commands executed by the automated script:

#### Step 1 & 2: Cleanup and Compilation
```bash
make clean
make
```
* **Explanation**: `make clean` obliterates remnant `.o`, `.ko`, and `.mod` artifacts ensuring you aren't loading cached/faulty binaries. `make` cleanly invokes the official Linux kernel Makefile wrapper and links `smart_nvram.ko`.

#### Step 3: Unloading Existing Modules
```bash
sudo umount /mnt/snvram 2>/dev/null || true
if lsmod | grep -q smart_nvram; then
    sudo rmmod smart_nvram
fi
```
* **Explanation**: It safely detaches the `/mnt/snvram` mount point (if it was previously mounted) and checks `lsmod` to remove the previous binary from real-time memory to prevent "File exists" conflicts.

#### Step 4: Loading and Protecting the Dev Node
```bash
if [ -e /dev/snvram ] && [ ! -b /dev/snvram ]; then
    sudo rm -f /dev/snvram
fi
sudo insmod smart_nvram.ko capacity_mb=32
sleep 1
```
* **Explanation**: Running raw I/O (`dd`) against `/dev/snvram` *before* the driver module is loaded results in the OS generating a standard regular file rather than a block device. The script dynamically scrubs these block collisions before `insmod` completes, ensuring proper hardware bound allocation.

#### Step 5 & Step 6: Formatting and Initializing the Mount
```bash
sudo mkfs.ext4 -F /dev/snvram
sudo mkdir -p /mnt/snvram
sudo mount /dev/snvram /mnt/snvram
```
* **Explanation**: Formats the drive structurally via `mkfs.ext4` without terminal confirmation and attaches it to the filesystem tree.

#### Step 7: Proof of Read/Write 
```bash
echo "Hello from Smart NVRAM!" | sudo tee /mnt/snvram/test_file.txt > /dev/null
cat /mnt/snvram/test_file.txt
```
* **Explanation**: A straightforward VFS test verifying file handlers correctly navigate the ext4 tree all the way down into our RAM data blocks. Successfully displaying the message establishes that Sector Index updates work correctly.

---

## Expected Output 
When `start.sh` is executed smoothly, your terminal buffer will trace this path out:
```text
=== 1. Cleaning old build artifacts ===
rm -f *.o *.ko *.mod *.mod.c .*.cmd modules.order Module.symvers
=== 2. Compiling the smart_nvram module ===
CC [M]  smart_nvram.o
LD [M]  smart_nvram.ko
=== 3. Unloading existing module (if any) ===
Unloaded previous smart_nvram module.
=== 4. Loading the newly built module ===
Module successfully loaded. Device /dev/snvram is available.
=== 5. Formatting the NVRAM block device ===
mke2fs 1.47.0
Creating journal (1024 blocks): done
Writing superblocks and filesystem accounting information: done
=== 6. Mounting the filesystem ===
=== 7. Testing persistence and I/O ===
Writing test file to /mnt/snvram/test_file.txt...
Reading back file:
Hello from Smart NVRAM! This filesystem is memory-backed but acts natively!
=== 8. Syncing and Cleanup ===
All tests passed successfully!
```

---

### Reapplying the Configuration manually
To test changes outside the script and persist your data indefinitely across modules unloading/reloading: 

```bash
# Save and cleanly unload
sudo umount /mnt/snvram
sudo rmmod smart_nvram

# Load the memory device! Automatically parses mapped indices!
sudo insmod smart_nvram.ko capacity_mb=32
sudo mount /dev/snvram /mnt/snvram
cat /mnt/snvram/test_file.txt
```
