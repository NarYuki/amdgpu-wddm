// SPDX-License-Identifier: MIT
// Liverpool (PS4) chip layer of the ps4gpu port. Derived in part from the MIT-licensed Linux amdgpu driver
// (Copyright Advanced Micro Devices, Inc.); usable outside the PolyForm-NC tree it is compiled into.
// PlayStation 4 "Liverpool" (PCI 1002:9923), stage 0: the display-only table on the firmware's scan-out.
//
// What the console is, as far as this file needs to know:
//   - The GPU is a GCN2 / Sea Islands part with a DCE 8 display engine, not the DCN 2.01 of the BC-250. Not one
//     register sequence of dcn*.c, connector*.c, modeset.c, hdmi_link.c or dpaudio.c applies to it.
//   - The picture leaves the SoC as DisplayPort and reaches the HDMI socket through a proprietary bridge that
//     the firmware (a UEFI GOP driver) has already brought up at 1920x1080@60. A driver that retrains the link,
//     touches the encoder, the PHY or a PLL, uses AUX or reprograms the CRTC timing loses the picture until the
//     next power cycle. Nothing in an operating system can bring the bridge back.
//   - VRAM is a carve-out of system RAM (GPU MC 0xF00000000 is CPU physical 0x100000000) and holds the GOP
//     framebuffer. The display engine does not snoop the CPU caches, so the framebuffer mapping must be write
//     combined or uncached. DisplayMapFramebuffer (display.c) maps it that way and records which one it got.
//   - Windows runs under a thin SVM hypervisor whose VMMCALL 'PS4L' prints a string on the console UART.
//
// What stage 0 therefore does: it binds, takes the POST framebuffer from dxgkrnl, offers exactly that one mode and
// presents by CPU copy (display.c, unchanged). It WRITES NO GPU REGISTER. Device->Mmio stays NULL for the whole
// life of the device, which is the condition under which every MMIO helper of this driver refuses, and the
// start below calls none of the BC-250 sub-starts in the first place. Its own BAR5 mapping exists for the
// duration of one function, is mapped PAGE_READONLY, and is used for the reads of LiverpoolProbe only.
//
// The boot-loop guard (guard.c) is active and durable here: a start that cannot record its count is refused.
// Nothing in user mode confirms a start on this console, so the driver does it itself once presents have been
// arriving for LIVERPOOL_CONFIRM_SECONDS (LiverpoolPresented). That covers a crash or a hang in the start and in
// the first minute of the desktop. It does not cover a driver that runs while the screen stays black.
#include "bc250kmd.h"
#include "state_kernel.h"
#include "liverpool_hw.h"

// ---- the console log -----------------------------------------------------------------------------------------

#if defined(PS4_LIVERPOOL) && PS4_LIVERPOOL && defined(__clang__)
// 0 not tried yet, 1 the hypervisor answered, -1 the instruction faulted. VMMCALL outside an SVM guest is an
// invalid opcode, and a driver that took the machine down in DriverEntry would do so at every boot, ahead of the
// boot-loop guard, which counts device starts. So the first call is tried under a handler and decides the rest.
static volatile LONG g_SerialState;

// Its own function, so that the faulting instruction sits behind a call the handler's scope covers.
static DECLSPEC_NOINLINE void SerialCall(_In_ const char* Text, unsigned long long Length)
{
    unsigned long long call = 0x4C345350ull;    // 'PS4L': RCX the text, RDX its length
    __asm__ __volatile__("vmmcall" : "+a"(call) : "c"(Text), "d"(Length) : "memory");
}
#endif

void LiverpoolSerialLog(_In_z_ const char* Line)
{
#if defined(PS4_LIVERPOOL) && PS4_LIVERPOOL && defined(__clang__)
    // Copied by hand: this runs at whatever IRQL GuardLog was called at. The hypervisor reads the bytes through
    // the guest's page tables, and this stack is nonpaged.
    static const char prefix[] = "ps4gpu: ";
    char text[256];
    unsigned long long length = 0;
    const char* from;
    LONG state = g_SerialState;

    if (state < 0) return;
    for (from = prefix; *from != 0; from++) text[length++] = *from;
    for (from = Line; *from != 0 && length < sizeof(text) - 2; from++) text[length++] = *from;
    text[length++] = '\n';
    text[length] = 0;
    if (state > 0) { SerialCall(text, length); return; }
    __try {
        SerialCall(text, length);
        InterlockedExchange(&g_SerialState, 1);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        InterlockedExchange(&g_SerialState, -1);
    }
#else
    UNREFERENCED_PARAMETER(Line);
#endif
}

