# FreeRDP

FreeRDP is a free implementation of Microsoft's Remote Desktop Protocol: its server library speaks the protocol, TLS and NLA, and carries the virtual channels, and its codec library encodes the graphics pipeline's H.264, Progressive and Planar frames. Rach2's RDP server, [rdp/](../../rdp/Readme.md), is built on it, and OpenH264 gives it H.264 in software. The build is for the Linux host that runs the server, not for Rach2's own userland, and has FreeRDP's client library too, for the tests' headless client.

## Sources and license

`freerdp-3.34.2.tar.gz` is the release from <https://github.com/FreeRDP/FreeRDP/releases>, and `openh264-2.7.0.tar.gz` the tag `v2.7.0` from <https://github.com/cisco/openh264>. Both are pinned in [vendor/gnu/sources-extra.txt](../gnu/sources-extra.txt), whose `fetch.sh` downloads each once and checks its SHA-256: `190007b45a08cccc9a46cd1f792e7e67680a2c545398a3a9a3e99b142e64ba94` for FreeRDP, `5178775c8b440073e70920e97d195efff721c0e56d0a78cc82c919e95d54924d` for OpenH264. FreeRDP is under the Apache License 2.0 and OpenH264 under the two-clause BSD license, each in the `LICENSE` of its tarball.

## Local changes

[`ntlm-session-key.patch`](ntlm-session-key.patch) lets a server check an NTLMv2 response in another process. FreeRDP's NTLM server needs the user's NT hash, from a SAM file or from a callback, inside the process that speaks to the client. The patch adds a third way: `SspiNtlmSessionKeyCallback`, a member of `freerdp_peer`, receives the user's name and domain, the server's challenge with the client's blob, and the client's NTProofStr, and returns the session base key or a refusal. WinPR's NTLM module calls it in place of computing the response itself (`ntlm_server_check_v2_response()` in `ntlm_compute.c`), CredSSP passes it from the peer to WinPR's NTLM settings (`credssp_auth.c`), and `sspi.h` and `sspi_winpr.c` carry it in `SEC_WINPR_NTLM_SETTINGS_V2`. `rdpd` keeps the verifiers and answers the callback, so that a connection's process never holds one; [rdp/'s Readme](../../rdp/Readme.md#design) describes it.

[`ntlm-negotiate-flags.patch`](ntlm-negotiate-flags.patch) lets a client sign in that does not ask for the server's name, as Jump Desktop does. WinPR's NTLM server refused a NEGOTIATE_MESSAGE without `NTLMSSP_REQUEST_TARGET`, which MS-NLMP leaves to the client, and the connection ended before any password was checked. The patch has `ntlm_read_NegotiateMessage()` in `ntlm_message.c` require only `NTLMSSP_NEGOTIATE_NTLM` and `NTLMSSP_NEGOTIATE_UNICODE`; the server's CHALLENGE_MESSAGE carries its target info either way, and its name only when the client asks. Unicode stays required, although MS-NLMP lets a client choose OEM instead, since the server reads every name of the AUTHENTICATE_MESSAGE as UTF-16.

[`openh264-skip.patch`](openh264-skip.patch) keeps what a skipped picture changed. To hold its bit rate OpenH264 may skip the picture after one that took too many bits. `avc420_compress()` and `avc444_compress()` expect a coder to say so in `compressDropped` and to skip nothing while `compressDropDisabled` is set, as each view of an AVC444 frame needs, but the OpenH264 coder did neither: it returned a skipped picture as a coded one of no bytes. The patch has `h264_openh264.c` do both, so that AVC420 returns 2 for a skipped picture, whose damage then comes again, and AVC444 always codes both views.

[`channel-length.patch`](channel-length.patch) lets a client send a message of several chunks on a static channel, such as a clipboard text of over 800 characters. The server's `WTSProcessChannelData()` gave each chunk's header the chunk's own length, and `ChannelPduTracker_poll()`, which joins the chunks, takes it for the whole message's and refuses a last chunk that is shorter, upon which the clipboard's thread ends.

[`avc444v2-width.patch`](avc444v2-width.patch) gives AVC444v2 its right colours at a width that is not a multiple of 32, such as 1366 or 1360. The second picture of a frame holds U in its left half and V in its right, and clients look for V at half the width rounded up to 32, where Windows servers put it; `avc444_compress()` put it at half the width itself. The patch codes both pictures at the rounded width and repeats each row's last pixel beyond the frame. It is FreeRDP's own commit `e4fb0c7200`, merged after 3.34.2, without its tests.

[`udp-offer.patch`](udp-offer.patch) lets another process own the UDP port. A server built on 3.34 offers its clients a tunnel over RDP-UDP2, but only through the library's own listener, which takes the datagrams of every client inside the process that binds the port, while each client here has a process of its own. The library already relays a tunnel through a socket inside; the patch gives that to the program: `Offer`, a new member of `FreeRDP_UdpPeerCallbacks`, receives the hash of the cookie that the client repeats in its first datagram and returns a message socket on which the tunnel's datagrams come and go, or -1 to stay on TCP. With `Offer` set, a client that cannot move its channels by Soft-Sync is not asked to open a tunnel at all; the library would ask, answer nothing, and leave the client trying for three seconds. `freerdp_server_get_channel_transport()` is new, and says which transport a dynamic channel uses each way. [rdp/'s Readme](../../rdp/Readme.md#udp) describes the process that owns the port.

FreeRDP's AVC444 encoder leaves a chroma-only frame in the second stream; the server swaps the streams itself, and the index of [faults in other projects' code](../../dev-log/upstream.md) records the fault.

## Building

```
make -C rdp freerdp
```

[`build_freerdp.sh`](build_freerdp.sh) builds OpenH264 without assembly, then FreeRDP with CMake and Ninja: the server library and its channels, the client library without a window, WinPR, OpenSSL for TLS and OpenH264 for H.264, its RDP-UDP transport for both, and no sound system, FFmpeg, ICU, Kerberos or smart card. The host needs a C and C++ compiler, CMake, Ninja, pkg-config, and OpenSSL's and zlib's headers. The work trees are under `build/vendor-work/freerdp/`, and the libraries, headers and tools are staged under `build/vendor/freerdp/`, each library finding the others by its run path. The stamp `build/vendor/freerdp/.stamp` depends on the script, the patches and the pins. A build takes about 15 seconds on the testing host's 32 cores.

## Updating

Change the pins in `sources-extra.txt` and the versions in the script, leave out `avc444v2-width.patch` once the release has its commit, and `ntlm-negotiate-flags.patch` once its NTLM server takes a NEGOTIATE_MESSAGE without `NTLMSSP_REQUEST_TARGET`, apply the other patches to the new release and refresh them with `diff` from a pristine tree, check that the shadow server's and `avc444_compress()`'s handling of LC 2 still need the server's swap, and build. The hunks of `ntlm-session-key.patch` follow FreeRDP's own NTLM code, so a release that changes `ntlm_compute.c` needs them read again.

## Limits

OpenH264 built from source carries no patent license of Cisco's, which covers only Cisco's own binaries.

The build is for Linux on x86-64 and has not run elsewhere.
