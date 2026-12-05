// SPDX-License-Identifier: MIT
// Liverpool (PS4) chip layer of the ps4gpu port. Derived in part from the MIT-licensed Linux amdgpu driver
// (Copyright Advanced Micro Devices, Inc.); usable outside the PolyForm-NC tree it is compiled into.
// PlayStation 4 "Liverpool", stage 2: what upstream's full WDDM table asks of the chip, on GCN2.
//
// The full table (wddm.c, vidmm.c, the paging builders of gfx.c) stays upstream's. Where it reaches the chip, a
// Liverpool device is sent here instead:
//   - gart.c GartCaptureAperture: the OS aperture inside the GART that stage 1 (level 2) built for VMID 0.
//   - startup.c GpuStartupInitialize: no PSP, no SMU, no GFX10 sequence. The engines are already up (stage 1
//     levels 1 to 7 ran in LiverpoolStartDevice); this sets up the paging node on SDMA0 and hands gfx.c what its
//     paging builders need (GfxLiverpoolStart).
//   - gfx.c GfxSubmitPaging: the finished stream of one paging job into the SDMA0 ring (LiverpoolPagingRing).
// The packets themselves are CIK packets because a Liverpool image compiles the shim's emitters that way
// (driver/shim/include/lvp_cik_sdma.h).
//
// Liverpool's SDMA does not run a WRITE packet from its ring (stage 1 level 7: it does from an indirect buffer, as
// Linux's cik_sdma_vm_write_pte is only ever used). So the ring takes every packet of a job but its WRITEs, and
// each WRITE goes into an indirect buffer of its own, called from the ring at the place the WRITE had. Order is kept:
// an IB runs to its end before the ring's next packet.
//
// No register outside SDMA0 is written here; the GART's TLB is invalidated by the streams themselves
// (SRBM_WRITE of VM_INVALIDATE_REQUEST, as cik_sdma_ring_emit_vm_flush does).
#include "bc250kmd.h"
#include "liverpool_hw.h"
#include "lvp_cik_sdma.h"

#define LVP_PAGING_IB_BYTES     0x80000u        // a 64 KiB job of 6-dword WRITEs padded to 8 dwords each, twice over
#define LVP_PAGING_STAGING      (LVP_GART_TABLE_BYTES + 0x20000u)       // in the owned VRAM: past the GART table, the default page, level 6
#define LVP_PAGING_MAX_DWORDS   0x4000u         // PAGING_PRIVATE_DMA_BYTES: the largest stream of one job
#define LVP_SDMA_CNTL_TRAP_ENABLE 0x1u          // SDMA0_CNTL__TRAP_ENABLE_MASK (oss_2_0_sh_mask.h)
static void LvpCopyPathTest(_Inout_ LVP_HW* hw);
#define LVP_PAGING_SCRATCH_DWORDS 0x10000u      // one job's ring words before they are copied into the ring

static LVP_HW* Hw(_In_ const BC250_DEVICE* Device)
{
    return (LVP_HW*)Device->LiverpoolHw;
}

NTSTATUS LiverpoolGartCaptureAperture(_In_ BC250_DEVICE* Device, _Out_ PAGING_APERTURE* Aperture)
{
    LVP_HW* hw = Hw(Device);

    RtlZeroMemory(Aperture, sizeof(*Aperture));
    if (hw == NULL || !hw->GartEnabled || hw->GartTableMc == 0) return STATUS_DEVICE_NOT_READY;
    // The driver's own GART pages (rings, interrupt ring, write-back) are bump-allocated from page 0 and must stay
    // below the paging window, which paging_window.h puts at PAGING_DRIVER_GTT_LIMIT, the aperture after it.
    if ((ULONGLONG)hw->GartNextPage * LVP_GPU_PAGE_SIZE > PAGING_DRIVER_GTT_LIMIT) return STATUS_CONFLICTING_ADDRESSES;
    if (!PagingApertureInit(0, LVP_GART_BYTES, hw->GartTableMc, LVP_GART_TABLE_BYTES, Device->WddmApertureRequest,
                            Aperture))
        return STATUS_DEVICE_NOT_READY;
    return STATUS_SUCCESS;
}

NTSTATUS LiverpoolGpuStartup(_Inout_ BC250_DEVICE* Device)
{
    LVP_HW* hw = Hw(Device);
    LIVERPOOL_PAGING_SETUP setup;
    ULONGLONG stagingMc;
    NTSTATUS status;

    if (hw == NULL || hw->Reached < 5 || !hw->SdmaRunning || !hw->IhEnabled) {
        GuardLog("liverpool: wddm: GPU startup refused, stage 1 reached level %lu", hw != NULL ? hw->Reached : 0ul);
        return STATUS_DEVICE_NOT_READY;
    }
    status = LvpMemAllocate(&hw->PagingFence, LVP_GPU_PAGE_SIZE);
    if (NT_SUCCESS(status)) status = LvpGartMap(hw, &hw->PagingFence);
    if (NT_SUCCESS(status)) status = LvpMemAllocate(&hw->PagingIb, LVP_PAGING_IB_BYTES);
    if (NT_SUCCESS(status)) status = LvpGartMap(hw, &hw->PagingIb);
    if (NT_SUCCESS(status)) status = LvpMemAllocate(&hw->Node0Fence, LVP_GPU_PAGE_SIZE);
    if (NT_SUCCESS(status)) status = LvpGartMap(hw, &hw->Node0Fence);
    if (NT_SUCCESS(status)) {
        hw->PagingScratch = (unsigned int*)ExAllocatePool2(POOL_FLAG_NON_PAGED, LVP_PAGING_SCRATCH_DWORDS * 4, LVP_TAG);
        if (hw->PagingScratch == NULL) status = STATUS_INSUFFICIENT_RESOURCES;
    }
    if (NT_SUCCESS(status) && (ULONGLONG)hw->GartNextPage * LVP_GPU_PAGE_SIZE > PAGING_DRIVER_GTT_LIMIT)
        status = STATUS_CONFLICTING_ADDRESSES;
    if (!NT_SUCCESS(status)) {
        GuardLog("liverpool: wddm: FAIL paging memory 0x%08X", (ULONG)status);
        LvpWddmRelease(hw);
        return status;
    }
    (void)LvpOwnedVram(hw, LVP_PAGING_STAGING, &stagingMc);
    RtlZeroMemory(&setup, sizeof(setup));
    setup.FenceCpu = hw->PagingFence.Va;
    setup.FenceMc = hw->PagingFence.Gpu;
    setup.GartStart = 0;
    setup.GartBytes = LVP_GART_BYTES;
    setup.GartTableMc = hw->GartTableMc;
    setup.GartTableBytes = LVP_GART_TABLE_BYTES;
    setup.StagingMc = stagingMc;
    setup.RingMaxDwords = LVP_PAGING_MAX_DWORDS;
    hw->PagingJobs = hw->PagingRefused = hw->PagingWrites = hw->PagingTraps = 0;
    hw->PagingLargest = 0;
    status = GfxLiverpoolStart(Device, &setup);
    if (!NT_SUCCESS(status)) {
        GuardLog("liverpool: wddm: FAIL paging node 0x%08X", (ULONG)status);
        LvpWddmRelease(hw);
        return status;
    }
    hw->PagingStarted = TRUE;
    // Node 0: VMID 1 spans the whole GpuMmu address space (liverpool.h LVP_VM_VA_BITS); its directory is set per job.
    if (hw->GfxRunning && hw->VmSaved) {
        LvpWrite(hw, LVP_mmVM_CONTEXT1_PAGE_TABLE_END_ADDR, (1u << (LVP_VM_VA_BITS - 12)) - 1);
        ((volatile ULONG*)hw->Node0Fence.Va)[0] = 0;
        hw->Node0Seq = 0;
        hw->Node0Root = 0;
        hw->Node0Jobs = hw->Node0Busy = hw->Node0Resets = hw->Node0Chained = 0;
        LvpWrite(hw, LVP_mmCP_INT_CNTL_RING0, LvpRead(hw, LVP_mmCP_INT_CNTL_RING0) | LVP_CP_INT_CNTL_TIME_STAMP_INT_ENABLE);
        hw->Node0Ready = TRUE;
        GuardLog("liverpool: wddm: node 0 on the GFX ring: VMID 1 range 0..0x%08X, fence 0x%llX",
                 LvpRead(hw, LVP_mmVM_CONTEXT1_PAGE_TABLE_END_ADDR), hw->Node0Fence.Gpu);
        LvpCopyPathTest(hw);
    }
    // cik_sdma_set_trap_irq_state: the TRAP that ends each job raises IH source 224 on the MSI.
    LvpWrite(hw, LVP_mmSDMA0_CNTL, LvpRead(hw, LVP_mmSDMA0_CNTL) | LVP_SDMA_CNTL_TRAP_ENABLE);
    GuardLog("liverpool: wddm: paging node on SDMA0: ring %lu KiB at GART 0x%llX, IB area %lu KiB at 0x%llX, fence 0x%llX, "
             "SDMA0_CNTL 0x%08X, GART pages used %lu",
             hw->Sdma[0].Dwords / 256, hw->Sdma[0].Mem.Gpu, LVP_PAGING_IB_BYTES / 1024, hw->PagingIb.Gpu,
             hw->PagingFence.Gpu, LvpRead(hw, LVP_mmSDMA0_CNTL), hw->GartNextPage);
    return STATUS_SUCCESS;
}

