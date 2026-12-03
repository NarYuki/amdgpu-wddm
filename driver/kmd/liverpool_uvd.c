// SPDX-License-Identifier: MIT
// Liverpool (PS4) chip layer of the ps4gpu port. Derived in part from the MIT-licensed Linux amdgpu driver
// (Copyright Advanced Micro Devices, Inc.); usable outside the PolyForm-NC tree it is compiled into.
// PlayStation 4 "Liverpool": the video decoder (UVD), first step - bring it up and prove its ring.
//
// What the PS4's Linux does (drivers/gpu/drm/amd/amdgpu/uvd_v5_0.c, uvd_v5_0_liverpool_start): a UVD 5.0 register
// layout on this CIK chip, 64 bit addresses, no clock or power programming at all (cik_set_uvd_clocks returns 0 for
// Liverpool: the decoder runs on what Orbis left; a raw SMC access powered a sibling console off), and a fixed VCPU
// cache layout. Read at start here (LvpUvdProbe): powered, held in soft reset, memory interface idle - the state
// that sequence starts from.
//
// This step: the firmware into a GART-mapped buffer, the start sequence in Linux's order, the ring test (a register
// write through the ring), then the stop sequence and everything freed again. Behind Ps4GpuUvd (default 0): a GPU
// that does not answer here must not cost the desktop anything. Decoding (messages, IBs, the command checks and
// address patching the kernel owes UVD in VMID 0) is the next step.
#include "bc250kmd.h"
#include "liverpool_hw.h"
#include "liverpool_regs.h"
#include "liverpool_uvd_job.h"
#include "paging_window.h"

volatile LONG g_LiverpoolUvd = 0;   // Ps4GpuUvd 1: try the bring-up once at start (liverpool_hw.c reads it)

// uvd_5_0_d.h / oss_2_0_d.h, dword indices
#define UVD_CTX_INDEX                   0x3D28u
#define UVD_CTX_DATA                    0x3D29u
#define UVD_CGC_GATE                    0x3D2Au
#define UVD_CGC_CTRL                    0x3D2Cu
#define UVD_LMI_CTRL2                   0x3D3Du
#define UVD_MASTINT_EN                  0x3D40u
#define UVD_LMI_ADDR_EXT                0x3D65u
#define UVD_LMI_CTRL                    0x3D66u
#define UVD_LMI_STATUS                  0x3D67u
#define UVD_LMI_SWAP_CNTL               0x3D6Du
#define UVD_MP_SWAP_CNTL                0x3D6Fu
#define UVD_MPC_CNTL                    0x3D77u
#define UVD_MPC_SET_MUXA0               0x3D79u
#define UVD_MPC_SET_MUXA1               0x3D7Au
#define UVD_MPC_SET_MUXB0               0x3D7Bu
#define UVD_MPC_SET_MUXB1               0x3D7Cu
#define UVD_MPC_SET_MUX                 0x3D7Du
#define UVD_MPC_SET_ALU                 0x3D7Eu
#define UVD_VCPU_CACHE_OFFSET0          0x3D82u
#define UVD_VCPU_CACHE_SIZE0            0x3D83u
#define UVD_VCPU_CACHE_OFFSET1          0x3D84u
#define UVD_VCPU_CACHE_SIZE1            0x3D85u
#define UVD_VCPU_CACHE_OFFSET2          0x3D86u
#define UVD_VCPU_CACHE_SIZE2            0x3D87u
#define UVD_VCPU_CNTL                   0x3D98u
#define UVD_SOFT_RESET                  0x3DA0u
#define UVD_LMI_RBC_IB_VMID             0x3DA1u
#define UVD_LMI_RBC_RB_VMID             0x3DA3u
#define UVD_RBC_RB_RPTR                 0x3DA4u
#define UVD_RBC_RB_WPTR                 0x3DA5u
#define UVD_RBC_RB_WPTR_CNTL            0x3DA6u
#define UVD_RBC_RB_CNTL                 0x3DA9u
#define UVD_RBC_RB_RPTR_ADDR            0x3DAAu
#define UVD_STATUS                      0x3DAFu
#define UVD_CONTEXT_ID                  0x3DBDu
#define UVD_NO_OP                       0x3BFFu
#define UVD_GPCOM_VCPU_CMD              0x3BC3u
#define UVD_GPCOM_VCPU_DATA0            0x3BC4u
#define UVD_GPCOM_VCPU_DATA1            0x3BC5u
#define UVD_ENGINE_CNTL                 0x3BC6u
#define UVD_LMI_RBC_IB_64BIT_BAR_LOW    0x3C67u
#define UVD_LMI_RBC_IB_64BIT_BAR_HIGH   0x3C66u
#define UVD_RBC_IB_SIZE                 0x3DA2u
#define UVD_UDEC_ADDR_CONFIG            0x3BD3u
#define UVD_UDEC_DB_ADDR_CONFIG         0x3BD4u
#define UVD_UDEC_DBW_ADDR_CONFIG        0x3BD5u
#define UVD_SUVD_CGC_GATE               0x3BE4u
#define UVD_LMI_VCPU_CACHE_64BIT_BAR_LOW  0x3C5Fu
#define UVD_LMI_VCPU_CACHE_64BIT_BAR_HIGH 0x3C5Eu
#define UVD_LMI_RBC_RB_64BIT_BAR_LOW    0x3C69u
#define UVD_LMI_RBC_RB_64BIT_BAR_HIGH   0x3C68u
#define UVD_LMI_EXT40_ADDR              0x3D26u
#define SRBM_SOFT_RESET                 0x0398u
#define GB_ADDR_CONFIG                  0x263Eu
// UVD_CTX (indirect)
#define ixUVD_LMI_VMID_INTERNAL         0x99u
#define ixUVD_LMI_VMID_INTERNAL2        0x9Au
#define ixUVD_LMI_CACHE_CTRL            0x9Bu
#define ixUVD_LMI_VMID_INTERNAL3        0x162u
#define ixUVD_CGC_MEM_CTRL              0xC0u

#define UVD_FW_BO_BYTES     0x2B3000u       // amdgpu_uvd.c: stack + heap + 40 sessions + the ucode, page aligned
#define UVD_RING_DWORDS     512u
#define UVD_PACKET0(reg)    ((ULONG)(reg) & 0xFFFFu)

typedef struct _LVP_UVD {
    LVP_MEM Fw;
    LVP_MEM Ring;
    LVP_MEM Fence;          // one page: the VCPU writes the sequence number of the last finished job at offset 0
    ULONG Wptr;
    ULONG Seq;
    ULONG Fault0;           // VM_CONTEXT0_PROTECTION_FAULT_STATUS when the job started
    ULONG WindowPage;       // GART pages for the caller's buffers of one job, rewritten per job
    ULONG WindowPages;
    BOOLEAN Running;
} LVP_UVD;

#define UVD_WINDOW_PAGES    10240u          // 40 MiB: bitstream, message, feedback, DPB and target of one job

static LVP_UVD g_Uvd;
static FAST_MUTEX g_UvdLock;
static LVP_HW* g_UvdHw;

NTSTATUS LvpFwReadNamed(_In_z_ const char* Name, _Out_ LVP_FW* Fw);
void LvpFwRelease(_Inout_ LVP_FW* Fw);

static ULONG CtxRead(LVP_HW* Hw, ULONG Index)
{
    LvpWrite(Hw, UVD_CTX_INDEX, Index & 0x1FFu);
    return LvpRead(Hw, UVD_CTX_DATA);
}

static void CtxWrite(LVP_HW* Hw, ULONG Index, ULONG Value)
{
    LvpWrite(Hw, UVD_CTX_INDEX, Index & 0x1FFu);
    LvpWrite(Hw, UVD_CTX_DATA, Value);
}

