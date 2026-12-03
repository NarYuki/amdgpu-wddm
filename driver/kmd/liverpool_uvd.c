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
    ULONG Wptr;
} LVP_UVD;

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
    // the MGCG Linux sets right after start
    CtxWrite(Hw, ixUVD_CGC_MEM_CTRL, CtxRead(Hw, ixUVD_CGC_MEM_CTRL) | 0xFFFu);
    Rmw(Hw, UVD_CGC_CTRL, ~0u, 1);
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

// One try at start, PASSIVE_LEVEL, after the GART is up. Nothing stays behind: UVD is stopped and the memory freed.
void LiverpoolUvdTry(_Inout_ LVP_HW* Hw)
{
    LVP_UVD u;
    LVP_FW fw;
    NTSTATUS status;
    ULONG size, offset, ucode;

    if (InterlockedCompareExchange(&g_LiverpoolUvd, 0, 0) == 0) return;
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) return;
    RtlZeroMemory(&u, sizeof(u));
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
    status = LvpMemAllocate(&u.Fw, UVD_FW_BO_BYTES);
    if (NT_SUCCESS(status)) status = LvpMemAllocate(&u.Ring, PAGE_SIZE);
    if (NT_SUCCESS(status)) {
        RtlZeroMemory(u.Fw.Va, u.Fw.Bytes);
        RtlCopyMemory(u.Fw.Va, fw.Data + offset, ucode);
        RtlZeroMemory(u.Ring.Va, u.Ring.Bytes);
        status = LvpGartMap(Hw, &u.Fw);
    }
    if (NT_SUCCESS(status)) status = LvpGartMap(Hw, &u.Ring);
    LvpFwRelease(&fw);
    if (!NT_SUCCESS(status)) {
        GuardLog("liverpool: uvd: FAIL memory 0x%08X", (ULONG)status);
        goto free;
    }
    GuardLog("liverpool: uvd: firmware buffer at GPU 0x%llX (%lu bytes), ring at 0x%llX", u.Fw.Gpu, u.Fw.Bytes, u.Ring.Gpu);
    status = UvdStart(Hw, &u);
    if (NT_SUCCESS(status)) (void)UvdRingTest(Hw, &u);
    UvdStop(Hw);
free:
    if (u.Ring.Mapped) LvpGartUnmap(Hw, &u.Ring);
    if (u.Fw.Mapped) LvpGartUnmap(Hw, &u.Fw);
    LvpMemFree(&u.Ring);
    LvpMemFree(&u.Fw);
}
