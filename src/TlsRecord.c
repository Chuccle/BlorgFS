#include "Driver.h"
#include "Socket.h"
#include "TlsRecord.h"

#define TLS_RECORD_TAG 'RSLT'

#define TLS_RECORD_MAX_BYTES (TLS_RECORD_HEADER_LEN + TLS_RECORD_CIPHERTEXT_MAX)

#define TLS_RECV_RECORDS_LARGE  16
#define TLS_RECV_RECORDS_MEDIUM 8
#define TLS_RECV_RECORDS_SMALL  4

ULONG BlorgTlsRecvCapacity = TLS_RECV_RECORDS_LARGE * TLS_RECORD_MAX_BYTES;

VOID BlorgInitialiseTlsRecord(VOID)
{
    switch (MmQuerySystemSize())
    {
        case MmSmallSystem:
        {
            BlorgTlsRecvCapacity = TLS_RECV_RECORDS_SMALL * TLS_RECORD_MAX_BYTES;
            break;
        }
        case MmMediumSystem:
        {
            BlorgTlsRecvCapacity = TLS_RECV_RECORDS_MEDIUM * TLS_RECORD_MAX_BYTES;
            break;
        }
        default:
        {
            BlorgTlsRecvCapacity = TLS_RECV_RECORDS_LARGE * TLS_RECORD_MAX_BYTES;
            break;
        }
    }
}

NTSTATUS BlorgTlsNextRecord(PKSOCKET Socket, PUCHAR* Record, ULONG* PayloadLength)
{
    const ULONG buffered = Socket->TlsRecvLength - Socket->TlsRecvOffset;

    if (buffered < TLS_RECORD_HEADER_LEN)
    {
        return STATUS_PENDING;
    }

    PUCHAR record = Socket->TlsRecvBuffer + Socket->TlsRecvOffset;
    const ULONG payloadLength = BlorgTlsGetUint16(record + 3);

    if (payloadLength > TLS_RECORD_CIPHERTEXT_MAX)
    {
        return STATUS_INVALID_PARAMETER;
    }

    if (buffered < TLS_RECORD_HEADER_LEN + payloadLength)
    {
        return STATUS_PENDING;
    }

    Socket->TlsRecvOffset += TLS_RECORD_HEADER_LEN + payloadLength;

    *Record = record;
    *PayloadLength = payloadLength;

    return STATUS_SUCCESS;
}

static NTSTATUS TlsRecordEnsureBuffer(PKSOCKET Socket)
{
    if (Socket->TlsRecvMdl)
    {
        return STATUS_SUCCESS;
    }

    if (!Socket->TlsRecvBuffer)
    {
        Socket->TlsRecvBuffer = ExAllocatePoolUninitialized(NonPagedPoolNx, BlorgTlsRecvCapacity, TLS_RECORD_TAG);

        if (!Socket->TlsRecvBuffer)
        {
            return STATUS_INSUFFICIENT_RESOURCES;
        }
    }

    if (!Socket->TlsPlaintextScratch)
    {
        Socket->TlsPlaintextScratch = ExAllocatePoolUninitialized(NonPagedPoolNx, TLS_RECORD_CIPHERTEXT_MAX, TLS_RECORD_TAG);

        if (!Socket->TlsPlaintextScratch)
        {
            return STATUS_INSUFFICIENT_RESOURCES;
        }
    }

    Socket->TlsRecvMdl = IoAllocateMdl(Socket->TlsRecvBuffer, BlorgTlsRecvCapacity, FALSE, FALSE, NULL);

    if (!Socket->TlsRecvMdl)
    {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    MmBuildMdlForNonPagedPool(Socket->TlsRecvMdl);

    return STATUS_SUCCESS;
}

NTSTATUS BlorgTlsReceive(PKSOCKET Socket, PKSOCKET_COMPLETION_ROUTINE CompletionRoutine, PVOID CompletionContext)
{
    NTSTATUS status = TlsRecordEnsureBuffer(Socket);

    if (!NT_SUCCESS(status))
    {
        return status;
    }

    if (Socket->TlsRecvOffset == Socket->TlsRecvLength)
    {
        Socket->TlsRecvLength = 0;
        Socket->TlsRecvOffset = 0;
    }
    else if (Socket->TlsRecvOffset && (BlorgTlsRecvCapacity - Socket->TlsRecvLength) < TLS_RECORD_MAX_BYTES)
    {
        Socket->TlsRecvLength -= Socket->TlsRecvOffset;
        RtlMoveMemory(Socket->TlsRecvBuffer, Socket->TlsRecvBuffer + Socket->TlsRecvOffset, Socket->TlsRecvLength);
        Socket->TlsRecvOffset = 0;
    }

    BLORGFS_STAT_INC(TlsBulkReceives);

    return BlorgReceiveWskAsyncMdl(
        Socket,
        Socket->TlsRecvMdl,
        Socket->TlsRecvLength,
        BlorgTlsRecvCapacity - Socket->TlsRecvLength,
        0,
        CompletionRoutine,
        CompletionContext);
}

VOID BlorgTlsFreeRecvBuffer(PKSOCKET Socket)
{
    if (Socket->TlsRecvMdl)
    {
        IoFreeMdl(Socket->TlsRecvMdl);
        Socket->TlsRecvMdl = NULL;
    }

    if (Socket->TlsRecvBuffer)
    {
        ExFreePool(Socket->TlsRecvBuffer);
        Socket->TlsRecvBuffer = NULL;
    }

    if (Socket->TlsPlaintextScratch)
    {
        ExFreePool(Socket->TlsPlaintextScratch);
        Socket->TlsPlaintextScratch = NULL;
    }
}
