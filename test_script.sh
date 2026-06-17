#!/bin/bash
sudo make reload
sudo dd if=/dev/zero of=/dev/snvram bs=8192 count=1
sudo dd if=/dev/snvram bs=8192 count=1 | hexdump -C