// ---- the settings policy -------------------------------------------------------------------------------------
//
// The state catalog refuses a package whose defaults differ from the compiled ones (driver/state/state.c), so the
// registry of a Liverpool install holds the BC-250 factory values: EnableMmio 1, EnableDcnWrite 1, EnableGfx 1 and
// so on. They must not be believed here. Every gate of this driver is named Enable<Something> and is closed at 0,
// so on a Liverpool image every such name reads 0, and so do the four switches below that are not named that way.
// The start in this file does not depend on it (it calls no gated sub-start); this is the second lock.
BOOLEAN LiverpoolSetting(_In_z_ PCWSTR Name, _Out_ ULONG* Value)
{
    static const PCWSTR closed[] = { L"CpuTune", L"DpmMode", L"BootLogo", L"LabDiagnostics" };
    static const WCHAR enable[] = L"Enable";
    ULONG i;

    // Stage 2, the full table: the gates of upstream's full table that a Liverpool device runs with, and nothing
    // more. GPU virtual addressing and the paging node (on SDMA0, liverpool_wddm.c); the present as a CPU copy into
    // the firmware's scan-out (no flip, no display register); 4 KiB mappings. Every other gate stays closed.
    static const struct { PCWSTR Name; ULONG Value; } full[] = {
        { L"EnableGpuVa", 1 }, { L"EnablePagingNode", 1 }, { L"EnablePresentBlit", 1 }, { L"LargePages", 0 },
        // Variable memory (a carve-out of 256 MiB to 2 GiB): a VRAM-heap allocation that is not a scan-out may also
        // live in system memory, second in its preference order. Closed, a full local segment refused the
        // allocation and the UMD's caller crashed (d3d11mem.exe with Ps4GpuVramLimitMB 256, 2026-12-02).
        { L"EnableSharedResidency", 1 },
        // The room for it: the OS aperture, 896 MiB of the 1 GiB GART (384 MiB when the value is absent).
        { L"ApertureSegmentMegabytes", 896 },
        // GDI hardware acceleration: the gfx700 GDI kernels (gdi_kernels_gfx7.generated.h) and the GCN2 copy packets
        // (gfx_copy.c) run on Liverpool; the capability still needs the GPU desktop route (Bc250GdiHwAccelFeature).
        { L"EnableGdiHwAccel", 1 },
    };

    *Value = 0;
    if (LiverpoolFullTable())
        for (i = 0; i < RTL_NUMBER_OF(full); i++)
            if (wcscmp(Name, full[i].Name) == 0) { *Value = full[i].Value; return TRUE; }
    for (i = 0; i < RTL_NUMBER_OF(enable) - 1; i++) if (Name[i] != enable[i]) break;
    if (i == RTL_NUMBER_OF(enable) - 1) return TRUE;
    for (i = 0; i < RTL_NUMBER_OF(closed); i++) if (wcscmp(Name, closed[i]) == 0) return TRUE;
    return FALSE;
}

// ---- the read-only probe -------------------------------------------------------------------------------------

// DCE 8 and the interrupt controller, as byte offsets into BAR5. The names are those of the Linux headers
// (dce_8_0_d.h and oss_2_0_d.h give dword indices; cikd.h gives the same registers as byte offsets).
#define LVP_MC_VM_FB_LOCATION               (0x0809u * 4)
#define LVP_MC_VM_FB_OFFSET                 (0x081Au * 4)
#define LVP_IH_RB_CNTL                      (0x0F80u * 4)
#define LVP_IH_RB_RPTR                      (0x0F82u * 4)
#define LVP_IH_RB_WPTR                      (0x0F83u * 4)
#define LVP_IH_CNTL                         (0x0F86u * 4)
#define LVP_GRPH_ENABLE                     (0x1A00u * 4)
#define LVP_GRPH_CONTROL                    (0x1A01u * 4)
#define LVP_GRPH_PRIMARY_SURFACE_ADDRESS    (0x1A04u * 4)
#define LVP_GRPH_PITCH                      (0x1A06u * 4)
#define LVP_GRPH_PRIMARY_SURFACE_ADDRESS_HI (0x1A07u * 4)
#define LVP_GRPH_X_END                      (0x1A0Du * 4)
#define LVP_GRPH_Y_END                      (0x1A0Eu * 4)
#define LVP_VIEWPORT_SIZE                   (0x1B5Du * 4)
#define LVP_CRTC_H_TOTAL                    (0x1B80u * 4)
#define LVP_CRTC_H_BLANK_START_END          (0x1B81u * 4)
#define LVP_CRTC_V_TOTAL                    (0x1B87u * 4)
#define LVP_CRTC_V_BLANK_START_END          (0x1B8Du * 4)
#define LVP_CRTC_CONTROL                    (0x1B9Cu * 4)
#define LVP_CRTC_BLANK_CONTROL              (0x1B9Du * 4)
#define LVP_PROBE_BYTES                     0x8000u     // covers the highest offset above
#define LVP_IH_RB_ENABLE                    0x1u        // IH_RB_CNTL
#define LVP_IH_ENABLE_INTR                  0x1u        // IH_CNTL
#define LVP_BAR5_CONFIG_OFFSET              0x24u

// A level-triggered line that the GPU holds asserted and nobody acknowledges is an interrupt storm: this driver
// acknowledges nothing, because that is a register write. With a message-signalled interrupt there is no line to
// hold. 1 starts the device all the same (a build for a console on which the log has shown the line to be quiet).
#ifndef LIVERPOOL_ALLOW_LINE_IH
#define LIVERPOOL_ALLOW_LINE_IH 0
#endif

static ULONG ProbeRead(_In_ const UCHAR* Base, ULONG Offset)
{
    return READ_REGISTER_ULONG((PULONG)(ULONG_PTR)(Base + Offset));
}

// What Windows assigned: FALSE when there is no interrupt resource at all.
static BOOLEAN ProbeInterrupt(_In_ const BC250_DEVICE* Device, _Out_ BOOLEAN* Message)
{
    PCM_RESOURCE_LIST list = Device->DeviceInfo.TranslatedResourceList;
    BOOLEAN found = FALSE;
    ULONG i, j;

    *Message = FALSE;
    for (i = 0; list != NULL && i < list->Count; i++) {
        PCM_PARTIAL_RESOURCE_LIST partial = &list->List[i].PartialResourceList;
        for (j = 0; j < partial->Count; j++) {
            PCM_PARTIAL_RESOURCE_DESCRIPTOR d = &partial->PartialDescriptors[j];
            if (d->Type != CmResourceTypeInterrupt) continue;
            found = TRUE;
            *Message = (d->Flags & CM_RESOURCE_INTERRUPT_MESSAGE) != 0;
            GuardLog("liverpool: interrupt resource %s, flags 0x%X", *Message ? "message" : "line", (ULONG)d->Flags);
        }
    }
    if (!found) GuardLog("liverpool: no interrupt resource");
    return found;
}

