# Roadmap: Windows on the Redmi Note 11

Order inside a section = planned order. "Works" means it was tried on the phone.

## Works

Boot menu and start without a PC, display, touch, GPU desktop at 1025 MHz with hardware rotation, CPU at stock speeds, Wi-Fi, 4G LTE mobile data (IPA v4.2 / GSI v4.0 + `SpesWwan`), Bluetooth (Classic + BLE, pairing, file transfer), hardware video decode (Qualcomm Venus VPU + Windows Media Foundation MFT for H.264/HEVC/VP9), battery level, volume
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
- [x] Spes Control (`tools/control`, `14-control.cmd`): one app for brightness, rotation, SIM and APN, GPU switches and restarts; part of fresh installs
- [x] SIM slot choice and automatic APN for 837 networks (`SpesWifi` v0.35)
- [x] microSD card (`SpesSd`, `15-sdcard.cmd`): 19 MB/s read, 14 MB/s write. Swapping cards while Windows runs is not tried
- [ ] Phone calls
- [x] Bluetooth: WCN3950 over QUP0 SE3 3 Mbps UART (`SpesBt` BTHX `MS_BTHX_BTHMINI`, inbox Windows Bluetooth stack: scanning, pairing, OBEX file transfer)

## Later, hard

- [x] Mobile data: 4G LTE over IPA v4.2 / GSI v4.0 QMAP data plane (`SpesWifi` v0.32 `\Device\SpesWwan` bridge) + `SpesWwan` NetAdapterCx 2.2 Ethernet/DHCP/ARP virtual gateway (`Mobile Data` adapter, verified live on Ufone 4G LTE with ping, HTTPS, and browsing)
- [x] Hardware video decode: Qualcomm Venus AR50_LITE VPU (`SpesVenus` v0.6 HFI v4 split DPB/OPB -> linear NV12) + Windows Media Foundation decoder MFT (`SpesVenusMft.dll`, H.264/HEVC/VP9 verified via `tvenus` & `mftest`; Edge/UWP Media Player need D3D11/DXVA2 GPU integration below)
- [x] GPU OpenGL ICD (Mesa Freedreno `a610` WGL over `SpesGpuW` `fd_wddm`) — hardware OpenGL for apps, emulators, VLC/mpv (works 2026-12-17: FD610, OpenGL 4.6, GDI present; install with `12-opengl.cmd` + restart; plan: `docs/spes/P11_graphics_apis.md`)
- [x] GPU Vulkan ICD (Mesa Turnip `a610` over `SpesGpuW` WDDM) — hardware Vulkan (+ DXVK for D3D9/10/11 apps & games) — `run-tests.ps1` passes on the phone
- [x] GPU D3D11 UMD + D3D11 Video / DXVA2 (`ID3D11VideoDevice` backed by `SpesVenus`, for all apps) — hardware 3D & video decode; `run-tests.ps1` passes on the phone. Video decoding is still slow (about 21 fps at 720p). Edge itself refuses the unsigned driver DLL and stays on software
- [ ] Full sleep / Modern Standby (S0ix) deep idle (needs PEP / driver D3 resume)
- [ ] Fingerprint sensor (`fpc1020`, `androidboot.fpsensor=fpc`, SPI + TrustZone)
- [ ] Camera (very hard, may never work)

## Never

- Windows 11 24H2 or later: it does not start on this SoC.
- GPU at 1260 MHz: that is the topaz limit.
