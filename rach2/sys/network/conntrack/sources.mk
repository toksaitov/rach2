# sys/network/conntrack/sources.mk: connection tracking, which filtering and
# address translation ask, for rach2/sources.mk, which every architecture
# compiles.

CONNTRACK_C_SRC = \
    sys/network/conntrack/conntrack.c \
    sys/network/conntrack/ctnetlink.c \
    sys/network/conntrack/packet.c
