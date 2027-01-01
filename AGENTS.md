# AGENTS.md

Operating manual for coding agents working on BlorgFS, and the detailed
reference for human contributors too. Read [README.md](README.md) first for
what the project is and its repository layout; this document covers
everything needed to build, test, deploy, debug and modify the driver
correctly, plus the hard-won findings behind the current design.

Keep this to two markdown files — `README.md` and `AGENTS.md`. All agent
documentation and context, for any tool, lives here — don't create new
markdown files (a `CLAUDE.md` included) for findings; add a section here
instead (see "Documentation discipline" below).

**Start with the [Quick reference](#quick-reference) below** for the
condensed, current-state version of everything in this file — commands,
settings, and the top footguns, each linking to the full section for
detail and evidence. The rest of the document is organized rules-first,
reference-second: operating rules and conventions come early because they
apply to every task; the two large evidence sections (the read-ahead
investigation and the disk cache) are last because they are read
occasionally, not every session.

| Section | What it's for |
|---|---|
| [Quick reference](#quick-reference) | Condensed cheat sheet — read this first |
| [What is expected of you here](#what-is-expected-of-you-here) | The bar for changes in this codebase |
| [Changing behaviour: the full pass](#changing-behaviour-the-full-pass) | The checklist a behaviour change must clear |
| [Documentation discipline](#documentation-discipline) | Where findings go, and how to keep docs from going stale |
| [Conventions](#conventions) | Naming, style, and hard rules |
| [Build and test tiers](#build-and-test-tiers) | How to build and run the regression tiers |
| [Continuous integration](#continuous-integration) | What each CI workflow gates |
| [Package and test guest](#package-and-test-guest) | The driver + server-rs package, Linux tooling, and the Windows test guest |
| [Sanitizers](#sanitizers) | ASan/KASAN requirements |
| [Deploying to a VM](#deploying-to-a-vm) | The deploy pipeline and its quirks |
| [Debugging the VM: what's real and what's noise](#debugging-the-vm-whats-real-and-whats-noise) | Decision tree for VM/debugger flakiness |
| [Measuring performance](#measuring-performance) | How to benchmark correctly |
| [Metadata caching: current state](#metadata-caching-current-state) | The path and listing caches, the change feed that keeps them, and the rule any new invalidation or insert must keep |
| [Read-ahead policy: current state](#read-ahead-policy-current-state) | What the driver does today, and why, in one place |
| [Evidence trail: the playback-stutter investigation](#evidence-trail-the-playback-stutter-investigation) | Conclusions and reusable measurement lessons from the investigation behind that policy; full round-by-round history is in git log |
| [Disk cache: current state](#disk-cache-current-state) | The local block store behind non-cached reads: what it keeps, when it serves, and why it is safe |

## Quick reference

Condensed, current-state facts. Each row links to the section with the
full detail and supporting evidence — read this first, go deeper only when
a task needs it.

### Commands

| Do this | Command | Detail |
|---|---|---|
| Build + test (default gate) | `powershell -File tools/Invoke-BlorgChecks.ps1 -Tier Fast` | [Build and test tiers](#build-and-test-tiers) |
| Deploy to the dev VM | `.\deploy\Deploy-ToVM.ps1 -Configuration Release` | [Deploying to a VM](#deploying-to-a-vm) |
| Benchmark (Release, Verifier off) | `powershell -File deploy/Deploy-ToVM.ps1 -ForBenchmark` | [Measuring performance](#measuring-performance) |
| Accept new perf baseline | `powershell -File tools/Invoke-BlorgChecks.ps1 -Tier Perf -PerfFile <path> -UpdateBaseline` | [Measuring performance](#measuring-performance) |
| Package the driver with server-rs | `tools/blorg package --driver x64/Release` | [Package and test guest](#package-and-test-guest) |
| Test a package in a local KVM guest | `tools/blorg guest test --package <dir>` | [The test guest](#the-test-guest) |
| KASAN driver build | `msbuild src\BlorgFS.vcxproj -p:Configuration=Debug -p:Platform=x64 -p:EnableKASAN=true` | [Sanitizers](#sanitizers) |

### Always true

- **Run `-Tier Fast` before calling any change done.** Cheaper tiers don't
  run the crypto vectors that catch a `Tls.c` regression.
- **A behaviour change isn't done when the code works** — add a
  regression test in the layer that can actually catch the bug, update docs
  and remove what the change made stale, in the same pass. See
  [Changing behaviour: the full pass](#changing-behaviour-the-full-pass).
- **Never create a new markdown file.** Findings go in a section of this
  file. See [Documentation discipline](#documentation-discipline).
- **Benchmark only on Release with Driver Verifier off**, and use
  `-ForBenchmark`. A Debug build and/or Verifier bias every number and have
  invalidated whole studies before. See
  [Measuring performance](#measuring-performance).
- **Never deploy by hand-copying `.sys` into `System32\drivers`.** It skips
  catalog validation and can leave a stale binary in place. Use
  `Deploy-ToVM.ps1`.
- **A guest reboot is mandatory between driver deploys.** `sc stop` wedges
  in `STOP_PENDING` — there is no dismount handler yet. See
  [Debugging the VM](#debugging-the-vm-whats-real-and-whats-noise).
- **Keep the kernel call tree flat and the stack usage small.** ~3 pages
  total, shared with everything the thread calls; running out is a
  bugcheck, not a recoverable error. See [Conventions](#conventions).
- **Data-oriented design; avoid false sharing; avoid atomics unless
  correctness requires them.** Lay data out for its access pattern
  (per-processor where contended), pad/align contended state to a cache
  line, and reach for a non-atomic or per-processor design before an
  `Interlocked*` op. See [Conventions](#conventions).

### Top footguns (full detail in "Debugging the VM")

| Symptom | It usually means | Not |
|---|---|---|
| Guest looks completely frozen | `vmrun`/VIX host-side flakiness (often low host RAM), or a `KdBreakPoint()` trap in a **Debug** build | A real bugcheck — confirm via KD: is `System Uptime` advancing? |
| `sc stop BlorgFS` hangs in `STOP_PENDING` | No `IRP_MN_DISMOUNT_VOLUME` handler (known, unfixed) — reboot the guest | A refcount leak (already ruled out) |
| `B:\` gives "semaphore timeout period has expired" | Backend unreachable — check `Parameters\RemoteHost` and that server-rs is up on `10.0.50.17:8080` | A filesystem bug |
| Bugcheck `0x80 NMI_HARDWARE_FAILURE` | Known environmental false alarm (correlates with host memory pressure) — confirm bucket via `Get-CrashVerdict.ps1` | A BlorgFS defect |
| `cmd.exe` via `runProgramInGuest` hangs or returns exit 1 on a healthy guest | A known VIX quirk — drive the guest with `powershell.exe` only | A guest health problem |

### Read-ahead: current settings

Full derivation in [Read-ahead policy: current state](#read-ahead-policy-current-state).

| Setting | Value | Registry override |
|---|---|---|
| Starting granule | 128 KB (every file) | `ReadAheadGranularityKb` |
| Growth ceiling | 2 MB | `ReadAheadMaxGranularityKb` |
| Adaptive feedback loop | on | `ReadAheadAdapt=0` pins the granule |
| Slack-based growth | on | `ReadAheadSlackGrowth=0` disables it |
| Fetches in flight before a file waits its turn | 16 | `ReadFairFetches` (1 to 32) |

### Disk cache: current settings

Full detail in [Disk cache: current state](#disk-cache-current-state).

| Setting | Value | Registry override |
|---|---|---|
| Size | off | `DiskCacheMb` (capped at 16384) |
| Location | `C:\ProgramData\BlorgFS\BlockCache.bin` | `DiskCachePath` (an NT path) |

## What is expected of you here

This is a kernel filesystem driver on a hot path, so the bar is higher than
"it compiles and the tests pass":

- **Scrutinise for correctness and performance, actively.** Do not wait to be
  pointed at a bug. Read the surrounding code when you touch a file and
  question it — the double-counted `NonCachedReads`, the vendor IOCTLs that
  could never route, and the unload that never ran were all found by looking,
  not by being asked.
- **Prefer optimisations that also simplify.** The best change removes code
  and instructions at the same time. Collapsing two branches that test the
  same predicate, deleting a redundant pass, replacing pointer-chasing with a
  flat array — these are wins twice over. A "fast" change that adds
  complexity needs to justify itself with a measurement.
- **Fix style inconsistencies as you find them.** The conventions below are
  opinionated and deliberate. Code that drifts from them is a defect; correct
  it in passing rather than matching the drift.
- **Measure before and after** anything performance-related. `Statistics.h`
  counters are always on, `PerfHarness` reports them, and
  `tools\Compare-BlorgMetrics.ps1` diffs against a baseline. An unmeasured
  performance claim does not land.

## Changing behaviour: the full pass

A behaviour change is not done when the code works. Every one of these, in
the same pass:

1. **Remove any comment the change made stale.** Do not add one to explain
   the change; the commit message does that.
2. **Add or update a regression test, in the layer that can actually catch
   it.** This is the part most often got wrong. The statistics IOCTL bug
   passed every existing dispatch test because they call
   `BlorgDeviceControl` directly and so never exercise the I/O manager's
   routing decision — the only test that could catch it asserts on the
   `CTL_CODE` device type itself. Ask what layer the bug lives in, and put
   the test there: crypto vectors for `Tls.c`, the usermode sandbox for
   `Client.c` logic, the kernel rule-model for IRQL/lock-order, the
   systematic scheduler for interleavings, `Test-BlorgCorrectness.ps1` for
   anything only the real driver plus real backend can show.
3. **Name the test after what it defends against,** so that it needs no
   comment.
4. **Adjust the documentation.** `README.md` for changes to what a human
   contributor needs — the project description, build/deploy invocations,
   layout. This file (`AGENTS.md`) for everything else: conventions, the
   deploy pipeline's mechanics, VM debugging, and performance methodology.
5. **Run `-Tier Fast`** before calling it done.

## Documentation discipline

Most of the expensive problems in this project were diagnosed once, in a
session that then ended. The write-ups are the only reason the next person
does not pay for them again — so treat them as part of the work, not an
epilogue.

**Where findings go.** There are exactly two markdown files in this repo:
`README.md` (a conventional, human-facing project overview) and `AGENTS.md`
(this file — build/test/deploy mechanics, VM and debugger findings,
performance methodology, and conventions). All agent documentation and
context, for any tool, lives in `AGENTS.md` — there is no per-tool file
(`CLAUDE.md` or otherwise). **Do not create new markdown files for
findings.** Add a section to `AGENTS.md` instead, so they stay useful to
whoever comes next regardless of tool.

**Write down what was *not* true, not just what was.** A ruled-out
hypothesis is worth as much as the root cause, because it is the one the
next person will otherwise re-derive from scratch. "Debugging the VM"
records, for example, that a wedged unload is *not* the drain code and
*not* a refcount leak — both plausible, both wrong, both already checked.

**Fix staleness in the same pass as the change.** A document describing code
you just altered is now wrong, and a confidently wrong document is worse
than none — it sends the next person down a path that no longer exists. When
you change behaviour, grep the docs for what described it and correct them
before you call the change done:

```bash
grep -rn "<symbol-or-behaviour>" README.md AGENTS.md
```

Two real instances: the `KdBreakPoint` calls documented in "Debugging the
VM" were removed but the paragraph describing them survived; and a memory entry carried a
confidently-argued but incorrect root cause for the statistics IOCTL (a
minifilter theory, proposing an architectural device split) that would have
sent the next agent on a substantial and unnecessary refactor. Delete or
correct superseded conclusions outright rather than leaving them to be
weighed against the truth.

**Prefer evidence to assertion.** Record the command and its output — the
`ln <rip>` that identifies a breakpoint, the counter that read exactly 2x,
the `x BlorgFS!...` that proved a function never ran. A claim someone can
re-verify in one command survives; a bare conclusion does not.

## Conventions

These are opinionated and consistently applied. Match them exactly, and
correct drift when you find it.

### Naming and layout

- **Parameters are `PascalCase`; locals are `camelCase`.** This is the one
  people get wrong most often, and it is load-bearing for readability: at any
  line you can tell what came from the caller and what is yours.
  `static NTSTATUS HttpParseHeaders(HTTP_CONTEXT* Ctx)` with
  `SIZE_T bodyOffset = Ctx->BodyOffset;` inside.
- **Functions are `PascalCase` with a module prefix, and the prefix says
  whether the name leaves the file.** A file-static helper takes the bare
  module name (`ReadClaimStream`, `HttpFail`, `TlsHandshakeFinish`). Anything
  with external linkage takes `Blorg`, with no exceptions for layer or
  ancestry -- `BlorgSendWskAsync`, `BlorgTlsSha256`, `BlorgFspDispatch`,
  `BlorgVolumeRead`. The fastfat-inherited names (`FsdPostRequest`,
  `PrePostIrp`, `OplockComplete`) were renamed along with everything else;
  they are this driver's functions now, not the reference implementation's.

  So `grep -n '^[A-Za-z].*Blorg'` is the export list, and a bare module
  name at file scope is a promise that it is `static`.
- **File-scope statics are `PascalCase` with the module prefix**
  (`SocketPrewarmInFlight`, `HttpRequests`). Driver-wide mutable state
  lives in the `global` struct rather than as loose globals — prefer adding
  a field there to introducing a new one.
- **Struct fields are `PascalCase`; macros and constants are
  `SCREAMING_SNAKE`** (`READ_AHEAD_GRANULARITY`, `SOCKET_CONNECT_TIMEOUT_MS`).
- **Empty parameter lists are `(VOID)`, never `()`.**
- **Allman braces**, including on `switch` cases, which get their own braced
  block. Every `if` gets braces, even single-statement ones.
- **Casts go through `C_CAST`,** not bare C-style casts.
- **Guard clauses and early returns** over nesting — the happy path stays at
  the lowest indentation level.

### Rules

- **No comment by default.** Write one only where it prevents a mistake the
  code cannot show: a lock order, an IRQL, a Windows quirk. One or two lines,
  above a function, type or macro, never inside a function body. What the code
  does, its history and measurements stay out; findings go in this file.
- **Padding:** never widen a field's type to satisfy `CHECK_PADDING_END`; add an
  explicit named `Reserved[N]` instead.
- **User buffers are read and written only through the user-mode
  accessors** (`usermode_accessors.h`, linked from `umaccess.lib`), never
  through `ProbeForRead`/`ProbeForWrite` and a plain dereference. Build the
  output in kernel memory and copy it out with `CopyToMode` (or
  `WriteULongToMode` and friends) under the request's `RequestorMode`, or
  `KernelMode` when the buffer is an MDL's system address, inside the
  handler's `__try`. `DirCtrl.c`'s query path is the model: each entry is
  filled in a pool scratch block and copied to the caller's buffer whole.
  The sandbox shims the accessors in `NtShim.c` as plain copies that a test
  can make fault (`ShimUserAccessFaultAt`).

  Two places deliberately hand `Irp->UserBuffer` to a kernel routine
  instead, both following fastfat: the cached read path in `Read.c` passes
  it to `CcCopyReadEx`, and `Security.c` lets
  `SeQuerySecurityDescriptorInfo` write into it. Both run under SEH, so a
  fault is caught rather than prevented, and neither has an accessor form:
  the copy happens inside the routine. Do not "fix" either without reading
  why fastfat does the same. A cached read finished asynchronously
  (`ReadCachedAsync`) is not a third: the buffer is locked first, and
  `CcAsyncCopyRead` is given the locked pages' system address.
- **Kernel APCs are disabled once, by whoever brings the thread.** A push
  lock or ERESOURCE needs them disabled, or a suspend APC can stop a thread
  that holds one. Every dispatch routine does it (`FsRtlEnterFileSystem`),
  and so does each work item, HTTP completion or driver thread that takes a
  lock, around everything it does. The path cache, the node table and
  `BlorgFspDispatch` assert it (`NT_ASSERT(KeAreApcsDisabled())`) instead of
  nesting a region of their own, and the sandbox fails a test that takes a
  lock without it on a work item's or completion's thread
  (`ShimRequireApcsDisabled`).

  A new thread needs its own region. Measured in the guest,
  `KeAreApcsDisabled()` is FALSE on an `IoQueueWorkItem` or
  `ExQueueWorkItem` worker, in the cache manager's completion callback, and
  at the start of a `PsCreateSystemThread` thread, although Microsoft's page
  for that routine says it begins in a critical region.
- **Queue work with `IoAllocateWorkItem`/`IoQueueWorkItem`, never
  `ExQueueWorkItem`.** Both run on the system's workers, but only the Io form
  references the device object until the routine returns, which is what stops
  the driver unloading under it. A block that lives as long as its work item
  can hold it (`IoInitializeWorkItem`): an HTTP request's does.
- **An IRP marked pending is answered `STATUS_PENDING`,** even when the step
  it was marked for failed to start. Returning the failure as well makes the
  I/O manager finish the request twice. Dispatch routines complete through
  `BlorgCompleteDispatched`, which returns the right one; the failure is in
  `Irp->IoStatus`. Everything else completes through `BlorgCompleteRequest`,
  the only caller of `IoCompleteRequest`. A package that takes the IRP over,
  as `FsRtlOplockFsctrl` does, has its own status returned: `FsCtrlUser` once
  said `STATUS_PENDING` for every oplock request, so a refused one, already
  completed, left its caller waiting for good. A success that is not
  `STATUS_SUCCESS` still has work to do: `STATUS_OPLOCK_BREAK_IN_PROGRESS`
  once ended a create that had opened nothing.
- **IRP rules are checked, not only stated.** A sandbox test sends a request
  through `ShimCallDriver`, never by calling the dispatch routine. It and
  `IoCompleteRequest` in `NtShim.c` report an IRP marked but not answered
  `STATUS_PENDING` or the reverse, one returned uncompleted or with another
  status, one completed twice, late without the mark, with `STATUS_PENDING`,
  with a lock held or with more bytes than its buffer holds, one used after
  completion, and a completion routine that lets go of an IRP the driver
  allocated. `IrpContract` in `DispatchTest.cpp` breaks each on purpose. In
  the driver, `NT_ASSERT` covers what one routine can see, and Driver
  Verifier the rest in the guest.
- **State a calling contract as an assert, not in a comment.** Where a
  function needs an IRQL, a lock its caller holds or APCs disabled, assert it
  on entry (`NT_ASSERT(PASSIVE_LEVEL == KeGetCurrentIrql())`,
  `ExIsResourceAcquiredExclusiveLite`). A Release driver compiles it out; the
  sandbox reports it in every test that reaches it. For a new kind of
  contract, add a test that breaks it and expects the report
  (`KmExpectViolation`). A push lock has no owner to ask, so that contract
  is a comment.
- **Never `%wZ`/`%Z` in a `DbgPrint` that can run above `PASSIVE_LEVEL`** —
  the formatting touches paged code and bugchecks. In practice that means
  anywhere on a completion chain (`HttpFail`, `HttpComplete`,
  `ReadComplete`) or in anything one can call. It is fine, and used
  freely, on the PASSIVE-only dispatch paths.
- IRQL is load-bearing throughout the async paths; the comments in
  `Client.h` and `Socket.h` state each path's contract. Read
  them before changing anything on a completion chain.
- **Keep the call tree flat, and be conservative with the kernel stack.** It
  is only about three pages, shared with everything the thread calls, and
  running out of it is a bugcheck, not a recoverable error. Avoid deeply
  nested calls between internal routines that each pass data on the stack,
  and bound the depth of any recursive routine explicitly rather than
  trusting the caller. Prefer system-space (pool) allocation over a large
  stack frame. `IoGetStackLimits`/`IoGetRemainingStackSize` can check
  remaining headroom and `KeExpandKernelStackAndCallout` can grow it, but
  neither is a substitute for keeping the tree shallow. The kernel stack can
  also be paged out while the thread is in a user-mode wait, so never pass a
  stack-based buffer (a local variable) to DMA or to a routine that can run
  at `>= DISPATCH_LEVEL`.
- **Data-oriented design.** Lay data out for how it is actually traversed —
  hot fields together, cold fields elsewhere, per-processor where
  contended, arrays over pointer-chasing, struct-of-arrays over
  array-of-structs when a hot path only touches a few fields of many.
  Shape the structure around the access pattern rather than around a
  conceptual object model, and default to measuring the access pattern
  (a counter, a trace) before restructuring rather than guessing it.
- **Avoid false sharing.** Two independently-written fields on the same
  cache line serialize their writers against each other even though the
  code never intended them to share anything. Pad or align per-processor
  or per-CPU state to a cache line boundary — `Statistics.h`'s
  `BLORGFS_STATISTICS` entries are one per processor, each padded to a
  multiple of 64 bytes, specifically so a CPU updates only its own entry
  with a plain `+=` and never dirties a line another core is touching.
  When fields are written by different threads at different rates, that's
  a sign they belong on different cache lines, not packed together for
  compactness.
- **Avoid atomics except where correctness genuinely requires them.** An
  `Interlocked*` op is a full memory barrier and a cache line the whole
  system can serialize on; on a hot or completion path it can cost more
  than the work it's guarding, and what several of them mean together has
  to be reasoned out one interleaving at a time. Reach for a non-atomic,
  thread- or processor-confined design first, such as a per-processor
  counter summed by the reader. If the path takes a lock anyway, or can take
  one nobody else is likely to hold, keep plain fields under that lock and
  decide everything that depends on them there: the disk cache's pins are
  also its count of work in flight (`DiskCacheIndex.c`), the HTTP drain is a
  count and a flag (`HttpRequests`, `Client.c`), and a node's users are one
  count under its own table bucket's lock (`Structs.c`). Keep such locks
  fine-grained: one per bucket or per object, never one that unrelated files
  meet on. Keep one copy of each fact. A flag, hint or second count derived
  from another can disagree with it, so read the original: the read-ahead
  policy asks the fair share how many fetches are in flight rather than
  working it out from the statistics, `IoCheckShareAccess` already knows
  whether an open is the first, and a cancelled timer already says its DPC
  will not run. What depends only on something that never changes is worked
  out when that is created. A file's read request is the exception
  (`ReadPrepareFile`): building it with the node, for files that may never
  be read, slowed opens of files nobody has open by 15 to 23%. Where
  atomicity is genuinely required, as for a reference count whose holders
  share no lock (`DIRECTORY_INFO`), use `Interlocked*`, not a lock.
- **Minimise syscalls and blocking calls.** Batch and amortise instead of
  repeating a call per item; prefer an async completion over anything that
  waits. A blocking call on a hot or completion path is a design bug, not a
  detail — it occupies a worker for the whole duration.
- **The driver has no request threads of its own, and no worker waits for the
  network.** A cached read that misses is finished by the cache manager
  (`ReadCachedAsync`), or fetched into the caller's buffer if the cache manager
  will not take it; every other fetch completes from its own completion.
  Only a synchronous caller waits, on its own thread. The change feed is the
  one exception: its thread waits for each poll. Closing a handle does not
  wait for its reads: the last one tears down the cache map it uses
  (`ReadAcquireCacheMap`). `Fsp.c` posts to the system's workers what cannot
  run where it is: a create or query whose lock is held, a request whose oplock
  break has finished, a read that arrived at raised IRQL. `Read.c` posts a held
  read only when its completion cannot send it (`ReadFairIssueHeld`).
- **Collapse branches with overlapping or shared predicates.** If two
  conditions test the same thing, evaluate it once and branch once. Repeated
  or nested tests of the same predicate should be merged rather than left
  parallel — it is both faster and the only way the invariant stays obvious.

## Build and test tiers

**Run `tools\Invoke-BlorgChecks.ps1` — do not hand-roll a build command.**

```bash
powershell -File tools/Invoke-BlorgChecks.ps1 -Tier Fast
```

[README.md](README.md#building-and-testing) has the table of tiers and what
each needs. `Fast` leaves out the exhaustive interleaving explorations
(`*SchedTest.*`), which need programs of their own, and most of the fuzz
corpus; `-Tier Proof` runs those, so run it too before landing
anything that touches node lifetime, dispatch, the path cache, the socket
watchdog or the HTTP parser.

(In Claude Code specifically, a `Stop` hook in a local `.claude/settings.json`
— a personal, gitignored setup, not something checked into this repo — may
run the `Build` tier automatically after each turn as a non-blocking
backstop. It is not a substitute for running `Fast` yourself.)

**Everything under `tests/` and `tools/` is run by something:** a tier, a
workflow, `tools/blorg`, or a command this file documents. Delete what is not;
git keeps it. The suites and their arguments are listed once, in
`Invoke-BlorgChecks.ps1`; `build.yml` runs the Fast and Proof tiers on its own
build with `-SkipBuild`. It used to keep a list of its own, which passed
`ClientFuzz.exe` the gtest filter as its iteration count, so the gate fuzzed 0
times and passed. `ClientFuzz` now refuses that.

Two things run outside the tiers: `TlsHandshakeTest` needs a live
`openssl s_server`, which `build.yml` starts nightly and on demand, and
`Test-BlorgCorrectness.ps1` needs a mounted volume, which the guest run has.

### Where builds land, and why it matters

**Build output lands in two different places, and it matters.** A *solution*
build writes to the repo root (`x64\<Config>\`), because `$(SolutionDir)` is
defined; building a project on its own -- which is what
`tools\Invoke-BlorgChecks.ps1` does -- writes to `tests\<project>\x64\<Config>\`
instead. Neither is wrong, but both exist at once and can hold binaries of
different ages.

Assume the one you want is the stale one until you have checked. This split
has caused three separate failures: a test running against a binary with no
ASan runtime beside it, `Invoke-TestExe` picking a stale exe by glob, and a
32-minute-old `PerfHarness` deployed to the VM measuring nothing. The check
script runs the newest binary it finds under either root.

The sandbox projects put their own directory on the include path so
`src/Driver.h` can pull in `SandboxPrelude.h` without the driver naming a
test directory.

### Interleaving proofs

The explorer is Plait (`third_party/plait`), and its README says what a proof
by it means and what it does not see. Tests of the explorer itself belong
there; `SchedulerAudit` tests the kernel model on it. A failure it reports
reaches the model through `KmReset`, so a test that explores resets first.
CI gates on the default search. `PLAIT_BACKTRACK=1` takes about a quarter of
the runs, for local use: it can miss an access that was not noted.
Daily and on demand CI runs it too (`-Tier Proof -Backtrack`), and Plait's
`tools/check_tree` checks that it kept the rules Plait's proofs assume.

A proof explores one switch point per lock operation unless
`PlaitSetAtomicYields` makes one of every interlocked and unlocked access
too. A new proof should go through `Prove` in `SchedProof.h`, which sets it
with weak memory, the reduction and race detection. At lock granularity a
value read just before a lock is taken exclusive and one read just after it
are the same step, so a ticket checked outside the bucket lock passed every
path cache proof.

An acquisition that waits is a step only once it can be made. A step for
each attempt that finds the lock held leaves its thread where waiting does,
and made one proof 1,467,810 runs instead of 561. A shim whose claim others
can see without waiting for it (a resource, which can be tried) is a switch
point after the claim too.

A plain field makes no switch point, so a lock that is missing altogether
is not seen as an interleaving. Race detection sees it instead: two accesses
to the same memory, one of them a write, that nothing orders fail the proof.
The proofs are built with `/p:TraceAccesses=true` (`AccessTracing.props`),
which needs LLVM's `clang-cl` and names the program `<project>Traced.exe`. Clang
compiles the driver's files in it and reports every read and write they make,
so a new field needs nothing said about it. What is still said by hand:

- A model or a test that touches memory the driver shares notes it
  (`PlaitNoteAccess`), as those are not compiled that way.
- A model's queue notes what it hands from one thread to another
  (`PlaitNoteHandoff`, `PlaitNoteReceipt`), as the kernel's own queue would
  order the two.
- A model allocates what it hands over with `KmAllocateNode`, and frees any
  memory with `KmFreeNode` or `KmHeapFree`, which keep it until the run ends.
  Otherwise two objects can share an address in one run and not in the next.
- A field the driver shares without a lock on purpose is allowed in the proof's
  Setup (`PlaitAllowRaces`; `UnlockedReadState.h` for what reads share).

The traced programs also fail when the driver touches paged pool at
`DISPATCH_LEVEL` (`ShimRequireResident`), so they run every test, not only the
proofs. Windows may have that memory paged out at any time, though it rarely
does: a request sent from a completion once read the server's address where WSK
had put it, in paged memory, and stopped Windows (bugcheck 0xD1) only under a
long stress run. What a Windows component hands back has to be allocated in the
model as the component does it (`WskModel.c`), or nothing is checked.

No other traced access is in the footprints the reduction works from. It is
sound without them because every two that conflict are ordered by something
that is, or else the proof fails.

Event waits and the driver's own thread are part of an exploration
(`KeWaitForSingleObject` in `NtShim.c`, `PsCreateSystemThread` in
`DispatchModel.c`). A wait with a timeout polls, so a body must end any loop
of them. A loop around `KeDelayExecutionThread` needs no end: the thread goes
again once another has changed something it looked at, and one that nothing
left can satisfy is a violation. `TeardownSchedTest.cpp` proves with them that
the HTTP drain, the change feed's stop and the disk cache's cleanup leave
nothing running, that a pinned cache slot is not reused, and that a cached
read split in parts is handed back once;
`SocketSchedTest.cpp` that unload waits for the socket pre-warm.
Unload waits as well for the watchdog and the completion routine of the last
operation (`SocketSchedTest.cpp`).
`PendedSchedTest.cpp` and `DispatchSchedTest.cpp` prove the requests that wait
elsewhere: reads held for another file's fetches, reads the cache manager
refuses, reads and opens an oplock break parks, and oplock requests, refused or
granted and then broken, are each finished once.
`PathCacheSchedTest.cpp` proves that no stamp from before the change feed went
live gets its long lifetime, that a file opened from a listing an invalidation
overtook is not current, and that once a directory is listed again no open gets
an earlier answer.
`DispatchSchedTest.cpp` proves that of two answers about a file the one read
later stands.
It proves too that a file is not reopened as it was once its last handle has
closed.
A read never turns fast I/O on under an exclusive oplock, which
`DispatchSchedTest.cpp` proves too.
It proves as well that fast I/O is never left unquestioned over a lock, that a
query never mixes two versions of a file, that a replaced file or folder is not
opened against half of an update nor lost while its last handle closes, and that
no watcher misses a loss of the change feed.
A purge that closes the last file object Cc kept never frees the file being
opened there either.
`StatisticsSchedTest.cpp` proves that a slow fetch is never reported half
written.
`NodeTableSchedTest.cpp` proves that opens racing the last close share one node
of the kind each asked for, that none is freed in use, and that none is left.
`ReadSchedTest.cpp` proves that closing a handle never takes its cache map
from a read, for each way a cached read uses one, and that the map is torn
down once the last has finished.

Break the driver on purpose and see the proof fail before trusting it. Look
for the passed count rather than the exit code: under wine a crash exits 0.

### CBMC proofs

`tools\Invoke-BlorgProofs.ps1` proves, over every input up to each harness's
size:

- `Tls.c`: the certificate parsing.
- `TlsRecord.c`: whatever a server sends, a record taken lies inside what was
  received and the next receive has room for the rest of a partial one.
- `TlsHandshake.c`: no record writes past the flight or the transcript, nothing
  is sent before the server has proved it holds the pinned key, and a handshake
  ends once. The cryptography is a stand-in.
- `Registry.c`: no registry reads or writes out of bounds or leaves a setting at
  a value the driver does not accept.
- `Create.c`: a path let through has no empty name, dot name or slash in it, and
  only `::$DATA` and a closing backslash are taken off. A lookup asks by a copy
  of the path that lives as long as it does, and one not sent leaves nothing.
- `Client.c`: a path is respelled only as Windows would take it for the same
  name, whole and in place. A request, its work item and its answer stay within
  one block however large the work item is, and what an answer outgrows it for
  is freed once.
- `DirCtrl.c`, `FileInfo.c`, `VolumeInfo.c`: a reply ends inside the caller's
  buffer and holds no byte the driver did not write.
- `Statistics.c`: a reset leaves nothing of the last window but the fetches in
  flight. However many threads share the outlier records, a query returns the
  newest ones, whole and in order.
- `Structs.c`: whatever other threads did to a bucket of the node table since, an
  open gets the one node of its path and kind with one reference more, and a
  close frees the node only with the last one, once it is out of the table.

Harnesses record a large copy instead of making it, because CBMC runs out of
memory on one, and define every function they reach, because CBMC 6 fails a
call without a body. It gives a wide string literal no size. Each proof runs
three times: on the source, which must verify; with a probe in every branch
that asserts, each of which must be reached; and with one check removed, which
must fail.

### Load buffering

Weak memory (`PlaitSetWeakMemory`) never returns a write not yet made,
so it does not reorder a thread's relaxed read with its later write.
`PlaitIndependentReadWrite32` is a read and a write the caller
declares independent; under weak memory the explorer also runs the write
first, which is the load-buffering outcome ARM64 allows. No driver code goes
through it.

### Ordering mutants

Every access or fence a driver file asks for with an ordering stronger
than relaxed is a site (`PlaitOrderAt`, `PlaitFenceAt`, through the
`NtShim.h` macros). `PLAIT_ORDER_SITES=1` prints each site a run reaches, and
`PLAIT_ORDER_MUTANT=n` weakens site n to relaxed, or drops it if it is a
fence. Run both by hand on the proof of any code that orders itself with an
atomic rather than a lock: a site the proof still passes without is either
not needed or not reached. CI does not run them, since the code it did that
for, the node table, now counts under its bucket locks.

### What the tests link

Every test target compiles the driver's own `.c` files; `tests/sandbox`
stands in for the kernel and re-implements nothing the driver defines.
DispatchSandbox links the whole driver except `Socket.c`, whose place
`SandboxSocket.c` takes so a test can script each reply. SocketSandbox links
the real one over `WskModel.c`. `DriverModel.c` is the I/O manager under
`Driver.c`, and `DriverTest.cpp` fails each allocation, device and transport
step of a load in turn, asserting nothing is left. Targets without
`Driver.c` link `NoDriverStub.c`, which defines `global` and says that no read
is in flight.

When a target needs something from the driver, link the file rather than
stubbing the function: a stub that freed a listing had stopped freeing the
listings beneath it, and no test could notice.

### Registry configuration tests

`Registry.c` is compiled into both the driver and DispatchSandbox.
`RegistryTest.cpp` scripts the NT query layout through `RegistryModel.c`: missing
keys, wrong types, truncated DWORDs/headers, overflowing KB settings, optional
string terminators, embedded NULs and output capacities must keep defaults or
accept only the complete value. DriverEntry seeds defaults before calling
`BlorgReadRegistryConfig`; the parser remains PASSIVE-only.

### Build gotchas

- **Use the 64-bit MSBuild.** The WDK NuGet picks its PREfast and ApiValidator
  directory from the MSBuild process's own architecture; the 32-bit one selects
  an x86 directory where those tools are missing, silently losing the static
  analysis. `Invoke-BlorgChecks.ps1` already resolves the right one.
- **`inf2cat` "postdated DriverVer" -- fixed, but know the shape.** `BlorgFS.inf`
  leaves `DriverVer` empty, so stampinf fills it from local time. inf2cat used
  to validate against UTC, so between local midnight and the UTC offset the
  two disagreed and catalog generation failed on a tree that compiled fine
  (`inf2cat.exe exited with code -2`). `Inf2CatUseLocalTime` in
  `BlorgFS.vcxproj` now points the validator at the same clock the stamp came
  from. If it ever returns, that mismatch is where to look; the check script
  reports it as `CLOCK`, not `FAIL`.

## Continuous integration

Four workflows, split by what a failure should cost you.

| Workflow | Runs on | What it does |
|---|---|---|
| `build.yml` | push and PR to master, `v*` tags, 03:00 UTC daily, on demand | Both configurations, the Fast and Proof tiers, the package. The merge gate. Daily and on demand, also the backtracking search, the handshake against `openssl s_server` and the package in the Windows test guest. |
| `guest.yml` | called by `build.yml`, or on demand | The Windows test guest; see [The guest in CI](#the-guest-in-ci). |
| `verify.yml` | 03:00 UTC daily, or on demand | CBMC proofs. |
| `codeql.yml` | push and PR to master, Saturdays 23:41 UTC, on demand | CodeQL on the driver alone, with GitHub's security queries and the pinned Microsoft driver packs. Master's rules need its result. |

The daily runs are deliberately not gates: a CBMC regression is worth waking
up to, not worth blocking a merge that PREfast and the Fast and Proof tiers
already cleared. The guest and the live handshake depend on a real system's
timing and state, so they are not gates either. A push, a PR and a release tag
skip them: dispatch `build.yml` on the commit first when a change or a release
needs them.

The three that compile the driver's sources take the flatcc build and the
generated reader from one composite action,
`.github/actions/flatbuffer-reader`.

CodeQL builds only the driver project: building the test projects as well took
twelve times as long, and their results were thrown away.

`windows-drivers` runs Microsoft's recommended suite. Don't filter it by the
`security` tag: its IRQL, dispatch, annotation and pending-IRP queries are
tagged `correctness`, and such a filter drops them without a word. That suite
needs `cpp-queries` installed, but the whole of `cpp-queries` also runs
experimental and unrated queries, the source of most false alarms here. So only
its Microsoft-written directories are named.

Both packs are pinned on purpose. A pack release must not silently change
what a scheduled run reports -- but a pin that is never reviewed is lost
coverage, and the windows-drivers pack is the one carrying the
driver-specific IRQL and annotation queries. Bump it deliberately, let the
pull request run it, and re-triage: previous false-positive verdicts do not
carry across a pack version.

## Package and test guest

BlorgFS ships together with its backend,
[server-rs](https://github.com/Chuccle/server-rs), pinned as the
`third_party/server-rs` submodule. The repositories stay separate and this
one is the package root: a BlorgFS commit names the exact server it ships
with. Everything on the Linux side, in CI or by hand, goes through one
entrypoint, the one script `tools/blorg` (`tools/blorg help` lists every
command). Windows is needed only for the driver build (`build.yml`'s
Windows job, or `Invoke-BlorgChecks.ps1`), for analysing a guest's crash
dumps (`guest.yml`'s crash job) and inside the test guest. Everything that
runs inside the guest is one script,
`tools/guest/Invoke-BlorgGuest.ps1 -Step Image|Prepare|Test|Diagnostics`.

### The package

```
manifest.json   version; blorgfs, server_rs and schemas commits;
                signer thumbprint; SHA-256 of every file
driver/         BlorgFS.sys, .inf, .cat, .cer, Install-BlorgFS.ps1,
                Uninstall-BlorgFS.ps1
server/         linux-x64/server-rs        static (musl); where the backend runs
                windows-x64/server-rs.exe  single-machine fallback (mingw)
```

`build.yml` builds it on every push and PR and uploads it as the artifact
`blorg-package-windows-x64`. Only the driver job runs on Windows; the pins
check, both server builds and the packaging run on Linux. `blorg server`
keeps the binaries of a clean server-rs checkout in its cache, keyed by
commit, target and compiler, and CI caches that by the pin and the
toolchain, so an unchanged pin costs a copy rather than a build:

| Command | Does |
|---|---|
| `tools/blorg pins` | Fails unless the driver and the pinned server-rs compile the same `schemas` commit |
| `tools/blorg server [--out DIR]` | Cross-builds the pinned server-rs for both platforms, with `flatc` built from server-rs's own pinned flatbuffers (the generated Rust must match the crate) |
| `tools/blorg package --driver x64/Release [--servers DIR]` | Assembles the package and its `manifest.json` into `out/package` |

The Rust toolchain that builds server-rs is pinned once, in
`rust-toolchain.toml`: rustup uses it anywhere under this checkout, and CI
installs it.

The driver and server agree on the wire only because both compile the same
FlatBuffers schema, so Dependabot bumps the two submodules together
(`package-contract` in `.github/dependabot.yml`). There is no separate API
contract check: an API break shows up as a red guest run, below.

`VERSION` holds the package version. Untagged builds append both commits
(`0.1.0+g417fc40.s2fa2955`: BlorgFS, then server-rs). A `v*` tag must equal
`v` + `VERSION` and publishes the zipped package as a GitHub release. The
driver is signed with the WDK test certificate the build generates, so it
installs only where test signing is on, which `Install-BlorgFS.ps1` turns on.
Artifact zips drop the executable bit: `chmod +x server/linux-x64/server-rs`.

### The test guest

A Windows Server 2025 Core guest under KVM/QEMU loads the packaged driver
into a real kernel and tests it against the packaged Linux server. It runs
on any Linux host with `/dev/kvm`; GitHub's `ubuntu-latest` runners are
one, and that is what CI uses.

```bash
tools/blorg guest host-setup     # once per host: QEMU and /dev/kvm access
tools/blorg guest image          # once per host: unattended install, 20-30 min
tools/blorg guest test --package <unpacked blorg-package-windows-x64>
```

`guest test` boots a fresh guest from the golden image, pushes the package,
prepares it (test signing, Driver Verifier on `BlorgFS.sys` unless
`--no-verifier`; reboots if needed), runs the tests, collects diagnostics,
pulls everything to `--out` (default `guest-results/`) and powers the guest
off (`--keep` leaves it up). Exit 0 pass, 1 fail, 2 the rig broke before a
verdict. `verdict.txt` is the one-screen answer; `results.json` is rewritten
after every step, so a run that died still says how far it got.

**Topology.** server-rs runs on the host, the way the product is deployed,
and the guest reaches it at `10.0.3.1:18080` over a tap device
(`blorg0`, created by `host-setup`) on a second NIC. QEMU user networking
carries only SSH: it proxies every TCP connection through QEMU's own event
loop, and under four concurrent streams it held a fetch's first byte back
~227 ms and made fresh connects average ~1 s, so a measurement through it
measures QEMU. On the tap the traffic is ordinary packets the host kernel
queues, so `tc qdisc ... netem` on `blorg0` shapes it like a real link. A
host without the tap (rebooted since `host-setup`) falls back to
`10.0.2.2:18080` through user networking, with a note. The driver's WSK
traffic crosses a real emulated NIC and the backend's filesystem is
case-sensitive.

**TLS.** The checks run twice: plaintext, then, after a reboot (the driver
cannot be stopped), over TLS, with results in `results/tls` and steps
named `tls.<step>` in the verdict. server-rs speaks only HTTP, so
`blorg guest test` fronts it with a TLS 1.3 terminator on port 18443 of
the same host address, using a fresh P-256 certificate -- the driver's
only suite -- and installs the driver with `-TlsEnabled` and that
certificate's pin. The correctness check keeps reading the plaintext port
as its reference. The `changes` step runs in the plaintext pass only, and
`listing` ignores the `feed\` directory it leaves behind. `host/tls.log`
records every connection with the protocol and cipher negotiated.
`--no-tls` skips the second pass. A wrong pin fails the handshake closed
with `STATUS_TRUST_FAILURE` (`TlsHandshakeKernelTest`), which a program
sees as `ERROR_TRUST_FAILURE`, the error Schannel's `SEC_E_UNTRUSTED_ROOT`
maps to as well; until 2026-10 it was a customer-defined NTSTATUS with no
Win32 mapping and surfaced as "Unknown error".

What a run checks, in order: the package matches `manifest.json`; a
deterministic corpus (generated by `blorg guest test`: sizes either side of page,
64 KiB, read-ahead granule and ceiling; a 300-entry directory; awkward and
non-ASCII names; deep and empty directories) is served and reachable from
the guest; `Install-BlorgFS.ps1` installs and `B:` mounts; the volume names
its file system, says it is read-only and answers a statistics query
(`volume`); a name in another case opens what it would on NTFS, cold and from
the caches (`names`); the tree on `B:` matches the corpus path for path and size for
size; opens and reads wait for the holder of a batch oplock and finish when
it answers (`oplocks`); a file's reads finish ahead of another's backlog
(`turns`, plaintext pass only: the TLS one would find them in the disk
cache); 32 overlapped `FileStream`s read a file nothing has cached yet
(`overlapped`); overlapped handles are closed by another thread while their
reads are issued and outstanding, and every read finishes (`closing`);
`TransmitFile` sends files over a loopback connection: one whole, many whose
handles another thread closes meanwhile, and one whose first read an oplock
break parks (`transmit`);
`Test-BlorgCorrectness.ps1` passes; server errors reach a program as the
Win32 error it expects (a missing file is `FileNotFound`, a missing
directory `DirectoryNotFound`, a delete or rename write protected, reading past
the end returns 0 bytes); a range one handle locks cannot be read through
another (`locks`); a file reopens by its handle (`mapped`);
one unbuffered read of 72 MB returns the file's bytes (`mapped`);
files and folders the host creates, removes, grows and
replaces under the mounted volume show up on `B:` through the change feed and are reported to a `FileSystemWatcher`
(`changes`, driven from the host by `change_corpus` in `tools/blorg`); the
service is still RUNNING. A bugcheck or unexplained reboot anywhere
fails the run, and the minidumps come back in `diag/dumps`. CI then
analyses them on `windows-latest` with the driver's PDB from the same
build (`tools\Get-CrashVerdict.ps1 -SymbolServer -SymbolDir <build>`, the
same command by hand) and reports the bugcheck, faulting line and stack as
a `blorg guest-crash` annotation.

**Adding a check.** Add an `Invoke-Step` to `-Step Test` in
`Invoke-BlorgGuest.ps1`; it is recorded in `results.json` and the verdict
like the others. Anything a check needs on the volume goes in the corpus,
in `tools/blorg`. Guest code runs in Windows PowerShell 5.1: no PowerShell
7 syntax, and build non-ASCII strings from code points.

**Working in the guest.** Everything goes through `tools/blorg guest`:

| Do this | Command |
|---|---|
| Boot a fresh guest | `blorg guest up --fresh` |
| Run PowerShell in it | `blorg guest ssh 'Get-Service BlorgFS'` |
| Run a local script in it | `blorg guest ps ./thing.ps1 -Arg value` |
| Copy in / out | `blorg guest push ./dir C:/x/dir`, `blorg guest pull C:/x/file .` |
| Reboot and wait | `blorg guest reboot` |
| Settle it for a measurement | `blorg guest quiet` |
| Checkpoint / go back | `blorg guest snapshot clean`, `blorg guest revert clean` |
| See the screen (bugcheck?) | `blorg guest screenshot screen.png` |
| SSH is down, Windows is not | `blorg guest qga-exec 'Get-NetAdapter'` |
| A bash script of the above, with a transcript | `blorg guest run script.sh` |
| Host's view of a failure (QEMU, monitor, kernel log) | `blorg guest host-report [file]` |
| Power off | `blorg guest down` |

`snapshot` and `revert` wait at most `GUEST_SNAPSHOT_TIMEOUT` seconds
(default 180) per attempt, retry once if the monitor still answers, and on
failure print `info status` and `info snapshots` plus the QEMU process's
CPU delta, per-thread state and wait channel, host load and log tail (a
spinning main loop and one parked in a lock look different there). A `loadvm` once hung the
monitor for the old 600 s limit in CI (`qmp: hmp: timed out`) while every
other channel and the whole test run passed; a monitor that answers
nothing is a stuck QEMU, so rerun the job rather than raising the limit.

**What a failed run leaves behind.** `blorg guest host-report` writes the
host's side in one file: QEMU's CPU time and per-thread state, the
monitor's `info status/snapshots/block/migrate`, memory and I/O pressure,
disk, the tap, the busiest processes, and the runner's kernel log filtered
for KVM, OOM and I/O errors. Each section is best effort, so a dead QEMU
costs one section. It runs on a failed `guest test` (`host/host-report.txt`),
a failed `guest run`/`selftest` (`<name>/host-report.txt`), a failed
snapshot command, and in `guest.yml`'s "Collect host diagnostics" step
(`host/host-report-final.txt`, also in the log), all in the `guest-results`
artifact. A silent monitor beside flat QEMU CPU is a deadlock; a monitor
silent with QEMU spinning is a busy loop.

SSH listens only on the host's loopback (127.0.0.1:2222, key-only,
Administrator, PowerShell as the shell); the key lives next to the golden
image. Inline `ssh` commands lose double quotes to Windows argv parsing:
use single quotes, or `ps` for anything longer than a line. Install with
`Install-BlorgFS.ps1`, never by copying the `.sys`, and a second install in
the same boot needs a reboot or a `revert`, because `sc stop` wedges in
`STOP_PENDING`.

**The golden image** is Windows Server 2025 (build 26100), the oldest
Windows the driver loads on: `BlorgFS.vcxproj` targets NTDDI 0x0A000010, so
on Server 2022 it fails to start with "procedure not found". It is built
unattended from Microsoft's 180-day evaluation ISO: `autounattend.xml` on a
generated config ISO, then `Invoke-BlorgGuest.ps1 -Step Image` installs
OpenSSH and the QEMU guest agent, turns test signing on and boot recovery
off, sets Driver Verifier, keeps kernel dumps and turns Windows Update off.
The build then boots the result once and checks it over SSH. Every download
is a versioned URL pinned by SHA-256 in `tools/blorg` (`guest_image`), so
the same recipe always builds from the same bytes; a moved download fails
the build with its new hash. The answer file is checked to be well-formed
first: Setup silently ignores a broken one and waits at its language screen.
The install gives up after 45 min, or after 20 min on one unchanged screen
(it is stuck), with a `blorg image-build` annotation holding the tail of the
setup transcript. SeaBIOS, because Secure Boot blocks
`bcdedit /set testsigning on`; AHCI disk and e1000e NIC, because Windows has
inbox drivers for both.

### The guest in CI

`guest.yml` runs the same commands on a GitHub Linux runner. `build.yml`
calls it alongside its build jobs, nightly and when dispatched: the guest
boots while the driver builds, then waits for the `Package` job and tests
that package (`blorg guest test --booted`). It caches the golden image keyed by `tools/blorg guest image-key` (a hash of the image's
own inputs, so a change to the tests reuses it) and the calendar quarter (so
the evaluation never expires under a cached image); a miss costs one
unattended install in that run. Each run also exercises every guest channel
once (`blorg guest selftest`, into `guest-results/selftest/`). It uploads
`guest-results` and, when it fails, the image build's screens.

Dispatch `guest.yml` to test an earlier build's package again
(`package_run_id`, default the newest build on the branch whose `Package`
job succeeded, whatever its guest tests said), without Driver Verifier
(`verifier`), or with a `script`: bash run against the live guest
afterwards, with `blorg` on `PATH` and `$SESSION_OUT`
(`guest-results/session/`) for files to bring back. This is how to work in
a guest without a KVM host of your own. The script never changes the
verdict above it. With `compare_run_id` it also finds a second build's
package in `$COMPARE_PACKAGE`, to load both drivers in one guest.

To run the pipeline for a pushed commit from a shell, use the GitHub CLI:
`gh workflow run build.yml --ref <branch>` builds, packages and guest-tests
it, and `gh workflow run guest.yml --ref <branch>` tests an earlier build's
package again. Logs and artifacts are served from blob storage that a
restrictive egress proxy may block; the `blorg guest-verdict` and
`blorg guest-crash` check annotations are served by the API and say the
same in brief.

## Sanitizers

The usermode sandbox targets build with **ASan** (`EnableASAN`) — it owns
memory-safety there, and the gate runs under it. Three things every ASan
target needs, and each fails in its own unhelpful way if missed:

| Requirement | Symptom when missing |
|---|---|
| `/Zi`, not `/ZI` | ASan and Edit-and-Continue are incompatible |
| `LinkIncremental=false` in a *configuration* PropertyGroup | `LNK4300: ignoring '/INCREMENTAL' because input module contains ASAN metadata` on every link. Setting it inside `ClCompile` is silently ignored. |
| A `CopyAsanRuntime` post-build target | The exe exits `0xC0000135` before `main`, so the suite reports a bare non-zero exit and no output |

That last one is per project and easy to get wrong, because a *solution*
build puts every binary in one directory — so a target with no copy step
still runs, using the DLL some other project deposited next to it.
`tools\Invoke-BlorgChecks.ps1` builds project-by-project instead, where
output is project-local, and there the missing copy is fatal. A target can
therefore pass in CI and fail in the gate, or the reverse, purely on which
build shape ran last.

The driver itself builds with **KASAN**:

```bash
msbuild src\BlorgFS.vcxproj -p:Configuration=Debug -p:Platform=x64 -p:EnableKASAN=true
```

`kasan.lib` ships in the WDK and the instrumented `.sys` is roughly double
the size — that size jump is the quickest check that it actually applied.
It is opt-in, so the normal build and the gate are unaffected. Running it
needs `bcdedit /set kasan on` in the guest and a reboot.

Note `-fsanitize=thread` is **unsupported** for `x86_64-pc-windows-msvc`;
there is no TSan on this platform. Interleaving coverage comes from the
systematic scheduler instead (`third_party\plait`).

The scheduler's lock contract is **claim-under-the-baton**: a primitive waits
via `PlaitWait`, and its claim callback runs while the caller still
holds the baton, immediately after the predicate that justified it. Claiming
anywhere else reopens a TOCTOU window between check and claim -- the spin-lock
double-grant and the ERESOURCE double-hold were both exactly that window.
A deadlocked schedule drains its parked threads serially through the baton
rather than releasing them all at once, so an abandoned run exits cleanly
instead of corrupting every replay after it. `SchedulerAudit` in
`NodeTableSchedTest.cpp` pins both properties.

## Deploying to a VM

BlorgFS is a kernel-mode filesystem driver, so it is developed against a
throwaway Windows VM rather than the build machine. This section is
tool-agnostic — nothing here assumes any particular editor, agent, or IDE.

**If something looks broken while testing — a frozen VM, a mysterious
timeout, a bugcheck — read "Debugging the VM" below first.** Most
alarming-looking failures in this environment are known, diagnosable, and
not BlorgFS bugs; that section is a decision tree for telling the difference
before spending time chasing the wrong thing.

**Do not deploy by copying `BlorgFS.sys` into `System32\drivers` by hand.**
It skips catalog validation entirely and can silently leave a stale binary in
place from a previous iteration, so the thing you are debugging is not the
thing you just built. Symptoms of that mistake look like driver bugs
(unexplained hangs, behaviour that does not match the source) and cost far
more time than the deploy script does.

### The short version

Copy `deploy/blorgfs.env.example` to `deploy/blorgfs.env`, fill it in once,
and then deploying takes no arguments at all:

```powershell
.\deploy\Deploy-ToVM.ps1 -Configuration Release
```

`blorgfs.env` holds the VM path, the guest account, the `.vmx`
config-encryption password, the snapshot to revert to, the backend address,
and the KDNET key. It is **gitignored** -- every one of those is a
credential for the debug VM, and the KDNET key in particular lets anyone on
the network attach a kernel debugger to that guest. The committed
`blorgfs.env.example` is the template and carries no real values.

The point of it is that a session starting from nothing can deploy and debug
without first being handed five settings by hand. Explicit arguments still
win over the file, so nothing is locked in:

```powershell
.\deploy\Deploy-ToVM.ps1 `
    -VmxPath "C:\path\to\Win11.vmx" `
    -GuestUser <user> -GuestPassword <pass> `
    -SnapshotName <clean-snapshot> `
    -Configuration Debug
```

That builds, copies the driver package into the guest, and runs
`Install-BlorgFS.ps1` there. Reverting to a known-good snapshot first is
strongly recommended — a buggy driver load can bugcheck the guest, and a
half-installed package is worse to debug than a clean one.

For benchmarking:

```bash
powershell -File deploy/Deploy-ToVM.ps1 -ForBenchmark
```

`-ForBenchmark` deploys Release, clears Driver Verifier, reboots so the
change actually applies, and waits for the guest to go idle before
reporting success — see "Measuring performance" below for why each of those
matters. `-Configuration` still wins if given explicitly.

### How the install actually works

`BlorgFS.inf` is a Windows 10 1903+ **primitive driver** INF: the driver
creates its own device objects in `DriverEntry` rather than being enumerated
by a bus, so there is no hardware ID, no `[Manufacturer]`/`[Models]` section,
and it never appears in Device Manager. Installing it correctly is a two-step
sequence, and **neither step alone is sufficient**:

```powershell
# 1. Stage the package into the Driver Store
pnputil.exe /add-driver <inf> /install

# 2. Run the section that does CopyFiles + AddService
rundll32.exe setupapi.dll,InstallHinfSection DefaultInstall.NTamd64 132 <inf>
```

Why both:

- `BlorgFS.inf` sets `DestinationDirs = 13`, meaning **run from Driver
  Store** (driver package isolation). `InstallHinfSection`'s plain
  `CopyFiles` engine cannot write into the protected Driver Store on its
  own. Run without staging first, it fails the copy — interactively as a
  *"Setup cannot copy the file BlorgFS.sys"* dialog that misleadingly blames
  the **source** path (the source is fine; the destination model is the
  problem), and non-interactively as a **silent no-op**: exit code 0, and
  nothing written to `setupapi.dev.log`.
- `pnputil /install` alone stages the package but never runs
  `[DefaultInstall.NTamd64.Services]`. Its `/install` flag installs against
  *matching devices*, and a primitive driver has no hardware ID to match, so
  it reports success, stages the files, and leaves the service unregistered.

Other things that bite here:

- **The section is `DefaultInstall.NTamd64`, not `DefaultInstall`.** The INF
  only defines the architecture-decorated variant. Naming the undecorated one
  matches nothing and no-ops silently.
- **Deploy the *staged* INF, not the repo-root one.** MSBuild's `stampinf`
  step fills in `DriverVer` on the copy at
  `x64\<Config>\BlorgFS\BlorgFS.inf` *before* `Inf2Cat` hashes it. The
  repo-root `BlorgFS.inf` deliberately leaves `DriverVer` blank, so its bytes
  — and therefore its hash — differ from what the catalog contains. Deploying
  it fails with *"The hash for the file is not present in the specified
  catalog file. The file is likely corrupt or the victim of tampering."*
  That message sounds like binary corruption or a signing failure; it
  actually just means the wrong copy of the INF was deployed.
- **The registered service name is `BlorgFS`.** Not `BLORG`, not anything
  from an ad-hoc `sc create`. Verify with `sc query BlorgFS`; a `1060` from
  `sc query` means the `AddService` step never ran.
- Test-signing must be on (`bcdedit /set testsigning on`) and the driver's
  test certificate trusted, both of which `Install-BlorgFS.ps1` handles.
  Enabling test-signing requires a **reboot** before any test-signed driver
  will load; the script exits with status 2 to signal exactly that, and
  `Deploy-ToVM.ps1` reboots and retries once automatically.

Confirm a good install:

```powershell
sc query BlorgFS      # STATE : 4 RUNNING
Test-Path B:\         # True  -- the driver self-mounts, there is no mount step
```

### VMware / `vmrun` quirks

- The `.vmx` used for this project is **encrypted at the VM-config level**,
  which is separate from any guest OS login. Every `vmrun` invocation against
  it needs `-vp <vm-password>` before the command verb — including read-only
  commands like `list`. Without it: *"A password is required for this
  operation."*
- `vmrun`'s argument order is rigid:
  `vmrun [flags] COMMAND <vmx-path> [command-args...]`. The vmx path goes
  **immediately after the command name**, not at the end. Getting this wrong
  produces confusing errors like *"Cannot open VM: C:\some\other\path,
  unknown file suffix"* — it is trying to interpret your argument as the vmx.
- Guest credentials go in `-gu` / `-gp`, and VMware Tools must be running in
  the guest for any guest command to work. `vmrun checkToolsState <vmx>`
  is the quick health check; it can transiently report tools as down and
  recover on its own.
- `runProgramInGuest` defaults to a **non-interactive, Session-0** context.
  Anything that needs the interactive desktop (notably classic setup UI) will
  silently do nothing there. Pass `-interactive` to run on the console
  session. The two-step install above avoids needing this, but it is
  essential for *seeing* a setup dialog when diagnosing why an install
  failed.
- `runProgramInGuest` does not surface the guest process's exit code.
  `Install-BlorgFS.ps1` works around this by writing its status to a file
  that `Deploy-ToVM.ps1` copies back and reads — and deletes any stale status
  file first, so a crashed run cannot be misread as the previous run's
  success.

### Avoiding manual guest login

Windows leaves the guest at the lock/login screen after any reboot
(including the auto-reboot after a bugcheck), and pre-login the network
profile tends to sit as "Public" — which blocks ICMP by default, so `ping`
and some guest-automation calls look like the guest is unreachable when it is
actually just sitting at the lock screen waiting for a human. Set Windows
auto-logon once per VM image so this stops being a recurring interruption:

```powershell
$k = "HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion\Winlogon"
Set-ItemProperty $k AutoAdminLogon "1"
Set-ItemProperty $k DefaultUserName "<user>"
Set-ItemProperty $k DefaultPassword "<pass>"
Set-ItemProperty $k DefaultDomainName $env:COMPUTERNAME
Set-ItemProperty $k ForceAutoLogon "1"   # re-applies after a manual lock, not just cold boot
```

Also worth disabling for any long-running test session, so an idle timeout
does not re-lock the session mid-run:

```powershell
powercfg /change monitor-timeout-ac 0
powercfg /change standby-timeout-ac 0
powercfg /change hibernate-timeout-ac 0
Set-ItemProperty "HKCU:\Control Panel\Desktop" ScreenSaveActive "0"
```

This needs to be set once per golden snapshot — a `revertToSnapshot` to an
older snapshot taken before these were set will need it redone.

### Kernel debugging (KDNET)

The guest boots with `debug Yes` and a KDNET transport. Check its settings
from inside the guest with `bcdedit /dbgsettings` (key, port, host IP).

Connecting to an **already-running** target requires an explicit `target=`
with the guest's IP:

```
net:port=50000,key=<key>,target=<guest-ip>
```

`vmrun getGuestIPAddress <vmx>` gets the IP. Omitting `target=` only works
against a target actively announcing itself (e.g. right at boot); against a
running guest it simply times out.

See "Debugging the VM" below for what a normal break-in looks like, the
`g` (resume) timeout, and the `KdBreakPoint()` gotcha in Debug builds — all
of it applies here too.

### Testing inside the guest

The `Perf` tier of `tools\Invoke-BlorgChecks.ps1` must run **inside the
guest**, where `B:` is mounted and the HTTP backend is reachable. See
"Measuring performance" below for what the counters mean and how baselines
are updated.

## Debugging the VM: what's real and what's noise

This VM setup is flaky in ways that look alarming but usually aren't. This
section is a decision tree for telling the two apart, plus the specific
footguns that have cost real time. Read it before treating anything here as
a BlorgFS bug — most "the VM is frozen/crashed" moments were not.

**But read the next part first.** One very common "frozen VM" *is* BlorgFS,
and mistaking it for VIX flakiness costs the most time of anything here.

### The guest freeze that IS BlorgFS: `KdBreakPoint()` in Debug builds

**Largely fixed on 2026-08-22 — read this before blaming a Debug-build
freeze on the environment, and before re-adding a breakpoint to a rejection
path.**

`KdBreakPoint()` is `#if DBG`-gated by the WDK headers: an `int 3` in Debug,
nothing in Release. On a debug-enabled guest that `int 3` traps, and **with
no debugger attached the guest simply stops dead** — indistinguishable from
the VIX/host-memory flakiness described below. `vmrun` calls hang, the
console is unresponsive, the VM looks wedged. The tell is that resuming from
a debugger un-freezes it, and it re-freezes the moment something touches
`B:` again.

`Create.c` used to carry six unconditional `KdBreakPoint()` calls on its
access-mask and disposition rejection paths, so **any** process opening a
file on `B:` with an unsupported access mask froze the whole guest. That
fires constantly without you doing anything: Explorer, Defender (`WdFilter`
attaches to `\Device\BlorgDrive`) and `SearchHost` all probe files with
write masks, and anything registering a library or saving settings (Steam,
game launchers) opens for write as a matter of course.

**All of them are gone** — refusing a write on a read-only volume is
an expected outcome, not an anomaly worth trapping. **Do not re-add them.** The last one guarded a
create that matched no case at all; `CreateOpenNode` has no such case left.

**Confirm it in one command.** Attach KD, break in, and resolve the
instruction pointer:

```
ln <rip>
```

Landing anywhere inside the `BlorgFS` module — `BlorgFS!CheckFileAccess+0x46`
was the original signature — is a driver breakpoint, not a debugger
break-in artifact. Contrast with `nt!DbgBreakPointWithStatus`, which is the
normal forced break-in (see below). Check the module range with
`lm m Blorg*` if the symbol does not resolve. The driver has no breakpoints
of its own now, so this means one was reintroduced.

**Use a Release build for any correctness or performance testing.**
`KdBreakPoint()` compiles to nothing there, and the statistics counters are
always-on in Release anyway (see "Measuring performance" below), so nothing
is lost. This is still the right default even with the rejection-path
breakpoints gone — a Debug build also skews every performance number.
Attach a debugger *before* loading a Debug build so any remaining trap is
diagnosable instead of fatal:

```powershell
.\deploy\Deploy-ToVM.ps1 -VmxPath <vmx> -GuestUser <u> -GuestPassword <p> `
    -VmPassword <vmpw> -Configuration Release -RemoteHost 10.0.50.17
```

### First move: is the guest actually unwell, or is it just VIX?

`vmrun`'s guest-automation channel (VIX) and the guest kernel are two
different things, and they fail independently. A `vmrun` call timing out or
returning *"The VMware Tools are not running in the virtual machine"*
tells you **nothing** about whether the guest is actually broken — check the
guest directly before believing it.

**Fastest ground truth: attach a kernel debugger and look at two things.**

```
net:port=<port>,key=<key>,target=<guest-ip>
```

(`vmrun getGuestIPAddress <vmx>` gets the IP; omitting `target=` only works
against a target actively announcing itself, e.g. right at boot — see
"Kernel debugging (KDNET)" above.)

1. **Does the register/stack state show a real bugcheck**, or the debugger's
   own break-in artifact? Landing in `nt!DbgBreakPointWithStatus` (or, on
   some boots, a different but equally unnamed low address — see below)
   with a short 2-3 frame garbage stack is the **normal, expected** result
   of forcing a break-in on an otherwise-idle or -running system. It is not
   evidence of anything in BlorgFS. A **real** bugcheck shows an actual call
   chain: `nt!KeBugCheckEx` → `nt!HalpNMIHalt` → `nt!HalBugCheckSystem` (this
   session's specific signature — see the NMI section below).
2. **Is `System Uptime` advancing** across repeated break-ins a few seconds
   apart? If yes, the kernel is alive and running normally — whatever
   `vmrun` is complaining about is a host-side VIX problem, not a guest
   problem.

If both check out, the guest is fine. Stop chasing a "frozen VM" and go
fix whatever is actually making VIX unreliable (almost always host memory —
see below).

### Driving the guest: what works and what silently does not

Hard-won specifics for this VM. Each of these looked like a guest or driver
problem and was not.

- **`cmd.exe` via `runProgramInGuest` hangs indefinitely; `powershell.exe`
  works.** Reproducible even for `cmd.exe /c exit` with no redirection,
  while `notepad.exe` and `powershell.exe -Command exit` return instantly
  on the same guest. Each attempt strands a `cmd.exe` in the guest, so a
  pile of them is a symptom of this and not of anything else. **Drive the
  guest with `powershell.exe` only.**

  It does not always hang: it also returns **exit 1** on a completely
  healthy guest, for both `cmd.exe /c exit 0` and `cmd.exe /c ver`, while
  `powershell.exe -Command 'exit 0'` returns 0 in the same second. That
  makes `cmd.exe` uniquely bad as a *health probe*, which is the one job it
  looks perfect for: the probe reports every guest as dead, and any
  recovery escalation behind it then fires against a guest that was fine.
  On 2026-08-29 a sweep did exactly that, hard-resetting a working VM and
  producing a black console that was then read as evidence of a driver
  hang. The rule above already said not to do this.
- **`shutdown /r /t 0` never returns through `runProgramInGuest`.**
  `runProgramInGuest` blocks until the guest program exits, and with `/t 0`
  the OS tears the process down before it can exit, so vmrun waits forever
  on a status that will never arrive. The guest reboots normally and sits
  there idle while the host-side script hangs -- twelve minutes of apparent
  "slow measurement" that was one stuck call. Use **`shutdown /r /t 5`**:
  `shutdown.exe` schedules and returns, PowerShell exits, vmrun returns,
  and the reboot fires afterwards.
- **Pass scripts as files, not as `-Command` strings.** Bash mangles `$_`
  and `$($...)` before PowerShell ever sees them, which silently corrupts
  the script — the usual symptom is an empty output file rather than an
  error. Write the script locally, `copyFileFromHostToGuest`, then run it
  with `-ExecutionPolicy Bypass -NoProfile -File`.
- **`runProgramInGuest` does not return the guest's stdout.** Redirect
  inside the guest (`*> C:\...\out.txt`) and copy the file back. Do the
  copy-back even when the run reports a non-zero exit — that is usually
  where the actual error message is.
- **MSBuild from Bash mangles `/p:` switches into paths.** Run it from
  PowerShell with `-p:` form instead.
- **`C:\BlorgFS-Deploy` in the guest accumulates files across sessions.**
  There are results in there from days ago. Always write to a fresh
  filename or delete first, or you will read a stale file back and believe
  it is this run's output.

### Footgun: orphaned `kd.exe` processes break the build and freeze the guest

A `kd` session whose resume timed out (see below) leaves the **process
alive** even though the tooling has dropped the session id. Two things
follow, neither of which points at its cause:

- It holds `x64\Debug\BlorgFS.pdb` open, so the next driver build dies with
  `LNK1201: error writing to program database`. Every other project in the
  solution still builds, which makes it look like a driver-specific code
  problem.
- It is still attached to the target, so it can hold the guest halted —
  looking exactly like the VIX hang above.

Check for strays and clear the ones from your own session:

```powershell
Get-Process kd -ErrorAction SilentlyContinue | Select-Object Id,StartTime
```

Match `StartTime` against when you opened sessions before killing anything;
a `kd` predating your session may be someone else's live debugger.

### Footgun: a kernel debugger attached during a bugcheck LOOKS like a frozen VM

`AutoReboot` is configured on this guest, but a bugcheck that happens while
a KD session is connected **halts and waits for the debugger** instead of
auto-rebooting — completely normal WinDbg behavior, but from outside (or on
the VM's console) it is indistinguishable from a genuinely hung VM: the
screen just sits there, unresponsive, forever.

**If a hang coincides with a debugger session being open, close that session
with `resume: true` (or send `g`) before concluding the VM itself is stuck.**
This alone explained more than one "it's frozen" moment.

### Footgun: `g` (resume) reports "Request timed out" and kills the session

This is expected, not a failure — the resume itself works, but the tool call
wrapping it doesn't get a response until the *next* break, so it times out
and the session id stops being valid. **Open a fresh `open_kd_session` to
check state after resuming** rather than reusing the old session id or
retrying `g` on it.

### Footgun: an unresolved break address isn't automatically suspicious

Not every break-in lands in `nt!DbgBreakPointWithStatus` by name — on one
boot, forced break-ins repeatedly landed at an address with no resolvable
symbol at all (`lm` showed nothing there), at both ~1 minute and ~31 minutes
of uptime, with an identical kernel base both times. That pattern (same
address, same kernel base, across what should be a fresh KASLR slide) points
at the debugger's own break-in landing in a stable idle-loop location for
that particular boot, not a driver problem — confirm via the same
uptime-advancing check above rather than assuming an unnamed address means
something is wrong.

### Root-caused: service stop wedges in `STOP_PENDING` (no dismount handler)

`sc stop BlorgFS` leaves the service in `STOP_PENDING` indefinitely, after
which `sc start` fails `1056 (already running)` and a reinstall fails
*"The specified service has been marked for deletion"*. Only a guest reboot
clears it. Reproduces against a healthy, reachable backend after normal
successful use, so it is not the dead-backend socket-timeout case below.

**It is not a reference-count leak — every relevant count is already zero.**
Live KD state while wedged:

```
!drvobj \Driver\BlorgFS 2       -> DriverUnload: <non-null>
!devobj <volume DO>             -> RefCount 0
                                   ExtensionFlags (0x1) DOE_UNLOAD_PENDING
                                   AttachedDevice (Upper) ... \FileSystem\FltMgr
!devobj <BlorgDrive DO>         -> RefCount 0, DOE_UNLOAD_PENDING
dt nt!_VPB <vpb>                -> Flags 1 (VPB_MOUNTED), ReferenceCount 0
x BlorgFS!HttpActiveRequests    -> 0n1     (standing reference, never released)
```

Both drain gates still reading their initial standing reference of 1 (they
were then counts that started at 1; the request gate is now `HttpRequests`,
whose `Open` says the same) proves `BlorgDriverUnload` **was never
entered** — each drain releases that reference as its first action. That
rules out the drains, the intuitive suspect and the wrong one.

The actual chain:

1. `FsCtrlMountVolume` (`FsCtrl.c`) self-mounts: it creates the volume device
   object and sets `VPB_MOUNTED`.
2. Filter Manager attaches minifilters to the now-mounted volume — `fltmc
   instances` shows `WdFilter`, `UCPD`, `applockerfltr`, `bfs` and
   `FileInfo` on `\Device\BlorgDrive`.
3. On stop, `IopUnloadDriver` walks the driver's device objects. The volume
   device has `AttachedDevice != NULL` (FltMgr sitting above it), so it
   cannot be deleted: the I/O manager sets `DOE_UNLOAD_PENDING` and
   **defers `BlorgDriverUnload`**.
4. **`IRP_MN_DISMOUNT_VOLUME` has no handler.** `FsCtrl.c` cases
   `IRP_MN_USER_FS_REQUEST` and `IRP_MN_MOUNT_VOLUME`; dismount falls into
   `default:` and returns `STATUS_INVALID_DEVICE_REQUEST`. Nothing else will
   initiate a dismount either, because the driver mounted itself rather than
   being mounted by a storage stack.
5. The volume therefore never dismounts, FltMgr never detaches, the deferred
   delete never completes, and `BlorgDriverUnload` never runs.

Fix direction (not yet implemented): give the volume a real dismount path —
handle `IRP_MN_DISMOUNT_VOLUME`, free the root and volume nodes, clear
`VPB_MOUNTED`, and let FltMgr detach. Until then, **a guest
reboot between driver deploys is mandatory**, which `Deploy-ToVM.ps1` does
not currently do on its own.

### Known environmental issue: a CI guest on an AMD runner freezes

A Windows guest in GitHub Actions sometimes stops for good within five minutes
of a start: SSH times out during the banner exchange, QEMU still runs and no dump
is written. It is not BlorgFS. Four of 7 guests on AMD runners froze with the
driver not loaded, none of 9 on Intel ones (2026-12-28). A processor is stuck in
Windows' kernel integrity check (PatchGuard) with interrupts off, and others can
wait for it with a driver on their stack. To confirm it, run
`blorg guest qmp inject-nmi`: the dump says bugcheck 0x109 with a fourth parameter
of 0x115, or 0x80. The runner's processor is in `/proc/cpuinfo`.

### Known environmental issue: NMI_HARDWARE_FAILURE (bugcheck 0x80)

This VMware/AMD-virtualization setup occasionally bugchecks with
`0x00000080 NMI_HARDWARE_FAILURE`, confirmed unrelated to BlorgFS -- it
happens even with the driver not loaded -- and confirmed to correlate with
**host memory pressure** (see below) and heavy guest load. Two independent
occurrences triaged with `tools\Get-CrashVerdict.ps1 -SymbolServer` both
landed on the identical bucket:

```
0x80_4F4454_AuthenticAMD_NOERRREC_IMAGE_AuthenticAMD.sys
DriverOnStack: 0
```

`Arg1` decodes to the ASCII tag `'TDO'` and the captured stack is just
`nt!KeBugCheckEx` with nothing underneath -- a minidump limitation, not a
real call chain. `AuthenticAMD.sys` is WinDbg's generic fallback name when it
has no real driver to blame, not an actual faulting module. This pattern
matches a hypervisor/watchdog-injected NMI forcing a crash dump on a guest
that looked unresponsive, not a genuine hardware or driver fault.

**Before treating a `0x80` bugcheck as a BlorgFS finding**, triage it:

```
tools\Get-CrashVerdict.ps1 -DumpPath <path\to\dump> -SymbolServer
```

and check `DriverOnStack` — if it's `0` and the bucket matches the one
above, this is the known false alarm, not a new bug.

Heavier allocation load (e.g. a broad recursive directory enumeration)
seems to correlate with triggering this — plausibly because **Driver
Verifier's special pool** turns every allocation into extra TLB-flush IPI
traffic, which is exactly the kind of load that would expose a marginal
hypervisor-level IPI-ack timing issue. Consider disabling Verifier
(`verifier /reset`, then reboot) for routine correctness/perf runs and
reserving it for targeted memory-safety sessions, if this keeps recurring
under load.

### Host memory pressure breaks VIX reliability, not just VM performance

**Below roughly 3-4GB of host free RAM, expect `vmrun` guest-automation
calls to fail or time out frequently — copies, `runProgramInGuest`, even
`checkToolsState` — while the guest kernel itself remains completely
healthy.** This was directly observed and measured:

| Host free RAM | VIX behavior |
|---|---|
| 1.24 GB | Guest looked completely unresponsive; every call failed |
| 2.6 GB | Frequent failures, needed 2-3 retries per call |
| 3.2 GB | Frequent timeouts on trivial commands (`sc query`) |
| 8.1 GB | Fully reliable, no retries needed |

Check host memory before assuming a guest problem:

```powershell
Get-CimInstance Win32_OperatingSystem |
    Select-Object @{n='FreeGB';e={[math]::Round($_.FreePhysicalMemory/1MB,2)}}
```

`vmware-vmx` itself is worth checking too — it has been observed using
noticeably more working set than the VM's own configured `memsize` (e.g.
6.13GB against a 4GB `memsize`), plausibly `mem.hotadd` overhead; disabling
that (requires a VM power-off to edit the `.vmx`) is an untried but
plausible lever if this keeps recurring.

**Don't burn cycles on rapid VIX retries under memory pressure** — it just
adds more contention. Either wait for more host RAM to free up, or fall back
to the KD-based ground-truth check above, which doesn't depend on VIX at
all.

### Footgun: a PowerShell-in-guest crash isn't necessarily your script's fault

`runProgramInGuest` occasionally reports exit code `-196608` on completely
trivial scripts (a bare `sc.exe query` + `Test-Path`) under host memory
pressure. This looks like a script bug but reproduces on scripts with no
possible bug — treat it as another host-pressure symptom, not something to
debug in the script itself.

### "The semaphore timeout period has expired" on `B:\` is the backend, not the FS

Enumerating `B:\` failing with *"The semaphore timeout period has expired"*
(an `IOException` from `Get-ChildItem`) means the driver loaded and mounted
fine and is simply not reaching its HTTP backend.

The INF seeds `Parameters\RemoteHost` with the driver's own default,
**`10.0.50.17`**, and the port defaults to 8080. A guest installed before the
two were made to match still holds `blorgfs.blorg.lan`, which resolves to a
host that does not answer. Deploy with `-RemoteHost 10.0.50.17` (or fix
`HKLM:\SYSTEM\CurrentControlSet\Services\BlorgFS\Parameters\RemoteHost`
and reboot the guest, since the driver cannot be restarted).

Confirm which side is at fault from inside the guest before touching driver
code:

```powershell
(Get-ItemProperty HKLM:\SYSTEM\CurrentControlSet\Services\BlorgFS\Parameters).RemoteHost
Test-NetConnection -ComputerName 10.0.50.17 -Port 8080
```

Note that a driver pointed at a dead backend also makes service **stop**
pathological: every in-flight request has to burn its full socket timeout
(connect 4s per attempt, up to 4 attempts / send 15s / receive 30s for the
headers and for each 1 MB of the body, `Socket.c` and `HTTP_CONNECT_ATTEMPTS`
in `Client.c`) before unload can proceed, so `STOP_PENDING` can persist for
minutes and look like a hang.

### Solved: the vendor IOCTLs returned `ERROR_INVALID_FUNCTION` (device type)

`IOCTL_BLORGFS_QUERY_STATISTICS` / `RESET_STATISTICS` / `SET_TLS_PIN` all
failed with `ERROR_INVALID_FUNCTION` (error 1) from usermode — the
long-standing "statistics IOCTL broken" issue. **Root cause: they were
declared `CTL_CODE(FILE_DEVICE_FILE_SYSTEM, ...)`.**

The I/O manager routes an IOCTL by the device type baked into its
`CTL_CODE`: `FILE_DEVICE_FILE_SYSTEM` becomes `IRP_MJ_FILE_SYSTEM_CONTROL`
(an FSCTL), everything else becomes `IRP_MJ_DEVICE_CONTROL`. All three are
implemented in `DevIoCtrl.c` under `IRP_MJ_DEVICE_CONTROL`, so they never
arrived; they fell into `FsCtrl.c`'s unhandled-FSCTL `default`, which
returns `STATUS_INVALID_DEVICE_REQUEST` → `ERROR_INVALID_FUNCTION`. Fixed
by declaring them `FILE_DEVICE_UNKNOWN`.

Two traps worth knowing if this ever regresses:

- **The sandbox tests cannot catch it.** They call `BlorgDeviceControl`
  directly, so the routing decision never happens and every test passes
  with the broken device type. `DevIoCtrlTest.VendorIoctlsAreNotRoutedAsFsctls`
  asserts on the device type specifically for this reason.
- **`PerfHarness.exe` embeds the IOCTL codes at compile time.** After
  changing them you must rebuild it, or a stale binary keeps sending the old
  codes and still reports error 1 against a fixed driver. Note also that a
  **Debug** `PerfHarness.exe` will not start in the guest (missing debug CRT
  DLLs, exit code `-1073741515`) — deploy the Release one.

### Technique: diagnosing "my IOCTL returns the wrong status" via live KD

When a custom vendor IOCTL fails with a status that doesn't match anything
in the driver's own dispatch code, the fastest way to find out whether the
IRP is even reaching your dispatch routine is to inspect the live device
object stack, not just read source:

```
!devobj \BlorgFS
```

`AttachedDevice (Upper) ... \FileSystem\FltMgr` in the output means a
minifilter stack sits above your device and gets first look at every IRP —
relevant for any device created as `FILE_DEVICE_DISK_FILE_SYSTEM` and passed
to `IoRegisterFileSystem`, since Filter Manager treats it as a real
filesystem eligible for minifilter attachment regardless of whether the
driver intended it purely as a control device. Cross-reference with, from
inside the guest:

```powershell
fltmc filters      # which minifilters are loaded at all
fltmc instances    # which volumes/devices each one is actually attached to
```

Note: `Set-MpPreference -DisableRealtimeMonitoring $true` can silently no-op
under Tamper Protection even from an admin token — don't trust it without
checking `Get-MpComputerStatus` afterward.

## Measuring performance

**Benchmark on an optimised Release build with Driver Verifier disabled.**
Anything else measures the instrumentation, not the driver, and the two
mistakes compound.

`deploy\Deploy-ToVM.ps1` defaults to `-Configuration Debug`. A Debug driver
is unoptimised and compiles `BLORGFS_PRINT` in (it is a runtime check on
`global.LogLevel`, not a no-op; `ed BlorgFS!global.LogLevel 1` in a debugger
turns the trace on), so it is the wrong binary to time:

```bash
powershell -File deploy/Deploy-ToVM.ps1 -ForBenchmark
```

`-ForBenchmark` is the whole answer: it deploys Release, clears Driver
Verifier, reboots so the change actually applies, and then **waits for the
guest to go idle** before reporting success. Use it for every performance
run. `-Configuration` still wins if given explicitly.

That last step is not politeness. A freshly booted Windows guest runs
Defender, SearchIndexer, Windows Update and TiWorker for minutes, which on a
2-vCPU guest is both cores saturated -- it steals the CPU the driver needs
*and* makes `vmrun` calls slow enough to look wedged. A run taken inside that
window measured its usermode control at 25.63 MB/s before the driver and
14.04 MB/s after: a 45% collapse in one cycle. Bracket every driver
measurement with the control run immediately before and after it, and throw
the point away when the two disagree.

Driver Verifier is worse, because it is invisible in every output the
harness produces -- and because **it lives in the snapshot**. `Deploy-ToVM`
reverts before deploying, so verifier comes back on every deploy regardless
of what was done to the running guest. That is why clearing it is part of
the deploy rather than something to remember.

The driver reports its own build flavour (`BLORGFS_STATS_FLAG_CHECKED_BUILD`),
so `PerfHarness` refuses to print workload results from a checked driver
without saying so first. Nothing reports the verifier state, so check it:

```bash
verifier.exe /querysettings
```

If `BlorgFS.sys` is listed, the driver is running under whatever flags are
shown -- typically special pool, force IRQL checking, pool tracking, I/O
verification, deadlock detection, DMA checking, security checks and DDI
compliance checking. Every allocation is on its own guarded page and every
DDI call is wrapped. Disable it, reboot, measure, and put it back:

```bash
verifier.exe /reset
verifier.exe /flags 0x001209bb /driver BlorgFS.sys
```

Record the flag word before resetting; the value above is this VM's, not a
universal one. `-ForBenchmark` saves it to `verifier-before.txt` in the guest
deploy directory before resetting.

Faster still, set `BenchSnapshotName` in `blorgfs.env` to a snapshot whose
guest already has verifier cleared, and `-ForBenchmark` reverts to that
instead -- saving a reboot per run. Take it by hand: boot, `verifier.exe
/reset`, reboot, power off, snapshot. vmrun cannot snapshot an encrypted VM
while it is running.

This is not hypothetical. An entire performance investigation was run
against a Debug driver under that full verifier flag set and compared
against an *unverified usermode HTTP client*. The comparison was
systematically biased against the driver by an unknown but certainly large
factor, which invalidated a "2.8x the CPU per MB/s" conclusion outright and
left every ratio in the study unsafe to quote. Verifier belongs on for
correctness work and off for measurement, and which one is in force must be
stated alongside the numbers.

Counters are **always on**, including in release builds (`Statistics.h`/`.c`),
stored per-processor and read through two surfaces, both printed by
`PerfHarness.exe stats`:

- The standard `FILESYSTEM_STATISTICS` / `FAT_STATISTICS` one, via
  `FSCTL_FILESYSTEM_GET_STATISTICS(_EX)` on `\\.\B:`. `fsutil fsinfo
  statistics B:` cannot read it: fsutil refuses any file system not named
  NTFS, ReFS or one of the FAT family.
- The driver-specific counters (read dispatch mix,
  chunk-fetch latency histogram, connection pool, TLS) over `IOCTL_BLORGFS_QUERY_STATISTICS` on `\\.\BlorgFS`.

Two things to know before reading read numbers:

- **Buffered and unbuffered measure different systems.** Buffered goes
  through Cc, which supplies all of this driver's read-ahead, and is what
  playback looks like. `streams <dir> <n> <secs> unbuffered` bypasses Cc so
  every read reaches the driver, which is what to use when comparing the
  transport against a usermode HTTP client.
- **Warm runs are not measurements.** A second run against the same files is
  served from the Windows cache at thousands of MB/s with zero paging reads.
  Reboot the guest between points, and check that `paging reads` is non-zero
  before believing a number.

```bash
PerfHarness.exe seq B:\media\big.mkv --report run.txt
```

**One stream is not the workload.** Several readers at once is the normal
case -- a video and its subtitle track, a game streaming assets while its own
data file is open, a library browse overlapping playback -- and it behaves
differently enough that single-stream numbers can look healthy while the
system is starving streams outright.

```bash
PerfHarness.exe streams B:\ 8 30
powershell -File tools/Measure-BlorgScaling.ps1 -OutputPath baseline.txt
```

`streams` gives each reader its own file and thread and reports the **latency
tail** (p50/p95/p99/max) and a **fairness** ratio alongside aggregate
throughput. Aggregate alone is the wrong metric: a stream that stalls for a
second has failed even when the total looks fine, and equal throughput split
unequally is a different system from one that shares.

`Measure-BlorgScaling.ps1` sweeps stream counts and adds scaling efficiency
against the single-stream result. **It reboots the guest between runs**, which
is not hygiene: the Windows cache holds the previous run's files, and a
counter reset does not touch it. A second run against the same files is
served from RAM at thousands of MB/s with no paging reads at all, so a sweep
without a real reset measures that from the second row onward. `sc stop` cannot provide that
reset -- it wedges in `STOP_PENDING` (see "Debugging the VM" above).

**Mixed readers are reported apart.** `blend` runs players, copies, random
and overlapped readers and file opens together, each with its own p1, p50,
p90, p95, p99 and max; pooled, a copy's reads would hide the player's. It
needs one file of 64 MB or more per reader and enough smaller ones for the
opens, none read since boot. A p99 over fewer than 1000 samples is flagged. A
player's missed deadlines count against the driver only when `late wakes` is
near zero: otherwise the guest's scheduler held the thread.
Opens are timed from when each was due, one after another, so at a rate the
guest cannot keep up with their latency is a growing queue; `open alone` is
what one open took.

```bash
PerfHarness.exe blend B:\bench 12 player=2 copy=1 random=1 overlapped=8 open=20
PerfHarness.exe overlapped B:\bench\1.bin 64 32 5
```

The other workloads each hold one pattern: `seq`, `rand`, `demux` (a
container's interleaved tracks), `mixed` (sequential, then seeking, on one
handle), `compete` (two handles on one file) and `meta` (enumerate and open).
`streams <dir> 1 <secs> pace=<KBps>` is a lone player. `PerfHarness.exe` with
no arguments prints the usage of each.

**Quiet the test guest first.** `blorg guest quiet` turns off Defender,
search indexing and scheduled maintenance, then waits for five idle seconds;
it exits 1 if the guest will not settle or Driver Verifier is on. Boot with
`GUEST_CPUS` below `nproc` and it also gives the vCPUs processors of their
own. Coefficient of variation over repeated runs in one guest, before and
after, quiet always second:

| | as booted | quiet |
|---|---|---|
| Overlapped reads, depth 16, MB/s | 15.3% | 7.6% |
| Opens under load, p50 | 62.0% | 11.3% |
| Opens under load, p99 | 77.3% | 13.9% |

**Compare two drivers in one guest,** alternating them (`compare_run_id`,
[The guest in CI](#the-guest-in-ci)), with no other run active. GitHub's
runners differ by up to 2x, so runs on two of them do not compare.

Workload commands reset the counters first, so the numbers are attributable to
the workload. `--report` writes flat `key=value` metrics for
`tools\Compare-BlorgMetrics.ps1`, which checks both correctness invariants
(every inline paging read must have a fetch; fetch issues must balance
terminations) and perf deltas against a baseline in `tools\baselines\`.

Accept new numbers deliberately, never silently:

```bash
powershell -File tools/Invoke-BlorgChecks.ps1 -Tier Perf -PerfFile B:\media\big.mkv -UpdateBaseline
```

The driver runs in a VM for testing — `deploy\Deploy-ToVM.ps1` builds, copies,
and installs it via vmrun. Run the `Perf` tier inside the guest, where the
volume is mounted.

### What an allocation costs

Measured at driver load in the test guest (3 processors, Release, Verifier
off), nanoseconds for one allocation and its free, on one thread and then on
each of three doing nothing else:

| Block | One thread | Three threads |
|---|---|---|
| 120 bytes zeroed, pool | 119 | 154 |
| 120 bytes zeroed, lookaside list | 39 | 415 |
| 2,048 bytes, pool | 88 | 468 |
| 4,096 bytes, pool | 283 | 2,276 |
| 4,080 bytes with 300 zeroed, lookaside list | 40 | 434 |
| MDL, pages locked and unlocked | 208 | 621 |
| MDL, built for nonpaged pool | 60 | 68 |

So keep a block on a hot path under a page with its pool header, and give it a
lookaside list for its size, not by default: every processor shares the list's
head, and for small blocks the pool wins once threads meet there. An HTTP
request is one such block (`HTTP_CONTEXT_BLOCK_BYTES`). None of this shows in a
whole request, which takes hundreds of microseconds.

## Metadata caching: current state

Every request costs about one round trip on the reference link however
small it is, so the levers left on metadata are how many requests a
workload makes, not how fast each one is. Two caches in `PathCache.c`
remove them; both are in-memory only and both are lost on unload.

| Cache | Answers | Kept for, feed down | Kept for, feed live |
|---|---|---|---|
| Path cache | An open's exists/not-found and metadata, without a fileinfo GET, for a path asked about by itself | 4 s (`PATH_CACHE_TTL_100NS`) | 5 min (`PATH_CACHE_FEED_TTL_100NS`), which the server's reset once a minute cuts to about one; a not-found stays 4 s, since the server's watcher can miss a create |
| Listing cache | A directory query, without a dirinfo GET; while fresh, the same for an open of anything in the directory | Fresh 4 s, then served stale 26 s more while one background refetch replaces it | Fresh 5 min, cut to about one by the same reset, then the same 26 s of stale |

A listing is an immutable, reference-counted snapshot. Each handle
enumerates the one it took on its initial query until it restarts the
scan, so a refresh landing mid-`dir` never moves entries under the
handle's index; the cache holds its own reference and a 32 MB budget.
The budget is enforced within the bucket a listing is published to, and
expiry is otherwise noticed only in a bucket taking a publish, so a publish
over budget first reaps every bucket's dead listings
(`ListingCacheReapDead`); before that, expired listings in quiet buckets
held the budget and new ones were refused room. Only directory queries take
a stale listing: an open's not-found does not, since a stale listing would
hide a file the server has gained.

An open looks in its parent's listing first and in the path cache only when
there is no fresh one (`BlorgPathCacheLookup`), so a name is held once and the
listing wins over an answer read earlier. Nothing a listing answers is copied
into the path cache. When the listing goes, its names go with it: the feed drops
it when one file in the directory changes, and an open of any other then asks
the server, once, until the directory is listed again. A listing the cache has no
room for answers nothing. What the path cache was asked beneath a directory
stays when the directory is listed again, until its own lifetime or the feed
ends it.

**The rule a change must keep: every result read from the server is
inserted with the ticket taken before it was read.** Every invalidation
advances one sequence before it sweeps, and an insert whose ticket is older
is refused under the bucket lock (`BlorgPathCacheTakeTicket` states the
argument in full). Without it, a fetch issued before a change and
completing after the invalidation for it caches the old answer for a full
TTL. A result read from the cache instead of the server keeps the ticket
of the fetch behind it: a lookup hands back the sequence its entry was
inserted under, so a file opened from a cached listing is not current if any
invalidation ran since that listing was fetched, not only since the
lookup. Otherwise an invalidation that had advanced the sequence but not
yet swept the parent's bucket would let a create stamp the old file with
the new sequence. Two fetches of one directory resolve the other way round: the
later-issued one wins whichever completes first. `PathCacheSchedTest`
proves the first across every interleaving, and
`PathCacheListingTest.LaterIssuedFetchWinsWhicheverCompletesFirst` the
second in both completion orders. The change feed below invalidates
through the same calls and inherits the guarantee, as a write path will. Every
insert takes a ticket, so none can go without it.

`PerfHarness stats` reports `listings hit/stale/miss` and the background
refreshes issued.

### Names in another case

A name is found in any case, as Windows folds case, and everything after the
open goes by the name on disk. server-rs folds with a copy of Windows' upcase
table and serves contents and listings by the exact path only. Its answer to
an open carries the path if the request spelled it otherwise
(`DirectoryEntryMetadata.path`), and the create takes that spelling before it
inserts the node. So do creates answered by the path cache or by a listing,
which keep names as the server has them. The path is respelled in place, in
the create's `FileName`: names equal but for case are equally long.

**The rule a change must keep: a node's `FullPath` is the server's spelling.**
Every read and listing asks by it. Fold case only with the `Rtl` routines or
that table: Rust's `to_uppercase` disagrees with Windows on 256 characters.

Of names on the server that differ only in case, server-rs lists and opens the
first in byte order, and logs the others.

Not handled: a file renamed on the server only in case, or a new first of
such names, while its node is resident. The node keeps the old spelling and
its reads fail until it goes.

### The change feed

server-rs numbers each batch of changes as its filesystem watcher reports it,
without debouncing, and answers `GET /get_changes?epoch=E&since=G` with what changed after
generation `G` as a `ChangeBatch` (the `schemas` table), holding the
request up to 20 s when nothing has. `ChangeFeed.c` follows it: one system
thread per volume, one poll in flight, started when the volume is created
and stopped before it is torn down. A modified path invalidates itself and
its parent's listing; a created or removed one everything beneath it too;
more than 64 structural paths in one batch flush the whole cache. Every
change is also reported through `FsRtlNotifyFullReportChange`, so an
Explorer window on the directory refreshes.

**What makes the long lifetime correct is a contract on both sides.** The
server bumps the generation before it invalidates its own cache, publishes
after, and marks any answer whose load a bump overtook (or whose path is
spelled otherwise on disk) `Cache-Control: no-store`; the driver never caches
those (`NoStore` on the metadata and the listing). So an answer read after
the driver applied generation `G` reflects every change up to `G`, and
every later change arrives as an invalidation, which the ticket rule above
makes win over a read racing it. The lifetime is applied when an entry is
read, not when it is written: the feed going down shortens everything
already cached at once. Going live flushes first, because nothing cached
before then was covered by any feed (`BlorgPathCacheFollowFeed` has the
ordering argument). So a reader takes the lifetime before the sequence: the
other way round, a stamp from before the flush could pass on the old sequence
and the new lifetime.

The feed is live from the first reset the server answers until the first
poll that fails (a 503 while the server's watcher is down, a 404 from a
server that predates the feed, a timeout); a failure backs off 1 s doubling
to 30 s. A reset, or a batch from another server process (`epoch`), flushes
everything.

**Nothing cached outlives a change by much more than a minute.** The watcher can
miss changes (a write through a memory mapping, another machine's on a network
mount), so once a minute the server drops all it has cached and sends every
client a reset. That is the bound while the feed is live, not the 5-minute
lifetime, which only decides if the resets stop while polls still succeed.
Everything read again after a reset costs a request, so a warm benchmark that
runs past a minute includes some.

**A folder watch ends when changes may have been missed.** A batch from a new
epoch, which is what the driver sees after a failed poll or a server restart,
completes every watch with `STATUS_NOTIFY_ENUM_DIR` and nothing in it, and the
program lists the folder again. FsRtl keeps no sign of that for a handle between
two watches, so each handle remembers how many losses it had seen (`NotifyLosses`)
and its next watch says so. The reset once a minute keeps its epoch and ends no
watch; it would make every Explorer window list its folder every minute. The cost
is a gap: a loss the server reports by a reset in the same epoch, as when its own
watcher overflows, looks the same, so the caches are right and the watchers are
not told.

`ChangeFeed=0` under `Parameters` turns the follower
off; `PerfHarness stats` reports whether it is live and its polls, failures,
resets, paths and flushes.

**A resident FCB is refreshed on reopen, not while it is open.** An FCB
outlives its last handle while the cache manager holds the file's pages. The
warm open path (`CreateNodeIsCurrent` in `Create.c`) trusts it only while its
metadata stamp passes the path cache's own rule
(`BlorgPathCacheTicketCurrent`: no invalidation since, younger than the
lifetime), or the caches hold the same size and write time.
It checks and opens under one hold of the file's resource, which every change to
the stamp, the version and the open count takes too, so no handle it goes by
closes in between.
Otherwise the open resolves cold and `CreateFcbRefresh` purges the old pages and takes
the new size, so a file that changed on the server reopens as it is now:
NFS's close-to-open rule. A stamp taken from a cached path entry is the
ticket of the read behind that entry, not of the lookup, so an invalidation
that advanced the sequence before sweeping the entry still fails it. Two opens
can resolve cold at once and finish in either order, so an answer read before
the one the FCB holds is dropped, and a `no-store` one never counts as current.
While any handle is open the FCB is left alone, since its readers share one cache.
A mapped view, a running image or a read still using a closed handle's cache map
(`ClosedReaders`) keeps the old copy too, until the next reported change or the
cache's lifetime, so opens in between
do not retry it (`FcbRefreshesDeferred`). The guest's `changes` check reads
`grows.bin` before it grows and again after.

Their use is checked before the FCB takes the new version, not left to the purge
to refuse: what they page in between is the new version, or, past a new end,
zeros (`STATUS_END_OF_FILE`) that then stay in the old copy.

**`NodeTable` is the only index of what is open.** A node enters it already
referenced by the open that made it and is freed by the close that drops the last
reference, both under its bucket's push lock, so a node in the table is always
referenced and nothing sweeps idle ones. `CcPurgeCacheSection` and
`MmFlushImageSection` can close the last file object Cc or Mm kept, from inside
the open that called them, so an open takes its reference before it refreshes the
FCB. Folders above an open file have no node of their own.

**A folder is checked on reopen too.** A DCB stays while a handle to it is open,
so one the server has deleted could otherwise be opened for as long. It is
trusted only while the caches hold a folder of that name with the same write
time; otherwise the open asks the server, and the folder takes the new time. Where
the server has a file in place of a folder, or the reverse, the old node leaves
the node table and lives on for its open handles only. The one exception is a
file that has a handle open, itself or a folder above it replaced or not: opens
of its path keep getting it until the last handle closes. The root is never
checked, so it reports 0 for its times, and mounting does not wait for the
server.

**Index a path-keyed table by the top bits of `BlorgHashPath`, never by
masking `RtlHashUnicodeString` directly.** Its default is x65599, and 65599
is -1 mod 64, so the low bits are an alternating character sum and sibling
paths pile into a few buckets. Measured with the hash masked to 64 listing
buckets: 121 directories of one tree in 19 of them, and a repeat `dir /s`
refetched two thirds of them from evictions alone. The sandbox shim hashes
with x65599 so a test sees the real spread
(`PathCacheListingTest.EveryListingOfADeepTreeStaysCached`).

### Answers that differ from NTFS on purpose

The rest of what was compared with NTFS answers the same.

| Asked | Answer | Why |
|---|---|---|
| A name with `:`, `*`, `?`, `"`, `<` or `>` | Looked up on the server, so not found if it is not there | A Linux host can hold such names. NTFS says the name is invalid. Only `::$DATA` is taken as a stream |
| `.` within a path the kernel receives | `STATUS_OBJECT_NAME_INVALID`, as for `..` | NTFS says the path is not found. Win32 removes both before the driver sees them |
| A listing | Has no `.` and `..` entries | Programs skip them |
| Creating a file or a folder, one that exists included | `STATUS_ACCESS_DENIED` | The volume is read-only |
| An open by file id | `STATUS_NOT_IMPLEMENTED` | Nothing maps an id back to a path |
| A file's id | A 64-bit hash of its path as the server spells it (`BlorgFileIndex`), in listings and handles alike | Nothing is stored for it. It changes when the file is renamed on the server, and two files can share one by chance |
| A delete, a rename or delete on close | `STATUS_MEDIA_WRITE_PROTECTED` | The volume is read-only |
| A name with a backslash, which a Linux host can hold | Left out of listings and change notices, and cannot be opened | A program would join `..\evil` to its folder and be led out of it |
| A file of more than 2^48 bytes | `STATUS_FILE_TOO_LARGE` | Windows was seen to stop answering when it cached one of 2^54 |

A 404 with `x-not-found: folder` is `STATUS_OBJECT_PATH_NOT_FOUND`, and the path
cache keeps which of the two it was. A 400 is an invalid name. A failure with no
meaning of its own, a 500 or 503 among them, is `STATUS_UNEXPECTED_NETWORK_ERROR`.

**A server cannot hold a request by sending a byte now and then.** A request gets
`SOCKET_RECEIVE_TIMEOUT_MS` for its headers and the same again for each
`SOCKET_RECEIVE_PIECE` of its body, however many receives that takes, and then
fails with `STATUS_IO_TIMEOUT`. A TLS handshake gets it once. So a server slower
than about 35 KB/s fails reads, and one long read lasts as long as it is large.
`BlorgStartWskReceiveDeadline` is the only thing that gives more time.

`HTTP_MAX_CONTENT_LENGTH` bounds only answers held in pool. A file's data goes to
the reader's own pages, which are as large as the read.

A 416 means the file shrank on the server while a handle was open, and is
`STATUS_FILE_INVALID`. Never let a paging read inside the size the driver holds
end with `STATUS_END_OF_FILE`: Windows then fills the page with zeros and the
read succeeds.

Byte-range locks hold between handles of this volume only; the server is not
told. While a file has locks its fast I/O is `FastIoIsQuestionable`, so a fast
read asks first. Every change of `IsFastIoPossible` goes through
`BlorgUpdateFastIoPossible`, with the node's resource held.

### Subtree listings

A directory query that misses the listing cache asks for the listings
beneath the directory too: `get_dir_info?subtree=N` (`SubtreeEntries`,
default 2048, 0 off). server-rs walks breadth first and stops before the
first listing that would take the answer past `N` entries, each listing
counting its entries plus one, so what arrives is always every directory
nearer the top than what does not. Each descendant names its directory by
position, the `subdirectory`-th entry of its `parent` listing, so the
driver builds every path from names a listing already carried and no path
string crosses the wire. `HttpDecodeDescendants` keeps the decodable
prefix and never fails the answer over them; `DirCtrlPublish` takes them
off the listing before it is shared and publishes each to the listing
cache under the fetch's one ticket, so an invalidation that overtook the
fetch refuses them all. Background refreshes stay single listings.
`PerfHarness stats` reports `listings prefetched`.

## Read-ahead policy: current state

This is the driver's read-ahead behaviour as it stands today, stated
without the history. The full derivation — every dead end, reversal and
measurement that produced these rules — is the evidence trail immediately
below; read it before changing any of this, since several of these rules
exist specifically because a simpler version of them measurably failed.

**Lookahead is entirely Cc's built-in read-ahead**, sized per file object
via `CcSetReadAheadGranularity`. The driver's own prefetcher and chunk
budget are gone (git history only) and are not coming back as-is — see
"Disk cache: current state" for what replaced them.

| Rule | Detail |
|---|---|
| Starting granule | **128 KB**, every file. Registry: `ReadAheadGranularityKb` (0 = never call `CcSetReadAheadGranularity`, leaves Cc's own default of `PAGE_SIZE`). |
| Shrink | A window that fetched more than **2x** what it consumed (one granule of lead allowed). Applies to every pattern; does not consult the consumer. |
| Grow | Only when **all** of: the consumer never idles (`ReadIsGreedy` in `Read.c`, idle ticks under 25% of a window); the transport is quiet (fewer than `READ_AHEAD_ADAPT_QUIET_DEPTH` fetches in flight, fixed at **6**); 16 consecutive exactly-adjacent reads on the *current* stream (`ReadCurrentStreak`/`ReadLastStreamIndex` — not the longest streak across trackers, which oscillated); and Cc is still honouring the granule last given (largest paging read in the window against the granule asked for — not a rate or a clock). |
| Growth ceiling | **2 MB** (`ReadAheadMaxGranularityKb`), chosen because Cc itself caps around ~1.1 MB on this rig and going further bought nothing. |
| Feedback loop | On by default; `ReadAheadAdapt=0` pins the granule (useful for A/B measurement). |
| Whose state | The window (fetched against consumed, idle and busy ticks, largest paging read) is the file's, on the FCB, because every handle shares one cache. The granule and the run of agreeing votes are the handle's, on its CCB, because Cc acts on the mask of the file object it was told on: a window is judged against, and moves, the granule of the handle whose read closed it. Each handle starts at the starting granule on its first cached read. |
| Slack-based growth | On by default; `ReadAheadSlackGrowth=0` disables it. |
| Fair share | Past `ReadFairBudgetKb` (default **2 MB**) of fetches in flight, read-ahead from a file that already has a fetch in flight is **held** and admitted on each completion in start-time fair order, by bytes per file (`ReadFair` in `Read.c`): a file that has fetched less recently goes first, and every backlogged file gets the same bytes whatever its fetch size. A file with nothing in flight is never held (Cc keeps a player to one read-ahead at a time), nor are demand faults and uncached reads; and when a file's last fetch settles, its earliest held read is admitted whatever the budget, because other files' demand can keep the link past it for as long as they run (that stranded a player for 25 s beside two copies). Under the budget, which is everything a lone reader on a quiet link does, nothing waits. Counted as `ReadsHeld`; `ReadFairBudgetKb=0` never holds. Separately, once `ReadFairFetches` (default **16**, see "The fetch limit" below) are in flight, a file with one among them sends no more, demand included, and what waits goes out in the same fair order; a file with none in flight still goes at once, up to 32 in all. Unbounded, a mapped read faulting a page at a time once issued 10,100 4 KB fetches together, overran the server's accept queue and failed `PrefetchVirtualMemory`. Whether a fetch waits is decided under the lock only; one that must wait and cannot get the work item that would release it fails with `STATUS_INSUFFICIENT_RESOURCES` rather than going out past the limit. |
| **Removed**: "loaded transport grows the granule" | Was in the tree, measured to be up to **12x worse** on paced/deadline workloads, deleted outright. Growth today is slack-only. |

**What this gets right, measured:** a greedy sequential reader (file copy)
reaches ~1.0x a usermode HTTP client on the same link at the same moment;
amplification stays under 1.2x on every pattern including sparse/random
access; paced playback at realistic bitrates misses effectively no
deadlines.

**Fair share, measured** on the tap reference link (two runs per arm,
interleaved): a 6 MB/s player beside three copies missed 27% of its 40 ms
deadlines with `ReadFairBudgetKb=0` and got 2.8-4.1 MiB/s; at 1-2 MB it
missed 5-14% and got 5.0-5.6 MiB/s. A fetch's wait for its first byte under
that load fell from 129-189 ms to 11-24 ms, and the four-stream worst read
from 2.0-3.8 s to 1.2-1.4 s. It costs a lone copy 3-4% (28.1 to 27.0-27.4
MiB/s), and the paced player alone is unchanged at 0 late.

**The starting granule, measured across links** (128, 512 and 1024 KB, two
interleaved passes on a LAN, at 5 ms, and at 250 Mbit/5 ms): sequential
throughput is about equal at all three. On the 250 Mbit link four paced
players missed 0% of deadlines from 128 KB, 1.8-1.9% from 512 and 3.3-3.5%
from 1024, and sixteen streams' p99 read went from 228 ms to 640 and 740-836.

**Finishing a cached miss.** `CcAsyncCopyRead` replaced a worker of the
driver's own that waited for the pages. 64 KB random overlapped reads, before
and after:

| MB/s | 32 in flight | 64 in flight |
|---|---|---|
| 20 ms link | 48 to 86 | 48 to 94 |
| 50 ms link | 19 to 37 | 19 to 38 |

The worker pool had also capped fetches at 8 on two processors, and losing
that cap is what the fetch limit below makes up for. Three other designs were
measured in one guest and dropped:

- **A system worker that waits for the copy**, as fastfat does: no faster
  (97-109 MB/s at depths 16 and 32 on a LAN, against 101-131).
- **A fetch straight into the caller's buffer**: 137-151 MB/s, but it leaves
  nothing in the Windows cache. Random reads over a 64 MB file ran at 48 MB/s
  on a 20 ms link, first pass and second, against over 4000.
- **A system worker that sends the cache manager's asynchronous reads**, which
  otherwise all go out on its one `CcAsyncReadWorker` thread: 205 to 178 MB/s
  with 8 in flight on a LAN, 222 to 188 with 16.

**Closing a handle mid-read.** An overlapped handle can be closed while a read
uses its cache map, and the cache manager goes on using the map after
`CcAsyncCopyRead` returns, until the read completes. Tearing it down before
that crashed the guest (in `CcUpdateReadHistory`, from a dump) within four
minutes of closing files with reads outstanding, three times in three. So a
handle counts the reads using its map, and whichever comes last, its cleanup or
a read, tears it down (`ReadAcquireCacheMap`): 565,000 closes over 22 minutes
without a crash. Holding the FCB resource across the read, as fastfat does, was
measured in two guests on a 20 ms link and dropped: opening or closing another
handle of the file during a synchronous miss took 16 to 36 ms, against 0.01 to
0.03.

A later synchronous miss is fast I/O, which holds the resource over the
network in `FsRtlCopyRead`, as Cc's read-ahead does: opens and closes of that
file wait for either.

**The fetch limit** is a setting, `ReadFairFetches`, 1 to 32. It binds only a
file read many ways at once: a player or a copy has too few fetches in flight
to reach it. 64 KB random reads in the guest, MB/s, mean of repeats:

| Limit | 20 ms, 2 processors | 20 ms, 4 | LAN, 2 | LAN, 4 |
|---|---|---|---|---|
| 8 | 24 | 24 | 163 | 222 |
| **16** | 49 | 49 | 75 | 180 |
| 32 | 57 | 98 | 54 | 173 |

A longer round trip needs more in flight, so 8, the worker pool's old cap on
two processors, halves a slow link. The LAN loss is the guest's network card,
which has Windows' default of 256 receive buffers: with 2048, 16 and 32 run as
fast as 8 (196-266 and 173-252 MB/s against 196-223), and plain sockets behave
the same. Give the card more buffers rather than lowering the limit. At
250 Mbit all three fill the link. A copy at 20 ms, before or after such a
burst, runs at 21-35 MB/s at every limit with 2048 buffers; with 256 one after
a burst sometimes fell to 8-15, at 32 most often.

The limit once adjusted itself, judging the wait for a first byte against the
shortest seen lately. That was dropped: it was built around that network card,
it judged badly when a server's own answers varied, and TCP already does this
for each connection. Real network cards and ARM are not measured.

A held read is sent by the completion that frees its slot
(`ReadFairIssueHeld`), as the request text is built once per file. A worker
sends it only when no connection is pooled, the stack is short or the disk
cache is on; sending every held read from a worker cost a 4-processor LAN
170-207 MB/s against 207-291 with 32 in flight.

**What is not solved, and isn't a granularity problem:** eight paced
consumers demanding the *entire* link at once miss 0.5%-33% of deadlines in
every configuration tried, pinned or adaptive. That's bandwidth
starvation, not something a granule choice can fix. When those streams
starve at the ceiling they also stop idling and get misclassified as
"greedy" by the slack signal — recorded as a known, harmless (net) edge
case, not fixed. It is why the link is shared by fair order rather than by
that label (Reverted experiments, below).

**The identified next lever, untried:** raise the number of fetches in
flight for a sequential reader without raising the granule. The
512 KB-vs-128 KB gap traces to too few fetches in flight to amortise
time-to-first-byte at the smaller size (depth ~2.7 at the driver's typical
operating point), not to the granule being inherently slower.

## Evidence trail: the playback-stutter investigation

The policy in "Read-ahead policy: current state" above didn't come from
first principles — it came from a specific investigation, several dead
ends, and two reverted implementation attempts. This section keeps the
conclusions and the reusable lessons, compressed; the full round-by-round
measurement tables and every superseded hypothesis along the way are not
reproduced here but are recoverable from this file's git history, per the
[documentation discipline](#documentation-discipline) above of writing
down what was *not* true, not just what was.

### The investigation, compressed

Reported symptom (2026-08-28, master, Release, Verifier off): video and
subtitle lag watching media off `B:`. The file that reproduces it does
0.33 MB/s sustained against a driver that does 17-28 MB/s, so throughput was
never the question — **the trigger is enabling subtitles**, and until they
are on, nothing about this driver is visible to the player at all. A local
control (the same file copied to the guest's own disk, same player, same
seeking) played smoothly with zero reads recorded by this driver's
counters, which exonerates decode and CPU capacity as independent
explanations.

Four candidate causes were tested and ruled out — see "What it is not"
below. What was left: subtitles make the demuxer jump around the file
(sequential paging reads fall from 100% to ~70%), which defeats Cc's
read-ahead prediction for a third of reads and forces demand fetches the
player blocks on. A demand fetch is dominated by time-on-the-wire (~65% of
it is body bytes crossing the link), not by anything this driver does with
the CPU.

Comparing against NTFS (which reads in ~98 KB clusters against this
driver's ~675 KB) pointed at `READ_AHEAD_GRANULARITY` as the lever. A sweep
across four fixed granules (4 KB to 512 KB) showed **no single constant
works**: a large granule wins on throughput and loses badly on tail latency
(a one-second stall on a filesystem whose purpose is playback), a small one
is the reverse, and which one wins depends on load — a lone reader wants a
small granule, a saturated transport wants a large one. That ruled out a
constant and pointed at an adaptive, per-file-object policy, made possible
because `CcSetReadAheadGranularity` turned out to be safely re-callable
mid-stream (undocumented, confirmed by measurement).

The adaptive policy went through two real bugs before landing on today's
rules. First cut: growth was gated only by an amplification check, which
an operator-precedence mistake (`else if`) silently disabled — a bursty
read pattern inheriting a grown granule from a preceding sequential phase
amplified 2.82x before the waste test was moved back in front of the grow
test. Second: growth keyed off the *longest* streak seen across all stream
trackers on the FCB, so a stale streak from an earlier sequential phase
kept growth armed indefinitely and the granule oscillated; keying off the
*current* stream's own streak (`ReadCurrentStreak`) fixed it.

The growth ceiling (2 MB) also took two failed attempts at self-tuning
before settling on a fixed, measured constant — see "Reverted experiments"
below. A "grow when the transport is loaded" rule was in the tree for a
while and measured to make paced/deadline workloads up to ~12x worse before
being removed outright; growth today is gated on consumer slack (idle vs.
busy) only, not transport load.

One gap remains open, and is a limit rather than a defect: eight paced
consumers demanding the entire link at once miss 0.5%-33% of deadlines in
every configuration tried, pinned or adaptive. That's bandwidth starvation,
which no granule choice controls. The identified next lever — raising the
number of fetches in flight for a sequential reader rather than the granule
size, since the real constraint at the driver's typical depth (~2.7) is too
few fetches to amortise time-to-first-byte — has not been attempted.

### What it is not

Tested and dead, recorded so they are not re-proposed:

- **Not the MKV Cues index.** The theory was that each seek drags a read to
  the index at the end of the file. `end-of-file` reads: **0**.
- **Not metadata.** The theory was that the player re-opens or re-stats on
  seek. `creates` and `file info`: **0 and 0**.
- **Not decode or CPU capacity.** The local-disk control above played
  smoothly with zero reads recorded by this driver, on the same two vCPUs.
- **Not seeking.** Twenty-five scripted seeks at two-second intervals, the
  rate the reporter used, produced zero reads over a frame interval. An
  earlier version of this investigation wrongly concluded seeking was the
  cause, from a synchronous-read simulation that exhibited the problem it
  was built to look for rather than the real, asynchronous access pattern.

### Reverted experiments

Four things were built, measured, and pulled back out. Recorded so they
are not re-proposed without new evidence:

- **A self-tuning growth ceiling** (two versions: keep-only-if-10%-better,
  revert-only-if-10%-worse). Both regressed sequential throughput and
  neither shipped. The reason generalizes: per-window throughput can't
  resolve an ~11% marginal effect through a link whose own noise is ~30%,
  and no threshold fixes that — loose enough to survive the noise is loose
  enough to never fire. The ttfb/body ratio was the obvious alternative
  signal and doesn't work either, since ttfb grows with the granule too.
  What shipped instead: a fixed 2 MB constant, and the byte-count-based
  "did Cc honour the granule" signal used elsewhere in the policy, which
  doesn't depend on a stable link to measure.
- **Pipelining the receive** (posting the WSK receive at send-issue instead
  of send-completion, to shrink time-to-first-byte). Measured consistently
  *worse* across interleaved pairs — the send-completion DPC was never what
  the request was waiting on. Also surfaced a real use-after-free in the
  sandbox (a receive can complete synchronously and free the context before
  the send is issued) with a clear fix if this is ever revisited: from the
  moment the receive is posted it owns the context, and the send completion
  may only stamp a timestamp and record status — never fail, retry,
  complete or kick.
- **Holding a greedy reader's read-ahead behind everyone else's
  fetches**, using `ReadIsGreedy` to tell copies from players. On the tap
  reference link it halved the four-stream tail (max app read 4.3-5.6 s to
  2.4-2.6 s) and did nothing for a 6 MB/s player beside three copies
  (29-30% of 40 ms deadlines missed, as on master): a player that falls
  behind reads back to back to catch up, is classed greedy, and was held
  with the copies. No consumer-side label survives starvation, which is
  what the fair-share rule avoids by not classifying at all.
- **Splitting one fetch into concurrent range requests** over partial MDLs,
  to get a short stall and a large granule at once. Measured worse at every
  slice count tried — this guest has two vCPUs, so concurrent WSK receives
  and HTTP parses serialize rather than overlap, and splitting just adds
  per-slice overhead. `READ_AHEAD_PARAMETERS.PipelinedRequestSize` in
  `ntifs.h` describes exactly this and would invite trying it again; the
  answer may differ on a guest with more processors, but does not on this
  one.

### Lessons learned: measuring this driver

Every one of these cost a wrong conclusion before it was understood, and
they apply to any future performance work here, not just read-ahead.

**Driver-side latency is not what a user feels.** The cache manager sits in
front of all of it and exists to hide exactly those numbers -- driven at
playback rate the driver was issuing 67 ms fetches while the reader saw
0.11 ms. `UserReadLatency*` in `BLORGFS_STATISTICS` is the number to read;
the chunk-fetch block explains it but is not it.

**Most application reads never become an IRP.** Buffered synchronous reads
of a cached file are served by fast I/O, so timing `IRP_MJ_READ` produced
one sample against a reader's 780. `FastIoRead` is wrapped
(`BlorgFastIoRead`) for this reason: `FsRtlCopyRead` is where a caller
blocks, because it calls `CcCopyRead` inline.

**Validate instrumentation against something independent before trusting
it.** The user-read timer was checked against a usermode reader measuring
itself on the other side of the syscall boundary: 780 samples against 780,
max 31.174 ms against 31.4 ms. Without that step its first version -- which
saw one read in 780 -- would have looked like a finding.

**A simulation of a player is not a player.** Read pace, read size, and
whether reads are synchronous all change the answer, and a reader written
to exhibit a hypothesis will exhibit it. Drive the real application:
`PerfHarness reset`, run it, `PerfHarness stats`.

Two further traps already paid for: reads at full speed measure read-ahead
working rather than playback feeling slow, so pace a simulated reader at
the real bitrate; and every `*MaxUs` field was summed across processors
rather than max-reduced until 2026-08-28, so any maximum taken from this
driver before then is inflated by roughly the processor count.

**A workload that cannot exhibit the effect will report that there is no
effect.** Four candidate workloads were tried against read-ahead
granularity before one could see it, and each was rejected on its own
measurement rather than on argument: unbuffered random (amplification
1.000, Cc is not in the path), buffered random (1.000, read-ahead is
pattern-triggered and never arms), a demuxer model whose cursors advanced
by their own block size (1.002 at 99.8% sequential -- `seq` in disguise,
read-ahead working perfectly), and the same model with a large stride but
no burst (2.07x at 1% sequential, too scattered to arm anything). What
reproduces the captured trace is `demux`: several cursors, each reading a
short adjacent burst then skipping a stride, which is what a container's
interleaved tracks look like from one file object.

**Calibrating on one statistic is not validation.** The `demux` model above
was tuned until its amplification matched the trace and its sequential
share was close, and the match was treated as licence to sweep. It reads in
4 KB blocks; the player issues ~262 KB. Matching one number while missing
another by two orders of magnitude is the same class of error as matching
fetch latency and calling it what the user feels.

**Measure interleaved or not at all.** An ordered A-then-B comparison hands
any host/link drift to whichever setting ran second — the same 128 KB
setting measured 20.2 MB/s at 0.16% in one session and 12.6 MB/s at 1.8% an
hour later. Alternate configurations with a reboot between runs, and rotate
which arm goes first between rounds, or a warm-up bias reads as a real
effect.

**Compare shares, not counts, across runs of different length.** Runs with
different file sizes or durations produce different read totals, so an
absolute count of reads over a frame ranks the longest run worst.
`UserReadsOverFrameShare` exists for this — it is already a percentage, so
multiplying it again yields impossible values above 100% and, worse,
preserves the ordering while destroying the magnitude.

## Disk cache: current state

`src/DiskCache.c` (the file and its I/O) and `src/DiskCacheIndex.c` (which
slot holds which block). Off unless `DiskCacheMb` is set. It keeps 64 KB
blocks of file data that non-cached reads fetched, in one preallocated file
on a local volume, and serves later non-cached reads of the same blocks
from it instead of the network.

### Why this, and not more lookahead

Measured on the reference rig, 16 concurrent streams, 512 KB range GETs,
interleaved against a usermode HTTP client:

| | throughput |
| --- | --- |
| network path ceiling, cold or warm | ~30 MB/s |
| driver, cold | 27-30 MB/s (0.93-1.01x the usermode client) |
| driver, warm in the Windows cache | **4800-6800 MB/s** |
| local guest disk, write / read | **601 MB/s / 4.3 GB/s** |

Cold reads already sit at the link ceiling, so nothing on the fetch path can
add throughput: every delivered byte has to cross a ~30 MB/s wire. The only
way past it is to **not cross the wire**. RAM caching already demonstrates
the payoff and is bounded by RAM -- at four concurrent streams the working
set stopped fitting and a re-read fell from 6677 MB/s to 131 MB/s. Local
disk is ~20x the network on write, ~140x on read, with ~100x the capacity of
RAM.

### What it does

- **Fills.** `ReadComplete` offers each fetch to `BlorgDiskCacheAdmit`
  before completing the IRP, while its pages are still the read's. Each
  whole block (or the last block of the file) inside the fetch that the
  index admits is copied into nonpaged pool there, at `DISPATCH_LEVEL`, and
  written from a work item. Copies waiting for their write are capped at
  32 MB; past it, or when an allocation fails, the rest of the fetch is
  dropped rather than queued, and each block of it counted as dropped.
- **Reads.** The non-cached path in `BlorgVolumeRead` asks
  `BlorgDiskCacheRead` first. A page-aligned read of at most 64 blocks has
  its held blocks pinned and served by the driver's own non-cached IRPs to
  the cache file's device, one per run of consecutive slots, each into a
  partial MDL of the read's own buffer, completed by a completion routine.
  The blocks it lacks are fetched, one ranged GET per run, into the
  client's buffer like any fetch while the cache is live, admitted, and
  copied into the read's pages; past
  `DISK_CACHE_MAX_READ_FETCHES` (4) runs, or past what the fair share's
  fetch limit has room for, the closest are joined
  (`BlorgDiskCacheIndexPlanRead`). Serving only reads whose every block
  was held served almost nothing once a file outgrew the cache, because
  the clock leaves what it keeps scattered: simulated, a file 1.5x the
  cache re-read had 0% of reads served against 40% of blocks held. A read
  held whole is served before the fair share sees it, since it never
  reaches the link; one held only in part is admitted first, charged as a
  fetch of its whole length, and offered to the cache again if the fair
  share held it. Its first run is that admission; each further run is a
  request of its own and takes a slot of the fetch limit
  (`ReadFairReserve`), so with the limit nearly full its holes are joined
  into fewer runs rather than sent past it. Nothing waits on the calling
  thread, which may be a paging read with APCs disabled. A read with no
  block held is fetched as before. One whose cache file read fails, or
  whose fetched run is of another version than its held blocks, is
  fetched whole through `ReadRefetchWorker`, admitted first if it never
  was (a whole hit); one whose fetch fails fails, as a read the cache had
  no part in would.
- **Versions.** Blocks are keyed by two hashes of the path plus the size
  and last-write time the FCB names, read together under the paging
  resource that a refresh changes them under (`ReadSnapshotFile`); the
  same snapshot trims the read, and the cache refuses a read whose valid
  bytes run past the size its key names. A fill is kept under the version
  the response's entity tag names (`HttpParseFileVersion`; server-rs spells
  it `"<secs>.<nanos>-<size>"` in hex for resident and streamed files
  alike), whatever the read expected, so nothing has to carry the read's
  version to its completion. Once the change feed or a reopen refreshes the FCB
  to a new version, its old blocks stop matching and age out; there is no
  explicit invalidation. This holds once the volume is writable too, as
  long as a write changes the version the FCB names. A run a partly held
  read fetches is checked against the version its held blocks were pinned
  under, not the FCB's current one, and whether or not the cache is still
  taking fills, so a reopen that moves the FCB on mid-read cannot return
  one read made of two versions.
- **Admission and replacement.** A block is written on its second miss
  only, through a four-way ghost table of tags (a direct-mapped one lost
  about a fifth of a re-read file to blocks evicting each other's tag).
  Replacement is a CLOCK over the slots, with a per-slot pin count so a
  slot is never reused while a read or write is in flight on it. The hand
  looks at `DISK_CACHE_CLOCK_REACH` (256) slots at most per victim, then
  takes the first unpinned slot it passed: unbounded, the sweep after a
  pass that served every block walked the whole cache (262,144 slots at
  16 GB) under the index spin lock. A block is marked for the clock only
  when a read it was pinned for succeeds. CLOCK and second-miss admission
  cover what segmented LRU would: a scan read once never gets in, and a
  block served since the hand last passed survives a turn, unless every
  slot within the hand's reach is marked too.

### Why it is safe

- **The store is never trusted across loads.** The index lives only in
  memory and starts empty, so a block is served only after this load wrote
  it, and the file is opened without sharing, so nothing else can change
  it in between. That is why there is no per-block MAC yet: offline
  tampering cannot reach a reader. **A persistent index needs one**, keyed
  from the service's registry key.
- **The file and its directory are opened without following reparse
  points (`OBJ_DONT_REPARSE`) and refused unless SYSTEM or Administrators
  own them.** Any user can create a directory under ProgramData, so the
  configured path may already hold a link or a file with a DACL the user
  chose; following it would have this driver write as SYSTEM wherever the
  user pointed. Refused, not repaired. A new file or directory gets a
  protected DACL admitting only SYSTEM and Administrators.
- **A store on this volume is refused** (`FileObject->DeviceObject` is the
  disk device), so its I/O cannot come back into this driver.
- **Non-buffered, preallocated.** `FILE_NO_INTERMEDIATE_BUFFERING` keeps
  the store out of the Windows cache it stands behind and off the memory
  pressure a paging read may already be under. Slots are first handed out
  in file order, so early fills extend NTFS's valid data length in order
  rather than making it zero a gap ahead of each.
- **Deleting the store while mounted.** It is opened without
  `FILE_SHARE_DELETE`, so deleting or renaming it, or renaming or deleting
  its directory, fails with a sharing violation while the driver holds it.
  If its volume goes anyway (a pulled disk, a forced dismount), the first
  failed read or write turns the cache off for the rest of the load
  (`DiskCacheLost`); the read it failed is fetched instead, so a reader
  never sees the loss. It comes back, empty, at the next driver load.
- **A block is kept from bytes the driver owns.** While the cache is live a
  fetch of up to 4 MB lands in the client's own buffer and is copied into
  the IRP's pages (`ReadIssueFetch`, `ReadComplete`), and the cache copies
  from that buffer. The IRP's pages cannot be trusted afterwards: a mapped
  read's MDL holds Mm's one shared dummy page wherever the cluster spans a
  page already resident, so several slots alias one page, and a user
  buffer can be changed by its own application mid-read. Copying from the
  MDL served wrong bytes to mapped readers; the guest's `mapped` step is
  the regression check.
- **Teardown** clears `Live` and waits for the index's last pin before
  closing the file (`BlorgDriverUnload`). Every read and fill in flight pins
  a slot and the fill worker is held for the same way, so the pins are the
  count of work in flight and `Live` is decided under the same lock.

### Where it is tested

`DiskCacheIndexTest.cpp` covers the index on its own -- admission, pinning,
the split into fetches, the clock. `DiskCacheTest.cpp` covers this file
with a file system under it: `DiskCacheModel.c` answers the cache's own
read and write IRPs out of a buffer, so a test can hold a completion back,
fail the next one, or hand the store a different owner, and the real
`DiskCache.c` is compiled into `DispatchSandbox` rather than stubbed out.

Two things the model checks on every IRP the driver sends it, because a
real file system would refuse them in a way that reads as the store being
lost rather than as a bug: that a non-buffered write is sector aligned and
its MDL describes what it asks for, and that the completion routine keeps
the IRP (`STATUS_MORE_PROCESSING_REQUIRED`).

A read is only eligible for the cache when its buffer is page aligned and
its MDL starts on a page (`BlorgDiskCacheRead`), so a test handing it a
`std::vector`'s own pointer gets every read fetched -- which looks exactly
like a cache holding nothing. `DiskCacheTest.cpp` aligns its buffers for
this reason.

### Not done yet

- A persistent index, and the per-block MAC it needs.
- Using the FCB's sequential streak to prefer streamed blocks.
- Blocks for reads Cc serves from its own cache never reach the store;
  only non-cached reads (Cc's own paging reads included) fill it.

Counters: `PerfHarness stats` prints `DiskCacheHits` (served wholly),
`PartialHits` (served partly, the rest fetched), `HitBytes` (read from the
cache file by both), `ReadFailures` (the cache file's, not the server's),
`FirstMisses`, `Fills`, `FillFailures`, `Dropped` and
`Stale` (a fetched run of another version than the held blocks beside it).

Sources: [TinyLFU (ACM ToS)](https://dl.acm.org/doi/10.1145/3149371),
[size-aware admission for CDN memory caches (CMU)](http://reports-archive.adm.cs.cmu.edu/anon/2016/CMU-CS-16-120.pdf),
[CacheSack: admission optimization for Google datacenter caches (USENIX ATC 22)](https://www.usenix.org/system/files/atc22-yang-tzu-wei.pdf),
[FSCTL_MARK_HANDLE](https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/ntifs/ni-ntifs-fsctl_mark_handle),
[Defragmenting Files](https://learn.microsoft.com/en-us/windows/win32/fileio/defragmenting-files).

