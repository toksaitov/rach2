# Claude Desktop

The module starts Anthropic's Linux beta, build 19.28495.1 for Debian amd64, in an FHS environment. The app invokes utilities such as `secret-tool`, `busctl` and `ps` at their usual absolute paths. The package and its notices come from Anthropic's apt repository. Send it and any system closure that contains it through the [private cache](../../cache/Readme.md). [Anthropic's Linux beta page](https://claude.com/changelog/claude-desktop-linux-beta)

## Use

Open Claude from the Accessories menu. The `claude:` scheme returns the browser's sign-in to the desktop app. The bundled app translations include Russian. Kyrgyz is absent from the bundle.

## Tests

Run `sh ../prove-assistant.sh claude-desktop` in a disposable graphical login. It launches the menu entry, checks the scheme registration, opens a local test link through it and starts the app again. Observe the window each time. The real callback, attaching a file with the chooser and reopening a conversation require the owner's sign-in. Use a scratch text file for the attachment.

The Linux guest registered the `claude:` handler and created local state. The window stayed blank after a restart, on both Wayland and Xwayland. A separate request to `https://claude.ai/login` from the guest returned an HTTP 403 challenge. The sign-in window and authenticated cases are pending.
