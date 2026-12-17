/* Limits shared by the loader's copy, the kernel and the menu writers. */
#ifndef _BOOTLINE_H_
#define _BOOTLINE_H_

#define KERNEL_LINE_MAX  1022
/* The record keeps one more byte to detect a cut, plus the terminator. */
#define BOOT_CMDLINE_MAX (KERNEL_LINE_MAX + 2)

#endif /* _BOOTLINE_H_ */
