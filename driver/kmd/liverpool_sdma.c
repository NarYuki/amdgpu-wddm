// SPDX-License-Identifier: MIT
// Liverpool (PS4) chip layer of the ps4gpu port. Derived in part from the MIT-licensed Linux amdgpu driver
// (Copyright Advanced Micro Devices, Inc.); usable outside the PolyForm-NC tree it is compiled into.
// PlayStation 4 "Liverpool", stage 1, level 5: the two SDMA engines.
//
// Follows cik_sdma.c of the Linux amdgpu driver (MIT license, Copyright Advanced Micro Devices, Inc.), in the
// order of cik_sdma_start: cik_sdma_load_microcode, cik_sdma_enable(false), cik_ctx_switch_enable(true),
// cik_sdma_gfx_resume, then cik_sdma_ring_test_ring for each engine. The ring test is Liverpool's own branch of
// that function: a CONSTANT_FILL of four bytes, because SDMA_OPCODE_WRITE does not work in the ring on this chip.
// The stop is cik_sdma_hw_fini. No SDMA interrupt source is enabled: the test polls, as Linux's does.
#include "bc250kmd.h"
#include "liverpool_hw.h"

static ULONG Offset(const LVP_RING* Ring) { return Ring->Instance ? LVP_SDMA1_REGISTER_OFFSET : 0; }

static void SdmaSetWptr(LVP_HW* Hw, LVP_RING* Ring)            // cik_sdma_ring_set_wptr: bytes
{
    LvpWrite(Hw, LVP_mmSDMA0_GFX_RB_WPTR + Offset(Ring), (Ring->Wptr << 2) & 0x3FFFCu);
}

static ULONG SdmaGetRptr(LVP_HW* Hw, LVP_RING* Ring)
{
    return ((LvpRead(Hw, LVP_mmSDMA0_GFX_RB_RPTR + Offset(Ring)) & 0x3FFFCu) >> 2) & (Ring->Dwords - 1);
}

static void SrbmSelectVmid(_In_ LVP_HW* Hw, ULONG Vmid)        // cik_srbm_select(0, 0, 0, vmid)
{
    LvpWrite(Hw, LVP_mmSRBM_GFX_CNTL, Vmid << LVP_SRBM_GFX_CNTL_VMID_SHIFT);
}

static void SdmaHalt(_In_ LVP_HW* Hw)                          // cik_sdma_enable(false)
{
    ULONG i, offset;
    for (i = 0; i < 2; i++) {
        offset = i ? LVP_SDMA1_REGISTER_OFFSET : 0;
        // cik_sdma_gfx_stop.
        LvpWrite(Hw, LVP_mmSDMA0_GFX_RB_CNTL + offset,
                 LvpRead(Hw, LVP_mmSDMA0_GFX_RB_CNTL + offset) & ~LVP_SDMA_RB_CNTL_RB_ENABLE);
        LvpWrite(Hw, LVP_mmSDMA0_GFX_IB_CNTL + offset, 0);
    }
    for (i = 0; i < 2; i++) {
        offset = i ? LVP_SDMA1_REGISTER_OFFSET : 0;
        LvpWrite(Hw, LVP_mmSDMA0_F32_CNTL + offset, LvpRead(Hw, LVP_mmSDMA0_F32_CNTL + offset) | LVP_SDMA_F32_CNTL_HALT);
    }
}

// cik_sdma_soft_reset: SRBM_SOFT_RESET with the two SDMA bits and no other. Measured on the console: an SDMA1 that
// ran once in this boot and was halted does not fetch its ring again after a second microcode load (ring test
// times out, status not idle); the firmware's loader pulses these same two bits before the operating system starts,
// which is the state in which the first start works. The register also holds the display controller's reset bit:
// it is never set here, and a register that reads back with it set is left alone.
static BOOLEAN SdmaSoftReset(_In_ LVP_HW* Hw)
{
    const ULONG bits = LVP_SRBM_SOFT_RESET_SDMA | LVP_SRBM_SOFT_RESET_SDMA1;
    const ULONG before = LvpRead(Hw, LVP_mmSRBM_SOFT_RESET);

    if (before & LVP_SRBM_SOFT_RESET_DC) return FALSE;
    LvpWrite(Hw, LVP_mmSRBM_SOFT_RESET, before | bits);
    (void)LvpRead(Hw, LVP_mmSRBM_SOFT_RESET);
    KeStallExecutionProcessor(50);
    LvpWrite(Hw, LVP_mmSRBM_SOFT_RESET, before & ~bits);
    (void)LvpRead(Hw, LVP_mmSRBM_SOFT_RESET);
    KeStallExecutionProcessor(50);
    return TRUE;
}

static NTSTATUS SdmaRingTests(_Inout_ LVP_HW* Hw);

