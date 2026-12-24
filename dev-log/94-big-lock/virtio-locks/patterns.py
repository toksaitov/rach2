# patterns.py IMAGE K: write the pattern that diskrace.c reads to blocks 3000 to
# 3063 of the image of its disk K.
import struct, sys
k = int(sys.argv[2])
with open(sys.argv[1], 'r+b') as f:
    f.seek(3000 * 4096)
    for block in range(3000, 3064):
        f.write(struct.pack('<1024I', *(((k + 1) << 28) | (block << 12) | i for i in range(1024))))
