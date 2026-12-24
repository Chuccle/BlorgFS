#include "Tls.c"
#include "Proof.h"

#define DER_HARNESS_BYTES 8

#define CERTIFICATE_HARNESS_BYTES 40
#define VERIFY_HARNESS_BYTES 80

void TlsDerReadTlvHarness(void)
{
    UCHAR buffer[DER_HARNESS_BYTES];

    ULONG length;
    __CPROVER_assume(length <= DER_HARNESS_BYTES);

    UCHAR expectedTag;

    const UCHAR* cursor = buffer;
    const UCHAR* end = buffer + length;

    ULONG valueLength = 0;

    BOOLEAN parsed = TlsDerReadTlv(&cursor, end, expectedTag, &valueLength);

    __CPROVER_assert(cursor >= buffer, "cursor never moves before the buffer");
    __CPROVER_assert(cursor <= end, "cursor never moves past the end");

    if (parsed)
    {
        __CPROVER_assert(valueLength <= (ULONG)(end - cursor),
            "reported value length fits within the remaining buffer");
        REACHED("a header was read");
    }
    else
    {
        __CPROVER_assert(cursor == buffer, "a failed read leaves the cursor");
        REACHED("a header was refused");
    }
}

void TlsExtractSpkiHarness(void)
{
    UCHAR certificate[CERTIFICATE_HARNESS_BYTES];

    ULONG length;
    __CPROVER_assume(length <= CERTIFICATE_HARNESS_BYTES);

    const UCHAR* spki = NULL;
    ULONG spkiLength = 0;

    if (NT_SUCCESS(BlorgTlsExtractSpkiFromCertificate(certificate, length, &spki, &spkiLength)))
    {
        __CPROVER_assert(spki >= certificate && spki < certificate + length,
            "the key starts inside the certificate");
        __CPROVER_assert(spkiLength >= 2 && spkiLength <= (ULONG)(certificate + length - spki),
            "the key ends inside the certificate");
        __CPROVER_assert(0x30 == *spki, "the key is a SEQUENCE");
        REACHED("a key was found");
    }
    else
    {
        REACHED("a certificate was refused");
    }
}

void TlsCertificateVerifyHarness(void)
{
    UCHAR message[VERIFY_HARNESS_BYTES];
    UCHAR signature[64];

    ULONG length;
    __CPROVER_assume(length <= VERIFY_HARNESS_BYTES);

    if (NT_SUCCESS(BlorgTlsParseCertificateVerifyMessage(message, length, signature)))
    {
        REACHED("a signature was read");
    }
    else
    {
        REACHED("a message was refused");
    }
}
