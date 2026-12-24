//
// CBMC proof harness for the real Registry.c, run whole over any registry.
//
// Every query may fail, or succeed with any bytes, any type and any two
// lengths, whether or not they agree with each other or with the buffer.
// Whatever it says, nothing is read or written out of bounds, and each
// setting ends either at the default it had or at a value the driver accepts.
//
// The two longest strings and the service's key path are cut short, because
// CBMC runs out of memory copying whole ones. The driver only ever compares
// their limits.
//

#include "Driver.h"

#undef BLORGFS_REG_DISK_CACHE_PATH_MAX_CHARS
#undef BLORGFS_REG_HOST_MAX_CHARS
#define BLORGFS_REG_DISK_CACHE_PATH_MAX_CHARS 14
#define BLORGFS_REG_HOST_MAX_CHARS 10

//
// The one constant string Registry.c names, held in an array because CBMC
// gives a wide string literal no size.
//
static WCHAR ParametersName[] = L"\\Parameters";

#undef RTL_CONSTANT_STRING
#define RTL_CONSTANT_STRING(s) { sizeof(s) - sizeof(WCHAR), sizeof(s), ParametersName }

#undef RtlCopyMemory
#define RtlCopyMemory CopyBytes
static VOID CopyBytes(PVOID Destination, const VOID* Source, SIZE_T Length);

#include "Registry.c"
#include "Proof.h"

#define SERVICE_PATH_MAX_BYTES 8

struct GLOBAL global;

static ULONG QueriedBytes;
static ULONG Pins;

//
// A copy byte by byte, which CBMC follows between buffers of different types
// where it loses track of its own memcpy.
//
static VOID CopyBytes(PVOID Destination, const VOID* Source, SIZE_T Length)
{
    __CPROVER_assert(__CPROVER_r_ok(Source, Length), "what is copied is there");
    __CPROVER_assert(__CPROVER_w_ok(Destination, Length), "and there is room for it");

    for (SIZE_T i = 0; i < Length; ++i)
    {
        C_CAST(PUCHAR, Destination)[i] = C_CAST(const UCHAR*, Source)[i];
    }
}

PVOID ExAllocatePoolZero(POOL_TYPE Pool, SIZE_T Bytes, ULONG Tag)
{
    BOOLEAN refused;

    return refused ? NULL : calloc(1, Bytes);
}

VOID ExFreePool(PVOID Block)
{
    free(Block);
}

VOID RtlInitUnicodeString(PUNICODE_STRING Destination, PCWSTR Source)
{
}

NTSTATUS ZwClose(HANDLE Handle)
{
    return STATUS_SUCCESS;
}

//
// The key opens or it does not.
//
NTSTATUS ZwOpenKey(PHANDLE Handle, ACCESS_MASK Access, POBJECT_ATTRIBUTES Attributes)
{
    NTSTATUS status;

    __CPROVER_assert(__CPROVER_r_ok(Attributes->ObjectName->Buffer, Attributes->ObjectName->Length), "the key's path is whole");

    return status;
}

//
// The driver's buffer is uninitialised, which to CBMC is any bytes at all,
// so there is nothing to write into it.
//
NTSTATUS ZwQueryValueKey(HANDLE Handle, PUNICODE_STRING Name, KEY_VALUE_INFORMATION_CLASS Class, PVOID Buffer, ULONG Length, PULONG ResultLength)
{
    NTSTATUS status;
    ULONG resultLength;

    __CPROVER_assert(__CPROVER_w_ok(Buffer, Length), "the registry is given a buffer as long as it is told");

    *ResultLength = resultLength;
    QueriedBytes = C_CAST(PKEY_VALUE_PARTIAL_INFORMATION, Buffer)->DataLength;

    return status;
}

VOID BlorgTlsSetPin(const UCHAR Pin[TLS_HASH_LEN])
{
    Pins++;
    __CPROVER_assert(TLS_HASH_LEN == QueriedBytes, "only a whole pin is set");
    REACHED("a pin was set");
}

