# viosock/tests/run — manual + CI test harness

Bash scripts and per-direction test lists that drive the `vsock_test`
interop suite (upstream Linux `tools/testing/vsock`) against a Windows
guest running the viosock driver.

Two flows are supported from the same set of scripts:

* **CI drop** — start from a libvirt domain name + an artifact package
  and let `prepare-ci.sh` build everything (Linux `vsock_test`, guest
  cert/testsigning, driver install, test binaries) end-to-end.
* **Dev bed** — the driver and `vsock_test.exe` are already on the
  guest; you just want to re-run the sweeps. Point `run-all.sh` (or an
  individual `run-*.sh`) at a config file and go.

## Layout

| File               | Purpose |
|--------------------|---------|
| `_lib.sh`          | Sourced helpers: config parse/discover, list parse, SSH/SCP/PowerShell wrappers, `variant_to_cmd`, JUnit XML builders, port-wait. |
| `resolve-guest.sh` | Query a libvirt domain via `virsh`, emit a config file (`guest_name`, `guest_cid`, `guest_ip`, `guest_user`, `ssh_key`, `host_cid=2`). |
| `prepare-host.sh`  | Build the pinned upstream Linux `vsock_test` into `/opt/vsock-test/vsock_test`; punch `firewalld` for the control ports. Idempotent. |
| `prepare-guest.sh` | Import publisher cert, enable `bcdedit testsigning`, add the Windows firewall rule for TCP 12345/12346, reboot if needed. |
| `install-driver.sh`| `scp` the package to `C:\viosock-pkg`, run `pnputil /add-driver /install` (tolerates "up-to-date"). |
| `install-tests.sh` | `scp` `vsock_test.exe` (+ `vsock_test_x86.exe` if present) into `guest_bin_dir` (default `C:`). |
| `prepare-ci.sh`    | Orchestrator: `resolve-guest → prepare-host → prepare-guest → install-driver → install-tests`. |
| `setup-env.sh`     | Inter-run cleanup on the guest (kill stray `vsock_test.exe`, verify the viosock PnP device). |
| `run-forward.sh`   | Forward sweep: Linux = vsock acceptor, Windows = connector. |
| `run-reverse.sh`   | Reverse sweep: Windows = vsock acceptor, Linux = connector. |
| `run-loopback.sh`  | Loopback sweep: both roles on the Windows guest. |
| `run-all.sh`       | Orchestrates `setup-env → forward → reverse → loopback`; aggregates exit code, optionally emits JUnit per suite. |
| `forward.list` / `reverse.list` / `loopback.list` | Test IDs to run per direction. |
| `prepare-perf-host.sh` | Build (dev) or install (CI, via `--linux-bin`) the Linux `vsock_perf` at `/opt/vsock-test/vsock_perf`. Reuses the kernel sources `prepare-host.sh` already extracted. Idempotent. |
| `install-perf.sh`  | scp `vsock_perf.exe` into `guest_bin_dir` on the guest. Meant to be re-run after every Windows-side rebuild. |
| `prepare-perf.sh`  | Thin orchestrator: calls `prepare-perf-host.sh` then `install-perf.sh`. One-shot dev/CI first-time setup. |
| `run-perf.sh`      | Automated `vsock_perf` sweep: forward + reverse × default and large buffer. Prints an RX/TX-Gbps summary. |
| `perf-one.sh`      | One-shot manual `vsock_perf` run for interactive tuning — pick direction + any perf knobs on the CLI. |
| `run-stress.sh`    | Bidirectional multi-connection stress on `vsock_perf`. |
| `_migr.sh`         | Sourced helpers shared by the migration runners: restore-CID plan, `virsh save`/`restore`, guest-up wait, driver state. |
| `run-migration.sh` | Driver stability across `virsh save`/`virsh restore` under `run-stress.sh` load — verifies the transport-reset path. |
| `_wsk.sh`          | Sourced helpers driving the kernel-mode WSK perf driver (service `wskperf`) through its registry keys. |
| `install-wsk.sh`   | scp `viosockwsk-perf.sys` into `guest_wsk_dir` (default `C:\wsk-test`) and create the `wskperf` kernel service if missing. Manual only. |
| `run-wsk-stress.sh` | Multi-connection stress through the kernel WSK path (forward, then reverse). Manual only. |
| `run-wsk-migration.sh` | Driver stability across `virsh save`/`restore` under kernel WSK load. Manual only. |


## Config file

The config is a `key = value` file. `#` starts a comment; whitespace
around `=` is ignored. Fields consumed by the runners:

