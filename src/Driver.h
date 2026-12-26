#pragma once

//
// The one place the kernel is substituted.
//
// The usermode kernel sandbox (tests\sandbox\SandboxPrelude.h) supplies an
// executable model of these four headers -- NT types, IRQL, pool,
// locks, DPCs, timers, MDLs, IRPs, FsRtl and WSK. Everything below
// this point is the driver's own code and is compiled identically in
// both builds, which is the point: there is exactly one definition of
// FCB, of DIRECTORY_INFO, of READ_AHEAD_GRANULARITY, of the padding
// assertions. A sandbox that re-declared any of them would drift from
// the driver silently, and a test that passes against a drifted copy
// is worse than no test.
//
#ifdef BLORGFS_SANDBOX_BUILD
//
// Unqualified: this header lives in src/ and the prelude in tests/sandbox/,
// so a path relative to this file would have to reach across the tree. The
// sandbox projects put their own directory on the include path instead,
// which keeps the driver from naming a test directory.
//
#include "SandboxPrelude.h"
#else
#include <ntifs.h>
#include <ntstrsafe.h>
#include <wdmsec.h>
#include <wsk.h>
#include <usermode_accessors.h>
#endif

#include <limits.h>
#define C_CAST(T, expr) ((T)(expr))

#define BLORGFS_REG_TAG 'GRBT'

//
// An unnamed member of named struct type is an MSVC extension to C that
// C++ does not have, so nodes embed COMMON_CONTEXT one way when this
// header is read as C and derive from it when read as C++. Both are the
// same layout: single non-virtual base, standard layout.
//
#ifdef __cplusplus
#define BLORGFS_COMMON_CONTEXT_BASE : COMMON_CONTEXT
#define BLORGFS_COMMON_CONTEXT_MEMBER
#else
#define BLORGFS_COMMON_CONTEXT_BASE
#define BLORGFS_COMMON_CONTEXT_MEMBER COMMON_CONTEXT DUMMYSTRUCTNAME;
#endif

#define CACHE_LINE_SIZE 64

//
// BLORGFS_KERNEL_BUILD (set in BlorgFS.vcxproj) tells Tls.h that
// ntifs.h/wsk.h are already visible, so it skips the <windows.h> it
// needs in the usermode TlsTest/TlsHandshakeTest/TlsFuzzTest harnesses
// instead. Included early, ahead of Socket.h (which embeds
// TLS_CONNECTION_STATE in KSOCKET).
//
#include "Tls.h"

//
// Where Cc's read-ahead granularity starts for a cached file. It is a
// starting value, not the answer: ReadAdaptGranularity (Read.c) moves it
// per file object from what the reader turns out to be doing.
//
// 32 pages, 128 KB. The history is worth keeping because the value moved
// twice and the reasoning moved three times.
//
// It was 512 KB, chosen on eight concurrent streams with a Release driver
// and Driver Verifier off, each run bracketed by a usermode HTTP client so
// network drift could not be mistaken for a result:
//
//   granularity   ratio to usermode   avg paging read   p99
//     256 KB           0.96               254 KB        165 ms
//     512 KB           1.06               390 KB        208 ms
//       1 MB           1.07               546 KB        365 ms
//
// An earlier version of that table came from a Debug build under full
// Driver Verifier, where Cc clustered very differently (204-281 KB against
// 390-546 KB here). The instrumentation was not a constant tax, it changed
// the I/O shape. The answer survived re-measurement; the reasoning did not.
//
// The answer did not survive the next one. Every column above is
// throughput, and the latency beside it is a p99 over chunk fetches rather
// than over anything an application waited for. Measured on what an
// application waits -- reads longer than a 24 fps frame interval, which is
// what a viewer can see:
//
//                   sequential MB/s   fetch mean   reads over a frame
//     512 KB             22.44          58.7 ms          3.40%
//     128 KB             19.03          19.8 ms          0.345%
//
// A read stalls for as long as the fetch it is blocked on, and fetch
// latency tracks fetch size. 58.7 ms misses a 41.67 ms frame routinely;
// 19.8 ms almost never does.
//
// That was once thought to invert under load -- at eight streams a 128 KB
// fetch measured 28.9% over a frame against 512 KB's 13.7% -- and the policy
// grew the granule whenever the transport was busy because of it. Those
// numbers came from readers going flat out. Measured against consumers with
// deadlines the ordering reverses, and the rule is gone (Read.c). So this
// value is where a file starts; the policy shrinks it on measured waste and
// grows it, up to ReadAheadMaxGranularity, only for a sequential reader that
// never idles on a quiet transport -- a file copy, which has no frame to miss.
//
// Splitting one fetch into concurrent smaller requests was built to get
// both at once and measured worse at every factor: mean fetch latency rose
// from 46.1 ms to 51.2 ms at four slices, 50-57 ms at two. Connection
// churn is excluded (100% pool reuse, no fresh connects, retries or
// timeouts), and 51.2 ms over four slices is about 12.8 ms each, which is
// serial. Two processors cannot run four simultaneous WSK receives and
// HTTP parses at once. Removed; see README for why it will look attractive
// again.
//
#define READ_AHEAD_GRANULARITY (PAGE_SIZE * 32)