// The register BAR by the rule of mmio.c: what configuration space says BAR5 holds must be a memory resource of
// the list PnP translated for this device.
static NTSTATUS ProbeFindBar(_In_ BC250_DEVICE* Device, _Out_ PHYSICAL_ADDRESS* Start, _Out_ ULONG* Bytes)
{
    PCM_RESOURCE_LIST list = Device->DeviceInfo.TranslatedResourceList;
    ULONG bar = 0, read = 0, i, j;
    NTSTATUS status;

    Start->QuadPart = 0;
    *Bytes = 0;
    status = Device->Dxgk.DxgkCbReadDeviceSpace(Device->Dxgk.DeviceHandle, DXGK_WHICHSPACE_CONFIG, &bar,
                                                LVP_BAR5_CONFIG_OFFSET, sizeof(bar), &read);
    if (!NT_SUCCESS(status) || read != sizeof(bar)) return NT_SUCCESS(status) ? STATUS_DEVICE_DATA_ERROR : status;
    if ((bar & 1) != 0 || (bar & ~0xFul) == 0) return STATUS_DEVICE_CONFIGURATION_ERROR;
    for (i = 0; list != NULL && i < list->Count; i++) {
        PCM_PARTIAL_RESOURCE_LIST partial = &list->List[i].PartialResourceList;
        for (j = 0; j < partial->Count; j++) {
            PCM_PARTIAL_RESOURCE_DESCRIPTOR d = &partial->PartialDescriptors[j];
            if (d->Type == CmResourceTypeMemory && d->u.Memory.Length >= LVP_PROBE_BYTES &&
                d->u.Memory.Start.HighPart == 0 && d->u.Memory.Start.LowPart == (bar & ~0xFul)) {
                *Start = d->u.Memory.Start;
                *Bytes = d->u.Memory.Length;
                return STATUS_SUCCESS;
            }
        }
    }
    return STATUS_DEVICE_CONFIGURATION_ERROR;
}

// Reads only, through a read-only mapping that does not outlive this function. It answers, in the log, the three
// questions a black screen raises first: is the CRTC the firmware lit still running, is it scanning out the
// surface dxgkrnl handed over, and can the GPU interrupt this driver. Only the last one can refuse the start.
// A probe that cannot find or map BAR5 says so and refuses nothing: the display path needs no register.
// The CRTC totals the probe read (read only), for the full table's inherited timing (LiverpoolStartFull).
static ULONG g_CrtcHTotal, g_CrtcVTotal;

