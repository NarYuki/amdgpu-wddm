// SPDX-License-Identifier: MIT
// Liverpool (PS4) chip layer of the ps4gpu port. Derived in part from the MIT-licensed Linux amdgpu driver
// (Copyright Advanced Micro Devices, Inc.); usable outside the PolyForm-NC tree it is compiled into.
// PlayStation 4 "Liverpool", stage 1: the memory controller and the GART.
//
// Follows gmc_v7_0.c of the Linux amdgpu driver (MIT license, Copyright Advanced Micro Devices, Inc.):
// gmc_v7_0_gart_enable for level 2, with these differences, all on the side of writing less:
//
//   - Of gmc_v7_0_mc_program, level 2 runs only the "update configuration" part: the system aperture becomes the
//     VRAM range, its default page a page of the VRAM this stage owns, and the AGP window is closed. The firmware
//     (Orbis) leaves the aperture at MC 0..18 GiB and the AGP window open over nearly all of the 40 bit space,
//     which would hide the GART at MC 0. The PS4 Linux kernel writes the same values on this console with the
//     display running (this version of mc_program does not stop it). VRAM itself is NOT moved: FB_LOCATION,
//     FB_OFFSET and CONFIG_MEMSIZE stay locked in the accessor, and the scan-out address is in the FB range, which
//     the MC resolves before the AGP window and the system aperture. Not run from that function: the HDP
//     initialization (this driver reaches VRAM as system RAM, never through the BAR0 aperture), the VGA lockout
//     (display registers) and BIF_FB_EN. Level 1 still only reads and logs what level 2 will change.
//   - Only VMID 0 is set up. Contexts 1 to 15 belong to the per-process address spaces of stage 2
//     (LvpVmSetPageTable), and VM_CONTEXT1_CNTL is not touched.
//   - No golden register and no clock gating table of cik.c is applied (they include display and clock
//     registers, and nothing below depends on them).
//
// What level 2 changes is restored by LvpGartDisable to the values it found, not to Linux's "all off".
//
// Where things are. The GPU's address space (MC) holds VRAM at the address MC_VM_FB_LOCATION gives (0xF00000000,
// CPU physical 0x100000000, 2 GiB on the console this was written for) and, as on Linux, the GART at 0: 512 MiB
// that the page table of VMID 0 maps to system pages. The page table is 1 MiB and must itself be in VRAM; it is
// the first half of the last 16 MiB of VRAM, which is all of VRAM that stage 1 owns. The firmware's framebuffer is
// the first 8 MiB. The CPU reaches the table through a write-combined mapping, because the chip reads VRAM
// without regard to the CPU's caches.
#include "bc250kmd.h"
#include "liverpool_hw.h"

#define LVP_GART_FIRST_PAGE 256u    // GPU address 0 stays unmapped: a zero address in a packet faults

// Is any byte of [Start, Start + Bytes) RAM that Windows manages? TRUE also when that cannot be found out.
static BOOLEAN RangeIsRam(ULONGLONG Start, ULONGLONG Bytes)
{
    PPHYSICAL_MEMORY_RANGE ranges = MmGetPhysicalMemoryRanges();
    BOOLEAN ram = FALSE;
    ULONG i;

    if (ranges == NULL) return TRUE;
    for (i = 0; ranges[i].BaseAddress.QuadPart != 0 || ranges[i].NumberOfBytes.QuadPart != 0; i++) {
        const ULONGLONG base = (ULONGLONG)ranges[i].BaseAddress.QuadPart;
        const ULONGLONG end = base + (ULONGLONG)ranges[i].NumberOfBytes.QuadPart;
        if (base < Start + Bytes && Start < end) ram = TRUE;
    }
    ExFreePool(ranges);
    return ram;
}

// Level 1. Reads only. PASS means: everything level 2 relies on is as it must be.
// A start on a chip that an earlier driver instance left hung (a failed TDR and its bugcheck, then a warm reboot
// through the hypervisor, which resets no GPU block). Measured 2026-12-05: the engines are halted by the bugcheck's
// quiesce, but SRBM_STATUS reads 0x20020F40, the memory controller's VMC and MCB bits and IH busy, where a clean
// start reads 0x20000040; the bring-up then passed the GART and never came back from the interrupt ring, and only
// a power cycle ended that. So before anything is programmed: when those bits stay set for 100 ms, everything this
// driver owns is halted and reset as cik_gpu_soft_reset does it (GRBM: RLC, GFX, CP, CPF, CPC, CPG; SRBM: GRBM, SEM,
// both SDMA, IH, and the VMC only when the first pass did not clear it). Never the MC itself and never the display
// controller: the picture stays. A chip that is still busy afterwards refuses the level, so the start unwinds to
// the display-only driver instead of hanging.
static BOOLEAN DirtyIdle(_In_ LVP_HW* Hw, _Out_ ULONG* Srbm)
{
    ULONG i;
    for (i = 0; i < 1000; i++) {
        *Srbm = LvpRead(Hw, LVP_mmSRBM_STATUS);
        if (!(*Srbm & LVP_SRBM_STATUS_DIRTY_MASK)) return TRUE;
        KeStallExecutionProcessor(100);
    }
    return FALSE;
}

