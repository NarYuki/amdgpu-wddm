// SPDX-License-Identifier: MIT
// Liverpool (PS4) chip layer of the ps4gpu port. Derived in part from the MIT-licensed Linux amdgpu driver
// (Copyright Advanced Micro Devices, Inc.); usable outside the PolyForm-NC tree it is compiled into.
// PlayStation 4 "Liverpool", stage 1: BAR5, GPU-visible memory, rings, and the sequence of levels with its
// unwind and its crash record. liverpool_hw.h names the other files.
//
// The levels are cumulative and come from one REG_DWORD, Ps4GpuStage, in the driver's software key (the key an
// INF's HKR,, writes; set-stage.cmd on the console changes it). 0, absent or unreadable is stage 0: this file then
// allocates nothing, maps nothing and reads nothing.
//   1  map BAR5 read/write; verify the memory controller's state, reads only          (liverpool_gmc.c)
//   2  enable the GART for VMID 0, table in the last 16 MiB of VRAM                   (liverpool_gmc.c)
//   3  program and enable the interrupt ring                                          (liverpool_ih.c)
//   4  load the RLC and CP microcode, start both, GFX ring test, fence by interrupt   (liverpool_gfx.c)
//   5  load the SDMA microcode, start both engines, ring tests                        (liverpool_sdma.c)
// That is the order of Linux's IP blocks for this chip. A level that fails says FAIL with the registers that
// matter, everything this start brought up is taken down again in reverse order, and the device starts as the
// stage 0 display driver. The display path never depends on any of it.
//
// The crash record. A level that hangs the machine or bugchecks would do so at every boot. So before the first
// access of level 1 the start writes and flushes "level N is being tried" into the driver's persistent state (the
// key the boot-loop guard counts in, guard.c), together with the arm value of the request. The record goes away
// when the start is confirmed healthy (liverpool.c, 60 s of presents) or stopped in an orderly way. A start that
// finds the record of the same arm value knows that attempt died: it runs at stage 0, and it stays at stage 0 at
// every later start until set-stage.cmd writes a new arm value. The first start after such a death also clears
// the boot-loop guard's count, because the death is accounted for here and must not add up to a refused start.
#include "bc250kmd.h"
#include "state_kernel.h"
#include "liverpool_hw.h"
#include <intrin.h>

#define LVP_VALUE_STAGE      L"Ps4GpuStage"
#define LVP_VALUE_ARM        L"Ps4GpuStageArm"
#define LVP_VALUE_TRYING     L"Ps4GpuStageTrying"
#define LVP_VALUE_TRYING_ARM L"Ps4GpuStageTryingArm"
#define LVP_VALUE_FULL_ARM   L"Ps4GpuFullTableArm"
// 0 while the full WDDM table has no Liverpool implementation behind it: the table is then armed, decided and
// logged exactly as it will be, and the load stays on the display-only table.
#ifndef LVP_FULL_TABLE_BUILT
#define LVP_FULL_TABLE_BUILT 1
#endif
#define LVP_MMIO_MIN_BYTES   0x40000u       // GRBM_GFX_INDEX is at byte 0x30800

// ---- BAR5 ------------------------------------------------------------------------------------------------------

ULONG LvpRead(_In_ LVP_HW* Hw, ULONG Reg);

// The video decoder (UVD), read only: is it still powered and clocked when Windows starts? Linux on the PS4 brings
// UVD up only on top of the state Orbis left (it programs no UVD clock or power, cik.c cik_set_uvd_clocks), and only
// on CPU revisions above 0x710F2F (amdgpu_vce_is_native). Reads only; nothing here changes the hardware.
// Registers (uvd_5_0_d.h / oss_2_0_d.h dword indices): SRBM_STATUS 0x394 (bit 19 UVD busy), SRBM_SOFT_RESET 0x398
// (bit 18 UVD), UVD_STATUS 0x3DAF, UVD_VCPU_CNTL 0x3D98 (bit 9 clock enable), UVD_SOFT_RESET 0x3DA0, UVD_LMI_STATUS
// 0x3D67, UVD_RBC_RB_CNTL 0x3DA9, UVD_CGC_CTRL 0x3D2C, UVD_CGC_GATE 0x3D2A, UVD_MASTINT_EN 0x3D40, UVD_PGFSM_CONFIG 0x38C0.
static void LvpUvdProbe(_In_ LVP_HW* Hw)
{
    int cpu[4];
    __cpuid(cpu, 1);
    GuardLog("liverpool: uvd probe: cpu rev 0x%08X (%s), SRBM_STATUS 0x%08X SRBM_SOFT_RESET 0x%08X STATUS 0x%08X",
             (ULONG)cpu[0], ((ULONG)cpu[0] & 0xFFFFFF00u) == 0x710F00u && (ULONG)cpu[0] > 0x710F2Fu ? "native UVD" : "not native",
             LvpRead(Hw, 0x394), LvpRead(Hw, 0x398), LvpRead(Hw, 0x3DAF));
    GuardLog("liverpool: uvd probe: VCPU_CNTL 0x%08X SOFT_RESET 0x%08X LMI_STATUS 0x%08X RB_CNTL 0x%08X",
             LvpRead(Hw, 0x3D98), LvpRead(Hw, 0x3DA0), LvpRead(Hw, 0x3D67), LvpRead(Hw, 0x3DA9));
    GuardLog("liverpool: uvd probe: CGC_CTRL 0x%08X CGC_GATE 0x%08X MASTINT_EN 0x%08X PGFSM 0x%08X",
             LvpRead(Hw, 0x3D2C), LvpRead(Hw, 0x3D2A), LvpRead(Hw, 0x3D40), LvpRead(Hw, 0x38C0));
}