NTSTATUS LvpSdmaStart(_Inout_ LVP_HW* Hw)
{
    NTSTATUS status = STATUS_SUCCESS;
    ULONG i;

    if (!Hw->FwLoaded || Hw->WbData == NULL) return STATUS_INVALID_DEVICE_STATE;
    for (i = 0; i < 2 && NT_SUCCESS(status); i++) {
        status = LvpRingCreate(Hw, &Hw->Sdma[i], i ? "sdma1" : "sdma0", LVP_SDMA_RING_BYTES, 0xF, LVP_SDMA_NOP);
        Hw->Sdma[i].Instance = i;
        Hw->Sdma[i].SetWptr = SdmaSetWptr;
        Hw->Sdma[i].GetRptr = SdmaGetRptr;
    }
    if (!NT_SUCCESS(status)) {
        GuardLog("liverpool: sdma: FAIL no ring memory 0x%08X", (ULONG)status);
        return status;
    }

    // cik_sdma_load_microcode: both engines halted, then each microcode RAM.
    status = LvpSdmaResume(Hw);
    if (!NT_SUCCESS(status)) return status;
    return SdmaRingTests(Hw);
}

// cik_sdma_start on rings that already exist: halt, the SRBM soft reset (a second microcode load in one boot needs
// it), microcode, ring registers, unhalt. Used by the start above and by the adapter reset of the full table
// (liverpool_wddm.c), which reuses the rings from position 0. PASSIVE_LEVEL.
NTSTATUS LvpSdmaResume(_Inout_ LVP_HW* Hw)
{
    ULONG i, j, offset, cntl;
    ULONGLONG address;
    static const ULONG rptrSlot[2] = { LVP_WB_SDMA0_RPTR, LVP_WB_SDMA1_RPTR };

    Hw->SdmaTouched = TRUE;
    Hw->SdmaRunning = FALSE;
    SdmaHalt(Hw);
    if (!SdmaSoftReset(Hw)) GuardLog("liverpool: sdma: note, SRBM_SOFT_RESET holds the display bit; no SDMA reset");
    SdmaHalt(Hw);
    for (i = 0; i < 2; i++) {
        offset = i ? LVP_SDMA1_REGISTER_OFFSET : 0;
        LvpUcodeWrite(Hw, &Hw->Fw[LVP_FW_SDMA + i], LVP_mmSDMA0_UCODE_ADDR + offset, LVP_mmSDMA0_UCODE_DATA + offset);
    }
    SdmaHalt(Hw);
    // cik_ctx_switch_enable(true), with the default phase quantum.
    for (i = 0; i < 2; i++) {
        offset = i ? LVP_SDMA1_REGISTER_OFFSET : 0;
        LvpWrite(Hw, LVP_mmSDMA0_PHASE0_QUANTUM + offset, LVP_SDMA_PHASE_QUANTUM);
        LvpWrite(Hw, LVP_mmSDMA0_PHASE1_QUANTUM + offset, LVP_SDMA_PHASE_QUANTUM);
        LvpWrite(Hw, LVP_mmSDMA0_CNTL + offset, LvpRead(Hw, LVP_mmSDMA0_CNTL + offset) | LVP_SDMA_CNTL_AUTO_CTXSW_ENABLE);
    }
    // cik_sdma_gfx_resume.
    for (i = 0; i < 2; i++) {
        offset = i ? LVP_SDMA1_REGISTER_OFFSET : 0;
        for (j = 0; j < 16; j++) {
            SrbmSelectVmid(Hw, j);
            LvpWrite(Hw, LVP_mmSDMA0_GFX_VIRTUAL_ADDR + offset, 0);
            LvpWrite(Hw, LVP_mmSDMA0_GFX_APE1_CNTL + offset, 0);
        }
        SrbmSelectVmid(Hw, 0);
        LvpWrite(Hw, LVP_mmSDMA0_TILING_CONFIG + offset, LVP_SDMA_TILING_CONFIG);
        LvpWrite(Hw, LVP_mmSDMA0_SEM_INCOMPLETE_TIMER_CNTL + offset, 0);
        LvpWrite(Hw, LVP_mmSDMA0_SEM_WAIT_FAIL_TIMER_CNTL + offset, 0);
        LvpRingReset(&Hw->Sdma[i]);
        cntl = LvpDwordRbSize(LVP_SDMA_RING_BYTES);
        LvpWrite(Hw, LVP_mmSDMA0_GFX_RB_CNTL + offset, cntl);
        LvpWrite(Hw, LVP_mmSDMA0_GFX_RB_RPTR + offset, 0);
        LvpWrite(Hw, LVP_mmSDMA0_GFX_RB_WPTR + offset, 0);
        LvpWrite(Hw, LVP_mmSDMA0_GFX_IB_RPTR + offset, 0);
        LvpWrite(Hw, LVP_mmSDMA0_GFX_IB_OFFSET + offset, 0);
        address = Hw->Wb.Gpu + rptrSlot[i] * 4;
        LvpWrite(Hw, LVP_mmSDMA0_GFX_RB_RPTR_ADDR_HI + offset, (ULONG)(address >> 32));
        LvpWrite(Hw, LVP_mmSDMA0_GFX_RB_RPTR_ADDR_LO + offset, (ULONG)address & 0xFFFFFFFCu);
        cntl |= LVP_SDMA_RB_CNTL_RPTR_WRITEBACK_ENABLE;
        LvpWrite(Hw, LVP_mmSDMA0_GFX_RB_BASE + offset, (ULONG)(Hw->Sdma[i].Mem.Gpu >> 8));
        LvpWrite(Hw, LVP_mmSDMA0_GFX_RB_BASE_HI + offset, (ULONG)(Hw->Sdma[i].Mem.Gpu >> 40));
        LvpWrite(Hw, LVP_mmSDMA0_GFX_RB_WPTR + offset, 0);
        LvpWrite(Hw, LVP_mmSDMA0_GFX_RB_CNTL + offset, cntl | LVP_SDMA_RB_CNTL_RB_ENABLE);
        LvpWrite(Hw, LVP_mmSDMA0_GFX_IB_CNTL + offset, LVP_SDMA_IB_CNTL_IB_ENABLE);
    }
    // cik_sdma_enable(true).
    for (i = 0; i < 2; i++) {
        offset = i ? LVP_SDMA1_REGISTER_OFFSET : 0;
        LvpWrite(Hw, LVP_mmSDMA0_F32_CNTL + offset, LvpRead(Hw, LVP_mmSDMA0_F32_CNTL + offset) & ~LVP_SDMA_F32_CNTL_HALT);
    }
    Hw->SdmaRunning = TRUE;
    return STATUS_SUCCESS;
}

