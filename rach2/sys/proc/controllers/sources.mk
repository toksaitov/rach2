# sys/proc/controllers/sources.mk: the cgroup controllers: memory, processes,
# CPU and the freezer, for rach2/sources.mk, which every architecture
# compiles.

CONTROLLERS_C_SRC = sys/proc/controllers/controllers.c sys/proc/controllers/pids.c sys/proc/controllers/memory.c sys/proc/controllers/cpu.c sys/proc/controllers/freezer.c
