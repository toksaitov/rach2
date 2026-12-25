# A node's lock inside a handle

No call may wait for a node's lock with a handle open: the lock's holder may wait for a commit, and the commit for the handle. This is the proof that the lock checker sees such a call in each of the ways into the driver, and that the driver has none.

* **The load** is `locks` of `tests/run ext4cut`: one process makes a call, a second holds the lock of the same file or directory and wants a handle, and a third has the journal commit all the time. It makes the 14 calls that enter the driver, an exchange, a change of an attribute, a last close that frees a file, and a sync that stores an inode. The process has the name of its call.
* **[`wrong.patch`](lock-order/wrong.patch)** makes a test kernel of the checker's (`make rach2-lockdep`). For the process named by `wrong=` it opens the handle too early: where the VFS takes the node's lock, or where the driver admits a call whose child it locks itself.
* **[`order.py`](lock-order/order.py)** boots each way once, some 15 seconds for all.

On 25 December, 5fbbc29caf with the patch, on x86-64 and i686 alike:

| Way | The handle opened | The checker | The guest |
|---|---|---|---|
| `chmod`, `write`, `unlink`, `unlink` of no name, `rename`, `link`, exchange, attribute | before the VFS's lock | reports it | hangs |
| `ftruncate`, `fallocate` | before the VFS's lock | reports it | goes on: the truncation is refused for want of room in the shared handle |
| `create`, `O_TMPFILE`, `mkdir`, `symlink`, `mknod` | before the new node's lock | reports it | goes on, since nobody else can hold that lock |
| `rmdir`, last close, sync | before the lock of the node that goes or is stored | reports it | goes on |

Without the patch both kernels end all 18 ways with no report, and `rach2-ext3-locks` passes on them.

* **The mark of an error** takes no node's lock. It is stored by a thread of its own (`error_store`), since the caller may have a handle open, and only the call that closes the journal waits for that thread.
* **A page fault inside a write** cannot meet a handle: `user_refault` lets nothing go while the process has one open, since a handle counts in `file_locks`, and the write ends short; the call brings the page in and goes on with the rest.
