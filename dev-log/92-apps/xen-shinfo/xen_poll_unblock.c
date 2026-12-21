/*
 * xen_poll_unblock: a vCPU halted in SCHEDOP_poll ends its poll when the
 * Xen timer expires while the shared info is not active, as Linux's
 * xen_timer_callback raises KVM_REQ_UNBLOCK on -EWOULDBLOCK, though the
 * timer's event is then dropped. Exit 0 when the poll ends; 1 when the
 * vCPU is still halted 5 s after the timer, which SIGALRM ends.
 */
// SPDX-License-Identifier: GPL-2.0-only
#include "test_util.h"
#include "kvm_util.h"
#include "processor.h"

#include <pthread.h>
#include <signal.h>
#include <time.h>
#include <unistd.h>

#define SHINFO_GPA	0xc0000000ULL
#define SHINFO_SLOT	10
#define VCPU_INFO_GPA	(SHINFO_GPA + 0x40)
#define XEN_HYPERCALL_MSR 0x40000000
#define EVTCHN_VECTOR	0x10
#define EVTCHN_TIMER	13
#define __HYPERVISOR_sched_op 29
#define SCHEDOP_poll	3

struct sched_poll {
	u32 *ports;
	unsigned int nr_ports;
	u64 timeout;
};

static struct kvm_vm *vm;

static void evtchn_handler(struct ex_regs *regs)
{
	/* The upcall would mean the dropped timer was delivered after all. */
	GUEST_SYNC(3);
}

static void guest_code(void)
{
	u32 port = 0;
	struct sched_poll p = { .ports = &port, .nr_ports = 1, .timeout = 0 };

	__asm__ __volatile__("sti; nop");
	GUEST_SYNC(1);
	/* Port 0 is not pending: the poll halts until something ends it. */
	xen_hypercall(__HYPERVISOR_sched_op, SCHEDOP_poll, &p);
	GUEST_SYNC(2);
	GUEST_DONE();
}

static void *switch_off(void *arg)
{
	struct kvm_xen_hvm_attr off = {
		.type = KVM_XEN_ATTR_TYPE_SHARED_INFO,
		.u.shared_info.gfn = KVM_XEN_INVALID_GFN,
	};

	usleep(200000);
	vm_ioctl(vm, KVM_XEN_HVM_SET_ATTR, &off);
	printf("xen_poll_unblock: shared info switched off\n");
	return NULL;
}

static void on_alarm(int sig)
{
}

int main(int argc, char *argv[])
{
	struct kvm_vcpu *vcpu;
	struct ucall uc;
	struct kvm_clock_data clock;
	struct sigaction sa = { .sa_handler = on_alarm };
	pthread_t thread;
	int xen_caps, ret;

	setvbuf(stdout, NULL, _IOLBF, 0);
	xen_caps = kvm_check_cap(KVM_CAP_XEN_HVM);
	TEST_REQUIRE(xen_caps & KVM_XEN_HVM_CONFIG_EVTCHN_SEND);

	vm = vm_create_with_one_vcpu(&vcpu, guest_code);
	vm_userspace_mem_region_add(vm, VM_MEM_SRC_ANONYMOUS, SHINFO_GPA, SHINFO_SLOT, 2, 0);
	virt_map(vm, SHINFO_GPA, SHINFO_GPA, 2);

	struct kvm_xen_hvm_config hvmc = {
		.flags = KVM_XEN_HVM_CONFIG_INTERCEPT_HCALL | KVM_XEN_HVM_CONFIG_EVTCHN_SEND,
		.msr = XEN_HYPERCALL_MSR,
	};
	vm_ioctl(vm, KVM_XEN_HVM_CONFIG, &hvmc);

	struct kvm_xen_hvm_attr lm = {
		.type = KVM_XEN_ATTR_TYPE_LONG_MODE,
		.u.long_mode = 1,
	};
	vm_ioctl(vm, KVM_XEN_HVM_SET_ATTR, &lm);

	struct kvm_xen_hvm_attr ha = {
		.type = KVM_XEN_ATTR_TYPE_SHARED_INFO,
		.u.shared_info.gfn = SHINFO_GPA / PAGE_SIZE,
	};
	vm_ioctl(vm, KVM_XEN_HVM_SET_ATTR, &ha);

	struct kvm_xen_vcpu_attr vi = {
		.type = KVM_XEN_VCPU_ATTR_TYPE_VCPU_INFO,
		.u.gpa = VCPU_INFO_GPA,
	};
	vcpu_ioctl(vcpu, KVM_XEN_VCPU_SET_ATTR, &vi);

	struct kvm_xen_hvm_attr vec = {
		.type = KVM_XEN_ATTR_TYPE_UPCALL_VECTOR,
		.u.vector = EVTCHN_VECTOR,
	};
	vm_ioctl(vm, KVM_XEN_HVM_SET_ATTR, &vec);
	vm_install_exception_handler(vm, EVTCHN_VECTOR, evtchn_handler);

	struct kvm_xen_vcpu_attr tmr = {
		.type = KVM_XEN_VCPU_ATTR_TYPE_TIMER,
		.u.timer.port = EVTCHN_TIMER,
		.u.timer.priority = KVM_IRQ_ROUTING_XEN_EVTCHN_PRIO_2LEVEL,
		.u.timer.expires_ns = 0,
	};
	vcpu_ioctl(vcpu, KVM_XEN_VCPU_SET_ATTR, &tmr);

	vcpu_run(vcpu);
	TEST_ASSERT_KVM_EXIT_REASON(vcpu, KVM_EXIT_IO);
	TEST_ASSERT(get_ucall(vcpu, &uc) == UCALL_SYNC && uc.args[1] == 1, "expected the first sync");

	/* The timer expires 500 ms on, 300 ms after the shared info goes. */
	vm_ioctl(vm, KVM_GET_CLOCK, &clock);
	tmr.u.timer.expires_ns = clock.clock + 500000000ULL;
	vcpu_ioctl(vcpu, KVM_XEN_VCPU_SET_ATTR, &tmr);
	ret = pthread_create(&thread, NULL, switch_off, NULL);
	TEST_ASSERT(ret == 0, "pthread_create() failed: %s", strerror(ret));

	sigaction(SIGALRM, &sa, NULL);
	alarm(5);
	ret = __vcpu_run(vcpu);
	alarm(0);
	pthread_join(thread, NULL);
	if (ret == -1 && errno == EINTR) {
		vcpu_ioctl(vcpu, KVM_XEN_VCPU_GET_ATTR, &tmr);
		printf("xen_poll_unblock: result: fail: the vCPU is still halted in its poll 4.5 s after the timer, timer expires_ns %llu\n",
		       (unsigned long long)tmr.u.timer.expires_ns);
		return 1;
	}
	TEST_ASSERT(!ret, "KVM_RUN failed: %d errno %d", ret, errno);
	TEST_ASSERT_KVM_EXIT_REASON(vcpu, KVM_EXIT_IO);
	ret = get_ucall(vcpu, &uc);
	TEST_ASSERT(ret == UCALL_SYNC, "unexpected ucall %d", ret);
	vcpu_ioctl(vcpu, KVM_XEN_VCPU_GET_ATTR, &tmr);
	printf("xen_poll_unblock: result: pass: the poll ended (sync %lu), timer expires_ns %llu\n",
	       (unsigned long)uc.args[1], (unsigned long long)tmr.u.timer.expires_ns);
	kvm_vm_free(vm);
	return 0;
}
