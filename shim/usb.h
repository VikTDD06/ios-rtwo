#pragma once
#include <stdint.h>

/*
 * Take over the DWC3 that ABL leaves powered (device mode, halted) and act
 * as a fastboot device until told to stop. Returns only on reboot (never)
 * or when a command asks to leave the loop; 0 if USB could not start.
 */
int usb_fastboot(uint64_t dtb);
