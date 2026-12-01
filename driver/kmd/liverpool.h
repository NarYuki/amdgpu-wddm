// PlayStation 4 "Liverpool" (PCI 1002:9923, GCN2 / Sea Islands, DCE 8), stage 0: the display-only table on the
// scan-out the firmware lit, with no register write at all. liverpool.c says what that means and why.
//
// One compile-time switch, /DPS4_LIVERPOOL=1, makes an image a Liverpool image. Without it this header is inert:
// LiverpoolImage() is the constant FALSE, no device ever gets Device->Liverpool, and every branch on either of
// them is dead code, so the BC-250 driver built from this tree is the driver of the commit this port is based on.
//
// The switch is a property of the image and not of the device because the first decision that depends on it is
// taken in DriverEntry, before any device exists: which DDI table dxgkrnl gets (wddm.c WddmGateOpen). The device
// is still checked: a Liverpool image starts PCI 1002:9923 and nothing else (LiverpoolStartDevice).
#pragma once

// A function and not a macro, so that a branch on it is not a constant conditional expression to a compiler that
// warns about those; every compiler folds it all the same.
static __inline BOOLEAN LiverpoolImage(void)
{
#if defined(PS4_LIVERPOOL) && PS4_LIVERPOOL
    return TRUE;
#else
    return FALSE;
#endif
}

#define LIVERPOOL_PCI_ID 0x99231002ul           // configuration dword 0: vendor 1002 low, device 9923 high

// guard.c: the value a setting reads as on a Liverpool image, whatever the registry holds. TRUE when the name is
// one this policy decides. Any IRQL, no registry.
BOOLEAN LiverpoolSetting(_In_z_ PCWSTR Name, _Out_ ULONG* Value);
// guard.c: one log line to the console UART through the PS4 hypervisor. Any IRQL.
void LiverpoolSerialLog(_In_z_ const char* Line);

// pnp.c: the device life cycle of a Liverpool device, in place of the BC-250 sequences.
NTSTATUS LiverpoolStartDevice(_Inout_ BC250_DEVICE* Device, _In_ PDXGK_START_INFO StartInfo,
                              _In_ PDXGKRNL_INTERFACE Interface, _Out_ PULONG Sources, _Out_ PULONG Children);
NTSTATUS LiverpoolStopDevice(_Inout_ BC250_DEVICE* Device);
NTSTATUS LiverpoolStopAndRelease(_Inout_ BC250_DEVICE* Device, _Out_ PDXGK_DISPLAY_INFORMATION DisplayInfo);
void LiverpoolRemoveDevice(_Inout_ BC250_DEVICE* Device);
NTSTATUS LiverpoolSetPowerState(_Inout_ BC250_DEVICE* Device, ULONG DeviceUid, DEVICE_POWER_STATE State);
// Stage 1, the engine bring-up behind Ps4GpuStage (liverpool_hw.c). All of these do nothing at stage 0.
void LiverpoolStagePrepare(_Inout_ BC250_DEVICE* Device);       // the request and the crash record; before the guard
void LiverpoolStageRun(_Inout_ BC250_DEVICE* Device, PHYSICAL_ADDRESS Bar, ULONG BarBytes, BOOLEAN InterruptIsMessage);
void LiverpoolStageStop(_Inout_ BC250_DEVICE* Device);          // orderly: engines halted, record cleared
void LiverpoolStageQuiesce(_Inout_ BC250_DEVICE* Device);       // DxgkDdiResetDevice: register writes only, any IRQL
void LiverpoolStageConfirm(_Inout_ BC250_DEVICE* Device);       // the start is healthy: record cleared
void LiverpoolStagePresented(_Inout_ BC250_DEVICE* Device);
void LiverpoolStageRemove(_Inout_ BC250_DEVICE* Device);
// wddm.c, in DriverEntry: TRUE when this load takes the full WDDM table (liverpool_hw.c says when).
BOOLEAN LiverpoolEntryFullTable(void);
BOOLEAN LiverpoolInterrupt(_In_ BC250_DEVICE* Device);          // pnp.c, the interrupt routine
void LiverpoolDpc(_In_ BC250_DEVICE* Device);                   // pnp.c, the DPC routine
// psp.c: the directory of this driver image, as the operating system handed it over in DriverEntry.
HANDLE PspFirmwareDirectory(void);
// display.c: after a present reached the framebuffer; confirms the start for the boot-loop guard. PASSIVE_LEVEL.
void LiverpoolPresented(_Inout_ BC250_DEVICE* Device);
