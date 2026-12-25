# Native AROS bridge

> **ADRs:** [ADR-044](../adr/ADR-044-aros-trackdisk-viewport.md),
> [ADR-045](../adr/ADR-045-native-aros-handler-shell.md),
> [ADR-046](../adr/ADR-046-hosted-aros-same-image.md),
> [ADR-047](../adr/ADR-047-hosted-aros-crash-replay.md),
> [ADR-048](../adr/ADR-048-hosted-aros-system-pivot.md),
> [ADR-049](../adr/ADR-049-hosted-aros-desktop-pivot.md),
> [ADR-050](../adr/ADR-050-external-aros-handler-lifecycle.md),
> [ADR-051](../adr/ADR-051-explicit-aros-aarch64-platform-profiles.md),
> [ADR-052](../adr/ADR-052-versioned-directory-comparison-keys.md),
> [ADR-053](../adr/ADR-053-native-macaros-retained-image-transport.md),
> [ADR-054](../adr/ADR-054-native-macaros-crash-replay-extraction.md),
> [ADR-055](../adr/ADR-055-aros-m68k-emulator-gate.md),
> [ADR-056](../adr/ADR-056-native-aros-m68k-alpha0-and-replay.md),
> [ADR-057](../adr/ADR-057-plain-m68000-emulator-gate.md),
> [ADR-058](../adr/ADR-058-m68000-memory-and-restart-lifecycle.md),
> [ADR-059](../adr/ADR-059-guest-failure-diagnostics-are-gate-verdicts.md),
> [ADR-060](../adr/ADR-060-mountable-alpha0-completion-gate.md) · **Spec:** none ·
> **Tests:** [aros-system-volume-qualification](../testing/aros-system-volume-qualification.md) · **Milestones:** M06

The native integration is deliberately split at a stable C ABI:

```text
DosPacket / BPTR / BSTR / DateStamp       AROS trackdisk or image device
                 |                                      |
     native/aros/afsplus_packet.c       native/aros/afsplus_trackdisk.c
                 |                                      |
                 +---------- api/afsplus_aros.h --------+
                                      |
                             afsplus-aros-ffi.a
                                      |
                         adapter -> VFS -> AFS+ core
```

The shared C translator owns AROS structure conversion and native wrapper
lifetime without calling Exec or DOS. The bounded trackdisk adapter owns
checked partition arithmetic and logical-block bounds, also without calling
Exec or DOS. A small target handler still owns the message port,
startup/shutdown and device requests. The static library owns filesystem,
numeric lock/file-handle and durability semantics.

<!-- toc -->

