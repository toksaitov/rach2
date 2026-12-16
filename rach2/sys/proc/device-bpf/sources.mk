# sys/proc/device-bpf/sources.mk: the BPF programs of a cgroup's device rules
# and packet filters, which the device and packet policies run, for
# rach2/sources.mk, which every architecture compiles.

DEVICE_BPF_C_SRC = sys/proc/device-bpf/bpf.c sys/proc/device-bpf/prog.c \
	sys/proc/device-bpf/run.c sys/proc/device-bpf/map.c
