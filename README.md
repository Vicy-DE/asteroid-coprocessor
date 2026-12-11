# AsteroidOS Second Display

This project adds support for devices that have a second display (additional LCD, physical hands) or a co-processor that can show the time while the main CPU is off.

## Development

A DBus interface is used to achieve communication between the `asteroid-seconddisplayd` daemon and any (QML) application.

| Machine | Backend | Capabilities |
| --- | --- | --- |
| koi, medaka | `backend_casio` | time sync, timepiece mode, display color |
| catfish, rubyfish | `backend_mobvoi` (libhybris) | time sync, timepiece mode (catfish), step counter, heart rate, motion |
| narwhal | `backend_narwhal` | time sync, hands |
| hoki | `backend_hoki` (libgbinder) | time sync, timepiece mode, AOD offload |

The libhybris backend is built when libhybris is found; configure with `-DWITH_HYBRIS=OFF` to leave it out.

On hoki the daemon talks to the Sidekick graphics HAL over `/dev/hwbinder`. Timepiece mode uploads a face to the BG co-processor, switches it to the time-only firmware and hands it the panel before the watch powers off. With AOD offload enabled the BG also draws the always-on display.

The AOD offload is off by default. Once it is enabled (`AodOffloadEnabled`, kept in dconf), the BG draws the always-on display whenever mce blanks the screen with the always-on display enabled, and gives the panel back when the screen turns on. While a charger is connected the compositor keeps drawing it, so that nightstand mode shows its own face. The face is uploaded to the BG while the screen is on, when the offload gets enabled or the HAL appears. `AodOffloadActive` is true from the moment the daemon starts handing the panel to the BG until it has taken it back; until the BG has taken it the daemon holds an mce CPU keepalive, for at most 15 seconds. The compositor should stop its own ambient updates while it is true, and call `ReleaseAodOffload` before it turns the panel on. `asteroid-seconddisplay --status` shows the supported features and the AOD offload state without changing anything. Until the AOD offload or timepiece mode is used the daemon does not send anything to the HAL.

Timepiece mode only starts when logind allows the session to power off. Once the BG is on the time-only firmware it stays there until the next boot: the daemon records this in `$XDG_RUNTIME_DIR/asteroid-seconddisplay/timepiece`, reports it as `TimepiecePrepared` and in `--status`, and leaves the BG alone until a reboot.

The BG draws the face a client described with `SetFace`, and the generic face from `assets/hoki` otherwise or after `ClearFace`. Timepiece mode uses the same face. A description names a background PNG, a strip PNG with the glyphs 0 to 9 stacked vertically, the top-left positions of the hour and minute digits, optionally a second strip for the minutes, a colon PNG with its position and whether the face is in colour:

```json
{
  "background": "/run/user/1000/face/background.png",
  "digits": "/run/user/1000/face/digits.png",
  "minuteDigits": "/run/user/1000/face/minute-digits.png",
  "hoursX": 40, "hoursY": 148,
  "minutesX": 220, "minutesY": 148,
  "colon": "/run/user/1000/face/colon.png",
  "colonX": 198, "colonY": 148,
  "color": false
}
```

The BG has a 16 entry palette with 1-bit alpha: 16 grey levels for a grey face, 16 colours otherwise.
