# Third-party notices

The code of this repository is under the BSD-2-Clause-Patent license ([LICENSE](LICENSE)), except for the parts below, which
keep the licenses of their authors.

## ntdevlabs/exynos9810-woa (NTDEV) — WinRE-look boot menu

The touch boot menu of the UEFI (`uefi/SpesOtgDxe/WinRe.c`, bitmaps from `uefi/winre/mkwinre.py`)
copies the Windows-Recovery-Environment look of **NTDEV's**
[exynos9810-woa](https://github.com/ntdevlabs/exynos9810-woa) (`tools/twrp-winre`,
commit `6e2cacf15f6b99b198ed12ad242da69eb2259bac`):

- the layout of the *Choose an option* page (tile size, icon / text positions, font sizes,
  text colours) from `tools/twrp-winre/build.py`;
- the icons `winre_ic_continue/recovery/poweroff/back.png` (original artwork of that
  project), copied unchanged to `uefi/winre/third_party/exynos9810-woa/icons/` (the graphics
  card icon is our own drawing in `mkwinre.py`, in the same stroke style);
- the fonts `winre-light/semilight/regular.ttf`, copied unchanged to
  `uefi/winre/third_party/exynos9810-woa/fonts/`.

Code and artwork: Copyright (c) 2026, exynos9810-woa contributors, BSD-2-Clause-Patent —
full text in `uefi/winre/third_party/exynos9810-woa/LICENSE`.

Fonts: compiled by exynos9810-woa from Microsoft's open-source **Selawik**
(https://github.com/microsoft/Selawik), Copyright 2015 Microsoft Corporation, Reserved Font
Name "Selawik", renamed "S9WoA Sans" as Modified Versions. SIL Open Font License 1.1 —
`uefi/winre/third_party/exynos9810-woa/fonts/OFL.txt` (and that folder's README).

No Segoe UI or other Microsoft font files are used.

## Mu-Silicium (Project Silicium)

The UEFI is built from [Mu-Silicium](https://github.com/Project-Silicium/Mu-Silicium);
`uefi/SpesBootGraphicsLib` is based on MsGraphicsPkg BootGraphicsLib (Microsoft, Intel,
BSD-2-Clause-Patent).

`uefi/patches` change files of Mu-Silicium and stay under the licenses of those files. `uefi/acpi/spes-DSDT-xhci.dsl` / `.aml` is a
disassembled and modified DSDT from Project Silicium's Silicium-ACPI; the original table is not covered by our LICENSE.

## Microsoft Windows driver samples (MS-PL)

From [Windows-driver-samples](https://github.com/microsoft/Windows-driver-samples), Copyright (c) 2015 Microsoft, Microsoft Public
License, full text in `drivers/SpesDisplay/LICENSE-MSPL.txt`:

- `drivers/SpesDisplay/` is based on the KMDOD sample (`video/KMDOD`). The whole driver stays under MS-PL;
- `drivers/SpesWifi/w*.cpp` are based on the WiFiCx sample; what comes from the sample stays under MS-PL;
- `drivers/SpesSpeaker/circuit.c` is modeled on the ACX sample (`audio/Acx`, RenderCircuit.cpp), rewritten in C.

## Linux

- `drivers/SpesTouch/hwio.c` and `drivers/SpesBattery/hwio.c`: the GENI I2C part is a port of `i2c-qcom-geni.c`,
  Copyright (c) The Linux Foundation, GPL-2.0. These two files are under GPL-2.0, not under our LICENSE
  (text in `reference/max77729-linux/COPYING`).
- `reference/max77729-linux/`: driver code from `ahmedhanbal/kernel_xiaomi_sm6225_spes` (branch `16.0-perf`), Copyright (C) Maxim
  Integrated Products, GPL-2.0, for reference only, not built.
- `drivers/SpesModem/Wlfw.c`: copy-engine tables from ath10k (`drivers/net/wireless/ath/ath10k/snoc.c`), ISC license:

  > Copyright (c) 2018 The Linux Foundation. All rights reserved.
  >
  > Permission to use, copy, modify, and/or distribute this software for any purpose with or without fee is hereby granted, provided
  > that the above copyright notice and this permission notice appear in all copies.
  >
  > THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED
  > WARRANTIES OF MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR ANY SPECIAL, DIRECT, INDIRECT, OR
  > CONSEQUENTIAL DAMAGES OR ANY DAMAGES WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN ACTION OF CONTRACT,
  > NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
- `drivers/SpesGpuW/msm_drm_k.h`: structures of `msm_drm.h` in the MIT-licensed copy that comes with Mesa, Copyright (C) 2013 Red Hat,
  author Rob Clark.
- Other drivers use register layouts and sequences read in the Linux sources; the files name them.

## Mesa and the Vulkan loader

`mesa-overlay/` holds files for and changes to [Mesa](https://www.mesa3d.org) (freedreno, Turnip, d3d10umd) and stays under the licenses
of those files, mostly MIT. The release contains DLLs built from Mesa and the Khronos Vulkan loader (Apache-2.0).

## APN table

`drivers/SpesModem/apn_table.h` is made from GNOME mobile-broadband-provider-info (public domain).

## MakrSas/topaz-woa — origin of this tree

This repository started as a copy of [MakrSas/topaz-woa](https://github.com/MakrSas/topaz-woa)
(branch `display`, commit `e7131c0`, 2026-10-04), the Windows-on-ARM port for the Redmi Note 12 4G
(topaz/tapas), with files, directories and identifiers renamed Topaz/tapas -> Spes/spes. It is
under BSD-2-Clause-Patent, Copyright (c) 2026, Makr and topaz-woa contributors.
Unmodified originals of the topaz README, docs and logs are in `docs/reference-topaz/`.
