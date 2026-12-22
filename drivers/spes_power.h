#pragma once
/*
 * Wait for a driver's polling thread in D0Exit. On removal there is no limit (the code must not be
 * unloaded under a running thread). When the whole system goes down the file systems are already
 * shut, a thread writing its log may never return, and waiting for it would end in bugcheck 0x9F:
 * give it 3 s and go on, nothing is unloaded any more.
 */
static __inline VOID SpesStopWait(_In_ WDFDEVICE Device, _In_ PVOID Thread)
{
    LARGE_INTEGER t;

    t.QuadPart = -3000LL * 10000LL;
    (VOID)KeWaitForSingleObject(Thread, Executive, KernelMode, FALSE,
                                WdfDeviceGetSystemPowerAction(Device) != PowerActionNone ? &t : NULL);
}
