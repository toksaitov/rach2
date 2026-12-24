"""Judge a volume in its partition, in the guest: clean, and its list the one
that the move began with, or the new volume's, when one is named."""

import os

import voljob


def run(job):
    """The volume on the disk `old` against the list job["list"]."""
    device = voljob.disk("old")
    voljob.judge(device)
    if not job["list"]:
        return
    with voljob.mounted(device, "/old", voljob.READ) as where:
        listed = voljob.listed(where, "partition.list")
    voljob.same("/notes/" + job["list"], listed)
    os.unlink(listed)