void LvpWddmRelease(_Inout_ LVP_HW* Hw)
{
    if (Hw->PagingScratch != NULL) ExFreePoolWithTag(Hw->PagingScratch, LVP_TAG);
    Hw->PagingScratch = NULL;
    Hw->PagingStarted = FALSE;
    Hw->Node0Ready = FALSE;
    LvpGartUnmap(Hw, &Hw->Node0Fence);
    LvpMemFree(&Hw->Node0Fence);
    LvpGartUnmap(Hw, &Hw->PagingIb);
    LvpMemFree(&Hw->PagingIb);
    LvpGartUnmap(Hw, &Hw->PagingFence);
    LvpMemFree(&Hw->PagingFence);
}

BOOLEAN LiverpoolPagingRing(_Inout_ BC250_DEVICE* Device, _In_reads_(Dwords) const ULONG* Stream, ULONG Dwords,
                            ULONGLONG FenceMc, ULONG Seq)
{
    LVP_HW* hw = Hw(Device);
    LVP_RING* ring;
    unsigned int ringNeed, ibNeed, badAt, n, ibUsed, writes, j, wptr, mask;
    unsigned int* out;

    if (hw == NULL || !hw->SdmaRunning || hw->PagingIb.Va == NULL || hw->PagingScratch == NULL || Stream == NULL)
        return FALSE;
    ring = &hw->Sdma[0];
    mask = ring->Dwords - 1;
    // The whole job is checked first: nothing reaches the ring unless all of it can.
    if (!LvpCikJobPlan((const unsigned int*)Stream, Dwords, &ringNeed, &ibNeed, &badAt)) {
        if (InterlockedIncrement(&hw->PagingRefused) <= 8)
            GuardLog("liverpool: wddm: paging job refused at dword %u of %lu: 0x%08X 0x%08X", badAt, Dwords, Stream[badAt],
                     badAt + 1 < Dwords ? Stream[badAt + 1] : 0);
        return FALSE;
    }
    if (hw->InjectPagingHang != 0) ringNeed += 256;   // the test polls below
    if ((ULONGLONG)ibNeed * 4 > hw->PagingIb.Bytes || ringNeed + 32 > LVP_PAGING_SCRATCH_DWORDS ||
        ringNeed + 32 >= LvpRingFree(ring->Wptr, ring->GetRptr(hw, ring), ring->Dwords)) {
        if (InterlockedIncrement(&hw->PagingRefused) <= 8)
            GuardLog("liverpool: wddm: paging job of %lu dwords does not fit: ring %u dwords, IB %u dwords", Dwords,
                     ringNeed, ibNeed);
        return FALSE;
    }
    out = hw->PagingScratch;
    wptr = ring->Wptr;
    n = 0;
    // Test only: POLL_REG_MEM on the fence slot for a value no job ever writes (cik_sdma_ring_emit_pipeline_sync's
    // packet: memory, function "equal", retry count 0xFFF = forever), so this job does not retire.
    if (hw->InjectPagingHang != 0 && (ULONG)hw->PagingJobs + 1 == hw->InjectPagingHang) {
        const ULONGLONG poll = hw->PagingFence.Gpu + 0x800;
        ((volatile ULONG*)hw->PagingFence.Va)[0x200] = 0;
        // One poll gives up after 0xFFF retries (measured: a single one with interval 10 did not stop the job), so
        // 40 of them at the longest interval: seconds of SDMA0 doing nothing, well past the 2 s TDR.
        for (j = 0; j < 40; j++) {
            out[n++] = 8u | (1u << 31) | (3u << 28);    // SDMA_OPCODE_POLL_REG_MEM, mem, func equal
            out[n++] = (ULONG)poll & 0xFFFFFFFCu;
            out[n++] = (ULONG)(poll >> 32);
            out[n++] = 0xDEAD5EEDu;
            out[n++] = 0xFFFFFFFFu;
            out[n++] = (0xFFFu << 16) | 0xFFFFu;
        }
        GuardLog("liverpool: wddm: TEST paging job %lu: SDMA0 now waits for 0x%llX = 0xDEAD5EED, which never comes (40 polls)",
                 hw->InjectPagingHang, poll);
        hw->InjectPagingHang = 0;
    }
    n += LvpCikJobEmit((const unsigned int*)Stream, Dwords, wptr, out, (unsigned int*)hw->PagingIb.Va, hw->PagingIb.Gpu,
                      &ibUsed, &writes);
    n += LvpCikFence(out + n, FenceMc, Seq);
    n += LvpCikTrap(out + n);
    while ((wptr + n) & ring->AlignMask) out[n++] = LVP_CIK_SDMA_NOP;
    for (j = 0; j < n; j++) ring->Data[(wptr + j) & mask] = out[j];
    ring->Wptr = (wptr + n) & mask;
    KeMemoryBarrier();          // the IBs and the ring contents before the pointer that makes the engine read them
    ring->SetWptr(hw, ring);
    InterlockedIncrement(&hw->PagingJobs);
    InterlockedExchangeAdd(&hw->PagingWrites, (LONG)writes);
    if (Dwords > hw->PagingLargest) hw->PagingLargest = Dwords;
    return TRUE;
}

