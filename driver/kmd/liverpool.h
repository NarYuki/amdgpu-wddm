// SPDX-License-Identifier: MIT
// Liverpool (PS4) chip layer of the ps4gpu port. Derived in part from the MIT-licensed Linux amdgpu driver
// (Copyright Advanced Micro Devices, Inc.); usable outside the PolyForm-NC tree it is compiled into.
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

// The GPU virtual address space a Liverpool process gets (GMC v7, amdgpu_vm on CIK with block size 9): a root of
// LVP_VM_ROOT_ENTRIES directory entries, each naming a 512-entry leaf table of 4 KiB pages (2 MiB). 36 bits = 64 GiB;
// GMC v7 goes to 40 bits, but every root costs 8 bytes per 2 MiB and lives in the table segment.
#define LVP_VM_LEVELS        2u
#define LVP_VM_ROOT_BITS     15u
#define LVP_VM_ROOT_ENTRIES  (1u << LVP_VM_ROOT_BITS)
#define LVP_VM_VA_BITS       (12u + 9u + LVP_VM_ROOT_BITS)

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
// wddm.c: the picture check of the full table (read-only samples of the scan-out, the primary and the blit source).
void WddmLiverpoolPictureDump(_Inout_ BC250_DEVICE* Device);
void LiverpoolAdapterResetFailed(_Inout_ BC250_DEVICE* Device);   // a failed TDR: the reboot after it is display-only
void LiverpoolAdapterRestarted(_Inout_ BC250_DEVICE* Device, LONG Restarts);   // TDR guard: the 2nd restart disarms
void WddmLiverpoolFlipReport(_In_ BC250_DEVICE* Device);     // flips, VSync and flip copies, every 10 s
extern volatile LONG g_LiverpoolVramLimitMb;                 // liverpool_hw.c: registry Ps4GpuVramLimitMB
extern volatile LONG g_LiverpoolPageFlip;                    // liverpool_hw.c: registry Ps4GpuPageFlip (absent: 1)
extern volatile LONG g_LiverpoolSubWindowCopy;               // liverpool_hw.c: registry Ps4GpuSubWindowCopy (absent: 1)
extern volatile LONG g_LiverpoolPerfLog;                     // liverpool_hw.c: registry Ps4GpuPerfLog
void WddmLiverpoolVBlank(_In_ BC250_DEVICE* Device);        // wddm.c: a V_UPDATE of the display, from LiverpoolDpc

// ---- stage 2: the full WDDM table (liverpool_wddm.c) -----------------------------------------------------------
//
// TRUE when DriverEntry took the full table for this load (LiverpoolEntryFullTable). Any IRQL.
BOOLEAN LiverpoolFullTable(void);
// What gfx.c's paging builders need of a Liverpool device (GfxLiverpoolStart): the SDMA fence page, the GART
// geometry of VMID 0 and a VRAM staging page, all as stage 1 set them up.
typedef struct _LIVERPOOL_PAGING_SETUP {
    PVOID FenceCpu;                 // BC250_SDMA_FENCE_SLOTS slots of 8 bytes, snooped system memory
    ULONGLONG FenceMc;              // its address in VMID 0 (the GART)
    ULONGLONG GartStart, GartBytes; // the GART's range in VMID 0
    ULONGLONG GartTableMc, GartTableBytes;
    ULONGLONG StagingMc;            // one page of VRAM no allocation of Windows' uses
    ULONG RingMaxDwords;            // the largest stream one submission may hold
} LIVERPOOL_PAGING_SETUP;
NTSTATUS GfxLiverpoolStart(_Inout_ BC250_DEVICE* Device, _In_ const LIVERPOOL_PAGING_SETUP* Setup);   // gfx.c
void GfxLiverpoolStop(_Inout_ BC250_DEVICE* Device);                                                  // gfx.c
// gart.c GartCaptureAperture and startup.c GpuStartupInitialize on a Liverpool device.
NTSTATUS LiverpoolGartCaptureAperture(_In_ BC250_DEVICE* Device, _Out_ PAGING_APERTURE* Aperture);
NTSTATUS LiverpoolGpuStartup(_Inout_ BC250_DEVICE* Device);
// gfx.c, DISPATCH_LEVEL under the paging ring lock: one paging job (CIK SDMA packets) into the SDMA0 ring, then a
// fence of Seq at FenceMc and a trap. FALSE: nothing was written.
BOOLEAN LiverpoolPagingRing(_Inout_ BC250_DEVICE* Device, _In_reads_(Dwords) const ULONG* Stream, ULONG Dwords,
                            ULONGLONG FenceMc, ULONG Seq);
