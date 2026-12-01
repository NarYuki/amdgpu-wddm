// SPDX-License-Identifier: MIT
// Liverpool (PS4) chip layer of the ps4gpu port. Derived in part from the MIT-licensed Linux amdgpu driver
// (Copyright Advanced Micro Devices, Inc.); usable outside the PolyForm-NC tree it is compiled into.
// PlayStation 4 "Liverpool", stage 1, level 4: the RLC, the CP and the GFX ring.
//
// Follows gfx_v7_0.c of the Linux amdgpu driver (MIT license, Copyright Advanced Micro Devices, Inc.), in the
// order of gfx_v7_0_hw_init: gfx_v7_0_rlc_resume, then gfx_v7_0_cp_resume (gfx_v7_0_cp_gfx_load_microcode,
// gfx_v7_0_cp_gfx_resume, gfx_v7_0_cp_gfx_start, gfx_v7_0_ring_test_ring), and gfx_v7_0_ring_emit_fence_gfx for
// the interrupt test. What is left out, and why:
//
//   - gfx_v7_0_constants_init is liverpool_constants.c (called after the soft reset, before the RLC), without
//     DMIF_ADDR_CALC (a display register) and HDP_ADDR_CONFIG.
//   - The compute micro engines. They are halted (gfx_v7_0_cp_compute_enable(false)) and stay halted; their
//     microcode, the MEC HPD buffers and the compute queues are stage 2.
//   - Power gating and clock gating (gfx_v7_0_init_pg, the CGCG/MGCG enables). Linux has them off for this chip
//     as well (cik.c: pg_flags 0); the RLC needs no save/restore or clear-state buffer without them.
//   - The CNTX_BUSY and CNTX_EMPTY ("GUI idle") interrupts, which Linux enables for clock gating. Here they are
//     turned off and stay off, so the IH ring only ever holds what a test asked for.
//
// The only reset is gfx_v7_0_rlc_reset: GRBM_SOFT_RESET with the RLC bit alone. GRBM_SOFT_RESET has no display
// bit at all (CP, RLC, GFX and their sub-blocks); the SRBM soft reset, which does have one, is never written.
#include "bc250kmd.h"
#include "liverpool_hw.h"
#include "liverpool_clearstate.h"

#define LVP_START_STREAM_DWORDS 1024u

static void GfxSetWptr(LVP_HW* Hw, LVP_RING* Ring)     // gfx_v7_0_ring_set_wptr_gfx
{
    LvpWrite(Hw, LVP_mmCP_RB0_WPTR, Ring->Wptr);
    (void)LvpRead(Hw, LVP_mmCP_RB0_WPTR);
}

static ULONG GfxGetRptr(LVP_HW* Hw, LVP_RING* Ring)
{
    // The register, not the write-back slot: valid from the moment the ring is programmed.
    return LvpRead(Hw, LVP_mmCP_RB0_RPTR) & (Ring->Dwords - 1);
}

static void SelectSeSh(_In_ LVP_HW* Hw, ULONG Se, ULONG Sh)        // gfx_v7_0_select_se_sh, instance broadcast
{
    ULONG data = LVP_GRBM_GFX_INDEX_INSTANCE_BROADCAST_WRITES;
    if (Se == 0xFFFFFFFFu && Sh == 0xFFFFFFFFu)
        data |= LVP_GRBM_GFX_INDEX_SH_BROADCAST_WRITES | LVP_GRBM_GFX_INDEX_SE_BROADCAST_WRITES;
    else
        data |= (Sh << LVP_GRBM_GFX_INDEX_SH_INDEX_SHIFT) | (Se << LVP_GRBM_GFX_INDEX_SE_INDEX_SHIFT);
    LvpWrite(Hw, LVP_mmGRBM_GFX_INDEX, data);
}

static void GuiIdleInterruptsOff(_In_ LVP_HW* Hw)      // gfx_v7_0_enable_gui_idle_interrupt(false)
{
    LvpWrite(Hw, LVP_mmCP_INT_CNTL_RING0, LvpRead(Hw, LVP_mmCP_INT_CNTL_RING0) &
             ~(LVP_CP_INT_CNTL_CNTX_BUSY_INT_ENABLE | LVP_CP_INT_CNTL_CNTX_EMPTY_INT_ENABLE));
}