// From the interrupt DPC: one line every 30 s while the full table runs, so that a run's log says what the paging
// node did without anyone having to stop the device. DISPATCH_LEVEL (GuardLog takes a spin lock only).
void LiverpoolFullReport(_Inout_ BC250_DEVICE* Device)
{
    static ULONGLONG last;
    LVP_HW* hw = Hw(Device);
    const ULONGLONG now = KeQueryInterruptTime();
    ULONG fence = 0;

    if (hw == NULL || !hw->PagingStarted || !g_LiverpoolPerfLog) return;
    if (last != 0 && now - last < 300000000ull) return;
    last = now;
    if (hw->PagingFence.Va != NULL) fence = ((volatile ULONG*)hw->PagingFence.Va)[4 * 2];     // BC250_PAGING_FENCE_SLOT 4
    GuardLog("liverpool: full table: paging jobs %ld (largest %llu dw, %ld WRITE IBs), refused %ld, SDMA traps %ld, fence 0x%X, "
             "IH eop %ld other %ld, VM fault 0x%08X",
             hw->PagingJobs, hw->PagingLargest, hw->PagingWrites, hw->PagingRefused, hw->IhSdmaTrap, fence, hw->IhEop,
             hw->IhOther, LvpRead(hw, LVP_mmVM_CONTEXT0_PROTECTION_FAULT_STATUS));
}

// ---- the adapter reset of the full table (wddm.c WddmAdapterReset) -----------------------------------------------
//
// The witness registers of upstream's reset, read from this chip's own offsets. GUI_ACTIVE (GRBM_STATUS bit 31),
// CP_BUSY (CP_STAT bit 31), CPC_BUSY (CP_CPC_STATUS bit 31) and SDMA0 IDLE (SDMA0_STATUS_REG bit 0) sit where
// adapter_reset.h tests them on GFX10 as well. CIK has no RPTR_HI/WPTR_HI: they read 0. FALSE: BAR5 not mapped.
#define LVP_mmCP_CPC_STATUS 0x2084u     // gfx_7_0_d.h
BOOLEAN LiverpoolAdapterSample(_In_ const BC250_DEVICE* Device, _Out_writes_(8) unsigned* Value)
{
    LVP_HW* hw = Hw(Device);
    if (hw == NULL || hw->Mmio == NULL) return FALSE;
    Value[0] = LvpRead(hw, LVP_mmGRBM_STATUS);
    Value[1] = LvpRead(hw, LVP_mmCP_STAT);
    Value[2] = LvpRead(hw, LVP_mmCP_CPC_STATUS);
    Value[3] = LvpRead(hw, LVP_mmSDMA0_STATUS_REG);
    Value[4] = LvpRead(hw, LVP_mmSDMA0_GFX_RB_RPTR);
    Value[5] = 0;
    Value[6] = LvpRead(hw, LVP_mmSDMA0_GFX_RB_WPTR);
    Value[7] = 0;
    return TRUE;
}

// The paging engine did not retire its job: cik_sdma_soft_reset and a restart of both rings from position 0, the
// trap enabled again. Only SDMA's SRBM bits (liverpool_sdma.c refuses when the display bit is set). PASSIVE_LEVEL,
// with the paging node closed (GfxLiverpoolPagingRecover holds the ring lock around the pointer state).
BOOLEAN LiverpoolSdmaRecover(_Inout_ BC250_DEVICE* Device)
{
    LVP_HW* hw = Hw(Device);
    NTSTATUS status;
    ULONG before;

    if (hw == NULL || hw->Mmio == NULL || !hw->PagingStarted) return FALSE;
    before = LvpRead(hw, LVP_mmSDMA0_STATUS_REG);
    LvpRingReset(&hw->Sdma[0]);
    LvpRingReset(&hw->Sdma[1]);
    status = LvpSdmaResume(hw);
    if (NT_SUCCESS(status))
        LvpWrite(hw, LVP_mmSDMA0_CNTL, LvpRead(hw, LVP_mmSDMA0_CNTL) | LVP_SDMA_CNTL_TRAP_ENABLE);
    GuardLog("liverpool: wddm: SDMA reset for the adapter reset: status before 0x%08X, after 0x%08X, resume 0x%08X",
             before, LvpRead(hw, LVP_mmSDMA0_STATUS_REG), (ULONG)status);
    return NT_SUCCESS(status) && hw->SdmaRunning;
}

// ---- the frame copy on SDMA1 (wddm.c, flip by copy and the present blit) -------------------------------------------
//
// A CPU read of VRAM runs at about 3 MB/s on this console (a 1920x1080 frame took 2.7 s, 2026-12-02 03:33), so the
// copies that put DWM's frame on the firmware scan-out go to SDMA1: idle since level 5 (the paging node is SDMA0),
// tested by its ring test and by level 7's copy. Linear COPY packets of MC addresses in VMID 0 (the system aperture
// covers VRAM), then a fence in the write-back page, polled for at most LVP_FRAME_COPY_POLL_US. PASSIVE_LEVEL, one
// caller at a time (the callers serialize). A fence that does not come closes the path for the rest of the start:
// the callers fall back to the CPU, nothing is submitted to SDMA1 again.
#define LVP_FRAME_COPY_CHUNK    0x100000u
#define LVP_FRAME_COPY_POLL_US  200000u
static volatile LONG g_FrameCopyClosed, g_FrameCopySeq, g_FrameCopies, g_FrameCopyMaxUs;
// Per report window (LiverpoolFrameCopyStats): copies, total and longest time from submit to fence, in us.
static volatile LONG g_FrameCopyWinCount, g_FrameCopyWinMaxUs;
static volatile LONG64 g_FrameCopyWinTotalUs;
// The first part of the wait spins (KeStallExecutionProcessor) instead of sleeping: a sleep of 250 us lasts a
// whole system timer tick (15.6 ms at the default resolution), and the copies were measured at up to 73 ms each
// with the desktop at ~10 fps (2026-12-02), while 8 MB on SDMA takes a few ms.
#define LVP_FRAME_COPY_SPIN_US  8000u
static FAST_MUTEX g_FrameCopyMutex;
static volatile LONG g_FrameCopyMutexReady;

