# sys/fs/overlay/sources.mk: the overlay file system, for rach2/sources.mk,
# which every architecture compiles.

OVERLAY_C_SRC = sys/fs/overlay/overlay.c \
    sys/fs/overlay/copy.c \
    sys/fs/overlay/listing.c \
    sys/fs/overlay/names.c \
    sys/fs/overlay/nodes.c
