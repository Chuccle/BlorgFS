#pragma once

VOID BlorgChangeFeedStart(PDEVICE_OBJECT VolumeDeviceObject);

VOID BlorgChangeFeedStop(VOID);

VOID BlorgChangeFeedReceive(NTSTATUS Status, _In_opt_ PCHANGE_BATCH Batch);

ULONG BlorgChangeFeedPoll(VOID);