static BOOLEAN WaitForRlcSerdes(_In_ LVP_HW* Hw)       // gfx_v7_0_wait_for_rlc_serdes
{
    BOOLEAN idle = TRUE;
    ULONG se, sh;

    for (se = 0; se < LVP_MAX_SHADER_ENGINES; se++)
        for (sh = 0; sh < LVP_MAX_SH_PER_SE; sh++) {
            SelectSeSh(Hw, se, sh);
            if (!LvpWait(Hw, LVP_mmRLC_SERDES_CU_MASTER_BUSY, 0xFFFFFFFFu, 0)) idle = FALSE;
        }
    SelectSeSh(Hw, 0xFFFFFFFFu, 0xFFFFFFFFu);
    if (!LvpWait(Hw, LVP_mmRLC_SERDES_NONCU_MASTER_BUSY, LVP_RLC_SERDES_NONCU_BUSY_MASK, 0)) idle = FALSE;
    return idle;
}

static void CpHalt(_In_ LVP_HW* Hw)                    // gfx_v7_0_cp_gfx_enable(false)
{
    LvpWrite(Hw, LVP_mmCP_ME_CNTL, LVP_CP_ME_CNTL_ME_HALT | LVP_CP_ME_CNTL_PFP_HALT | LVP_CP_ME_CNTL_CE_HALT);
}

// gfx_v7_0_soft_reset, the reset itself: with the CP halted and the RLC stopped, the memory controller's GFX port
// stalled and cleared, GRBM_SOFT_RESET with the RLC, GFX, CP, CPF, CPC and CPG bits, SRBM_SOFT_RESET with the GRBM
// and SEM bits, and the stall released. None of these is the display controller's bit (SRBM bit 5), which is never
// set; a register that reads with it set is left alone.
//
// Measured on the console: a CP that stopped on a faulting indirect buffer does not fetch its ring again after a
// halt and a new microcode load (rptr stays 0); it does after this reset. So every start begins with it, and it is
// the engine reset a timeout recovery needs.
static void GfxSoftReset(_In_ LVP_HW* Hw)
{
    const ULONG grbm = LVP_GRBM_SOFT_RESET_RLC | LVP_GRBM_SOFT_RESET_GFX | LVP_GRBM_SOFT_RESET_CP |
                       LVP_GRBM_SOFT_RESET_CPF | LVP_GRBM_SOFT_RESET_CPC | LVP_GRBM_SOFT_RESET_CPG;
    const ULONG srbm = LVP_SRBM_SOFT_RESET_GRBM | LVP_SRBM_SOFT_RESET_SEM;
    ULONG tmp;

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
    tmp = LvpRead(Hw, LVP_mmSRBM_SOFT_RESET);
    if (!(tmp & LVP_SRBM_SOFT_RESET_DC)) {
        LvpWrite(Hw, LVP_mmSRBM_SOFT_RESET, tmp | srbm);
        (void)LvpRead(Hw, LVP_mmSRBM_SOFT_RESET);
        KeStallExecutionProcessor(100);
        LvpWrite(Hw, LVP_mmSRBM_SOFT_RESET, tmp & ~srbm);
        (void)LvpRead(Hw, LVP_mmSRBM_SOFT_RESET);
        KeStallExecutionProcessor(100);
    }
    tmp = LvpRead(Hw, LVP_mmGMCON_DEBUG);
    LvpWrite(Hw, LVP_mmGMCON_DEBUG, tmp & ~(LVP_GMCON_DEBUG_GFX_STALL | LVP_GMCON_DEBUG_GFX_CLEAR));
    KeStallExecutionProcessor(100);
}

