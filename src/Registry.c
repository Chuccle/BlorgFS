#include "Driver.h"
#include "Registry.h"
#include "Socket.h"
#include "TlsHandshake.h"

static NTSTATUS RegistryReadValue(
    HANDLE ParametersKey,
    PCWSTR ValueName,
    ULONG ExpectedType,
    PVOID Buffer,
    ULONG BufferSize,
    PULONG ActualSize)
{
    UNICODE_STRING valueName;
    RtlInitUnicodeString(&valueName, ValueName);

    union
    {
        KEY_VALUE_PARTIAL_INFORMATION Alignment;
        UCHAR Bytes[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + BLORGFS_REG_DISK_CACHE_PATH_MAX_CHARS * sizeof(WCHAR)];
    } infoBuffer;
    ULONG resultLength = 0;

    NTSTATUS status = ZwQueryValueKey(
        ParametersKey,
        &valueName,
        KeyValuePartialInformation,
        infoBuffer.Bytes,
        sizeof(infoBuffer),
        &resultLength);

    if (!NT_SUCCESS(status))
    {
        return status;
    }

    PKEY_VALUE_PARTIAL_INFORMATION info = C_CAST(PKEY_VALUE_PARTIAL_INFORMATION, infoBuffer.Bytes);

    const ULONG headerSize = FIELD_OFFSET(KEY_VALUE_PARTIAL_INFORMATION, Data);

    if (resultLength < headerSize || resultLength > sizeof(infoBuffer))
    {
        return STATUS_INFO_LENGTH_MISMATCH;
    }

    if (info->Type != ExpectedType || info->DataLength > BufferSize ||
        info->DataLength > resultLength - headerSize ||
        (REG_DWORD == ExpectedType && sizeof(ULONG) != info->DataLength))
    {
        return STATUS_OBJECT_TYPE_MISMATCH;
    }

    RtlCopyMemory(Buffer, info->Data, info->DataLength);
    *ActualSize = info->DataLength;

    return STATUS_SUCCESS;
}

static BOOLEAN RegistryValidPortString(const WCHAR* Port, USHORT PortChars)
{
    if (0 == PortChars || PortChars > 5)
    {
        return FALSE;
    }

    ULONG value = 0;

    for (USHORT i = 0; i < PortChars; ++i)
    {
        if (Port[i] < L'0' || Port[i] > L'9')
        {
            return FALSE;
        }

        value = (value * 10) + (Port[i] - L'0');
    }

    return (value >= 1) && (value <= 65535);
}

static USHORT RegistryStringChars(const WCHAR* Value, ULONG Bytes)
{
    if (Bytes < sizeof(WCHAR) || Bytes % sizeof(WCHAR))
    {
        return 0;
    }

    USHORT chars = C_CAST(USHORT, Bytes / sizeof(WCHAR));

    if (!Value[chars - 1])
    {
        --chars;
    }

    for (USHORT i = 0; i < chars; ++i)
    {
        if (!Value[i])
        {
            return 0;
        }
    }

    return chars;
}

static VOID RegistryCopyString(PUNICODE_STRING Output, const WCHAR* Value, USHORT Chars)
{
    const USHORT bytes = Chars * sizeof(WCHAR);

    if (0 == Chars || bytes > Output->MaximumLength)
    {
        return;
    }

    RtlCopyMemory(Output->Buffer, Value, bytes);
    Output->Length = bytes;
}

static VOID RegistryReadUlong(HANDLE Key, PCWSTR Name, PULONG Value)
{
    ULONG value;
    ULONG actualSize;

    if (NT_SUCCESS(RegistryReadValue(Key, Name, REG_DWORD, &value, sizeof(value), &actualSize)))
    {
        *Value = value;
    }
}

static VOID RegistryReadSwitch(HANDLE Key, PCWSTR Name, volatile BOOLEAN* Value)
{
    ULONG value = *Value;

    RegistryReadUlong(Key, Name, &value);
    *Value = (0 != value);
}

static BOOLEAN RegistryReadKilobytes(HANDLE Key, PCWSTR Name, PULONG Bytes)
{
    ULONG kilobytes = MAXULONG;

    RegistryReadUlong(Key, Name, &kilobytes);

    if (kilobytes > MAXULONG / 1024)
    {
        return FALSE;
    }

    *Bytes = kilobytes * 1024;

    return TRUE;
}

static BOOLEAN RegistryValidGranularity(ULONG Granularity)
{
    return Granularity >= PAGE_SIZE && 0 == (Granularity & (Granularity - 1));
}

