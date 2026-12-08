# Upstream faults of milestone 91

The format and index are in [dev-log/upstream.md](../upstream.md).

## OBS leaves a WebSocket ScreenCast source at zero size

* Project: OBS Studio 30.2.3, Debian's `30.2.3+dfsg-3`, with obs-websocket 5.5.2.
* Fails: a regular WebSocket `CreateInput` registers the ScreenCast request's GDBus reply callback on a thread-default GLib main context that the WebSocket worker does not dispatch. The source stays at zero width and height after the portal accepts its session. `portal_signal_subscribe` registers the callback in `plugins/linux-pipewire/portal.c`. Its callback in `plugins/linux-pipewire/screencast-portal.c` should send `SelectSources`.
* Found: the testing PC under KVM, first in the Rach2 trial of [91-1](91-1.md) and then in the Debian 13 guest with the rebuilt portal-wlr.
* Reproduction: start OBS with an empty scene in Xfce on labwc, send a regular `CreateInput` for `pipewire-screen-capture-source`, and read its size with `GetSceneItemTransform`. Trace the session bus through the successful `CreateSession` response.
* Evidence: [91-4](91-4.md#adding-a-source-through-obss-websocket) records the subscription contexts and the calls made by both forms of `CreateInput`.
* Rach2: send `CreateInput` in a one-request `SerialFrame` batch. It runs on OBS's graphics thread, where GDBus uses the default GLib main context.
* Status: unreported.
* Next: check the regular request with a current OBS build before reporting the fault.