ULONG LvpRead(_In_ LVP_HW* Hw, ULONG Reg)
{
    if (Hw->Mmio == NULL || (ULONGLONG)Reg * 4 + 4 > Hw->MmioBytes) {
        InterlockedIncrement(&Hw->OutOfRange);
        return 0xFFFFFFFFu;
    }
    return READ_REGISTER_ULONG((PULONG)(ULONG_PTR)(Hw->Mmio + (SIZE_T)Reg * 4));
}

void LvpWrite(_In_ LVP_HW* Hw, ULONG Reg, ULONG Value)
{
    if (Hw->Mmio == NULL || (ULONGLONG)Reg * 4 + 4 > Hw->MmioBytes) {
        InterlockedIncrement(&Hw->OutOfRange);
        return;
    }
    // Counted, not logged: this is called at every IRQL, and a refusal is a bug of this driver that the level
    // sequence reports once at its end.
    if (!LvpWriteAllowed(Reg)) {
        InterlockedIncrement(&Hw->WritesRefused);
        return;
    }
    WRITE_REGISTER_ULONG((PULONG)(ULONG_PTR)(Hw->Mmio + (SIZE_T)Reg * 4), Value);
}

BOOLEAN LvpWait(_In_ LVP_HW* Hw, ULONG Reg, ULONG Mask, ULONG Value)
{
    ULONG waited;
    for (waited = 0; waited < LVP_POLL_US; waited += 10) {
        if ((LvpRead(Hw, Reg) & Mask) == Value) return TRUE;
        KeStallExecutionProcessor(10);
    }
    return (LvpRead(Hw, Reg) & Mask) == Value;
}

// ---- memory the GPU sees -----------------------------------------------------------------------------------------

NTSTATUS LvpMemAllocate(_Out_ LVP_MEM* Mem, ULONG Bytes)
{
    PHYSICAL_ADDRESS low, high, boundary;

    RtlZeroMemory(Mem, sizeof(*Mem));
    Bytes = (Bytes + LVP_GPU_PAGE_SIZE - 1) & ~(LVP_GPU_PAGE_SIZE - 1);
    low.QuadPart = 0;
    high.QuadPart = (LONGLONG)(LVP_PTE_ADDR_MASK | 0xFFF);  // what a page table entry of this chip can name
    boundary.QuadPart = 0;
    // Ordinary cached memory: the GART entries carry SNOOPED (LVP_PTE_FLAGS_SYSTEM), as on Linux.
    Mem->Va = MmAllocateContiguousNodeMemory(Bytes, low, high, boundary, PAGE_READWRITE, MM_ANY_NODE_OK);
    if (Mem->Va == NULL) return STATUS_INSUFFICIENT_RESOURCES;
    RtlZeroMemory(Mem->Va, Bytes);
    Mem->Pa = MmGetPhysicalAddress(Mem->Va);
    Mem->Bytes = Bytes;
    return STATUS_SUCCESS;
}

void LvpMemFree(_Inout_ LVP_MEM* Mem)
{
    if (Mem->Va != NULL) MmFreeContiguousMemory(Mem->Va);
    RtlZeroMemory(Mem, sizeof(*Mem));
}

// ---- rings -------------------------------------------------------------------------------------------------------

NTSTATUS LvpRingCreate(_In_ LVP_HW* Hw, _Out_ LVP_RING* Ring, _In_z_ const char* Name, ULONG Bytes, ULONG AlignMask,
                       ULONG Nop)
{
    NTSTATUS status;

    RtlZeroMemory(Ring, sizeof(*Ring));
    Ring->Name = Name;
    status = LvpMemAllocate(&Ring->Mem, Bytes);
    if (NT_SUCCESS(status)) status = LvpGartMap(Hw, &Ring->Mem);
    if (!NT_SUCCESS(status)) {
        LvpMemFree(&Ring->Mem);
        return status;
    }
    Ring->Data = (volatile ULONG*)Ring->Mem.Va;
    KeInitializeSpinLock(&Ring->Lock);
    Ring->Dwords = Bytes / 4;
    Ring->AlignMask = AlignMask;
    Ring->Nop = Nop;
    LvpRingReset(Ring);
    return STATUS_SUCCESS;
}

void LvpRingDestroy(_In_ LVP_HW* Hw, _Inout_ LVP_RING* Ring)
{
    LvpGartUnmap(Hw, &Ring->Mem);
    LvpMemFree(&Ring->Mem);
    Ring->Data = NULL;
    Ring->Dwords = 0;
}