- [Reproduce the bridge qualification](#reproduce-the-bridge-qualification)
- [Reproduce the Hosted target run](#reproduce-the-hosted-target-run)
- [AArch64 platform profiles](#aarch64-platform-profiles)
- [Distribution builds per CPU](#distribution-builds-per-cpu)
  - [The x86_64 profile](#the-x8664-profile)
  - [What x86_64 and m68k still lack](#what-x8664-and-m68k-still-lack)
- [Trackdisk viewport](#trackdisk-viewport)
- [Qualification diagnostics](#qualification-diagnostics)
- [Native lifecycle](#native-lifecycle)
  - [Names on the packet boundary](#names-on-the-packet-boundary)
- [Native handler shell](#native-handler-shell)
- [Snapshot admission, capture and read-only views](#snapshot-admission-capture-and-read-only-views)
- [Runtime qualification stages](#runtime-qualification-stages)

<!-- /toc -->

## Reproduce the bridge qualification

On the MacAROS development machine:

```sh
tools/check-aros-ffi.sh
```

The script performs these independent gates:

1. the host operation matrix through the exported Rust functions;
2. runnable host `DosPacket` and bounded trackdisk viewport matrices compiled
   with genuine AROS AArch64 headers;
3. the standalone C11 header check;
4. a release staticlib build with MacAROS's `aarch64-unknown-aros.json`, plus
   exported-symbol checks;
5. compilation of the public headers, packet translator, trackdisk adapter and
   native handler shell under AArch64 Clang, plus
   m68k GCC, including the generated handler entry; and
6. an intermediate AArch64 link which rejects unresolved AFS+ symbols, followed
   by `genmodule`, compilation of the MacAROS Rust platform glues and a complete
   AROS handler-module link which must have no undefined symbols; and
7. a machine-code audit requiring AROS AArch64 `ET_REL` identity and rejecting
   every `x18` or architectural TLS-register instruction.

Defaults assume sibling `Macaros`, `~/Source/aros-project/aros-build`, `~/Source/aros-project/aros-crosstools` and
`~/Source/aros-project/aros-m68k-build` trees. Override `MACAROS_ROOT`, `AROS_BUILD`,
`AROS_CROSSTOOLS`, or `AROS_M68K_BUILD` when needed. A host without the m68k SDK
may set `AFSPLUS_AROS_SKIP_M68K_ABI=1`; release qualification must not skip it.

The Rust build uses `nightly-2026-06-27` by default because that is the version
paired with the current MacAROS Rust target and `rust-aros` standard library.
Override `AFSPLUS_AROS_RUST_TOOLCHAIN` only with a correspondingly rebased
target and standard library.

The toolchain's `lib/rustlib/src/rust` must be the `rust-aros` tree, not the
stock `rust-src` component. Cargo does not follow that link when it decides
what to rebuild, and the `std` build script is a host program: it is cached
under `<target dir>/release/build/std-*` and `<target dir>/release/.fingerprint/std-*`,
outside the `aarch64-unknown-aros` directory. A script left there by a build
against the stock source keeps marking AROS as an unsupported platform, and
every crate that names `std` then fails with `E0658` (`restricted_std`). After
changing what the link points to, remove those two paths and the
`<target dir>/aarch64-unknown-aros` directory.

The archive is looked up under `CARGO_TARGET_DIR` when that variable is set,
otherwise under `target` in the repository; `AFSPLUS_AROS_RUST_ARCHIVE` names
it explicitly.

## Reproduce the Hosted target run

The Hosted gates
([`check-hosted-aros-alpha0.sh`](../tools/check-hosted-aros-alpha0.sh),
[`check-hosted-aros-s1.sh`](../tools/check-hosted-aros-s1.sh),
[`check-hosted-aros-dos.sh`](../tools/check-hosted-aros-dos.sh),
[`check-aros-fdsk-ordering.sh`](../tools/check-aros-fdsk-ordering.sh)) run
against a built Hosted AROS tree under `~/Source/aros-project/aros-build`, driven through
MacAROS's `graft/aros-ctl`. That tree needs six things a build of it does not
produce, and every one of them is lost when the tree is rebuilt:

1. one local change in the fork clone, `rom/dos/createnewproc.c`, followed by
   `make kernel-dos`. `CreateNewProc` makes a speculative `MEMF_31BIT`
   allocation which runs the low-memory handlers; lddemon then expunges
   `fdsk.device` in the middle of its own first open, and every gate dies
   with `SIGILL`. The change asks for `MEMF_NO_EXPUNGE`. The patch is
   [`native/aros/upstream/dos-createnewproc-noexpunge.patch`](../native/aros/upstream/dos-createnewproc-noexpunge.patch);
   nothing is committed in the clone;
2. `Libs/posixc.library` (`make compiler-posixc`), which the handler links
   against. Without it the boot stops in a requester nothing can answer;
3. `Devs/fdsk.device` (`make workbench-devs-fdsk`), the block device the
   gates mount over an image file;
4. the directory `AROS/S`. Without it the first boot has no place for a
   startup script and hangs;
5. the directory `AROS/DiskImages`, which the startup script assigns `FDSK:`
   to; and
6. `C:Mount` understanding the `SHUTDOWN` switch, which stops a handler
   without dismounting it. The fork clone's command has no such switch; the
   sibling `aros-apple-core` tree's has. The stock command is kept beside it
   as `C:Mount.stock`, which is what the gates compare against.

[`tools/prepare-hosted-aros.sh`](../tools/prepare-hosted-aros.sh) does all
six, checks the result and is idempotent, so it is what to run after every
build of the tree. It takes `AROS_BUILD`, `AROS_SOURCE`, `AROS_APPLE_CORE`,
`AROS_CROSSTOOLS` and `AROS_BUILD_TOOLS`.

Two rules about `PATH` that cost a day between them. A build of the AROS tree
needs `$AROS_CROSSTOOLS/bin` first on `PATH`; a gate run must not have it
there at all, or the gate's own host compilations pick up the AROS clang and
fail looking for `collect-aros`. The gates otherwise want `CARGO_TARGET_DIR`,
`AFSPLUS_AROS_SKIP_M68K_ABI=1` while no m68k SDK exists on the machine,
`MACAROS_ROOT`, and `AROS_SOURCE` for the fdsk gate, which is the one gate
that patches AROS and reverts it on every exit path.

There is no headless mode: `aros-ctl` opens a Cocoa window, so the run needs
a session that can. `aros-ctl tasks` dumps task backtraces of a live system
and `aros-ctl shot` takes a screenshot, which is how a boot that stops in a
requester is diagnosed; lldb attaches, the binary carrying `get-task-allow`.

## AArch64 platform profiles

The default profile is the qualified Hosted MacAROS build. Its target JSON
reserves `x18`, and every C object uses `-ffixed-x18`, because Darwin may alter
that platform register across host signal delivery. Those are Hosted runtime
requirements, not properties of the AFS+ format or handler ABI.

[`tools/check-aros-ffi.sh`](../tools/check-aros-ffi.sh) and [`tools/package-aros-alpha0.sh`](../tools/package-aros-alpha0.sh) accept the same
profile variables:

| Variable | Hosted default | Contract |
|---|---|---|
| `AFSPLUS_AROS_SDK_ROOT` | `$AROS_BUILD/bin/darwin-aarch64` | Target SDK root containing `gen` and `AROS/Developer` |
| `AFSPLUS_AROS_BUILD_TOOLS_ROOT` | `$AFSPLUS_AROS_SDK_ROOT/tools` | Host-executable `collect-aros` and `genmodule` directory |
| `AFSPLUS_AROS_EXPECTED_PLATFORM` | unset | Required `AROS_TARGET_PLATFORM` value for a release profile |
| `AFSPLUS_AROS_PROFILE_ID` | SDK platform | Human-readable package profile identity |
| `AFSPLUS_AROS_OBJDUMP` | `$AROS_CROSSTOOLS/bin/llvm-objdump` | Disassembler used by the final machine-code ABI gate |
| `AFSPLUS_AROS_OBJCOPY` | `$AROS_CROSSTOOLS/bin/llvm-objcopy` | Compacts diagnostic symbol names while retaining loader relocations |
| `AFSPLUS_AROS_RUST_TARGET_JSON` | MacAROS `aarch64-unknown-aros.json` | Rust target used with `-Zbuild-std` |
| `AFSPLUS_AROS_RUST_ARCHIVE` | derived from the JSON filename | Optional explicit `libafsplus_aros_ffi.a` output |
| `AFSPLUS_AROS_PLATFORM_GLUE_DIR` | MacAROS `hosted/rust` | Five AROS `std` C glue sources |
| `AFSPLUS_AROS_TARGET` | `aarch64-unknown-aros` | Clang driver/link target |
| `AFSPLUS_AROS_CODEGEN_TARGET` | `aarch64-unknown-none-elf` | Clang target for generated entry/glue objects |
| `AFSPLUS_AROS_ARCH_FLAGS` | `-mcmodel=large -ffixed-x18` | Whitespace-separated target ABI/codegen flags |
| `AFSPLUS_AROS_CROSS_LIB` | `$AROS_CROSSTOOLS/lib/generic` | Compiler runtime library directory |

A bare-metal MacAROS SDK plus its host build tools must provide these as one
coherent profile. In particular it must not inherit `+reserve-x18` or
`-ffixed-x18` unless that platform ABI independently reserves the register. The
build still requires the same public AROS headers/libraries and five `std`
glue symbols; no filesystem source fork is permitted. Every package records
the profile values, target-JSON hash and per-glue hashes in
`build-profile.txt`. ADR-051 records this boundary.

The first native-linked pre-hardware package is reproduced with:

```sh
AFSPLUS_AROS_PACKAGE_OUTPUT="$PWD/build/aros-alpha0-apple-aarch64" \
AFSPLUS_AROS_SDK_ROOT="$HOME/Source/aros-project/Build/aros-apple-core/apple/bin/apple-aarch64" \
AFSPLUS_AROS_BUILD_TOOLS_ROOT="$HOME/Source/aros-project/Build/aros-apple-core/apple/bin/darwin-aarch64/tools" \
AFSPLUS_AROS_EXPECTED_PLATFORM=apple-aarch64 \
AFSPLUS_AROS_PROFILE_ID=macaros-native-apple-aarch64-prehardware \
tools/package-aros-alpha0.sh
```

It reuses the qualified MacAROS AROS-AArch64 Rust target and five
glues, but links against the `apple-aarch64` SDK. Their hashes, the SDK target
configuration, host tools and ABI auditor are recorded in profile format v2.
The resulting machine-code report is a build gate, not a native runtime claim.

To materialize, without installing, everything needed for the first target
run, use:

```sh
tools/package-aros-alpha0.sh
```

It creates `build/aros-alpha0` atomically and refuses to replace an existing
package. The directory contains the complete handler, target operation probe,
DOSDriver, clean 64-MiB `fdsk.device` image, host checker report, instructions
and hashes. No MacAROS tree is modified by the packaging command.

## Distribution builds per CPU

The profiles above are variables a caller sets. A profile meant to be
*distributed* is a file, so that the same build can be repeated by someone
else: `native/aros/profiles/<id>.sh`, one per platform, holding the same
contract ADR-051 defines plus what a cross-build needs that a Hosted build
does not (the include and library roots, the defines a stock clang does not
predefine for the AROS triple, the `collect-aros` for that CPU). There are two
today, `darwin-aarch64` and `x86_64`.

[`tools/package-aros-dist.sh`](../tools/package-aros-dist.sh) `<profile>
<output-dir>` builds the handler and the four target programs with one
profile and lays them out the way a machine wants them and Pkg, the project's
package manager, publishes them: `L/afsplus-handler`,
`C/AFSPlusInfo`, `C/AFSPlusTour`, `C/AFSPlusClone`, `C/AFSPlusDriverProbe`,
`Devs/DOSDrivers/AFSPLUS.example`, a `ReadMe` a person can act on,
`abi-report.txt`, `build-profile.txt` (format v3) and `SHA256SUMS`. With a
`pkg` on `PATH` or in `AFSPLUS_PKG` it also writes `MANIFEST.txt`, the
description a publish would sign; signing needs a key this script never sees,
so it stops there. It installs nothing and starts nothing.

### The x86_64 profile

AROS on a PC is the build most people would install. It is cross-built on
macOS: the Homebrew LLVM clang knows the `x86_64-unknown-aros` triple, the
headers and libraries come from the `Developer` directory of an x86_64 AROS
nightly, and the link goes through a `collect-aros` built for x86_64, because
that tool is fixed to one CPU at build time. Pkg's `tools/build-aros-x86_64.sh`
builds it; the profile reuses it rather than building a second one.

[`native/aros/x86_64-unknown-aros.json`](../native/aros/x86_64-unknown-aros.json)
is the Rust target. It differs from the AArch64 one where the CPU differs and
nowhere else:

| Setting | Value | Why |
|---|---|---|
| `llvm-target` | `x86_64-unknown-none-elf` | No host `std` assumptions; AROS `std` is the five glues |
| `features` | `+sse,+sse2` | The x86_64 baseline; AROS uses the SSE registers normally, so no soft float |
| `code-model` | `large` | AROS builds x86_64 large, and the loader may place a module's sections anywhere in the 64-bit space |
| `relocation-model` | `static` | A module is relocated by the AROS ELF loader, not by a dynamic linker |
| `disable-redzone` | `true` | AROS delivers exceptions and interrupts on the interrupted stack |
| `max-atomic-width` | `64` | The widest atomic the x86_64 ABI guarantees without `cmpxchg16b` |
| `panic-strategy` | `abort` | As on AArch64: a handler has nowhere to unwind to |

There is no `-ffixed-x18` equivalent: reserving `x18` is a Hosted-on-Darwin
requirement, and nothing on x86_64 AROS reserves a general register. The C
flags are `-mcmodel=large -mno-red-zone`, matching the Rust target and AROS's
own `configure`.

The audit is per profile for the same reason.
[`tools/check-aros-x86_64-abi.py`](../tools/check-aros-x86_64-abi.py) asks the
questions x86_64 raises: an `ET_REL` object with the AROS OSABI and ABI
version 1 and `EM_X86_64`; only the relocation types
`rom/dos/internalloadseg_elf.c` resolves for this CPU (`R_X86_64_NONE`, `_64`,
`_PC32`, `_PLT32`, `_32`, `_32S`, `_PC64`, `_GOTOFF64`), since anything else
is a wrong address at load time rather than a link error; and no undefined
symbol, because nothing resolves one after the link.

The x86_64 handler runs.
[`tools/check-qemu-aros-x86_64.sh`](../tools/check-qemu-aros-x86_64.sh) builds
the package and both probes with this profile, makes a 64 MiB AFS+ volume on
the host, remasters the nightly pc-x86_64 ISO with the handler in `L:`, the
programs in `C:` and a DOSDriver for a raw second disk, and boots it headless
in QEMU. The volume mounts on `ata.device` unit 0, and on the machine itself
the Alpha-0 operation matrix, the DOS semantics probe, its hundred steady
rounds, the tour of clones, watches and attributes and `AFSPlusDriverProbe`
against the device all pass, the dismount is clean, and `afsplus-check` finds
the image clean after QEMU has exited. Twenty seconds from boot to the last
line. The DOSDriver counts its geometry in the volume's own 4096-byte blocks
and the handler turns a block number into a byte offset, so `ata.device`'s
512-byte sectors need only divide 4096, which is all the block-device
contract asks. The control run, `AFSPLUS_QEMU_CONTROL=blank`, gives the same
boot a zeroed disk: the handler refuses it at `rust-mount` with error 225,
every probe fails behind it and the gate fails.

`build-profile.txt` records `qualified=qemu` and the `ReadMe` says exactly
that much.

### What x86_64 and m68k still lack

On x86_64 the crash matrices have not run: no power-cut replay, no boot from
an AFS+ partition, and no benchmark. Those are what stand between this
profile and the Hosted build's standing.

There is no m68k distribution profile.
[`tools/check-aros-ffi.sh`](../tools/check-aros-ffi.sh) compiles and links the
C shell for m68k, which proves the headers and the ABI agree but is not a
handler: the complete m68k module needs the Rust toolchain whose LLVM carries
the m68k backend patch, which
[`tools/check-aros-m68k-alpha0-fsuae.sh`](../tools/check-aros-m68k-alpha0-fsuae.sh)
uses. `tools/package-aros-dist.sh m68k` says that and refuses rather than
producing a drawer with no handler in it.

## Trackdisk viewport

Use `afsplus_aros_trackdisk_geometry` to convert the non-negative `DosEnvec`
cylinder geometry into an exact byte start and length. Initialize
`AfsplusArosTrackdiskConfig` with that viewport, the physical block size
`de_SizeBlock << 2`, the Alpha-0 logical size of 4096, the command pair selected
by the handler's TD64/NSD probe, and whether the mount is read-only.

The supplied transfer callback receives an absolute device byte offset. For
TD64 and NSD commands it writes the low 32 bits to `io_Offset` and the high 32
bits to `io_Actual`, calls `DoIO`, and accepts success only when `io_Actual`
then equals the requested byte count. The sync callback issues `CMD_UPDATE`.
The adapter rejects an inaccessible viewport at initialization rather than
allowing a later 32-bit offset wrap. See ADR-044.

An optional `afsp_io_activity_sink` in the trackdisk configuration exposes the
virtual drive LED contract. The adapter selects direct callbacks for every
masked-out operation, so leaving the sink empty has no per-operation activity
test. Select `AFSP_IO_ACTIVITY_MASK_WRITE | AFSP_IO_ACTIVITY_MASK_FLUSH` for an
Amiga-style write LED; timing and coalescing remain UI policy.

## Qualification diagnostics

Every AROS runtime gate treats guest failure output as a verdict rather than
assuming that emulator or host-process status represents the filesystem task.
[`tools/check-aros-serial-log.sh`](../tools/check-aros-serial-log.sh) scans FS-UAE serial output, Hosted AROS window
logs, and both native-QEMU serial and semihost logs. A software-failure
requester, Guru Meditation, trap, AFS+ failure, alert or unrecoverable halt
fails the gate before its normal operation/checker verdict can be accepted.
Successful evidence records the absence of a requester. See ADR-059.

## Native lifecycle

The handler keeps its device state alive, fills `AfsplusArosDevice` and
`AfsplusArosMountConfig`, then calls `afsplus_aros_mount`. `struct_size` must be
`sizeof` the C struct compiled for that target. The block callbacks return zero
on success and a non-zero native I/O status on failure. They receive exactly
one logical AFS+ block per call.

The boundary grows additively inside ABI version 1.
`afsplus_aros_interface` needs no mount and returns the interface revision
plus a mask of entry-point groups; a packet layer built against a newer header
asks it before calling a function of a later group and answers
`ERROR_ACTION_NOT_KNOWN` for a missing one. `afsplus_aros_capabilities`
returns the mounted volume's published `FSV2_CAP_*` mask, mount mode, name
limit, case policy, Unicode version, pending intent records and block counts.
Both use one growth rule: the caller stores its structure size in
`struct_size`, the library fills at most that many bytes and stores the count
it filled, and a size below the first published layout is `ERROR_BAD_NUMBER`.

Lock value zero represents the DOS null lock/root at the C boundary. A native
`FileLock` or file-handle wrapper stores the returned 64-bit ID; on m68k it must
not be squeezed into the 32-bit `fl_Key`/`fh_Arg1` scalar itself. Those fields
point to native wrappers instead.

Create the packet context from [`native/aros/afsplus_packet.h`](../native/aros/afsplus_packet.h) after opening
the device. A mounted bridge supplies its filesystem and DOS volume node;
unreadable media supplies neither and requires the format callback. Its
allocation callback must return suitably aligned public
memory; the translator clears each allocation itself. Its clock callback
returns UTC Unix seconds and nanoseconds. Process one packet at a time with
`afsplus_aros_packet_process`, then reply to the original message from the
handler loop. Destroy the packet context before calling
`afsplus_aros_unmount`.

On a readable device without a valid filesystem, startup retains the device
node and serves `ACTION_INHIBIT`, `ACTION_FORMAT` and disk information
(`ID_NOT_REALLY_DOS`). It creates no volume node until mount succeeds.
Ordinary file operations fail with `ERROR_NOT_A_DOS_DISK`; they never trigger
formatting. Other startup failures, such as an unavailable device or invalid
geometry, retain their errors.

`ACTION_FORMAT` accepts DosType `0x4146532b`, requires no open files, locks,
watches or deferred packets, and refuses a write-protected volume. The
handler unmounts the old instance before `afsplus_aros_format` (FORMAT group,
interface revision 21) writes the device, then mounts and registers the
committed label. The label is converted from the mount's encoding, including
Latin-1, to UTF-8. The formatter creates the
[reference epoch-1 profile](../spec/compatibility-rules.md#pre-release-format-changes)
with case-insensitive names. Validation fails before writes; an interrupted
format is destructive and non-atomic. A failed attempt remounts any readable
volume or leaves the device in its not-DOS state. No implicit migration is
performed. The packet context survives replacement, and its filesystem and
volume bindings follow every success or failure.

The focused checks are `cargo test -p afsplus-aros-ffi --test format` and
the format/blank-medium cases in
[`packet_stub.c`](../native/aros/tests/packet_stub.c). They cover the native
packet contract and formatter separately; actual AROS lifecycle and media
durability require the mounted handler gate and target testing.
For a mounted-handler check, build
[`format_state_probe.c`](../native/aros/tests/format_state_probe.c) with the
target SDK and run `FormatStateProbe DEVICE: 0x4e444f53` on blank media.
After explicit formatting, `FormatStateProbe LABEL: 0x4146532b` verifies
both the published label and AFS+ disk type without relying on a file lock.
Write and flush test data, restart the hosted guest, then verify its bytes
before cleanup; inspect both guest logs for fatal diagnostics and run the
host checker on retained images. A hosted restart is not a physical
power-loss test.

### Names on the packet boundary

The volume stores UTF-8. DOS programs read and draw names in ISO-8859-1, so
that is what a mount gives them by default. A name with a character ISO-8859-1
lacks keeps its UTF-8 bytes, and so does one whose ISO-8859-1 bytes would read
as UTF-8. A name spelled the macOS way (letter, then accent) is composed first.
A name from a program is taken as UTF-8 when it is valid UTF-8 and as
ISO-8859-1 otherwise. Every name a listing returns therefore finds its file
again, whichever kind of program asks. `ENCODING=UTF8` passes the stored bytes
and refuses anything that is not UTF-8.

Names are raw byte spans with an explicit encoding selected at mount. Examine
functions write name bytes separately from `AfsplusArosFileInfo`; the packet
layer adds the BCPL length byte and terminator required by `FileInfoBlock`.
Use `max_file_info_name_bytes <= 107` for a packet mount.

The usual packet mapping is direct:

| DOS action | C boundary |
|---|---|
| locate/copy/parent/same/free lock | `locate_path` for the whole path, else `locate` per component; `duplicate_lock`, `parent_lock`, `same_lock`, `free_lock` |
| find input/output/update, end | `open`, `close` |
| read/write | `read`, `write` |
| seek and 64-bit position actions | `seek`, `file_position` |
| set/get file size, including 64-bit actions | `set_file_size`, `file_size` |
| create/delete/rename/link | corresponding namespace function |
| set protect, set date | `set_protection`, `set_modified`; a path without a leaf addresses the resolved lock's object |
| make link (soft), read link | `make_soft_link`, `read_soft_link` |
| fh from lock, change mode | `open_from_lock`, `change_lock_mode`, `change_file_mode` |
| write protect | `set_write_protect` |
| lock record, free record | `lock_record`, `free_record` |
| rename disk | `set_volume_label`, with the shell's `relabel` callback around it |
| examine all, examine all end | `examine_next` per entry, `rewind_directory`; the packet layer packs `ExAllData` |
| examine object/FH/next | corresponding examine function |
| flush | `flush` |
| info/disk info | `disk_info` |

A path reaches the library whole. `locate_path` walks the components the
packet layer used to walk, by object ID, and makes one lock for the object
the last component names: a volume prefix or a leading `:` starts at the
root, an empty component is the parent operation, which at the root stays at
the root, and a trailing `/` is inert. A library without the
`AFSPLUS_AROS_GROUP_PATHS` group gets the component loop instead, one lock
per component and freed again, which is what the packet layer did for every
path before revision 18. The one difference between the two: the loop takes a
lock on each directory it passes, so a directory another task held
exclusively refused the path; `locate_path` passes it by object ID, as the
Fast File System does.

A file handle holds its object like a lock: `MODE_NEWFILE` exclusively, the
other modes shared. A held object is not deletable, and `ACTION_COPY_DIR_FH`
on an exclusive handle is `ERROR_OBJECT_IN_USE`, the behavior `NameFromFH`
in dos.library is written around.

The handler is the classic single-user adapter of the
[security model](30-portable-security-model.md#9-classic-amiga-compatibility-profile):
the session acts as the owner and the DOS protection word is a projection.
`ACTION_SET_PROTECT` on an object that carries security metadata the
projection cannot express is refused with `ERROR_WRITE_PROTECTED` and the
stored state is untouched; the mount flag
`AFSPLUS_AROS_MOUNT_FLAG_SECURITY_DOWNGRADE` is the explicit request to let
the write through. The adapter asks one question through `RichSecurityProbe`
and never interprets the metadata.

An on-disk security descriptor is the case where preserving the metadata is
possible, so the handler preserves it: `ACTION_SET_PROTECT` applies the new
protection word, every descriptor byte stays and the projection-diverged mark
is set in the same transaction, which a host that evaluates the descriptor
reconciles. The mount flag
`AFSPLUS_AROS_MOUNT_FLAG_STRICT_SECURITY_PROJECTION` selects the core's
strict policy instead, where such a write is refused and nothing changes. Rename and hard link keep the object and
therefore its security metadata.

`ExAll` returns the complete name, up to 255 bytes, including when a batch
ends just before that entry. A classic `FileInfoBlock` can hold only 107 name
bytes after the length byte. `ExNext` skips longer entries and continues with
the next name that fits. This also applies when DOS emulates a filtered
`ExAll` through `ExNext`. Programs that need every name should request an
unfiltered `ExAll` and filter the results themselves. Locks and open handles
keep the full spelling. Direct `Examine` and `ExamineFH` still report
`ERROR_OBJECT_TOO_LARGE` for a name that cannot fit. Truncating it could
direct a later operation to a different file.

`ACTION_EXAMINE_ALL` packs as many entries as fit the caller's buffer at the
requested detail level. An entry read from the filesystem that does not fit
stays with the lock and is returned first by the next call, so a small buffer
never loses an entry; a buffer too small for one entry is
`ERROR_BUFFER_OVERFLOW`, and an entry fits when its own bytes fit, whatever
its alignment padding. A lock has one directory cursor: a zero `eac_LastKey`
starts a sequence, which takes the cursor and receives its own key, and a
continuation whose key no longer owns the cursor is `ERROR_OBJECT_IN_USE`.
Examine, `ExNext`, the last entry and `ACTION_EXAMINE_ALL_END` end the
sequence. A read that fails after entries were packed returns those entries
and surfaces on the next call; `ed_Type` is the directory entry type that
`ExNext` reports. A request
with a match string or match hook is answered `ERROR_ACTION_NOT_KNOWN`,
because matching needs dos.library, and dos.library then emulates `ExAll`
through `ExNext`.

ED_OWNER's fixed prefix ends before ed_Size64. ED_SIZE64 includes the 64-bit
field and reports ed_Size as zero above INT32_MAX. Lower detail levels keep
unsigned 32-bit saturation. Strings follow the selected fixed prefix; their
bytes and the exact-fit rule apply at both detail levels.

`ACTION_FH_FROM_LOCK` turns a lock on a file into a file handle: the lock
identifier dies, its shared or exclusive hold continues as the handle's, and
a refused conversion leaves the lock usable. `ACTION_CHANGE_MODE` accepts
`SHARED_LOCK`, `MODE_OLDFILE` and `MODE_READWRITE` as shared and
`EXCLUSIVE_LOCK` and `MODE_NEWFILE` as exclusive; shared to exclusive needs
the caller to be the object's only holder, and `fl_Access` follows a
successful change only.

`ACTION_WRITE_PROTECT` protects the volume for the lifetime of the mount:
it flushes, then every mutating call answers `ERROR_DISK_WRITE_PROTECTED`,
handles opened for writing included, until the same 32-bit key unprotects it;
a zero key is the keyless lock that any key opens, and no master key exists.
A wrong key on unprotect is `ERROR_INVALID_COMPONENT_NAME`, as the AROS RAM
handler answers it; protecting a protected volume with another key is
`ERROR_DISK_WRITE_PROTECTED`. A protected volume is not changed at all:
flush, close, `ACTION_INHIBIT` and `ACTION_DIE` publish writes accepted before
the protection and start no orphan cleanup, which waits, visible in the
health snapshot, until the volume is unprotected. `ACTION_DISK_INFO` reports
the protected state, and nothing is written to the volume for it.

An entry point of [`afsplus_aros.h`](../api/afsplus_aros.h) that nothing a
target runs can call is not a capability: no program on AROS could use it,
and a host test that calls it proves the library works, not the system.
[`check-boundary-reachable.py`](../tools/check-boundary-reachable.py) reads
the header against the packet layer, the client library, the handler shell
and the target tools, and fails when an export is reachable from none of
them. Six were in that state when the check was first run by hand, among
them the whole paged directory walk; they were reached rather than excused,
and its allow list is empty.

The handler has one rule for every mount option, wherever it arrives from: a
setting it does not understand fails the mount, it is never ignored, and a
string it could not read to the end leaves the defaults rather than the part
it had already applied. An option that looked applied and was not would be
worse than none, because the mount would run under a policy nobody chose.

The DOSDriver's `Control` string is where a mountlist names what the numeric
fields cannot ([`afsplus_control.h`](../native/aros/afsplus_control.h)):
`SECURITY=PRESERVE|STRICT|DOWNGRADE` selects the projection policy of the
section above, `ENCODING=LATIN1|UTF8` the encoding of names on the packet
boundary (`LATIN1` by default, see [below](#names-on-the-packet-boundary)), and `TRACE=<events>` gives the mount a trace ring of that many
events, which it has not got by default. Settings are separated by spaces or commas, and keyword and
value are compared without regard to case. Both policies were reachable only
from a program calling the C boundary directly before this.

`COMMIT=<seconds>` and `COMMIT=SYNC` choose when changes reach the disk
([ADR-121](../adr/ADR-121-delayed-group-commit.md)). By default changes
gather and are committed together after one idle second, or once the oldest
is five seconds old: the handler's timer calls `afsplus_aros_commit_due` with
its clock, and `ACTION_FLUSH`, inhibit, dismount and fsync commit at once.
A system shutdown or restart through Exec (`ShutdownA`, `ColdReboot`) commits
too: the handler registers a reset callback at `SD_PRI_DOS`, before the storage
drivers stop.
Closing a file is not one of them. `ACTION_END` closes the handle and asks
for no commit, as the Fast File System does not flush on a close either, so
a program that needs its bytes on the disk calls `Flush()` or fsyncs the
handle. A crash loses at most the waiting changes, whole and in order. `COMMIT=SYNC`
makes every change durable before its packet is answered. A volume without
the intent log's data updates stays `SYNC` unless the string asked for a
delay, which then fails the mount. A handler that has no timer yet also
starts `SYNC`, but asks for timer.device again every 64 packets and switches
to the delayed policy once it has one, without a dismount; waiting record
locks start waiting at that same moment. A mount the boot scan made has no
Control string and takes the default delay; on Hosted its timer is open at
the mount. A string that asked for `SYNC` never switches, and
`AFSPlusInfo <path> COMMIT` prints the policy in force, its seconds and
whether it was taken after the mount.

The DOSDriver's `Buffers` sizes the read cache, in device blocks, as it does
for the classic file systems, and `AddBuffers` grows or shrinks it while the
volume is mounted (`ACTION_MORE_CACHE`, through the `CACHE` entry-point group).
The cache writes through: every write reaches the device before the call
returns, so its size changes what is read from the device and nothing the
device keeps. On the Hosted benchmark 64 blocks served 99 % of the reads and
took the run from 55.8 s to 35.5 s; 1,024 or 16,384 blocks gained nothing
more there, so the remaining time is the work of each operation, not reading.

`CACHE=AUTO`, the default of the Control string, sizes the cache by the
machine as well: from 512 MiB of memory it takes 1/256 of it, up to 64 MiB,
when that is more than `Buffers`. A boot partition found by the boot scan
gets partition.library's few buffers and cannot be given more before it
boots; a Mac with memory to spare reads its metadata from memory whatever
the partition says. Below 512 MiB, `Buffers` stands, as on the machines the
classic file systems were made for. `CACHE=BUFFERS` takes `Buffers` exactly.
Hosted MacAROS runs in 256 MiB and keeps `Buffers`; with 1 GiB the cache is
1,028 blocks. On Hosted the size changes nothing measurable, since the Mac's
own file cache lies below `fdsk.device`; real storage is where it counts.

Below the handler, `fdsk.device` answers `CMD_UPDATE` inside `BeginIO`, so on
the stock device a write barrier is replied before the writes it was queued
behind. AFS+ has no defence against that and does not claim write ordering
below itself on such a system: its own ordering is what the intent log and
the checkpoint pair give it, and a completed barrier proves neither. The one
gate that patches AROS,
[`check-aros-fdsk-ordering.sh`](../tools/check-aros-fdsk-ordering.sh), applies
[the fix](../native/aros/upstream/fdsk-cmd-update.patch), rebuilds that device
alone, shows the ordering on a target with the AFS+ operation matrix over it,
and puts the tree back. Every other gate runs against the device a user has.
Even patched, a completed barrier on Hosted proves ordering inside AROS and
not that the bytes left the host's page cache; see the upstream notes.

A handler that cannot open one of its libraries fails its mount. The
generated entry opens them before any AFS+ code runs; autoinit reports a
failure through a requester when the process has no console, and the entry
then returned without answering the startup packet, so the first access
waited for ever. The module carries its own `___showerror()`, which
writes the reason to the debug log, and
[`afsplus-handler-autolibs.patch`](../native/aros/afsplus-handler-autolibs.patch)
makes the entry answer the startup packet with
`ERROR_INVALID_RESIDENT_LIBRARY` when the libraries or the init set failed.
On the target, with `posixc.library` removed, `List` fails within a second
and no handler task remains.

One handler instance serves a medium, whatever dos.library starts. `RunHandler()` does not serialise its callers, and Mount defers the
start to the first access, so two tasks that make their first access together
each get a handler process; on a target this happened in every run of the
two-task record probe. The instance that comes first publishes a claim, a
record in the boot-lifetime `afsplus.claims` resource, before it opens the medium
([`afsplus_claim.h`](../native/aros/afsplus_claim.h)). The medium is the
partition: device, unit, open flags, block size, surfaces, blocks per track
and the cylinder range, written as numbers, so two partitions of one disk
never share a claim and one partition under two DOS names always does. A
later instance opens nothing, reports its startup as success and leaves
`dn_Task` alone, because a refused startup makes `RunHandler()` clear
`dn_Task`, which by then may be the first instance's. It forwards the packets
of the one caller that was handed its port, looks the claim up for every
packet under the shared claim lock together with the protected delivery. dos.library stores the port a file was
opened through in its `FileHandle`, so the later packets of such a file keep
arriving at the forwarder; it therefore passes an `ACTION_DIE` on without
ending, and the instance refuses that packet while a file is open. When the
instance releases the claim it wakes its forwarders, and a forwarder also
ends on a packet it can no longer forward, which it answers
`ERROR_DEVICE_NOT_MOUNTED`. It never serves a later instance, whose locks and files are
not the ones its caller's packets name, and it never mounts the volume
itself.

The resource shares the list and monotonically increasing generation counter
across separately loaded handler modules. Generation exhaustion refuses a new
owner. Its storage and name survive module unloading. UP exclusion uses
`Forbid()`; SMP exclusion uses `execlock.resource`. Resource publication is
serialized under the Exec resource-list lock, with a recheck after allocation.
Allocation and freeing occur outside locks.

SMP requires Exec 51.9 or later and uses `TryProcessMessage` to validate the
recorded task pointer and unique ID and deliver to its embedded process port
under kernel lifetime protection. Only a proven absent identity permits stale
claim removal. A retiring identity or notification backpressure means retry,
not death. A refused delivery retains the original packet; the forwarder yields
outside the claim lock and rechecks the generation before each retry. Shutdown retains the claim through unmount, flushing and closing the device.
Release then withdraws the claim before waking forwarders, outside the claim
lock; queued packets are refused before the process exits.
The UP adapter validates the process identity and sends under `Forbid()`.

[`test-aros-claim-concurrent.py`](../tools/test-aros-claim-concurrent.py)
exercises separately compiled module copies on eight host threads, including
publication races, forwarding against release, generation separation and
allocation failures. The host fixtures mock Exec locking and delivery; these
checks do not qualify the installed kernel or storage hardware.


Record locks are advisory byte ranges in a bounded in-memory table, owned
by a file handle and released when it closes. Two ranges collide when they
overlap, belong to different handles of one object and at least one is
exclusive. A handle's request that overlaps its own record is granted; a
target run shows dos.library passing such a request on unchanged. The filesystem never waits: a taken range is
`ERROR_LOCK_COLLISION`. Waiting belongs to the packet layer. A waiting mode
with a nonzero `dp_Arg5` keeps the packet: `afsplus_aros_packet_process`
returns `AFSPLUS_AROS_PACKET_DEFERRED`, stores no result, and the handler
does not reply. Kept packets are retried oldest first after every freed
record and every closed file, and a retry that fails for another reason ends
the wait with that reason. The handler reports time with
`afsplus_aros_packet_elapsed`; after `dp_Arg5` ticks the packet answers
`ERROR_LOCK_TIMEOUT`. The shell times this with `timer.device` in steps of
five ticks, so a wait may last one step longer than asked. A file that
closes hands its own waiting packets back with `ERROR_INVALID_LOCK` first.
The table holds sixteen waiters; one more, a zero timeout, or a handler
without the `complete` callback answers `ERROR_LOCK_TIMEOUT` at once. The
queue orders waiters among themselves: a later immediate request can take a
range before an older waiter is retried. `ACTION_FREE_RECORD` needs the owning handle and the exact range.
`ACTION_LOCK_RECORD64` and `ACTION_FREE_RECORD64` read unsigned 64-bit
ranges through Arg2/Arg3 pointers at both packet widths. Lock mode and timeout
use Arg4/Arg5. Classic record packets use unsigned 32-bit scalar ranges.

`ACTION_SET_COMMENT` stores the object comment of
[ADR-106](../adr/ADR-106-stored-object-comment.md). The bytes are text in the
mount's name encoding, like names. The packet layer refuses more than the 79
characters `fib_Comment` holds with `ERROR_COMMENT_TOO_BIG` before the
filesystem is reached; the stored bound is 255 UTF-8 bytes and other
interfaces may use all of it. `Examine`, `ExNext`, `ExamineFH` and `ExAll`
records from `ED_COMMENT` up report the comment cut at a character boundary to
79 bytes, with `?` for a character Latin-1 lacks, so a comment written
elsewhere never fails a directory scan. A comment that cannot be read fails
the request; it is not reported as absent. With a library that lacks the
comment group the records carry an empty comment and the action is unknown.

`ACTION_RENAME_DISK` changes the volume label
([ADR-104](../adr/ADR-104-volume-label-in-checkpoint.md)) and the name of the
DOS volume node so that neither changes alone. The packet layer asks the
shell to prepare, which takes the DosList write lock without waiting, since a
handler blocked on that lock could deadlock with a holder waiting on the
volume; then the volume takes the label in one commit; then the shell writes
the node name in place and releases, or only releases when the volume
refused. Locks point at the node, so it is renamed in place, in a name buffer
created for the longest name. A name is one DOS path component whose stored
UTF-8 form fits 64 bytes. At every mount the node is named after the
committed label, so a renamed volume comes back under its new name; a volume
whose label is empty or cannot be expressed answers to the name of its device
node. The gates address the device node, whose name the mountlist fixes; the
one probe that looks the volume up by name uses the label its image is
formatted with.

Soft-link targets are opaque paths in the mount encoding. Locate and open
answer `ERROR_IS_SOFT_LINK`; `ACTION_READ_LINK` walks the path to the first
link and returns the path dos.library retries with: the components before the
link, the target, then the remaining components, or the target alone followed
by the remainder when the target names a volume. A buffer that cannot hold the
result and its terminator yields -2 and never a truncated path. The packet
layer asks `afsplus_aros_interface` at creation and answers
`ERROR_ACTION_NOT_KNOWN` for an action whose entry-point group the linked
library lacks.

The handler exposes changes, health and tracing without a console.
`NOTIFY` watches a name under a parent directory by its comparison key,
including a name that does not exist yet. A directory watch also fires for
changes to immediate entries. Content writes notify on close. A move
notifies both parents. Held locks and handles keep the moved entry's new
name and parent for `Examine` and `ParentDir`, including on a duplicate
lock. Other hard links retain their own names.

`SUBTREE` (interface revision 23) watches an existing directory by identity.
Each request costs one slot in the shared table (256 by default), up to
1023 bytes of path storage and one reserved public message. Matching walks
the retained parent chain for each recursive watch. No per-directory
registration is needed. A renamed root remains watched. Deleting the root
invalidates the tree and ends tracking of that object. Register again to
watch a replacement.

Set `NRF_SUBTREE | NRF_SEND_MESSAGE | NRF_WAIT_REPLY` without `NRF_SEND_SIGNAL`.
After `StartNotify`, check `NRF_SUBTREE_ACTIVE`. An older handler can accept
a regular request without enabling recursive delivery. End that request
before falling back to another watcher. Check `mn_Length` before reading a
`NotifySubtreeMessage`. Its standard `NotifyMessage` prefix is followed by
`nsm_Flags`, `nsm_Length` and a NUL-terminated `nsm_Name` in the volume's
DOS encoding. Length counts bytes excluding the terminator. The path is
relative to the watched directory with `/` separators. Copy it before
`ReplyMsg`. Re-examine the indicated entry, including descendants when
a directory enters or leaves the tree.

`NSMF_RESCAN` with an empty name means to re-read the whole tree. This
covers `NRF_NOTIFY_INITIAL`, a moved or deleted root, multiple changes
between drains (including a move within the tree), a missing ancestor,
an overlong path and changes while a message is outstanding. The handler
drains watches after each packet. For `NRF_WAIT_REPLY` message delivery,
registration reserves a reusable message or fails with
`ERROR_NO_FREE_STORE`. Further changes mark `NRF_MAGIC`. The reply then
triggers one more delivery without allocating or waiting for another
change. Classic requests without `NRF_WAIT_REPLY` still allocate per
message and can lose a notification on allocation failure.

The packet layer checks the request address and monotonic watch identifier
before updating `nr_MsgCount` on reply. An old reply after `EndNotify`
cannot affect a new registration at the same address. The inline name
survives removal until reply, but the request pointer may already be stale.
`ACTION_DIE` returns `ERROR_OBJECT_IN_USE` while a request is registered.
Destroying the packet context clears each remaining `nr_Handler`.
If a program never replies to a fetched message, shutdown leaves that
message and the reply port allocated with `PA_IGNORE` to make late replies
safe. A shell without a delivery callback returns `ERROR_ACTION_NOT_KNOWN`.

`OBSERVE` carries health and tracing. Every failed call on a mounted instance
that describes the volume or its device (device error, failed validation,
disk full, internal fault) enters a health log with counters, degraded-state
flags and a bounded event ring whose sequence numbers expose loss.
`afsplus_aros_health` returns that state with the generation, pending intent
records, pending orphans and block counts. Three events describe the volume
without failing a call, so they carry `dos_error` 0 and set no degraded-state
flag: `CHECKPOINT_FALLBACK` (5) once at mount when the newer checkpoint of the
A/B pair was unusable and the volume reads the older one,
`RECLAIM_BACKLOG_HIGH` (6) each time retired space waiting to come back
crosses a sixteenth of the volume (at least 4096 blocks), and again only after
it has fallen below half of that, and `REGION_FREECOUNT_MISMATCH` (7) once at
mount when the checkpoint's free-block total disagrees with the sum over its
own allocation-root region records. Their counters were appended to
`AfsplusArosHealth` after its first published layout, which a caller that
declares the old size still receives unchanged. `afsplus_aros_set_trace_sink`
attaches the core flight recorder to a callback of
[`debug_observability.h`](../api/debug_observability.h) with a category mask;
the callback runs inside filesystem operations and only hands the event to a
preallocated queue. `afsplus_aros_trace_counters` reports delivered, missed,
filtered and dropped counts, so a slow consumer costs counted loss and never
blocks the filesystem.

`OBJECT_IDS` carries the object-ID operations of the v2 API with UTF-8
names whatever the mount's DOS encoding. `lookup_id` takes no lock and never
follows a link; `stat_id` names the object through renames and answers
`ERROR_OBJECT_NOT_FOUND` for a deleted object or a guessed identifier.
`dir_open`, `dir_read` and `dir_close` are a paged directory walk in a bounded
table, independent of the lock it started from and of that lock's `ExNext`
cursor. Its position is the last returned name instead of an ordinal: every
entry ordered after it is returned once whatever was created, deleted or
renamed between two pages, one page is one consistent view, and a deleted
directory fails with `ERROR_OBJECT_NOT_FOUND`. `dir_read` reads no more
entries than its buffer is certain to hold, so none is taken from the walk
and then dropped.

`EXTENT_MAP` answers, for a byte range of an open file, which parts are
written, which are reserved and which are holes, clipped to the range and
without physical addresses: what a pager needs to plan faults and
block-aligned transfers. It describes committed state, so with unpublished
writes pending it is `ERROR_OBJECT_IN_USE` and commits nothing.

`COUNTERS` reports completed and failed calls on the mounted instance and
the block callbacks it issued: reads, writes, barriers, bytes each way and
failures. A native benchmark runner reads them around a workload, as the
[benchmark contract](../testing/benchmark-contract.md) requires, instead of
inferring traffic from elapsed time.

`MANAGE` serves the structured management rule of
[ADR-025](../adr/ADR-025-structured-management-api.md) from the mounted
instance: `afsplus_aros_info_json` returns one JSON object with schema
`afsplus-handler-info` and its `schema_version`, then volume identity and
feature masks, mount state, capability names, health and handle usage. Field
order is fixed; a reader keyed on names survives a new counter, so an addition
leaves the version alone and a rename or a removal raises it. A target tool is a thin
client that prints this document.

`ACTION_SEEK64` and `ACTION_SET_FILE_SIZE64` read a signed 64-bit offset
through Arg2 and write the old position or resulting size through Arg4, with
the origin in Arg3. Both reply DOSTRUE or DOSFALSE/Res2. NULL required pointers
return ERROR_BAD_NUMBER before state changes; error replies preserve output
storage. The AmigaOS 4 position/size actions keep their scalar arguments on
64-bit targets and DosPacket64 overlay with DP64_INIT on 32-bit targets. The
Rust ABI receives reconstructed int64_t/uint64_t values.

The standard FileInfoBlock holds fib_Size64 and fib_NumBlocks64 in its reserved
area. Explicit 64-bit examine actions fill them and set classic counters to
zero above INT32_MAX; classic examine counters saturate instead. InfoData64
starts with standard InfoData, saturates its classic counters and appends full
id_NumBlocks64/id_NumBlocksUsed64. INFO/INFO64 validate the volume-lock token
before writing. INFO64 rejects file tokens as ERROR_ACTION_NOT_KNOWN, protecting
the proposed console-geometry request that shares action number 2020 but sends
a raw pointer to a small output structure.

The host development matrix uses exported source headers. End-to-end
qualification requires a matching generated SDK and real dos64.library. In
the upstream implementation, 32-bit Info64 calls classic Info followed by
ACTION_QUERY_ATTR. AFS+ does not implement that query, so that caller path
retains clamped block counts; direct ACTION_INFO64 returns full counters.

## Native handler shell

[`native/aros/afsplus_handler.c`](../native/aros/afsplus_handler.c) performs the target-specific assembly: it
validates startup geometry, opens the device, probes NSD/TD64 and write
protection, handles optional DMA masks through a bounded bounce buffer,
registers the volume, provides UTC/public-memory callbacks, processes messages
serially and unwinds partial startup in reverse order. It is cross-compiled on
AArch64 and m68k. `native/aros/afsplus.conf` provides the AFS+ DOS type and
Resident definition. Qualification generates the AROS entry, supplies the
MacAROS `std` platform glues and fully links the AArch64 module with no undefined
symbols. See ADR-045.

That final off-tree link deliberately consumes the glue sources from
`$MACAROS_ROOT/hosted/rust` instead of copying them. This external build is the
release architecture, not a temporary dependency on AROS accepting AFS+ into
its source tree. The resulting module is installed in `L:` and selected by a
normal file in `DEVS:DOSDrivers`; it uses only public Exec, DOS and device APIs.
An optional upstream or distribution `mmakefile.src` would list the same five
glues (`net`, `fs`, `process`, `proc`, `env`), the AFS+ static library and the
MacAROS `posixc/stdc` link set. A handler uses its generated start/end
objects, never the command-oriented `startup.o`.

The thread and sync glues are deliberately not among them, and the link list
carries no `-lpthread`. The AROS static pthread library keeps a fixed thread
table, and the linker puts it in the module's `.bss` whether or not anything
makes a thread: 1,841,328 bytes on AArch64, 1,582,896 on x86_64, taken at
load on every machine that has the handler in `L:`, mounted volume or not.
AFS+ creates no thread.
[`native/aros/afsplus_bootthread.c`](../native/aros/afsplus_bootthread.c)
answers what `std` asks of a thread library instead: a Mutex over an exec
`SignalSemaphore`, a one-task thread-local key table, and a loud refusal for
everything only a second thread could make true. It also answers the six
pthread entry points compiler-rt's emulated TLS wants, because `collect-aros`
adds `-lpthread` by itself when a `pthread` symbol is left undefined. The
module holds 596 bytes of `.bss` on AArch64 and 577 on x86_64, and both ABI
audits fail a module above 64 KiB of it.

The packaged module then has its local symbols discarded. The AROS ELF loader
resolves relocations through the symbol table and reads only `sym->shindex`
and `sym->value` from an entry (`rom/dos/internalloadseg_elf.c`), loading
`.symtab` and `.strtab` whole to do it, so a local symbol no relocation names
costs package bytes and load-time memory for nothing. `llvm-objcopy
--discard-all` removes 732 of them and keeps every global; the ABI audit runs
afterwards, on the file that ships.

## Snapshot admission, capture and read-only views

The [host authority contract](../adr/ADR-125-aros-backup-authority.md) checks
historical access at every packet admission. The DOSDriver names explicit
`SNAPSHOTEDIT`, `SNAPSHOTVIEWS` and `SNAPSHOTRECLAIM` positive budgets together.
Reclaim budget must fit the edit budget. All three absent refuses a
snapshot-enabled volume. These runtime budgets change no disk bytes.

`FORMATSNAPSHOTS=YES` selects persistent snapshots for explicit `ACTION_FORMAT`;
it requires the three budgets. `mkafsplus --snapshots --case-insensitive`
creates the same feature for host-built AROS images. Formatting fixes the
feature under [ADR-073](../adr/ADR-073-snapshot-checkpoint-roots.md) and its
amendments. Existing volumes require an explicitly planned migration or
reformat. A mounted reader keeps formatting and orderly dismount busy.

`BACKUP=ROOT|SINGLEUSER|ANYONE|DENY` and `RESTORE=ROOT|SINGLEUSER|ANYONE|DENY`
select independent host authority policies. Each defaults to DENY. ROOT queries
security.library's current task owner at admission; SINGLEUSER admits a
configured administrator trust domain when that library is absent; ANYONE admits
every local task without a query
([ADR-135](../adr/ADR-135-anyone-snapshot-policy.md)), and is what AFSSYS
selects. A signal reply port with a task is required. A reader or snapshot directory serves only the task that opened it,
which can close it after revocation
([ADR-136](../adr/ADR-136-snapshot-handle-ownership-and-stage-bounds.md)). The handler admits only an already loaded security.library 45.17+ service
with the permanent, non-expungeable lifetime of
[ADR-134](../adr/ADR-134-loaded-aros-authority-lifetime.md). Unknown major versions
or older revisions fail closed, even under SINGLEUSER when a library is present.
The supported ABI defines ROOT as 65535 and nobody as zero; older build SDK
identity constants do not select runtime authority. The service is opened
once, at the first admission, and kept for the loaded handler's life; later
packets only query the owner. Open and the ownership query run without the
list lock, and no adapter changes the library's reference count by hand. No
disk load is attempted when the library is absent: ROOT fails closed and only
explicit SINGLEUSER admits that case. File and tree restoration require both
BACKUP and RESTORE authority; stage reclamation requires RESTORE only.

The SNAPSHOTS C group and `FSV2_CAP_SNAPSHOTS` distinguish implementation and
volume support. The public C boundary has ABI 2; the native packet configuration
has ABI 7. Applications use semantic requests from
[afsplus_ext_packet.h](../api/afsplus_ext_packet.h).
Create publishes pending delayed work before capturing; list is paged with an
inclusive lower ID and explicit continuation. Open pins a view until close.
Deletion reports busy while a view has a reader. Lookup, stat and directory
walks operate on captured namespace state; positioned reads return captured
bytes. There is no historical mutation operation.

`AFSPlusSnapshot DEVICE CREATE|LIST|DELETE id|VIEW id [relative-path]` manages
captures and presents a read-only directory or file view. `AFSPlusBackup`
captures and lists local volume snapshots. `AFSPlusRestore` restores a file or
directory to an explicitly named fresh destination through
[ADR-127](../adr/ADR-127-aros-snapshot-file-restore.md) and
[ADR-128](../adr/ADR-128-confined-snapshot-tree-restore.md). Directory restore
supplies positive node, depth and aggregate metadata budgets and preflights
the complete selected tree. It preserves supported
captured metadata and refuses unsupported metadata before target mutation.
The operation allocates fresh data and publishes a verified staged object under
a non-replacing rename. Creation and its managed marker share a transaction
under [ADR-133](../adr/ADR-133-restore-stage-lifetime-and-recovery.md).
An unknown public checkpoint or final barrier outcome returns
`AFSPLUS_ERROR_PUBLICATION_UNCERTAIN` (50001). Remount and inspect the final
destination before retrying; an ordinary prepublication failure can leave a
private stage available for maintenance. Boot-root rollback needs its own decision.

`AFSPlusReclaim VOLUME DIRECTORY [SCAN WORK DEPTH [MAXCALLS]]` drives the
RESTORE_RECOVERY group through operation 43. It requires RESTORE authority and
no historical BACKUP grant. Each API call scans at most 64 entries and performs
at most eight object/extent steps, with traversal depth at most 64 below the
selected scope (depth zero). Choose a deeper live scope for a deep namespace.
The command keeps its opaque cursor in memory and performs no cursor-file or
temporary-path writes. Defaults are 64 entries, eight work steps, depth 64 and
4096 calls; MAXCALLS supplies an explicit positive 32-bit call budget. Ctrl-C is
checked between steps. Interruption, budget exhaustion and blocked stages report
partial completion; completed on-disk cleanup steps survive a later rescan.

The API cursor binds volume, scope and checkpoint generation with integrity
checking. Quiesce the volume: a pending delayed window returns busy and unrelated
commits make the cursor stale. Restart on stale state: the command starts a
fresh scan at most eight times and reports `restarts=` in its summary, then
stops and asks for quiescent writers. A forged cursor cannot enter a stage
below its root. Separate API consumers
that persist a cursor must store it outside the repaired volume. Malformed or
inconsistent stages stay private. Inactive derived markers on published objects
never authorize deletion. No maintenance scan runs at mount.

Host contracts are exercised by `snapshot_mount`, the FFI `format` snapshot
case and the native packet matrix. Guest acceptance requires a rebuilt external
handler, recorded command binaries and a disposable image. Native acceptance
requires an installed generation with matching harness artifacts.

## Runtime qualification stages

The complete Mountable Alpha-0 contract is reproduced with:

```sh
tools/check-mountable-alpha0.sh
```

This composite gate binds the portable VFS/FUSE/intent-log tests, a real
macFUSE same-image round trip, Hosted crash replay, native MacAROS Alpha-0 and
native crash replay into one checksummed requirement matrix. ADR-060 defines
the completion boundary and its explicit lack of a hardware claim.

[`tools/check-hosted-aros-alpha0.sh`](../tools/check-hosted-aros-alpha0.sh) installs the off-tree package into a
dedicated Hosted test tree, executes create/read/write/truncate/rename/fsync on
AROS and macFUSE, returns to AROS for cross-created-file readback, and requires
a clean strict checker at every boundary. ADR-046 records the runtime startup
fixes and S0 evidence.

The deterministic Hosted replay gate mounts six modeled power-cut images
through the native handler and validates their exact old/new state plus a clean
post-replay checker; ADR-047 records its model and limits. The cumulative S1
system pivot is also qualified: S1a moves the six core assigns, while S1b runs
Wanderer, IPrefs, Locale and Clock from a manifested AFS+ desktop image and
durably writes `ENVARC:`. ADR-048 defines the split and ADR-049 records the S1b
evidence; ADR-052 removes its former case-policy workaround with a versioned,
case-insensitive and spelling-preserving AROS namespace. ADR-050 records
repeated standard `Mount SHUTDOWN`/restart cycles followed by final `Assign
DISMOUNT`, including retention of the device node until handler cleanup and the
deferred `ACTION_DIE` reply.
No AROS kernel, DOS or source-tree inclusion of the AFS+ handler is part of that
contract. A genuine bug in a generic AROS interface should still be fixed and
proposed upstream rather than hidden in the handler.

The native pre-hardware gate is reproduced with:

```sh
tools/check-macaros-native-alpha0-qemu.sh
```

It builds an external `afsram.device`, a strict version-2 retained-image
descriptor and the complete off-tree handler against the `apple-aarch64` SDK.
Under QEMU, the target mounts the 64-MiB AFS+ payload and executes create,
read, write, sparse write, truncate, two flushes, rename, case-folded lookup,
case-only rename and reopen/readback. It then inhibits and stops the handler,
waits for its task to disappear and unloads both modules before the boot gate
returns PASS. QEMU uses file-backed RAM, after which the gate extracts the exact
payload and requires a clean schema-5 checker report with zero pending records.
The report hashes every consumed runtime/build input and requires those bytes
to remain stable during the gate. This permits unrelated parallel worktree
edits without weakening evidence integrity. ADR-053 defines the transport.

The six native replay cases are reproduced with:

```sh
tools/check-macaros-native-replay-qemu.sh
```

The command generates the same deterministic cuts used by Hosted MacAROS,
requires the exact manifest `old`/`new` state on target, cleanly unloads, then
extracts and checks each resulting payload. ADR-054 records the four old-state
generation-2 and two new-state generation-3 results; every final image has zero
pending records.

The next-platform boot prerequisite is reproduced with matching official AROS
m68k media:

```sh
AFSPLUS_AROS_M68K_BOOT_ADF=/path/to/bootdisk-amiga-m68k.adf \
AFSPLUS_AROS_M68K_SYSTEM_ISO=/path/to/aros-amiga-m68k.iso \
    tools/check-aros-m68k-boot-fsuae.sh
```

This first FS-UAE gate uses the ROM pair from the ISO, retains the official
bootstrap floppy in `DF0:`, exposes the extracted system as the exactly named
`AROS Live CD:` volume and captures the guest result through `HOST:`. It proves
only the native m68k boot harness.

The complete M68020-or-newer filesystem reference gate uses the same media:

```sh
AFSPLUS_AROS_M68K_BOOT_ADF=/path/to/bootdisk-amiga-m68k.adf \
AFSPLUS_AROS_M68K_SYSTEM_ISO=/path/to/aros-amiga-m68k.iso \
    tools/check-aros-m68k-alpha0-fsuae.sh
```

It builds the Rust/C handler from scratch with the patched `m68k-ccr-fixed`
toolchain, executes the Alpha-0 operation matrix and boots all six deterministic
intent-log cuts. Every case is checked on the host, and the evidence binds the
toolchain, handler, target, media and ROM hashes. ADR-056 records the accepted
generation-7 Alpha-0 result and the four generation-2/two generation-3 replay
outcomes. ADR-055 defines the remaining emulator/hardware progression and the
standalone-reproducer rule for any AROS patch discovered during qualification.

The A500-configured plain-M68000 profile uses the same gate with the target and
resource overrides below. The patched backend and temporary dedicated Cargo
are documented in `native/aros/toolchain/`:

```sh
AFSPLUS_AROS_M68K_LLVM_LIB=/path/to/llvm/install/lib \
AFSPLUS_AROS_M68K_CARGO=/path/to/dedicated-cargo \
AFSPLUS_AROS_M68K_RUST_TARGET_JSON=native/aros/m68k-unknown-aros-m68000.json \
AFSPLUS_AROS_M68K_MODEL=A500 \
AFSPLUS_AROS_M68K_CPU_SPEED=max \
AFSPLUS_AROS_M68K_FAST_MEMORY=8192 \
AFSPLUS_AROS_M68K_ZORRO_III_MEMORY=0 \
AFSPLUS_AROS_M68K_BOOT_ADF=/path/to/bootdisk-amiga-m68k.adf \
AFSPLUS_AROS_M68K_SYSTEM_ISO=/path/to/aros-amiga-m68k.iso \
    tools/check-aros-m68k-alpha0-fsuae.sh
```

The gate compiles every native object with `-m68000`, rejects M68020 long
multiply opcodes in the linked handler, and records the selected CPU and LLVM
dylib hash. ADR-057 records the accepted Alpha-0 and six-replay result. No
standard-library `Vec` workaround is required.

ADR-058 adds guest `Avail FLUSH` samples around two sequential handler
instances. On the accepted 8-MiB profile, the DOS-loaded external segment costs
about 1.95 MiB, an active instance adds about 1.08 MiB, and two shutdowns differ
by only 64 bytes. A 4-MiB boot-only control does not reach its first guest
verdict, so that lower result cannot be attributed to AFS+.

`afsram.device` writes only the retained boot image. `CMD_UPDATE` therefore
tests the filesystem/device ordering path but cannot make data survive reset.
The extracted replay proof is not reset durability: persistent native-device,
controlled in-guest power-cut and Apple-hardware execution are separate gates.
The package contract orders its four validation stages as Hosted MacAROS,
Amiga 500/m68k emulation, the physical Amiga 500, then native MacAROS on Apple
Silicon. The last gate applies after a bare-metal MacAROS target exists.

The fixed-image Alpha-0 path excludes `TD_ADDCHANGEINT` handling. Hot-swappable
media is disabled unless removal can detach the mounted Rust instance and DOS
volume without racing outstanding locks.

The experimental m68k Rust `std` toolchain builds and runs the complete
reference handler for both M68020+ and plain M68000. It is a functional and
recovery path rather than the production A500 profile: the compiler/PAL is
experimental, and classic memory and performance budgets plus the
physical-machine gate are separate qualifications. A bounded `no_std + alloc`
or portable-C profile is the fallback for machines where the Rust profile is
too costly.