static void RlcResume(_Inout_ LVP_HW* Hw)              // gfx_v7_0_rlc_resume
{
    ULONG tmp;

    Hw->RlcTouched = TRUE;
    // gfx_v7_0_rlc_stop.
    LvpWrite(Hw, LVP_mmRLC_CNTL, 0);
    GuiIdleInterruptsOff(Hw);
    if (!WaitForRlcSerdes(Hw)) GuardLog("liverpool: rlc: note, the serdes did not go idle after the stop");
    // Clock gating off.
    LvpWrite(Hw, LVP_mmRLC_CGCG_CGLS_CTRL, LvpRead(Hw, LVP_mmRLC_CGCG_CGLS_CTRL) & 0xFFFFFFFCu);
    // gfx_v7_0_rlc_reset: the RLC bit, and no other.
    tmp = LvpRead(Hw, LVP_mmGRBM_SOFT_RESET);
    LvpWrite(Hw, LVP_mmGRBM_SOFT_RESET, tmp | LVP_GRBM_SOFT_RESET_RLC);
    KeStallExecutionProcessor(50);
    LvpWrite(Hw, LVP_mmGRBM_SOFT_RESET, tmp & ~LVP_GRBM_SOFT_RESET_RLC);
    KeStallExecutionProcessor(50);

    LvpWrite(Hw, LVP_mmRLC_LB_CNTR_INIT, 0);
    LvpWrite(Hw, LVP_mmRLC_LB_CNTR_MAX, 0x00008000);
    SelectSeSh(Hw, 0xFFFFFFFFu, 0xFFFFFFFFu);
    LvpWrite(Hw, LVP_mmRLC_LB_INIT_CU_MASK, 0xFFFFFFFFu);
    LvpWrite(Hw, LVP_mmRLC_LB_PARAMS, 0x00600408);
    LvpWrite(Hw, LVP_mmRLC_LB_CNTL, 0x80000004);
    LvpWrite(Hw, LVP_mmRLC_MC_CNTL, 0);
    LvpWrite(Hw, LVP_mmRLC_UCODE_CNTL, 0);
    LvpUcodeWrite(Hw, &Hw->Fw[LVP_FW_RLC], LVP_mmRLC_GPM_UCODE_ADDR, LVP_mmRLC_GPM_UCODE_DATA);
    // gfx_v7_0_enable_lbpw(false).
    LvpWrite(Hw, LVP_mmRLC_LB_CNTL, LvpRead(Hw, LVP_mmRLC_LB_CNTL) & ~LVP_RLC_LB_CNTL_LOAD_BALANCE_ENABLE);
    // gfx_v7_0_rlc_start, without its interrupt enable.
    LvpWrite(Hw, LVP_mmRLC_CNTL, LVP_RLC_CNTL_ENABLE_F32);
    KeStallExecutionProcessor(50);
}

// gfx_v7_0_cp_gfx_start's stream: the CE partitions, the clear state of every context register, CLEAR_STATE.
static ULONG BuildStartStream(_Out_writes_(LVP_START_STREAM_DWORDS) ULONG* Out)
{
    const struct cs_section_def* section;
    const struct cs_extent_def* extent;
    ULONG n = 0, i;

    Out[n++] = LvpPacket3(LVP_PACKET3_SET_BASE, 2);
    Out[n++] = LVP_PACKET3_CE_PARTITION_BASE;
    Out[n++] = 0x8000;
    Out[n++] = 0x8000;
    Out[n++] = LvpPacket3(LVP_PACKET3_PREAMBLE_CNTL, 0);
    Out[n++] = LVP_PACKET3_PREAMBLE_BEGIN_CLEAR_STATE;
    Out[n++] = LvpPacket3(LVP_PACKET3_CONTEXT_CONTROL, 1);
    Out[n++] = 0x80000000u;
    Out[n++] = 0x80000000u;
    for (section = ci_cs_data; section->section != NULL; section++) {
        if (section->id != SECT_CONTEXT) continue;
        for (extent = section->section; extent->extent != NULL; extent++) {
            if (n + 2 + extent->reg_count + 16 > LVP_START_STREAM_DWORDS) return 0;
            Out[n++] = LvpPacket3(LVP_PACKET3_SET_CONTEXT_REG, extent->reg_count);
            Out[n++] = extent->reg_index - LVP_PACKET3_SET_CONTEXT_REG_START;
            for (i = 0; i < extent->reg_count; i++) Out[n++] = extent->extent[i];
        }
    }
    Out[n++] = LvpPacket3(LVP_PACKET3_SET_CONTEXT_REG, 2);
    Out[n++] = LVP_mmPA_SC_RASTER_CONFIG - LVP_PACKET3_SET_CONTEXT_REG_START;
    Out[n++] = LVP_RASTER_CONFIG;
    Out[n++] = LVP_RASTER_CONFIG_1;
    Out[n++] = LvpPacket3(LVP_PACKET3_PREAMBLE_CNTL, 0);
    Out[n++] = LVP_PACKET3_PREAMBLE_END_CLEAR_STATE;
    Out[n++] = LvpPacket3(LVP_PACKET3_CLEAR_STATE, 0);
    Out[n++] = 0;
    Out[n++] = LvpPacket3(LVP_PACKET3_SET_CONTEXT_REG, 2);
    Out[n++] = 0x00000316;
    Out[n++] = 0x0000000E;      // VGT_VERTEX_REUSE_BLOCK_CNTL
    Out[n++] = 0x00000010;      // VGT_OUT_DEALLOC_CNTL
    return n;
}