//
// Largest granule the adaptive policy may grow to, overridable through
// ReadAheadMaxGranularityKb. Only a greedy reader on a quiet transport
// grows, so this bounds a file copy and nothing with a deadline.
//
// Swept against a link whose ceiling measures 28.45 MB/s, one boot and one
// cold file per arm:
//
//   512 KB   23.05 MB/s   2 grows
//   1 MB     27.34        3
//   2 MB     28.38        4
//   4 MB     27.91        5
//
// 4 MB buys nothing, so growth stops at 2 MB. It was written up as
// reaching 99.8% of the link and that was wrong: the two figures came
// from different sessions, and the path is WiFi. Alternating the driver
// against a usermode client within one session puts it at 0.79-0.83 of
// what that client gets, so about 20% is still on the table (README).
// gain reproduces even where the host's drift moves the absolute figure.
//
// The sparse demux and random patterns fetched identical byte counts
// at every one of those caps with zero grows, which is the check that this
// bounds only the reader it is meant to: they never satisfy the streak
// condition, so the ceiling is unreachable for them however high it is set.
//
#define READ_AHEAD_MAX_GRANULARITY (PAGE_SIZE * 512)

//
// Bytes of fetches the link may have in flight before read-ahead waits its
// turn (Read.c, ReadFair), overridable through ReadFairBudgetKb; zero
// issues everything at once, as before the budget existed.
//
// Past the bottleneck's own small queue, bytes in flight only add latency:
// a fetch's first byte waits behind every byte admitted before it, and a
// player's throughput is its fetch size over that wait. So the budget is
// the longest queue a player beside copies should ever sit behind, here
// about 70 ms of the reference link, while still letting a lone copy keep
// its next granule-sized fetch in flight behind the current one.
//
#define READ_FAIR_BUDGET (PAGE_SIZE * 512)

//
// Fetches that may be in flight at once before any more, demand included,
// wait for one to settle (Read.c, ReadFair). The prewarmed connections
// (BLORGFS_SOCKET_PREWARM_COUNT) carry that many without a connect, and
// even 4 KB fetches that many deep keep the reference link full.
//
#define READ_FAIR_MAX_FETCHES 32

//
// Entries a directory query's fetch asks for beneath the directory as well
// (get_dir_info?subtree=, DirCtrl.c), overridable through SubtreeEntries;
// zero fetches the one listing, as before. A walk of the tree then finds
// what fit already cached instead of paying a round trip per directory.
//
// An entry is about 60 bytes on the wire and under 100 decoded, so the
// default answer is at most ~120 KB, a few milliseconds of the reference
// link on top of the round trip it replaces many of, and ~200 KB of paged
// pool, well inside the listing cache's budget.
//
#define SUBTREE_ENTRIES 2048u

#include "Structs.h"
#include "DiskCache.h"
#include "Util.h"
#include "Client.h"
#include "ChangeFeed.h"
#include "Statistics.h"
#include "CacheManager.h"
#include "FspWorkQueue.h"

#define BLORGFS_FSDO_STRING  L"\\BlorgFS"
#define BLORGFS_FSDO_DEVICE_SDDL_STRING L"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GR;;;WD)"

#define BLORGFS_VDO_STRING  L"\\Device\\BlorgVolume"

#define BLORGFS_VDO_DEVICE_SDDL_STRING L"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GRGX;;;WD)"

