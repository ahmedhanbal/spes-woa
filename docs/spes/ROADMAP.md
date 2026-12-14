# Roadmap: Windows on the Redmi Note 11

Order inside a section = planned order. "Works" means it was tried on the phone.

## Works

Boot menu and start without a PC, display, touch, GPU desktop at 600 MHz, CPU at stock speeds, Wi-Fi, battery level, volume
buttons, stereo speakers, headphone jack (output, inline mic, and plug detection), microphone, screenshot button, restart into Android or OrangeFox.

## Now: feels like a phone

- [x] Back gesture: swipe in from the left edge (Edge, Explorer, Store, Settings)
- [x] Two-finger tap = right click (context menu)
- [x] Power button locks Windows (like Win+L)
- [x] 0 % brightness stays readable

## Next

- [x] Microphone (main one)
- [x] Headphone jack: output, then plug detection
- [ ] Second microphone, for less background noise
- [ ] GPU above 600 MHz: 785, 1025, 1114 MHz, one step at a time, with a stability test each
- [ ] Remove the unknown device `ACPI\SSDE` (dummy entry of the UEFI project, harmless) with the next menu build
- [ ] Screen off with the power button, if the GPU driver survives it

## Later, hard

- [ ] Bluetooth (unknown, topaz does not have it either)
- [ ] Mobile data (needs the IPA data path; the cellular radio has to stay off until then)
- [ ] Standby
- [ ] Sensors: rotation, proximity, light
- [ ] Camera (very hard, may never work)

## Never

- Windows 11 24H2 or later: it does not start on this SoC.
- GPU at 1260 MHz: that is the topaz limit.
