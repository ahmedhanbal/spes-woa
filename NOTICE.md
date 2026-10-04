# Third-party notices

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

## MakrSas/topaz-woa — origin of this tree

This repository started as a copy of [MakrSas/topaz-woa](https://github.com/MakrSas/topaz-woa)
(branch `display`, commit `e7131c0`, 2026-10-04), the Windows-on-ARM port for the Redmi Note 12 4G
(topaz/tapas), with files, directories and identifiers renamed Topaz/tapas -> Spes/spes. The
upstream repository has no top-level LICENSE file; ask its author before publishing this tree.
Unmodified originals of the topaz README, docs and logs are in `docs/reference-topaz/`.

`reference/max77729-linux/` is Linux kernel driver code (GPL) from
`ahmedhanbal/kernel_xiaomi_sm6225_spes` (branch `16.0-perf`), kept for reference only.