static BOOLEAN WaitFence(_In_ LVP_HW* Hw, ULONG Sequence)
{
    ULONG waited;
    for (waited = 0; waited < LVP_POLL_US; waited += 10) {
        if (Hw->WbData[LVP_WB_GFX_FENCE] == Sequence) return TRUE;
        KeStallExecutionProcessor(10);
    }
    return Hw->WbData[LVP_WB_GFX_FENCE] == Sequence;
}

static BOOLEAN EmitFence(_Inout_ LVP_HW* Hw, BOOLEAN Interrupt, _Out_ ULONG* Sequence)
{
    ULONG packet[12];
    const ULONG count = LvpEmitFence(packet, Hw->Wb.Gpu + LVP_WB_GFX_FENCE * 4, ++Hw->FenceSequence, Interrupt);
    *Sequence = Hw->FenceSequence;
    return LvpRingSubmit(Hw, &Hw->Gfx, packet, count);
}

static ULONGLONG GpuClockCounter(_In_ LVP_HW* Hw)       // gfx_v7_0_get_gpu_clock_counter
{
    ULONGLONG clock;
    LvpWrite(Hw, LVP_mmRLC_CAPTURE_GPU_CLOCK_COUNT, 1);
    clock = LvpRead(Hw, LVP_mmRLC_GPU_CLOCK_COUNT_LSB);
    return clock | ((ULONGLONG)LvpRead(Hw, LVP_mmRLC_GPU_CLOCK_COUNT_MSB) << 32);
}

// The rate of the RLC's free-running GPU clock counter, measured against the CPU's performance counter over 20 ms.
// It is the counter behind a GPU timestamp, and it runs on the chip's reference clock (what Mesa's radeon_info calls
// clock_crystal_freq), not on the engine clock: the console this was written on gives 99.7 MHz. The engine and
// memory clocks themselves are only reachable through the SMC's indexed registers or the SMU, which this driver
// does not touch; they stay as the firmware set them and are not known here.
static void MeasureGpuClock(_In_ LVP_HW* Hw)
{
    LARGE_INTEGER frequency, begin, end;
    ULONGLONG first, second, ticks;

    begin = KeQueryPerformanceCounter(&frequency);
    first = GpuClockCounter(Hw);
    KeStallExecutionProcessor(20000);
    end = KeQueryPerformanceCounter(NULL);
    second = GpuClockCounter(Hw);
    ticks = (ULONGLONG)(end.QuadPart - begin.QuadPart);
    if (ticks == 0 || frequency.QuadPart <= 0) return;
    GuardLog("liverpool: gfx: GPU clock counter 0x%llX -> 0x%llX in %llu us: reference clock %llu kHz (engine clock not readable without the SMC)",
             first, second, ticks * 1000000ull / (ULONGLONG)frequency.QuadPart,
             (second - first) * (ULONGLONG)frequency.QuadPart / ticks / 1000ull);
}

