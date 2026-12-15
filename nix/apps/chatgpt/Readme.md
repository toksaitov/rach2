# ChatGPT

The module starts the OpenAI Linux preview, build 26.1212.32238 for Debian amd64, with nix-ld. The package and its notices come from OpenAI's package pool. Send it and any system closure that contains it through the [private cache](../../cache/Readme.md). [OpenAI's Linux installation page](https://learn.chatgpt.com/docs/linux/linux-app)

## Use

Open ChatGPT from the Accessories menu. The `codex:` scheme returns the browser's sign-in to the desktop app. The system's default web browser handles ordinary web links. The bundled native menu translations include Russian. Kyrgyz is absent from the bundle.

## Tests

Run `sh ../prove-assistant.sh chatgpt` in a disposable graphical login. It launches the menu entry, checks the scheme registration, opens a local test link through it and starts the app again. Observe the window each time. The real callback, ChatGPT mode, attaching a file with the chooser and reopening a conversation require the owner's sign-in. Use a scratch text file for the attachment.

The Linux guest opened the sign-in window from the Xfce menu and reopened it after a restart. It registered the `codex:` handler and created browser state in the desktop account.