static void DirtySrbmReset(_In_ LVP_HW* Hw, ULONG Bits)
{
    const ULONG tmp = LvpRead(Hw, LVP_mmSRBM_SOFT_RESET);
    if (tmp & LVP_SRBM_SOFT_RESET_DC) return;
    LvpWrite(Hw, LVP_mmSRBM_SOFT_RESET, tmp | Bits);
    (void)LvpRead(Hw, LVP_mmSRBM_SOFT_RESET);
    KeStallExecutionProcessor(100);
    LvpWrite(Hw, LVP_mmSRBM_SOFT_RESET, tmp & ~Bits);
    (void)LvpRead(Hw, LVP_mmSRBM_SOFT_RESET);
    KeStallExecutionProcessor(100);
}

static NTSTATUS LvpDirtyStartReset(_Inout_ LVP_HW* Hw)
{
    const ULONG grbm = LVP_GRBM_SOFT_RESET_RLC | LVP_GRBM_SOFT_RESET_GFX | LVP_GRBM_SOFT_RESET_CP |
                       LVP_GRBM_SOFT_RESET_CPF | LVP_GRBM_SOFT_RESET_CPC | LVP_GRBM_SOFT_RESET_CPG;
    ULONG before, after, tmp;

    if (DirtyIdle(Hw, &before)) return STATUS_SUCCESS;
    GuardLog("liverpool: dirty start: SRBM_STATUS 0x%08X stays busy, GRBM 0x%08X, VM fault 0x%08X addr 0x%08X: "
             "resetting what an earlier instance left", before, LvpRead(Hw, LVP_mmGRBM_STATUS),
             LvpRead(Hw, LVP_mmVM_CONTEXT1_PROTECTION_FAULT_STATUS), LvpRead(Hw, LVP_mmVM_CONTEXT1_PROTECTION_FAULT_ADDR));
    // Everything halted first; the bugcheck's quiesce normally did this already.
    LvpWrite(Hw, LVP_mmIH_RB_CNTL, LvpRead(Hw, LVP_mmIH_RB_CNTL) & ~LVP_IH_RB_CNTL_ENABLE);
    LvpWrite(Hw, LVP_mmIH_CNTL, LvpRead(Hw, LVP_mmIH_CNTL) & ~LVP_IH_CNTL_ENABLE_INTR);
    LvpWrite(Hw, LVP_mmCP_ME_CNTL, LVP_CP_ME_CNTL_ME_HALT | LVP_CP_ME_CNTL_PFP_HALT | LVP_CP_ME_CNTL_CE_HALT);
    LvpWrite(Hw, LVP_mmCP_MEC_CNTL, LVP_CP_MEC_CNTL_ME1_HALT | LVP_CP_MEC_CNTL_ME2_HALT);
    LvpWrite(Hw, LVP_mmRLC_CNTL, 0);
    LvpWrite(Hw, LVP_mmSDMA0_F32_CNTL, LvpRead(Hw, LVP_mmSDMA0_F32_CNTL) | LVP_SDMA_F32_CNTL_HALT);
    LvpWrite(Hw, LVP_mmSDMA0_F32_CNTL + LVP_SDMA1_REGISTER_OFFSET,
             LvpRead(Hw, LVP_mmSDMA0_F32_CNTL + LVP_SDMA1_REGISTER_OFFSET) | LVP_SDMA_F32_CNTL_HALT);
    KeStallExecutionProcessor(50);
    // The latched fault of the application address space, so that a new one can be told from the old.
    tmp = LvpRead(Hw, LVP_mmVM_CONTEXT1_CNTL2);
    LvpWrite(Hw, LVP_mmVM_CONTEXT1_CNTL2, tmp | 1);
    LvpWrite(Hw, LVP_mmVM_CONTEXT1_CNTL2, tmp & ~1u);

    tmp = LvpRead(Hw, LVP_mmGMCON_DEBUG);
    LvpWrite(Hw, LVP_mmGMCON_DEBUG, tmp | LVP_GMCON_DEBUG_GFX_STALL | LVP_GMCON_DEBUG_GFX_CLEAR);
    KeStallExecutionProcessor(100);
    tmp = LvpRead(Hw, LVP_mmGRBM_SOFT_RESET);
    LvpWrite(Hw, LVP_mmGRBM_SOFT_RESET, tmp | grbm);
    (void)LvpRead(Hw, LVP_mmGRBM_SOFT_RESET);
    KeStallExecutionProcessor(100);
    LvpWrite(Hw, LVP_mmGRBM_SOFT_RESET, tmp & ~grbm);
    (void)LvpRead(Hw, LVP_mmGRBM_SOFT_RESET);
    KeStallExecutionProcessor(100);
    DirtySrbmReset(Hw, LVP_SRBM_SOFT_RESET_GRBM | LVP_SRBM_SOFT_RESET_SEM | LVP_SRBM_SOFT_RESET_SDMA |
                       LVP_SRBM_SOFT_RESET_SDMA1 | LVP_SRBM_SOFT_RESET_IH);
    tmp = LvpRead(Hw, LVP_mmGMCON_DEBUG);
    LvpWrite(Hw, LVP_mmGMCON_DEBUG, tmp & ~(LVP_GMCON_DEBUG_GFX_STALL | LVP_GMCON_DEBUG_GFX_CLEAR));
    KeStallExecutionProcessor(100);
    if (DirtyIdle(Hw, &after)) {
        GuardLog("liverpool: dirty start: PASS, SRBM_STATUS 0x%08X -> 0x%08X after the engine and IH reset", before, after);
        return STATUS_SUCCESS;
    }
    GuardLog("liverpool: dirty start: SRBM_STATUS 0x%08X after the engine and IH reset, resetting the VMC", after);
    DirtySrbmReset(Hw, LVP_SRBM_SOFT_RESET_VMC);
    if (DirtyIdle(Hw, &after)) {
        GuardLog("liverpool: dirty start: PASS, SRBM_STATUS 0x%08X -> 0x%08X after the VMC reset", before, after);
        return STATUS_SUCCESS;
    }
    GuardLog("liverpool: dirty start: FAIL, SRBM_STATUS 0x%08X is still busy: this level is refused, a power cycle "
             "is what resets the chip", after);
    return STATUS_DEVICE_HARDWARE_ERROR;
}