// Everything of the GFX bring-up that touches the chip, from the soft reset to the ring test: LvpGfxStart's, and
// the recovery's (LvpGfxRestart) with the memory already there. The ring starts again at position 0.
static NTSTATUS GfxBringUp(_Inout_ LVP_HW* Hw)
{
    ULONG* stream;
    ULONG packet[3], count, tmp, scratch, waited;
    ULONGLONG address;
    NTSTATUS status;

    // The one line of gfx_v7_0_constants_init this stage takes: a register read of the GFX block times out.
    LvpWrite(Hw, LVP_mmGRBM_CNTL, 0xFFu << LVP_GRBM_CNTL_READ_TIMEOUT_SHIFT);

    // Both micro engine groups halted and the RLC stopped, then the reset of the GFX block (see GfxSoftReset).
    Hw->CpTouched = Hw->RlcTouched = TRUE;
    GuiIdleInterruptsOff(Hw);
    CpHalt(Hw);
    LvpWrite(Hw, LVP_mmCP_MEC_CNTL, LVP_CP_MEC_CNTL_ME1_HALT | LVP_CP_MEC_CNTL_ME2_HALT);
    LvpWrite(Hw, LVP_mmRLC_CNTL, 0);
    KeStallExecutionProcessor(50);
    GfxSoftReset(Hw);
    GuardLog("liverpool: gfx: soft reset done, GRBM_STATUS 0x%08X 0x%08X SRBM_STATUS 0x%08X CP_STAT 0x%08X",
             LvpRead(Hw, LVP_mmGRBM_STATUS), LvpRead(Hw, LVP_mmGRBM_STATUS2), LvpRead(Hw, LVP_mmSRBM_STATUS),
             LvpRead(Hw, LVP_mmCP_STAT));

    // gfx_v7_0_hw_init: the 3D engine's constants come before the RLC and the CP.
    status = LvpGfxConstantsInit(Hw);
    if (!NT_SUCCESS(status)) return status;

    RlcResume(Hw);
    GuardLog("liverpool: rlc: started, version %lu, RLC_CNTL 0x%08X RLC_GPM_STAT 0x%08X GRBM_STATUS 0x%08X",
             Hw->Fw[LVP_FW_RLC].Info.Version, LvpRead(Hw, LVP_mmRLC_CNTL), LvpRead(Hw, LVP_mmRLC_GPM_STAT),
             LvpRead(Hw, LVP_mmGRBM_STATUS));
    MeasureGpuClock(Hw);
    if (!(LvpRead(Hw, LVP_mmRLC_CNTL) & LVP_RLC_CNTL_ENABLE_F32)) {
        GuardLog("liverpool: rlc: FAIL the enable does not read back");
        return STATUS_DEVICE_HARDWARE_ERROR;
    }

    // gfx_v7_0_cp_resume. Both micro engine groups halted, then the three GFX microcode RAMs.
    Hw->CpTouched = TRUE;
    GuiIdleInterruptsOff(Hw);
    CpHalt(Hw);
    KeStallExecutionProcessor(50);
    LvpWrite(Hw, LVP_mmCP_MEC_CNTL, LVP_CP_MEC_CNTL_ME1_HALT | LVP_CP_MEC_CNTL_ME2_HALT);
    KeStallExecutionProcessor(50);
    LvpUcodeWrite(Hw, &Hw->Fw[LVP_FW_PFP], LVP_mmCP_PFP_UCODE_ADDR, LVP_mmCP_PFP_UCODE_DATA);
    LvpUcodeWrite(Hw, &Hw->Fw[LVP_FW_CE], LVP_mmCP_CE_UCODE_ADDR, LVP_mmCP_CE_UCODE_DATA);
    LvpUcodeWrite(Hw, &Hw->Fw[LVP_FW_ME], LVP_mmCP_ME_RAM_WADDR, LVP_mmCP_ME_RAM_DATA);

    // gfx_v7_0_cp_gfx_resume.
    LvpWrite(Hw, LVP_mmCP_SEM_WAIT_TIMER, 0);
    LvpWrite(Hw, LVP_mmCP_SEM_INCOMPLETE_TIMER_CNTL, 0);
    LvpWrite(Hw, LVP_mmCP_RB_WPTR_DELAY, 0);
    LvpWrite(Hw, LVP_mmCP_RB_VMID, 0);
    LvpWrite(Hw, LVP_mmSCRATCH_ADDR, 0);
    LvpRingReset(&Hw->Gfx);
    tmp = LvpGfxRbCntl(LVP_GFX_RING_BYTES);
    LvpWrite(Hw, LVP_mmCP_RB0_CNTL, tmp);
    LvpWrite(Hw, LVP_mmCP_RB0_CNTL, tmp | LVP_CP_RB0_CNTL_RB_RPTR_WR_ENA);
    LvpWrite(Hw, LVP_mmCP_RB0_WPTR, 0);
    LvpWrite(Hw, LVP_mmCP_RB0_RPTR, 0);
    address = Hw->Wb.Gpu + LVP_WB_GFX_RPTR * 4;
    LvpWrite(Hw, LVP_mmCP_RB0_RPTR_ADDR, (ULONG)address);
    LvpWrite(Hw, LVP_mmCP_RB0_RPTR_ADDR_HI, (ULONG)(address >> 32) & 0xFF);
    LvpWrite(Hw, LVP_mmSCRATCH_UMSK, 0);
    KeStallExecutionProcessor(1000);
    LvpWrite(Hw, LVP_mmCP_RB0_CNTL, tmp);
    address = Hw->Gfx.Mem.Gpu >> 8;
    LvpWrite(Hw, LVP_mmCP_RB0_BASE, (ULONG)address);
    LvpWrite(Hw, LVP_mmCP_RB0_BASE_HI, (ULONG)(address >> 32));

    // gfx_v7_0_cp_gfx_start.
    LvpWrite(Hw, LVP_mmCP_MAX_CONTEXT, LVP_MAX_HW_CONTEXTS - 1);
    LvpWrite(Hw, LVP_mmCP_ENDIAN_SWAP, 0);
    LvpWrite(Hw, LVP_mmCP_DEVICE_ID, 1);
    LvpWrite(Hw, LVP_mmCP_ME_CNTL, 0);      // gfx_v7_0_cp_gfx_enable(true): PFP, CE and ME run
    KeStallExecutionProcessor(50);
    Hw->GfxRunning = TRUE;
    stream = (ULONG*)ExAllocatePool2(POOL_FLAG_NON_PAGED, LVP_START_STREAM_DWORDS * sizeof(ULONG), LVP_TAG);
    if (stream == NULL) return STATUS_INSUFFICIENT_RESOURCES;
    count = BuildStartStream(stream);
    status = count != 0 && LvpRingSubmit(Hw, &Hw->Gfx, stream, count) ? STATUS_SUCCESS : STATUS_BUFFER_OVERFLOW;
    ExFreePoolWithTag(stream, LVP_TAG);
    if (!NT_SUCCESS(status)) {
        GuardLog("liverpool: gfx: FAIL the start stream of %lu dwords did not fit the ring", count);
        return status;
    }

    // gfx_v7_0_ring_test_ring: the CP reads three dwords from the ring, through the GART, and writes a register.
    LvpWrite(Hw, LVP_mmSCRATCH_REG0, 0xCAFEDEADu);
    count = LvpEmitSetUconfig(packet, LVP_mmSCRATCH_REG0, 0xDEADBEEFu);
    if (!LvpRingSubmit(Hw, &Hw->Gfx, packet, count)) {
        GuardLog("liverpool: gfx: FAIL the ring is full after the start stream: the CP is not reading it");
        return STATUS_IO_TIMEOUT;
    }
    scratch = 0;
    for (waited = 0; waited < LVP_POLL_US; waited += 10) {
        scratch = LvpRead(Hw, LVP_mmSCRATCH_REG0);
        if (scratch == 0xDEADBEEFu) break;
        KeStallExecutionProcessor(10);
    }
    GuardLog("liverpool: gfx: ring test scratch 0x%08X after %lu us, rptr 0x%X (write-back 0x%X) wptr 0x%X, pfp %lu me %lu ce %lu",
             scratch, waited, LvpRead(Hw, LVP_mmCP_RB0_RPTR), Hw->WbData[LVP_WB_GFX_RPTR], Hw->Gfx.Wptr,
             Hw->Fw[LVP_FW_PFP].Info.Version, Hw->Fw[LVP_FW_ME].Info.Version, Hw->Fw[LVP_FW_CE].Info.Version);
    GuardLog("liverpool: gfx: CP_STAT 0x%08X GRBM_STATUS 0x%08X 0x%08X CP_ME_CNTL 0x%08X fault status 0x%08X addr 0x%08X",
             LvpRead(Hw, LVP_mmCP_STAT), LvpRead(Hw, LVP_mmGRBM_STATUS), LvpRead(Hw, LVP_mmGRBM_STATUS2),
             LvpRead(Hw, LVP_mmCP_ME_CNTL), LvpRead(Hw, LVP_mmVM_CONTEXT0_PROTECTION_FAULT_STATUS),
             LvpRead(Hw, LVP_mmVM_CONTEXT0_PROTECTION_FAULT_ADDR));
    if (scratch != 0xDEADBEEFu) {
        GuardLog("liverpool: gfx: FAIL ring test, the CP did not execute the packet");
        return STATUS_IO_TIMEOUT;
    }
    GuardLog("liverpool: gfx: PASS ring test (the CP fetched its ring through the GART)");
    return STATUS_SUCCESS;
}