| Key             | Meaning                                                            |
|-----------------|--------------------------------------------------------------------|
| `guest_name`    | libvirt domain name (used by `prepare-host` / `resolve-guest`).   |
| `guest_cid`     | vsock CID of the guest.                                            |
| `host_cid`      | vsock CID of the host (nearly always `2`).                         |
| `guest_ip`      | IPv4 the runners SSH into and use as `--control-host`.             |
| `guest_user`    | SSH login (default: `Administrator`).                              |
| `ssh_key`       | Path to the SSH private key; `~` is expanded.                      |
| `guest_bin_dir` | Where `vsock_test.exe` lives on the guest (default: `C:`).         |
| `linux_ver`     | Kernel version `prepare-host.sh` builds `vsock_test` from (default: `6.19.8`). See *Kernel version pin* below. |
| `max_test_id`   | Cap `test_cases[]` id fed to forward/reverse sweeps. See *Kernel version pin* below. |

`resolve-guest.sh` produces this file from a libvirt domain name and
an SSH key path. In dev flows you can also write it by hand.

## Config discovery

Every runner accepts `--config <path>`. When omitted, `_lib.sh` looks in
this order:

1. `--config <path>` (explicit).
2. `$VSOCK_CI_CONFIG` env var.
3. Exactly one `*.config` under `/tmp/vsock-ci/` (the CI-standard drop
   location — this is where `prepare-ci.sh` writes by default).
4. Exactly one `*.config` next to the script (in-repo dev flow).
5. Exactly one `*.config` in `../..` (i.e. the `viosock/` dir).

Multiple candidates → the script prints them and exits 2 so you can
disambiguate. None → same, with an error explaining what to do.

## Contract

**Enabled = must pass.** No "expected failures". A failing enabled row
is a regression, and the runner exits non-zero. To exclude a row (bug,
Linux-only feature, WIP), comment its line in the corresponding `*.list`
file **and include a `disabled: <reason>` note** on the same line — the
next reader has to know why. Runtime feature detection is not "skipped"
— if the guest fails a feature probe, that's a failure, not a skip.

`vsock_test` binary is a **faithful mirror of upstream**: `test_cases[]`
IDs must match, or `--pick N` desyncs between guest and host. Unimplemented
Windows-side callbacks are wired to `NULL`; `run_tests()` prints
`not implemented on this platform` and exits non-zero when it hits one —
which is exactly the "failure" the list is supposed to filter out.

## Kernel version pin

The Windows-side `vsock_test.exe` is a mirror of a specific upstream
`tools/testing/vsock/vsock_test.c` release. We pin it to **6.19.x**
(currently `6.19.8`) rather than an older release because the
`test_cases[]` table has grown substantially and the extra coverage is
worth having available:

| Kernel | `test_cases[]` count | New vs previous |
|--------|----------------------|-----------------|
| 6.12   | 26                   | baseline        |
| 6.19   | 36                   | +10 (ids 27..36) |

The 10 additions cover `leak accept queue`, `MSG_ZEROCOPY` leak /
completion-skb regressions, `transport release use-after-free`,
`retry failed connect()`, `SO_LINGER` NPD + `close()` on unread,
`transport change` NPD/lockdep warn, and `SIOCINQ` on both
`SOCK_STREAM` and `SOCK_SEQPACKET`.

IDs are always appended in upstream, so 1..26 stay stable across
versions — a 6.19-based guest binary is fully wire-compatible with a
6.12 host binary for the shared range. Only ids > 26 are unknown to a
6.12 host, and a `--pick` against them fails immediately on the host
side.

### Aligning with an older host kernel

When the Linux host runs an older kernel than the guest binary is
mirrored from (e.g. release ships kernel 6.12), cap the sweep to the
last id the host binary knows. Two independent knobs, both set once in
the config file:

```ini
# viosock/<host>.config
linux_ver    = 6.12
max_test_id  = 26
```

* `linux_ver` — what `prepare-host.sh` builds the Linux-side
  `vsock_test` from. Idempotency stamp under `<out-dir>/.linux-ver`
  triggers a rebuild when the version changes. Also settable via the
  `--linux-ver` CLI flag.
* `max_test_id` — cap on the ids forward/reverse sweeps send to the
  host. Rows in `*.list` with id > cap are skipped; the guest-only
  loopback sweep ignores the cap (both bins are always the same).
  Fallback order for a run: `--max-id <n>` CLI > `MAX_TEST_ID` env >
  `max_test_id` from the config file > unlimited.

Loopback is unaffected: both sides run our Windows-side binary, so the
full `test_cases[]` table is always available regardless of the host
kernel.

## Variants (id ↔ Windows command)

