// SPDX-License-Identifier: MIT
// Liverpool (PS4) chip layer of the ps4gpu port. Derived in part from the MIT-licensed Linux amdgpu driver
// (Copyright Advanced Micro Devices, Inc.); usable outside the PolyForm-NC tree it is compiled into.
// PlayStation 4 "Liverpool", level 6: the per-process address spaces (VMID 1 to 15) and an indirect buffer in one.
//
// This is the mechanism a WDDM submission stands on: a two-level page table of the process in VRAM, the CP told to
// use it for a VMID (gfx_v7_0_ring_emit_vm_flush), and the process's command buffer run from its own address space
// (gfx_v7_0_ring_emit_ib_gfx). Follows gmc_v7_0_gart_enable's "context1-15" part and those two functions of the
// Linux amdgpu driver (MIT license, Copyright Advanced Micro Devices, Inc.).
//
// Geometry: block size 9, as radeon and amdgpu use when page tables are 4 KiB: a directory entry maps 2 MiB through
// one 4 KiB table. That maps one to one onto a two-level WDDM GpuMmu description (9 index bits at the leaf).
// Differences from Linux, on the side of touching less: only VMID 1 gets a range and a directory here, and it is a
// 1 GiB range with a one-page directory; the registers of VMID 2 to 15 stay as found (VM_CONTEXT1_CNTL enables all
// fifteen together, which cannot be avoided, but nothing submits in them). Faults go to the default page, never to
// an interrupt this driver would have to service. Everything written is restored by LvpVmStop.
//
// Measured on the console, and the reason for the one golden register this driver writes: the firmware leaves
// VM_CONTEXTS_DISABLE at 0x3FFE, contexts 1 to 13 off. With that, every access in VMID 1 is a range protection
// fault (status 0x02076001 for the CP's IB fetch) whatever the tables hold, and the CP stops on the IB. Linux
// clears the register in its golden table for this chip (cik.c, liverpool_golden_registers). Also measured, with
// the register cleared: a flat table (depth 0) works, and a directory entry may name its table by MC address (what
// Linux writes and what is used here) or by the table's CPU physical address; both pass.
//
// The test: an IB of eight live dwords in a system page, mapped at 1 MiB in VMID 1 only, writes the scratch register
// and one dword of a second page mapped next to it. If the CP ran the IB, the register holds the value; if the ME's
// own memory write went through VMID 1 too, the page holds it; the fence behind the IB tells when to look.
#include "bc250kmd.h"
#include "liverpool_hw.h"

#define LVP_VM_TEST_VMID        1u
#define LVP_VM_TEST_PAGES       0x40000u            // 1 GiB
#define LVP_VM_TEST_DIRECTORY   (LVP_GART_TABLE_BYTES + 0x10000u)           // in the owned VRAM: past the GART table and the default page
#define LVP_VM_TEST_TABLE       (LVP_GART_TABLE_BYTES + 0x11000u)
#define LVP_VM_TEST_IB_VA       0x100000ull
#define LVP_VM_TEST_DATA_VA     0x101000ull
#define LVP_VM_TEST_IB_DWORDS   256u                // amdgpu pads a GFX IB to the ring's alignment

volatile ULONGLONG* LvpOwnedVram(_In_ LVP_HW* Hw, ULONG Offset, _Out_ ULONGLONG* Mc)
{
    *Mc = Hw->GartTableMc + Offset;
    return (volatile ULONGLONG*)((PUCHAR)Hw->GartTable + Offset);
}

