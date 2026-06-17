# =============================================================================
# Makefile — smart_nvram kernel module
#
# Usage:
#   make              — build against the running kernel (6.8+)
#   make KDIR=...     — build against a specific kernel source tree
#   make clean        — remove build artefacts
#   make help         — print this help
#
# Linux notes:
#   • No special flags needed — the VERSION_CODE guard in smart_nvram.c
#     selects the correct blk_mq_alloc_disk() call automatically.
#   • <linux/filp.h> is gone; the source uses <linux/fs.h> only.
#   • blk_cleanup_queue() is gone; cleanup uses del_gendisk + put_disk.
# =============================================================================

# Object file list — add more .o here if you split into multiple .c files
obj-m := smart_nvram.o

# Kernel build directory (default: headers for the running kernel)
KDIR ?= /lib/modules/$(shell uname -r)/build

# Where we are (the module source directory)
PWD := $(shell pwd)

# ---------------------------------------------------------------------------
# Primary targets
# ---------------------------------------------------------------------------

.PHONY: all clean help load unload reload status test-write test-read \
        load-small load-fault

all:
	$(MAKE) -C $(KDIR) M=$(PWD) modules

clean:
	$(MAKE) -C $(KDIR) M=$(PWD) clean
	rm -f *.o *.ko *.mod *.mod.c .*.cmd modules.order Module.symvers

# ---------------------------------------------------------------------------
# Convenience targets (require root; use sudo make load etc.)
# ---------------------------------------------------------------------------

MODULE  := smart_nvram
DEVICE  := /dev/snvram
IMG     := /tmp/nvram_data.img

# Load the module with default parameters (64 MiB)
load: all
	@echo ">>> Loading $(MODULE).ko"
	sudo insmod $(MODULE).ko
	@echo ">>> Device should appear as $(DEVICE)"
	@ls -la $(DEVICE) 2>/dev/null || echo "  (device not yet visible — check dmesg)"

# Load with a smaller 16 MiB device for quick testing
load-small: all
	@echo ">>> Loading $(MODULE).ko (16 MiB)"
	sudo insmod $(MODULE).ko capacity_mb=16
	@ls -la $(DEVICE) 2>/dev/null || true

# Load with fault injection enabled (stops mid-write on purpose)
load-fault: all
	@echo ">>> Loading $(MODULE).ko with fault_inject=1"
	sudo insmod $(MODULE).ko fault_inject=1
	@ls -la $(DEVICE) 2>/dev/null || true

unload:
	@echo ">>> Unloading $(MODULE)"
	-sudo umount /mnt/snvram 2>/dev/null || true
	sudo rmmod $(MODULE)
	@echo ">>> Saved state to $(IMG)"

reload: unload load-small

# Show kernel messages from our driver
status:
	@echo "=== dmesg (last 40 lines) ==="
	dmesg | tail -40
	@echo ""
	@echo "=== Module info ==="
	lsmod | grep $(MODULE) || echo "(not loaded)"
	@echo ""
	@echo "=== Block device ==="
	ls -la $(DEVICE) 2>/dev/null || echo "(not present)"
	@echo ""
	@echo "=== Parameters ==="
	cat /sys/module/$(MODULE)/parameters/* 2>/dev/null | head -20 || true

# Quick write test using dd
test-write:
	@echo ">>> Writing 4KB test pattern to $(DEVICE)"
	echo "SMART_NVRAM_TEST_DATA_BLOCK_01" | sudo dd of=$(DEVICE) bs=4096 count=1 \
	    conv=notrunc status=progress

# Quick read test
test-read:
	@echo ">>> Reading 4KB from $(DEVICE)"
	sudo dd if=$(DEVICE) bs=4096 count=1 2>/dev/null | strings | head

help:
	@echo ""
	@echo "  make            — build the kernel module"
	@echo "  make clean      — remove build artefacts"
	@echo "  make load       — insmod with defaults (64 MiB)"
	@echo "  make load-small — insmod with 16 MiB (faster test)"
	@echo "  make load-fault — insmod with fault injection ON"
	@echo "  make unload     — rmmod (saves state to $(IMG))"
	@echo "  make reload     — unload then load-small"
	@echo "  make status     — show dmesg + device info"
	@echo "  make test-write — write 4KB test block"
	@echo "  make test-read  — read 4KB back"
	@echo ""
	@echo "  Override kernel dir:  make KDIR=/path/to/kernel/build"
	@echo ""