static void Delay(ULONG Microseconds)
{
    LARGE_INTEGER t;
    t.QuadPart = -(LONGLONG)Microseconds * 10;
    KeDelayExecutionThread(KernelMode, FALSE, &t);
}

// SMC indirect space (cik_smc.c RREG32_SMC: SMC_IND_INDEX_0 / SMC_IND_DATA_0). Reads only, and only with
// Ps4GpuUvd bit 3: the UVD clock dividers Orbis left (CG_VCLK_CNTL / CG_DCLK_CNTL and their status).
#define SMC_IND_INDEX_0     0x0080u
#define SMC_IND_DATA_0      0x0081u
#define ixCG_DCLK_CNTL      0xC050009Cu
#define ixCG_DCLK_STATUS    0xC05000A0u
#define ixCG_VCLK_CNTL      0xC05000A4u
#define ixCG_VCLK_STATUS    0xC05000A8u

static ULONG SmcRead(LVP_HW* Hw, ULONG Index)
{
    LvpWrite(Hw, SMC_IND_INDEX_0, Index);
    return LvpRead(Hw, SMC_IND_DATA_0);
}

static void Rmw(LVP_HW* Hw, ULONG Reg, ULONG And, ULONG Or)
{
    LvpWrite(Hw, Reg, (LvpRead(Hw, Reg) & And) | Or);
}

// uvd_v5_0_liverpool_start, in its order (the step numbers are the research note's)
static NTSTATUS UvdStart(LVP_HW* Hw, LVP_UVD* U)
{
    const ULONGLONG fw = U->Fw.Gpu, ring = U->Ring.Gpu;
    const ULONG addr_config = LvpRead(Hw, GB_ADDR_CONFIG);
    ULONG i, v;

    Rmw(Hw, UVD_MASTINT_EN, ~6u, 0);                                          // 1
    Rmw(Hw, UVD_LMI_CTRL2, ~0u, 0x100);                                       // 2 stall UMC
    LvpWrite(Hw, UVD_SOFT_RESET, 0x20FF); Delay(5000);                        // 3
    Rmw(Hw, UVD_CGC_GATE, 0xFFF00008u, 0);                                    // 4
    Rmw(Hw, UVD_SUVD_CGC_GATE, 0xFFFFE000u, 0);                               // 5
    Rmw(Hw, SRBM_SOFT_RESET, ~0x40000u, 0); Delay(5000);                      // 6
    v = LvpRead(Hw, UVD_VCPU_CNTL);
    LvpWrite(Hw, UVD_VCPU_CNTL, (v | 0x200) & ~0x40000u);                     // 7
    LvpWrite(Hw, UVD_LMI_SWAP_CNTL, 0);                                       // 8
    LvpWrite(Hw, UVD_MP_SWAP_CNTL, 0);
    LvpWrite(Hw, UVD_LMI_CTRL, 0x203108);                                     // 9
    LvpWrite(Hw, UVD_MPC_CNTL, 0x10);                                         // 10
    LvpWrite(Hw, UVD_MPC_SET_MUXA0, 0x40C2040);                               // 11
    LvpWrite(Hw, UVD_MPC_SET_MUXA1, 0);
    LvpWrite(Hw, UVD_MPC_SET_MUXB0, 0x40C2040);
    LvpWrite(Hw, UVD_MPC_SET_MUXB1, 0);
    LvpWrite(Hw, UVD_MPC_SET_ALU, 0);
    LvpWrite(Hw, UVD_MPC_SET_MUX, 0x88);
    LvpWrite(Hw, UVD_UDEC_ADDR_CONFIG, addr_config);                          // 12
    LvpWrite(Hw, UVD_UDEC_DB_ADDR_CONFIG, addr_config);
    LvpWrite(Hw, UVD_UDEC_DBW_ADDR_CONFIG, addr_config);
    LvpWrite(Hw, UVD_LMI_VCPU_CACHE_64BIT_BAR_LOW, (ULONG)fw);                // 13
    LvpWrite(Hw, UVD_LMI_VCPU_CACHE_64BIT_BAR_HIGH, (ULONG)(fw >> 32));
    LvpWrite(Hw, UVD_VCPU_CACHE_OFFSET0, 0);
    LvpWrite(Hw, UVD_VCPU_CACHE_SIZE0, 0x7D000);
    LvpWrite(Hw, UVD_VCPU_CACHE_OFFSET1, 0xFA00);
    LvpWrite(Hw, UVD_VCPU_CACHE_SIZE1, 0x40000);
    LvpWrite(Hw, UVD_VCPU_CACHE_OFFSET2, 0x17A00);
    LvpWrite(Hw, UVD_VCPU_CACHE_SIZE2, 0x120800);
    LvpWrite(Hw, UVD_LMI_EXT40_ADDR, 0);
    Rmw(Hw, UVD_LMI_ADDR_EXT, ~0xFu, 0);
    CtxWrite(Hw, ixUVD_LMI_VMID_INTERNAL, CtxRead(Hw, ixUVD_LMI_VMID_INTERNAL) & 0xFF000000u);   // 14
    CtxWrite(Hw, ixUVD_LMI_VMID_INTERNAL2, 0);
    CtxWrite(Hw, ixUVD_LMI_VMID_INTERNAL3, CtxRead(Hw, ixUVD_LMI_VMID_INTERNAL3) & 0xFFFF0000u);
    LvpWrite(Hw, 0x3D3C, 0);
    LvpWrite(Hw, UVD_LMI_RBC_IB_VMID, 0);
    LvpWrite(Hw, UVD_LMI_RBC_RB_VMID, 0);
    LvpWrite(Hw, UVD_LMI_EXT40_ADDR, 0);
    Rmw(Hw, UVD_LMI_ADDR_EXT, ~0xFu, 0);
    CtxWrite(Hw, ixUVD_LMI_CACHE_CTRL, CtxRead(Hw, ixUVD_LMI_CACHE_CTRL) & ~0x10u);
    LvpWrite(Hw, 0x3DAC, 0x10);
    LvpWrite(Hw, 0x3DAB, 3);
    LvpWrite(Hw, UVD_RBC_RB_CNTL, 0x11010101);                                // 15 ring
    LvpWrite(Hw, UVD_LMI_RBC_RB_64BIT_BAR_LOW, (ULONG)ring);
    LvpWrite(Hw, UVD_LMI_RBC_RB_64BIT_BAR_HIGH, (ULONG)(ring >> 32));
    LvpWrite(Hw, UVD_RBC_RB_WPTR_CNTL, 0);
    LvpWrite(Hw, UVD_RBC_RB_RPTR_ADDR, (ULONG)(ring >> 32) >> 2);
    LvpWrite(Hw, UVD_RBC_RB_RPTR, 0);
    LvpWrite(Hw, UVD_RBC_RB_WPTR, 0);
    U->Wptr = 0;
    KeMemoryBarrier();
    Rmw(Hw, UVD_STATUS, ~0u, 4);                                              // 16
    LvpWrite(Hw, UVD_SOFT_RESET, 8); Delay(5000);                             // 17
    Rmw(Hw, UVD_LMI_CTRL2, ~0x100u, 0);                                       // 18
    LvpWrite(Hw, UVD_SOFT_RESET, 0);                                          // 19
    for (i = 0; i < 1000 && !(LvpRead(Hw, UVD_STATUS) & 2); i++) Delay(1000); // 20
    if (!(LvpRead(Hw, UVD_STATUS) & 2)) {
        GuardLog("liverpool: uvd: FAIL the VCPU did not come up in 1 s: STATUS 0x%08X VCPU_CNTL 0x%08X SOFT_RESET 0x%08X "
                 "LMI_STATUS 0x%08X", LvpRead(Hw, UVD_STATUS), LvpRead(Hw, UVD_VCPU_CNTL), LvpRead(Hw, UVD_SOFT_RESET),
                 LvpRead(Hw, UVD_LMI_STATUS));
        return STATUS_DEVICE_NOT_READY;
    }
    GuardLog("liverpool: uvd: VCPU up after %lu ms, STATUS 0x%08X", i, LvpRead(Hw, UVD_STATUS));
    Rmw(Hw, UVD_MASTINT_EN, ~0u, 6);                                          // 21
    Rmw(Hw, UVD_STATUS, ~4u, 0);                                              // 22
    {                                                                         // 23: 512 dwords = 2^11 bytes
        ULONG rb = 0x11010100u | 11u;
        LvpWrite(Hw, UVD_RBC_RB_CNTL, rb);
        LvpWrite(Hw, UVD_RBC_RB_CNTL, rb & ~0x10000u);
    }
    // the MGCG Linux sets right after start; Ps4GpuUvd bit 2 (value 5) leaves the clocks ungated
    if (!(InterlockedCompareExchange(&g_LiverpoolUvd, 0, 0) & 4)) {
        CtxWrite(Hw, ixUVD_CGC_MEM_CTRL, CtxRead(Hw, ixUVD_CGC_MEM_CTRL) | 0xFFFu);
        Rmw(Hw, UVD_CGC_CTRL, ~0u, 1);
    }
    GuardLog("liverpool: uvd: clocks CGC_CTRL 0x%08X CGC_GATE 0x%08X SUVD_CGC_GATE 0x%08X SOFT_RESET 0x%08X VCPU_CNTL 0x%08X",
             LvpRead(Hw, UVD_CGC_CTRL), LvpRead(Hw, UVD_CGC_GATE), LvpRead(Hw, UVD_SUVD_CGC_GATE), LvpRead(Hw, UVD_SOFT_RESET),
             LvpRead(Hw, UVD_VCPU_CNTL));
    return STATUS_SUCCESS;
}