// The recovery of node 0 (liverpool_wddm.c LiverpoolNode0Recover): the CP is stuck on a job that will not end. Halt,
// soft reset, the 3D constants again (a GFX soft reset may clear them), the microcode, the ring from 0, the ring test.
NTSTATUS LvpGfxRestart(_Inout_ LVP_HW* Hw)
{
    NTSTATUS status;
    if (Hw->Mmio == NULL || Hw->Gfx.Data == NULL || Hw->WbData == NULL) return STATUS_DEVICE_NOT_READY;
    Hw->GfxRunning = FALSE;
    status = GfxBringUp(Hw);
    if (NT_SUCCESS(status))
        LvpWrite(Hw, LVP_mmCP_INT_CNTL_RING0, LvpRead(Hw, LVP_mmCP_INT_CNTL_RING0) | LVP_CP_INT_CNTL_TIME_STAMP_INT_ENABLE);
    return status;
}

NTSTATUS LvpGfxStart(_Inout_ LVP_HW* Hw)
{
    ULONG* stream;
    ULONG packet[3], count, tmp, scratch, waited, sequence;
    ULONGLONG address;
    LONG interruptsBefore;
    NTSTATUS status;

    status = LvpUcodeLoad(Hw);
    if (!NT_SUCCESS(status)) return status;
    status = LvpMemAllocate(&Hw->Wb, LVP_GPU_PAGE_SIZE);
    if (NT_SUCCESS(status)) status = LvpGartMap(Hw, &Hw->Wb);
    if (NT_SUCCESS(status)) status = LvpRingCreate(Hw, &Hw->Gfx, "gfx", LVP_GFX_RING_BYTES, 0xFF, LVP_GFX_NOP);
    if (!NT_SUCCESS(status)) {
        GuardLog("liverpool: gfx: FAIL no ring or write-back memory 0x%08X", (ULONG)status);
        return status;
    }
    Hw->WbData = (volatile ULONG*)Hw->Wb.Va;
    Hw->Gfx.SetWptr = GfxSetWptr;
    Hw->Gfx.GetRptr = GfxGetRptr;
    Hw->FenceSequence = 0x1000;
    Hw->DeferredPending = FALSE;

    status = GfxBringUp(Hw);
    if (!NT_SUCCESS(status)) return status;

    // The fence: the CP writes memory through the GART, and raises the end-of-pipe interrupt.
    interruptsBefore = Hw->IhInterrupts;
    LvpWrite(Hw, LVP_mmCP_INT_CNTL_RING0, LvpRead(Hw, LVP_mmCP_INT_CNTL_RING0) | LVP_CP_INT_CNTL_TIME_STAMP_INT_ENABLE);
    if (!EmitFence(Hw, TRUE, &sequence) || !WaitFence(Hw, sequence)) {
        GuardLog("liverpool: gfx: FAIL fence 0x%X not written, memory holds 0x%X, rptr 0x%X", sequence,
                 Hw->WbData[LVP_WB_GFX_FENCE], LvpRead(Hw, LVP_mmCP_RB0_RPTR));
        return STATUS_IO_TIMEOUT;
    }
    GuardLog("liverpool: gfx: PASS fence 0x%X written by the CP through the GART", sequence);
    // The interrupt. Whether dxgkrnl has the interrupt connected while DxgkDdiStartDevice runs is not documented,
    // so its absence here decides nothing: the ring is looked at, and the question is asked again from the
    // present path once the device is started (LvpGfxDeferredTest).
    for (waited = 0; waited < LVP_POLL_US && Hw->IhInterrupts == interruptsBefore; waited += 10) KeStallExecutionProcessor(10);
    if (Hw->IhInterrupts != interruptsBefore) {
        KeFlushQueuedDpcs();
        GuardLog("liverpool: ih: PASS end-of-pipe interrupt delivered by MSI (%ld interrupts, %ld DPCs, eop %ld)",
                 Hw->IhInterrupts, Hw->IhDpcs, Hw->IhEop);
    } else {
        const ULONG wptr = *Hw->IhWptr;
        GuardLog("liverpool: ih: no interrupt inside StartDevice; the ring's write-back is 0x%X (%s), asked again after the start",
                 wptr, wptr != Hw->IhRptr ? "the entry is in the ring" : "NO entry in the ring");
        LvpIhDrain(Hw);     // takes the entry and re-arms
        Hw->DeferredPending = TRUE;
        Hw->DeferredSequence = 0;
    }
    return STATUS_SUCCESS;
}