void LvpRingReset(_Inout_ LVP_RING* Ring)       // amdgpu_ring_clear_ring: all nops, pointers at 0
{
    ULONG i;
    for (i = 0; i < Ring->Dwords; i++) Ring->Data[i] = Ring->Nop;
    Ring->Wptr = 0;
}

BOOLEAN LvpRingSubmit(_In_ LVP_HW* Hw, _Inout_ LVP_RING* Ring, _In_reads_(Count) const ULONG* Dwords, ULONG Count)
{
    ULONG pad, i;
    KIRQL irql;

    if (Ring->Data == NULL) return FALSE;
    KeAcquireSpinLock(&Ring->Lock, &irql);
    pad = LvpRingPad(Ring->Wptr + Count, Ring->AlignMask);
    if (Count + pad > LvpRingFree(Ring->Wptr, Ring->GetRptr(Hw, Ring), Ring->Dwords)) {
        KeReleaseSpinLock(&Ring->Lock, irql);
        return FALSE;
    }
    for (i = 0; i < Count; i++) Ring->Data[(Ring->Wptr + i) & (Ring->Dwords - 1)] = Dwords[i];
    for (i = 0; i < pad; i++) Ring->Data[(Ring->Wptr + Count + i) & (Ring->Dwords - 1)] = Ring->Nop;
    Ring->Wptr = (Ring->Wptr + Count + pad) & (Ring->Dwords - 1);
    KeMemoryBarrier();      // the ring contents before the pointer that makes the engine read them
    Ring->SetWptr(Hw, Ring);
    KeReleaseSpinLock(&Ring->Lock, irql);
    return TRUE;
}

volatile LONG g_LiverpoolVramLimitMb;   // Ps4GpuVramLimitMB (driver key): variable-memory test limit of the local segment
volatile LONG g_LiverpoolPageFlip = 1;   // Ps4GpuPageFlip 0: show flips by the copy into the firmware's surface, as before
volatile LONG g_LiverpoolSubWindowCopy = 1;  // Ps4GpuSubWindowCopy 0: rectangle copies row by row, as before
volatile LONG g_LiverpoolPerfLog;       // Ps4GpuPerfLog: the periodic counter lines (LiverpoolFullReport, WddmLiverpoolFlipReport)

// ---- the registry ------------------------------------------------------------------------------------------------

static NTSTATUS ReadValue(HANDLE Key, PCWSTR Name, _Out_ ULONG* Value)
{
    union { KEY_VALUE_PARTIAL_INFORMATION Info; UCHAR Bytes[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + sizeof(ULONG)]; } buffer;
    UNICODE_STRING name;
    ULONG length = 0;
    NTSTATUS status;

    *Value = 0;
    RtlInitUnicodeString(&name, Name);
    status = ZwQueryValueKey(Key, &name, KeyValuePartialInformation, &buffer.Info, sizeof(buffer), &length);
    if (!NT_SUCCESS(status)) return status;
    if (buffer.Info.Type != REG_DWORD || buffer.Info.DataLength != sizeof(ULONG)) return STATUS_OBJECT_TYPE_MISMATCH;
    RtlCopyMemory(Value, buffer.Info.Data, sizeof(ULONG));
    return STATUS_SUCCESS;
}

static NTSTATUS WriteValue(HANDLE Key, PCWSTR Name, ULONG Value)
{
    UNICODE_STRING name;
    RtlInitUnicodeString(&name, Name);
    return ZwSetValueKey(Key, &name, 0, REG_DWORD, &Value, sizeof(Value));
}

static void DeleteValue(HANDLE Key, PCWSTR Name)
{
    UNICODE_STRING name;
    RtlInitUnicodeString(&name, Name);
    (void)ZwDeleteValueKey(Key, &name);
}

// The request: the driver's software key, read only.
static void ReadRequest(_In_ BC250_DEVICE* Device, _Out_ ULONG* Level, _Out_ ULONG* Arm)
{
    HANDLE key = NULL;
    NTSTATUS status, levelStatus = STATUS_UNSUCCESSFUL;

    *Level = *Arm = 0;
    status = IoOpenDeviceRegistryKey(Device->PhysicalDeviceObject, PLUGPLAY_REGKEY_DRIVER, KEY_QUERY_VALUE, &key);
    if (NT_SUCCESS(status)) {
        levelStatus = ReadValue(key, LVP_VALUE_STAGE, Level);
        (void)ReadValue(key, LVP_VALUE_ARM, Arm);
        ZwClose(key);
    }
    if (!NT_SUCCESS(levelStatus)) *Level = 0;
    GuardLog("liverpool: stage: Ps4GpuStage %lu arm 0x%08X (key 0x%08X value 0x%08X)", *Level, *Arm, (ULONG)status,
             (ULONG)levelStatus);
}