#define BLORGFS_DDO_STRING  L"\\Device\\BlorgDrive"

#define BLORGFS_DDO_DEVICE_SDDL_STRING L"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GRGX;;;WD)"
#define BLORGFS_DOS_DRIVELETTER_FORMAT_STRING L"\\DosDevices\\%C:"

#define BLORGFS_REG_HOST_MAX_CHARS 128 // 127-char hostname + NUL, with headroom
#define BLORGFS_REG_DISK_CACHE_PATH_MAX_CHARS 260 // NT path of the disk cache file + NUL
#define BLORGFS_REMOTE_HOST_ANSI_MAX_BYTES (BLORGFS_REG_HOST_MAX_CHARS + 8) // host plus ":65535" + NUL -- bounds global.RemoteHostAnsi (Client.c)

//
// Sector and cluster size the volume reports: the sector of the synthetic
// disk geometry (IOCTL_DISK_GET_DRIVE_GEOMETRY in DevIoCtrl.c) and a page
// per cluster in the size queries (VolumeInfo.c). The backend has no
// allocation unit, but GetDiskFreeSpace callers divide by the product.
//
#define BLORGFS_DISK_BYTES_PER_SECTOR 512ULL
#define BLORGFS_SECTORS_PER_ALLOCATION_UNIT (PAGE_SIZE / BLORGFS_DISK_BYTES_PER_SECTOR)

#ifdef DBG

//
// Runtime log level. The per-IRP trace output below is enormous (one block
// per create/query/read pass) and is itself a synchronous DbgPrint cost, so
// it is gated on this level and silent by default. Raise it live from the
// debugger to enable:
//
//     ed blorgfs!global.LogLevel 1
//

#define BLORGFS_PRINT(...)                                                     \
do                                                                             \
{                                                                              \
    if (global.LogLevel >= 1)                                                 \
    {                                                                          \
        DbgPrintEx(DPFLTR_DEFAULT_ID, DPFLTR_INFO_LEVEL, "BLORGFS: " __VA_ARGS__); \
    }                                                                          \
} while(0)

#define BLORGFS_LOG(...)                                                       \
do                                                                             \
{                                                                              \
    DbgPrintEx(DPFLTR_DEFAULT_ID, DPFLTR_INFO_LEVEL, "BLORGFS: " __VA_ARGS__); \
} while(0)

#else

#define BLORGFS_PRINT(...)
#define BLORGFS_LOG(...)

#endif

_Dispatch_type_(IRP_MJ_CREATE)                   DRIVER_DISPATCH BlorgCreate;

// Counts a volume create in SuccessfulCreates or FailedCreates by the
// status it is completed with, wherever that happens (Create.c).
VOID BlorgCountCreate(NTSTATUS Status);

_Dispatch_type_(IRP_MJ_CLOSE)                    DRIVER_DISPATCH BlorgClose;
_Dispatch_type_(IRP_MJ_READ)                     DRIVER_DISPATCH BlorgRead;

//
// FastIoRead, wrapping FsRtlCopyRead so the read a caller actually waited
// on can be timed.
//
// Nearly every application read of a cached file arrives here and never
// becomes an IRP at all -- measured, a 780-read playback produced one
// IRP_MJ_READ, the first, taken before the cache map existed. Timing only
// the IRP path therefore measures almost nothing an application does.
//
// Spelled out rather than declared as FAST_IO_READ: the usermode sandbox
// compiles this header against NtShim.h, which has no such typedef.
BOOLEAN BlorgFastIoRead(
    PFILE_OBJECT FileObject,
    PLARGE_INTEGER FileOffset,
    ULONG Length,
    BOOLEAN Wait,
    ULONG LockKey,
    PVOID Buffer,
    PIO_STATUS_BLOCK IoStatus,
    PDEVICE_OBJECT DeviceObject);

// Initializes the read path's fair-share state (Read.c). DriverEntry,
// before any read can arrive.
VOID BlorgReadInit(VOID);

// Fetches admitted to the link and not yet settled (Read.c, ReadFair).
// <= DISPATCH_LEVEL.
ULONG BlorgReadFetchesInFlight(VOID);