// One SDMA1 submission of the copy packets in Packet (room for the fence behind them), waited for. The caller holds
// g_FrameCopyMutex. FALSE closes the path for the rest of the start.
static BOOLEAN LvpFrameCopyBatch(_In_ LVP_HW* hw, _Inout_ ULONG* packet, ULONG n, _Out_ ULONG* Waited)
{
    ULONG waited = 0;
    const ULONG seq = (ULONG)InterlockedIncrement(&g_FrameCopySeq) | 0x40000000u;
    LARGE_INTEGER tick;

    *Waited = 0;
    hw->WbData[LVP_WB_SDMA1_FENCE] = 0;
    KeMemoryBarrier();
    n += LvpEmitSdmaFence(packet + n, hw->Wb.Gpu + LVP_WB_SDMA1_FENCE * 4, seq);
    if (!LvpRingSubmit(hw, &hw->Sdma[1], packet, n)) return FALSE;
    {
        const ULONGLONG submitted = KeQueryInterruptTime();
        for (waited = 0; waited < LVP_FRAME_COPY_SPIN_US && hw->WbData[LVP_WB_SDMA1_FENCE] != seq; waited += 10)
            KeStallExecutionProcessor(10);
        tick.QuadPart = -2500;      // 250 us asked for, a timer tick in practice
        for (; waited < LVP_FRAME_COPY_POLL_US && hw->WbData[LVP_WB_SDMA1_FENCE] != seq; waited += 250)
            KeDelayExecutionThread(KernelMode, FALSE, &tick);
        if (hw->WbData[LVP_WB_SDMA1_FENCE] == seq) {
            const LONG us = (LONG)((KeQueryInterruptTime() - submitted) / 10ull);
            InterlockedIncrement(&g_FrameCopyWinCount);
            InterlockedAdd64(&g_FrameCopyWinTotalUs, us);
            if (us > g_FrameCopyWinMaxUs) InterlockedExchange(&g_FrameCopyWinMaxUs, us);
        }
    }
    *Waited = waited;
    if (hw->WbData[LVP_WB_SDMA1_FENCE] != seq) {
        InterlockedExchange(&g_FrameCopyClosed, 1);
        GuardLog("liverpool: frame copy: FAIL no fence after %lu us (0x%X, want 0x%X), rptr 0x%X status 0x%08X: SDMA1 "
                 "closed for this start", waited, hw->WbData[LVP_WB_SDMA1_FENCE], seq,
                 LvpRead(hw, LVP_mmSDMA0_GFX_RB_RPTR + LVP_SDMA1_REGISTER_OFFSET),
                 LvpRead(hw, LVP_mmSDMA0_STATUS_REG + LVP_SDMA1_REGISTER_OFFSET));
        return FALSE;
    }
    return TRUE;
}

// ---- page flip (DCE 8, CRTC 0) -------------------------------------------------------------------------------------
//
// What Linux's dce_v8_0_page_flip does, less the pitch: the surface address registers are double buffered, the write
// of the low half arms the update and the display takes it in its next vertical blank (GRPH_FLIP_CONTROL 0), which is
// also when V_UPDATE interrupts. No copy, no tearing, nothing to wait for. Callable at any IRQL (dxgmms2 flips at
// DIRQL; the bugcheck path restores at HIGH_LEVEL): no lock. The high half is the same for all of VRAM on this
// console, so in practice a flip is the one write of the low half.
static volatile LONG64 g_LvpScanCard;       // MC address the CRTC was last told to scan out; 0: the firmware's surface
static volatile LONG g_LvpFlipFirmwareSaved, g_LvpFlipHighWritten = -1, g_LvpFlipCount, g_LvpFlipRefused, g_LvpFlipStuck;
static ULONG g_LvpFlipFirmwareLow, g_LvpFlipFirmwareHigh;

static void LvpFlipWrite(_In_ LVP_HW* Hw, ULONG High, ULONG Low)
{
    if (InterlockedExchange(&g_LvpFlipHighWritten, (LONG)High) != (LONG)High)
        LvpWrite(Hw, LVP_mmGRPH_PRIMARY_SURFACE_ADDRESS_HIGH, High);
    LvpWrite(Hw, LVP_mmGRPH_PRIMARY_SURFACE_ADDRESS, Low);
    (void)LvpRead(Hw, LVP_mmGRPH_PRIMARY_SURFACE_ADDRESS);      // post the write
}

ULONGLONG LiverpoolFlipScanned(void)
{
    return (ULONGLONG)InterlockedCompareExchange64(&g_LvpScanCard, 0, 0);
}

// FALSE: not flipped (the caller shows the surface by the copy into the firmware's surface instead).
// SwapRedBlue: the surface stores R8G8B8A8 (ABGR8888 in plane terms), the firmware's surface B8G8R8A8. The CRTC
// reads either: its crossbar picks which stored channel feeds red and blue (Linux: atombios_crtc.c, XBGR8888), so
// such a primary is scanned out as it is - no conversion pass, on no processor.
static volatile LONG g_LvpFlipSwap = -1;        // the crossbar this driver wrote last: 0 straight, 1 red/blue; -1 none
static ULONG g_LvpFlipFirmwareSwap;

static void LvpFlipSwapWrite(_In_ LVP_HW* Hw, LONG Swap)
{
    if (InterlockedExchange(&g_LvpFlipSwap, Swap) == Swap) return;
    LvpWrite(Hw, LVP_mmGRPH_SWAP_CNTL, (g_LvpFlipFirmwareSwap & ~LVP_GRPH_SWAP_CROSSBAR_MASK) |
                                           (Swap ? LVP_GRPH_SWAP_RED_BLUE : (g_LvpFlipFirmwareSwap & LVP_GRPH_SWAP_CROSSBAR_MASK)));
}

BOOLEAN LiverpoolFlipTo(_Inout_ BC250_DEVICE* Device, ULONGLONG CardMc, BOOLEAN SwapRedBlue)
{
    LVP_HW* hw = Hw(Device);

    if (hw == NULL || hw->Mmio == NULL || !g_LiverpoolPageFlip || CardMc == 0 || (CardMc & 0xFFFull) != 0 ||
        (CardMc >> 40) != 0)
        return FALSE;
    if (InterlockedCompareExchange(&g_LvpFlipFirmwareSaved, 1, 0) == 0) {
        const ULONG update = LvpRead(hw, LVP_mmGRPH_UPDATE);
        g_LvpFlipFirmwareLow = LvpRead(hw, LVP_mmGRPH_PRIMARY_SURFACE_ADDRESS);
        g_LvpFlipFirmwareHigh = LvpRead(hw, LVP_mmGRPH_PRIMARY_SURFACE_ADDRESS_HIGH);
        g_LvpFlipFirmwareSwap = LvpRead(hw, LVP_mmGRPH_SWAP_CNTL);
        // A firmware that left the update lock on would never take a flip: stay with the copy.
        if (update == 0xFFFFFFFFu || (update & LVP_GRPH_UPDATE_LOCK) != 0 || g_LvpFlipFirmwareLow == 0xFFFFFFFFu) {
            InterlockedExchange(&g_LvpFlipRefused, 1);
            GuardLog("liverpool: page flip: REFUSED, GRPH_UPDATE 0x%08X surface 0x%02X%08X", update, g_LvpFlipFirmwareHigh,
                     g_LvpFlipFirmwareLow);
        } else {
            LvpWrite(hw, LVP_mmGRPH_FLIP_CONTROL, 0);           // taken in the vertical blank, not at a horizontal retrace
            GuardLog("liverpool: page flip: on, firmware surface 0x%02X%08X, GRPH_UPDATE 0x%08X", g_LvpFlipFirmwareHigh,
                     g_LvpFlipFirmwareLow, update);
        }
    }
    if (g_LvpFlipRefused) return FALSE;
    LvpFlipSwapWrite(hw, SwapRedBlue ? 1 : 0);
    if ((ULONGLONG)InterlockedExchange64(&g_LvpScanCard, (LONG64)CardMc) != CardMc) {
        LvpFlipWrite(hw, (ULONG)(CardMc >> 32), (ULONG)CardMc);
        InterlockedIncrement(&g_LvpFlipCount);
    }
    return TRUE;
}