static NTSTATUS RecordWrite(ULONG Level, ULONG Arm)
{
    HANDLE key;
    NTSTATUS status = DriverStateOpenData(&key);

    if (!NT_SUCCESS(status)) return status;
    status = WriteValue(key, LVP_VALUE_TRYING_ARM, Arm);
    if (NT_SUCCESS(status)) status = WriteValue(key, LVP_VALUE_TRYING, Level);
    if (NT_SUCCESS(status)) status = ZwFlushKey(key);       // on the disk before the level it names runs
    ZwClose(key);
    return status;
}

static void RecordClear(void)
{
    HANDLE key;
    NTSTATUS status = DriverStateOpenData(&key);

    if (!NT_SUCCESS(status)) return;
    DeleteValue(key, LVP_VALUE_TRYING);
    DeleteValue(key, LVP_VALUE_TRYING_ARM);
    (void)ZwFlushKey(key);
    ZwClose(key);
}

// Numbers of the PS4 port in the state's data key, outside the catalog (interop.c: InteropProven and its strikes).
NTSTATUS LiverpoolStateNumber(_In_z_ PCWSTR Name, _Out_ ULONG* Value)
{
    HANDLE key;
    NTSTATUS status = DriverStateOpenData(&key);

    *Value = 0;
    if (!NT_SUCCESS(status)) return status;
    status = ReadValue(key, Name, Value);
    ZwClose(key);
    return status;
}

NTSTATUS LiverpoolStateStore(_In_z_ PCWSTR Name, ULONG Value)
{
    HANDLE key;
    NTSTATUS status = DriverStateOpenData(&key);

    if (!NT_SUCCESS(status)) return status;
    status = WriteValue(key, Name, Value);
    if (NT_SUCCESS(status)) status = ZwFlushKey(key);
    ZwClose(key);
    return status;
}

void LiverpoolStateDelete(_In_z_ PCWSTR Name)
{
    HANDLE key;

    if (!NT_SUCCESS(DriverStateOpenData(&key))) return;
    DeleteValue(key, Name);
    (void)ZwFlushKey(key);
    ZwClose(key);
}

// ---- the DDI table -----------------------------------------------------------------------------------------------
//
// dxgkrnl gets its DDI table in DriverEntry, before any device and so before the software key with Ps4GpuStage can
// be read. Level 8 (LVP_STAGE_FULL_TABLE) therefore takes two loads. A start on the display-only table that finds
// level 8 requested writes the request's arm value as Ps4GpuFullTableArm into the persistent state and changes
// nothing else; the next DriverEntry reads it and takes the full table. A request below 8 removes the value again, so
// the load after that is back on the display-only table; install.ps1 removes it as well. The crash record is the one
// of the levels: a full-table start writes it before it touches anything, and a DriverEntry that finds it under the
// armed arm value stays on the display-only table, at every load, until set-stage.cmd arms a new attempt.
static BOOLEAN g_EntryFullTable;

// A full-table start that failed: the next driver load takes the display-only table, whatever is armed.
void LiverpoolFullTableDisarm(void)
{
    HANDLE key;
    if (!g_EntryFullTable || !NT_SUCCESS(DriverStateOpenData(&key))) return;
    DeleteValue(key, LVP_VALUE_FULL_ARM);
    (void)ZwFlushKey(key);
    ZwClose(key);
    GuardLog("liverpool: full table: disarmed, the next driver load is display-only");
}

BOOLEAN LiverpoolFullTable(void)
{
    return g_EntryFullTable;
}

BOOLEAN LiverpoolEntryFullTable(void)
{
    ULONG arm = 0, recordLevel = 0, recordArm = 0;
    const NTSTATUS armStatus = DriverStateRawNumber(LVP_VALUE_FULL_ARM, &arm);
    const BOOLEAN record = NT_SUCCESS(DriverStateRawNumber(LVP_VALUE_TRYING, &recordLevel)) &&
                           NT_SUCCESS(DriverStateRawNumber(LVP_VALUE_TRYING_ARM, &recordArm));
    const BOOLEAN wanted = (BOOLEAN)LvpEntryFullTable(NT_SUCCESS(armStatus), arm, record, recordArm);

    const ULONG unconfirmed = GuardUnconfirmedStartCount();
    g_EntryFullTable = wanted && LVP_FULL_TABLE_BUILT && unconfirmed == 0;
    if (wanted && unconfirmed != 0)
        GuardLog("liverpool: entry: %lu unconfirmed starts, full table not taken this load", unconfirmed);
    GuardLog("liverpool: entry: full table arm 0x%08X (0x%08X), crash record %s level 0x%lX arm 0x%08X: %s", arm,
             (ULONG)armStatus, record ? "present" : "absent", recordLevel, recordArm,
             g_EntryFullTable ? "FULL WDDM TABLE" :
             wanted ? "full table armed, but not built into this image: display-only table" :
             NT_SUCCESS(armStatus) ? "the armed attempt died: display-only table" : "display-only table");
    return g_EntryFullTable;
}