_Dispatch_type_(IRP_MJ_WRITE)                    DRIVER_DISPATCH BlorgWrite;
_Dispatch_type_(IRP_MJ_QUERY_INFORMATION)        DRIVER_DISPATCH BlorgQueryInformation;
_Dispatch_type_(IRP_MJ_SET_INFORMATION)          DRIVER_DISPATCH BlorgSetInformation;
_Dispatch_type_(IRP_MJ_QUERY_EA)                 DRIVER_DISPATCH BlorgQueryEa;
_Dispatch_type_(IRP_MJ_SET_EA)                   DRIVER_DISPATCH BlorgSetEa;
_Dispatch_type_(IRP_MJ_FLUSH_BUFFERS)            DRIVER_DISPATCH BlorgFlushBuffers;
_Dispatch_type_(IRP_MJ_QUERY_VOLUME_INFORMATION) DRIVER_DISPATCH BlorgQueryVolumeInformation;
_Dispatch_type_(IRP_MJ_SET_VOLUME_INFORMATION)   DRIVER_DISPATCH BlorgSetVolumeInformation;
_Dispatch_type_(IRP_MJ_DIRECTORY_CONTROL)        DRIVER_DISPATCH BlorgDirectoryControl;
_Dispatch_type_(IRP_MJ_FILE_SYSTEM_CONTROL)      DRIVER_DISPATCH BlorgFileSystemControl;
_Dispatch_type_(IRP_MJ_DEVICE_CONTROL)           DRIVER_DISPATCH BlorgDeviceControl;

_Dispatch_type_(IRP_MJ_SHUTDOWN)                 DRIVER_DISPATCH BlorgShutdown;
_Dispatch_type_(IRP_MJ_LOCK_CONTROL)             DRIVER_DISPATCH BlorgLockControl;
_Dispatch_type_(IRP_MJ_CLEANUP)                  DRIVER_DISPATCH BlorgCleanup;

_Dispatch_type_(IRP_MJ_QUERY_SECURITY)           DRIVER_DISPATCH BlorgQuerySecurity;
_Dispatch_type_(IRP_MJ_SET_SECURITY)             DRIVER_DISPATCH BlorgSetSecurity;

NTSTATUS BlorgInitializeSecurityDescriptor(VOID);
VOID BlorgFreeSecurityDescriptor(VOID);

NTSTATUS BlorgCreateVolumeDeviceObject(PDRIVER_OBJECT DriverObject, PDEVICE_OBJECT* VolumeDeviceObject);

