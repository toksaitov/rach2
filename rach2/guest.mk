# Build the Rach2 kernel on Rach2 itself.
#
# This is the POSIX makefile pdpmake reads in the guest, driving the staged
# tcc through its /bin/cc name, spelt out because a system with GCC, the GNU
# root among them, has another cc first on its path; the GNU Makefile beside
# it stays the host build and pdpmake cannot read it. Both include
# sources.mk, so one file lists the kernel sources for the two builds and
# they cannot drift apart.
#
# The link reads the object list from kernel.objs, a response file, which keeps
# the link line short however many objects there are. The response file is
# written by one builtin printf (no execve) into a temporary file renamed only
# after every line landed, so a printf that failed part way cannot leave a
# shorter list that a retry would treat as current. OBJS keeps the
# architecture's loader.o first: the multiboot header is in it and the
# linker keeps input order, so the header stays inside the first 8192 bytes of
# the kernel where the loaders search for it. The architecture's list gives
# the flags of the compile and of the link (ARCH_TCC_CFLAGS, ARCH_TCC_LDFLAGS):
# the i686 kernel's text address, or the x86-64 kernel's linker script.
# /lib/tcc/libtcc1.a supplies the helper routines tcc calls where gcc emits the
# code inline, the 64-bit arithmetic on i686 and va_arg on x86-64; -nostdlib
# keeps the C library and its startup files out of a kernel that must not have
# them.
#
# Run from a writable copy of this tree: make -f guest.mk
#
# KEXTRA adds flags to every compile, as the host Makefile's does: on x86-64,
# `make -f guest.mk KEXTRA=-DRACH2_IA32=0` builds the kernel without the i386
# ABI, as the host's `make IA32=0` does, from the same list of sources.

KCC = /bin/cc
KEXTRA =
KCFLAGS = -Wall -Wunsupported -nostdlib $(ACPI_TCC_CFLAGS) $(ARCH_TCC_CFLAGS) $(KEXTRA)

# ACPICA's core (sys/acpi/sources.mk), which the image stages beside the
# kernel's sources as the archive vendor/acpica.tar.bz2, made by
# vendor/acpica/build_acpica.sh. The kernel's first prerequisite unpacks it
# into vendor/acpica, with the time of unpacking and the user's ownership, so
# that pdpmake, which takes its prerequisites in order, finds every source
# before it infers how to make an object. A POSIX makefile has one rule for
# every .c, so the flags ACPICA needs, __RACH2__ for its platform header and
# the two directories of headers, are every file's; the kernel's own files
# include no header by those names.
ACPICA = vendor/acpica
ACPI_TCC_CFLAGS = -D__RACH2__ -Isys/acpi -I$(ACPICA)/include

# The architecture of the staged TinyCC, the class of /bin/cc's ELF header,
# whose directory under sys/arch/ sources.mk takes the processor's files
# from. It is the system's and not the kernel's that `uname -m` names, which
# for an i686 system on the x86-64 kernel is x86_64, as on Linux.
ARCH != od -An -tx1 -j4 -N1 /bin/cc | sed -e 's/^ *01$$/i686/' -e 's/^ *02$$/x86_64/'

include sources.mk

# The source lists of the parts that register themselves (sys/component.h),
# which sources.mk includes.
COMPONENT_MKS = sys/proc/cgroup/sources.mk sys/fs/cgroup2/sources.mk sys/proc/controllers/sources.mk sys/proc/device-bpf/sources.mk sys/fs/fuse/sources.mk sys/fs/virtiofs/sources.mk sys/fs/overlay/sources.mk sys/network/veth/sources.mk sys/network/bridge/sources.mk sys/network/filter/sources.mk sys/network/conntrack/sources.mk sys/network/nat/sources.mk sys/io/uring/sources.mk

OBJS = $(ASM_SRC:.s=.o) $(C_SRC:.c=.o) $(ACPICA_C_SRC:.c=.o)

# The link lands in kernel.new and is renamed only on success, so a failed
# link cannot leave a newer partial kernel that the next make treats as
# current. The structural check runs on the host, after extraction.
kernel: $(ACPICA)/.unpacked $(OBJS) kernel.objs
	$(KCC) -static -nostdlib -o kernel.new @kernel.objs $(ARCH_TCC_LDFLAGS) /lib/tcc/libtcc1.a
	mv kernel.new kernel

$(ACPICA)/.unpacked: $(ACPICA).tar.bz2
	rm -rf $(ACPICA)
	mkdir $(ACPICA)
	tar -xmojf $(ACPICA).tar.bz2 -C $(ACPICA)
	touch $@

kernel.objs: guest.mk sources.mk sys/arch/$(ARCH)/sources.mk sys/arch/x86/sources.mk sys/acpi/sources.mk sys/drm/sources.mk sys/drm/pc.mk sys/drm/i915/sources.mk sys/dmabuf/sources.mk sys/virtio/sources.mk sys/arch/x86/iommu/sources.mk $(COMPONENT_MKS)
	printf '%s\n' $(OBJS) > kernel.objs.new
	mv kernel.objs.new kernel.objs

.SUFFIXES: .o .c .s

.c.o:
	$(KCC) $(KCFLAGS) -c -o $@ $<

.s.o:
	$(KCC) -c -o $@ $<

clean:
	rm -f $(OBJS) kernel.objs kernel.objs.new kernel.new kernel
	rm -rf $(ACPICA)
