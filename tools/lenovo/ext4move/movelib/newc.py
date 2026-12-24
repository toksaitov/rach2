"""The cpio form in which Linux takes its RAM root, as far as it is needed."""

import stat


class Archive:
    """Writes files to a stream as a cpio archive of the form "newc". Several
    archives one after the other are one root, the later files over the
    earlier ones."""

    def __init__(self, stream):
        self.stream = stream
        self.inode = 0
        self.made = {"/"}

    def put(self, path, mode, data):
        self.inode += 1
        name = path.lstrip("/").encode() + b"\0"
        fields = (self.inode, mode, 0, 0, 1, 0, len(data), 0, 0, 0, 0, len(name), 0)
        head = b"070701" + b"".join(b"%08x" % f for f in fields) + name
        self.stream.write(head + bytes(-len(head) % 4) + data + bytes(-len(data) % 4))

    def parents(self, path):
        above = path.rsplit("/", 1)[0] or "/"
        if above not in self.made:
            self.directory(above)

    def directory(self, path):
        if path not in self.made:
            self.parents(path)
            self.made.add(path)
            self.put(path, stat.S_IFDIR | 0o755, b"")

    def file(self, path, data, mode=0o644):
        self.parents(path)
        self.put(path, stat.S_IFREG | mode, data)

    def link(self, path, text):
        self.parents(path)
        self.put(path, stat.S_IFLNK | 0o777, text.encode())

    def end(self):
        self.put("TRAILER!!!", 0, b"")