// Driver-wide global state, one instance for the whole driver load.
extern struct GLOBAL
{
    PDRIVER_OBJECT DriverObject;               // this driver's DRIVER_OBJECT
    PDEVICE_OBJECT FileSystemDeviceObject;     // the FSD (control) device object
    PDEVICE_OBJECT DiskDeviceObject;           // the disk device object backing the B: symlink

    //
    //  The mounted volume device object, or NULL before FsCtrlMountVolume
    //  has run. Held here rather than in an FSDO device extension because
    //  these three pointers are jointly what identifies an incoming
    //  DEVICE_OBJECT (BlorgDeviceKind, Structs.h) -- keeping one of them
    //  behind a dereference of the very thing being identified would defeat
    //  that. BlorgFS mounts exactly one volume, which is what makes a
    //  single pointer sufficient.
    //
    PDEVICE_OBJECT VolumeDeviceObject;
    PADDRINFOEXW   RemoteAddressInfo;          // resolved backend address/port for the HTTP client
    PSTR RemoteHostAnsi; // ANSI "host[:port]" authority for outgoing Host headers

    //
    //  ANSI hostname (no port) for the ClientHello SNI extension, built in
    //  DriverEntry alongside RemoteHostAnsi. NULL when TLS is disabled at
    //  load, when the configured host is an IPv4/IPv6 literal (RFC 6066
    //  forbids literals in SNI -- see DriverHostStringIsIpLiteral,
    //  Driver.c), or on allocation failure; BlorgTlsStartHandshakeAsync
    //  omits the extension in all three cases. NUL-terminated (pool-zero
    //  allocated), bounded by BLORGFS_REMOTE_HOST_ANSI_MAX_BYTES like
    //  RemoteHostAnsi.
    //
    PSTR RemoteHostSniAnsi;

    CACHE_MANAGER_CALLBACKS CacheManagerCallbacks; // Cc lazy-write/read-ahead callback table
    PVOID LazyWriteThread;                     // thread pointer Cc supplies to lazy-write callbacks

    //
    // Cc read-ahead granularity actually in force, in bytes. Defaults to
    // READ_AHEAD_GRANULARITY and is overridden by the
    // ReadAheadGranularityKb registry value; zero means leave Cc's own
    // default alone and never call CcSetReadAheadGranularity.
    //
    ULONG ReadAheadGranularity;

    //
    // Whether the adaptive policy may grow the granule for a consumer that
    // never idles, as well as for a loaded transport.
    //
    // A file copy and a lone player are identical in every other signal the
    // policy has -- both sequential, both amplification 1.0, both alone on
    // the transport -- and they want opposite granules, so without this the
    // policy assumes player and the copy pays 27.4 MB/s down to 19.5.
    //
    // Consulted only while the transport is quiet -- see
    // READ_AHEAD_ADAPT_QUIET_DEPTH. Once it is busy the loaded rule has sole
    // authority, because a stream starving at the link ceiling stops idling
    // and would read as greedy exactly when a larger granule would hurt it.
    //
    // On by default, and still switchable at runtime through the
    // ReadAheadSlackGrowth registry value, because the only comparison shape
    // that has held up on this host is alternating the two with a guest
    // reboot between each. Measured that way with the arm order alternating
    // as well: a greedy sequential reader goes 19.04 to 22.52 MB/s with the
    // arms not overlapping, while paced playback misses no deadline in
    // either arm and never grows at all.
    //
    BOOLEAN ReadAheadSlackGrowth;

    //
    // Whether the granule adapts at all. Cleared through the
    // ReadAheadAdapt registry value, which pins it at whatever
    // ReadAheadGranularity holds.
    //
    // This exists to make one question answerable. The policy's loaded rule
    // grows the granule when the transport is busy, and the case for it was
    // made on readers going flat out; the paced multi-stream runs hint that
    // more growth goes with more missed deadlines. Adaptation is a feedback
    // loop, so that cannot be separated while the granule is free to move --
    // a starving run grows, and a grown run may starve. Pinning it turns the
    // correlation into an experiment.
    //
    BOOLEAN ReadAheadAdapt;

    //
    // Whether to follow the server's change feed at all (ChangeFeed.c),
    // from the ChangeFeed registry value; on by default. Off, the metadata
    // caches expire on their short TTL as they did before the feed, which
    // is the comparison arm for measuring it.
    //
    BOOLEAN ChangeFeed;

    //
    //  Master switch for the TLS client (Tls.c/TlsHandshake.c). Defaults to
    //  FALSE, so HttpOnSocket only attempts a TLS handshake on a fresh
    //  connection when this is TRUE.
    //
    //  Settable two ways, which interact --
    //
    //    * Registry, read once at DriverEntry (BlorgReadRegistryConfig
    //      in Registry.c): HKLM\<service key>\Parameters\TlsEnabled
    //      (REG_DWORD). This also picks the default remote port (443 if
    //      TRUE, 8080 if FALSE, unless Parameters\RemotePort explicitly
    //      overrides it) -- the port is resolved once, at load time, via
    //      BlorgGetHttpAddrInfo.
    //
    //    * The debugger, live, no rebuild or reload needed:
    //
    //          eb blorgfs!global.TlsEnabled 1
    //
    //      but this does NOT re-resolve global.RemoteAddressInfo -- that
    //      already happened at DriverEntry with whichever port the
    //      registry (or its default) picked at the time. A live toggle
    //      only reaches a working target if the registry already pointed
    //      the port at a TLS-speaking listener before this driver
    //      instance loaded. Toggling this against a port still speaking
    //      plaintext fails every connection cleanly (a plaintext server
    //      can't parse a ClientHello), but does nothing useful.
    //
    //  A handshake also needs Parameters\TlsPin (REG_BINARY, 32 bytes --
    //  see BlorgTlsSetPin/BlorgTlsCheckPin in TlsHandshake.c) or the runtime
    //  IOCTL_BLORGFS_SET_TLS_PIN (DevIoCtrl.c) configured, or every
    //  handshake fails closed at the Certificate message regardless of
    //  this flag.
    //
    //  volatile: read from HttpOnSocket at <= DISPATCH_LEVEL and writable
    //  live from the debugger at any time from any core -- documents the
    //  intentional cross-IRQL, asynchronously-toggled read and stops the
    //  compiler from caching the value across that branch.
    //
    volatile BOOLEAN TlsEnabled;  // TRUE to attempt TLS on new connections

    //
    // Largest granule the policy may grow to, in bytes, from the
    // ReadAheadMaxGranularityKb registry value.
    //
    // Only a greedy reader on a quiet transport ever grows, so this bounds
    // a file copy and nothing with a deadline. It is configurable because
    // where a sequential reader stops gaining is a property of the link,
    // not of this driver.
    //
    ULONG ReadAheadMaxGranularity;

    //
    // Bytes of fetches in flight past which read-ahead is held and admitted
    // in fair order (Read.c, ReadFair), from the ReadFairBudgetKb registry
    // value; zero never holds. Defaults to READ_FAIR_BUDGET.
    //
    ULONG ReadFairBudget;

    //
    //  A single self-relative security descriptor handed out (in the
    //  requested portions) for every IRP_MJ_QUERY_SECURITY. BlorgFS does not
    //  store per-file security -- the volume is a read-only public share --
    //  so one permissive descriptor serves all nodes. Built once in
    //  DriverEntry, freed in BlorgDriverUnload.
    //
    PSECURITY_DESCRIPTOR FileSecurityDescriptor;

    //
    // Nonzero while the change feed is live: every change the server sees
    // is being reported and invalidated, so PathCache.c trusts an entry for
    // its long lifetime instead of the short TTL. Written only through
    // BlorgPathCacheFollowFeed, which orders it against the flush that
    // going live needs; read with acquire semantics. A LONG for
    // ReadAcquire/WriteRelease.
    //
    LONG ChangeFeedLive;

    //
    // Entries a directory query's fetch asks for beneath the directory, from
    // the SubtreeEntries registry value; zero asks for none. Defaults to
    // SUBTREE_ENTRIES.
    //
    ULONG SubtreeEntries;

    //
    // Size of the disk cache in megabytes, from the DiskCacheMb registry
    // value; zero, the default, leaves it off. Where its file lives comes
    // from DiskCachePath, read alongside it (DISK_CACHE_DEFAULT_PATH).
    //
    ULONG DiskCacheMb;

#ifdef DBG
    ULONG LogLevel;  // BLORGFS_PRINT verbosity; see macro above
#endif
} global;

