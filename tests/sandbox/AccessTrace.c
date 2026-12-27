#include "Scheduler.h"

#include <windows.h>
#include <intrin.h>
#include <string.h>

void __tsan_init(void)
{
}

#define TRACE_ACCESS(Size) \
    void __tsan_read##Size(void* Address) { KmSchedTraceAccess(Address, Size, 0, _ReturnAddress()); } \
    void __tsan_write##Size(void* Address) { KmSchedTraceAccess(Address, Size, 1, _ReturnAddress()); }

#define TRACE_UNALIGNED_ACCESS(Size) \
    void __tsan_unaligned_read##Size(void* Address) { KmSchedTraceAccess(Address, Size, 0, _ReturnAddress()); } \
    void __tsan_unaligned_write##Size(void* Address) { KmSchedTraceAccess(Address, Size, 1, _ReturnAddress()); }

TRACE_ACCESS(1)
TRACE_ACCESS(2)
TRACE_ACCESS(4)
TRACE_ACCESS(8)
TRACE_ACCESS(16)
TRACE_UNALIGNED_ACCESS(2)
TRACE_UNALIGNED_ACCESS(4)
TRACE_UNALIGNED_ACCESS(8)
TRACE_UNALIGNED_ACCESS(16)

void* __tsan_memcpy(void* Destination, const void* Source, size_t Length)
{
    KmSchedTraceAccess(Source, Length, 0, _ReturnAddress());
    KmSchedTraceAccess(Destination, Length, 1, _ReturnAddress());
    return memcpy(Destination, Source, Length);
}

void* __tsan_memmove(void* Destination, const void* Source, size_t Length)
{
    KmSchedTraceAccess(Source, Length, 0, _ReturnAddress());
    KmSchedTraceAccess(Destination, Length, 1, _ReturnAddress());
    return memmove(Destination, Source, Length);
}

void* __tsan_memset(void* Destination, int Value, size_t Length)
{
    KmSchedTraceAccess(Destination, Length, 1, _ReturnAddress());
    return memset(Destination, Value, Length);
}