Every list row carries a `variant` column. The `<id>` matches upstream
`vsock_test` (both sides pick the same numeric ID), and `variant` picks
which **Windows-side** invocation to run:

| variant       | Guest command                                          | Notes                                                                 |
|---------------|--------------------------------------------------------|-----------------------------------------------------------------------|
| `posix`       | `<guest_bin_dir>\vsock_test.exe`                       | The current Linux-source port through `compat.h` (Winsock2 shim).     |
| `posix-validate` | `<guest_bin_dir>\vsock_test.exe --variant posix`    | posix plus `posix_validate_all()` before the test; one row per list.  |
| `posix-fs`    | `<guest_bin_dir>\vsock_test.exe --io=file`             | posix, data calls via CRT `_read`/`_write` on `_open_osfhandle`.      |
| `wsa`         | `<guest_bin_dir>\vsock_test.exe --variant wsa`         | A native Winsock port with no `compat.h`.                   |
| `overlapped`  | `<guest_bin_dir>\vsock_test.exe --variant overlapped`  | Same exe, overlapped IO mode.                              |
| `overlapped-fs` | `<guest_bin_dir>\vsock_test.exe --variant overlapped --io=file` | overlapped, data calls via `WriteFileEx`/`ReadFile` + OVERLAPPED. |

Central mapping: `variant_to_cmd()` in `_lib.sh` — a new variant is one
`case`-branch. `variant_to_image()` returns the exe basename so
`taskkill /IM` covers every variant that shares an exe.

A single test ID may appear multiple times with different variants; each
row is an independent enabled/disabled unit, so we can (for example)
keep `posix` green while `wsa` is still being fixed.

Restrict a run to one variant with `--variant`:

```sh
./run-all.sh    --variant posix
./run-forward.sh --variant wsa
```

Omit `--variant` to run every declared variant in every list.

### File-I/O variants (`posix-fs`, `overlapped-fs`)

`--io=file` switches the unflagged send / recv of the `posix` and
`overlapped` variants to file I/O on the socket handle — CRT `_read` /
`_write` through `_open_osfhandle` resp. `ReadFile` / `WriteFileEx` with
an OVERLAPPED — which reaches the driver's `EvtIoRead` / `EvtIoWrite`
instead of the IOCTL send / recv. Flagged calls (`MSG_PEEK`,
`MSG_DONTWAIT`, `MSG_ZEROCOPY`) stay on the Winsock path because the file
calls carry no flags.

The lists enable the two `-fs` variants only for the ids that exercise a
distinct driver path (reset, EOF, multi-packet reads, shutdown, full TX
window, credit flow, send integrity) rather than for every row: the goal
is coverage of the read / write entries, not a third copy of the sweep.

`run-perf.sh` has the same knob as the `PERF_IO=file` environment
variable, `perf-one.sh` as `--io file`.

## Bit-width (`--bits` / `--x86`)

Runners take the guest bit-width as a sweep-wide flag:

```sh
./run-all.sh --bits x64   # default
./run-all.sh --bits x86   # same list, but pull vsock_test_x86.exe
./run-all.sh --x86        # shorthand for --bits x86
```

The list files don't need duplicate rows per bit-width; the same
`(id, variant)` re-runs against either binary.

## Single-test iteration (`--pick`)

While iterating on a fix, the whole list is overkill. `--pick` bypasses
the list and drives one (or several) IDs directly:

```sh
./run-reverse.sh --pick 4                # single test
./run-reverse.sh --pick 4 --pick 10      # repeatable
./run-reverse.sh --pick 4 --variant wsa  # variant defaults to posix
```

IDs given via `--pick` do not have to be enabled in the list — the point
is that you can drive an under-development or currently-disabled test
without editing the list.

## Windows-server launch mode

`run-reverse.sh` and `run-loopback.sh` launch the Windows-side server
inside a background SSH session as the configured `guest_user`. The
server process lives in sshd's per-session job object; killing the
local SSH PID after the client finishes closes that job on the guest
and tears the server down — a clean Windows-native shutdown, no
scheduled tasks or SYSTEM-context tricks.

`setup-env.sh` clears any stray `vsock_test.exe` before every sweep so
a hung server from a previous run doesn't block the port bind.

## Current inclusion stance

Every id that has a runnable body on Windows is currently enabled in
all three lists, and every enabled id runs all three variants
(`posix` / `wsa` / `overlapped`). The variant selects a different
sock_ops table — `posix` (compat.h CRT wrappers), `wsa`
(`WSASend`/`WSARecv`+2-buf split, `WSAConnect`, `WSAAccept`),
`overlapped` (WSA-family with overlapped completion, send via APC,
recv via event) — so each variant reaches a distinct LSP + driver
path, and running all three per id is real coverage, not duplication.
`reverse.list` only holds fewer ids than forward/loopback because
some tests have no meaningful server-side body (they exit early or
NULL out `run_server`); ids that DO have a server body are enabled
there too, with the full three-variant matrix.

