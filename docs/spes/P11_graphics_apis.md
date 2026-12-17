# P11: OpenGL, Vulkan and Direct3D 11 for apps (plan, 2026-12-17)

Roadmap items "GPU OpenGL ICD", "GPU Vulkan ICD" and "GPU D3D11 UMD + D3D11 Video / DXVA2". Written from the code only; nothing
here was tried on the phone yet. Older topaz notes on the same question: `docs/reference-topaz/P10_opengl_vulkan.md`.

## Where we start [from the code]

- `SpesGpuW` (WDDM KMD) implements the Linux msm DRM ioctls as escapes (`drivers/SpesGpuW/msm.c`, `spesgpu_escape.h`): GET_PARAM,
  GEM_NEW / INFO / CPU_PREP / CPU_FINI / MADVISE / SUBMIT / CLOSE / FLINK / OPEN, WAIT_FENCE, SUBMITQUEUE_NEW / CLOSE / QUERY, MMAP,
  MUNMAP, VERSION. One GPU ring, one global fence counter, no DRM sync objects, no fence fds.
- One global BO table: a BO handle is also its flink name, so any process with an escape channel can open and map any BO. The GPU has
  one address space for all processes (`MSM_PARAM_PP_PGTABLE` = 0). Fine for DWM alone; every app given GPU access can read GPU
  memory of other apps (window contents). Reason to open the GPU per app first (Stage B), and to keep it in mind for the defaults.
- The only user-mode driver is Mesa freedreno + `d3d10umd` (`spesgpu_d3d10.dll`, CI `mesa.yml`), Mesa source
  `gitlab.freedesktop.org/max8rr8/mesa` branch `viogpu_win` (24.3-devel) + `mesa-overlay`. Its escapes go through the D3D runtime
  callbacks (`gdikmt_d3dddi`). `UmdDwmOnly` = 1 limits it to `dwm.exe`: other processes get WARP.
