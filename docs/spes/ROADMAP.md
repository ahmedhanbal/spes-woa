# Roadmap: Windows on the Redmi Note 11

Order inside a section = planned order. "Works" means it was tried on the phone.

## Works

Boot menu and start without a PC, display, touch, GPU desktop at 600 MHz, CPU at stock speeds, Wi-Fi, battery level, volume
buttons, stereo speakers, headphone jack (output, inline mic, and plug detection), dual-mic noise reduction (`AMIC1`+`AMIC3`), screenshot button, restart into Android or OrangeFox.

## Now: feels like a phone

- [x] Back gesture: swipe in from the left edge (Edge, Explorer, Store, Settings)
- [x] Two-finger tap = right click (context menu)
- [x] Power button locks Windows (like Win+L, intended)
- [x] 0 % brightness stays readable

## Next

- [x] Microphone (main one)
- [x] Headphone jack: output, inline mic, plug detection
- [x] Second microphone (`AMIC3`), for less background noise
- [ ] GPU above 600 MHz: 785, 1025, 1114 MHz, one step at a time, with a stability test each
- [ ] Remove the unknown device `ACPI\SSDE` (dummy entry of the UEFI project, harmless) with the next menu build
- [ ] Sleep / display-off: screen off on idle or sleep (currently power button locks Windows, which is intended; monitor-off/standby needs GPU driver to survive display power-down)

## Later, hard

- [ ] Bluetooth (unknown, topaz does not have it either)
- [ ] Mobile data (needs the IPA data path; the cellular radio has to stay off until then)
- [ ] Full sleep / Modern Standby (S0ix)
- [ ] Fingerprint sensor (`fpc1020`, `androidboot.fpsensor=fpc`, SPI + TrustZone)
- [ ] Sensors: rotation, proximity, light
- [ ] Camera (very hard, may never work)

## Never

- Windows 11 24H2 or later: it does not start on this SoC.
- GPU at 1260 MHz: that is the topaz limit.