static NTSTATUS LiverpoolProbe(_In_ BC250_DEVICE* Device, _Out_ PHYSICAL_ADDRESS* Bar, _Out_ ULONG* BarBytes,
                               _Out_ BOOLEAN* Message, _Out_ DXGK_DISPLAY_INFORMATION* Scanout)
{
    PHYSICAL_ADDRESS bar;
    const UCHAR* mmio;
    ULONG hTotal, vTotal, hBlank, vBlank, crtc, blank, enable, control, low, high, pitch, xEnd, yEnd, viewport;
    ULONG location, offset, ihRing, ihControl, ihRptr, ihWptr;
    ULONGLONG surface, vramMc, vramCpu, expected;
    BOOLEAN message = FALSE, interrupt;
    NTSTATUS status;

    Bar->QuadPart = 0;
    *BarBytes = 0;
    RtlZeroMemory(Scanout, sizeof(*Scanout));
    interrupt = ProbeInterrupt(Device, &message);
    *Message = interrupt && message;
    status = ProbeFindBar(Device, &bar, BarBytes);
    if (NT_SUCCESS(status)) *Bar = bar;
    if (!NT_SUCCESS(status)) {
        GuardLog("liverpool: probe skipped, BAR5 not identified 0x%08X", (ULONG)status);
        return STATUS_SUCCESS;
    }
    mmio = (const UCHAR*)MmMapIoSpaceEx(bar, LVP_PROBE_BYTES, PAGE_READONLY | PAGE_NOCACHE);
    if (mmio == NULL) {
        GuardLog("liverpool: probe skipped, BAR5 0x%llX not mapped", (ULONGLONG)bar.QuadPart);
        return STATUS_SUCCESS;
    }
    hTotal = ProbeRead(mmio, LVP_CRTC_H_TOTAL);
    vTotal = ProbeRead(mmio, LVP_CRTC_V_TOTAL);
    hBlank = ProbeRead(mmio, LVP_CRTC_H_BLANK_START_END);
    vBlank = ProbeRead(mmio, LVP_CRTC_V_BLANK_START_END);
    crtc = ProbeRead(mmio, LVP_CRTC_CONTROL);
    blank = ProbeRead(mmio, LVP_CRTC_BLANK_CONTROL);
    enable = ProbeRead(mmio, LVP_GRPH_ENABLE);
    control = ProbeRead(mmio, LVP_GRPH_CONTROL);
    low = ProbeRead(mmio, LVP_GRPH_PRIMARY_SURFACE_ADDRESS);
    high = ProbeRead(mmio, LVP_GRPH_PRIMARY_SURFACE_ADDRESS_HI);
    pitch = ProbeRead(mmio, LVP_GRPH_PITCH);
    xEnd = ProbeRead(mmio, LVP_GRPH_X_END);
    yEnd = ProbeRead(mmio, LVP_GRPH_Y_END);
    viewport = ProbeRead(mmio, LVP_VIEWPORT_SIZE);
    location = ProbeRead(mmio, LVP_MC_VM_FB_LOCATION);
    offset = ProbeRead(mmio, LVP_MC_VM_FB_OFFSET);
    ihRing = ProbeRead(mmio, LVP_IH_RB_CNTL);
    ihControl = ProbeRead(mmio, LVP_IH_CNTL);
    ihRptr = ProbeRead(mmio, LVP_IH_RB_RPTR);
    ihWptr = ProbeRead(mmio, LVP_IH_RB_WPTR);
    MmUnmapIoSpace((PVOID)(ULONG_PTR)mmio, LVP_PROBE_BYTES);

    g_CrtcHTotal = (hTotal & 0x1FFFu) + 1;
    g_CrtcVTotal = (vTotal & 0x1FFFu) + 1;
    GuardLog("liverpool: BAR5 0x%llX crtc total %lux%lu hblank 0x%08X vblank 0x%08X control 0x%08X blank 0x%08X",
             (ULONGLONG)bar.QuadPart, (hTotal & 0x1FFFu) + 1, (vTotal & 0x1FFFu) + 1, hBlank, vBlank, crtc, blank);
    GuardLog("liverpool: grph enable 0x%X control 0x%08X pitch %lu end %lux%lu viewport 0x%08X", enable, control,
             pitch, xEnd, yEnd, viewport);
    // The memory controller's view of the carve-out: MC address in 16 MiB units, CPU address in 4 MiB units.
    surface = ((ULONGLONG)high << 32) | (low & ~0xFFul);
    vramMc = (ULONGLONG)(location & 0xFFFFu) << 24;
    vramCpu = (ULONGLONG)offset << 22;
    expected = surface >= vramMc ? vramCpu + (surface - vramMc) : 0;
    GuardLog("liverpool: scan-out MC 0x%llX, VRAM MC 0x%llX at CPU 0x%llX: CPU 0x%llX, POST 0x%llX, %s", surface,
             vramMc, vramCpu, expected, (ULONGLONG)Device->Post.PhysicAddress.QuadPart,
             expected == (ULONGLONG)Device->Post.PhysicAddress.QuadPart ? "the POST framebuffer is on screen"
                                                                         : "NOT the POST framebuffer");
    GuardLog("liverpool: ih ring 0x%08X control 0x%08X rptr 0x%X wptr 0x%X", ihRing, ihControl, ihRptr, ihWptr);
    // What the hardware scans out, as a POST display: the CRTC runs unblanked, the primary surface is on, 32 bits a
    // pixel (GRPH_DEPTH 2), inside VRAM. Read only; liverpool.c uses it when dxgkrnl hands over no POST display.
    if (LvpScanoutPitch(crtc, blank, enable, control, pitch, xEnd, yEnd, expected) != 0) {
        Scanout->Width = xEnd;
        Scanout->Height = yEnd;
        Scanout->Pitch = LvpScanoutPitch(crtc, blank, enable, control, pitch, xEnd, yEnd, expected);
        Scanout->ColorFormat = D3DDDIFMT_X8R8G8B8;
        Scanout->PhysicAddress.QuadPart = (LONGLONG)expected;
        Scanout->TargetId = BC250_CHILD_UID;
    }
    if (interrupt && !message && (ihRing & LVP_IH_RB_ENABLE) && (ihControl & LVP_IH_ENABLE_INTR)) {
        GuardLog("liverpool: the GPU interrupt controller is enabled on a line interrupt nobody acknowledges");
#if LIVERPOOL_ALLOW_LINE_IH
        GuardLog("liverpool: started all the same, this image allows it");
#else
        return STATUS_DEVICE_HARDWARE_ERROR;
#endif
    }
    return STATUS_SUCCESS;
}

// ---- the confirmation of a start ------------------------------------------------------------------------------

#define LIVERPOOL_CONFIRM_SECONDS 60u
#define LIVERPOOL_CONFIRM_PRESENTS 32u

// One adapter owns this image (adapter_owner.c), and dxgkrnl serializes its presents against start and stop.
static ULONGLONG g_FirstPresent;
static ULONG g_Presents;
static BOOLEAN g_Confirmed;
static BOOLEAN g_PictureWanted;
static ULONG g_PictureDumps;
// On demand (test only): a change of the raw state value Ps4GpuPictureNow (any non-zero number; a test
// increments it) dumps the picture at the next present. Polled at most every 2 s, at PASSIVE_LEVEL. A value left
// from an earlier start differs from the 0 seen so far, so it dumps once more after the next start.
static ULONGLONG g_PictureNowPolled;
static ULONG g_PictureNowSeen;

