# Rider's backend connection and FIONREAD

[Issue #6594](https://github.com/toksaitov/rach2/issues/6594): on every start of Rider on the Lenovo, within a minute, its frontend read an rd message of length 0 from its loopback connection to the backend, `len > 0: 0`. The frontend's FrontendToBackend thread and its UI thread then blocked, with 152,974 bytes unread in the frontend's socket. A start with `-Djava.net.preferIPv4Stack=true` failed the same way, and another start lost a request of the New Solution dialog without that message.

Rach2 failed `ioctl(FIONREAD)` and `ioctl(TIOCOUTQ)` on an Internet socket with ENOTTY, and Java's `InputStream.available()` on a socket is `FIONREAD`. Rach2 now answers `FIONREAD` (`SIOCINQ`), `TIOCOUTQ` (`SIOCOUTQ`), `SIOCOUTQNSD` and `SIOCATMARK` on AF_INET, AF_INET6 and packet sockets as Linux's tcp_ioctl and udp_ioctl do (`socket_queue_ioctl`, `tcp_queue_bytes`). TCP's stream itself was whole under every load below.

## How the failure breaks rd's framing

JetBrains rd's `SocketWire.kt` reads the socket through `socket.inputStream.buffered()`, a `BufferedInputStream`, whose `read(byte[], int, int)` asks `available()` of the socket's stream after a read that filled less than it asked. Java's `NioSocketImpl.available()` calls `Net.available`, which throws `SocketException: Inappropriate ioctl for device (ioctl FIONREAD failed)` when the ioctl fails. rd takes packages, an int32 length, an int64 sequence number and the bytes, from that stream through `PkgInputStream`, which overrides only `read()`, and reads each message, an int32 length and its bytes, from `PkgInputStream`:

* An exception while it reads a message's length ends the receiving thread, which logs it only at the debug level. The bytes sent after it stay unread in the socket.
* An exception while it reads a message's bytes goes through `java.io.InputStream.read(byte[], int, int)`, which returns the bytes it has and swallows an IOException after the first. The package that `PkgInputStream.read()` was filling is then a new array, partly zeros, with its position at 0. rd reads on from it, so a message takes zeros in place of bytes, the rest of that package stays in the socket to be read as later headers, and a length read from the zeros is the `len > 0: 0` that ends the thread. A message lost this way keeps the framing whole when the bytes read as headers happen to parse.

## The stream test

`tests/musl/tcpwholemusl.c` checks every byte of loopback TCP streams between two processes, as the card asked: IPv4, IPv6 to a mapped IPv4 address and IPv4 to a dual-stack listener; write, send, sendto, sendmsg and writev of 1 byte to 1 MiB, cut into up to eight buffers; read, recv, recvfrom, recvmsg, readv, MSG_PEEK, MSG_WAITALL and FIONREAD followed by a recv of exactly what it gave; blocking, poll and edge-triggered epoll; with readers that pause, small buffers, spinning threads, signals with and without SA_RESTART, fork churn, and a loopback backlog small enough to drop datagrams. Its header lists the options.

It ran on Rach2's x86-64 kernel under KVM on the testing host, QEMU 10.2.1, 4 processors (`-cpu max`) and 2 GiB, from the debug shell of a copy of the test image, on 2026-12-19. The first sixteen runs are of `milestone/92-apps-rdpfix` at 131435bc4, without the fix, and of a version of the test without the FIONREAD read, which that kernel refused; the last four are of the fix, with every read kind and a check of SIOCOUTQ against SIOCOUTQNSD on one write in eight.

| Run | Arguments | Bytes checked | Retransmitted segments |
|---|---|---|---|
| 1 | `-c 8 -t 20` | 12,145,235,042 | |
| 2 | `-c 16 -t 60 -p 10:20 -r -b 4 -s 2` | 22,640,470,167 | |
| 3 | `-c 16 -t 60 -p 30:5 -s 3` | 22,306,875,407 | |
| 4 | `-c 32 -t 60 -b 8 -s 4` | 33,597,178,914 | |
| 5 | `-c 8 -t 60 -r -s 5` | 24,084,249,698 | |
| 6 | `-c 16 -t 60 -p 5:50 -r -b 2 -s 6` | 20,023,177,928 | |
| 7 | `-c 16 -t 45 -g 200 -s 11` | 17,377,406,377 | |
| 8 | `-c 16 -t 45 -f 10 -s 12` | 8,672,072,295 | |
| 9 | `-c 16 -t 45 -g 300 -f 20 -p 10:10 -r -b 2 -s 13` | 10,657,083,470 | |
| 10 | `-c 8 -t 45 -g 100 -n b -s 14` | 16,754,348,745 | |
| 11 | `-c 8 -t 30 -q 4 -s 21` | 9,964,602,469 | 533,652 |
| 12 | `-c 16 -t 30 -q 16 -p 10:10 -r -s 23` | 7,087,454,602 | 132,083 |
| 13 | `-c 8 -t 30 -q 2 -g 300 -s 24` | 2,071,735,124 | 179,740 |
| 14 | `-c 1 -k m -t 150 -s 31` | 77,705,267,979 | |
| 15 | `-c 2 -k 4 -t 150 -s 32` | 78,971,540,545 | |
| 16 | `-c 2 -k md -t 150 -q 8 -s 33` | 50,645,522,779 | 1,437,130 |
| 17 | `-c 16 -t 40 -s 41` | 15,103,077,678 | |
| 18 | `-c 16 -t 40 -q 4 -p 10:10 -r -s 42` | 5,972,649,103 | 343,975 |
| 19 | `-c 16 -t 40 -g 300 -f 20 -b 2 -s 43` | 10,170,868,973 | |
| 20 | `-c 2 -k m -t 60 -s 44` | 30,618,630,771 | |

Every run passed, with `-w 60` beside the arguments shown. Runs 14 to 16 moved more than 4 GiB in each direction of each stream, so every 32-bit sequence number and ring counter wrapped. Runs 11 to 13, 16 and 18 recovered their dropped segments by SACK and timeouts, each with 2,000 to 4,800 timeouts. Runs 17 to 20 made 31,758 to 199,113 FIONREAD reads each, and every recv after one took what it gave, up to the size of the read. The same source passed on the testing host's Linux.

A run with `-q 0`, a backlog of one datagram, printed its first line and nothing more for 900 s while its guest stood idle; the test's watch on stalls, which starts once the connections are made and the writing has ended, did not report. It was not traced.

## The proof in QEMU

`nix/apps/java/RdWire.java` reads framed packages from a loopback connection as rd does, through a `BufferedInputStream` and an InputStream that overrides only `read()`, and checks every message. `nix/apps/java/prove.py`, the installed desktop's Java case, compiles and runs it under Temurin 8 and 25 after its debugger's check. On the desktop disk that `make ARCH=x86_64 nix-desktop-check` builds, booted by `tests/system/installed-desktop/run.sh` with `RACH2_DESKTOP_SEAT=none` and 4 GiB:

* Without the fix, both releases failed: `RDWIRE FAIL: available: java.net.SocketException: Inappropriate ioctl for device (ioctl FIONREAD failed)` under Temurin 8 and the same without the parenthesis under Temurin 25.
* With the fix, both passed: `RDWIRE OK 5000 messages, 86130542 bytes`, and three runs of 20,000 messages, 298,181,751 bytes, under Temurin 25.

## On the Lenovo

On 2026-12-19, 16:40 to 17:10, the Lenovo booted the x86-64 kernel of af9c0737bf, which holds the fix, once, from the release af6bf17e5d with its NixOS root image, and booted back. Each check ran as the account `test`, Rider on a headless labwc desktop with Xwayland, as a remote session's is drawn, for 90 s on the release kernel and 180 s on the trial kernel.

| Check | Release kernel | Trial kernel |
|---|---|---|
| `fcntl.ioctl(s, FIONREAD)` on a TCP socket, in Python | `Inappropriate ioctl for device` | 0 |
| `RdWire` under Temurin 25 | `RDWIRE FAIL: available: ... Inappropriate ioctl for device` | `RDWIRE OK 5000 messages, 86130542 bytes` |
| `RdWire` under Temurin 8 | not run | `RDWIRE OK 5000 messages, 86130542 bytes` |
| Rider's frontend and backend connection, `ss -tnp` twice 10 s apart | Recv-Q 0 | Recv-Q 0 |
| `len > 0` in `idea.log`, `Inappropriate ioctl` in Rider's logs | none | none |

Rider in an account that has never run it stops at JetBrains' User Agreement, whose acceptance is the owner's, and before activation. Its frontend and backend exchange little there, so neither kernel broke the connection in that time; the fault and its fix show in `RdWire`, which reads as rd does.

## Left

The New Solution dialog's .NET Console solution, over the remote desktop, needs the owner's accepted and activated Rider. It moves to the owner's sitting.
