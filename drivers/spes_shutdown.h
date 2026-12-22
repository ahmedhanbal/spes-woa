#pragma once
/*
 * Clean shutdown for the spes-woa KMDF drivers (bugcheck 0x9F DRIVER_POWER_STATE_FAILURE).
 *
 * Windows shuts the file systems down before it sends the device power IRPs. A driver thread that
 * still writes its log then, or that waits for a sibling device already in D3, may never return, and
 * a D0Exit waiting for that thread blocks the power IRP until the 0x9F watchdog fires.
 *
 *  - SpesShutdownRegister(): the callback runs from IRP_MJ_SHUTDOWN, while disk and siblings still
 *    work. Stop the threads there; D0Exit then has nothing left to wait for.
 *  - SpesWaitThread(): no limit on driver removal (the code must not be unloaded under a running
 *    thread), limited when the whole system goes down (nothing is unloaded then).
 *
 * The control device has no name. It must be deleted in ReleaseHardware (SpesShutdownUnregister),
 * or the driver cannot be unloaded for an update. Include from one .c file per driver.
 */

typedef VOID (*PFN_SPES_SHUTDOWN)(VOID);

static WDFDEVICE         g_SpesShutDev;
static PFN_SPES_SHUTDOWN g_SpesShutFn;
static volatile LONG     g_SpesSystemDown;

static VOID SpesEvtShutdown(_In_ WDFDEVICE Device)
{
    UNREFERENCED_PARAMETER(Device);
    if (InterlockedExchange(&g_SpesSystemDown, 1) == 0 && g_SpesShutFn != NULL) {
        g_SpesShutFn();
    }
}

static NTSTATUS SpesShutdownRegister(_In_ WDFDRIVER Driver, _In_ PFN_SPES_SHUTDOWN Fn)
{
    DECLARE_CONST_UNICODE_STRING(sddl, L"D:P(A;;GA;;;SY)");
    PWDFDEVICE_INIT init;
    WDFDEVICE dev = NULL;
    NTSTATUS status;

    if (g_SpesShutDev != NULL) {
        return STATUS_SUCCESS;
    }
    init = WdfControlDeviceInitAllocate(Driver, &sddl);
    if (init == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    g_SpesShutFn = Fn;
    WdfControlDeviceInitSetShutdownNotification(init, SpesEvtShutdown, WdfDeviceShutdown);
    status = WdfDeviceCreate(&init, WDF_NO_OBJECT_ATTRIBUTES, &dev);
    if (!NT_SUCCESS(status)) {
        if (init != NULL) {
            WdfDeviceInitFree(init);
        }
        return status;
    }
    WdfControlFinishInitializing(dev);
    g_SpesShutDev = dev;
    return STATUS_SUCCESS;
}

static VOID SpesShutdownUnregister(VOID)
{
    if (g_SpesShutDev != NULL) {
        WdfObjectDelete(g_SpesShutDev);
        g_SpesShutDev = NULL;
    }
}

/* TRUE: the thread has ended. FALSE only while the system goes down: leave the thread alone. */
static __inline BOOLEAN SpesWaitThread(_In_ PKTHREAD Thread, _In_ ULONG SystemDownMs)
{
    LARGE_INTEGER t;

    t.QuadPart = -10000LL * SystemDownMs;
    return KeWaitForSingleObject(Thread, Executive, KernelMode, FALSE,
                                 g_SpesSystemDown ? &t : NULL) == STATUS_SUCCESS;
}
