"""Report nearest-rank percentiles and copy counts from one encodebench CSV."""

import csv
import math
import sys


def quantiles(rows, field):
    """Return median, p95 and p99 over present samples of one stage."""
    values = sorted(int(row[field]) for row in rows if int(row[field]) >= 0)
    if not values:
        return "unavailable"
    return "/".join(str(values[math.ceil(len(values) * p / 100) - 1]) for p in (50, 95, 99))


def summarize(path):
    """Report one row for each source, encoder and output geometry in path."""
    with open(path, newline="", encoding="ascii") as stream:
        groups = {}
        for row in csv.DictReader(stream):
            key = tuple(row[field] for field in ("encoder", "source", "width", "height"))
            groups.setdefault(key, []).append(row)
    print(path)
    for (encoder, source, width, height), rows in groups.items():
        print(f"  {encoder} {source} {width}x{height} {len(rows)} pictures")
        for field in ("capture_us", "convert_us", "encode_us", "sink_us"):
            print(f"    {field} median/p95/p99: {quantiles(rows, field)}")
        for field in ("download_bytes", "upload_bytes", "bitstream_bytes"):
            print(f"    {field}: {sum(int(row[field]) for row in rows)}")


if __name__ == "__main__":
    if len(sys.argv) < 2:
        sys.exit("usage: summary.py encodebench.csv [...]")
    for argument in sys.argv[1:]:
        summarize(argument)