// A start on either table: keep Ps4GpuFullTableArm in step with the request. Returns the level the bring-up levels
// run at on the display-only table (level 8 runs none of them there).
static ULONG FullTableFollow(ULONG Requested, ULONG Arm)
{
    HANDLE key;
    ULONG armed = 0;
    NTSTATUS status;

    if (!NT_SUCCESS(DriverStateOpenData(&key))) return Requested >= LVP_STAGE_FULL_TABLE ? 0 : Requested;
    status = ReadValue(key, LVP_VALUE_FULL_ARM, &armed);
    if (Requested == LVP_STAGE_FULL_TABLE && (!NT_SUCCESS(status) || armed != Arm)) {
        status = WriteValue(key, LVP_VALUE_FULL_ARM, Arm);
        if (NT_SUCCESS(status)) status = ZwFlushKey(key);
        GuardLog("liverpool: stage: level 8 requested: full table armed for the next driver load (arm 0x%08X, 0x%08X)", Arm,
                 (ULONG)status);
    } else if (Requested != LVP_STAGE_FULL_TABLE && NT_SUCCESS(status)) {
        DeleteValue(key, LVP_VALUE_FULL_ARM);
        (void)ZwFlushKey(key);
        GuardLog("liverpool: stage: level %lu requested: the next driver load takes the display-only table again", Requested);
    }
    ZwClose(key);
    return Requested >= LVP_STAGE_FULL_TABLE ? 0 : Requested;
}

// ---- the level sequence ------------------------------------------------------------------------------------------

static void Teardown(_Inout_ LVP_HW* Hw, BOOLEAN Quiet)
{
    // Linux's hw_fini order, the reverse of the bring-up: SDMA, GFX, IH, GMC.
    LvpSdmaStop(Hw, Quiet);
    if (!Quiet) LvpWddmRelease(Hw);     // the paging node's memory, now that SDMA no longer reads it
    LvpGfxStop(Hw, Quiet);
    LvpVmStop(Hw, Quiet);       // after the CP is halted: nothing runs in VMID 1 any more
    LvpIhStop(Hw, Quiet);
    LvpGartDisable(Hw, Quiet);
    if (Quiet) return;      // bugcheck or hibernate: registers only, the memory stays where the engines last saw it
    LvpUcodeFree(Hw);
    if (Hw->Mmio != NULL) {
        MmUnmapIoSpace((PVOID)(ULONG_PTR)Hw->Mmio, Hw->MmioBytes);
        Hw->Mmio = NULL;
    }
    Hw->Reached = 0;
}

// This start ends its attempt alive and with nothing of it left running: the record goes at once, so that a
// restart soon after is not taken for the aftermath of a hang.
static void Abandon(_Inout_ LVP_HW* Hw)
{
    if (Hw->Recorded && !Hw->Confirmed) RecordClear();
    Hw->Recorded = FALSE;
    Hw->Level = 0;
}