void LiverpoolPresented(_Inout_ BC250_DEVICE* Device)
{
    ULONGLONG now;

    if (KeGetCurrentIrql() != PASSIVE_LEVEL) return;
    LiverpoolStagePresented(Device);
    // The picture check (wddm.c WddmLiverpoolPictureDump): at the first present 20 s and 90 s into the start, on the
    // full table, when the raw state value Ps4GpuPictureDump is not 0 (hwtest.py sets it).
    if (Device->FullWddm && g_PictureWanted && g_Presents != 0) {
        const ULONGLONG since = KeQueryInterruptTime() - g_FirstPresent;
        if ((g_PictureDumps == 0 && since > 200000000ull) || (g_PictureDumps == 1 && since > 900000000ull)) {
            g_PictureDumps++;
            WddmLiverpoolPictureDump(Device);
        }
    }
    if (Device->FullWddm && KeQueryInterruptTime() - g_PictureNowPolled > 20000000ull) {
        ULONG value = 0;
        g_PictureNowPolled = KeQueryInterruptTime();
        if (NT_SUCCESS(DriverStateRawNumber(L"Ps4GpuPictureNow", &value)) && value != 0 && value != g_PictureNowSeen) {
            g_PictureNowSeen = value;
            GuardLog("liverpool: picture on demand (Ps4GpuPictureNow %lu)", value);
            WddmLiverpoolPictureDump(Device);
        }
    }
    if (g_Confirmed) return;
    now = KeQueryInterruptTime();
    if (g_Presents == 0) g_FirstPresent = now;
    if (g_Presents < LIVERPOOL_CONFIRM_PRESENTS) g_Presents++;
    // 32 presents over 60 s, or, on a quiet desktop that presents only when something changes (the taskbar clock,
    // once a minute), any present 120 s after the first: a reboot of an idle full-table desktop within minutes of
    // the start must not read as a dead start (2026-12-02 02:59: the next boot fell back to display-only).
    if (now - g_FirstPresent < (ULONGLONG)LIVERPOOL_CONFIRM_SECONDS * 10000000ull) return;
    if (g_Presents < LIVERPOOL_CONFIRM_PRESENTS &&
        now - g_FirstPresent < 2ull * LIVERPOOL_CONFIRM_SECONDS * 10000000ull) return;
    // Once per start, whatever the registry answers: a failed write leaves the count, which is the safe side.
    g_Confirmed = TRUE;
    GuardLog("liverpool: presents for %u s, confirming this start 0x%08X", LIVERPOOL_CONFIRM_SECONDS,
             (ULONG)GuardConfirmStartDurable());
    LiverpoolStageConfirm(Device);
    InteropStartConfirmed(Device);
}

// ---- the device life cycle ------------------------------------------------------------------------------------

// Stage 2: upstream's WddmStart on top of the engines stage 1 brought up (levels 1 to 7 ran just before). The VRAM
// geometry is the memory controller's, as level 1 read it. The display stays the firmware's scan-out: Device->Mmio
// stays NULL, so every register helper of upstream's display code refuses, and no flip is enabled (the present is
// the CPU copy, EnablePresentBlit). The chip-facing calls of WddmStart come to liverpool_wddm.c.
static NTSTATUS LiverpoolStartFull(_Inout_ BC250_DEVICE* Device, BOOLEAN Message)
{
    LVP_HW* hw = (LVP_HW*)Device->LiverpoolHw;
    NTSTATUS status;

    if (hw == NULL || hw->Reached < 7 || !hw->IhEnabled) {
        GuardLog("liverpool: full table: FAIL, stage 1 reached level %lu, 7 needed", hw != NULL ? hw->Reached : 0ul);
        return STATUS_DEVICE_NOT_READY;
    }
    Device->InterruptIsMessage = Message;
    Device->VramPhysical.QuadPart = (LONGLONG)hw->VramCpu;
    Device->VramMcBase = hw->VramMc;
    Device->VramLength = hw->VramBytes;
    Device->VramEnabled = TRUE;
    // VidMm writes page tables by CPU into its table segment in VRAM (vidmm.c, CPU_VIRTUAL updates of the paging
    // process); without this its writer is closed and the first UPDATE_PAGE_TABLE fails, which dxgkrnl answers with
    // bugcheck 0x10E (seen on the console). VRAM is the carve-out, plain memory, no register.
    Device->VramWriteEnabled = TRUE;
    WddmLevelStart(Device);
    GuardLog("liverpool: full table: VRAM CPU 0x%llX MC 0x%llX %llu MiB; display writes impossible: Mmio %p dcn %u flip %u",
             (ULONGLONG)Device->VramPhysical.QuadPart, Device->VramMcBase, Device->VramLength >> 20, (PVOID)Device->Mmio,
             (UINT)Device->DcnWriteEnabled, (UINT)Device->VidPnFlipEnabled);
    if (Device->Mmio != NULL || Device->DcnWriteEnabled || Device->VidPnFlipEnabled || Device->MmioWriteEnabled)
        return STATUS_INVALID_DEVICE_STATE;     // the guarantee above, checked rather than assumed
    // The full table must name the real timing of the mode it keeps (dxgkrnl refuses unspecified frequencies there:
    // EnumVidPnCofuncModality failed with STATUS_GRAPHICS_INVALID_FREQUENCY on the console). The firmware (Ps4Pkg's
    // GOP) sets CEA-861 VIC 16, 1920x1080 in 2200x1125 at 148.5 MHz; the CRTC totals read above confirm it.
    if (Device->Post.Width == 1920 && Device->Post.Height == 1080 && g_CrtcHTotal == 2200 && g_CrtcVTotal == 1125) {
        D3DKMDT_VIDEO_SIGNAL_INFO* signal = &Device->InheritedSignal;
        RtlZeroMemory(signal, sizeof(*signal));
        signal->VideoStandard = D3DKMDT_VSS_OTHER;
        signal->ActiveSize.cx = 1920;
        signal->ActiveSize.cy = 1080;
        signal->TotalSize.cx = 2200;
        signal->TotalSize.cy = 1125;
        signal->PixelRate = 148500000;
        signal->HSyncFreq.Numerator = 148500000;
        signal->HSyncFreq.Denominator = 2200;
        signal->VSyncFreq.Numerator = 148500000;
        signal->VSyncFreq.Denominator = 2200 * 1125;
        signal->ScanLineOrdering = D3DDDI_VSSLO_PROGRESSIVE;
        Device->InheritedSignalValid = TRUE;
        GuardLog("liverpool: full table: inherited timing 1920x1080 in 2200x1125 at 148.5 MHz (CEA-861 VIC 16)");
    } else {
        GuardLog("liverpool: full table: FAIL, scan-out %lux%lu in %lux%lu is not the timing this driver knows",
                 Device->Post.Width, Device->Post.Height, g_CrtcHTotal, g_CrtcVTotal);
        return STATUS_GRAPHICS_INVALID_FREQUENCY;
    }
    // UVD before WddmStart: WddmStart exposes it as node 2 (VIDEO_DECODE) only when it runs (docs/uvd-video-node.md).
    if (Device->LiverpoolHw != NULL) LiverpoolUvdTry((LVP_HW*)Device->LiverpoolHw);
    GuardStartStep(L"WddmStart");
    status = WddmStart(Device);
    GuardLog("liverpool: full table: WddmStart 0x%08X, full %u", (ULONG)status, (UINT)Device->FullWddm);
    if (NT_SUCCESS(status) && !Device->FullWddm) status = STATUS_DEVICE_CONFIGURATION_ERROR;
    return status;
}

