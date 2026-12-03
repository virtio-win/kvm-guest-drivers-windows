# viogpu3d

A WDDM 2.0 render and display driver for a virtio GPU with 3D, on Venus (Vulkan) contexts and blob resources. It
lives in its own directory with its own copy of viogpu's common code, names, GUIDs and INF, so the display-only
driver in `viogpu` does not change.

## Status

- Built only with clang and lld-link against the WDK 10.0.28000 NuGet packages, for ARM64 and x64, without WPP
  preprocessing and Inf2Cat. Not built with MSVC or the EWDK yet, and SDV, CodeQL and DVL have not run on it. There is
  no x86 build.
- Run only in Windows 11 ARM64 guests on OSMates, a macOS host with Venus through virglrenderer on Mesa's KosmicKrisp.
  Not run on QEMU and not on x64 Windows.
- What ran there, with the user-mode drivers of `umd/` (a separate change): the driver starts and dxgkrnl reports
  the adapter as render and display, WDDM 2.0, GpuMmu; DWM composes the desktop on it; Direct3D 11 and 12 windows
  present; D3D9 apps get a HAL device through D3D9On12; a GPU timeout on a Venus ring node resets that node alone, not
  the adapter.
- Without its user-mode driver dxgkrnl fails the adapter after a successful start (code 43): it needs
  `UserModeDriverName` in the adapter's software key.

## Device

- Needs `VIRTIO_GPU_F_VIRGL` and the Venus capability set. Without them the device fails to start and Windows keeps
  Microsoft Basic Display.
- Takes `EDID`, `RESOURCE_BLOB`, `CONTEXT_INIT` and `BLOB_ALIGNMENT` when offered.
- Venus needs blobs, context init and the host-visible region: shared memory region 1 of a
  `VIRTIO_PCI_CAP_SHARED_MEMORY_CFG` capability, which may sit behind a 64-bit BAR of 4 GiB.

## Hardware IDs

The INF binds the same IDs as viogpudo, QEMU's virtio-gpu line and `PCI\VEN_1AF4&DEV_1050`, with `FeatureScore=FA`.
QEMU's 2D and GL virtio-gpu devices have the same IDs, so where both packages are installed viogpudo (`F9`) stays the
default and this driver is used only when picked, for example with `pnputil /add-driver viogpu3d.inf /install` and
an update of the device to it, or Device Manager's "Let me pick". It still ranks above Microsoft Basic Display (`FB`).

## Model

- 64 nodes: 0 for the system (physical, for CDD's blts), 1 for the Direct3D runtimes' contexts, 2 for paging, 3 to 63
  for Venus rings 0 to 60. Every node but the system's reports `GpuMmuSupported`.
- One segment, a 1 GiB aperture of system memory. Page tables are written by the CPU in the implicit system memory
  segment. The device never reads a GPU virtual address: it addresses memory by resource.
- A DMA buffer completes once every fenced command it sent has signalled, in order. Preemption only between DMA
  buffers. A GPU timeout resets its node alone (`SupportPerEngineTDR`).
- The shared primary and GDI surfaces are linear Venus blobs of a context of the driver's own. Shadow and staging
  surfaces are guest memory with no host resource, which the work thread copies with the CPU for blts and fills.
- One scanout. A flip shows a 3D resource with `SET_SCANOUT` or a blob with `SET_SCANOUT_BLOB`; a flip thread reports
  vsync every 16 ms while dxgkrnl has the interrupt on. Modes come from `GET_DISPLAY_INFO` and the EDID.

## Interface for user-mode drivers

`shared/viogpu3d_uapi.h` is the interface of Mesa's Venus driver for Windows (`src/virtio/virtio-gpu/wddm_hw.h` in Mesa
merge request 38731) as it was on 2026-11-14: the same tags and layouts. The adapter info, the capset, context init,
resource info, blob map and exec buffer escapes, blob and 3D allocations, and submissions on virtual contexts.
Hardware queues are not implemented: a Venus driver with a fallback then opens one context per ring on nodes 3 to 63.

The merge request has moved on since: its adapter info has no `supports_3d` and `has_shmem` but a DRM context, it
numbers nodes by engine, and it uses hardware queues only. This driver has to follow those changes before that Venus
driver runs on it.

## Not done

- Hardware queues (WDDM 2.5 and later) and the GPU's own scheduling, and the rest of the current interface of Mesa
  merge request 38731 (above).
- A lost device after a power transition: the host has lost its contexts and resources, and the driver does not report
  it yet.
- Several scanouts, the hardware cursor, HDR.
- A D3D9 DDI. D3D9 apps that ask for D3D9On12 get a HAL device.
- Building the user-mode drivers in this repository's CI.

## Building

As the other drivers: `buildAll.bat` in this directory, or `virtio-win.sln`.

## Credits

- viogpu, whose common code this copies: Vadim Rozenfeld and Red Hat.
- viogpu3d of pull request 943 by Max R: the VidPN code and the shape of the driver.
- The user-mode interface: anonymix007's Mesa merge request 38731.
