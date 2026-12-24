#pragma once

//
// What a query may hand back, for the harnesses of the files that answer one.
//
// The I/O manager copies the first IoStatus.Information bytes of a pool block
// it did not clear to the caller, so each has to be one the driver wrote. The
// driver zeroes the front of the reply, fills in fields there and puts a name
// behind them, so what is written is always a run from the start, and Written
// is how long it is. The zeroing and the copy are recorded rather than made,
// which leaves a reply and a name free to be any size. CBMC's own bounds
// checks cover the fields.
//
// Include first: Util.h's inline functions have to see the recorders.
//

#include "SandboxPrelude.h"

static PUCHAR Reply;
static ULONG Written;
static const VOID* NameSource;
static SIZE_T NameBytes;

static VOID ZeroBytes(PVOID Destination, SIZE_T Length)
{
    __CPROVER_assert(__CPROVER_w_ok(Destination, Length), "what is zeroed is in the reply");
    __CPROVER_assert(Destination == Reply, "and at its start");

    Written = C_CAST(ULONG, Length);
}

static VOID CopyBytes(PVOID Destination, const VOID* Source, SIZE_T Length)
{
    const ULONG offset = C_CAST(ULONG, C_CAST(PUCHAR, Destination) - Reply);

    NameSource = Source;
    NameBytes = Length;

    __CPROVER_assert(__CPROVER_w_ok(Destination, Length), "a name is copied to inside the reply");
    __CPROVER_assert(offset <= Written, "with nothing unwritten before it");

    if (Written < offset + Length)
    {
        Written = offset + C_CAST(ULONG, Length);
    }
}

#undef RtlZeroMemory
#undef RtlCopyMemory
#define RtlZeroMemory ZeroBytes
#define RtlCopyMemory CopyBytes

//
// A reply buffer of the length the caller gave, which may be none, and Slack
// more.
//
static void AnyReply(PIRP Irp, ULONG Length, ULONG Slack)
{
    Reply = malloc(C_CAST(SIZE_T, Length) + Slack);
    __CPROVER_assume(NULL != Reply);

    Irp->AssociatedIrp.SystemBuffer = Reply;
}

static void CheckReply(const IRP* Irp, ULONG Length, NTSTATUS Status)
{
    __CPROVER_assert(Irp->IoStatus.Information <= Length, "no more is returned than there was room for");
    __CPROVER_assert(Irp->IoStatus.Information <= Written, "every byte returned was written");

    if (STATUS_SUCCESS == Status)
    {
        __CPROVER_assert(0 != Irp->IoStatus.Information, "an answer says how long it is");
        REACHED("a query was answered");
    }
    else if (STATUS_BUFFER_OVERFLOW == Status)
    {
        __CPROVER_assert(Irp->IoStatus.Information == Length, "a name cut short fills the buffer");
        REACHED("a name did not fit");
    }
    else
    {
        __CPROVER_assert(0 == Irp->IoStatus.Information, "a refusal returns nothing");
        REACHED("a query was refused");
    }
}
