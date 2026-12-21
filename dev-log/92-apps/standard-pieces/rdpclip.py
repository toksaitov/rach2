"""rdpclip.py DIR CLIENTS SCRATCH: boot DIR/xfce.disk, whose system has Clipman
on the panel, and copy text both ways over the remote desktop, then pictures
and files, as the xfce and clipboard parts of CLIENTS/check.py do, with Clipman
in the remote session. DIR holds rdp-probe; the guest's scratch goes under
SCRATCH."""
import sys, tempfile
from pathlib import Path

sys.path.insert(0, sys.argv[2])
import check  # noqa: E402

top = Path(sys.argv[1]).resolve()
scratch = Path(sys.argv[3])
with tempfile.TemporaryDirectory(prefix="rdpclip.", dir=scratch) as directory:
    guest = check.Guest(top / "rdp-probe", Path(directory), top / "xfce.disk")
    try:
        guest.start()
        options = ("/size:1366x768", "/kbd:unicode")
        loaded = check.desktop_command(guest, (
            "p=$(pgrep -u $(id -u) xfce4-panel | head -n 1); "
            "until grep -q libclipman /proc/$p/maps; do sleep 0.2; done; "
            "grep -c libclipman /proc/$p/maps"))
        guest.client("frame", loaded, *check.text_copies(guest, "first"), options=options)
        print("rdpclip: clipman loaded; text copied both ways twice")
        check.editor(guest)
        select = "chord 0x1d 0x1e"
        paste = "chord 0x1d 0x2f"
        text = "\u0420\u0443\u0441\u0441\u043a\u0438\u0439 \u04e9\u04a3\u04af"
        pasted = "copied from the client"
        guest.client("frame", "pixel 550 375 ffffff", "click 550 375", "key 0x23 0x17",
                     select, check.COPY, "expect-clip hi",
                     select, f"unicode {text}", select, check.COPY, f"expect-clip {text}",
                     f"clip {pasted}", "clip-read", select, paste,
                     check.selected(guest, text, held=False), select,
                     check.selected(guest, pasted), check.COPY, f"expect-clip {pasted}",
                     options=options)
        print("rdpclip: the editor copied and pasted the client's text")
        check.clipboard(guest)
        print("rdpclip: pass")
    finally:
        guest.stop()