NTSTATUS LvpGmcVerify(_Inout_ LVP_HW* Hw)
{
    const BC250_DEVICE* device = Hw->Device;
    const ULONG location = LvpRead(Hw, LVP_mmMC_VM_FB_LOCATION), offset = LvpRead(Hw, LVP_mmMC_VM_FB_OFFSET);
    const ULONG low = LvpRead(Hw, LVP_mmMC_VM_SYSTEM_APERTURE_LOW_ADDR);
    const ULONG high = LvpRead(Hw, LVP_mmMC_VM_SYSTEM_APERTURE_HIGH_ADDR);
    const ULONG agpTop = LvpRead(Hw, LVP_mmMC_VM_AGP_TOP), agpBot = LvpRead(Hw, LVP_mmMC_VM_AGP_BOT);
    const ULONGLONG top = (((ULONGLONG)(location >> 16)) << 24) | 0xFFFFFFull;
    const ULONGLONG framebuffer = (ULONGLONG)device->Post.PhysicAddress.QuadPart;
    ULONGLONG owned;
    NTSTATUS status = STATUS_SUCCESS;

    status = LvpDirtyStartReset(Hw);
    if (!NT_SUCCESS(status)) return status;

    Hw->VramMc = ((ULONGLONG)(location & 0xFFFFu)) << 24;
    Hw->VramCpu = ((ULONGLONG)offset) << 22;
    Hw->VramBytes = top > Hw->VramMc ? top + 1 - Hw->VramMc : 0;
    GuardLog("liverpool: mc: FB_LOCATION 0x%08X FB_OFFSET 0x%08X CONFIG_MEMSIZE 0x%08X: VRAM MC 0x%llX CPU 0x%llX %llu MiB",
             location, offset, LvpRead(Hw, LVP_mmCONFIG_MEMSIZE), Hw->VramMc, Hw->VramCpu, Hw->VramBytes >> 20);
    GuardLog("liverpool: mc: system aperture 0x%08X..0x%08X default 0x%08X, Linux would write 0x%08X..0x%08X", low, high,
             LvpRead(Hw, LVP_mmMC_VM_SYSTEM_APERTURE_DEFAULT_ADDR), (ULONG)(Hw->VramMc >> 12), (ULONG)(top >> 12));
    GuardLog("liverpool: mc: AGP base 0x%08X bot 0x%08X top 0x%08X (Linux would write 0, 0x3FFFFFF, 0: closed)",
             LvpRead(Hw, LVP_mmMC_VM_AGP_BASE), agpBot, agpTop);
    GuardLog("liverpool: mc: L1 TLB 0x%08X L2 0x%08X 0x%08X 0x%08X context0 cntl 0x%08X context1 cntl 0x%08X",
             LvpRead(Hw, LVP_mmMC_VM_MX_L1_TLB_CNTL), LvpRead(Hw, LVP_mmVM_L2_CNTL), LvpRead(Hw, LVP_mmVM_L2_CNTL2),
             LvpRead(Hw, LVP_mmVM_L2_CNTL3), LvpRead(Hw, LVP_mmVM_CONTEXT0_CNTL), LvpRead(Hw, LVP_mmVM_CONTEXT1_CNTL));
    GuardLog("liverpool: mc: context0 start 0x%08X end 0x%08X base 0x%08X fault default 0x%08X status 0x%08X addr 0x%08X",
             LvpRead(Hw, LVP_mmVM_CONTEXT0_PAGE_TABLE_START_ADDR), LvpRead(Hw, LVP_mmVM_CONTEXT0_PAGE_TABLE_END_ADDR),
             LvpRead(Hw, LVP_mmVM_CONTEXT0_PAGE_TABLE_BASE_ADDR),
             LvpRead(Hw, LVP_mmVM_CONTEXT0_PROTECTION_FAULT_DEFAULT_ADDR),
             LvpRead(Hw, LVP_mmVM_CONTEXT0_PROTECTION_FAULT_STATUS), LvpRead(Hw, LVP_mmVM_CONTEXT0_PROTECTION_FAULT_ADDR));
    // The state of the engines and what is readable of clocks and power without an indexed access: the SMC,
    // DIDT and PCIE spaces are reached by writing an index register, and this stage writes nothing there.
    GuardLog("liverpool: state: GRBM 0x%08X 0x%08X SRBM 0x%08X 0x%08X CP_STAT 0x%08X CP_ME_CNTL 0x%08X CP_MEC_CNTL 0x%08X",
             LvpRead(Hw, LVP_mmGRBM_STATUS), LvpRead(Hw, LVP_mmGRBM_STATUS2), LvpRead(Hw, LVP_mmSRBM_STATUS),
             LvpRead(Hw, LVP_mmSRBM_STATUS2), LvpRead(Hw, LVP_mmCP_STAT), LvpRead(Hw, LVP_mmCP_ME_CNTL),
             LvpRead(Hw, LVP_mmCP_MEC_CNTL));
    GuardLog("liverpool: state: RLC cntl 0x%08X stat 0x%08X cgcg 0x%08X SDMA f32 0x%08X 0x%08X status 0x%08X 0x%08X",
             LvpRead(Hw, LVP_mmRLC_CNTL), LvpRead(Hw, LVP_mmRLC_GPM_STAT), LvpRead(Hw, LVP_mmRLC_CGCG_CGLS_CTRL),
             LvpRead(Hw, LVP_mmSDMA0_F32_CNTL), LvpRead(Hw, LVP_mmSDMA0_F32_CNTL + LVP_SDMA1_REGISTER_OFFSET),
             LvpRead(Hw, LVP_mmSDMA0_STATUS_REG), LvpRead(Hw, LVP_mmSDMA0_STATUS_REG + LVP_SDMA1_REGISTER_OFFSET));
    GuardLog("liverpool: state: IH ring 0x%08X cntl 0x%08X INTERRUPT_CNTL 0x%08X 0x%08X CP_INT_CNTL_RING0 0x%08X",
             LvpRead(Hw, LVP_mmIH_RB_CNTL), LvpRead(Hw, LVP_mmIH_CNTL), LvpRead(Hw, LVP_mmINTERRUPT_CNTL),
             LvpRead(Hw, LVP_mmINTERRUPT_CNTL2), LvpRead(Hw, LVP_mmCP_INT_CNTL_RING0));

    if (Hw->VramBytes < 0x4000000ull || (Hw->VramCpu & 0xFFFull) != 0) {
        GuardLog("liverpool: mc: FAIL the VRAM range is not a usable one");
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    owned = Hw->VramCpu + Hw->VramBytes - LVP_VRAM_OWNED_BYTES;
    if (Hw->VramMc < LVP_GART_BYTES) {
        GuardLog("liverpool: mc: FAIL VRAM overlaps the GART range at MC 0");
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    if (framebuffer < Hw->VramCpu || framebuffer + device->FramebufferLength > owned) {
        GuardLog("liverpool: mc: FAIL the framebuffer 0x%llX is not in VRAM below the range this stage owns", framebuffer);
        status = STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    // The firmware's memory map leaves 2 GiB to 6 GiB out of what it reports as RAM, and Windows must agree:
    // a page table in memory that Windows hands out would be overwritten, or would overwrite.
    if (RangeIsRam(owned, LVP_VRAM_OWNED_BYTES)) {
        GuardLog("liverpool: mc: FAIL 0x%llX..0x%llX is RAM that Windows manages", owned, owned + LVP_VRAM_OWNED_BYTES - 1);
        status = STATUS_CONFLICTING_ADDRESSES;
    }
    GuardLog("liverpool: mc: VRAM as a whole %s RAM that Windows manages",
             RangeIsRam(Hw->VramCpu, Hw->VramBytes) ? "OVERLAPS" : "is not");
    // Not a failure any more: level 2 programs both as Linux does (LvpMcProgram). Said here, so that a level 1 log
    // shows what level 2 will change.
    if (low != (ULONG)(Hw->VramMc >> 12) || high != (ULONG)(top >> 12))
        GuardLog("liverpool: mc: note, the system aperture is not the VRAM range; level 2 sets it as Linux does");
    if (agpBot <= agpTop)
        GuardLog("liverpool: mc: note, the AGP window is open (MC 0x%llX..0x%llX); level 2 closes it as Linux does",
                 (ULONGLONG)agpBot << 22, (((ULONGLONG)agpTop + 1) << 22) - 1);
    if (LvpRead(Hw, LVP_mmSRBM_STATUS) & LVP_SRBM_STATUS_MC_BUSY_MASK)
        GuardLog("liverpool: mc: note, the memory controller reports busy");
    if (NT_SUCCESS(status))
        GuardLog("liverpool: mc: PASS, stage 1 owns CPU 0x%llX..0x%llX (MC 0x%llX), the last 16 MiB of VRAM", owned,
                 owned + LVP_VRAM_OWNED_BYTES - 1, Hw->VramMc + Hw->VramBytes - LVP_VRAM_OWNED_BYTES);
    return status;
}

void LvpGartFlush(_In_ LVP_HW* Hw, ULONG Vmid)         // gmc_v7_0_flush_gpu_tlb
{
    LvpWrite(Hw, LVP_mmVM_INVALIDATE_REQUEST, 1u << Vmid);
    (void)LvpRead(Hw, LVP_mmVM_INVALIDATE_RESPONSE);
}

NTSTATUS LvpGartMap(_Inout_ LVP_HW* Hw, _Inout_ LVP_MEM* Mem)
{
    const ULONG pages = Mem->Bytes / LVP_GPU_PAGE_SIZE;
    ULONG i;

    if (Hw->GartTable == NULL || Mem->Va == NULL || Mem->Mapped) return STATUS_INVALID_DEVICE_STATE;
    if (pages == 0 || pages > LVP_GART_PAGES - Hw->GartNextPage) return STATUS_INSUFFICIENT_RESOURCES;
    Mem->GartPage = Hw->GartNextPage;
    Hw->GartNextPage += pages;
    for (i = 0; i < pages; i++)
        Hw->GartTable[Mem->GartPage + i] =
            LvpPte((ULONGLONG)Mem->Pa.QuadPart + (ULONGLONG)i * LVP_GPU_PAGE_SIZE, LVP_PTE_FLAGS_SYSTEM);
    KeMemoryBarrier();      // out of the write-combining buffers before the chip is told to look
    Mem->Gpu = (ULONGLONG)Mem->GartPage * LVP_GPU_PAGE_SIZE;
    Mem->Mapped = TRUE;
    if (Hw->GartEnabled) LvpGartFlush(Hw, 0);
    return STATUS_SUCCESS;
}

void LvpGartUnmap(_Inout_ LVP_HW* Hw, _Inout_ LVP_MEM* Mem)
{
    ULONG i;

    if (!Mem->Mapped) return;
    if (Hw->GartTable != NULL) {
        // As amdgpu_gart_unbind: the dummy page's address without the valid bit.
        for (i = 0; i < Mem->Bytes / LVP_GPU_PAGE_SIZE; i++)
            Hw->GartTable[Mem->GartPage + i] = LvpPte((ULONGLONG)Hw->Dummy.Pa.QuadPart, 0);
        KeMemoryBarrier();
        if (Hw->GartEnabled) LvpGartFlush(Hw, 0);
    }
    Mem->Mapped = FALSE;
    Mem->Gpu = 0;
}

NTSTATUS LvpVmSetPageTable(_In_ LVP_HW* Hw, ULONG Vmid, ULONGLONG TableMc)
{
    if (Vmid == 0 || Vmid > 15 || (TableMc & 0xFFFull) != 0) return STATUS_INVALID_PARAMETER;
    LvpWrite(Hw, Vmid < 8 ? LVP_mmVM_CONTEXT0_PAGE_TABLE_BASE_ADDR + Vmid : LVP_mmVM_CONTEXT8_PAGE_TABLE_BASE_ADDR + Vmid - 8,
             (ULONG)(TableMc >> 12));
    return STATUS_SUCCESS;
}

// Waits up to 100 ms for the memory controller to go idle, as gmc_v7_0_wait_for_idle (SRBM_STATUS, the VMC and MC
// busy bits). Reads only.
static BOOLEAN McIdle(_In_ LVP_HW* Hw)
{
    ULONG i;
    for (i = 0; i < 1000; i++) {
        if (!(LvpRead(Hw, LVP_mmSRBM_STATUS) & LVP_SRBM_STATUS_MC_BUSY_MASK)) return TRUE;
        KeStallExecutionProcessor(100);
    }
    return FALSE;
}

#define LVP_AGP_BOT_CLOSED 0x3FFFFu      // bottom above top: the window is closed

// The "update configuration" part of gmc_v7_0_mc_program: system aperture = VRAM, its default page in the VRAM
// this stage owns (Linux: its scratch page in VRAM), AGP window closed (base 0, top 0, bottom all ones).
static NTSTATUS LvpMcProgram(_Inout_ LVP_HW* Hw)
{
    const ULONGLONG vramEnd = Hw->VramMc + Hw->VramBytes - 1;
    // The second half of the VRAM this stage owns; the first holds the GART table.
    const ULONGLONG scratchMc = Hw->VramMc + Hw->VramBytes - LVP_VRAM_OWNED_BYTES / 2;
    const ULONG wantLow = (ULONG)(Hw->VramMc >> 12), wantHigh = (ULONG)(vramEnd >> 12);
    const ULONG wantDefault = (ULONG)(scratchMc >> 12);
    ULONG low, high, def, base, top, bot;

    Hw->SavedApertureLow = LvpRead(Hw, LVP_mmMC_VM_SYSTEM_APERTURE_LOW_ADDR);
    Hw->SavedApertureHigh = LvpRead(Hw, LVP_mmMC_VM_SYSTEM_APERTURE_HIGH_ADDR);
    Hw->SavedApertureDefault = LvpRead(Hw, LVP_mmMC_VM_SYSTEM_APERTURE_DEFAULT_ADDR);
    Hw->SavedAgpBase = LvpRead(Hw, LVP_mmMC_VM_AGP_BASE);
    Hw->SavedAgpTop = LvpRead(Hw, LVP_mmMC_VM_AGP_TOP);
    Hw->SavedAgpBot = LvpRead(Hw, LVP_mmMC_VM_AGP_BOT);
    Hw->ApertureSaved = TRUE;
    GuardLog("liverpool: mc: found aperture 0x%08X..0x%08X default 0x%08X, AGP base 0x%08X bot 0x%08X top 0x%08X",
             Hw->SavedApertureLow, Hw->SavedApertureHigh, Hw->SavedApertureDefault, Hw->SavedAgpBase, Hw->SavedAgpBot,
             Hw->SavedAgpTop);

    if (!McIdle(Hw)) GuardLog("liverpool: mc: note, the memory controller is still busy before the update");
    LvpWrite(Hw, LVP_mmMC_VM_SYSTEM_APERTURE_LOW_ADDR, wantLow);
    LvpWrite(Hw, LVP_mmMC_VM_SYSTEM_APERTURE_HIGH_ADDR, wantHigh);
    LvpWrite(Hw, LVP_mmMC_VM_SYSTEM_APERTURE_DEFAULT_ADDR, wantDefault);
    LvpWrite(Hw, LVP_mmMC_VM_AGP_BASE, 0);
    LvpWrite(Hw, LVP_mmMC_VM_AGP_TOP, 0);
    // Linux writes 0x3FFFFFF; the field is 18 bits (4 MiB units of the 40 bit space) and reads back as 0x3FFFF.
    LvpWrite(Hw, LVP_mmMC_VM_AGP_BOT, LVP_AGP_BOT_CLOSED);
    if (!McIdle(Hw)) GuardLog("liverpool: mc: note, the memory controller is still busy after the update");

    low = LvpRead(Hw, LVP_mmMC_VM_SYSTEM_APERTURE_LOW_ADDR);
    high = LvpRead(Hw, LVP_mmMC_VM_SYSTEM_APERTURE_HIGH_ADDR);
    def = LvpRead(Hw, LVP_mmMC_VM_SYSTEM_APERTURE_DEFAULT_ADDR);
    base = LvpRead(Hw, LVP_mmMC_VM_AGP_BASE);
    top = LvpRead(Hw, LVP_mmMC_VM_AGP_TOP);
    bot = LvpRead(Hw, LVP_mmMC_VM_AGP_BOT);
    GuardLog("liverpool: mc: now aperture 0x%08X..0x%08X default 0x%08X, AGP base 0x%08X bot 0x%08X top 0x%08X",
             low, high, def, base, bot, top);
    if (low != wantLow || high != wantHigh || def != wantDefault || base != 0 || top != 0 || bot != LVP_AGP_BOT_CLOSED) {
        GuardLog("liverpool: mc: FAIL the aperture registers do not read back");
        return STATUS_DEVICE_HARDWARE_ERROR;
    }
    GuardLog("liverpool: mc: PASS, system aperture = VRAM, AGP window closed");
    return STATUS_SUCCESS;
}

// Back to what level 2 found, after the GART is off again.
static void LvpMcRestore(_Inout_ LVP_HW* Hw)
{
    if (!Hw->ApertureSaved || Hw->Mmio == NULL) return;
    (void)McIdle(Hw);
    LvpWrite(Hw, LVP_mmMC_VM_AGP_BASE, Hw->SavedAgpBase);
    LvpWrite(Hw, LVP_mmMC_VM_AGP_TOP, Hw->SavedAgpTop);
    LvpWrite(Hw, LVP_mmMC_VM_AGP_BOT, Hw->SavedAgpBot);
    LvpWrite(Hw, LVP_mmMC_VM_SYSTEM_APERTURE_LOW_ADDR, Hw->SavedApertureLow);
    LvpWrite(Hw, LVP_mmMC_VM_SYSTEM_APERTURE_HIGH_ADDR, Hw->SavedApertureHigh);
    LvpWrite(Hw, LVP_mmMC_VM_SYSTEM_APERTURE_DEFAULT_ADDR, Hw->SavedApertureDefault);
    (void)McIdle(Hw);
    Hw->ApertureSaved = FALSE;
}

// Level 2.
NTSTATUS LvpGartEnable(_Inout_ LVP_HW* Hw)
{
    const ULONGLONG tableCpu = Hw->VramCpu + Hw->VramBytes - LVP_VRAM_OWNED_BYTES;
    PHYSICAL_ADDRESS physical;
    ULONG tmp, i, start, end, base, cntl;
    NTSTATUS status;

    status = LvpMcProgram(Hw);
    if (!NT_SUCCESS(status)) return status;     // LvpGartDisable puts the apertures back

    Hw->GartTableMc = Hw->VramMc + Hw->VramBytes - LVP_VRAM_OWNED_BYTES;
    physical.QuadPart = (LONGLONG)tableCpu;
    Hw->GartTableProtect = PAGE_WRITECOMBINE;
    Hw->GartTable = (volatile ULONGLONG*)MmMapIoSpaceEx(physical, (SIZE_T)LVP_VRAM_OWNED_BYTES, PAGE_READWRITE | PAGE_WRITECOMBINE);
    if (Hw->GartTable == NULL) {
        Hw->GartTableProtect = PAGE_NOCACHE;
        Hw->GartTable = (volatile ULONGLONG*)MmMapIoSpaceEx(physical, (SIZE_T)LVP_VRAM_OWNED_BYTES, PAGE_READWRITE | PAGE_NOCACHE);
    }
    if (Hw->GartTable == NULL) {
        GuardLog("liverpool: gart: FAIL the page table at CPU 0x%llX is not mapped", tableCpu);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    status = LvpMemAllocate(&Hw->Dummy, LVP_GPU_PAGE_SIZE);
    if (!NT_SUCCESS(status)) {
        GuardLog("liverpool: gart: FAIL no dummy page");
        return status;
    }
    for (i = 0; i < LVP_GART_PAGES; i++) Hw->GartTable[i] = LvpPte((ULONGLONG)Hw->Dummy.Pa.QuadPart, 0);
    KeMemoryBarrier();
    Hw->GartNextPage = LVP_GART_FIRST_PAGE;
    // The table reads back through the same mapping: its two ends, as a check of the mapping, not of the chip.
    if (Hw->GartTable[0] != LvpPte((ULONGLONG)Hw->Dummy.Pa.QuadPart, 0) ||
        Hw->GartTable[LVP_GART_PAGES - 1] != LvpPte((ULONGLONG)Hw->Dummy.Pa.QuadPart, 0)) {
        GuardLog("liverpool: gart: FAIL the page table does not hold what was written to it");
        return STATUS_DEVICE_DATA_ERROR;
    }

    Hw->SavedL1Tlb = LvpRead(Hw, LVP_mmMC_VM_MX_L1_TLB_CNTL);
    Hw->SavedL2Cntl = LvpRead(Hw, LVP_mmVM_L2_CNTL);
    Hw->SavedL2Cntl3 = LvpRead(Hw, LVP_mmVM_L2_CNTL3);
    Hw->SavedContext0Cntl = LvpRead(Hw, LVP_mmVM_CONTEXT0_CNTL);
    Hw->SavedContext0Cntl2 = LvpRead(Hw, LVP_mmVM_CONTEXT0_CNTL2);
    Hw->SavedContext0Start = LvpRead(Hw, LVP_mmVM_CONTEXT0_PAGE_TABLE_START_ADDR);
    Hw->SavedContext0End = LvpRead(Hw, LVP_mmVM_CONTEXT0_PAGE_TABLE_END_ADDR);
    Hw->SavedContext0Base = LvpRead(Hw, LVP_mmVM_CONTEXT0_PAGE_TABLE_BASE_ADDR);
    Hw->SavedContext0Fault = LvpRead(Hw, LVP_mmVM_CONTEXT0_PROTECTION_FAULT_DEFAULT_ADDR);
    Hw->GartSaved = TRUE;

    // gmc_v7_0_gart_enable. TLB control: addresses outside the system aperture go through the page table.
    tmp = Hw->SavedL1Tlb;
    tmp |= LVP_L1_TLB_ENABLE | LVP_L1_TLB_FRAGMENT_PROCESSING | LVP_L1_TLB_ADVANCED_DRIVER_MODEL;
    tmp = (tmp & ~LVP_L1_TLB_SYSTEM_ACCESS_MODE_MASK) | (3u << LVP_L1_TLB_SYSTEM_ACCESS_MODE_SHIFT);
    tmp &= ~LVP_L1_TLB_SYSTEM_APERTURE_UNMAPPED_ACCESS;
    LvpWrite(Hw, LVP_mmMC_VM_MX_L1_TLB_CNTL, tmp);
    // L2 cache.
    tmp = Hw->SavedL2Cntl;
    tmp |= LVP_L2_ENABLE_CACHE | LVP_L2_FRAGMENT_PROCESSING | LVP_L2_PTE_CACHE_LRU_UPDATE_BY_WRITE |
           LVP_L2_PDE0_CACHE_LRU_UPDATE_BY_WRITE | LVP_L2_DEFAULT_PAGE_OUT_TO_SYSTEM_MEMORY;
    tmp = (tmp & ~LVP_L2_EFFECTIVE_QUEUE_SIZE_MASK) | (7u << LVP_L2_EFFECTIVE_QUEUE_SIZE_SHIFT);
    tmp = (tmp & ~LVP_L2_CONTEXT1_IDENTITY_ACCESS_MODE_MASK) | (1u << LVP_L2_CONTEXT1_IDENTITY_ACCESS_MODE_SHIFT);
    LvpWrite(Hw, LVP_mmVM_L2_CNTL, tmp);
    LvpWrite(Hw, LVP_mmVM_L2_CNTL2, LVP_L2_CNTL2_INVALIDATE_ALL_L1_TLBS | LVP_L2_CNTL2_INVALIDATE_L2_CACHE);
    // Fragment size 9 (2 MiB), the value amdgpu_vm_adjust_size gives this chip.
    tmp = Hw->SavedL2Cntl3 | LVP_L2_CNTL3_BIGK_ASSOCIATIVITY;
    tmp = (tmp & ~LVP_L2_CNTL3_BANK_SELECT_MASK) | 9u;
    tmp = (tmp & ~LVP_L2_CNTL3_BIGK_FRAGMENT_SIZE_MASK) | (9u << LVP_L2_CNTL3_BIGK_FRAGMENT_SIZE_SHIFT);
    LvpWrite(Hw, LVP_mmVM_L2_CNTL3, tmp);
    // Context 0: a flat table for MC 0 .. 512 MiB.
    LvpWrite(Hw, LVP_mmVM_CONTEXT0_PAGE_TABLE_START_ADDR, 0);
    LvpWrite(Hw, LVP_mmVM_CONTEXT0_PAGE_TABLE_END_ADDR, (ULONG)((LVP_GART_BYTES - 1) >> 12));
    LvpWrite(Hw, LVP_mmVM_CONTEXT0_PAGE_TABLE_BASE_ADDR, (ULONG)(Hw->GartTableMc >> 12));
    LvpWrite(Hw, LVP_mmVM_CONTEXT0_PROTECTION_FAULT_DEFAULT_ADDR, (ULONG)((ULONGLONG)Hw->Dummy.Pa.QuadPart >> 12));
    LvpWrite(Hw, LVP_mmVM_CONTEXT0_CNTL2, 0);
    tmp = Hw->SavedContext0Cntl;
    tmp |= LVP_VM_CONTEXT_ENABLE | LVP_VM_CONTEXT_RANGE_FAULT_ENABLE_DEFAULT;
    tmp &= ~LVP_VM_CONTEXT_PAGE_TABLE_DEPTH_MASK;
    LvpWrite(Hw, LVP_mmVM_CONTEXT0_CNTL, tmp);
    for (i = 0; i < 3; i++) LvpWrite(Hw, LVP_mmVM_UNNAMED_575 + i, 0);
    Hw->GartEnabled = TRUE;
    LvpGartFlush(Hw, 0);

    // No engine runs yet, so nothing can read through the GART at this level: the registers are the test. The
    // first reader is the CP at level 4, which fetches its ring through this table.
    start = LvpRead(Hw, LVP_mmVM_CONTEXT0_PAGE_TABLE_START_ADDR);
    end = LvpRead(Hw, LVP_mmVM_CONTEXT0_PAGE_TABLE_END_ADDR);
    base = LvpRead(Hw, LVP_mmVM_CONTEXT0_PAGE_TABLE_BASE_ADDR);
    cntl = LvpRead(Hw, LVP_mmVM_CONTEXT0_CNTL);
    GuardLog("liverpool: gart: table MC 0x%llX CPU 0x%llX %s, context0 0x%08X..0x%08X base 0x%08X cntl 0x%08X",
             Hw->GartTableMc, tableCpu, Hw->GartTableProtect == PAGE_WRITECOMBINE ? "write combined" : "uncached", start,
             end, base, cntl);
    GuardLog("liverpool: gart: L1 TLB 0x%08X L2 0x%08X 0x%08X fault status 0x%08X dummy page 0x%llX",
             LvpRead(Hw, LVP_mmMC_VM_MX_L1_TLB_CNTL), LvpRead(Hw, LVP_mmVM_L2_CNTL), LvpRead(Hw, LVP_mmVM_L2_CNTL3),
             LvpRead(Hw, LVP_mmVM_CONTEXT0_PROTECTION_FAULT_STATUS), (ULONGLONG)Hw->Dummy.Pa.QuadPart);
    if (start != 0 || end != (ULONG)((LVP_GART_BYTES - 1) >> 12) || base != (ULONG)(Hw->GartTableMc >> 12) ||
        !(cntl & LVP_VM_CONTEXT_ENABLE) || !(LvpRead(Hw, LVP_mmMC_VM_MX_L1_TLB_CNTL) & LVP_L1_TLB_ENABLE)) {
        GuardLog("liverpool: gart: FAIL the registers do not read back");
        return STATUS_DEVICE_HARDWARE_ERROR;
    }
    GuardLog("liverpool: gart: PASS, 4 GiB at MC 0 for VMID 0");
    return STATUS_SUCCESS;
}

void LvpGartDisable(_Inout_ LVP_HW* Hw, BOOLEAN Quiet)
{
    if (Quiet) return;      // the halted engines do not use it, and the next owner programs its own
    if (Hw->GartSaved && Hw->Mmio != NULL) {
        // Context 0 first, then the caches, each back to the value level 2 found.
        LvpWrite(Hw, LVP_mmVM_CONTEXT0_CNTL, Hw->SavedContext0Cntl);
        LvpWrite(Hw, LVP_mmVM_CONTEXT0_CNTL2, Hw->SavedContext0Cntl2);
        LvpWrite(Hw, LVP_mmVM_CONTEXT0_PAGE_TABLE_BASE_ADDR, Hw->SavedContext0Base);
        LvpWrite(Hw, LVP_mmVM_CONTEXT0_PAGE_TABLE_START_ADDR, Hw->SavedContext0Start);
        LvpWrite(Hw, LVP_mmVM_CONTEXT0_PAGE_TABLE_END_ADDR, Hw->SavedContext0End);
        LvpWrite(Hw, LVP_mmVM_CONTEXT0_PROTECTION_FAULT_DEFAULT_ADDR, Hw->SavedContext0Fault);
        LvpWrite(Hw, LVP_mmMC_VM_MX_L1_TLB_CNTL, Hw->SavedL1Tlb);
        LvpWrite(Hw, LVP_mmVM_L2_CNTL, Hw->SavedL2Cntl);
        LvpWrite(Hw, LVP_mmVM_L2_CNTL3, Hw->SavedL2Cntl3);
        LvpWrite(Hw, LVP_mmVM_L2_CNTL2, LVP_L2_CNTL2_INVALIDATE_ALL_L1_TLBS | LVP_L2_CNTL2_INVALIDATE_L2_CACHE);
        LvpGartFlush(Hw, 0);
    }
    Hw->GartSaved = Hw->GartEnabled = FALSE;
    LvpMcRestore(Hw);
    if (Hw->GartTable != NULL) {
        MmUnmapIoSpace((PVOID)(ULONG_PTR)Hw->GartTable, (SIZE_T)LVP_VRAM_OWNED_BYTES);
        Hw->GartTable = NULL;
    }
    LvpMemFree(&Hw->Dummy);
}
