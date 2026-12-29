# VirtIO sound driver

The viosnd driver uses PortCls and WaveRT for audio playback and capture on
virtio-snd PCI devices (1AF4:1059).

With the [virtio-win build environment](../README.md) configured, run
`viosnd\buildAll.bat` from the repository root to build the driver and its
VirtioLib dependency for Windows 10 and 11 on x64 and ARM64.

To build just the Windows 11 x64 package, run the following command from
the repository root.

```bat
build\build.bat viosnd\viosnd.sln Win11 amd64
```

Each package contains `viosnd.sys`, `viosnd.inf`, `viosnd.cat` and
`viosnd.pdb` under `viosnd\Install\<Win10|Win11>\<amd64|ARM64>`.
