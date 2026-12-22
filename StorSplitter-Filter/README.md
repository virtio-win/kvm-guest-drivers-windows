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
* **Transparent I/O slicing:** Uses thread-safe WDF contexts and reference counting to split and reassemble large requests without upper-level software knowing.
* **User-mode control:** Exposes a control device (`\\.\StorSplitterCtrl`) to toggle splitting system-wide at runtime.
* **Resilient:** Non-paged allocations and graceful low-resource handling for stability under heavy I/O.

> **Scope note — segment vs. byte limits.** StorSplitter honors the per-LUN **byte**
> limit in VPD 0xB0 (`MaximumTransferLength`), which is the contract in RHEL-56722.
> Some failures in that scenario are driven by the backend's **segment count**
> (`max_segments`), which VPD 0xB0 does not carry. Honoring the byte limit resolves
> those only when the backend reports a `MaximumTransferLength` that is already
> segment-safe (i.e. ≤ `max_segments × PAGE_SIZE`). Ensuring the backend reports a
> correct per-LUN value is the host/QEMU side of the fix.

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
```
* `status` shows whether splitting is ENABLED or DISABLED.
* `enable` turns splitting on (system-wide).
* `disable` turns splitting off (pass-through).

Splitting is **enabled by default**. When enabled, oversized reads/writes are sliced automatically — no per-application changes needed. `SplitterCtrl.exe` returns a non-zero exit code on failure.

**Uninstall:** remove `StorSplitterFilter` from the disk class `UpperFilters` value,
delete the service, then reboot. Run this in an elevated **PowerShell** prompt:
```powershell
$key = 'HKLM:\SYSTEM\CurrentControlSet\Control\Class\{4d36e967-e325-11ce-bfc1-08002be10318}'
$filters = @((Get-ItemProperty -Path $key -Name UpperFilters).UpperFilters | Where-Object { $_ -ne 'StorSplitterFilter' })
if ($filters.Count -gt 0) {
    Set-ItemProperty -Path $key -Name UpperFilters -Value ([string[]]$filters) -Type MultiString
} else {
    Remove-ItemProperty -Path $key -Name UpperFilters
}
sc.exe delete StorSplitterFilter
shutdown /r /t 0
```
> **Do not delete the whole `UpperFilters` value.** It normally also lists `partmgr`,
> which Windows needs on every disk; removing it can leave the system unbootable.
> Remove the `UpperFilters` entry **before** deleting the service: a disk class that
> still names a filter whose service is gone fails to start its disks.
