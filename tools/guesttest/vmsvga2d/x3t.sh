#!/bin/sh
# x3t.sh — vmwgfx 떼고 시험 · 끝나면 다시 붙임
echo 0000:01:00.0 > /sys/bus/pci/drivers/vmwgfx/unbind
echo 1 > /sys/bus/pci/devices/0000:01:00.0/enable 2>/dev/null
python3 /root/x3t.py 2> /root/x3err.txt
echo 0000:01:00.0 > /sys/bus/pci/drivers/vmwgfx/bind
sleep 2; clear; cat /root/x3.txt /root/x3err.txt
