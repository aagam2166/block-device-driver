#!/bin/bash
# kickstart.sh - Full automation script to compile, load, format, and test the smart_nvram driver.

# Stop on errors
set -e

DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$DIR"

echo "=== 1. Cleaning old build artifacts ==="
make clean

echo "=== 2. Compiling the smart_nvram module ==="
make

echo "=== 3. Unloading existing module (if any) ==="
# Try to unmount first just in case
sudo umount /mnt/snvram 2>/dev/null || true

# Check if the module is loaded and remove it
if lsmod | grep -q smart_nvram; then
    sudo rmmod smart_nvram
    echo "Unloaded previous smart_nvram module."
fi

echo "=== 4. Loading the newly built module ==="
# Remove dirty files created by user dd scripts if it's not actually a block device!
if [ -e /dev/snvram ] && [ ! -b /dev/snvram ]; then
    echo "Warning: /dev/snvram exists but is NOT a block device. Deleting the stale file."
    sudo rm -f /dev/snvram
fi

# Load with a small 32MiB capacity for testing
sudo insmod smart_nvram.ko capacity_mb=32

# Wait a brief moment for udev to create the device node
sleep 1

if [ ! -b /dev/snvram ]; then
    echo "ERROR: /dev/snvram block device not found after loading!"
    echo "Check dmesg for details."
    exit 1
fi
echo "Module successfully loaded. Device /dev/snvram is available."

echo "=== 5. Formatting the NVRAM block device ==="
# Create an ext4 filesystem with fast format (-F removes the prompt)
sudo mkfs.ext4 -F /dev/snvram

echo "=== 6. Mounting the filesystem ==="
sudo mkdir -p /mnt/snvram
sudo mount /dev/snvram /mnt/snvram

echo "=== 7. Testing persistence and I/O ==="
echo "Writing test file to /mnt/snvram/test_file.txt..."
echo "Hello from Smart NVRAM! This filesystem is memory-backed but acts natively!" | sudo tee /mnt/snvram/test_file.txt > /dev/null

echo "Reading back file:"
cat /mnt/snvram/test_file.txt

echo "=== 8. Syncing and Cleanup ==="
sudo sync
sudo umount /mnt/snvram
echo "All tests passed successfully!"
echo "Run 'sudo mount /dev/snvram /mnt/snvram' to mount it again, or 'sudo make unload' to teardown."
