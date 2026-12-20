# Measuring a remote desktop

`rdp/measure/` measures what the user of a remote desktop sees: how long after a key or a pointer's move the right picture appears, how many different frames a motion shows, how long the picture stands still, and how soon text is sharp again when the motion ends. `rdp-measure` is an RDP client with no window, built on FreeRDP. It sends the input itself and reads every picture as it is decoded, so it measures Windows, Rach2 or any other RDP server in the same way and asks nothing of the server but a program to look at.

## Use

`rdp-measure [OPTION ...] WORKLOAD -- FREERDP-OPTION...` connects, runs one workload, prints its figures and disconnects. What follows `--` goes to FreeRDP as `xfreerdp` takes it: `/v:HOST`, `/u:USER`, `/size:1366x768`, `/gfx:AVC420`, `/cert:tofu`. Leave the password out, and it is asked for on the terminal.

| Workload | What the remote desktop must show | What it measures |
|---|---|---|
| `look` | anything | the marker's place, and with `-c` how near the desktop is to the server's own picture of it |
| `point` | something that answers the pointer | delay |
| `type` | a terminal with a hidden cursor, ready for text | delay of each letter |
| `scroll` | `page.html#scroll` in a browser, at its top | delay, frames, freezes, return of sharp text |
| `drag` | `page.html#drag` in a small window at the left | delay, distance behind the pointer, frames, freezes |
| `video` | the clip, playing at its own size | frames, freezes, frames never shown |

| Option | Meaning |
|---|---|
| `-n COUNT` | observations: 200 moves or letters, 40 scrolls or drags by default |
| `-r X,Y,W,H` | the part of the desktop to work in and watch; the whole of it by default |
| `-g X,Y` | `drag`: a point on the window's title bar |
| `-e RATE` | `scroll`: notches of the wheel a second, 30 by default; `drag`: moves a second, 60 |
| `-q MS` | how long without a change counts as rest, 500 by default; more than the longest stall on a poor line |
| `-t SECONDS` | `video`: how long to watch, 30 by default |
| `-o DIR` | write every value to `DIR/WORKLOAD.values` and the last picture to `DIR/WORKLOAD.ppm` |
| `-c FILE.ppm` | `look`: a screenshot taken on the server, of the same size |

Preparing the remote desktop, which keeps its programs between connections:

* Nothing else may change in the watched part: no clock, no blinking cursor, no notification. Choose the part with `-r`.
* `type`: in a Linux terminal, `printf '\033[?25l'; cat > /dev/null`. On Windows, which is not tried yet, `copy con nul` in `cmd.exe`, not PowerShell, whose suggestions change more than the letter; `powershell -c "[Console]::CursorVisible=$false"` before it hides the cursor.
* `scroll` and `drag`: copy `page.html` to the server and open it in the same browser on every server that is compared. It draws one of its pixels on one of the screen's whatever the display's scale. For `drag`, make the window about 460 by 260 pixels.
* `video`: `make -C rdp/measure clip` makes `clip.mp4`, 60 seconds of 1280x720 at 30 frames a second. Play it in a loop at its own size, with no controls over its two markers. A player that scales it makes the markers unreadable.
* `look` finds the marker and, with `-o`, shows the desktop, so run it first.

`line.sh -d 60 -r 5000 -l 1 COMMAND` runs a command behind a line of 60 ms round trip, 5 Mbit/s and 1% loss, in both directions, and needs root and `iptables`. The rest of the machine keeps its own line. A server on the same machine is then at 10.92.0.1.

Without root, add `-t HOST:3389` and connect to 10.92.0.1:3389: two relays carry that one service over the line. The loss then meets a relay's TCP and not the server's, so a figure that compares how two servers take loss needs root. It needs socat, which `nix-build rdp/measure -A desktop -o LINK` puts in `LINK/bin`.

### A client to use by hand

The same `LINK/bin` has what it takes to use a remote desktop as a person does, from a machine with no screen: a virtual screen, FreeRDP's client with a window, and `xdotool` and `scrot` for the keys, the pointer and the pictures.

```sh
PATH=$PWD/LINK/bin:$PATH
mkdir -p build/rdp-client
export DISPLAY=:7 HOME=$PWD/build/rdp-client
Xvfb :7 -screen 0 1400x800x24 -nolisten tcp &
openbox &
xfreerdp /v:HOST /u:USER /size:1280x720 /cert:tofu -multitransport /from-stdin:force < PASSWORD-FILE &
xdotool mousemove 300 300 click 1
xdotool type --delay 80 'text'
scrot -o picture.png
```

