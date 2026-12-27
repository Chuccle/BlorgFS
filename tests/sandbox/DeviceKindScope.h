#pragma once

class ScopedDeviceKind
{
public:
    ScopedDeviceKind(PDEVICE_OBJECT* Slot, PDEVICE_OBJECT Device)
        : Slot(Slot), Saved(*Slot)
    {
        *Slot = Device;
    }

    ~ScopedDeviceKind()
    {
        *Slot = Saved;
    }

    ScopedDeviceKind(const ScopedDeviceKind&) = delete;
    ScopedDeviceKind& operator=(const ScopedDeviceKind&) = delete;

private:
    PDEVICE_OBJECT* Slot;
    PDEVICE_OBJECT Saved;
};
