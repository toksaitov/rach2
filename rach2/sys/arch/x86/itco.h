/* The Intel version 2 TCO watchdog of ICH9 and Lynx Point-LP. */
#ifndef _ITCO_H_
#define _ITCO_H_

/** Probe once after board_init and paging, in the boot's thread. Register
 * /dev/watchdog only when the chipset and its registers answer: halted, or
 * running for the kernel to feed when firmware left it so or the line has
 * `rach2.itco.arm`. A timer feeds it then until a program opens the device,
 * and the feed stops when the kernel's timers or its threads stop running, so
 * that a kernel stopped by a panic or a hang is reset by the chipset. */
void itco_init(void);

/** Make the thread watchdogd, which feeds a running timer that no program
 * holds, as Linux's kthread worker of that name does. Called with the
 * platform's other threads, when the first program starts; a no-op when no
 * watchdog was registered or the thread runs. */
void itco_thread_start(void);

/** Halt a registered watchdog for an orderly stop. Needs no big lock. */
void itco_shutdown(void);

#endif
