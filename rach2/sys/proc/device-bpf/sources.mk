# sys/proc/device-bpf/sources.mk: the BPF programs of a cgroup's device rules,
# which the device hook asks, for rach2/sources.mk, which every architecture
# compiles.

DEVICE_BPF_C_SRC = sys/proc/device-bpf/bpf.c sys/proc/device-bpf/prog.c