NTSTATUS LiverpoolStartDevice(_Inout_ BC250_DEVICE* Device, _In_ PDXGK_START_INFO StartInfo,
                              _In_ PDXGKRNL_INTERFACE Interface, _Out_ PULONG Sources, _Out_ PULONG Children)
{
    ULONG pci = 0, bytes = 0, barBytes = 0;
    PHYSICAL_ADDRESS bar;
    BOOLEAN message = FALSE;
    DXGK_DISPLAY_INFORMATION scanout;
    NTSTATUS status, probeStatus;

    // The durable state first, as on the BC-250: nothing below may run on an unpublished generation (pnp.c).
    status = DriverStateActivateDevice(Device->PhysicalDeviceObject);
    if (!NT_SUCCESS(status)) {
        GuardLog("liverpool: start refused, state activation 0x%08X", (ULONG)status);
        return status;
    }
    GuardStage(StageStartEnter);
    GuardLogKeepEpisode(L"start");
    GuardRecordStartAttempt();
    // Stage 1: what Ps4GpuStage asks for and whether an earlier attempt at it died (liverpool_hw.c). Before the
    // guard, because the first start after such a death takes the dead start's count back.
    LiverpoolStagePrepare(Device);
    // The boot-loop guard, durable: counted and flushed before the first thing that could take the machine down.
    status = GuardCheckAndCountStart(TRUE);
    if (!NT_SUCCESS(status)) {
        // A refused start would leave the console with no display at all. Stage 0 is the safe state the guard
        // exists for: no engine, no register written. The stage request is dropped for this start, the count
        // starts over, and the start goes on as stage 0. On the full table (which DriverEntry only takes with a
        // count of 0) there is no stage 0; it starts as it is, once, and the record keeps the next load off it.
        LiverpoolStageStop(Device);
        GuardStage(StageRefusedByGuard);
        GuardLog("liverpool: guard refused the start (0x%08X): count reset, this start runs as stage 0", (ULONG)status);
        GuardResetUnconfirmedStarts();
        status = GuardCheckAndCountStart(TRUE);
        if (!NT_SUCCESS(status)) GuardLog("liverpool: guard still refuses (0x%08X), starting regardless", (ULONG)status);
        status = STATUS_SUCCESS;
    }
    GuardStage(StageStartGuardPassed);

    Device->StopDone = FALSE;
    Device->Started = FALSE;
    Device->SourceVisible = FALSE;
    Device->ModeActive = FALSE;
    Device->CommitSeen = Device->PresentSeen = FALSE;
    Device->InheritedSignalValid = FALSE;
    // No startup hold: SetVidPnSourceVisibility then takes its no-MMIO branch, which blanks by clearing the
    // framebuffer and unblanks by doing nothing (display.c SetVisibilityCore).
    InterlockedExchange(&Device->StartVisibilityPending, 0);
    Device->DisplayReservationEnd = 0;
    Device->RuntimeFramebufferLength = 0;
    Device->RuntimePostValid = 0;
    Device->RuntimeDisplayChanged = 0;
    Device->DisplayStart = BC250_DISPLAY_START_UNKNOWN;
    Device->ColdScanoutBytes = 0;
    Device->FirmwarePipesHeld = 0;
    // The conditions every register helper of this driver refuses under. Nothing in this file changes them.
    Device->Mmio = NULL;
    Device->MmioWriteEnabled = FALSE;
    Device->DcnWriteEnabled = FALSE;
    Device->VidPnFlipEnabled = FALSE;
    Device->VramEnabled = FALSE;
    Device->VramWriteEnabled = FALSE;
    Device->FullWddm = FALSE;
    g_FirstPresent = 0;
    g_Presents = 0;
    g_PictureDumps = 0;
    {
        // A raw value of the state's Data key, like Ps4GpuFullTableArm: not a catalog setting (test only).
        ULONG picture = 0;
        g_PictureWanted = NT_SUCCESS(DriverStateRawNumber(L"Ps4GpuPictureDump", &picture)) && picture != 0;
    }
    g_Confirmed = FALSE;
    ConnectorChildBegin(Device);
    StartHealthBegin(Device, FALSE);

    Device->StartInfo = *StartInfo;
    RtlZeroMemory(&Device->Dxgk, sizeof(Device->Dxgk));
    RtlCopyMemory(&Device->Dxgk, Interface, min((SIZE_T)Interface->Size, sizeof(Device->Dxgk)));

    GuardStartStep(L"DxgkCbGetDeviceInformation");
    status = Device->Dxgk.DxgkCbGetDeviceInformation(Device->Dxgk.DeviceHandle, &Device->DeviceInfo);
    if (!NT_SUCCESS(status)) goto failed;
    GuardStage(StageStartDeviceInfo);

    GuardStartStep(L"LiverpoolIdentity");
    status = Device->Dxgk.DxgkCbReadDeviceSpace(Device->Dxgk.DeviceHandle, DXGK_WHICHSPACE_CONFIG, &pci, 0, sizeof(pci),
                                                &bytes);
    Device->PciId = NT_SUCCESS(status) && bytes == sizeof(pci) ? pci : 0;
    GuardLog("liverpool: PCI %04lX:%04lX, read 0x%08X", Device->PciId & 0xFFFFu, Device->PciId >> 16, (ULONG)status);
    if (Device->PciId != LIVERPOOL_PCI_ID) {
        GuardLog("liverpool: this image starts 1002:9923 only");
        status = STATUS_NOT_SUPPORTED;
        goto failed;
    }

    GuardStartStep(L"AcquirePostDisplayOwnership");
    status = Device->Dxgk.DxgkCbAcquirePostDisplayOwnership(Device->Dxgk.DeviceHandle, &Device->Post);
    GuardStartStep(L"PostDisplayGeometry");
    GuardLog("post display acquired status 0x%08X %ux%u pitch %u format %u address %llX target %u", status,
             Device->Post.Width, Device->Post.Height, Device->Post.Pitch, (ULONG)Device->Post.ColorFormat,
             (ULONGLONG)Device->Post.PhysicAddress.QuadPart, Device->Post.TargetId);
    // The read-only look at the display engine first: it also says what is on screen when dxgkrnl has no POST
    // display to hand over (after a full-table run, or any owner that did not hand it back).
    GuardStartStep(L"LiverpoolProbe");
    probeStatus = LiverpoolProbe(Device, &bar, &barBytes, &message, &scanout);
    if (Device->Post.Width == 0 || Device->Post.Height == 0 || Device->Post.PhysicAddress.QuadPart == 0) {
        if (scanout.Width != 0) {
            Device->Post = scanout;
            status = STATUS_SUCCESS;
            GuardLog("liverpool: no POST display from dxgkrnl; the hardware scans out %lux%lu pitch %lu at 0x%llX: "
                     "inherited from the display engine", scanout.Width, scanout.Height, scanout.Pitch,
                     (ULONGLONG)scanout.PhysicAddress.QuadPart);
        } else GuardLog("liverpool: no POST display from dxgkrnl, and the display engine scans out nothing usable");
    }
    Device->DisplayStart = Bc250DisplayStartClassify(status, Device->Post.Width, Device->Post.Height,
                                                     Device->Post.Pitch, (ULONGLONG)Device->Post.PhysicAddress.QuadPart);
    GuardStartDisplay(Device->DisplayStart);
    if (Device->DisplayStart != BC250_DISPLAY_START_INHERITED) {
        // Stage 0 lights nothing. Without the firmware's display there is nothing it could show.
        RtlZeroMemory(&Device->Post, sizeof(Device->Post));
        GuardLog("liverpool: no firmware display handed over, nothing to inherit");
        status = STATUS_GRAPHICS_NO_ACTIVE_VIDPN;
        goto failed;
    }
    GuardStage(StageStartPostDisplayAcquired);

    GuardStartStep(L"DisplayMapFramebuffer");
    status = DisplayMapFramebuffer(Device);
    if (!NT_SUCCESS(status)) goto failed;
    GuardLog("liverpool: framebuffer mapped %s, %llu bytes",
             Device->FramebufferCacheProtect == PAGE_WRITECOMBINE ? "write combined" : "uncached",
             (ULONGLONG)Device->FramebufferLength);
    GuardStage(StageStartFramebufferMapped);

    status = probeStatus;
    if (!NT_SUCCESS(status)) goto failed;

    // The one mode: the POST geometry with unspecified frequencies, the display-only form (FullWddm is FALSE, so
    // this reads no register), and modeset.c's software state for it: one source mode, identity, no EDID.
    GuardStartStep(L"DisplayPrepareInheritedTiming");
    status = DisplayPrepareInheritedTiming(Device);
    if (!NT_SUCCESS(status)) goto failed;
    ModesetStart(Device);
    // Stage 1, when asked for: the engines behind the display. It cannot fail the start; whatever it could not
    // bring up is taken down again and the device starts as it does at stage 0 (liverpool_hw.c).
    GuardStartStep(L"LiverpoolStage");
    LiverpoolStageRun(Device, bar, barBytes, message);
    GuardStage(StageStartMmioDone);
    if (LiverpoolFullTable()) {
        status = LiverpoolStartFull(Device, message);
        if (!NT_SUCCESS(status)) goto failed;
    }

    InterlockedExchange(&Device->RetainedPowerPhase, BC250_POWER_ACTIVE);
    Device->Started = TRUE;
    *Sources = 1;
    *Children = 1;
    GuardStage(StageStartDone);
    GuardRecordStartStarted();
    if (Device->FullWddm) {
        GuardLog("liverpool: started, FULL WDDM TABLE, paging node on SDMA0, presents by page flip (copies on SDMA1)");
        // What Windows shows as the adapter's memory (HardwareInformation.*): the carve-out. Without it the adapter
        // reported 0 MiB (Win32_VideoController.AdapterRAM), and programs that size themselves by it see no memory.
        HardwareInfoWrite(Device, NULL, 0);
    } else
    GuardLog("liverpool: started, display-only, %s", Device->LiverpoolHw != NULL && ((LVP_HW*)Device->LiverpoolHw)->Reached != 0 ?
             "stage 1 engines behind it" : "no register written");
    return STATUS_SUCCESS;

failed:
    GuardLog("liverpool: start failing 0x%08X", (ULONG)status);
    LiverpoolFullTableDisarm();         // a failed full-table start never repeats itself on the next load
    GuardStartFailureMark();
    (void)LiverpoolStopDevice(Device);
    StartHealthClose(Device);
    GuardStage(StageStartFailed);
    GuardRecordStartFailed(status);
    return status;
}