- That Mesa branch also has `gdikmt_d3dkmt.c`: the same `gdikmt_device` on the plain `D3DKMT*` thunks of gdi32 (`OpenAdapterFromHdc`,
  `CreateDevice`, `Escape`, ...). Its author used it for an OpenGL ICD (gallium `wgl` target + virgl, commit `62f1e49a` "targets: Add
  virgl to wgl and d3d10 targets"), presenting through a DXGI swap chain (`targets/wgl/dxgi_framebuffer.cpp`). We do the same with
  freedreno.

## Stage A: OpenGL ICD (`spesgpu_wgl.dll`)

A1. **WGL target on freedreno** (Mesa patch 0005): `wgl.c` creates the freedreno screen from `gdikmt_create_from_hdc(hDC)`, escapes
    through `fd_wddm_open()` exactly like the D3D10 target. `D3DKMTEscape` carries `hDevice` from `D3DKMTCreateDevice`, so the KMD's
    per-device BO ownership (`MsmReleaseOwner`) works unchanged. No KMD change needed.
A2. **Present, first version: GDI copy.** Map the back buffer (freedreno resolves tiling on map) and `StretchDIBits` it into the
    window's DC. Slow (CPU copy of every frame, about 10 MB per frame at 1080x2400) but independent of everything else, so it shows
    whether OpenGL itself works.
A3. **Registration**: `OpenGLDriverName` (REG_MULTI_SZ `spesgpu_wgl.dll`), `OpenGLVersion` (1), `OpenGLFlags` (1) in the adapter's
    driver key (INF `HKR`), DLL in System32 like the D3D10 UMD. Off switch: `HKLM\SOFTWARE\Spes\Gpu\WglEnable` = 0 makes the ICD fail
    early, Windows then has no hardware OpenGL (as today).
A4. **Test**: an OpenGL info tool (`glewinfo`/`GLview`), then glxgears-like demos, then the games from P10 (Godot `--rendering-driver
    opengl3`). Only ARM64 apps at first. x64 apps under emulation need an ARM64EC (or x64) build of the ICD: later.
A5. **Present, second version: DXGI swap chain** (as `dxgi_framebuffer.cpp`): needs D3D11 on our UMD inside the GL process (Stage B)
    and `resource_from_handle(WINSYS_HANDLE_TYPE_WIN32_HANDLE)` in freedreno: open the shared allocation with `D3DKMTOpenResource`,
    read `struct spesgpu_alloc` from its private data, `GEM_OPEN` the BO named there (as `SpesWddmOpen` does for D3D10).

## Stage B: Direct3D 11 for apps

B1. `UmdAllowList` (REG_MULTI_SZ, process file names) next to `UmdDwmOnly`: lets single apps use the Adreno UMD. Low risk, and needed
    for A5 and for testing.
B2. Known problem to fix first: Explorer's XAML parts showed horizontal strokes on topaz (`P8_gpu.md`, "OPEN ISSUE").
B3. Report the real feature level and caps, test Edge (`edge://gpu`), then a few D3D11 games; then flip `UmdDwmOnly` to 0.

## Stage C: Vulkan ICD (Turnip)

Checked in the Mesa tree on 2026-12-17 [from the code]:
- Turnip knows our GPU: `freedreno_devices.py` lists `GPUId(610)` together with 605, 608 and 612 (`a6xx_gen1_low`, 16 VSC pipes,
  16 KiB compute shared memory). The same entry already drives the D3D10 UMD, so its basic values are proven on the phone.
- A backend is a `struct tu_knl` (`tu_knl.h`): device init, submit queues, BO init / map / finish, queue submit, plus the vk_sync type.
  Existing ones: `tu_knl_drm_msm.cc` (Linux msm, 1277 lines), `tu_knl_kgsl.cc` (Android kgsl, 1615 lines), virtio.
- kgsl has no DRM sync objects either. Its `kgsl_syncobj` is a user-mode sync: unsignaled, signaled, a (queue, timestamp) pair, or a
  sync file; waits go to the kernel per timestamp (`wait_timestamp_safe`). Our KMD has exactly that: one ring and `MSM_WAIT_FENCE`.

C1. **Backend `tu_knl_wddm.cc`**: BOs, mapping and submit from `tu_knl_drm_msm.cc` (same msm ioctls, through the `fd_wddm` escape
    shim), sync from `tu_knl_kgsl.cc` with the timestamp waits on `MSM_WAIT_FENCE`. No sync files (no external semaphore/fence export
    at first). Enumeration: a Windows entry point that opens the adapter with `D3DKMTEnumAdapters2` + `D3DKMTOpenAdapterFromLuid`, picks
    the one whose escape `SPESGPU_NR_VERSION` answers "msm", and creates a D3DKMT device for the escapes.
C2. **Windows build of Turnip**: the largest part. Turnip includes Linux headers throughout (`xf86drm`, `sync_file`, `fcntl`, `poll`,
    `sys/mman`); the `fd_wddm` include shims cover some. Expect many small portability patches.
C3. WSI: Mesa's win32 WSI with a CPU blit to the window (software present), like A2.
C4. Registration: `VulkanDriverName` in the adapter's driver key, plus the ICD JSON (`spesgpu_icd.json`).
C5. KMD: likely nothing new at first. Later a real wait on several fences and per-queue priorities.
C6. Then DXVK on top for D3D9/10/11 games.

## Stage D: D3D11 Video / DXVA2

The `d3d10umd` frontend has no video DDIs. Hardware decode already works through `SpesVenusMft.dll` (Media Foundation). Edge and the
UWP player want `ID3D11VideoDevice`, i.e. the D3D11 video DDIs in the UMD, backed by `SpesVenus`. Largest item; after A to C.

## Order and status

| Step | State |
|---|---|
| A1 WGL target on freedreno | **works on the phone 2026-12-17** [measured]: `glinfo` reports vendor freedreno, renderer FD610, OpenGL 4.6 Compatibility, GLSL 4.60, Mesa 24.3.0-devel (CI run 50015657170) |
| A2 GDI present | works [measured]: test picture read back correctly; 64.7 fps clear+swap in a 320x320 window (CPU copy per frame) |
| A3 registration | installed with `12-opengl.cmd`; **needs a restart** - dxgkrnl reads `OpenGLDriverName` only when the adapter starts (before the restart `D3DKMTQueryAdapterInfo(KMTQAITYPE_UMOPENGLINFO)` returned an empty name and apps got GDI Generic); not in the INF yet |
| B1 `UmdAllowList` | builds (patch 0006), not tried |
| A4, A5, B2, B3, C, D | open |

Mesa patches for stage A: 0005 (wgl target), 0007 (Mesa's C++ `float16_t` clashes with clang's ARM64 `arm_neon.h`; renamed
`mesa_float16_t`), 0008 (`util/strndup.h` steps aside for the shim's `fd_wddm_strndup`).

### First test on the phone (A4) - passed 2026-12-17

Run `glinfo.exe` from a folder the signed-in user can read (`C:\Users\Public\...`; from `C:\Windows\Temp` the scheduled task fails with 0x80070005). `wgl-<pid>.log` was not written with `UmdLog`=1: to check.


Files ready on the PC in `D:\Extras\spes-images\gl-test` (DLLs from CI run 50015657170, `glinfo.exe` from 50015657268):
1. Copy the folder to the phone, e.g. `C:\spes\install\gl-test`; set `HKLM\SOFTWARE\Spes\Gpu` `UmdLog` = 1 for a log.
2. Run `12-opengl.cmd` as administrator.
3. Run `glinfo.exe` in the signed-in session (not over SSH directly: use a scheduled task with an interactive logon). Expect renderer
   "FD610" or similar, "RESULT: hardware OpenGL drew correctly", and a low fps number (CPU copy per frame).
4. Logs: `C:\Windows\Logs\spes\wgl-<pid>.log`, KMD log as usual. If anything breaks: `undo-opengl.cmd`.
