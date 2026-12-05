<!-- SPDX-License-Identifier: GPL-3.0-only -->
# `box/sandbox` — Unprivileged Linux Adapter Process Sandbox

Zero-dependency C11 library (`lume_adapter_sandbox`) and CLI launcher (`lume-sandbox-exec`) that confine LumeWorkspace separate-process adapters (`lume-capture`, `lume-remote-experimental`, and third-party helpers such as `ffmpeg`, `mediamtx`, and `uxplay`) **without root privileges**.

## Defense-in-Depth Layers

| Layer | Mechanism | Linux (≥ 5.13) | Non-Linux (macOS / Windows) |
| --- | --- | --- | --- |
| **FD hygiene** | `SYS_close_range` with `/proc/self/fd` (or `/dev/fd`) fallback; closes all FDs `> 2` except explicit `keep_fds[]` | Enforced | POSIX enforced (`/dev/fd`), Windows `ENOTSUP` |
| **Core & dumpability** | `RLIMIT_CORE = 0`, `prctl(PR_SET_DUMPABLE, 0)` | Enforced (`RLIMIT_CORE=0` persists across `execve()`; `PR_SET_DUMPABLE=0` applies in-process — Linux `execve()` resets `mm->dumpable`, while `RLIMIT_CORE=0` + seccomp `ptrace=EPERM` persist) | `RLIMIT_CORE=0` on POSIX; `DUMPABLE` `ENOTSUP` |
| **Privilege lock** | `prctl(PR_CAP_AMBIENT_CLEAR_ALL)`, `prctl(PR_SET_NO_NEW_PRIVS, 1)` | Enforced | `ENOTSUP` |
| **Resource caps** | Optional `RLIMIT_NOFILE`, `RLIMIT_AS` (clamped to current hard limit) | Enforced | POSIX enforced |
| **Filesystem confinement** | Linux **Landlock LSM** via direct syscalls (`ABI v1–v4` auto-negotiation) | Enforced; persists across `execve()` | `ENOTSUP` |
| **Syscall denylist** | **Seccomp-BPF** (`AUDIT_ARCH_X86_64` + x32 reject, or `AUDIT_ARCH_AARCH64`) returning `EPERM` on 18 dangerous syscalls | Enforced; persists across `execve()` | `ENOTSUP` |

### Landlock Policy

- **Default read/exec paths** (`include_default_system_ro = true`): `/usr`, `/lib`, `/lib64`, `/bin`, `/sbin`, `/etc/ld.so.cache`, `/etc/ssl/certs`, `/dev/urandom`, `/proc/self`, plus `/dev/null` (read/write sink only, no execute).
- **Caller `--ro PATH`**: read + execute on the explicit file/directory hierarchy.
- **Caller `--rw PATH`**: read + write + socket/file creation (`MAKE_REG`, `MAKE_DIR`, `MAKE_SOCK`, `MAKE_FIFO`, `MAKE_SYM`, `REMOVE_*`, `REFER`, `TRUNCATE`) **without** `FS_EXECUTE` (W^X on writable scratch/socket directories).
- **Root guard**: paths resolving to `/` (even via symlinks or `..`) are rejected with `-EINVAL`.
- **Anonymous shared memory**: `memfd_create()` + `F_ADD_SEALS` works cleanly under Landlock, keeping `AF_UNIX SOCK_SEQPACKET` + sealed `memfd` video transport zero-copy.

### Seccomp-BPF Denied Syscalls (`EPERM`)

`ptrace`, `kexec_load`, `kexec_file_load`, `bpf`, `perf_event_open`, `mount`, `umount2`, `pivot_root`, `swapon`, `swapoff`, `init_module`, `finit_module`, `delete_module`, `acct`, `keyctl`, `add_key`, `request_key`, `userfaultfd`.

Architecture mismatches (e.g. 32-bit compat or x32 ABI syscalls on x86_64) terminate the process (`SECCOMP_RET_KILL_PROCESS`).

## Modes

- `off`: no-op.
- `best-effort`: applies every supported layer on the host; skips unsupported kernel/OS layers cleanly with `last_errno = ENOTSUP` in `LumeSandboxReport`, while still failing closed on invalid configs or missing caller paths.
- `strict`: fails closed (`-ENOTSUP`) if any enabled layer is unavailable on the host.

## Build & Test

```bash
cmake -S box/sandbox -B build-sandbox -DLUME_SANDBOX_ENABLE_SANITIZERS=ON
cmake --build build-sandbox -j4
ctest --test-dir build-sandbox --output-on-failure
```

## CLI Usage (`lume-sandbox-exec`)

```bash
# Probe host kernel support as JSON
./build-sandbox/lume-sandbox-exec --probe --json

# Confine ffmpeg strictly to an ephemeral work directory
./build-sandbox-exec --mode strict --rw /tmp/lume-work -- \
  ffmpeg -hide_banner -loglevel error -y \
  -f lavfi -i testsrc2=size=320x180:rate=30:duration=1 \
  -c:v libx264 -preset ultrafast -f h264 /tmp/lume-work/out.h264
```

## Opt-In Adapter Flags

- `lume-capture --run ... --sandbox off|best-effort|strict` (default `off`; with `--backend v4l2 --sandbox strict`, pass explicit `--device /dev/videoN` so only that device node is allowlisted)
- `lume-remote-experimental --self-test|--validate-manifest ... --sandbox off|best-effort|strict` (default `off`)