// uvd_v5_0_liverpool_stop
static void UvdStop(LVP_HW* Hw)
{
    ULONG i;
    Rmw(Hw, UVD_MASTINT_EN, ~6u, 0);
    Rmw(Hw, UVD_RBC_RB_CNTL, ~0u, 0x10000);
    Rmw(Hw, UVD_LMI_CTRL2, ~0u, 0x100);
    for (i = 0; i < 10000 && (LvpRead(Hw, UVD_LMI_STATUS) & 0x240u) != 0x240u; i++) KeStallExecutionProcessor(10);
    LvpWrite(Hw, UVD_SOFT_RESET, 0x20FF);
    for (i = 0; i < 10000 && (LvpRead(Hw, UVD_LMI_STATUS) & 0x3Fu) != 0x3Fu; i++) KeStallExecutionProcessor(10);
    Rmw(Hw, UVD_VCPU_CNTL, ~0x200u, 0);
    LvpWrite(Hw, UVD_STATUS, 0);
    GuardLog("liverpool: uvd: stopped, LMI_STATUS 0x%08X SOFT_RESET 0x%08X", LvpRead(Hw, UVD_LMI_STATUS),
             LvpRead(Hw, UVD_SOFT_RESET));
}

static void RingPut(LVP_UVD* U, ULONG Value)
{
    ((volatile ULONG*)U->Ring.Va)[U->Wptr % UVD_RING_DWORDS] = Value;
    U->Wptr++;
}

// amdgpu ring commit: padded with NO_OP pairs to the ring's 64 dword alignment, then WPTR
static void RingCommit(LVP_HW* Hw, LVP_UVD* U)
{
    while (U->Wptr & 0x3Fu) { RingPut(U, UVD_PACKET0(UVD_NO_OP)); RingPut(U, 0); }
    KeMemoryBarrier();
    LvpWrite(Hw, UVD_RBC_RB_WPTR, U->Wptr % UVD_RING_DWORDS);
}

static NTSTATUS UvdRingTest(LVP_HW* Hw, LVP_UVD* U)
{
    ULONG i, v = 0;
    LvpWrite(Hw, UVD_CONTEXT_ID, 0xCAFEDEADu);
    RingPut(U, UVD_PACKET0(UVD_CONTEXT_ID));
    RingPut(U, 0xDEADBEEFu);
    RingCommit(Hw, U);
    for (i = 0; i < 1000; i++) {
        v = LvpRead(Hw, UVD_CONTEXT_ID);
        if (v == 0xDEADBEEFu) break;
        Delay(100);
    }
    GuardLog("liverpool: uvd: ring test %s after %lu polls: CONTEXT_ID 0x%08X RPTR %lu WPTR %lu",
             v == 0xDEADBEEFu ? "PASS" : "FAIL", i, v, LvpRead(Hw, UVD_RBC_RB_RPTR), LvpRead(Hw, UVD_RBC_RB_WPTR));
    return v == 0xDEADBEEFu ? STATUS_SUCCESS : STATUS_IO_TIMEOUT;
}

static void UvdRelease(LVP_HW* Hw, LVP_UVD* U)
{
    ULONG i;
    if (U->WindowPages != 0 && Hw->GartTable != NULL) {
        for (i = 0; i < U->WindowPages; i++)
            Hw->GartTable[U->WindowPage + i] = LvpPte((ULONGLONG)Hw->Dummy.Pa.QuadPart, 0);
        KeMemoryBarrier();
        if (Hw->GartEnabled) LvpGartFlush(Hw, 0);
    }
    U->WindowPages = 0;
    if (U->Fence.Mapped) LvpGartUnmap(Hw, &U->Fence);
    if (U->Ring.Mapped) LvpGartUnmap(Hw, &U->Ring);
    if (U->Fw.Mapped) LvpGartUnmap(Hw, &U->Fw);
    LvpMemFree(&U->Fence);
    LvpMemFree(&U->Ring);
    LvpMemFree(&U->Fw);
}

// At start, PASSIVE_LEVEL, after the GART is up. Ps4GpuUvd 1: bring UVD up, prove the ring and keep it running for
// LiverpoolUvdEscape; 2: the old one-shot test (start, ring test, stop).
BOOLEAN LiverpoolUvdNodeBusy(void);
static volatile LONG g_UvdEscapeActive;

