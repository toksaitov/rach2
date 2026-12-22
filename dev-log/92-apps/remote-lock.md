# The lock's prompt on a remote desktop

Task 6788. A client that connected to a locked remote desktop saw a black picture until a key was pressed, which a client on a phone or a tablet may not have at hand, and it looked like a fault of the server. The task also asked where text sent by its characters' codes goes at the prompt; the report behind that question was withdrawn, since its client had not been told to send such text.

## What was wrong

* The saver shows its prompt when input comes, and a connection is none: labwc counts keys, motion, buttons and the wheel, and the session sends none of them for a new client. So the client saw what the lock shows with nobody there, which is black.
* A client of another size than the last one's changed the output's size, and the saver then ended with a protocol error. The compositor keeps a session locked when its locker ends, so the desktop was black for every later client too, and only the end of the session helped. The saver had made its window fullscreen, which GDK does not resize; [upstream.md](upstream.md#xfce-screensaver-ends-when-the-outputs-size-changes-under-its-wayland-lock) has the fault. A key did not help here, so a phone and a computer that took turns at one account would have met it.
* Characters' codes reach the prompt and a terminal, Cyrillic and Kyrgyz among them, and a carriage return is Enter in both. A line feed is Enter in a terminal, but the prompt ignored it.

## What was done

The session asks the saver, on the desktop's own bus, to show what it hides each time a client takes the desktop, once the output has the client's size. A locked saver opens its prompt, and one that is on but not yet locked shows the desktop. The compositor's idle count does not move, so the lock comes when it was due; the saver had to be patched for a lock that is due some minutes after it, which the request put off ([upstream.md](upstream.md#xfce-screensaver-puts-off-a-lock-that-is-due-when-a-program-asks-it-to-show-the-desktop)). A saver that the account has turned off is not started. The saver now follows the output's size. A line feed is typed as Enter.

The prompt closes after a minute without input, as before, and the picture is black again until a key, a movement of the pointer or the next connection.

## Checks

All ran on 22 December in QEMU under KVM on the testing host, on the disk of `tests/system/rdp/clients/lock.nix`, whose saver and prompt are the ones of the Lenovo's system.

* The pictures show what a client sees three seconds after it connected to a session locked at 1366x768, with no key pressed: one of that size, then one of 1280x720, then one of 800x1400 at twice the scale. [Before](remote-lock/before.png), at 8eae1a4ff, all three were black, and the saver had ended by the last. [After](remote-lock/after.png), all three have the prompt, and the saver runs on.
* The case `lock` of `tests/run installed-rdp` is new. It passes with the change. At 8eae1a4ff it passes the terminal and then waits for a prompt that does not come, until it was stopped after four minutes.
* The case has clients come and go every ten seconds with no input. The lock came with the saver after an idle minute in one account, and a minute after the saver in the other, whose client in between saw the desktop. A wrong password was refused, and the right one, Cyrillic in one account, opened the desktop, all sent by characters' codes.
* A headless labwc without the remote desktop showed both faults of the saver in the unpatched build and neither in the patched one.