NTSTATUS LvpVmStart(_Inout_ LVP_HW* Hw)
{
    volatile ULONGLONG *directory, *table;
    ULONGLONG directoryMc, tableMc;
    LVP_MEM ib, data;
    volatile ULONG* words;
    ULONG packet[64], n, i, sequence, waited, scratch, cntl, stored;
    NTSTATUS status;

    if (!Hw->GfxRunning || Hw->GartTable == NULL) return STATUS_INVALID_DEVICE_STATE;
    RtlZeroMemory(&ib, sizeof(ib));
    RtlZeroMemory(&data, sizeof(data));
    status = LvpMemAllocate(&ib, LVP_GPU_PAGE_SIZE);
    if (NT_SUCCESS(status)) status = LvpMemAllocate(&data, LVP_GPU_PAGE_SIZE);
    if (!NT_SUCCESS(status)) goto done;

    // The address space: one directory page, one table, two entries. In VRAM, through the write-combined mapping.
    directory = LvpOwnedVram(Hw, LVP_VM_TEST_DIRECTORY, &directoryMc);
    table = LvpOwnedVram(Hw, LVP_VM_TEST_TABLE, &tableMc);
    for (i = 0; i < 512; i++) { directory[i] = 0; table[i] = 0; }
    directory[LvpVmDirectoryIndex(LVP_VM_TEST_IB_VA)] = LvpPde(tableMc);
    table[LvpVmTableIndex(LVP_VM_TEST_IB_VA)] = LvpPte((ULONGLONG)ib.Pa.QuadPart, LVP_PTE_FLAGS_SYSTEM);
    table[LvpVmTableIndex(LVP_VM_TEST_DATA_VA)] = LvpPte((ULONGLONG)data.Pa.QuadPart, LVP_PTE_FLAGS_SYSTEM);
    KeMemoryBarrier();

    // gmc_v7_0_gart_enable, "enable context1-15", for VMID 1.
    if (!Hw->VmSaved) {
    Hw->SavedContextsDisable = LvpRead(Hw, LVP_mmVM_CONTEXTS_DISABLE);
    GuardLog("liverpool: vm: found VM_CONTEXTS_DISABLE 0x%08X", Hw->SavedContextsDisable);
    Hw->SavedContext1Cntl = LvpRead(Hw, LVP_mmVM_CONTEXT1_CNTL);
    Hw->SavedContext1Cntl2 = LvpRead(Hw, LVP_mmVM_CONTEXT1_CNTL2);
    Hw->SavedContext1Start = LvpRead(Hw, LVP_mmVM_CONTEXT1_PAGE_TABLE_START_ADDR);
    Hw->SavedContext1End = LvpRead(Hw, LVP_mmVM_CONTEXT1_PAGE_TABLE_END_ADDR);
    Hw->SavedContext1Base = LvpRead(Hw, LVP_mmVM_CONTEXT0_PAGE_TABLE_BASE_ADDR + LVP_VM_TEST_VMID);
    Hw->SavedContext1Fault = LvpRead(Hw, LVP_mmVM_CONTEXT1_PROTECTION_FAULT_DEFAULT_ADDR);
    }
    if (!Hw->VmSaved) {
    GuardLog("liverpool: vm: found context1 cntl 0x%08X cntl2 0x%08X range 0x%08X..0x%08X base 0x%08X fault default 0x%08X",
             Hw->SavedContext1Cntl, Hw->SavedContext1Cntl2, Hw->SavedContext1Start, Hw->SavedContext1End,
             Hw->SavedContext1Base, Hw->SavedContext1Fault);
    Hw->VmSaved = TRUE;
    }
    // cik.c liverpool_golden_registers: VM_CONTEXTS_DISABLE = 0, the one golden register an address space depends on.
    LvpWrite(Hw, LVP_mmVM_CONTEXTS_DISABLE, 0);
    LvpWrite(Hw, LVP_mmVM_CONTEXT1_PAGE_TABLE_START_ADDR, 0);
    LvpWrite(Hw, LVP_mmVM_CONTEXT1_PAGE_TABLE_END_ADDR, LVP_VM_TEST_PAGES - 1);
    LvpWrite(Hw, LVP_mmVM_CONTEXT0_PAGE_TABLE_BASE_ADDR + LVP_VM_TEST_VMID, (ULONG)(directoryMc >> 12));
    LvpWrite(Hw, LVP_mmVM_CONTEXT1_PROTECTION_FAULT_DEFAULT_ADDR, (ULONG)((ULONGLONG)Hw->Dummy.Pa.QuadPart >> 12));
    LvpWrite(Hw, LVP_mmVM_CONTEXT1_CNTL2, 4);
    cntl = Hw->SavedContext1Cntl | LVP_VM_CONTEXT_ENABLE | LVP_VM_CONTEXT1_FAULT_ENABLE_DEFAULTS;
    cntl = (cntl & ~LVP_VM_CONTEXT_PAGE_TABLE_DEPTH_MASK) | (1u << LVP_VM_CONTEXT_PAGE_TABLE_DEPTH_SHIFT);
    cntl &= ~LVP_VM_CONTEXT_PAGE_TABLE_BLOCK_SIZE_MASK;     // block size 9
    LvpWrite(Hw, LVP_mmVM_CONTEXT1_CNTL, cntl);
    LvpGartFlush(Hw, LVP_VM_TEST_VMID);
    // Old fault records out of the way (radeon's cik_irq_process clears them the same way), so that what the test
    // reads afterwards is its own.
    LvpWrite(Hw, LVP_mmVM_CONTEXT1_CNTL2, 4 | 1);
    LvpWrite(Hw, LVP_mmVM_CONTEXT1_CNTL2, 4);
    LvpWrite(Hw, LVP_mmVM_CONTEXT0_CNTL2, 1);
    LvpWrite(Hw, LVP_mmVM_CONTEXT0_CNTL2, 0);
    GuardLog("liverpool: vm: now range 0x%08X..0x%08X base 0x%08X cntl 0x%08X cntl2 0x%08X, faults 0x%08X 0x%08X, PD[0] 0x%llX PT[256] 0x%llX",
             LvpRead(Hw, LVP_mmVM_CONTEXT1_PAGE_TABLE_START_ADDR), LvpRead(Hw, LVP_mmVM_CONTEXT1_PAGE_TABLE_END_ADDR),
             LvpRead(Hw, LVP_mmVM_CONTEXT0_PAGE_TABLE_BASE_ADDR + LVP_VM_TEST_VMID), LvpRead(Hw, LVP_mmVM_CONTEXT1_CNTL),
             LvpRead(Hw, LVP_mmVM_CONTEXT1_CNTL2), LvpRead(Hw, LVP_mmVM_CONTEXT0_PROTECTION_FAULT_STATUS),
             LvpRead(Hw, LVP_mmVM_CONTEXT1_PROTECTION_FAULT_STATUS), directory[0], table[256]);

    // The IB, at its address in VMID 1.
    words = (volatile ULONG*)ib.Va;
    n = LvpEmitSetUconfig(packet, LVP_mmSCRATCH_REG0, 0x600D1DEAu);
    n += LvpEmitWriteMemory(packet + n, LVP_VM_TEST_DATA_VA + 0x40, 0xC0FFEE01u);
    for (i = 0; i < n; i++) words[i] = packet[i];
    for (; i < LVP_VM_TEST_IB_DWORDS; i++) words[i] = LVP_GFX_NOP;
    ((volatile ULONG*)data.Va)[0x10] = 0xCAFEDEADu;
    LvpWrite(Hw, LVP_mmSCRATCH_REG0, 0xCAFEDEADu);
    KeMemoryBarrier();

    // The ring: directory and invalidate for VMID 1, the IB, a fence.
    n = LvpEmitVmFlush(packet, LVP_VM_TEST_VMID, directoryMc);
    n += LvpEmitIb(packet + n, LVP_VM_TEST_IB_VA, LVP_VM_TEST_IB_DWORDS, LVP_VM_TEST_VMID);
    sequence = ++Hw->FenceSequence;
    n += LvpEmitFence(packet + n, Hw->Wb.Gpu + LVP_WB_GFX_FENCE * 4, sequence, FALSE);
    if (!LvpRingSubmit(Hw, &Hw->Gfx, packet, n)) { status = STATUS_IO_TIMEOUT; goto done; }
    for (waited = 0; waited < LVP_POLL_US && Hw->WbData[LVP_WB_GFX_FENCE] != sequence; waited += 10) KeStallExecutionProcessor(10);
    scratch = LvpRead(Hw, LVP_mmSCRATCH_REG0);
    stored = ((volatile ULONG*)data.Va)[0x10];
    GuardLog("liverpool: vm: directory MC 0x%llX table MC 0x%llX, IB VA 0x%llX: fence 0x%X/0x%X after %lu us, scratch 0x%08X, memory 0x%08X",
             directoryMc, tableMc, LVP_VM_TEST_IB_VA, Hw->WbData[LVP_WB_GFX_FENCE], sequence, waited, scratch, stored);
    GuardLog("liverpool: vm: faults: context1 0x%08X addr 0x%08X client 0x%08X, context0 0x%08X addr 0x%08X",
             LvpRead(Hw, LVP_mmVM_CONTEXT1_PROTECTION_FAULT_STATUS), LvpRead(Hw, LVP_mmVM_CONTEXT1_PROTECTION_FAULT_ADDR),
             LvpRead(Hw, LVP_mmVM_CONTEXT1_PROTECTION_FAULT_MCCLIENT), LvpRead(Hw, LVP_mmVM_CONTEXT0_PROTECTION_FAULT_STATUS),
             LvpRead(Hw, LVP_mmVM_CONTEXT0_PROTECTION_FAULT_ADDR));
    GuardLog("liverpool: vm: CP_STAT 0x%08X rptr 0x%X wptr 0x%X GRBM_STATUS 0x%08X",
             LvpRead(Hw, LVP_mmCP_STAT), LvpRead(Hw, LVP_mmCP_RB0_RPTR), Hw->Gfx.Wptr, LvpRead(Hw, LVP_mmGRBM_STATUS));
    if (Hw->WbData[LVP_WB_GFX_FENCE] != sequence) {
        GuardLog("liverpool: vm: FAIL the fence behind the IB did not arrive: the CP is stuck");
        status = STATUS_IO_TIMEOUT;
    } else if (scratch != 0x600D1DEAu) {
        GuardLog("liverpool: vm: FAIL the CP did not run the IB from VMID 1");
        status = STATUS_DEVICE_HARDWARE_ERROR;
    } else if (stored != 0xC0FFEE01u) {
        GuardLog("liverpool: vm: FAIL the IB ran, but its memory write did not land in the page VMID 1 maps");
        status = STATUS_DEVICE_HARDWARE_ERROR;
    } else {
        GuardLog("liverpool: vm: PASS an IB in VMID 1: fetched and its memory write translated through the two-level table");
        status = STATUS_SUCCESS;
    }

done:
    // The pages may go only when the CP can no longer reach them: on success it is idle behind the fence, on a
    // timeout it is halted here before they are freed.
    if (!NT_SUCCESS(status) && Hw->GfxRunning) LvpGfxStop(Hw, FALSE);
    LvpMemFree(&ib);
    LvpMemFree(&data);
    return status;
}