void LiverpoolStagePrepare(_Inout_ BC250_DEVICE* Device)
{
    ULONG requested, arm, recordLevel = 0, recordArm = 0, zero = 0;
    LVP_STAGE_DECISION decision;
    BOOLEAN present = FALSE;
    LVP_HW* hw = (LVP_HW*)Device->LiverpoolHw;
    HANDLE key;
    NTSTATUS status;

    if (hw != NULL) hw->Level = 0;
    ReadRequest(Device, &requested, &arm);
    // A full-table load must bring the engines up whatever is requested now (the table cannot fall back to stage 0),
    // and the request is followed for the next load: a level below 8 disarms the table there.
    if (g_EntryFullTable) {
        if (requested != LVP_STAGE_FULL_TABLE) {
            (void)FullTableFollow(requested, arm);
            GuardLog("liverpool: stage: full table loaded but level %lu requested: engines up for this load, the next "
                     "load is display-only", requested);
        }
        requested = LVP_STAGE_FULL_TABLE;
    } else requested = FullTableFollow(requested, arm);
    status = DriverStateOpenData(&key);
    if (NT_SUCCESS(status)) {
        present = NT_SUCCESS(ReadValue(key, LVP_VALUE_TRYING, &recordLevel)) &&
                  NT_SUCCESS(ReadValue(key, LVP_VALUE_TRYING_ARM, &recordArm));
        decision = LvpStageDecide(g_EntryFullTable && requested == LVP_STAGE_FULL_TABLE ? LVP_STAGE_MAX : requested, arm,
                                  present, recordLevel, recordArm);
        if (decision.FirstAfterDeath) {
            // Answered once: marked, and the guard's count of the dead start taken back, both on the disk.
            NTSTATUS mark = WriteValue(key, LVP_VALUE_TRYING, recordLevel | LVP_RECORD_HANDLED);
            NTSTATUS count = WriteValue(key, L"UnconfirmedStarts", zero);
            NTSTATUS flush = ZwFlushKey(key);
            GuardLog("liverpool: stage: the attempt at level %lu did not survive; record 0x%08X guard 0x%08X flush 0x%08X",
                     recordLevel, (ULONG)mark, (ULONG)count, (ULONG)flush);
        }
        ZwClose(key);
    } else {
        // Without the state key no record can be written either, so no level may run.
        decision = LvpStageDecide(0, arm, FALSE, 0, 0);
        GuardLog("liverpool: stage: state key 0x%08X, stage 0", (ULONG)status);
    }
    if (decision.Died)
        GuardLog("liverpool: stage: level %lu died under arm 0x%08X; stage 0 until set-stage arms it again",
                 recordLevel & ~LVP_RECORD_HANDLED, recordArm);
    if (requested > LVP_STAGE_MAX && !(g_EntryFullTable && requested == LVP_STAGE_FULL_TABLE)) GuardLog("liverpool: stage: level %lu is not known, stage 0", requested);
    if (decision.Level == 0) return;

    if (hw == NULL) {
        // Once per device object and never freed before the remove: the interrupt routine reads it without a lock,
        // and whether dxgkrnl has the interrupt connected outside a started device is not documented.
        hw = (LVP_HW*)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*hw), LVP_TAG);
        if (hw == NULL) return;
        hw->Device = Device;
        KeInitializeSpinLock(&hw->IhLock);
        Device->LiverpoolHw = hw;
    }
    hw->Level = decision.Level;
    hw->Recorded = hw->Confirmed = FALSE;
    // The record, under this arm value, before anything of level 1.
    status = RecordWrite(hw->Level, arm);
    if (!NT_SUCCESS(status)) {
        GuardLog("liverpool: stage: the crash record could not be written 0x%08X, stage 0", (ULONG)status);
        hw->Level = 0;
        return;
    }
    hw->Recorded = TRUE;
    // Test-only, one shot: Ps4GpuInjectPagingHang = N in the driver's software key makes the full table's N-th paging
    // job wait on SDMA for a value that never comes (liverpool_wddm.c), so that the TDR and the SDMA reset of the
    // adapter reset run once on purpose. The value is deleted here, before it is used: a crash cannot repeat it.
    hw->InjectPagingHang = 0;
    if (g_EntryFullTable &&
        NT_SUCCESS(IoOpenDeviceRegistryKey(Device->PhysicalDeviceObject, PLUGPLAY_REGKEY_DRIVER, KEY_READ | KEY_WRITE, &key))) {
        ULONG inject = 0;
        hw->InjectGfxHang = 0;
        {
            // Ps4GpuPerfLog 1: the 10 s counter lines. Off by default: they go out on the console UART synchronously
            // from the DPC, and held the VSync tick back by four frames every 10 s (2026-12-02).
            ULONG perf = 0;
            InterlockedExchange(&g_LiverpoolPerfLog, NT_SUCCESS(ReadValue(key, L"Ps4GpuPerfLog", &perf)) && perf != 0);
            perf = 1;
            InterlockedExchange(&g_LiverpoolSubWindowCopy, !NT_SUCCESS(ReadValue(key, L"Ps4GpuSubWindowCopy", &perf)) || perf != 0);
            perf = 1;
            InterlockedExchange(&g_LiverpoolPageFlip, !NT_SUCCESS(ReadValue(key, L"Ps4GpuPageFlip", &perf)) || perf != 0);
            // Ps4GpuUvd 1: video decoder up at start and kept running for decode jobs; 2: one-shot ring test (liverpool_uvd.c).
            perf = 0;
            InterlockedExchange(&g_LiverpoolUvd, NT_SUCCESS(ReadValue(key, L"Ps4GpuUvd", &perf)) ? (LONG)(perf & 15u) : 0);
            // Ps4GpuVramLimitMB: the local memory segment ends there (wddm.c g_VramLimitBytes). 0 or absent: all of it.
            perf = 0;
            InterlockedExchange(&g_LiverpoolVramLimitMb, NT_SUCCESS(ReadValue(key, L"Ps4GpuVramLimitMB", &perf)) ? (LONG)perf : 0);
        }
        if (NT_SUCCESS(ReadValue(key, L"Ps4GpuInjectGfxHang", &inject))) {
            DeleteValue(key, L"Ps4GpuInjectGfxHang");
            (void)ZwFlushKey(key);
            hw->InjectGfxHang = inject;
            GuardLog("liverpool: stage: TEST injection armed: node 0 job %lu will hang on the CP (value deleted)", inject);
        }
        if (NT_SUCCESS(ReadValue(key, L"Ps4GpuInjectPagingHang", &inject))) {
            DeleteValue(key, L"Ps4GpuInjectPagingHang");
            (void)ZwFlushKey(key);
            hw->InjectPagingHang = inject;
            GuardLog("liverpool: stage: TEST injection armed: paging job %lu will hang on SDMA0 (value deleted)", inject);
        }
        ZwClose(key);
    }
}