//
// An empty output string of any capacity. An output's default is empty or a
// constant, and nothing reads what is there.
//
static void AnyOutput(PUNICODE_STRING Output)
{
    USHORT capacity;
    __CPROVER_assume(capacity <= BLORGFS_REG_DISK_CACHE_PATH_MAX_CHARS * sizeof(WCHAR));

    Output->Length = 0;
    Output->MaximumLength = capacity;
    Output->Buffer = malloc(capacity);
    __CPROVER_assume(NULL != Output->Buffer);
}

//
// Length is what was copied, so it is zero unless a value was accepted.
//
static void CheckOutput(PUNICODE_STRING Output)
{
    __CPROVER_assert(Output->Length <= Output->MaximumLength, "a string fits its output");
    __CPROVER_assert(0 == Output->Length % sizeof(WCHAR), "it is whole characters");

    USHORT at;

    if (at < Output->Length / sizeof(WCHAR))
    {
        __CPROVER_assert(0 != Output->Buffer[at], "it holds no NUL");
        REACHED("a string was read");
    }
}

static BOOLEAN PowerOfTwoPages(ULONG Bytes)
{
    return Bytes >= PAGE_SIZE && 0 == (Bytes & (Bytes - 1));
}

void RegistryConfigHarness(void)
{
    UNICODE_STRING service;
    USHORT serviceBytes;
    __CPROVER_assume(serviceBytes <= SERVICE_PATH_MAX_BYTES);

    service.Length = serviceBytes;
    service.MaximumLength = serviceBytes;
    service.Buffer = malloc(serviceBytes);
    __CPROVER_assume(NULL != service.Buffer);

    UNICODE_STRING port;
    UNICODE_STRING host;
    UNICODE_STRING diskCachePath;
    AnyOutput(&port);
    AnyOutput(&host);
    AnyOutput(&diskCachePath);

    global.ReadFairFetches = READ_FAIR_FETCHES;
    global.ReadFairBudget = 1;
    global.ReadAheadGranularity = 1;
    global.ReadAheadMaxGranularity = 1;

    BlorgReadRegistryConfig(&service, &port, &host, &diskCachePath);

    CheckOutput(&port);
    CheckOutput(&host);
    CheckOutput(&diskCachePath);

    if (0 != port.Length)
    {
        ULONG value = 0;

        __CPROVER_assert(port.Length <= 5 * sizeof(WCHAR), "a port is at most five characters");

        for (USHORT i = 0; i < port.Length / sizeof(WCHAR); ++i)
        {
            __CPROVER_assert(port.Buffer[i] >= L'0' && port.Buffer[i] <= L'9', "all of them digits");
            value = (value * 10) + (port.Buffer[i] - L'0');
        }

        __CPROVER_assert(1 <= value && value <= 65535, "and it is one a server can have");
        REACHED("a port was read");
    }

    __CPROVER_assert(1 <= global.ReadFairFetches && global.ReadFairFetches <= READ_FAIR_MAX_FETCHES,
        "the fetch limit is one the driver can keep");
    __CPROVER_assert(1 == global.ReadFairBudget || 0 == global.ReadFairBudget % 1024, "the budget did not overflow");
    __CPROVER_assert(1 == global.ReadAheadGranularity || 0 == global.ReadAheadGranularity || PowerOfTwoPages(global.ReadAheadGranularity),
        "the granularity is one Cc takes, or none");
    __CPROVER_assert(1 == global.ReadAheadMaxGranularity || PowerOfTwoPages(global.ReadAheadMaxGranularity),
        "the largest granularity is one Cc takes");
    __CPROVER_assert(Pins <= 1, "one pin at most is set");

    if (1 != global.ReadAheadGranularity && 0 != global.ReadAheadGranularity)
    {
        REACHED("a granularity was read");
    }
}
