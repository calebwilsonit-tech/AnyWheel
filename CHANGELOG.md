# Changelog

AnyWheel uses [semantic versioning](https://semver.org). The Windows app and the Android app
share one version number (the `VERSION` file) and are released together as `vX.Y.Z`.

## 1.1.1
- **Force feedback from FH6 fixed**: FH6 now sends real steering forces (thanks to the vJoy wheel profile),
  but negative forces arrived from vJoy as large positive numbers, so every pull one way became a full-strength
  yank the other way. Signed values (constant, ramp, offset, spring/damper coefficients) are now decoded properly.
  If you switched Force feedback to "Generated" because of this, set it back to **Auto**.
- **Runs from a permanent folder**: opening AnyWheel straight from the browser or from Downloads now copies it to
  `%LOCALAPPDATA%\Programs\AnyWheel` (with a Start menu shortcut), so settings, logs and updates are kept.
## 1.1.0
- **Android app** (AnyWheel Remote): monitor and change everything from your phone - bridge
  on/off, launch FH6, force-feedback strength / road detail / source, mapping helper, button
  mapping, live inputs. Finds your PC on Wi-Fi automatically; paired with a 6-digit code.
- **Phone remote** in the Windows app (Phone page): local-network only, off by default,
  every request needs the pairing code, Windows Firewall rule limited to the local subnet.
  Any phone browser can also open `http://<pc-ip>:47800`.
- **Updates**: both apps check GitHub Releases. Windows downloads the new `AnyWheel.exe`,
  verifies its SHA-256 and restarts itself; Android downloads the new APK.
- Renamed to **AnyWheel**, new icon and download QR code.
- vJoy is no longer bundled: `vJoyInterface.dll` is loaded from the vJoy install folder,
  and the Drive page links to vJoy / HidHide if they are missing.

## 1.0.0
- First version (as "TorqueLink"): PXN wheel -> vJoy virtual wheel for Forza Horizon 6,
  HidHide hides the real wheel from FH6 only while the bridge is on.
- Force feedback passed through from FH6 or generated from Data Out telemetry, with an
  oscillation safety cutoff.
- Setup wizard, mapping helper, button / D-pad remapping to virtual buttons or keyboard keys.
