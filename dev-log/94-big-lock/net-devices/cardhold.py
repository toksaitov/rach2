"""cardhold.py TREE: give the e1000, the card QEMU has, a `counters` that takes
2 ms, as the RTL8168's tally may, so that a second reader sleeps meanwhile."""
import sys

path = sys.argv[1] + "/rach2/sys/network/driver/e1000.c"
text = open(path).read()
head = "/* The card's entry in the driver table. `counters` is NULL"
body = """static int e1000_op_counters(void *dev, struct netdev_counters *out)
{
    (void)dev;
    (void)out;
    k_udelay(2000);
    return 1;
}

"""
tail = "                                        e1000_op_print_info,\n                                        0,\n"
assert text.count(head) == 1 and text.count(tail) == 1
text = text.replace(head, body + head)
text = text.replace(tail, tail.replace("  0,\n", "  e1000_op_counters,\n"))
if "udelay.h" not in text:
    text = text.replace('#include "../../pci.h"\n', '#include "../../pci.h"\n#include "../../udelay.h"\n', 1)
open(path, "w").write(text)