void LiverpoolUvdTry(_Inout_ LVP_HW* Hw)
{
    LVP_UVD* u = &g_Uvd;
    LVP_FW fw;
    NTSTATUS status;
    ULONG size, offset, ucode, mode;

    ExInitializeFastMutex(&g_UvdLock);
    g_UvdHw = NULL;
    mode = (ULONG)InterlockedCompareExchange(&g_LiverpoolUvd, 0, 0) & 3u;
    if (mode == 0) return;
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) return;
    RtlZeroMemory(u, sizeof(*u));
    status = LvpFwReadNamed("liverpool_refresh_uvd.bin", &fw);
    if (!NT_SUCCESS(status)) {
        GuardLog("liverpool: uvd: FAIL liverpool_refresh_uvd.bin not read 0x%08X", (ULONG)status);
        return;
    }
    // amdgpu_ucode.h common_firmware_header: size, header size, versions, ucode_version @16, ucode_size @20, offset @24
    size = fw.Bytes >= 32 ? LvpLe32(fw.Data + 0) : 0;
    ucode = fw.Bytes >= 32 ? LvpLe32(fw.Data + 20) : 0;
    offset = fw.Bytes >= 32 ? LvpLe32(fw.Data + 24) : 0;
    if (size != fw.Bytes || offset < 32 || ucode == 0 || offset > fw.Bytes || ucode > fw.Bytes - offset ||
        ucode + 8 > 0x7D000u) {
        GuardLog("liverpool: uvd: FAIL firmware header: %lu bytes, header says %lu, ucode %lu at %lu", fw.Bytes, size,
                 ucode, offset);
        LvpFwRelease(&fw);
        return;
    }
    GuardLog("liverpool: uvd: firmware %lu bytes, version 0x%08X, ucode %lu bytes at 0x%lX", fw.Bytes,
             LvpLe32(fw.Data + 16), ucode, offset);
    status = LvpMemAllocate(&u->Fw, UVD_FW_BO_BYTES);
    if (NT_SUCCESS(status)) status = LvpMemAllocate(&u->Ring, PAGE_SIZE);
    if (NT_SUCCESS(status)) status = LvpMemAllocate(&u->Fence, PAGE_SIZE);
    if (NT_SUCCESS(status)) {
        RtlZeroMemory(u->Fw.Va, u->Fw.Bytes);
        RtlCopyMemory(u->Fw.Va, fw.Data + offset, ucode);
        RtlZeroMemory(u->Ring.Va, u->Ring.Bytes);
        RtlZeroMemory(u->Fence.Va, u->Fence.Bytes);
        status = LvpGartMap(Hw, &u->Fw);
    }
    if (NT_SUCCESS(status)) status = LvpGartMap(Hw, &u->Ring);
    if (NT_SUCCESS(status)) status = LvpGartMap(Hw, &u->Fence);
    LvpFwRelease(&fw);
    // the job window: GART pages only, bump-allocated below the paging window like every driver page
    if (NT_SUCCESS(status) && mode == 1) {
        if ((ULONGLONG)(Hw->GartNextPage + UVD_WINDOW_PAGES) * LVP_GPU_PAGE_SIZE > PAGING_DRIVER_GTT_LIMIT) {
            status = STATUS_INSUFFICIENT_RESOURCES;
        } else {
            u->WindowPage = Hw->GartNextPage;
            u->WindowPages = UVD_WINDOW_PAGES;
            Hw->GartNextPage += UVD_WINDOW_PAGES;
        }
    }
    if (!NT_SUCCESS(status)) {
        GuardLog("liverpool: uvd: FAIL memory 0x%08X (GART pages used %lu)", (ULONG)status, Hw->GartNextPage);
        UvdRelease(Hw, u);
        return;
    }
    GuardLog("liverpool: uvd: firmware buffer at GPU 0x%llX (%lu bytes), ring at 0x%llX, fence 0x%llX, window %lu pages "
             "at 0x%llX", u->Fw.Gpu, u->Fw.Bytes, u->Ring.Gpu, u->Fence.Gpu, u->WindowPages,
             (ULONGLONG)u->WindowPage * LVP_GPU_PAGE_SIZE);
    if (InterlockedCompareExchange(&g_LiverpoolUvd, 0, 0) & 8) {
        GuardLog("liverpool: uvd: smc reads next (Ps4GpuUvd bit 3)");
        GuardLog("liverpool: uvd: CG_VCLK_CNTL 0x%08X STATUS 0x%08X", SmcRead(Hw, ixCG_VCLK_CNTL), SmcRead(Hw, ixCG_VCLK_STATUS));
        GuardLog("liverpool: uvd: CG_DCLK_CNTL 0x%08X STATUS 0x%08X", SmcRead(Hw, ixCG_DCLK_CNTL), SmcRead(Hw, ixCG_DCLK_STATUS));
    }
    status = UvdStart(Hw, u);
    if (NT_SUCCESS(status)) status = UvdRingTest(Hw, u);
    if (NT_SUCCESS(status) && mode == 1) {
        u->Running = TRUE;
        g_UvdHw = Hw;
        ExSetTimerResolution(10000, TRUE);     // 1 ms: the job wait sleeps instead of spinning
        GuardLog("liverpool: uvd: running, decode jobs accepted");
        return;
    }
    UvdStop(Hw);
    UvdRelease(Hw, u);
}

BOOLEAN LiverpoolUvdRunning(void) { return g_UvdHw != NULL && g_Uvd.Running; }

void LiverpoolUvdShutdown(_Inout_ LVP_HW* Hw)
{
    if (g_UvdHw != Hw || !g_Uvd.Running) return;
    ExAcquireFastMutex(&g_UvdLock);
    g_Uvd.Running = FALSE;
    g_UvdHw = NULL;
    ExSetTimerResolution(0, FALSE);
    UvdStop(Hw);
    UvdRelease(Hw, &g_Uvd);
    ExReleaseFastMutex(&g_UvdLock);
}

// One decode job from user mode (LVP_UVD_JOB, liverpool_uvd_job.h): the caller's buffers locked and laid out in the
// window, the GPCOM commands with their addresses, then the fence (uvd_v5_0_ring_emit_fence) and a wait for it.
// The buffers are the caller's own memory; the commands can only name addresses inside them, the 256 MiB segment
// rule of amdgpu_uvd_cs_pass2 holds because the whole window lies below 64 MiB with the firmware.
static void Emit3(LVP_UVD* U, ULONGLONG Addr, ULONG Cmd)
{
    RingPut(U, UVD_PACKET0(UVD_GPCOM_VCPU_DATA0)); RingPut(U, (ULONG)Addr);
    RingPut(U, UVD_PACKET0(UVD_GPCOM_VCPU_DATA1)); RingPut(U, (ULONG)(Addr >> 32));
    RingPut(U, UVD_PACKET0(UVD_GPCOM_VCPU_CMD));   RingPut(U, Cmd << 1);
}

#define UVD_PROCESS_VMID 14u     // Liverpool runs applications at VMID 1 only (liverpool_wddm.c); 15 is the decoder's

// VMID of every UVD memory client except the VCPU cache and the ring/IB fetch (those stay in GART, VMID 0):
// the VMID nibbles of ixUVD_LMI_VMID_INTERNAL (24 bits), INTERNAL2 (32) and INTERNAL3 (16), as linux-psx sets them.
static void UvdClientsVmid(LVP_HW* Hw, ULONG Vmid)
{
    const ULONG n = Vmid & 0xFu;
    const ULONG all = n * 0x11111111u;
    CtxWrite(Hw, ixUVD_LMI_VMID_INTERNAL, (CtxRead(Hw, ixUVD_LMI_VMID_INTERNAL) & 0xFF000000u) | (all & 0x00FFFFFFu));
    CtxWrite(Hw, ixUVD_LMI_VMID_INTERNAL2, all);
    CtxWrite(Hw, ixUVD_LMI_VMID_INTERNAL3, (CtxRead(Hw, ixUVD_LMI_VMID_INTERNAL3) & 0xFFFF0000u) | (all & 0xFFFFu));
}