void LiverpoolStageRun(_Inout_ BC250_DEVICE* Device, PHYSICAL_ADDRESS Bar, ULONG BarBytes, BOOLEAN InterruptIsMessage)
{
    static const struct { ULONG Level; const char* Name; NTSTATUS (*Run)(LVP_HW*); } steps[] = {
        { 1, "memory controller verify", LvpGmcVerify },
        { 2, "GART enable", LvpGartEnable },
        { 3, "interrupt ring", LvpIhStart },
        { 4, "RLC, CP and GFX ring", LvpGfxStart },
        { 5, "SDMA", LvpSdmaStart },
        { 6, "VMID 1 address space and IB", LvpVmStart },
        { 7, "SDMA paging primitives", LvpPagingTest },
    };
    LVP_HW* hw = (LVP_HW*)Device->LiverpoolHw;
    NTSTATUS status = STATUS_SUCCESS;
    ULONG i;

    if (hw == NULL || hw->Level == 0) return;
    hw->Reached = 0;
    hw->WritesRefused = hw->OutOfRange = 0;
    hw->InterruptIsMessage = InterruptIsMessage;
    hw->MmioPhysical = Bar;
    hw->MmioBytes = BarBytes;
    if (Bar.QuadPart == 0 || BarBytes < LVP_MMIO_MIN_BYTES) {
        GuardLog("liverpool: stage: FAIL BAR5 0x%llX is %lu bytes, %lu needed", (ULONGLONG)Bar.QuadPart, BarBytes,
                 LVP_MMIO_MIN_BYTES);
        Abandon(hw);
        return;
    }
    hw->Mmio = (volatile UCHAR*)MmMapIoSpaceEx(Bar, BarBytes, PAGE_READWRITE | PAGE_NOCACHE);
    if (hw->Mmio == NULL) {
        GuardLog("liverpool: stage: FAIL BAR5 not mapped");
        Abandon(hw);
        return;
    }
    GuardLog("liverpool: stage: level %lu requested, BAR5 0x%llX mapped read/write, %lu bytes", hw->Level,
             (ULONGLONG)Bar.QuadPart, BarBytes);
    LvpUvdProbe(hw);
    for (i = 0; i < RTL_NUMBER_OF(steps) && steps[i].Level <= hw->Level; i++) {
        GuardStartSubStep(NULL);
        status = steps[i].Run(hw);
        // A refused or out-of-range access fails the step that made it, whatever the step itself concluded.
        if (NT_SUCCESS(status) && (hw->WritesRefused != 0 || hw->OutOfRange != 0)) status = STATUS_ACCESS_VIOLATION;
        GuardLog("liverpool: stage %lu %s: %s 0x%08X (refused writes %ld, out of range %ld)", steps[i].Level,
                 steps[i].Name, NT_SUCCESS(status) ? "PASS" : "FAIL", (ULONG)status, hw->WritesRefused, hw->OutOfRange);
        if (!NT_SUCCESS(status)) break;
        hw->Reached = steps[i].Level;
    }
    if (!NT_SUCCESS(status)) {
        Teardown(hw, FALSE);
        Abandon(hw);
        GuardLog("liverpool: stage: everything taken down again, this start continues as stage 0");
        return;
    }
    GuardLog("liverpool: stage: running at level %lu", hw->Reached);
}

// Orderly stop, or the unwind of a failed start. The record goes: this attempt ended alive.
void LiverpoolStageStop(_Inout_ BC250_DEVICE* Device)
{
    LVP_HW* hw = (LVP_HW*)Device->LiverpoolHw;

    if (hw == NULL) return;
    if (hw->Mmio != NULL) {
        Teardown(hw, FALSE);
        GuardLog("liverpool: stage: engines halted, GART as found, BAR5 unmapped");
    }
    Abandon(hw);
}

// DxgkDdiResetDevice: high IRQL, on the way to a bugcheck screen or to hibernation. Register writes only.
void LiverpoolStageQuiesce(_Inout_ BC250_DEVICE* Device)
{
    LVP_HW* hw = (LVP_HW*)Device->LiverpoolHw;
    if (hw != NULL && hw->Mmio != NULL) Teardown(hw, TRUE);
}

void LiverpoolStageConfirm(_Inout_ BC250_DEVICE* Device)
{
    LVP_HW* hw = (LVP_HW*)Device->LiverpoolHw;

    if (hw == NULL || !hw->Recorded || hw->Confirmed) return;
    RecordClear();
    hw->Confirmed = TRUE;
    GuardLog("liverpool: stage: level %lu confirmed healthy, crash record cleared", hw->Reached);
}

// The full table's TDR guard: the second adapter restart of one start disarms the full table, so that the next driver
// load (a device restart, a reboot, a 0x116 or a power cycle) takes the display-only table. 2026-12-02 03:39: a full
// table that ran into a TDR every ~10 s had confirmed its start first, stayed armed, and its warm reboot hung, so a
// power cycle would have brought it straight back. PASSIVE_LEVEL (RestartFromTimeout).
void LiverpoolAdapterRestarted(_Inout_ BC250_DEVICE* Device, LONG n)
{
    ULONG arm = 0;
    NTSTATUS status;

    // Not any two restarts of a start, which may be days long: an application that hangs the GPU twice (a compute
    // test, 2026-12-02) left the next boots display-only, and with them every program. A storm is three restarts
    // each within a minute of the one before; a restart after a quiet minute starts the count again.
    {
        static ULONGLONG last;
        static LONG storm;
        ULONGLONG now = KeQueryInterruptTime();

        storm = (n <= 1 || now - last > 60ull * 10000000ull) ? 1 : storm + 1;
        last = now;
        if (storm != 3) return;
    }
    if (!Device->FullWddm || KeGetCurrentIrql() != PASSIVE_LEVEL) return;
    if (!NT_SUCCESS(DriverStateRawNumber(LVP_VALUE_FULL_ARM, &arm))) return;
    // The crash record under the armed value: what a start that died leaves. Every later DriverEntry stays on the
    // display-only table until set-stage.cmd arms a new attempt (LvpEntryFullTable, LvpStageDecide).
    status = RecordWrite(LVP_STAGE_FULL_TABLE, arm);
    GuardLog("liverpool: three adapter restarts within a minute of each other (%ld in this start): crash record written "
             "under arm 0x%08X (0x%08X), the next driver loads are display-only", n, arm, (ULONG)status);
}

