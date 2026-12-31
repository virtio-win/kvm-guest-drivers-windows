# StorSplitter Filter Driver

StorSplitter is a Windows kernel-mode storage filter driver built with the Windows Driver Framework (WDF). It acts as a safety layer
between the operating system and the storage stack to prevent I/O failures caused by oversized read/write requests.

By dynamically querying each LUN for its maximum transfer limit and logical sector size (via SCSI VPD Page `0xB0` 
and disk geometry IOCTLs), StorSplitter knows exactly how much data that LUN can handle at once. When an application or the OS attempts 
a transfer that exceeds the limit, the driver transparently intercepts the request, slices it into smaller safe-sized chunks, 
dispatches them asynchronously, and seamlessly merges the results back to the caller. 

It installs as a **boot-start disk-class upper filter**, which lets it cover:
* **virtio-scsi (vioscsi) pass-through LUNs** — e.g. an FC array LUN exposed to the guest — whose SCSI inquiry comes from the host backend and therefore has no stable per-device hardware ID to match. A disk-class filter attaches regardless of inquiry. (This is the RHEL-56722 scenario.)
* **virtio-blk (viostor) disks** as well.
* the **boot/system disk**, because boot-start loading attaches the filter as the storage stack comes up rather than on demand later.

### Key Features
* **Per-LUN limit detection:** Reads each LUN's VPD Page `0xB0` `MaximumTransferLength` and logical sector size (supports 512e and Advanced Format 4Kn). Windows otherwise honors only the adapter-wide limit, which cannot express a smaller per-LUN constraint for a passed-through LUN.
* **Boot + SCSI coverage:** Boot-start disk-class upper filter — attaches to every disk including the boot disk and arbitrary vioscsi LUNs.
* **Transparent by default:** On a disk that advertises no per-LUN limit, the filter stays completely transparent (pass-through), so attaching class-wide does not throttle ordinary disks.
* **Transparent I/O slicing:** Splits a large request into chunks described by partial MDLs of the original buffer (the buffer is not mapped by the filter) and completes the original with the bytes actually transferred.
* **Request semantics preserved:** Every chunk inherits write-through (FUA), paging and no-cache flags and the I/O priority of the original request.
* **User-mode control:** Exposes a control device (`\\.\StorSplitterCtrl`) to toggle splitting system-wide at runtime.
* **Forward progress under memory pressure:** The bookkeeping of a split request is part of the request object, and each disk has a preallocated reserve (request and MDL). When a chunk cannot be allocated, the rest of the request goes out through the reserve, one chunk at a time, instead of failing. The framework also keeps a few request objects in reserve for incoming reads and writes.

> **Scope note — segment vs. byte limits.** VPD 0xB0 carries a per-LUN **byte**
> limit (`MaximumTransferLength`). In the RHEL-56722 scenario the real constraint is
> the backend's **segment count** (`max_segments`), which QEMU reports as
> `max_segments × PAGE_SIZE` bytes. A transfer of exactly that many bytes whose
> buffer does not start on a page boundary spans one page more than the backend
> accepts. StorSplitter therefore limits each transfer by the pages it touches:
> the offset of the buffer within its first page plus the transfer length must not
> exceed the limit. This also applies to requests that are small enough in bytes
> and would otherwise pass through unsplit. Reporting a correct per-LUN value
> remains the host/QEMU side of the fix.
>
> Requests the filter cannot slice (no MDL, or a chained MDL) are passed down
> unchanged, as they would be without the filter.

## Usage

Run an elevated (Administrator) command prompt. The driver must be test-signed and
the target in test mode (`bcdedit /set testsigning on`) unless production-signed,
because a boot-start driver is signature-checked at boot.

**Install** (boot-start disk-class upper filter — applies to all disks, reboot to load).
Change to the directory that contains `StorSplitterFilter.inf` and `StorSplitterFilter.sys` first:
```
rundll32.exe setupapi.dll,InstallHinfSection DefaultInstall 128 %CD%\StorSplitterFilter.inf
shutdown /r /t 0
```
This copies `StorSplitterFilter.sys` to `%windir%\System32\drivers`, creates the
boot-start service, and appends the driver to the disk class `UpperFilters`. On the
next boot PnP attaches it to every disk stack. The driver reads each LUN's VPD 0xB0
and only splits LUNs that report a real limit, so it is inert on ordinary disks.

> **Why a class filter (not a per-device package):** vioscsi pass-through LUNs carry
> the backend's SCSI inquiry, so there is no stable per-device hardware ID to match
> in an INF. A disk-class filter is the only way to attach to arbitrary LUNs. This is
> a legacy (`DefaultInstall`) install, not a Universal/PnP driver package — an
> intentional trade-off to meet the boot-disk + arbitrary-LUN requirements.

