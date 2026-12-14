# Roadmap: Windows on the Redmi Note 11

Order inside a section = planned order. "Works" means it was tried on the phone.

## Works

Boot menu and start without a PC, display, touch, GPU desktop at 1025 MHz with hardware rotation, CPU at stock speeds, Wi-Fi, Bluetooth (Classic + BLE, pairing, file transfer), battery level, volume
buttons, stereo speakers, headphone jack (output, inline mic, and plug detection), dual-mic noise reduction (`AMIC1`+`AMIC3`), ADSP sensors hub (auto-brightness and auto-rotation with toggles), screen off on power lock and idle, screenshot button, restart into Android or OrangeFox.

## Now: feels like a phone

- [x] Back gesture: swipe in from the left edge (Edge, Explorer, Store, Settings)
- [x] Two-finger tap = right click (context menu)
- [x] Power button locks Windows and turns OLED off (wakes cleanly to Lock Screen)
- [x] 0 % brightness stays readable

## Next

- [x] Microphone (main one)
- [x] Headphone jack: output, inline mic, plug detection
- [x] Second microphone (`AMIC3`), for less background noise
- [x] GPU above 600 MHz: verified 785 and 1025 MHz with `rpm.gpu` (kept at 1025 MHz)
- [x] Remove the unknown device `ACPI\SSDE` (dummy entry of the UEFI project, harmless) with the next menu build
- [x] Sleep / display-off: OLED off on power lock (`powerlock.exe`) and idle timeout (2 min battery / 5 min AC), wakes cleanly via `SpesGpuW` `BlPanel` without `0x14F`
- [x] Sensors: ADSP sensors hub (`sscrpcd.exe` over FastRPC), auto-brightness (`ambient_light`) and auto-rotation (`accel` + `SpesGpuW` v0.47.1 rotation) with toggles
- [x] Bluetooth: WCN3950 over QUP0 SE3 3 Mbps UART (`SpesBt` BTHX `MS_BTHX_BTHMINI`, inbox Windows Bluetooth stack: scanning, pairing, OBEX file transfer)

## Later, hard

- [ ] Mobile data (needs the IPA data path; the cellular radio has to stay off until then)
- [ ] Full sleep / Modern Standby (S0ix) deep idle (needs PEP / driver D3 resume)
- [ ] Hardware video decode (Qualcomm Venus VPU + Windows DXVA/MFT)
- [ ] Fingerprint sensor (`fpc1020`, `androidboot.fpsensor=fpc`, SPI + TrustZone)
- [ ] Camera (very hard, may never work)

## Never

- Windows 11 24H2 or later: it does not start on this SoC.
- GPU at 1260 MHz: that is the topaz limit.