static NTSTATUS SdmaRingTests(_Inout_ LVP_HW* Hw)
{
    static const ULONG rptrSlot[2] = { LVP_WB_SDMA0_RPTR, LVP_WB_SDMA1_RPTR };
    static const ULONG testSlot[2] = { LVP_WB_SDMA0_TEST, LVP_WB_SDMA1_TEST };
    NTSTATUS status = STATUS_SUCCESS;
    ULONG i, offset, waited, value, packet[5];

    // cik_sdma_ring_test_ring, CHIP_LIVERPOOL.
    for (i = 0; i < 2; i++) {
        offset = i ? LVP_SDMA1_REGISTER_OFFSET : 0;
        Hw->WbData[testSlot[i]] = 0xCAFEDEADu;
        KeMemoryBarrier();
        value = 0xCAFEDEADu;
        if (LvpRingSubmit(Hw, &Hw->Sdma[i], packet,
                          LvpEmitSdmaFill(packet, Hw->Wb.Gpu + testSlot[i] * 4, 0xDEADBEEFu, 4))) {
            for (waited = 0; waited < LVP_POLL_US; waited += 10) {
                value = Hw->WbData[testSlot[i]];
                if (value == 0xDEADBEEFu) break;
                KeStallExecutionProcessor(10);
            }
        } else waited = 0;
        GuardLog("liverpool: sdma%lu: version %lu feature %lu, test 0x%08X after %lu us, rptr 0x%X (write-back 0x%X) status 0x%08X f32 0x%08X",
                 i, Hw->Fw[LVP_FW_SDMA + i].Info.Version, Hw->Fw[LVP_FW_SDMA + i].Info.Feature, value, waited,
                 LvpRead(Hw, LVP_mmSDMA0_GFX_RB_RPTR + offset), Hw->WbData[rptrSlot[i]],
                 LvpRead(Hw, LVP_mmSDMA0_STATUS_REG + offset), LvpRead(Hw, LVP_mmSDMA0_F32_CNTL + offset));
        if (value != 0xDEADBEEFu) {
            GuardLog("liverpool: sdma%lu: FAIL ring test, fault status 0x%08X addr 0x%08X", i,
                     LvpRead(Hw, LVP_mmVM_CONTEXT0_PROTECTION_FAULT_STATUS),
                     LvpRead(Hw, LVP_mmVM_CONTEXT0_PROTECTION_FAULT_ADDR));
            status = STATUS_IO_TIMEOUT;
        } else GuardLog("liverpool: sdma%lu: PASS ring test (CONSTANT_FILL through the GART)", i);
    }
    return status;
}

void LvpSdmaStop(_Inout_ LVP_HW* Hw, BOOLEAN Quiet)
{
    ULONG i, offset;

    if (Hw->Mmio != NULL && Hw->SdmaTouched) {
        // cik_sdma_hw_fini: context switching off, then both engines halted.
        for (i = 0; i < 2; i++) {
            offset = i ? LVP_SDMA1_REGISTER_OFFSET : 0;
            LvpWrite(Hw, LVP_mmSDMA0_CNTL + offset, LvpRead(Hw, LVP_mmSDMA0_CNTL + offset) & ~LVP_SDMA_CNTL_AUTO_CTXSW_ENABLE);
        }
        SdmaHalt(Hw);
    }
    Hw->SdmaRunning = FALSE;
    if (Quiet) return;
    if (Hw->SdmaTouched)
        GuardLog("liverpool: sdma: halted, f32 0x%08X 0x%08X", LvpRead(Hw, LVP_mmSDMA0_F32_CNTL),
                 LvpRead(Hw, LVP_mmSDMA0_F32_CNTL + LVP_SDMA1_REGISTER_OFFSET));
    Hw->SdmaTouched = FALSE;
    for (i = 0; i < 2; i++) LvpRingDestroy(Hw, &Hw->Sdma[i]);
}