// Back to the surface the firmware set up: before the primary's memory goes away, before this driver stops, before
// the bugcheck screen is drawn. Any IRQL.
void LiverpoolFlipToFirmware(_Inout_ BC250_DEVICE* Device)
{
    LVP_HW* hw = Hw(Device);

    if (hw == NULL || hw->Mmio == NULL || !g_LvpFlipFirmwareSaved || g_LvpFlipRefused) return;
    if (InterlockedExchange64(&g_LvpScanCard, 0) == 0) return;
    LvpFlipSwapWrite(hw, 0);                    // the firmware's surface is B8G8R8A8
    LvpFlipWrite(hw, g_LvpFlipFirmwareHigh, g_LvpFlipFirmwareLow);
}

// TRUE while the display has not yet taken the flip to CardMc (the VSync report of that surface waits a tick). A
// flip that stays pending for 8 asks is reported as taken, and said once: the desktop must not stall on a bit.
BOOLEAN LiverpoolFlipPending(_Inout_ BC250_DEVICE* Device, ULONGLONG CardMc)
{
    static volatile LONG asked;
    LVP_HW* hw = Hw(Device);

    if (hw == NULL || hw->Mmio == NULL || CardMc == 0 || LiverpoolFlipScanned() != CardMc) return FALSE;
    if ((LvpRead(hw, LVP_mmGRPH_UPDATE) & LVP_GRPH_SURFACE_UPDATE_PENDING) == 0) {
        InterlockedExchange(&asked, 0);
        return FALSE;
    }
    if (InterlockedIncrement(&asked) < 8) return TRUE;
    if (InterlockedExchange(&g_LvpFlipStuck, 1) == 0) GuardLog("liverpool: page flip: SURFACE_UPDATE_PENDING does not clear");
    return FALSE;
}

LONG LiverpoolFlipCount(void) { return g_LvpFlipCount; }