void LvpVmStop(_Inout_ LVP_HW* Hw, BOOLEAN Quiet)
{
    if (Quiet || !Hw->VmSaved || Hw->Mmio == NULL) return;
    LvpWrite(Hw, LVP_mmVM_CONTEXT1_CNTL, Hw->SavedContext1Cntl);
    LvpWrite(Hw, LVP_mmVM_CONTEXTS_DISABLE, Hw->SavedContextsDisable);
    LvpWrite(Hw, LVP_mmVM_CONTEXT1_CNTL2, Hw->SavedContext1Cntl2);
    LvpWrite(Hw, LVP_mmVM_CONTEXT0_PAGE_TABLE_BASE_ADDR + LVP_VM_TEST_VMID, Hw->SavedContext1Base);
    LvpWrite(Hw, LVP_mmVM_CONTEXT1_PAGE_TABLE_START_ADDR, Hw->SavedContext1Start);
    LvpWrite(Hw, LVP_mmVM_CONTEXT1_PAGE_TABLE_END_ADDR, Hw->SavedContext1End);
    LvpWrite(Hw, LVP_mmVM_CONTEXT1_PROTECTION_FAULT_DEFAULT_ADDR, Hw->SavedContext1Fault);
    LvpGartFlush(Hw, LVP_VM_TEST_VMID);
    Hw->VmSaved = FALSE;
}