NTSTATUS LiverpoolStopDevice(_Inout_ BC250_DEVICE* Device)
{
    BOOLEAN wasStarted;

    if (Device->StopDone) return STATUS_SUCCESS;
    wasStarted = Device->Started;
    GuardRecordStopBegin(Device);
    GuardStage(StageStopEnter);
    GuardLogKeepEpisode(L"stop");
    // Stage 2 first: upstream's WddmStop drains the paging node and frees the table's state, then the paging node
    // itself goes. The engines of stage 1 next, halted in the reverse of their start, then the display's own state.
    // The display registers are not part of any of it.
    LiverpoolFlipToFirmware(Device);    // the page flip's one register goes back before the primary's memory does
    if (Device->Wddm != NULL) WddmStop(Device);
    if (Device->LiverpoolHw != NULL) LiverpoolUvdShutdown((LVP_HW*)Device->LiverpoolHw);
    if (Device->Gfx != NULL) GfxLiverpoolStop(Device);
    Device->FullWddm = FALSE;
    LiverpoolStageStop(Device);
    Device->InheritedSignalValid = FALSE;
    Device->SystemDisplayReady = FALSE;
    // Nothing of the display was changed, so there is nothing to restore for the next owner.
    Device->PostDisplayStopAttempted = TRUE;
    Device->PostDisplayStopStatus = STATUS_SUCCESS;
    Device->Started = FALSE;
    Device->ModeActive = FALSE;
    Device->SourceVisible = FALSE;
    Device->CommitSeen = FALSE;
    Device->PresentSeen = FALSE;
    DisplayUnmapFramebuffer(Device);
    Device->StopDone = TRUE;
    if (wasStarted) GuardReleaseStart();
    GuardStage(StageStopDone);
    GuardRecordStopDone();
    GuardLogKeep();
    return STATUS_SUCCESS;
}

