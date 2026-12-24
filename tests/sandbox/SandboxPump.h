#pragma once

extern "C" {
#include "SandboxSocket.h"
#include "Scheduler.h"
}

//
// Runs completions and work items as the transport and the system's workers
// do, and then any I/O to the disk cache's file that was held back, until
// Finished says no more can come.
//
struct Pump
{
    int (*Ready)(void* Context);
    int (*Finished)(void* Context);
    void (*Serve)(void* Context);
    void* Context;

    int Pending() const
    {
        return (SandboxCompletionsPending() || ShimPendingWorkItems() > 0) && Ready(Context);
    }

    static int Wake(void* Parameter)
    {
        const Pump* pump = (const Pump*)Parameter;

        return pump->Pending() || pump->Finished(pump->Context);
    }

    static void Claim(void* Parameter)
    {
        (void)Parameter;
    }

    void Run()
    {
        for (;;)
        {
            KmSchedWaitUntilClaim(Wake, this, Claim, this, "something to complete");

            if (!Pending())
            {
                return;
            }

            Serve(Context);
            SandboxCompleteOne();
            ShimDrainWorkItems();
            DiskCacheModelCompleteHeld();
        }
    }
};