This is deliberately generous for now: the goal is to expose whatever
fails end-to-end and triage each failure specifically. When a
particular `(id, variant)` fails for a reason we understand and don't
plan to fix in the near term (`variant`-specific gap, Linux-only
assumption, upstream test that doesn't apply), comment that ONE line
with a `disabled: <reason>` note — do not disable the whole id.
Longer term this list will be trimmed once patterns emerge (variant
that offers no unique signal for a given id, tests obsoleted by
better coverage elsewhere); until that review pass, the sweep runs
everything that can run.

### Server-ready grace period (`SERVER_GRACE_SECS`)

Between `wait_guest_port` (which detects the TCP control-port listener) and
the client connect, `run-reverse.sh` sleeps `SERVER_GRACE_SECS` seconds.
The Windows-side vsock listen socket may become ready shortly after the
control TCP port, so connecting too early can trip a `vsock connect
timeout` on the accept-race-heavy tests (test 4 is the usual canary).

Default: `1s`. Overridable from the environment without touching the
script:

```sh
SERVER_GRACE_SECS=2 ./run-reverse.sh --junit /tmp/reverse.xml
SERVER_GRACE_SECS=3 ./run-all.sh    --only reverse --junit-dir /tmp/junit
```

Bump it if a reverse test starts intermittently failing on the very
first `connect()` — that's the signal the grace is too short for the
current hardware / driver revision.

## JUnit XML output

Per-sweep JUnit XML for CI ingestion:

```sh
./run-forward.sh  --junit /tmp/forward.xml
./run-all.sh      --junit-dir /tmp/junit   # /tmp/junit/{forward,reverse,loopback}.xml
```

The XML uses `<testsuites>/<testsuite>/<testcase>`, `<failure>` embeds
client + server log content via CDATA. `time=` per case is measured with
`date +%s.%N`. CRLF is stripped from captured output before it lands in
the XML.

## Failed-only log retention

Every sweep writes `cli_<N>_<V>.log` / `srv_<N>_<V>.log` under
`--logdir` (default: `/tmp/vsock-run-<pid>`). Passing tests remove their
own logs. Failing/hung tests leave logs behind and the sweep summary
prints their absolute paths, so you can go straight from a red summary
to the actual output. `run-all.sh --logdir <dir>` gives every sweep its own
subdirectory, `<dir>/{forward,reverse,loopback}`: the file names repeat across
sweeps, and in a shared directory a passing test of a later sweep would delete
the failure logs of an earlier one.

## Running

### CI drop (from scratch)

Package `<pkg>` must contain, at minimum:

```
viosock.inf, viosock.sys, viosock.cat, viosocklib_x64.dll,
viosockwspsvc.exe, vsock_test.exe   (+ vsock_test_x86.exe if built)
VirtIOTestCert.cer                  (unless --whql or --skip-cert)
```

Run the CI preparation pipeline:

```sh
./prepare-ci.sh \
    --guest <libvirt-domain> \
    --ssh-key ~/.ssh/id_rsa    \
    --package /path/to/package
```

Then the sweeps:

```sh
./run-all.sh --junit-dir /tmp/junit
```

Useful `prepare-ci.sh` flags:

| Flag                      | Effect |
|---------------------------|--------|
| `--config <path>`         | Skip `resolve-guest`; use a pre-resolved config. |
| `--config-out <path>`     | Where `resolve-guest` writes the config (default `/tmp/vsock-ci/<guest>.config`). |
| `--ssh-user <name>`       | SSH login (default: `Administrator`). |
| `--cert-cer <path>`       | Publisher cert to import into the guest (defaults to `<pkg>/VirtIOTestCert.cer`). |
| `--skip-cert`             | Do not import a publisher cert. |
| `--skip-test-signing`     | Do not enable `bcdedit testsigning`. |
| `--skip-reboot`           | Do not reboot after testsigning was just enabled. |
| `--whql`                  | Shorthand for `--skip-cert + --skip-test-signing` (WHQL-signed driver). |
| `--skip-host-prep`        | Skip building the Linux `vsock_test`. |
| `--skip-guest-prep`       | Skip cert/testsigning. |
| `--skip-driver`           | Skip `install-driver.sh`. |
| `--skip-tests`            | Skip `install-tests.sh`. |
| `--linux-ver <ver>`       | Kernel version to build `vsock_test` from (default hard-coded in `prepare-host.sh`, currently 6.19.8). |

### Dev bed (driver already deployed)

If the driver and `vsock_test.exe` are already on the guest, skip
`prepare-ci.sh` entirely and drive the sweeps against your dev config:

```sh
./run-all.sh --config ../../dev.config
./run-all.sh --config ../../dev.config --only forward,reverse
./run-forward.sh --pick 21
```

### Single-stage invocations

Every stage can be run standalone; they all read the same config:

```sh
./resolve-guest.sh  --guest <domain> --ssh-key <key> --out /tmp/vsock-ci/x.config
./prepare-host.sh   --config /tmp/vsock-ci/x.config
./prepare-guest.sh  --config /tmp/vsock-ci/x.config --cert-cer <pkg>/VirtIOTestCert.cer
./install-driver.sh --config /tmp/vsock-ci/x.config --package <pkg>
./install-tests.sh  --config /tmp/vsock-ci/x.config --from <pkg>
./setup-env.sh      --config /tmp/vsock-ci/x.config
./run-forward.sh    --config /tmp/vsock-ci/x.config
```

## Editing the lists

Contract for edits:

* Row format: `<id>  <variant>  <free-text description>`.
* Disabled = leading `#`, MUST include `disabled: <reason>` on the same
  line (grep-able).
* Comment blocks with `#`-only lines are fine for section headers.
* When a fix lands: uncomment the row, drop the `disabled:` note.
* IDs are stable — they map to positions in `test_cases[]` inside
  upstream `vsock_test.c` and are the same `--pick N` on both sides.
* Adding a new `(id, variant)` pair for an existing ID is fine: two rows
  with the same id and different variants coexist and are treated
  independently.
* Do **not** add tests unique to this fork. Adding a row shifts every
  subsequent index in `test_cases[]` and desyncs `--pick N` against a
  stock upstream host binary. Validate new behavior through `vsock_perf`
  or an existing upstream test instead.

Sanity check what the runner sees for a list, all variants:

```sh
awk '/^[[:space:]]*#/||/^[[:space:]]*$/{next} {if($1~/^[0-9]+$/&&$2!=""&&$2!~/^[0-9]/) print $1"\t"$2}' forward.list
```

That's the same parse as `read_list` in `_lib.sh`; append the variant
name as an extra `awk` guard to see only one variant.

## PowerShell helper (`_guest_ps`)

`_guest_ps <script>` in `_lib.sh` runs a PowerShell snippet on the guest
via `-EncodedCommand` (base64-UTF16LE). It sidesteps every cmd/ssh
quoting layer, so the snippet can contain literal quotes, `$` sigils,
and heredocs without escaping. Prefer it over hand-quoting cmd strings
for any PowerShell work on the guest.

## vsock_perf harness

`vsock_perf` is the throughput benchmark ported from
`linux-6.19.8/tools/testing/vsock/vsock_perf.c`. Unlike `vsock_test`, it
has no TCP control channel — the two peers talk only over vsock — so
there is no port-wait; a small `SERVER_GRACE_SECS` sleep between
receiver launch and sender start covers the bind race.

### Setup — two scripts, one orchestrator

The setup splits into two independent scripts on purpose — dev bench
re-runs one of them much more often than the other. **vsock_test is a
hard prerequisite**: run `prepare-host.sh` once before touching the
host-side script so the pinned kernel tarball is fetched/extracted.

* **`prepare-perf-host.sh`** — the Linux side.
  Dev path: `make vsock_perf` in the kernel tree `prepare-host.sh`
  extracted, install to `/opt/vsock-test/vsock_perf`. Idempotent.
  CI path: `--linux-bin <file>` skips the `make` and just copies the
  pre-built artifact into place.
  Re-run only after bumping the pinned kernel version (or in every CI
  invocation with `--linux-bin`).

* **`install-perf.sh`** — the Windows side. `scp vsock_perf.exe`
  (+ x86 sibling if present) into `guest_bin_dir`. Cheap; re-run after
  every Windows-side rebuild (agent or manual).

* **`prepare-perf.sh`** — thin orchestrator that calls both, meant for
  first-time dev setup or a CI job that wants a single command.

Typical dev-bench sequence:

```sh
# once, ever:
./prepare-host.sh
# once, then only after a kernel bump:
./prepare-perf-host.sh
# after every Windows-side rebuild:
./install-perf.sh \
    --config ./x.config \
    --from   ../vsock_perf/x64/Win11Release/vsock_perf
```

Or all in one call for the initial setup:

```sh
./prepare-perf.sh \
    --config /tmp/vsock-ci/x.config \
    --from   viosock/tests/vsock_perf/x64/Win11Release/vsock_perf
```

CI shape (perf is *not* in `prepare-ci.sh` / `run-all.sh` yet):

```sh
./prepare-perf-host.sh --linux-bin /path/to/staged/vsock_perf
./install-perf.sh      --config <cfg> --from /path/to/staged/win-pkg
./run-perf.sh          --config <cfg> --logdir /path/to/perf-log
```

Both installers accept `--skip-host` / `--skip-guest` (on the
orchestrator) to bypass either half.

### Automated sweep

`run-perf.sh` runs four throughput measurements — two directions ×
two buffer sizes:

```sh
./run-perf.sh                      # both directions, default+large buffer
./run-perf.sh --only forward       # forward only
./run-perf.sh --only reverse
```

Everything is env-tunable (defaults shown in brackets):

| Var                 | Default | Meaning                                                   |
|---------------------|---------|-----------------------------------------------------------|
| `PERF_BYTES`        | `1G`    | Total bytes per run.                                      |
| `PERF_BUF_DEFAULT`  | `64K`   | Buffer for the "default" run.                             |
| `PERF_BUF_LARGE`    | `1M`    | Buffer for the "large" run.                               |
| `PERF_VSK_SIZE`     | unset   | `--vsk-size` (SO_VM_SOCKETS_BUFFER_SIZE) if set.          |
| `PERF_RCVLOWAT`     | unset   | `--rcvlowat` if set.                                      |
| `PERF_PORT`         | `12347` | vsock port.                                               |
| `PERF_NO_POLL`      | unset   | If set, pass `--no-poll` to the Windows-side receiver in `reverse` (drivers without WSAPoll on accept()ed vsock sockets). Linux side never sees it. |
| `SERVER_GRACE_SECS` | `1`     | Sleep between receiver launch and sender start.           |

Example overriding:

```sh
PERF_BUF_LARGE=4M PERF_BYTES=8G ./run-perf.sh --only forward
```

Output — per-run RX/TX Gbps line and a final table. Raw stdout of both
sides lives in `--logdir <dir>` (default `/tmp/vsock-perf-<pid>`).

### One-shot manual

`perf-one.sh` runs a single configuration for interactive tuning:

```sh
./perf-one.sh --direction forward --buf-size 256K
./perf-one.sh --direction reverse --bytes 4G --buf-size 1M --vsk-size 4M
./perf-one.sh --direction forward --rcvlowat 65536
```

Prints raw stdout of both sides + a one-line summary. Same env vars
apply as fallback defaults; every knob is also settable per-call
(`--bytes`, `--buf-size`, `--vsk-size`, `--rcvlowat`, `--port`,
`--grace`, `--variant`, `--bits`).

### Variants (planned)

Both `run-perf.sh` and `perf-one.sh` accept `--variant posix|wsa|
overlapped`. Only `posix` works today; `wsa` and `overlapped` are
placeholders for a future native-Winsock port that will pick a
different binary or extra flags (mirrors the same knob in
`variant_to_cmd` for `vsock_test`).

## Stress harness

`run-stress.sh` fans out many concurrent `vsock_perf` pairs in three
directions at once — forward (guest -> host), reverse (host -> guest)
and loopback (guest -> guest via `VMADDR_CID_LOCAL`), each connection on
its own vsock port — to exercise the per-socket state machine and the
acceptor pending queue in parallel, with the wire and loopback paths
loaded together. Requires `prepare-perf.sh`. Each guest role
(receivers, senders) of a direction fans out inside one PowerShell
script, so a run opens at most four SSH sessions regardless of the
connection count.

Pass = every child returns exit 0 and the guest driver is still
Running. Aggregate RX/TX Gbps is printed for reference; per-connection
best-case belongs in `run-perf.sh`.

`--loopback` (or `STRESS_LOOPBACK=1`) is short for `--only loopback`:
the host does not participate and the driver's loopback path takes the
whole load.

Loopback has two receive-side modes (`--lb-mode` / `STRESS_LB_MODE`):
`server` (default) runs one guest `vsock_perf --accept N` on
`LB_PORT_BASE` that drains every connection in its own thread, and the
N senders all connect to that one port; `procs` runs one receiver
process per connection on `LB_PORT_BASE+i`, as forward/reverse do.

```sh
./run-stress.sh --config <cfg>                    # all three directions, 3*64 conns
./run-stress.sh --config <cfg> --connections 32
./run-stress.sh --config <cfg> --only forward,reverse   # wire only, 2*64 conns
./run-stress.sh --config <cfg> --loopback         # guest <-> guest via CID_LOCAL
```

Env-tunables (defaults in brackets):

| Var                 | Default     | Meaning                                                |
|---------------------|-------------|--------------------------------------------------------|
| `STRESS_N`          | `64`        | Connections per direction (3*N total).                 |
| `STRESS_BYTES`      | `1G`        | Bytes per connection.                                  |
| `STRESS_BUF`        | `64K`       | Buffer size (both sides).                              |
| `STRESS_LOOPBACK`   | `0`         | `1` = same as `--loopback`.                            |
| `STRESS_LB_MODE`    | `server`    | Loopback receive side: `server` or `procs`.            |
| `FWD_PORT_BASE`     | `20000`     | Base port for Linux receivers (forward).               |
| `REV_PORT_BASE`     | `30000`     | Base port for Windows receivers (reverse).             |
| `LB_PORT_BASE`      | `50000`     | Loopback port (server mode) / base port (procs mode).  |
| `SERVER_GRACE_SECS` | `3`         | Sleep between receiver launches and sender fan-out.    |
| `GUEST_STRESS_DIR`  | `C:\stress` | Guest-side scratch dir for per-connection logs.        |

## Migration harness

`run-migration.sh` checks the driver survives a `virsh save` +
`virsh restore` cycle while vsock traffic is in flight. On restore
QEMU replays `VIRTIO_VSOCK_EVENT_TRANSPORT_RESET`, exactly like the
destination side of a live migration — so this exercises the driver's
transport-reset path with parked recv/poll and per-socket teardown.

By default the restore also assigns the guest a **different CID**
(the first one above the reserved 0..3 that no other running domain on
the host holds; a restore into a taken CID fails and the guest is gone):
the harness dumps the domain XML, sed-swaps `<cid address='N'/>`, and passes the edited XML
to `virsh restore --xml`. That mirrors the cross-host live-migration
shape where a colliding CID is remapped on the destination. Set
`MIGR_CHANGE_CID=0` to keep the current CID, or `MIGR_NEW_CID=<n>` to
pick one explicitly.

Runs on the libvirt host — needs `virsh` and the local Linux
`vsock_perf`. Uses `run-stress.sh` as the load generator, so
`prepare-perf.sh` is a prerequisite.

Pass criterion (stability only):

* `save` and `restore` both succeeded,
* the guest is reachable again after restore,
* the guest driver is still Running,
* a fresh post-restore guest→host `vsock_perf` transfer completes,
* a fresh post-restore host→guest transfer to the new CID completes
  (this is the check that proves the guest driver actually adopted the
  CID we asked for on restore),
* every loopback transfer of the load completes within
  `MIGR_LOAD_TIMEOUT` — loopback (`VMADDR_CID_LOCAL`) never touches the
  transport, so the reset must leave it alone.

The load's wire transfers are expected to be reset by the save/restore
and are **not** part of the pass criterion — they are only there to
put real in-flight traffic through the reset path.

```sh
./run-migration.sh --config <cfg>
./run-migration.sh --config <cfg> --connections 32   # heavier reset
./run-migration.sh --config <cfg> --ramp 20          # longer warm-up
MIGR_CHANGE_CID=0 ./run-migration.sh --config <cfg>  # keep the CID
MIGR_NEW_CID=42   ./run-migration.sh --config <cfg>  # pick the new CID
```

Env-tunables (defaults in brackets):

| Var               | Default | Meaning                                                    |
|-------------------|---------|------------------------------------------------------------|
| `MIGR_N`          | `8`     | Connections per direction for the load (3 directions).     |
| `MIGR_LOAD_TIMEOUT` | `600` | Cap on the load's transfers; loopback ones must finish.    |
| `MIGR_BYTES`      | `4G`    | Bytes per connection (large enough to still be in flight). |
| `MIGR_RAMP_SECS`  | `12`    | Seconds of transfer before the save is injected.           |
| `MIGR_CHANGE_CID` | `1`     | `0` = restore with the same CID.                           |
| `MIGR_NEW_CID`    | unset   | Explicit new CID; empty = first free CID above 3.         |

## Kernel-mode (WSK) harness

The same stress and migration shapes driven through the in-kernel WSK
path instead of Winsock: the guest side is the test driver
`viosock/tests/viosock-wsk-perf` (`viosockwsk-perf.sys`, kernel service
`wskperf`), the host side the Linux `vsock_perf`. **Manual only** — these
runners are not part of `ci-run.sh`; run them by hand against a guest
that has the perf driver installed.

The perf driver takes its load description from the service's
`Parameters` registry key (`Mode`, `PeerCid`, `Port`, `BytesMB`,
`BufSize`, `Connections`), starts one thread per connection in
`DriverEntry` (connection *i* uses `Port+i`) and, when the last thread
finishes, writes the aggregate into the `Results` key (`Ok`, `Failed`,
`Status` = first failing NTSTATUS, `Bytes`, `ElapsedUs`, `MbitPerSec`,
`Stalls`, and `Done=1` last). `_wsk.sh` wraps that: `reg add` →
`sc start` → poll `Done` → `reg query` → `sc stop`. One service instance
plays one role at a time, so the directions run back to back.

### Setup

```sh
# build viosock/tests/viosock-wsk-perf (buildAll.bat, test-signed), then:
./install-wsk.sh --config <cfg> --from <dir with viosockwsk-perf.sys>
```

`install-wsk.sh` stops the service if it is running, copies the driver
into `guest_wsk_dir` (config key, default `C:\wsk-test`) and creates the
demand-start kernel service `wskperf` unless it already exists. The
guest needs test signing on, as for the viosock driver itself. The
Linux `vsock_perf` comes from `prepare-perf-host.sh`.

### Stress

```sh
./run-wsk-stress.sh --config <cfg>                   # 32 conns, 1 GB each, forward then reverse
./run-wsk-stress.sh --config <cfg> --connections 64 --bytes-mb 256
./run-wsk-stress.sh --config <cfg> --only reverse
```

Forward = N kernel sender threads → N Linux receivers on
`FWD_PORT_BASE+i`; reverse = N Linux senders → N kernel receiver threads
on `REV_PORT_BASE+i`. Pass per direction = the driver reports `Ok=N`,
`Failed=0`, every Linux `vsock_perf` exited 0, the service stops cleanly
(its unload joins the threads — a thread that never returns is a
finding) and VirtioSocket is still Running. The first failing NTSTATUS
is printed next to the counts.

| Var                | Default | Meaning                                   |
|--------------------|---------|-------------------------------------------|
| `WSK_N`            | `32`    | Connections per direction.                |
| `WSK_BYTES_MB`     | `1024`  | MB per connection.                        |
| `WSK_BUF`          | `65536` | Buffer size, both sides.                  |
| `WSK_TIMEOUT_SECS` | `900`   | Cap per direction (driver Done + Linux).  |
| `WSK_SERVICE`      | `wskperf` | Kernel service name on the guest.       |
| `FWD_PORT_BASE` / `REV_PORT_BASE` | `20000` / `30000` | Base ports.     |

### Migration

```sh
./run-wsk-migration.sh --config <cfg>                 # 8 kernel senders, 16 GB each
./run-wsk-migration.sh --config <cfg> --connections 32
MIGR_CHANGE_CID=0 ./run-wsk-migration.sh --config <cfg>
```

Load = N kernel sender threads → N Linux receivers; the `virsh save`
hits them mid-transfer and the restore (with a new CID by default, see
`_migr.sh`) replays the transport reset. Pass = every load connection
was established at save time, save/restore succeeded, the guest is
reachable, VirtioSocket is Running, **the load service stops within
`MIGR_STOP_TIMEOUT`** (the senders' pending `WskSend` must fail and the
threads return — a thread stuck in the reset is what this run is
after), and a fresh 8 MB kernel transfer completes in each direction,
the host→kernel one on the new CID. The load's own transfers are
expected to fail with `STATUS_CONNECTION_RESET` and are reported, not
asserted.

| Var                 | Default | Meaning                                             |
|---------------------|---------|-----------------------------------------------------|
| `MIGR_N`            | `8`     | Kernel sender connections for the load.             |
| `MIGR_BYTES_MB`     | `16384` | MB per connection (large enough to be in flight).   |
| `MIGR_RAMP_SECS`    | `3`     | Seconds of transfer before the save.                |
| `MIGR_STOP_TIMEOUT` | `120`   | Cap on stopping the load service after the restore. |
| `MIGR_CHANGE_CID` / `MIGR_NEW_CID` | `1` / unset | As for `run-migration.sh`.         |

## Notes

* Guest processes that must outlive a `virsh save`/`restore` (for
  example the `vsock_perf --addrlist-watch` CID monitor in
  `run-migration.sh`) are started as a SYSTEM scheduled task
  (`schtasks /ru SYSTEM`). A process started over ssh dies with the
  ssh session when the restore resets the guest's connections.
* `vsock_test/posix_validate.c` holds the peer-free LSP smoke checks
  that have no counterpart in upstream `vsock_test`. They run before
  the test under the `posix-validate` variant, are not numbered tests,
  and do not change `--pick`. Checks that need a peer or a particular
  socket state go into scenario tests.
