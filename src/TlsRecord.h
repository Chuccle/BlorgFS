#pragma once

extern ULONG BlorgTlsRecvCapacity;

VOID BlorgInitialiseTlsRecord(VOID);

NTSTATUS BlorgTlsNextRecord(PKSOCKET Socket, PUCHAR* Record, ULONG* PayloadLength);

NTSTATUS BlorgTlsReceive(PKSOCKET Socket, PKSOCKET_COMPLETION_ROUTINE CompletionRoutine, PVOID CompletionContext);

VOID BlorgTlsFreeRecvBuffer(PKSOCKET Socket);
