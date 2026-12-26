/* shake.c: a library to preload in QEMU, which changes the protection of the
 * guest's memory every SHAKE microseconds, from 3 s after the first
 * processor is made, so that KVM drops the guest's nested page tables again
 * and again and any access of the guest may fault in them. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <linux/kvm.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

static void *memory; /* the largest region given to KVM, the guest's memory */
static size_t memory_size;

/** Let the memory be executed, and forbid it again, for ever. */
static void *shake(void *unused)
{
    unsigned us = (unsigned)atoi(getenv("SHAKE"));

    (void)unused;
    sleep(3);
    fprintf(stderr, "shake: %zu MiB every %u us\n", memory_size >> 20, us);
    for (;;) {
        mprotect(memory, memory_size, PROT_READ | PROT_WRITE | PROT_EXEC);
        usleep(us);
        mprotect(memory, memory_size, PROT_READ | PROT_WRITE);
        usleep(us);
    }
    return NULL;
}

/** The C library's ioctl, which also learns the guest's memory and starts the
 * shaking at the first processor. */
int ioctl(int fd, unsigned long request, ...)
{
    static int (*real)(int, unsigned long, void *);
    static int started;
    pthread_t thread;
    va_list ap;
    void *arg;

    va_start(ap, request);
    arg = va_arg(ap, void *);
    va_end(ap);
    if (real == NULL) {
        real = (int (*)(int, unsigned long, void *))dlsym(RTLD_NEXT, "ioctl");
    }
    if (request == KVM_SET_USER_MEMORY_REGION || request == KVM_SET_USER_MEMORY_REGION2) {
        struct kvm_userspace_memory_region *r = arg;

        if (r->memory_size > memory_size) {
            memory_size = r->memory_size;
            memory = (void *)(size_t)r->userspace_addr;
        }
    }
    if (request == KVM_CREATE_VCPU && !started && getenv("SHAKE") != NULL) {
        started = 1;
        pthread_create(&thread, NULL, shake, NULL);
    }
    return real(fd, request, arg);
}
