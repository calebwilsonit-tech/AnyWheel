<p align="center"><img src="docs/AnyWheel-logo.png" width="120" alt="AnyWheel logo"></p>

<h1 align="center">AnyWheel</h1>
<p align="center"><b>Make your PXN wheel work properly in Forza Horizon 6 - and control it from your phone.</b></p>

<p align="center">
  <a href="https://github.com/calebwilsonit-tech/AnyWheel/releases/latest"><b>Download for Windows</b></a> ·
  <a href="#install-linux"><b>Linux</b></a> ·
  <a href="https://github.com/calebwilsonit-tech/AnyWheel/releases/latest/download/AnyWheel.apk"><b>Download for Android</b></a>
</p>

<p align="center"><img src="docs/screenshots/windows-drive.png" width="760" alt="AnyWheel on Windows"></p>

## Why

Some wheels (tested with a **PXN V99** direct-drive base) half-work in Forza Horizon 6: when you
bind controls, FH6 instantly grabs "Device 1: Axis 1", and force feedback does nothing - while the
same wheel works fine in other games. AnyWheel fixes that by giving FH6 a clean virtual wheel:

- **Virtual wheel** - only steering, throttle, brake, clutch, buttons and D-pad (via vJoy). No stray axes.
- **Hides the real wheel from FH6 only**, and only while the bridge is on (via HidHide). Other games are untouched.
- **Force feedback** - passes FH6's own force feedback through, or generates it from FH6's Data Out
  telemetry (weight, grip loss, bumps, kerbs, impacts). Built-in safety cutoff if the wheel starts swinging.
- **Setup wizard**, **mapping helper** for binding controls in FH6, and **button mapping** to any of 32 virtual
  buttons or keyboard keys.
- **Phone remote** - Android app with the same look; finds your PC on Wi-Fi, paired with a 6-digit code.
- **Auto-updates** for both apps from GitHub Releases.

## Install (Windows)

1. Install the two free drivers, then restart Windows:
   [vJoy](https://github.com/BrunnerInnovation/vJoy/releases/latest) and
   [HidHide](https://github.com/nefarius/HidHide/releases/latest).
2. Download **AnyWheel.exe** from the [latest release](https://github.com/calebwilsonit-tech/AnyWheel/releases/latest)
   and run it (it asks for admin rights - it needs them to switch HidHide and the virtual wheel).
3. **Controls → Run setup wizard**, then **Drive → Launch Forza Horizon 6**.
4. For generated force feedback, in FH6 set **Data Out: ON, IP 127.0.0.1, port 5300**.

## Install (Linux)

AnyWheel runs natively on Linux and does the same job for FH6 under Steam/Proton: a clean virtual
wheel (uinput), the real wheel hidden from the game while the bridge is on, force feedback passed
through or generated from Data Out, button mapping and the phone remote. No vJoy or HidHide needed.

1. Install the build tools once (Arch/CachyOS: `sudo pacman -S --needed gtk4 libevdev curl pkgconf base-devel`;
   Debian/Ubuntu: `sudo apt install g++ pkg-config libgtk-4-dev libevdev-dev libcurl4-openssl-dev`).
2. Run `linux/install.sh` - it builds AnyWheel and adds it to your app menu (`~/.local/bin/AnyWheel`).
3. If AnyWheel says the virtual wheel needs setting up, run once:
   `sudo modprobe uinput && echo uinput | sudo tee /etc/modules-load.d/uinput.conf`
   (and install `steam-devices` / `game-devices-udev` if `/dev/uinput` is still not accessible).
4. **Controls → Run setup wizard**, then **Drive → Launch Forza Horizon 6**, and set Data Out to
   **127.0.0.1 : 5300** in FH6 as on Windows.

How the Windows pieces map: vJoy → a uinput virtual wheel with force feedback (it reports vJoy's USB ids so
FH6 offers the same wheel profile); HidHide → an exclusive grab of the real wheel while the bridge is on (so,
unlike HidHide, *every* program stops seeing the real wheel until you turn the bridge off); DirectInput →
evdev. Settings live in `~/.config/AnyWheel`, logs in `~/.local/state/AnyWheel`. The kernel's
`hid-universal-pidff` driver provides force feedback for the PXN V99 (Linux 6.15 or newer).

Uninstall: `linux/install.sh --uninstall`.

## Android app

<img src="docs/AnyWheel-Android-QR.png" width="260" align="right" alt="QR code: download AnyWheel for Android">

Scan the code with your phone's camera (or tap the link above) to download **AnyWheel.apk**,
then allow installs from your browser when Android asks.

On the PC turn on **Phone → Phone remote**, open the app, tap **Find my PC** and enter the pairing code.
No app? Any phone browser can open `http://<your-pc-ip>:47800`.

The remote only works on your local network and every request needs the pairing code.

<br clear="right">

## Screenshots

| Phone remote | Buttons | Force feedback |
|---|---|---|
| <img src="docs/screenshots/windows-phone.png" width="300"> | <img src="docs/screenshots/windows-buttons.png" width="300"> | <img src="docs/screenshots/windows-ffb.png" width="300"> |

## Updating

Both apps check [Releases](https://github.com/calebwilsonit-tech/AnyWheel/releases) for a newer version.
Windows: **Settings → Updates → Install** downloads the new `AnyWheel.exe`, checks it against the published
SHA-256 and restarts. Android: **App → Download update**.

## Undo / uninstall

Turn the bridge off (or close AnyWheel) and your wheel is visible to every game again. Uninstall vJoy and
HidHide from *Windows Settings → Apps* if you no longer need them.

## Building from source

Requirements: Visual Studio 2022 Build Tools (C++), Android SDK build-tools + platform, a JDK
(Android Studio's bundled one works), and the GitHub CLI for publishing.

```powershell
powershell -File windows\get-sdk.ps1      # once: fetches the vJoy SDK into windows\sdk
windows\build.cmd                         # -> windows\app\AnyWheel.exe
powershell -File android\build.ps1        # -> dist\AnyWheel.apk (signs with a key in %USERPROFILE%\.anywheel)
powershell -File tools\release.ps1        # builds both + checksums into dist\
powershell -File tools\release.ps1 -Publish   # also tags vX.Y.Z and creates the GitHub release
```

Linux (GTK 4, libevdev, libcurl):

```bash
cmake -S linux -B linux/build && cmake --build linux/build   # or: linux/install.sh --build-only
linux/build/anywheel_tests                                   # telemetry / force-feedback maths
linux/build/sim_wheel linux/build/AnyWheel                   # end-to-end with a simulated PXN V99 (needs /dev/uinput)
tools/release-linux.sh                                       # dist/AnyWheel-linux-x86_64 + .sha256 for the release
```

The version lives in [`VERSION`](VERSION) and is shared by both apps; see [CHANGELOG.md](CHANGELOG.md).

| Folder | What |
|---|---|
| `windows/` | Windows app (C++ / Win32 / GDI+): bridge, force feedback, UI, phone server, updater |
| `android/` | Android app (Java, no Gradle): hosts the phone UI, Wi-Fi discovery, updates |
| `web/` | Phone UI (single HTML file) - used by the Android app and served by the PC |
| `tools/` | Release script, QR verifier |

## Notes

AnyWheel is an independent project and is not affiliated with Microsoft, Playground Games, Forza, or PXN.
"Forza Horizon" is a trademark of Microsoft. vJoy and HidHide are separate projects by their respective authors.