// A full-table start whose adapter reset failed: Windows bugchecks next (0x116), and the warm reboot that follows
// reaches DriverEntry with engines nobody reset. Without a record that load took the full table again, because the
// start had been confirmed healthy and its record cleared, and hung in the interrupt ring (Windows 10, 2026-12-05).
// The crash record under the armed value keeps every later load display-only until set-stage.cmd arms a new attempt.
void LiverpoolAdapterResetFailed(_Inout_ BC250_DEVICE* Device)
{
    ULONG arm = 0;
    NTSTATUS status;

    if (!Device->FullWddm || KeGetCurrentIrql() != PASSIVE_LEVEL) return;
    if (!NT_SUCCESS(DriverStateRawNumber(LVP_VALUE_FULL_ARM, &arm))) return;
    status = RecordWrite(LVP_STAGE_FULL_TABLE, arm);
    GuardLog("liverpool: the adapter reset failed: crash record written under arm 0x%08X (0x%08X), the next driver "
             "loads are display-only", arm, (ULONG)status);
}

void LiverpoolStagePresented(_Inout_ BC250_DEVICE* Device)
{
    LVP_HW* hw = (LVP_HW*)Device->LiverpoolHw;
    if (hw == NULL || hw->Mmio == NULL) return;
    if (hw->DeferredPending) LvpGfxDeferredTest(hw);
    // Once per start, five seconds in: what arrives in the interrupt ring without anybody having asked for it.
    if (InterlockedCompareExchange(&hw->IhEnabled, 0, 0) && !hw->IhReported &&
        KeQueryInterruptTime() - hw->IhSince > 50000000ull) LvpIhReport(hw, "after the start");
}

void LiverpoolStageRemove(_Inout_ BC250_DEVICE* Device)
{
    LVP_HW* hw = (LVP_HW*)Device->LiverpoolHw;
    if (hw == NULL) return;
    LiverpoolStageStop(Device);
    Device->LiverpoolHw = NULL;
    ExFreePoolWithTag(hw, LVP_TAG);
}

// The interrupt of the device: its one MSI message. Nothing but the IH ring of level 3 raises it.
BOOLEAN LiverpoolInterrupt(_In_ BC250_DEVICE* Device)
{
    LVP_HW* hw = (LVP_HW*)Device->LiverpoolHw;

    if (hw == NULL || !InterlockedCompareExchange(&hw->IhEnabled, 0, 0)) return FALSE;
    InterlockedIncrement(&hw->IhInterrupts);
    if (Device->Dxgk.DxgkCbQueueDpc != NULL) (void)Device->Dxgk.DxgkCbQueueDpc(Device->Dxgk.DeviceHandle);
    return TRUE;
}

void LiverpoolDpc(_In_ BC250_DEVICE* Device)
{
    LVP_HW* hw = (LVP_HW*)Device->LiverpoolHw;

    if (hw == NULL || !InterlockedCompareExchange(&hw->IhEnabled, 0, 0)) return;
    InterlockedIncrement(&hw->IhDpcs);
    LvpIhDrain(hw);
    // Stage 2: the paging node's fence is memory; read it on every interrupt (its own trap, and the display's
    // vertical interrupts the firmware left on, ~60 a second, as a backstop). Reads Device->Wddm itself.
    if (Device->FullWddm) {
        WddmGpuFencePaging(Device);
        WddmGpuFence(Device);
        LiverpoolUvdNodePoll(Device);      // node 2: the UVD traps the drain counted
        LiverpoolFullReport(Device);
        WddmLiverpoolFlipReport(Device);
        // The display's own vertical blank (V_UPDATE entries the drain counted): the VSync tick runs on it, and the
        // 16 ms timer only when it stays away. Before WddmDpc, so that the report is paired in this pass.
        if (InterlockedExchange(&hw->IhVUpdate, 0) != 0) WddmLiverpoolVBlank(Device);
        // The pairing every DxgkCbNotifyInterrupt owes (Bc250DpcRoutine ends with the same call). Without it the
        // software VSync's reports, which queue this DPC through WddmReport, reached dxgkrnl's scheduler only when
        // a fence completion ran the report DPC: ETW showed five VSync DPCs handled in one batch every 78 ms, DWM
        // leaving its vblank wait by timeout and composing at 12 frames a second (2026-12-02).
        WddmDpc(Device);
    }
}
