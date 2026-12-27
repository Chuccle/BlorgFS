#include "..\..\..\src\Tls.c"

#define DER_HARNESS_BYTES 8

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
    }

#ifdef BLORGFS_PROOF_REACHABILITY_PROBE
    __CPROVER_assert(0, "reachability probe: harness body must be reachable");
#endif
}
