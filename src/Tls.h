#pragma once

#ifndef BLORGFS_KERNEL_BUILD
#include <windows.h>
#endif
#include <bcrypt.h>

#ifndef C_CAST
#define C_CAST(T, expr) ((T)(expr))
#endif

#ifndef NT_SUCCESS
#define NT_SUCCESS(Status) (C_CAST(NTSTATUS, Status) >= 0)
#endif
#ifndef STATUS_SUCCESS
#define STATUS_SUCCESS C_CAST(NTSTATUS, 0x00000000L)
#endif
#ifndef STATUS_INVALID_PARAMETER
#define STATUS_INVALID_PARAMETER C_CAST(NTSTATUS, 0xC000000DL)
#endif

#define TLS_HASH_LEN 32
#define TLS_KEY_LEN  16
#define TLS_IV_LEN   12
#define TLS_TAG_LEN  16

#define TLS_RESTRICT __restrict

#ifdef __cplusplus
extern "C" {
#endif

NTSTATUS BlorgTlsSha256(const UCHAR* TLS_RESTRICT Data, ULONG DataLen, UCHAR Out[TLS_HASH_LEN]);

NTSTATUS BlorgTlsHmacSha256(
    const UCHAR* TLS_RESTRICT Key, ULONG KeyLen,
    const UCHAR* TLS_RESTRICT Data, ULONG DataLen,
    UCHAR Out[TLS_HASH_LEN]);

NTSTATUS BlorgTlsHkdfExtract(
    const UCHAR* TLS_RESTRICT Salt, ULONG SaltLen,
    const UCHAR* TLS_RESTRICT Ikm, ULONG IkmLen,
    UCHAR Out[TLS_HASH_LEN]);

NTSTATUS BlorgTlsHkdfExpand(
    const UCHAR* TLS_RESTRICT Prk, ULONG PrkLen,
    const UCHAR* TLS_RESTRICT Info, ULONG InfoLen,
    UCHAR* TLS_RESTRICT Out, ULONG OutLen);

NTSTATUS BlorgTlsHkdfExpandLabel(
    const UCHAR* TLS_RESTRICT Secret, ULONG SecretLen,
    const char* TLS_RESTRICT Label,
    const UCHAR* TLS_RESTRICT Context, ULONG ContextLen,
    ULONG Length,
    UCHAR* TLS_RESTRICT Out);

NTSTATUS BlorgTlsAeadEncrypt(
    const UCHAR Key[TLS_KEY_LEN], const UCHAR StaticIv[TLS_IV_LEN], ULONGLONG SeqNum,
    const UCHAR* TLS_RESTRICT Aad, ULONG AadLen,
    const UCHAR* TLS_RESTRICT Plaintext, ULONG PlaintextLen,
    UCHAR* TLS_RESTRICT CiphertextOut, UCHAR TagOut[TLS_TAG_LEN]);

NTSTATUS BlorgTlsAeadDecrypt(
    const UCHAR Key[TLS_KEY_LEN], const UCHAR StaticIv[TLS_IV_LEN], ULONGLONG SeqNum,
    const UCHAR* TLS_RESTRICT Aad, ULONG AadLen,
    const UCHAR* TLS_RESTRICT Ciphertext, ULONG CiphertextLen, const UCHAR Tag[TLS_TAG_LEN],
    UCHAR* TLS_RESTRICT PlaintextOut);

NTSTATUS BlorgTlsGlobalInit(VOID);
VOID BlorgTlsGlobalCleanup(VOID);

NTSTATUS BlorgTlsImportKeyHandle(const UCHAR Key[TLS_KEY_LEN], BCRYPT_KEY_HANDLE* KeyHandleOut);

NTSTATUS BlorgTlsAeadEncryptKeyed(
    BCRYPT_KEY_HANDLE KeyHandle, const UCHAR StaticIv[TLS_IV_LEN], ULONGLONG SeqNum,
    const UCHAR* TLS_RESTRICT Aad, ULONG AadLen,
    const UCHAR* TLS_RESTRICT Plaintext, ULONG PlaintextLen,
    UCHAR* TLS_RESTRICT CiphertextOut, UCHAR TagOut[TLS_TAG_LEN]);

// Not restrict: records are decrypted in place.
NTSTATUS BlorgTlsAeadDecryptKeyed(
    BCRYPT_KEY_HANDLE KeyHandle, const UCHAR StaticIv[TLS_IV_LEN], ULONGLONG SeqNum,
    const UCHAR* TLS_RESTRICT Aad, ULONG AadLen,
    const UCHAR* Ciphertext, ULONG CiphertextLen, const UCHAR Tag[TLS_TAG_LEN],
    UCHAR* PlaintextOut);

#define TLS_ECC_COORD_LEN   32
#define TLS_ECC_PUBKEY_LEN  65

NTSTATUS BlorgTlsEcdhGenerateKeyPair(UCHAR PrivateKeyOut[TLS_ECC_COORD_LEN], UCHAR PublicKeyOut[TLS_ECC_PUBKEY_LEN]);

NTSTATUS BlorgTlsEcdhComputeSharedSecret(
    const UCHAR OwnPrivateKey[TLS_ECC_COORD_LEN],
    const UCHAR OwnPublicKey[TLS_ECC_PUBKEY_LEN],
    const UCHAR PeerPublicKey[TLS_ECC_PUBKEY_LEN],
    UCHAR SharedSecretOut[TLS_ECC_COORD_LEN]);

NTSTATUS BlorgTlsEcdsaVerify(
    const UCHAR PublicKey[TLS_ECC_PUBKEY_LEN],
    const UCHAR* Hash, ULONG HashLen,
    const UCHAR Signature[64]);

#define TLS_SPKI_DER_LEN 91

NTSTATUS BlorgTlsEncodeP256SubjectPublicKeyInfo(const UCHAR PublicKey[TLS_ECC_PUBKEY_LEN], UCHAR DerOut[TLS_SPKI_DER_LEN]);
NTSTATUS BlorgTlsDecodeP256SubjectPublicKeyInfo(const UCHAR* Der, ULONG DerLen, UCHAR PublicKeyOut[TLS_ECC_PUBKEY_LEN]);

#define TLS_HANDSHAKE_RANDOM_LEN 32
#define TLS_CLIENT_HELLO_MAX_LEN 300

NTSTATUS BlorgTlsBuildClientHello(
    const UCHAR Random[TLS_HANDSHAKE_RANDOM_LEN],
    const UCHAR ClientPublicKey[TLS_ECC_PUBKEY_LEN],
    const char* ServerName, ULONG ServerNameLen,
    UCHAR* Buffer, ULONG BufferLen, ULONG* MessageLenOut);

NTSTATUS BlorgTlsParseServerHello(
    const UCHAR* Message, ULONG MessageLen,
    UCHAR ServerRandomOut[TLS_HANDSHAKE_RANDOM_LEN],
    UCHAR ServerPublicKeyOut[TLS_ECC_PUBKEY_LEN]);

NTSTATUS BlorgTlsParseCertificateMessage(
    const UCHAR* Message, ULONG MessageLen,
    const UCHAR** LeafCertOut, ULONG* LeafCertLenOut);

NTSTATUS BlorgTlsExtractSpkiFromCertificate(
    const UCHAR* CertDer, ULONG CertDerLen,
    const UCHAR** SpkiOut, ULONG* SpkiLenOut);

NTSTATUS BlorgTlsParseCertificateVerifyMessage(
    const UCHAR* Message, ULONG MessageLen,
    UCHAR RawSignatureOut[64]);

#define TLS_CERT_VERIFY_CONTENT_LEN 130

NTSTATUS BlorgTlsBuildServerCertVerifyContent(const UCHAR TranscriptHash[TLS_HASH_LEN], UCHAR ContentOut[TLS_CERT_VERIFY_CONTENT_LEN]);

BOOLEAN BlorgTlsConstantTimeEqual(const UCHAR* A, const UCHAR* B, ULONG Len);

BOOLEAN BlorgTlsStripInnerPlaintext(const UCHAR* Plaintext, ULONG PlaintextLen, UCHAR* ContentTypeOut, ULONG* ContentLenOut);

typedef enum _TLS_HANDSHAKE_STATE
{
    TlsHandshakeNotStarted = 0,
    TlsHandshakeInProgress,
    TlsHandshakeComplete,
    TlsHandshakeFailed
} TLS_HANDSHAKE_STATE;

typedef struct _TLS_CONNECTION_STATE
{
    TLS_HANDSHAKE_STATE State;

    UCHAR WriteKey[TLS_KEY_LEN];
    UCHAR WriteIv[TLS_IV_LEN];
    ULONGLONG WriteSeq;

    UCHAR ReadKey[TLS_KEY_LEN];
    UCHAR ReadIv[TLS_IV_LEN];
    ULONGLONG ReadSeq;

    BCRYPT_KEY_HANDLE WriteKeyHandle;
    BCRYPT_KEY_HANDLE ReadKeyHandle;
} TLS_CONNECTION_STATE, *PTLS_CONNECTION_STATE;

#define TLS_RECORD_CIPHERTEXT_MAX (16384 + 1 + TLS_TAG_LEN)

VOID BlorgTlsInitializeConnectionState(PTLS_CONNECTION_STATE State);

VOID BlorgTlsDestroyConnectionState(PTLS_CONNECTION_STATE State);

#ifdef __cplusplus
}
#endif
