#pragma once
#include <stdint.h>

/*
 * Take over the DWC3 that ABL leaves powered (device mode, halted) and act
 * as a fastboot device until a command ends the loop. Returns 0 if USB
 * could not start, USB_REBOOT, or USB_BOOT with the staged payload in
 * *addr / *len (the controller is stopped then: XNU must not see it run).
 */
#define USB_REBOOT	1
#define USB_BOOT	2
int usb_fastboot(uint64_t dtb, uint64_t *addr, uint64_t *len);