void LiverpoolFullReport(_Inout_ BC250_DEVICE* Device);     // liverpool_wddm.c, from the interrupt DPC
void LiverpoolFullTableDisarm(void);    // liverpool_hw.c: after a failed full-table start
// liverpool_wddm.c: node 0 on the GFX ring. Submit: PASSIVE_LEVEL, serialized by the caller; STATUS_DEVICE_BUSY when
// the ring is full or a job of another root is still running. Fence: any IRQL. Recover: PASSIVE_LEVEL, inside the
// adapter reset; TRUE when node 0 is idle afterwards (by itself or after a GFX restart).
NTSTATUS LiverpoolNode0Submit(_Inout_ BC250_DEVICE* Device, ULONGLONG RootPhysical, ULONGLONG Va, ULONG Bytes,
                              _Out_ ULONG* Seq);
BOOLEAN LiverpoolNode0Fence(_In_ BC250_DEVICE* Device, _Out_ ULONG* Value);
// The present copy on SDMA1: TRUE when DxgkDdiPresent is to encode its copy as SDMA packets (latched for the start),
// and the naming of the DMA buffer that holds them, right before its submission.
BOOLEAN LiverpoolPresentOnSdma(_In_ BC250_DEVICE* Device);
void LiverpoolMarkCopyIb(_Inout_ BC250_DEVICE* Device, ULONGLONG Va, ULONGLONG RootPhysical, ULONG UsedDwords);
BOOLEAN LiverpoolNode0Recover(_Inout_ BC250_DEVICE* Device);
// liverpool_caps.c: the UMD caps blob (DXGKQAITYPE_UMDRIVERPRIVATE) of a Liverpool device, Bytes >= UMD_CAPS_BYTES.
NTSTATUS LiverpoolUmdCaps(_In_ BC250_DEVICE* Device, _Out_writes_bytes_(Bytes) PVOID Out, ULONG Bytes);
// wddm.c's adapter reset on a Liverpool device (liverpool_wddm.c, gfx.c).
BOOLEAN LiverpoolAdapterSample(_In_ const BC250_DEVICE* Device, _Out_writes_(8) unsigned* Value);
BOOLEAN LiverpoolSdmaRecover(_Inout_ BC250_DEVICE* Device);
// A VRAM-to-VRAM copy of MC addresses on SDMA1, waited for (PASSIVE_LEVEL). FALSE: not done, copy by CPU.
BOOLEAN LiverpoolFlipTo(_Inout_ BC250_DEVICE* Device, ULONGLONG CardMc, BOOLEAN SwapRedBlue);
void LiverpoolFlipToFirmware(_Inout_ BC250_DEVICE* Device);
BOOLEAN LiverpoolFlipPending(_Inout_ BC250_DEVICE* Device, ULONGLONG CardMc);
ULONGLONG LiverpoolFlipScanned(void);
LONG LiverpoolFlipCount(void);
BOOLEAN LiverpoolFrameCopy(_Inout_ BC250_DEVICE* Device, ULONGLONG SourceMc, ULONGLONG DestinationMc, ULONG Bytes);
BOOLEAN LiverpoolRectCopy(_Inout_ BC250_DEVICE* Device, ULONGLONG SourceMc, ULONG SourcePitch, ULONGLONG DestinationMc,
                          ULONG DestinationPitch, ULONG RowBytes, ULONG Rows);
void LiverpoolFrameCopyStats(_Out_ LONG* Count, _Out_ LONG* AvgUs, _Out_ LONG* MaxUs);
BOOLEAN GfxLiverpoolPagingRecover(_Inout_ BC250_DEVICE* Device);     // gfx.c: SDMA reset when node 1 did not retire
