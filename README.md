# Intercom Satellite Desktop App

The Intercom Satellite Desktop App turns a Linux computer into an intercom for [Kiosk Satellite](https://github.com/jxlarrea/kiosk-satellite) kiosks. It also works with the Intercom Satellite app on Android phones. It handles calls, video calls and announcements on the local network.

The Desktop App is an independent companion and not affiliated with Kiosk Satellite.

## Screenshots

| Kiosks | Incoming video call |
|---|---|
| <img src="docs/screenshots/kiosks.png" width="380" alt="The kiosk list with five kiosks, one in Do not disturb and one not reachable"> | <img src="docs/screenshots/incoming-video-call.png" width="380" alt="An incoming video call from the Kitchen kiosk, showing its picture"> |
| **Video call** | **Settings** |
| <img src="docs/screenshots/video-call.png" width="380" alt="A video call with the Hold to talk button"> | <img src="docs/screenshots/settings.png" width="350" alt="The Settings dialog"> |
| **Call history** | |
| <img src="docs/screenshots/call-history.png" width="350" alt="The call history with an announcement, a missed call and two answered calls"> | |

The kiosks in the screenshots are simulated, and the kitchen is a drawing.

## Features

- Finds kiosks and phones on the network over mDNS, without needing avahi. Kiosks can also be added by address.
- Each kiosk can get its own name and room symbol in the Desktop App, and the kiosk list fits more of them side by side in a wider window.
- Calls and video calls to a kiosk. Announcements go to one kiosk or to all reachable ones.
- A call history of calls and announcements, from which a kiosk can be called again. Only the time and outcome are stored, never audio, and the history can be cleared.
- Incoming calls ring and bring up the window. Closing or minimizing the window keeps the Desktop App running in the system tray. The tray menu answers and ends calls, starts an announcement and turns Do not disturb on or off. Starting the Desktop App again brings up its window instead of a second copy.
- Push to talk (with the button or by holding Space) or an open microphone, set in **Settings**.
- Video in both directions, from a camera through Qt Multimedia or from a test pattern. Video is H.264 through FFmpeg.
- A video call in full screen, with **Full screen**, F11 or a double click on the picture, and the call's controls along the bottom.
- A baby monitor in both directions, see [Baby monitor](#baby-monitor).
- Calls away from home through your own Home Assistant, with the [Intercom Gateway for Kiosk Satellite](https://github.com/meiser79/intercom-gateway) app.
- Encrypted calls (TLS), like Kiosk Satellite's "Encrypt communications".
- Do not disturb and the option to refuse announcements.
- English and German.

## Build

You need Ubuntu 26.04, or a similar distribution with Qt 6.4 or newer:

```sh
sudo apt install cmake ninja-build g++ pkg-config \
    qt6-base-dev qt6-multimedia-dev qt6-websockets-dev qt6-tools-dev qt6-l10n-tools \
    libavcodec-dev libavutil-dev libswscale-dev libssl-dev
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build
```

Run the Desktop App with `build/intercom-satellite`. To install it with its menu entry, run `sudo cmake --install build`. To build a .deb package, run `dpkg-buildpackage -us -uc -b` in the source folder; the package lands next to it.

## Setup

1. Open **Settings** and enter a name. Also enter the intercom key from Kiosk Satellite, found in the kiosk's **Intercom** settings.
2. Kiosks should show up by themselves. If none does, the network may be blocking mDNS: choose **Add kiosk** and enter the kiosk's address.
3. The Desktop App listens for calls on port 2324. A firewall has to let in TCP 2324 and UDP 5353 (mDNS).

Settings are stored in `~/.config/intercom-satellite/settings.conf`. Only you can read this file, because it holds the intercom key and the app's TLS key.

## Encryption (TLS)

Turn on **TLS encryption** in **Settings** when the kiosks have "Encrypt communications" turned on. TLS has to be on or off on both sides alike; a kiosk with the other setting shows "TLS setting differs".

With TLS on, calls come in encrypted on the port after the plain one, so 2325 by default, and a firewall has to let in that port too. The plain port then only tells other devices where to find the encrypted one.

The Desktop App makes its own certificate the first time TLS is turned on. Kiosks have certificates of their own, which no authority signs. Like the kiosks among themselves, the app takes them without a confirmation: TLS keeps calls from being overheard, and the intercom key decides who may call.

## Calls away from home

Away from home, on another network, the Desktop App reaches the kiosks through Home Assistant. This needs the [Intercom Gateway for Kiosk Satellite](https://github.com/meiser79/intercom-gateway) app in Home Assistant, set up with the same intercom key, and Home Assistant reachable from outside over `https://`, through Nabu Casa or your own reverse proxy.

1. In Home Assistant, sign in as the user the Desktop App should use (it need not be an administrator) and create a token under **Profile → Security → Long-lived access tokens**.
2. In **Settings → Calls away from home**, turn it on and enter the **Home Assistant address** you use from outside, for example `https://ha.example.org`, and the **token**.
3. Start the Desktop App on the home network once. The gateway announces itself there, and the app fills in the **App slug** by itself. Otherwise copy the slug from the gateway's settings page in Home Assistant.

The status below the fields shows what the connection is doing:

| Status | Meaning |
| --- | --- |
| Connected: N kiosks, reachable at port P. | Kiosks can be called and can call this app, with video too. The main window shows *Via Home Assistant* in place of the computer's address. |
| At home: the kiosks are reached directly. | The computer is on the home network; the connection waits until it leaves. |
| Connecting … | The app is connecting, or trying again after an error. |
| Home Assistant rejected the token. | Create a new token and paste it. |
| The gateway app is not known yet. | Start the app on the home network once, or enter the slug. |
| The gateway app was not found. | Check the slug, and that the gateway is installed and started. |
| The gateway refused this app: the intercom key differs. | Use the same key in the app and the gateway. |
| Home Assistant cannot be reached. | Check the address and the internet connection. |
| The secure connection to Home Assistant failed. | The certificate of Home Assistant's address is not trusted by this computer. |

No port needs to be opened for this: the app connects out to Home Assistant, and the kiosks' calls come back through that connection. If it drops every minute, the reverse proxy in front of Home Assistant closes quiet connections; how to raise its timeouts is described in the gateway's [Reverse proxy: idle timeouts](https://github.com/meiser79/intercom-gateway/blob/main/docs/Relay.md#reverse-proxy-idle-timeouts). The token is stored in the settings file, which only you can read.

A call carries on when the computer changes network or its connection drops for a moment: it shows *Reconnecting …* and comes back directly or through Home Assistant, within 30 seconds. This needs Kiosk Satellite 2026.12.5 or later on the kiosk.

The app keeps the kiosks' calls and its own in one WebSocket tunnel to the gateway, through Home Assistant ingress, and reaches the kiosks through a local SOCKS proxy that takes only the app itself, by a secret made at each start; the gateway announces the app on the home network in its place. The design is in the gateway's [docs/Relay.md](https://github.com/meiser79/intercom-gateway/blob/main/docs/Relay.md).

## Baby monitor

**Listening.** A kiosk with the [Intercom Baby Monitor](https://github.com/meiser79/intercom-babymonitor) plugin, a phone with the Intercom Satellite app or another computer that sends its room has **Baby monitor** as the first entry of its menu. It opens a window of its own, without an intercom call. The room plays only when it makes a sound; the meter shows its level, and a click or a drag on it sets the threshold, kept for each kiosk. **Always play the room** plays it continuously, and **Hold to talk** or holding Space talks into the room. While you talk, the room is not played, like a walkie-talkie. Closing the window keeps listening; the tray menu brings it back.

When the room can no longer be heard, an alarm sounds until you stop it: when the kiosk's baby monitor stops or its microphone stops delivering, or when the connection stays lost for 20 seconds. The alarm also brings up the window and shows a message in the tray. A sound after at least 30 seconds of quiet shows a message in the tray. When the computer changes network, the connection comes back without an alarm for up to a minute. Through Home Assistant the room comes as G.722, a quarter of the data.

**Sending.** **Send as baby monitor** on the main window, or in the tray menu, leaves this computer in a room as the baby monitor. Phones with the app, other computers and kiosks with the plugin find it on the home network and listen to it; away from home the gateway announces it there. The microphone is open only while someone listens, and a listener's voice plays on the speakers. Listeners connect on TCP port 2360, with TLS when the app is set to TLS.

## Command line

| Option | |
|---|---|
| `--config <file>` | use another settings file; one Desktop App runs per settings file, so a second file runs a second instance |
| `--no-mdns` | don't announce this computer or look for kiosks |
| `--call <address or name>` | call a kiosk once it is reachable |
| `--video` | with `--call` or `--auto-answer`: turn video on |
| `--auto-answer` | answer calls after a second |
| `--verbose` | log calls, kiosks and the relay to the console; without it only failures |

`QT_LOGGING_RULES` picks single categories instead: `intercom.app`, `intercom.kiosks`, `intercom.call` and `intercom.relay`, e.g. `QT_LOGGING_RULES="intercom.relay.info=true" intercom-satellite` for only the relay.

## Testing without a kiosk

`tools/kiosk-sim` holds a kiosk simulator in Python. It stands in for a kiosk when testing the Desktop App or the Android app. See its [README](tools/kiosk-sim/README.md).

## License

Apache License 2.0, see [LICENSE](LICENSE) and [NOTICE](NOTICE).
