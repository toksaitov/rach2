# sys/network/filter/sources.mk: packet filtering through nftables, for
# rach2/sources.mk, which every architecture compiles.

FILTER_C_SRC = \
    sys/network/filter/filter.c \
    sys/network/filter/nfexpr.c \
    sys/network/filter/nfnetlink.c \
    sys/network/filter/nfset.c \
    sys/network/filter/nftables.c
