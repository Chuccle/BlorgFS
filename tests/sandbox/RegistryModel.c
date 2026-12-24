//
// The Parameters values a test sets; all others are missing. This exercises
// the parser's default policy without duplicating its validation rules.
//
#include "SandboxSocket.h"
#include <wchar.h>

typedef struct _REGISTRY_MODEL_VALUE
{
    PCWSTR Name;
    const VOID* Data;
    ULONG Type;
    ULONG Length;
} REGISTRY_MODEL_VALUE;

static struct
{
    REGISTRY_MODEL_VALUE Values[4];
    NTSTATUS OpenStatus;
    NTSTATUS QueryStatus;
    ULONG ResultLength;
    ULONG DataLength;
    BOOLEAN Override;
} RegistryModel;

VOID RegistryModelReset(VOID)
{
    RtlZeroMemory(&RegistryModel, sizeof(RegistryModel));
}

//
// The value called Name, or the first free one if none is; NULL if neither.
//
static REGISTRY_MODEL_VALUE* RegistryModelFind(PCWSTR Name, SIZE_T Chars)
{
    for (SIZE_T i = 0; i < ARRAYSIZE(RegistryModel.Values); ++i)
    {
        REGISTRY_MODEL_VALUE* value = &RegistryModel.Values[i];

        if (!value->Name || (wcslen(value->Name) == Chars && 0 == wmemcmp(value->Name, Name, Chars)))
        {
            return value;
        }
    }

    return NULL;
}

VOID RegistryModelValue(PCWSTR Name, ULONG Type, const VOID* Data, ULONG Length)
{
    REGISTRY_MODEL_VALUE* value = RegistryModelFind(Name, wcslen(Name));

    if (!value)
    {
        KmReportViolation(KmViolationLifetime, "more registry values than the model holds");
        return;
    }

    value->Name = Name;
    value->Type = Type;
    value->Data = Data;
    value->Length = Length;
}

VOID RegistryModelQueryResult(NTSTATUS Status, ULONG ResultLength, ULONG DataLength)
{
    RegistryModel.Override = TRUE;
    RegistryModel.QueryStatus = Status;
    RegistryModel.ResultLength = ResultLength;
    RegistryModel.DataLength = DataLength;
}

VOID RegistryModelOpenStatus(NTSTATUS Status)
{
    RegistryModel.OpenStatus = Status;
}

NTSTATUS ZwOpenKey(PHANDLE Handle, ACCESS_MASK Access, POBJECT_ATTRIBUTES Attributes)
{
    UNREFERENCED_PARAMETER(Access);
    UNREFERENCED_PARAMETER(Attributes);
    KmRequireIrqlAtMost(PASSIVE_LEVEL, "ZwOpenKey");
    *Handle = C_CAST(HANDLE, &RegistryModel);
    return RegistryModel.OpenStatus;
}

NTSTATUS ZwQueryValueKey(HANDLE Handle, PUNICODE_STRING Name,
    KEY_VALUE_INFORMATION_CLASS Class, PVOID Buffer, ULONG Length, PULONG ResultLength)
{
    UNREFERENCED_PARAMETER(Handle);
    UNREFERENCED_PARAMETER(Class);
    KmRequireIrqlAtMost(PASSIVE_LEVEL, "ZwQueryValueKey");

    const REGISTRY_MODEL_VALUE* value = RegistryModelFind(Name->Buffer, Name->Length / sizeof(WCHAR));

    if (!value || !value->Name)
    {
        return STATUS_OBJECT_NAME_NOT_FOUND;
    }

    const ULONG header = FIELD_OFFSET(KEY_VALUE_PARTIAL_INFORMATION, Data);
    *ResultLength = RegistryModel.Override ? RegistryModel.ResultLength : header + value->Length;

    if (RegistryModel.Override && !NT_SUCCESS(RegistryModel.QueryStatus))
    {
        return RegistryModel.QueryStatus;
    }

    if (value->Length > Length - header)
    {
        return STATUS_BUFFER_TOO_SMALL;
    }

    PKEY_VALUE_PARTIAL_INFORMATION info = C_CAST(PKEY_VALUE_PARTIAL_INFORMATION, Buffer);
    info->TitleIndex = 0;
    info->Type = value->Type;
    info->DataLength = RegistryModel.Override ? RegistryModel.DataLength : value->Length;
    RtlCopyMemory(info->Data, value->Data, value->Length);
    return STATUS_SUCCESS;
}