// From the present path, with the device started and its interrupt connected: one fence with an interrupt, and at
// a later present the verdict.
void LvpGfxDeferredTest(_Inout_ LVP_HW* Hw)
{
    const ULONGLONG now = KeQueryInterruptTime();

    if (!Hw->GfxRunning || KeGetCurrentIrql() != PASSIVE_LEVEL) return;
    if (Hw->DeferredSequence == 0) {
        Hw->DeferredEopBefore = Hw->IhInterrupts;
        Hw->DeferredSince = now;
        if (!EmitFence(Hw, TRUE, &Hw->DeferredSequence)) Hw->DeferredPending = FALSE;
        return;
    }
    if (now - Hw->DeferredSince < 5000000ull) return;      // half a second
    Hw->DeferredPending = FALSE;
    if (Hw->IhInterrupts != Hw->DeferredEopBefore && Hw->WbData[LVP_WB_GFX_FENCE] == Hw->DeferredSequence)
        GuardLog("liverpool: ih: PASS end-of-pipe interrupt delivered by MSI after the start (%ld interrupts, %ld DPCs, eop %ld)",
                 Hw->IhInterrupts, Hw->IhDpcs, Hw->IhEop);
    else
        GuardLog("liverpool: ih: FAIL no interrupt for fence 0x%X (memory 0x%X, write-back 0x%X, rptr 0x%X, interrupts %ld)",
                 Hw->DeferredSequence, Hw->WbData[LVP_WB_GFX_FENCE], *Hw->IhWptr, Hw->IhRptr, Hw->IhInterrupts);
    LvpIhDrain(Hw);
}