//
// Which of this driver's three device objects a DEVICE_OBJECT is, decided
// by pointer identity against the three global pointers (Driver.h).
//
// There is no type tag in the extension to read, and deliberately so. The
// driver creates every one of these devices and already holds their
// addresses, so a tag stored in their own extensions only ever restated
// what the pointer already said -- while requiring a dereference of the
// object being identified. That is unsafe for the one DEVICE_OBJECT that
// arrives from outside: IRP_MN_MOUNT_VOLUME's
// Parameters.MountVolume.DeviceObject is another driver's storage device,
// offered to every registered file system as volumes arrive, and its
// extension may be absent entirely or shorter than the tag. Comparing
// pointers dereferences nothing, cannot be imitated by a value in foreign
// memory, and answers BlorgDeviceUnknown for anything not ours -- which
// every dispatch switch already handles by declining the request.
//
// Ordered volume-first: it takes every create, read, and directory query,
// while the other two see only mount and control traffic.
//
// This works because there is exactly one device object of each kind. The
// single volume is already assumed by FsCtrlMountVolume, which stores one
// pointer; a driver mounting several would need the tag back.
//
typedef enum _BLORGFS_DEVICE_KIND
{
    BlorgDeviceUnknown = 0,
    BlorgDeviceVolume,
    BlorgDeviceDisk,
    BlorgDeviceFileSystem
} BLORGFS_DEVICE_KIND;

inline BLORGFS_DEVICE_KIND BlorgDeviceKind(const DEVICE_OBJECT* DeviceObject)
{
    if (!DeviceObject)
    {
        return BlorgDeviceUnknown;
    }

    if (DeviceObject == global.VolumeDeviceObject)
    {
        return BlorgDeviceVolume;
    }

    if (DeviceObject == global.DiskDeviceObject)
    {
        return BlorgDeviceDisk;
    }

    if (DeviceObject == global.FileSystemDeviceObject)
    {
        return BlorgDeviceFileSystem;
    }

    return BlorgDeviceUnknown;
}