`/from-stdin` reads the password from a file of the user's alone, so that no command line shows it. The window needs openbox, or it gets no keys. `sdl-freerdp` can stay in its window "Connecting to", which never shows, while the server has attached the session. Put `line.sh` with its options before `xfreerdp` to use the desktop over a poor line.

* FreeRDP keeps the servers' certificates under `HOME`, so the client has one of its own. `/cert:tofu` says that a new server's key "has changed", and goes on.
* A wrong password opens no window, and the client's output says `ERRCONNECT_LOGON_FAILURE`.
* To paste what the remote desktop copied, start `xterm -xrm '*selectToClipboard: true'` on the same screen and press Shift+Insert in it.
* A user has one desktop, so `rdp-measure` takes it from the window, whose client ends. It is the same desktop when the window connects again.

## Results

Each line begins `measure: WORKLOAD:`. A time is given as its median, its 95th and 99th percentiles and the most, each a value that was measured.

* Input to first correct picture: from just before the input is sent to the first picture that shows its answer. The picture at rest says what the answer is; a picture counts when nine in ten of the pixels that the answer changes are nearer to the answer than to what was there before.
* Input to sharp text, and end of motion to sharp text: to the first picture whose text has a structural similarity of 0.99 to the text at rest. Blocks with no ink are left out, since they would hide blurred letters in the average.
* Distinct frames: pictures in which the page, the window or the clip had moved. A picture sent twice counts once, whatever the codec says. Their rate is over the time watched: for `scroll` and `drag` from a motion's first distinct frame to its last, since the time before the first is the delay, and for `video` the whole time.
* Freezes: the times with no new distinct frame that are over 250 ms, and those over a second, counted apart. For `video` the time before its first new frame and the time after its last count too, from the first picture watched to the end, whether its markers can be read or not; with no picture whose markers can be read, the whole time watched is one. Frame to frame lists only the times between two distinct frames.
* Frames never shown: the numbers the clip skipped between two that were shown, across its loop from frame 1799 to frame 0 too. A step back skips none.
* An input whose picture still changes after 10 s has no picture at rest to say what correct and sharp are. It is counted as left out, and none of its times is used.
* Window behind the pointer: from the moment the pointer was at a place to the picture that shows the window there.
* Client, codec and traffic: what the connection used. No address, name or password is written anywhere.

## Design

* `view.c` is the client. A picture counts as visible when FreeRDP has decoded the update: with the graphics pipeline that is a whole frame. It keeps the watched part of each update that changed it, and everything is judged afterwards, so that the judging delays nothing.
* `work.c` has the workloads, `picture.c` what is read from a picture, and `series.c` the quantiles and the motion.
* A marker is a row of 32 cells, dark and light, that holds a number and its check. It survives a codec that blurs text, and it tells how far a page is scrolled, where a window stands and which frame of a clip is shown. `page.html` and `clip.c` draw it and `picture.h` describes it.

## Building

`nix-build rdp/measure -o build/rdp-measure` builds it on the pinned nixpkgs, with its FreeRDP 3.34.0, for Linux or the Mac; it was built and tried on Linux. The Mac's condition variables cannot wait by the monotonic clock, so there `view.c` waits for the time that is left. `make -C rdp/measure` builds it into `build/rdp/measure/` where `pkg-config` finds FreeRDP 3.

## Limits

* The delay ends when the picture is decoded. What a client with a window adds to show it, Microsoft's among them, is not in it. The figures compare servers, each measured with this one client.
* The pinned FreeRDP is built without RDP's UDP transport, so the figures are TCP's.
* The delay of `scroll` and `drag` includes the browser's and the window manager's own, so use the same browser on every server.
* Colours are compared only by `look -c`.
* `line.sh` as root, to a server beyond the machine, is not tried yet: the testing host gives its users no root.

## Tests

* `make -C rdp/measure check` reads markers, changes, likeness and times from pictures it draws itself, sharp and blurred. The Nix build runs it.
* `sh rdp/measure/try.sh sample OUT` measures FreeRDP's sample server. On 2026-12-16, on the testing host, the median delay was 1.6 ms directly, 61.5 ms behind a line of 60 ms and 61.8 ms behind the same line by the relays, and a server stopped for 700 ms gave one answer after 653 ms, the stop having begun between two inputs.
* `sh rdp/measure/try.sh desktop OUT` runs the other four on a small X desktop that FreeRDP's shadow server shows. The clip is first played at 6 frames a second, which that server can send: 121 distinct frames were counted in 19.9 s, none missed. At full speed the same server sent 9 frames a second.