VOID BlorgReadRegistryConfig(PUNICODE_STRING ServiceRegistryPath, PUNICODE_STRING PortOut, PUNICODE_STRING HostOut, PUNICODE_STRING DiskCachePathOut)
{
    UNICODE_STRING parametersSuffix = RTL_CONSTANT_STRING(L"\\Parameters");

    UNICODE_STRING parametersPath;
    parametersPath.Length = 0;
    if (ServiceRegistryPath->Length > MAXUSHORT - parametersSuffix.Length - sizeof(WCHAR))
    {
        return;
    }

    parametersPath.MaximumLength = ServiceRegistryPath->Length + parametersSuffix.Length + sizeof(WCHAR);
    parametersPath.Buffer = ExAllocatePoolZero(NonPagedPoolNx, parametersPath.MaximumLength, BLORGFS_REG_TAG);

    if (!parametersPath.Buffer)
    {
        return;
    }

    RtlCopyMemory(parametersPath.Buffer, ServiceRegistryPath->Buffer, ServiceRegistryPath->Length);
    RtlCopyMemory(C_CAST(PUCHAR, parametersPath.Buffer) + ServiceRegistryPath->Length,
        parametersSuffix.Buffer, parametersSuffix.Length);
    parametersPath.Length = ServiceRegistryPath->Length + parametersSuffix.Length;

    OBJECT_ATTRIBUTES objectAttributes;
    InitializeObjectAttributes(&objectAttributes, &parametersPath, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);

    HANDLE parametersKey;
    NTSTATUS status = ZwOpenKey(&parametersKey, KEY_READ, &objectAttributes);

    ExFreePool(parametersPath.Buffer);

    if (!NT_SUCCESS(status))
    {
        return;
    }

    RegistryReadSwitch(parametersKey, L"TlsEnabled", &global.TlsEnabled);
    RegistryReadSwitch(parametersKey, L"ChangeFeed", &global.ChangeFeed);
    RegistryReadSwitch(parametersKey, L"ReadAheadAdapt", &global.ReadAheadAdapt);
    RegistryReadSwitch(parametersKey, L"ReadAheadSlackGrowth", &global.ReadAheadSlackGrowth);

    RegistryReadUlong(parametersKey, L"SubtreeEntries", &global.SubtreeEntries);
    RegistryReadUlong(parametersKey, L"DiskCacheMb", &global.DiskCacheMb);

    RegistryReadKilobytes(parametersKey, L"ReadFairBudgetKb", &global.ReadFairBudget);

    ULONG fetches = 0;
    RegistryReadUlong(parametersKey, L"ReadFairFetches", &fetches);

    if (0 != fetches && READ_FAIR_MAX_FETCHES >= fetches)
    {
        global.ReadFairFetches = fetches;
    }

    ULONG granularity;

    if (RegistryReadKilobytes(parametersKey, L"ReadAheadGranularityKb", &granularity) &&
        (0 == granularity || RegistryValidGranularity(granularity)))
    {
        global.ReadAheadGranularity = granularity;
    }

    if (RegistryReadKilobytes(parametersKey, L"ReadAheadMaxGranularityKb", &granularity) &&
        RegistryValidGranularity(granularity))
    {
        global.ReadAheadMaxGranularity = granularity;
    }

    ULONG actualSize;
    WCHAR diskCachePathValue[BLORGFS_REG_DISK_CACHE_PATH_MAX_CHARS];

    if (NT_SUCCESS(RegistryReadValue(parametersKey, L"DiskCachePath", REG_SZ, diskCachePathValue, sizeof(diskCachePathValue), &actualSize)))
    {
        RegistryCopyString(DiskCachePathOut, diskCachePathValue, RegistryStringChars(diskCachePathValue, actualSize));
    }

    UCHAR pinValue[TLS_HASH_LEN];

    if (NT_SUCCESS(RegistryReadValue(parametersKey, L"TlsPin", REG_BINARY, pinValue, sizeof(pinValue), &actualSize))
        && TLS_HASH_LEN == actualSize)
    {
        BlorgTlsSetPin(pinValue);
    }

    WCHAR portValue[BLORGFS_REG_PORT_MAX_CHARS];

    if (NT_SUCCESS(RegistryReadValue(parametersKey, L"RemotePort", REG_SZ, portValue, sizeof(portValue), &actualSize)))
    {
        USHORT portChars = RegistryStringChars(portValue, actualSize);

        if (RegistryValidPortString(portValue, portChars))
        {
            RegistryCopyString(PortOut, portValue, portChars);
        }
    }

    WCHAR hostValue[BLORGFS_REG_HOST_MAX_CHARS];

    if (NT_SUCCESS(RegistryReadValue(parametersKey, L"RemoteHost", REG_SZ, hostValue, sizeof(hostValue), &actualSize)))
    {
        RegistryCopyString(HostOut, hostValue, RegistryStringChars(hostValue, actualSize));
    }

    ZwClose(parametersKey);
}