NTSTATUS LiverpoolUvdEscape(_Inout_ LVP_UVD_JOB* Job, ULONGLONG ContextRoot)
{
    LVP_UVD* u = &g_Uvd;
    LVP_HW* hw;
    PMDL mdl[LVP_UVD_MAX_BUFFERS];
    ULONGLONG base[LVP_UVD_MAX_BUFFERS];
    ULONG i, page, n, seq;
    NTSTATUS status = STATUS_SUCCESS;
    LARGE_INTEGER t0, t1, freq;
    const BOOLEAN processVm = (Job->Flags & LVP_UVD_JOB_PROCESS_VM) != 0;
    PMDL fenceMdl = NULL;
    volatile ULONG* fence;
    ULONGLONG fenceGpu;

    if (Job->Version != LVP_UVD_JOB_VERSION || Job->BufferCount > LVP_UVD_MAX_BUFFERS ||
        Job->CommandCount > LVP_UVD_MAX_COMMANDS)
        return STATUS_INVALID_PARAMETER;
    for (i = 0; i < Job->CommandCount; i++) {
        const LVP_UVD_COMMAND* c = &Job->Command[i];
        if (c->Cmd == LVP_UVD_CMD_ENGINE_KICK) continue;
        if (c->Buffer >= Job->BufferCount || c->Offset >= Job->Buffer[c->Buffer].Bytes || c->Cmd > 0xFFFFu)
            return STATUS_INVALID_PARAMETER;
    }
    if (processVm && (ContextRoot == 0 || (ContextRoot & 0xFFFull) || Job->FenceVa == 0 || (Job->FenceVa & 3) ||
                      Job->FenceCpu == 0 || (Job->FenceCpu & 3))) {
        static volatile LONG notes;
        if (InterlockedIncrement(&notes) <= 4)
            GuardLog("liverpool: uvd: process-VM job refused: root 0x%llX fence VA 0x%llX CPU 0x%llX (pid %lu)", ContextRoot,
                     Job->FenceVa, Job->FenceCpu, HandleToULong(PsGetCurrentProcessId()));
        return STATUS_INVALID_PARAMETER;
    }
    RtlZeroMemory(mdl, sizeof(mdl));
    ExAcquireFastMutex(&g_UvdLock);
    hw = g_UvdHw;
    if (hw == NULL || !u->Running) { ExReleaseFastMutex(&g_UvdLock); return STATUS_DEVICE_NOT_READY; }
    if (LiverpoolUvdNodeBusy()) { ExReleaseFastMutex(&g_UvdLock); return STATUS_DEVICE_BUSY; }   // node 2 owns the ring
    InterlockedExchange(&g_UvdEscapeActive, 1);        // node 2 kicks wait (LiverpoolUvdNodePoll starts them later)
    page = 0;
    fence = (volatile ULONG*)u->Fence.Va;
    fenceGpu = u->Fence.Gpu;
    if (processVm) {
        // The fence dword of the caller, locked for the poll and seen through a system mapping.
        fenceMdl = IoAllocateMdl((PVOID)(ULONG_PTR)Job->FenceCpu, sizeof(ULONG), FALSE, FALSE, NULL);
        if (fenceMdl == NULL) status = STATUS_INSUFFICIENT_RESOURCES;
        else {
            __try {
                MmProbeAndLockPages(fenceMdl, UserMode, IoModifyAccess);
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                IoFreeMdl(fenceMdl); fenceMdl = NULL;
                status = STATUS_ACCESS_VIOLATION;
            }
        }
        if (NT_SUCCESS(status)) {
            PUCHAR sys = (PUCHAR)MmGetSystemAddressForMdlSafe(fenceMdl, NormalPagePriority | MdlMappingNoExecute);
            if (sys == NULL) status = STATUS_INSUFFICIENT_RESOURCES;
            else fence = (volatile ULONG*)sys;     // the MDL starts at FenceCpu: its system address includes the byte offset
        }
        fenceGpu = Job->FenceVa;
        for (i = 0; i < Job->BufferCount && NT_SUCCESS(status); i++) {
            if (Job->Buffer[i].Address == 0 || Job->Buffer[i].Bytes == 0) status = STATUS_INVALID_PARAMETER;
            base[i] = Job->Buffer[i].Address;
        }
        if (NT_SUCCESS(status)) {
            // VMID 15 takes the caller's root (the previous job at it has retired: jobs here are synchronous)
            LvpVmSetPageTable(hw, UVD_PROCESS_VMID, ContextRoot);
            LvpGartFlush(hw, UVD_PROCESS_VMID);
            UvdClientsVmid(hw, UVD_PROCESS_VMID);
        }
    }
    for (i = 0; !processVm && i < Job->BufferCount && NT_SUCCESS(status); i++) {
        const ULONGLONG va = Job->Buffer[i].Address;
        const ULONG bytes = Job->Buffer[i].Bytes;
        PPFN_NUMBER pfn;
        ULONG k;
        if (bytes == 0 || va == 0) { status = STATUS_INVALID_PARAMETER; break; }
        mdl[i] = IoAllocateMdl((PVOID)(ULONG_PTR)va, bytes, FALSE, FALSE, NULL);
        if (mdl[i] == NULL) { status = STATUS_INSUFFICIENT_RESOURCES; break; }
        __try {
            MmProbeAndLockPages(mdl[i], UserMode, IoModifyAccess);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            IoFreeMdl(mdl[i]); mdl[i] = NULL;
            status = STATUS_ACCESS_VIOLATION;
            break;
        }
        n = ADDRESS_AND_SIZE_TO_SPAN_PAGES((PVOID)(ULONG_PTR)va, bytes);
        if (page + n > u->WindowPages) { status = STATUS_INSUFFICIENT_RESOURCES; break; }
        pfn = MmGetMdlPfnArray(mdl[i]);
        for (k = 0; k < n; k++)
            hw->GartTable[u->WindowPage + page + k] = LvpPte((ULONGLONG)pfn[k] << PAGE_SHIFT, LVP_PTE_FLAGS_SYSTEM);
        base[i] = (ULONGLONG)(u->WindowPage + page) * LVP_GPU_PAGE_SIZE + (va & (PAGE_SIZE - 1));
        page += n;
    }
    if (NT_SUCCESS(status)) {
        KeMemoryBarrier();
        LvpGartFlush(hw, 0);
        seq = ++u->Seq;
        if (seq <= 2 && (InterlockedCompareExchange(&g_LiverpoolUvd, 0, 0) & 8)) {
            GuardLog("liverpool: uvd: job %lu: CG_VCLK_CNTL 0x%08X STATUS 0x%08X", seq, SmcRead(hw, ixCG_VCLK_CNTL),
                     SmcRead(hw, ixCG_VCLK_STATUS));
            GuardLog("liverpool: uvd: job %lu: CG_DCLK_CNTL 0x%08X STATUS 0x%08X", seq, SmcRead(hw, ixCG_DCLK_CNTL),
                     SmcRead(hw, ixCG_DCLK_STATUS));
        }
        u->Fault0 = LvpRead(hw, LVP_mmVM_CONTEXT0_PROTECTION_FAULT_STATUS);
        LvpWrite(hw, LVP_mmVM_CONTEXT1_PROTECTION_FAULT_STATUS, LvpRead(hw, LVP_mmVM_CONTEXT1_PROTECTION_FAULT_STATUS));
        LvpWrite(hw, UVD_LMI_RBC_IB_VMID, 0);          // node 2 jobs fetch their IB at VMID 14
        if (!(Job->Flags & LVP_UVD_JOB_IN_RING)) {
            // the commands in an indirect buffer (second half of the fence page), as amdgpu sends a UVD job
            volatile ULONG* ib = (volatile ULONG*)((PUCHAR)u->Fence.Va + 0x800);
            ULONG n2 = 0;
            for (i = 0; i < Job->CommandCount; i++) {
                if (Job->Command[i].Cmd == LVP_UVD_CMD_ENGINE_KICK) { ib[n2++] = UVD_PACKET0(UVD_ENGINE_CNTL); ib[n2++] = 1; continue; }
                {
                    const ULONGLONG a = base[Job->Command[i].Buffer] + Job->Command[i].Offset;
                    ib[n2++] = UVD_PACKET0(UVD_GPCOM_VCPU_DATA0); ib[n2++] = (ULONG)a;
                    ib[n2++] = UVD_PACKET0(UVD_GPCOM_VCPU_DATA1); ib[n2++] = (ULONG)(a >> 32);
                    ib[n2++] = UVD_PACKET0(UVD_GPCOM_VCPU_CMD);   ib[n2++] = Job->Command[i].Cmd << 1;
                }
            }
            while (n2 & 15u) { ib[n2++] = UVD_PACKET0(UVD_NO_OP); ib[n2++] = 0; }
            KeMemoryBarrier();
            RingPut(u, UVD_PACKET0(UVD_LMI_RBC_IB_64BIT_BAR_LOW));  RingPut(u, (ULONG)(u->Fence.Gpu + 0x800));
            RingPut(u, UVD_PACKET0(UVD_LMI_RBC_IB_64BIT_BAR_HIGH)); RingPut(u, (ULONG)((u->Fence.Gpu + 0x800) >> 32));
            RingPut(u, UVD_PACKET0(UVD_RBC_IB_SIZE));                RingPut(u, n2);
        } else {
            for (i = 0; i < Job->CommandCount; i++)
                if (Job->Command[i].Cmd == LVP_UVD_CMD_ENGINE_KICK) { RingPut(u, UVD_PACKET0(UVD_ENGINE_CNTL)); RingPut(u, 1); }
                else Emit3(u, base[Job->Command[i].Buffer] + Job->Command[i].Offset, Job->Command[i].Cmd);
        }
        // uvd_v5_0_ring_emit_fence, without the trap unless asked (a decode never finished with the commands in the ring and
        // the trap after the fence; through an IB and without the trap, as linux-psx submits, it does)
        RingPut(u, UVD_PACKET0(UVD_CONTEXT_ID)); RingPut(u, seq);
        RingPut(u, UVD_PACKET0(UVD_GPCOM_VCPU_DATA0)); RingPut(u, (ULONG)fenceGpu);
        RingPut(u, UVD_PACKET0(UVD_GPCOM_VCPU_DATA1)); RingPut(u, (ULONG)(fenceGpu >> 32) & 0xFFu);
        RingPut(u, UVD_PACKET0(UVD_GPCOM_VCPU_CMD));   RingPut(u, 0);
        if (Job->Flags & LVP_UVD_JOB_TRAP) {
            RingPut(u, UVD_PACKET0(UVD_GPCOM_VCPU_DATA0)); RingPut(u, 0);
            RingPut(u, UVD_PACKET0(UVD_GPCOM_VCPU_DATA1)); RingPut(u, 0);
            RingPut(u, UVD_PACKET0(UVD_GPCOM_VCPU_CMD));   RingPut(u, 2);
        }
        RingCommit(hw, u);
        t0 = KeQueryPerformanceCounter(&freq);
        for (;;) {
            if (*fence == seq) break;
            t1 = KeQueryPerformanceCounter(NULL);
            if ((ULONGLONG)(t1.QuadPart - t0.QuadPart) * 1000 / (ULONGLONG)freq.QuadPart > (Job->TimeoutMs ? Job->TimeoutMs : 1000)) {
                status = STATUS_IO_TIMEOUT;
                GuardLog("liverpool: uvd: job %lu timed out: fence %lu RPTR %lu WPTR %lu STATUS 0x%08X", seq,
                         *fence, LvpRead(hw, UVD_RBC_RB_RPTR), LvpRead(hw, UVD_RBC_RB_WPTR),
                         LvpRead(hw, UVD_STATUS));
                GuardLog("liverpool: uvd: at the timeout: LMI_STATUS 0x%08X VMID_INTERNAL 0x%08X 0x%08X 0x%08X",
                         LvpRead(hw, UVD_LMI_STATUS), CtxRead(hw, ixUVD_LMI_VMID_INTERNAL), CtxRead(hw, ixUVD_LMI_VMID_INTERNAL2),
                         CtxRead(hw, ixUVD_LMI_VMID_INTERNAL3));
                GuardLog("liverpool: uvd: VM fault ctx0 0x%08X at page 0x%08X (at start 0x%08X)",
                         LvpRead(hw, LVP_mmVM_CONTEXT0_PROTECTION_FAULT_STATUS), LvpRead(hw, LVP_mmVM_CONTEXT0_PROTECTION_FAULT_ADDR), u->Fault0);
                GuardLog("liverpool: uvd: CGC_CTRL 0x%08X CGC_GATE 0x%08X SOFT_RESET 0x%08X VCPU_CNTL 0x%08X",
                         LvpRead(hw, UVD_CGC_CTRL), LvpRead(hw, UVD_CGC_GATE), LvpRead(hw, UVD_SOFT_RESET), LvpRead(hw, UVD_VCPU_CNTL));
                GuardLog("liverpool: uvd: VM fault ctx1 0x%08X at page 0x%08X client 0x%08X",
                         LvpRead(hw, LVP_mmVM_CONTEXT1_PROTECTION_FAULT_STATUS), LvpRead(hw, LVP_mmVM_CONTEXT1_PROTECTION_FAULT_ADDR),
                         LvpRead(hw, LVP_mmVM_CONTEXT1_PROTECTION_FAULT_MCCLIENT));
                for (i = 0; i < Job->BufferCount; i++) {
                    ULONGLONG phys = 0;
                    BOOLEAN sys = FALSE, ok = processVm ? VidMmTranslate(ContextRoot, base[i], &phys, &sys) : FALSE;
                    GuardLog("liverpool: uvd:   buffer %lu at GPU 0x%llX, %lu bytes: %s 0x%llX%s", i, base[i], Job->Buffer[i].Bytes,
                             ok ? "maps to" : "no mapping", phys, ok ? (sys ? " (system)" : " (local)") : "");
                }
                if (processVm) {
                    ULONG pg;
                    for (pg = 0; pg < 4; pg++) {
                        ULONGLONG phys = 0, va = (base[0] & ~0xFFFull) + pg * 0x1000ull;
                        BOOLEAN sys = FALSE, ok = VidMmTranslate(ContextRoot, va, &phys, &sys);
                        GuardLog("liverpool: uvd:   page 0x%llX: %s 0x%llX", va, ok ? "maps to" : "no mapping", phys);
                    }
                    GuardLog("liverpool: uvd:   fence 0x%llX: %s", Job->FenceVa,
                             VidMmTranslate(ContextRoot, Job->FenceVa, &(ULONGLONG){0}, &(BOOLEAN){0}) ? "mapped" : "no mapping");
                }
                if (processVm) GuardLog("liverpool: uvd:   VM_CONTEXTS_DISABLE 0x%08X, context1 range 0x%08X..0x%08X",
                                        LvpRead(hw, LVP_mmVM_CONTEXTS_DISABLE), LvpRead(hw, LVP_mmVM_CONTEXT1_PAGE_TABLE_START_ADDR),
                                        LvpRead(hw, LVP_mmVM_CONTEXT1_PAGE_TABLE_END_ADDR));
                if (processVm) GuardLog("liverpool: uvd:   root 0x%llX, VMID 15 base 0x%08X, CNTL 0x%08X", ContextRoot,
                                        LvpRead(hw, LVP_mmVM_CONTEXT8_PAGE_TABLE_BASE_ADDR + 7), LvpRead(hw, LVP_mmVM_CONTEXT1_CNTL));
                break;
            }
            // A 1080p H.264 frame takes UVD about 13 ms: spin only for the first 0.3 ms (small jobs: create, destroy), then
            // sleep in 1 ms steps (the timer runs at 1 ms resolution while UVD is up, LiverpoolUvdTry), so a decode costs
            // the CPU almost nothing.
            if ((ULONGLONG)(t1.QuadPart - t0.QuadPart) * 1000000 / (ULONGLONG)freq.QuadPart < 300) KeStallExecutionProcessor(20);
            else Delay(1000);
        }
        t1 = KeQueryPerformanceCounter(NULL);
        Job->Microseconds = (ULONG)((ULONGLONG)(t1.QuadPart - t0.QuadPart) * 1000000 / (ULONGLONG)freq.QuadPart);
        Job->Fence = *fence;
    }
    if (processVm) UvdClientsVmid(hw, 0);
    if (fenceMdl != NULL) {
        if (fenceMdl->MdlFlags & MDL_PAGES_LOCKED) MmUnlockPages(fenceMdl);
        IoFreeMdl(fenceMdl);
    }
    // back to the dummy page before the caller's pages are unlocked
    for (i = 0; i < page; i++) hw->GartTable[u->WindowPage + i] = LvpPte((ULONGLONG)hw->Dummy.Pa.QuadPart, 0);
    KeMemoryBarrier();
    LvpGartFlush(hw, 0);
    for (i = 0; i < LVP_UVD_MAX_BUFFERS; i++) {
        if (mdl[i] == NULL) continue;
        if (mdl[i]->MdlFlags & MDL_PAGES_LOCKED) MmUnlockPages(mdl[i]);
        IoFreeMdl(mdl[i]);
    }
    InterlockedExchange(&g_UvdEscapeActive, 0);
    ExReleaseFastMutex(&g_UvdLock);
    Job->Status = (LONG)status;
    return STATUS_SUCCESS;
}