BOOLEAN LiverpoolFrameCopy(_Inout_ BC250_DEVICE* Device, ULONGLONG SourceMc, ULONGLONG DestinationMc, ULONG Bytes)
{
    LVP_HW* hw = Hw(Device);
    ULONG packet[16u * 7u + 16u], n = 0, done, waited = 0;
    BOOLEAN ok = FALSE;

    if (hw == NULL || hw->Mmio == NULL || !hw->SdmaRunning || g_FrameCopyClosed || Bytes == 0 ||
        Bytes > 16u * LVP_FRAME_COPY_CHUNK || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return FALSE;
    if (InterlockedCompareExchange(&g_FrameCopyMutexReady, 1, 0) == 0) ExInitializeFastMutex(&g_FrameCopyMutex);
    ExAcquireFastMutex(&g_FrameCopyMutex);
    if (g_FrameCopyClosed) goto out;
    for (done = 0; done < Bytes; done += LVP_FRAME_COPY_CHUNK) {
        const ULONG piece = Bytes - done < LVP_FRAME_COPY_CHUNK ? Bytes - done : LVP_FRAME_COPY_CHUNK;
        n += LvpEmitSdmaCopy(packet + n, SourceMc + done, DestinationMc + done, piece);
    }
    ok = LvpFrameCopyBatch(hw, packet, n, &waited);
    if (ok) {
        const LONG copies = InterlockedIncrement(&g_FrameCopies);
        if ((LONG)waited > g_FrameCopyMaxUs) InterlockedExchange(&g_FrameCopyMaxUs, (LONG)waited);
        if (copies <= 3)
            GuardLog("liverpool: frame copy %ld: 0x%llX -> 0x%llX, %lu bytes, fence after <= %lu us", copies, SourceMc,
                     DestinationMc, Bytes, waited);
    }
out:
    ExReleaseFastMutex(&g_FrameCopyMutex);
    return ok;
}

// A rectangle between two linear surfaces of any pitch: one linear COPY packet per row (the packet LiverpoolFrameCopy
// uses, the only one tested on this chip), 16 rows to a submission. An application's redirected Blt present is this:
// its back buffer into DWM's redirection surface, at a different place and pitch. By CPU it read VRAM at 3 MB/s,
// about a second for one window inside SubmitCommandVirtual (2026-12-02). SourceMc and DestinationMc are the first
// byte of the first row. PASSIVE_LEVEL.
BOOLEAN LiverpoolRectCopy(_Inout_ BC250_DEVICE* Device, ULONGLONG SourceMc, ULONG SourcePitch, ULONGLONG DestinationMc,
                          ULONG DestinationPitch, ULONG RowBytes, ULONG Rows)
{
    LVP_HW* hw = Hw(Device);
    ULONG packet[16u * 7u + 16u], n, row = 0, waited = 0;
    BOOLEAN ok = TRUE;
    static volatile LONG rects;

    if (hw == NULL || hw->Mmio == NULL || !hw->SdmaRunning || g_FrameCopyClosed || RowBytes == 0 || Rows == 0 ||
        RowBytes > LVP_FRAME_COPY_CHUNK || Rows > 16384u || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return FALSE;
    // Whole rows of one layout are one block.
    if (SourcePitch == DestinationPitch && RowBytes == SourcePitch && (ULONGLONG)RowBytes * Rows <= 16ull * LVP_FRAME_COPY_CHUNK)
        return LiverpoolFrameCopy(Device, SourceMc, DestinationMc, RowBytes * Rows);
    if (InterlockedCompareExchange(&g_FrameCopyMutexReady, 1, 0) == 0) ExInitializeFastMutex(&g_FrameCopyMutex);
    ExAcquireFastMutex(&g_FrameCopyMutex);
    // One sub-window packet and one wait for the whole rectangle when it fits the packet's fields (it does for every
    // 32 bit surface up to 16383 pixels a side). Row by row, 16 rows a submission, a 1280x720 window present took
    // 90 ms (68 submissions, each waited for); Ps4GpuSubWindowCopy 0 goes back to that, to compare.
    if (g_LiverpoolSubWindowCopy && ((SourcePitch | DestinationPitch | RowBytes) & 3u) == 0 && SourcePitch <= 4u * 16384u &&
        DestinationPitch <= 4u * 16384u && RowBytes < 4u * 16384u && Rows < 16384u && RowBytes <= SourcePitch &&
        RowBytes <= DestinationPitch && ((SourceMc | DestinationMc) & 3ull) == 0) {
        n = LvpEmitSdmaCopyRect32(packet, SourceMc, SourcePitch / 4, DestinationMc, DestinationPitch / 4, RowBytes / 4, Rows);
        ok = LvpFrameCopyBatch(hw, packet, n, &waited);
        row = Rows;
    }
    while (ok && row < Rows && !g_FrameCopyClosed) {
        for (n = 0; row < Rows && n + 7u <= 16u * 7u; row++)
            n += LvpEmitSdmaCopy(packet + n, SourceMc + (ULONGLONG)row * SourcePitch,
                                 DestinationMc + (ULONGLONG)row * DestinationPitch, RowBytes);
        ok = LvpFrameCopyBatch(hw, packet, n, &waited);
    }
    ok = ok && row == Rows;
    ExReleaseFastMutex(&g_FrameCopyMutex);
    if (ok && InterlockedIncrement(&rects) <= 3)
        GuardLog("liverpool: rect copy: %lu rows of %lu bytes, pitch %lu -> %lu, 0x%llX -> 0x%llX", Rows, RowBytes,
                 SourcePitch, DestinationPitch, SourceMc, DestinationMc);
    return ok;
}

// The frame copies since the last call: count, average and longest submit-to-fence time in us. Resets the window.
void LiverpoolFrameCopyStats(_Out_ LONG* Count, _Out_ LONG* AvgUs, _Out_ LONG* MaxUs)
{
    const LONG n = InterlockedExchange(&g_FrameCopyWinCount, 0);
    const LONG64 total = InterlockedExchange64(&g_FrameCopyWinTotalUs, 0);
    *Count = n;
    *AvgUs = n ? (LONG)(total / n) : 0;
    *MaxUs = InterlockedExchange(&g_FrameCopyWinMaxUs, 0);
}

// ---- node 0: the present copy on SDMA1 ---------------------------------------------------------------------------
//
// DxgkDdiPresent's copy (a windowed D3D9 present, a GDI present, the window bridge) was DMA_DATA packets in the GFX
// ring: the CP's own copy, about 1.2 GB/s. Measured 2026-12-05 with an empty scene: 2.2 ms a frame at 640x480, 4.5 ms
// at 1280x720, 6.2 ms at 1900x1000 - the copy was the frame. SDMA moves a 1920x1080 frame in under 0.34 ms. So the
// copy is encoded as SDMA COPY packets (gfx_blt.c, Bc250GfxPresentToSdma) and its DMA buffer runs as an indirect
// buffer of SDMA1, in order with the GFX ring's jobs by the same fence both write:
//   - the SDMA job starts with a wait for the fence of the node 0 job before it (POLL_REG_MEM, "equal", memory);
//   - it ends with a FENCE that writes its own sequence into node 0's fence dword, and a TRAP;
//   - the GFX job after it waits for that sequence in the ring (LvpEmitPipelineSync), whatever its process.
// The indirect buffer and both surfaces are addresses of the presenting process, so it runs at a VMID whose page
// directory is that process's: VMID 2..15, one a process, written by the processor when it is assigned (never while
// a copy that uses it may still run) and its TLB invalidated at every submission.
// The start tests the wait: if SDMA1 does not wait for the fence on this chip, the path stays off and the copy is
// the CP's as before.
static ULONG LvpCopyVmid(_Inout_ LVP_HW* Hw, ULONGLONG RootPhysical, ULONG Done)
{
    ULONG i, free = RTL_NUMBER_OF(Hw->CopyVmidRoot);

    for (i = 0; i < RTL_NUMBER_OF(Hw->CopyVmidRoot); i++) {
        if (Hw->CopyVmidRoot[i] == RootPhysical) return i + 2;
        // a slot whose last copy has ended (its sequence is not after the fence) may be given away
        if (free == RTL_NUMBER_OF(Hw->CopyVmidRoot) &&
            (Hw->CopyVmidRoot[i] == 0 || (LONG)(Done - Hw->CopyVmidSeq[i]) >= 0)) free = i;
    }
    if (free == RTL_NUMBER_OF(Hw->CopyVmidRoot)) return 0;
    Hw->CopyVmidRoot[free] = RootPhysical;
    Hw->CopyVmidSeq[free] = Done;
    LvpWrite(Hw, free + 2 < 8 ? LVP_mmVM_CONTEXT0_PAGE_TABLE_BASE_ADDR + free + 2
                              : LVP_mmVM_CONTEXT8_PAGE_TABLE_BASE_ADDR + free + 2 - 8, (ULONG)(RootPhysical >> 12));
    return free + 2;
}

static void LvpCopyPathTest(_Inout_ LVP_HW* hw)
{
    volatile ULONG* page = (volatile ULONG*)hw->Node0Fence.Va;
    const ULONGLONG target = hw->Node0Fence.Gpu + 0x400, fence = hw->Node0Fence.Gpu + 0x404;
    ULONG packet[32], n, waited;
    BOOLEAN early, late = FALSE;

    hw->CopyOnSdma = FALSE;
    hw->Node0SdmaLast = FALSE;
    hw->CopyIbVa = hw->CopyIbRoot = 0;
    RtlZeroMemory(hw->CopyVmidRoot, sizeof(hw->CopyVmidRoot));
    RtlZeroMemory(hw->CopyVmidSeq, sizeof(hw->CopyVmidSeq));
    hw->Node0SdmaJobs = hw->Node0SdmaBusy = 0;
    if (!hw->SdmaRunning || hw->Sdma[1].Data == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL) return;
    LvpWrite(hw, LVP_mmSDMA0_CNTL + LVP_SDMA1_REGISTER_OFFSET,
             LvpRead(hw, LVP_mmSDMA0_CNTL + LVP_SDMA1_REGISTER_OFFSET) | LVP_SDMA_CNTL_TRAP_ENABLE);
    // The wait must hold while the dword is not the reference (2 ms here, far more than any poll interval) and end
    // when it becomes it.
    page[0x100] = 0; page[0x101] = 0;
    KeMemoryBarrier();
    n = LvpEmitSdmaPoll(packet, target, 0x600DF00Du, 4);
    n += LvpEmitSdmaPoll(packet + n, target, 0x600DF00Du, 64);
    n += LvpEmitSdmaPoll(packet + n, target, 0x600DF00Du, 1024);
    n += LvpEmitSdmaPoll(packet + n, target, 0x600DF00Du, 16384);
    n += LvpEmitSdmaFence(packet + n, fence, 0x5D3A0001u);
    if (!LvpRingSubmit(hw, &hw->Sdma[1], packet, n)) { GuardLog("liverpool: present copy: SDMA1 took no test, the CP copies"); return; }
    KeStallExecutionProcessor(2000);
    early = page[0x101] == 0x5D3A0001u;
    page[0x100] = 0x600DF00Du;
    KeMemoryBarrier();
    for (waited = 0; waited < 200000 && !late; waited += 20) { late = page[0x101] == 0x5D3A0001u; if (!late) KeStallExecutionProcessor(20); }
    hw->CopyOnSdma = !early && late;
    // How long one wait lasts before it gives up (0xFFF polls), at two intervals: the unit of the interval field.
    if (late) {
        static const ULONG intervals[2] = { 4, 64 };
        ULONG k;
        for (k = 0; k < 2; k++) {
            LARGE_INTEGER f, t0, t1;
            page[0x100] = 0; page[0x101] = 0;
            KeMemoryBarrier();
            n = LvpEmitSdmaPoll(packet, target, 0x600DF00Du, intervals[k]);
            n += LvpEmitSdmaFence(packet + n, fence, 0x5D3A0002u + k);
            t0 = KeQueryPerformanceCounter(&f);
            if (!LvpRingSubmit(hw, &hw->Sdma[1], packet, n)) break;
            for (waited = 0; waited < 2000000 && page[0x101] != 0x5D3A0002u + k; waited += 10) KeStallExecutionProcessor(10);
            t1 = KeQueryPerformanceCounter(NULL);
            GuardLog("liverpool: present copy: a wait of 0xFFF polls at interval %lu gave up after %llu us%s", intervals[k],
                     (ULONGLONG)(t1.QuadPart - t0.QuadPart) * 1000000ull / (ULONGLONG)f.QuadPart,
                     page[0x101] != 0x5D3A0002u + k ? " (NOT within 2 s)" : "");
            if (page[0x101] != 0x5D3A0002u + k) { hw->CopyOnSdma = FALSE; break; }
        }
    }
    GuardLog("liverpool: present copy: SDMA1 wait test: fence before the reference %u, after it %u (%lu us): %s",
             (unsigned)early, (unsigned)late, waited,
             hw->CopyOnSdma ? "presents copy on SDMA1" : (late ? "SDMA1 does not wait, the CP copies as before"
                                                               : "SDMA1 DID NOT END the test, the CP copies as before"));
}

BOOLEAN LiverpoolPresentOnSdma(_In_ BC250_DEVICE* Device)
{
    LVP_HW* hw = Hw(Device);
    return hw != NULL && hw->Node0Ready && hw->CopyOnSdma && hw->SdmaRunning;
}

void LiverpoolMarkCopyIb(_Inout_ BC250_DEVICE* Device, ULONGLONG Va, ULONGLONG RootPhysical, ULONG UsedDwords)
{
    LVP_HW* hw = Hw(Device);
    if (hw != NULL) { hw->CopyIbVa = Va; hw->CopyIbRoot = RootPhysical; hw->CopyIbDwords = UsedDwords; }
}

static NTSTATUS Node0SubmitCopy(_Inout_ LVP_HW* hw, ULONGLONG RootPhysical, ULONGLONG Va, ULONG Bytes, _Out_ ULONG* Seq)
{
    ULONG packet[64], n = 0, seq, vmid;
    const ULONG done = ((volatile ULONG*)hw->Node0Fence.Va)[0];

    vmid = LvpCopyVmid(hw, RootPhysical, done);
    if (vmid == 0) { InterlockedIncrement(&hw->Node0SdmaBusy); return STATUS_DEVICE_BUSY; }
    seq = hw->Node0Seq + 1;
    if (seq == 0) seq = 1;
    // The job before this one, on either ring: its fence first. Four waits of rising interval, because one wait
    // gives up after 0xFFF polls: a short job is caught at the fine interval, a long one is still waited for.
    if (done != hw->Node0Seq) {
        n += LvpEmitSdmaPoll(packet + n, hw->Node0Fence.Gpu, hw->Node0Seq, 4);
        n += LvpEmitSdmaPoll(packet + n, hw->Node0Fence.Gpu, hw->Node0Seq, 64);
        n += LvpEmitSdmaPoll(packet + n, hw->Node0Fence.Gpu, hw->Node0Seq, 1024);
        n += LvpEmitSdmaPoll(packet + n, hw->Node0Fence.Gpu, hw->Node0Seq, 16384);
    }
    // Every submission of this ring starts on its alignment (LvpRingSubmit pads the end), so the position of the
    // indirect buffer packet is known here: it must end on an eight dword boundary (cik_sdma_ring_emit_ib).
    while ((n + 4) & 7) packet[n++] = LVP_SDMA_NOP;
    packet[n++] = LvpSdmaPacket(LVP_SDMA_OPCODE_INDIRECT_BUFFER, 0, vmid & 0xFu);
    packet[n++] = (ULONG)Va & 0xFFFFFFE0u;
    packet[n++] = (ULONG)(Va >> 32);
    packet[n++] = Bytes / 4;
    n += LvpEmitSdmaFence(packet + n, hw->Node0Fence.Gpu, seq);
    LvpGartFlush(hw, vmid);                 // the process's page tables as they are now
    if (!LvpRingSubmit(hw, &hw->Sdma[1], packet, n)) { InterlockedIncrement(&hw->Node0SdmaBusy); return STATUS_DEVICE_BUSY; }
    hw->CopyVmidSeq[vmid - 2] = seq;
    hw->Node0Seq = seq;
    hw->Node0SdmaLast = TRUE;
    *Seq = seq;
    if (InterlockedIncrement(&hw->Node0SdmaJobs) <= 6)
        GuardLog("liverpool: node0: job %lu is a present copy on SDMA1: VMID %lu root 0x%llX, IB 0x%llX, %lu dwords%s", seq, vmid,
                 RootPhysical, Va, Bytes / 4, done != seq - 1 ? ", behind a running job" : "");
    return STATUS_SUCCESS;
}

// ---- node 0: the GFX ring ---------------------------------------------------------------------------------------
//
// One job: the directory of its process into VMID 1 and a TLB invalidate (gfx_v7_0_ring_emit_vm_flush), the IB in
// VMID 1 (gfx_v7_0_ring_emit_ib_gfx), and the fence with the end-of-pipe interrupt (gfx_v7_0_ring_emit_fence_gfx),
// whose DPC reports it (LiverpoolDpc -> WddmGpuFence). One VMID for every process: a job of another root waits until
// the ring is idle (STATUS_DEVICE_BUSY makes wddm.c hold it). The directory is named by its CPU physical address,
// which GMC v7 takes for a directory entry and a base as well as the MC one (level 6, measured).
#define LVP_NODE0_VMID 1u

BOOLEAN LiverpoolNode0Fence(_In_ BC250_DEVICE* Device, _Out_ ULONG* Value)
{
    LVP_HW* hw = Hw(Device);
    *Value = 0;
    if (hw == NULL || !hw->Node0Ready || hw->Node0Fence.Va == NULL) return FALSE;
    *Value = ((volatile ULONG*)hw->Node0Fence.Va)[0];
    return TRUE;
}

NTSTATUS LiverpoolNode0Submit(_Inout_ BC250_DEVICE* Device, ULONGLONG RootPhysical, ULONGLONG Va, ULONG Bytes,
                              _Out_ ULONG* Seq)
{
    LVP_HW* hw = Hw(Device);
    ULONG packet[64], n, seq, done;

    *Seq = 0;
    if (hw == NULL || !hw->Node0Ready || !hw->GfxRunning) return STATUS_DEVICE_NOT_READY;
    if (Bytes == 0 || (Bytes & 3) != 0 || Bytes / 4 > 0xFFFFFu || (Va & 3) != 0 || RootPhysical == 0 ||
        (RootPhysical & 0xFFFull) != 0 || (Va >> LVP_VM_VA_BITS) != 0)
        return STATUS_INVALID_PARAMETER;
    if (hw->CopyOnSdma && hw->CopyIbVa == Va && hw->CopyIbRoot == RootPhysical) {
        const ULONG used = hw->CopyIbDwords;
        hw->CopyIbVa = hw->CopyIbRoot = 0;
        return Node0SubmitCopy(hw, RootPhysical, Va, used >= 8 && (used & 7) == 0 && used <= Bytes / 4 ? used * 4 : Bytes, Seq);
    }
    done = ((volatile ULONG*)hw->Node0Fence.Va)[0];
    seq = hw->Node0Seq + 1;
    if (seq == 0) seq = 1;
    n = 0;
    // A job of another process while the last one is still running. This used to be refused (STATUS_DEVICE_BUSY),
    // and wddm.c then held the submission on the processor until the ring was idle: every change of process - the
    // game, the compositor, the window bridge, three or more a frame - cost a spin or an event wait on dxgkrnl's
    // scheduler thread and left the GPU idle until the next job arrived (measured before: 2.9 to 4.0 ms of GFX idle
    // a frame; on 2026-12-05 osu! at 7 ms a frame with stutter, Undertale stuttering under D3D9). The wait is the
    // GPU's own now, as in gfx_v7_0_ring_emit_pipeline_sync: the PFP waits in the ring for the last job's fence,
    // then takes the new directory. The submission returns at once and the GPU goes on without the processor.
    if (done != hw->Node0Seq && (RootPhysical != hw->Node0Root || hw->Node0SdmaLast)) {
        n += LvpEmitPipelineSync(packet + n, hw->Node0Fence.Gpu, hw->Node0Seq);
        if (InterlockedIncrement(&hw->Node0Chained) <= 4)
            GuardLog("liverpool: node0: job %lu chained behind %lu of another process (pipeline sync in the ring)",
                     seq, hw->Node0Seq);
    }
    // Test only: WAIT_REG_MEM (PM4 0x3C, ME, memory, "equal") on a fence dword for a value never written: the CP
    // stops here for good, the TDR comes, and LiverpoolNode0Recover has to restart the GFX block.
    if (hw->InjectGfxHang != 0 && seq == hw->InjectGfxHang) {
        const ULONGLONG wait = hw->Node0Fence.Gpu + 0x800;
        ((volatile ULONG*)hw->Node0Fence.Va)[0x200] = 0;
        packet[n++] = LvpPacket3(0x3C, 5);
        packet[n++] = 3u | (1u << 4);
        packet[n++] = (ULONG)wait & 0xFFFFFFFCu;
        packet[n++] = (ULONG)(wait >> 32) & 0xFFFFu;
        packet[n++] = 0xDEAD6FC0u;
        packet[n++] = 0xFFFFFFFFu;
        packet[n++] = 4;
        GuardLog("liverpool: node0: TEST job %lu: the CP now waits for 0x%llX = 0xDEAD6FC0, which never comes", seq, wait);
        hw->InjectGfxHang = 0;
    }
    n += LvpEmitVmFlush(packet + n, LVP_NODE0_VMID, RootPhysical);
    n += LvpEmitIb(packet + n, Va, Bytes / 4, LVP_NODE0_VMID);
    n += LvpEmitFence(packet + n, hw->Node0Fence.Gpu, seq, TRUE);
    if (!LvpRingSubmit(hw, &hw->Gfx, packet, n)) {
        InterlockedIncrement(&hw->Node0Busy);
        return STATUS_DEVICE_BUSY;
    }
    hw->Node0Seq = seq;
    hw->Node0Root = RootPhysical;
    hw->Node0SdmaLast = FALSE;
    *Seq = seq;
    if (InterlockedIncrement(&hw->Node0Jobs) <= 8)
        GuardLog("liverpool: node0: job %lu: root 0x%llX, IB 0x%llX, %lu dwords", seq, RootPhysical, Va, Bytes / 4);
    return STATUS_SUCCESS;
}

BOOLEAN LiverpoolNode0Recover(_Inout_ BC250_DEVICE* Device)
{
    LVP_HW* hw = Hw(Device);
    ULONG before;
    NTSTATUS status;

    if (hw == NULL || !hw->Node0Ready) return TRUE;
    before = ((volatile ULONG*)hw->Node0Fence.Va)[0];
    if (before == hw->Node0Seq) return TRUE;
    GuardLog("liverpool: node0: job %lu did not end (fence 0x%X): CP_STAT 0x%08X GRBM_STATUS 0x%08X rptr 0x%X wptr 0x%X, "
             "VM fault 0x%08X addr 0x%08X", hw->Node0Seq, before, LvpRead(hw, LVP_mmCP_STAT), LvpRead(hw, LVP_mmGRBM_STATUS),
             LvpRead(hw, LVP_mmCP_RB0_RPTR), hw->Gfx.Wptr, LvpRead(hw, LVP_mmVM_CONTEXT1_PROTECTION_FAULT_STATUS),
             LvpRead(hw, LVP_mmVM_CONTEXT1_PROTECTION_FAULT_ADDR));
    // Where the CP stands in the job (gfx_7_2_d.h, read only): the IB it is in and how much of it is left, the header
    // of the packet the micro engine and the prefetch parser have, and what the CP says it waits for. With the
    // user-mode driver's IB dump (BC250_DUMP_IBS) this names the packet that did not end.
    GuardLog("liverpool: node0: stalled in IB1 0x%02X%08X left %lu dw, IB2 0x%02X%08X left %lu dw; ME header 0x%08X PFP "
             "header 0x%08X; STALLED 1/2/3 0x%08X 0x%08X 0x%08X BUSY 0x%08X CNTX 0x%08X",
             LvpRead(hw, 0xC0CDu) & 0xFFu, LvpRead(hw, 0xC0CCu), LvpRead(hw, 0xC0CEu), LvpRead(hw, 0xC0D0u) & 0xFFu,
             LvpRead(hw, 0xC0CFu), LvpRead(hw, 0xC0D1u), LvpRead(hw, 0x21A1u), LvpRead(hw, 0x21A2u), LvpRead(hw, 0x219Du),
             LvpRead(hw, 0x219Eu), LvpRead(hw, 0x219Cu), LvpRead(hw, 0x219Fu), LvpRead(hw, 0x21B8u));
    status = LvpGfxRestart(hw);
    InterlockedIncrement(&hw->Node0Resets);
    // Faults of the dead job out of the way, then the fence where the ring now is: nothing of it is in flight.
    LvpWrite(hw, LVP_mmVM_CONTEXT1_CNTL2, 4 | 1);
    LvpWrite(hw, LVP_mmVM_CONTEXT1_CNTL2, 4);
    ((volatile ULONG*)hw->Node0Fence.Va)[0] = hw->Node0Seq;
    hw->Node0Root = 0;
    GuardLog("liverpool: node0: GFX restart 0x%08X (reset %ld), CP_STAT 0x%08X", (ULONG)status, hw->Node0Resets,
             LvpRead(hw, LVP_mmCP_STAT));
    return NT_SUCCESS(status);
}