void LvpGfxStop(_Inout_ LVP_HW* Hw, BOOLEAN Quiet)
{
    Hw->DeferredPending = FALSE;
    if (Hw->Mmio != NULL && Hw->CpTouched) {
        // gfx_v7_0_hw_fini: the CP off, sources off.
        LvpWrite(Hw, LVP_mmCP_INT_CNTL_RING0, LvpRead(Hw, LVP_mmCP_INT_CNTL_RING0) &
                 ~(LVP_CP_INT_CNTL_TIME_STAMP_INT_ENABLE | LVP_CP_INT_CNTL_CNTX_BUSY_INT_ENABLE |
                   LVP_CP_INT_CNTL_CNTX_EMPTY_INT_ENABLE));
        CpHalt(Hw);
        LvpWrite(Hw, LVP_mmCP_MEC_CNTL, LVP_CP_MEC_CNTL_ME1_HALT | LVP_CP_MEC_CNTL_ME2_HALT);
    }
    if (Hw->Mmio != NULL && Hw->RlcTouched) {
        LvpWrite(Hw, LVP_mmRLC_CNTL, 0);    // gfx_v7_0_rlc_stop
        if (!Quiet) (void)WaitForRlcSerdes(Hw);
    }
    Hw->GfxRunning = FALSE;
    if (Quiet) return;
    if (Hw->CpTouched || Hw->RlcTouched)
        GuardLog("liverpool: gfx: halted, CP_ME_CNTL 0x%08X RLC_CNTL 0x%08X", LvpRead(Hw, LVP_mmCP_ME_CNTL),
                 LvpRead(Hw, LVP_mmRLC_CNTL));
    Hw->CpTouched = Hw->RlcTouched = FALSE;
    LvpRingDestroy(Hw, &Hw->Gfx);
    Hw->WbData = NULL;
    LvpGartUnmap(Hw, &Hw->Wb);
    LvpMemFree(&Hw->Wb);
}