// ---- node 2: the video decode node (docs/uvd-video-node.md in ps4-uefi) --------------------------------------------
// dxgkrnl schedules UVD like any engine: a context on node 2, its submissions reach SubmitCommandVirtual with the
// DMA buffer at a GPU VA of the context's process. That buffer is the UVD IB the UMD wrote (GPCOM packets naming
// process VAs, ENGINE_CNTL at the end). The ring runs one job at a time: VMID 14 takes the job's root, every UVD
// client and the IB fetch use VMID 14, the trap after the IB raises IH source 124, and the DPC retires the job and
// starts the next. One at a time because the root of VMID 14 is written by MMIO and must not change under a job.
#define UVD_NODE_JOBS 64u

typedef struct _UVD_NODE_JOB {
    ULONGLONG Root, Va;
    ULONG Dwords;
    UINT Fence;
    volatile ULONG* FenceCpu;           // the fence dword right after the IB (process VA Va + Dwords*4), mapped
    PMDL FenceMdl;                      // system-memory page: an MDL over its frame; else an I/O-space mapping
    PVOID FenceMap;
} UVD_NODE_JOB;

// Mappings of retired jobs' fence dwords, released at PASSIVE_LEVEL (the next submit or the reset).
static UVD_NODE_JOB g_UvdNodeRetired[UVD_NODE_JOBS];
static ULONG g_UvdNodeRetiredCount;