// The screen is kept: the next owner (Basic Display after an uninstall, this driver after a restart of the
// device) continues on the framebuffer the firmware set up, which is still what the CRTC scans out.
NTSTATUS LiverpoolStopAndRelease(_Inout_ BC250_DEVICE* Device, _Out_ PDXGK_DISPLAY_INFORMATION DisplayInfo)
{
    // Whatever table ran (display-only or full), the firmware's scan-out was never moved: hand it back whenever this
    // start knew it, so that the next owner (and this driver's next start) gets a POST display from dxgkrnl.
    const BOOLEAN inherited = Device->DisplayStart == BC250_DISPLAY_START_INHERITED && Device->Post.Width != 0 &&
                              Device->Post.PhysicAddress.QuadPart != 0;

    RtlZeroMemory(DisplayInfo, sizeof(*DisplayInfo));
    GuardLog("liverpool: post-display release, started %u", (UINT)Device->Started);
    // WDDM 1.2: the surface on screen is black when the next owner takes it.
    if (Device->Framebuffer != NULL && Device->FramebufferLength != 0)
        RtlZeroMemory(Device->Framebuffer, Device->FramebufferLength);
    (void)LiverpoolStopDevice(Device);
    if (!inherited) return STATUS_NOT_SUPPORTED;
    *DisplayInfo = Device->Post;
    DisplayInfo->TargetId = BC250_CHILD_UID;
    return STATUS_SUCCESS;
}

// What AddDevice set up, and nothing of the subsystems that a Liverpool start never started.
void LiverpoolRemoveDevice(_Inout_ BC250_DEVICE* Device)
{
    (void)LiverpoolStopDevice(Device);
    LiverpoolStageRemove(Device);
    StartHealthRemove(Device);
    InteropRemove(Device);
    DisplayUnmapFramebuffer(Device);
}

// Every power state keeps the firmware's scan-out, which needs nothing from this driver. The engines of stage 1 do
// not survive a device power-down and this stage has no resume for them, so the adapter leaving D0 is an orderly
// end for them: halted, GART as found, crash record cleared. They come back with the next device start.
NTSTATUS LiverpoolSetPowerState(_Inout_ BC250_DEVICE* Device, ULONG DeviceUid, DEVICE_POWER_STATE State)
{
    // Stage 2: the table's own state lives on the engines; they stay up (the chip keeps its power on this console,
    // nothing here would bring them back). Said, so that a later fault can be laid next to it.
    if (Device->FullWddm) {
        GuardLog("liverpool: full table: power state %d for 0x%X, engines kept", (int)State, DeviceUid);
        return STATUS_SUCCESS;
    }
    if (DeviceUid == DISPLAY_ADAPTER_HW_ID && State != PowerDeviceD0 && KeGetCurrentIrql() == PASSIVE_LEVEL)
        LiverpoolStageStop(Device);
    return STATUS_SUCCESS;
}