> **Boot-path note:** boot-start loading covers the boot/system disk for the running
> OS. The very earliest `winload` reads (before the Windows storage stack exists)
> are not filtered; those rely on the device/firmware honoring its own limits.

**Control at runtime** with `SplitterCtrl.exe`:
```
SplitterCtrl.exe status
SplitterCtrl.exe enable
SplitterCtrl.exe disable
SplitterCtrl.exe uninstall
```
* `status` shows whether splitting is ENABLED or DISABLED.
* `enable` turns splitting on (system-wide).
* `disable` turns splitting off (pass-through).
* `uninstall` removes the filter (see below).

Splitting is **enabled by default**. When enabled, oversized reads/writes are sliced automatically — no per-application changes needed. `SplitterCtrl.exe` returns a non-zero exit code on failure.

**Uninstall** from an elevated command prompt:
```
SplitterCtrl.exe uninstall && shutdown /r /t 0
```
The `&&` matters: the reboot must happen only if the uninstall succeeded.

`uninstall` removes `StorSplitterFilter` from the disk class `UpperFilters` value,
reads the value back to verify it, and only then deletes the service. If any step
fails it stops, reports what was and was not changed, and returns a non-zero exit
code; do not reboot in that case before `UpperFilters` and the service agree again.
`%windir%\System32\drivers\StorSplitterFilter.sys` is in use until the reboot and can
be deleted afterwards.

The INF has no `DefaultUninstall` section: the only INF directive that removes a
single string from `UpperFilters` is rejected by InfVerif for this value, and every
other form deletes the whole value.

If the tool is not at hand, the same can be done by hand in an elevated **PowerShell**
prompt. Paste it as one block: it is a single script block that stops at the first
error, so the service is never deleted while the registry entry is still there, and
the reboot happens only if every step succeeded. Entered line by line, an error in one
line would not stop the next.
```powershell
& {
    $ErrorActionPreference = 'Stop'
    $key = 'HKLM:\SYSTEM\CurrentControlSet\Control\Class\{4d36e967-e325-11ce-bfc1-08002be10318}'
    $filters = @((Get-ItemProperty -Path $key -Name UpperFilters).UpperFilters | Where-Object { $_ -ne 'StorSplitterFilter' })
    if ($filters.Count -gt 0) {
        Set-ItemProperty -Path $key -Name UpperFilters -Value ([string[]]$filters) -Type MultiString
    } else {
        Remove-ItemProperty -Path $key -Name UpperFilters
    }
    if ((Get-ItemProperty -Path $key).UpperFilters -contains 'StorSplitterFilter') {
        throw 'StorSplitterFilter is still listed in UpperFilters; the service was not deleted.'
    }
    sc.exe delete StorSplitterFilter
    if ($LASTEXITCODE -ne 0) {
        throw "sc.exe delete failed ($LASTEXITCODE); not rebooting."
    }
    shutdown /r /t 0
}
```
> **Do not delete the whole `UpperFilters` value.** It normally also lists `partmgr`,
> which Windows needs on every disk; removing it can leave the system unbootable.
> Remove the `UpperFilters` entry **before** deleting the service: a disk class that
> still names a filter whose service is gone fails to start its disks.

### Recovering a guest that no longer boots

StorSplitter is a boot-start filter on every disk. If the disk class `UpperFilters`
value names it but the driver cannot load (the `.sys` file was deleted, the service
was removed by hand, or the signature is rejected after test signing was turned
off), no disk starts and Windows stops with `INACCESSIBLE_BOOT_DEVICE`.

To recover, boot the Windows Recovery Environment (or the installation media, then
*Repair your computer* > *Troubleshoot* > *Command Prompt*). Load the virtio storage
driver there first if the system disk is not visible (`drvload <path>\vioscsi.inf`
or `viostor.inf`). Then take the filter out of the offline registry. `D:` stands for
the Windows volume, which often has a different letter in the recovery environment:
```
reg load HKLM\OFFSYS D:\Windows\System32\config\SYSTEM
reg query HKLM\OFFSYS\Select /v Current
reg query "HKLM\OFFSYS\ControlSet001\Control\Class\{4d36e967-e325-11ce-bfc1-08002be10318}" /v UpperFilters
reg add "HKLM\OFFSYS\ControlSet001\Control\Class\{4d36e967-e325-11ce-bfc1-08002be10318}" /v UpperFilters /t REG_MULTI_SZ /d partmgr /f
reg unload HKLM\OFFSYS
```
* Use the control set number that `Select\Current` reports (`ControlSet001` if it is 1).
* The `reg add` line writes the value back **without** `StorSplitterFilter`. If the
  `reg query` output listed other filters besides `partmgr`, keep them, separated by
  `\0`, for example `/d partmgr\0otherfilter`.

Windows then boots without the filter. The leftover service entry is harmless and can
be removed with `sc.exe delete StorSplitterFilter`.