static KSPIN_LOCK g_UvdNodeLock;
static volatile LONG g_UvdNodeLockReady;
static UVD_NODE_JOB g_UvdNodeQueue[UVD_NODE_JOBS];
static ULONG g_UvdNodeHead, g_UvdNodeTail;          // head: the job on the ring (when g_UvdNodeOnRing)
static BOOLEAN g_UvdNodeOnRing;
static LONG g_UvdNodeTrapsSeen;
static ULONGLONG g_UvdNodeRoot;
static ULONGLONG g_UvdNodeStartedAt;
static volatile LONG g_UvdNodeJobs, g_UvdNodeLogs;

// The fence dword after the job's IB, seen by the CPU. PASSIVE_LEVEL (VidMmTranslate, MmMapIoSpaceEx). A system
// memory page is mapped through an MDL over its frame (cached, as the escape route's fence was); the carve-out
// (VRAM) through an uncached I/O-space mapping.
static BOOLEAN UvdNodeMapFence(ULONGLONG Root, ULONGLONG Va, _Inout_ UVD_NODE_JOB* J)
{
    ULONGLONG phys = 0;
    BOOLEAN sys = FALSE;
    ULONG off = (ULONG)(Va & (PAGE_SIZE - 1));
    PUCHAR base;

    if ((Va & 3) || !VidMmTranslate(Root, Va, &phys, &sys) || phys == 0) return FALSE;
    phys &= ~(ULONGLONG)(PAGE_SIZE - 1);
    if (sys) {
        PMDL mdl = IoAllocateMdl(NULL, PAGE_SIZE, FALSE, FALSE, NULL);
        if (mdl == NULL) return FALSE;
        MmInitializeMdl(mdl, NULL, PAGE_SIZE);
        MmGetMdlPfnArray(mdl)[0] = (PFN_NUMBER)(phys >> PAGE_SHIFT);
        mdl->MdlFlags |= MDL_PAGES_LOCKED;
        base = (PUCHAR)MmMapLockedPagesSpecifyCache(mdl, KernelMode, MmCached, NULL, FALSE,
                                                    NormalPagePriority | MdlMappingNoExecute);
        if (base == NULL) { IoFreeMdl(mdl); return FALSE; }
        J->FenceMdl = mdl;
    } else {
        PHYSICAL_ADDRESS pa;
        pa.QuadPart = (LONGLONG)phys;
        base = (PUCHAR)MmMapIoSpaceEx(pa, PAGE_SIZE, PAGE_READWRITE | PAGE_NOCACHE);
        if (base == NULL) return FALSE;
    }
    J->FenceMap = base;
    J->FenceCpu = (volatile ULONG*)(base + off);
    return TRUE;
}

static void UvdNodeUnmapFence(_Inout_ UVD_NODE_JOB* J)
{
    if (J->FenceMap == NULL) return;
    if (J->FenceMdl != NULL) { MmUnmapLockedPages(J->FenceMap, J->FenceMdl); IoFreeMdl(J->FenceMdl); }
    else MmUnmapIoSpace(J->FenceMap, PAGE_SIZE);
    J->FenceMap = NULL; J->FenceMdl = NULL; J->FenceCpu = NULL;
}

// Under g_UvdNodeLock: the job's mapping goes to the retired list (unmapped later at PASSIVE_LEVEL).
static void UvdNodeRetireLocked(_Inout_ UVD_NODE_JOB* J)
{
    if (J->FenceMap != NULL && g_UvdNodeRetiredCount < UVD_NODE_JOBS) g_UvdNodeRetired[g_UvdNodeRetiredCount++] = *J;
    J->FenceMap = NULL; J->FenceMdl = NULL; J->FenceCpu = NULL;
}

static void UvdNodeReleaseRetired(void)
{
    UVD_NODE_JOB r[UVD_NODE_JOBS];
    ULONG n, i;
    KIRQL irql;

    KeAcquireSpinLock(&g_UvdNodeLock, &irql);
    n = g_UvdNodeRetiredCount;
    for (i = 0; i < n; i++) r[i] = g_UvdNodeRetired[i];
    g_UvdNodeRetiredCount = 0;
    KeReleaseSpinLock(&g_UvdNodeLock, irql);
    for (i = 0; i < n; i++) UvdNodeUnmapFence(&r[i]);
}


void WddmVideoComplete(_Inout_ BC250_DEVICE* Device, UINT Fence);     // wddm.c

static void UvdNodeLockInit(void)
{
    if (InterlockedCompareExchange(&g_UvdNodeLockReady, 1, 0) == 0) KeInitializeSpinLock(&g_UvdNodeLock);
}

BOOLEAN LiverpoolUvdNodeBusy(void)
{
    return g_UvdNodeHead != g_UvdNodeTail;
}

