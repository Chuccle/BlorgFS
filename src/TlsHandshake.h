#pragma once

typedef VOID(*PBLORG_TLS_HANDSHAKE_COMPLETION)(NTSTATUS Status, PVOID CallerContext);

VOID BlorgTlsStartHandshakeAsync(
    PKSOCKET Socket,
    PBLORG_TLS_HANDSHAKE_COMPLETION CompletionRoutine,
    PVOID CallerContext);

// Not FILE_DEVICE_FILE_SYSTEM: the I/O manager would route these as FSCTLs.
#define IOCTL_BLORGFS_SET_TLS_PIN \
    CTL_CODE(FILE_DEVICE_UNKNOWN, 0x800, METHOD_BUFFERED, FILE_WRITE_ACCESS)

VOID BlorgTlsHandshakeGlobalInit(VOID);
VOID BlorgTlsSetPin(const UCHAR Pin[TLS_HASH_LEN]);
BOOLEAN BlorgTlsCheckPin(const UCHAR* Spki, ULONG SpkiLen);