// Under g_UvdNodeLock: the head job onto the ring.
static void UvdNodeKickLocked(LVP_HW* Hw)
{
    LVP_UVD* u = &g_Uvd;
    const UVD_NODE_JOB* j;

    if (g_UvdNodeOnRing || g_UvdNodeHead == g_UvdNodeTail || !u->Running ||
        InterlockedCompareExchange(&g_UvdEscapeActive, 0, 0)) return;
    j = &g_UvdNodeQueue[g_UvdNodeHead % UVD_NODE_JOBS];
    if (j->Root != g_UvdNodeRoot) {
        LvpVmSetPageTable(Hw, UVD_PROCESS_VMID, j->Root);
        g_UvdNodeRoot = j->Root;
    }
    LvpGartFlush(Hw, UVD_PROCESS_VMID);                 // every job: a leaf PTE may have changed under the same root
    UvdClientsVmid(Hw, UVD_PROCESS_VMID);
    LvpWrite(Hw, UVD_LMI_RBC_IB_VMID, UVD_PROCESS_VMID);
    g_UvdNodeTrapsSeen = InterlockedCompareExchange(&Hw->IhUvdTrap, 0, 0);
    RingPut(u, UVD_PACKET0(UVD_LMI_RBC_IB_64BIT_BAR_LOW));  RingPut(u, (ULONG)j->Va);
    RingPut(u, UVD_PACKET0(UVD_LMI_RBC_IB_64BIT_BAR_HIGH)); RingPut(u, (ULONG)(j->Va >> 32));
    RingPut(u, UVD_PACKET0(UVD_RBC_IB_SIZE));                RingPut(u, j->Dwords);
    // the fence (uvd_v5_0_ring_emit_fence): the VCPU writes the fence id to the dword after the IB once the IB's
    // commands are done; the DPC reads it through the KMD's mapping of that page
    RingPut(u, UVD_PACKET0(UVD_CONTEXT_ID));       RingPut(u, j->Fence);
    RingPut(u, UVD_PACKET0(UVD_GPCOM_VCPU_DATA0)); RingPut(u, (ULONG)(j->Va + j->Dwords * 4ull));
    RingPut(u, UVD_PACKET0(UVD_GPCOM_VCPU_DATA1)); RingPut(u, (ULONG)((j->Va + j->Dwords * 4ull) >> 32) & 0xFFu);
    RingPut(u, UVD_PACKET0(UVD_GPCOM_VCPU_CMD));   RingPut(u, 0);
    // the trap: uvd_v5_0_ring_emit_fence's second half; the VCPU raises it once the IB's commands are done
    RingPut(u, UVD_PACKET0(UVD_GPCOM_VCPU_DATA0)); RingPut(u, 0);
    RingPut(u, UVD_PACKET0(UVD_GPCOM_VCPU_DATA1)); RingPut(u, 0);
    RingPut(u, UVD_PACKET0(UVD_GPCOM_VCPU_CMD));   RingPut(u, 2);
    RingCommit(Hw, u);
    g_UvdNodeOnRing = TRUE;
    g_UvdNodeStartedAt = KeQueryInterruptTime();
}

BOOLEAN LiverpoolUvdNodeSubmit(_Inout_ BC250_DEVICE* Device, ULONGLONG Root, ULONGLONG Va, ULONG Bytes, UINT Fence)
{
    LVP_HW* hw = (LVP_HW*)Device->LiverpoolHw;
    KIRQL irql;
    BOOLEAN ok = FALSE;
    UVD_NODE_JOB fj;

    RtlZeroMemory(&fj, sizeof(fj));
    if (KeGetCurrentIrql() != PASSIVE_LEVEL || hw == NULL || g_UvdHw != hw || !g_Uvd.Running || Root == 0 || (Root & 0xFFFull) || Va == 0 || (Va & 3) ||
        Bytes == 0 || (Bytes & 3) || Bytes / 4 > 0xFFFFFu)
        return FALSE;
    UvdNodeLockInit();
    UvdNodeReleaseRetired();
    if (!UvdNodeMapFence(Root, Va + Bytes, &fj)) {
        if (InterlockedIncrement(&g_UvdNodeLogs) <= 8)
            GuardLog("liverpool: uvd node: fence %u refused: no mapping for the fence dword at 0x%llX", Fence, Va + Bytes);
        return FALSE;
    }
    *fj.FenceCpu = ~(ULONG)Fence;
    KeMemoryBarrier();
    KeAcquireSpinLock(&g_UvdNodeLock, &irql);
    if (g_UvdNodeTail - g_UvdNodeHead < UVD_NODE_JOBS) {
        UVD_NODE_JOB* j = &g_UvdNodeQueue[g_UvdNodeTail % UVD_NODE_JOBS];
        *j = fj;
        j->Root = Root; j->Va = Va; j->Dwords = Bytes / 4; j->Fence = Fence;
        fj.FenceMdl = NULL; fj.FenceMap = NULL;
        g_UvdNodeTail++;
        UvdNodeKickLocked(hw);
        ok = TRUE;
    }
    KeReleaseSpinLock(&g_UvdNodeLock, irql);
    if (!ok) UvdNodeUnmapFence(&fj);
    if (ok && InterlockedIncrement(&g_UvdNodeJobs) <= 4)
        GuardLog("liverpool: uvd node: job fence %u, IB 0x%llX %lu dwords, root 0x%llX", Fence, Va, Bytes / 4, Root);
    return ok;
}

// From the DPC (and the watchdog): each UVD trap since the kick retires the job on the ring; the next one starts.
void LiverpoolUvdNodePoll(_Inout_ BC250_DEVICE* Device)
{
    LVP_HW* hw = (LVP_HW*)Device->LiverpoolHw;
    UINT done[UVD_NODE_JOBS];
    ULONG n = 0, i;
    KIRQL irql;

    if (hw == NULL || !g_UvdNodeLockReady) return;
    KeAcquireSpinLock(&g_UvdNodeLock, &irql);
    UvdNodeKickLocked(hw);                              // a job held back by an escape job
    while (g_UvdNodeOnRing) {
        UVD_NODE_JOB* j = &g_UvdNodeQueue[g_UvdNodeHead % UVD_NODE_JOBS];
        KeMemoryBarrier();
        if (*j->FenceCpu != (ULONG)j->Fence) break;
        done[n++] = j->Fence;
        UvdNodeRetireLocked(j);
        g_UvdNodeHead++;
        g_UvdNodeOnRing = FALSE;
        UvdNodeKickLocked(hw);
        if (n == UVD_NODE_JOBS) break;
    }
    if (g_UvdNodeOnRing && KeQueryInterruptTime() - g_UvdNodeStartedAt > 20000000ull &&
        InterlockedIncrement(&g_UvdNodeLogs) <= 4)
        GuardLog("liverpool: uvd node: job fence %u on the ring for 2 s: fence dword 0x%08X RPTR %lu WPTR %lu STATUS 0x%08X traps %ld",
                 g_UvdNodeQueue[g_UvdNodeHead % UVD_NODE_JOBS].Fence, *g_UvdNodeQueue[g_UvdNodeHead % UVD_NODE_JOBS].FenceCpu,
                 LvpRead(hw, UVD_RBC_RB_RPTR), LvpRead(hw, UVD_RBC_RB_WPTR), LvpRead(hw, UVD_STATUS), hw->IhUvdTrap);
    KeReleaseSpinLock(&g_UvdNodeLock, irql);
    for (i = 0; i < n; i++) WddmVideoComplete(Device, done[i]);
}

// ResetEngine / adapter reset of node 2: the queued jobs are dropped (their fences are the caller's to abort), UVD is
// stopped and started again on the same memory. Returns the last fence that was submitted.
UINT LiverpoolUvdNodeReset(_Inout_ BC250_DEVICE* Device)
{
    LVP_HW* hw = (LVP_HW*)Device->LiverpoolHw;
    UINT last = 0;
    KIRQL irql;

    if (hw == NULL || g_UvdHw != hw) return 0;
    UvdNodeLockInit();
    KeAcquireSpinLock(&g_UvdNodeLock, &irql);
    if (g_UvdNodeTail != g_UvdNodeHead) last = g_UvdNodeQueue[(g_UvdNodeTail - 1) % UVD_NODE_JOBS].Fence;
    while (g_UvdNodeHead != g_UvdNodeTail) UvdNodeRetireLocked(&g_UvdNodeQueue[g_UvdNodeHead++ % UVD_NODE_JOBS]);
    g_UvdNodeOnRing = FALSE;
    g_UvdNodeRoot = 0;
    KeReleaseSpinLock(&g_UvdNodeLock, irql);
    if (KeGetCurrentIrql() == PASSIVE_LEVEL) {
        UvdNodeReleaseRetired();
        ExAcquireFastMutex(&g_UvdLock);
        UvdStop(hw);
        g_Uvd.Running = NT_SUCCESS(UvdStart(hw, &g_Uvd)) && NT_SUCCESS(UvdRingTest(hw, &g_Uvd));
        ExReleaseFastMutex(&g_UvdLock);
    }
    GuardLog("liverpool: uvd node: reset, last submitted fence %u, UVD %s", last, g_Uvd.Running ? "running" : "DOWN");
    return last;
}
