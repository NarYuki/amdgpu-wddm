// SPDX-License-Identifier: MIT
// Liverpool (PS4) chip layer of the ps4gpu port. Derived in part from the MIT-licensed Linux amdgpu driver
// (Copyright Advanced Micro Devices, Inc.); usable outside the PolyForm-NC tree it is compiled into.
// PlayStation 4 "Liverpool", stage 1: the chip layer under the display-only driver. Internal to the liverpool_*.c
// files; the rest of the driver sees liverpool.h only.
//
// The pieces, in the order a start brings them up, which is the order of the Linux amdgpu IP blocks of this chip
// (cik.c, CHIP_LIVERPOOL: common, gmc_v7_0, cik_ih, [display], gfx_v7_1, cik_sdma):
//   liverpool_hw.c     BAR5 and its accessors, GPU-visible memory, the level sequence and its unwind
//   liverpool_gmc.c    the memory controller's state, the GART (VMID 0)
//   liverpool_ih.c     the interrupt ring, its DPC
//   liverpool_ucode.c  the eight firmware files
//   liverpool_gfx.c    RLC, CP, the GFX ring
//   liverpool_sdma.c   the two SDMA engines and their rings
// Stage 2 (the full WDDM table) builds on the same objects: LVP_RING for command submission, LvpGartMap and
// LvpGartUnmap for VidMm, LvpVmSetPageTable for the per-process address spaces.
#pragma once
#include "liverpool_pure.h"

#define LVP_TAG 'pvLB'

// Memory the GPU reads and writes through the GART: contiguous, nonpaged.
typedef struct _LVP_MEM {
    PVOID Va;
    PHYSICAL_ADDRESS Pa;
    ULONG Bytes;            // a multiple of the page size
    ULONGLONG Gpu;          // its address in VMID 0 once mapped, 0 before
    ULONG GartPage;         // first GART page
    BOOLEAN Mapped;
} LVP_MEM;

// A command ring: a power of two of dwords in GART memory, a software write pointer, and the engine's own way of
// taking a new write pointer and reporting its read pointer.
struct _LVP_HW;
typedef struct _LVP_RING {
    const char* Name;
    LVP_MEM Mem;
    volatile ULONG* Data;
    ULONG Dwords;           // ring size
    ULONG Wptr;             // next dword to write
    ULONG AlignMask;        // the engine's fetch alignment in dwords, minus one
    ULONG Nop;
    ULONG Instance;         // SDMA: 0 or 1
    void (*SetWptr)(struct _LVP_HW* Hw, struct _LVP_RING* Ring);
    ULONG (*GetRptr)(struct _LVP_HW* Hw, struct _LVP_RING* Ring);
    KSPIN_LOCK Lock;        // LvpRingSubmit: the start, the present path's deferred test and node 0 share the GFX ring
} LVP_RING;

typedef struct _LVP_FW {
    PUCHAR Data;
    ULONG Bytes;
    LVP_FW_INFO Info;
} LVP_FW;

// Slots of the write-back page, in dwords. The engines write their read pointers and the fences here.
enum {
    LVP_WB_GFX_RPTR = 0, LVP_WB_SDMA0_RPTR = 8, LVP_WB_SDMA1_RPTR = 16, LVP_WB_GFX_FENCE = 24, LVP_WB_SDMA0_TEST = 32,
    LVP_WB_SDMA1_TEST = 40, LVP_WB_SDMA0_FENCE = 48, LVP_WB_SDMA1_FENCE = 56
};

#define LVP_GFX_RING_BYTES  0x10000u
#define LVP_SDMA_RING_BYTES 0x40000u     // cik_sdma: 256 KiB, the most RB_WPTR (bits 2..17) can address
#define LVP_IH_RING_BYTES   0x10000u
// 4 GiB of GPU address space at MC 0 (Linux sets up 512 MiB on this chip): the OS aperture, the range system memory
// is committed against when video memory lives outside the carve-out, is cut from it (paging_window.h): 2 GiB.
#define LVP_GART_BYTES      0x100000000ull
#define LVP_GART_PAGES      ((ULONG)(LVP_GART_BYTES / LVP_GPU_PAGE_SIZE))
#define LVP_GART_TABLE_BYTES (LVP_GART_PAGES * 8u)          // 8 MiB
// The part of VRAM stage 1 owns: its last 2 MiB. The GART page table is the first MiB of it; the second is kept.
#define LVP_VRAM_OWNED_BYTES 0x1000000ull    // 16 MiB, inside BC250_VRAM_TOP_RESERVED (32 MiB):    // the GART table in the first half, the default page and the test tables after it
#define LVP_POLL_US         100000u         // amdgpu's usec_timeout

typedef struct _LVP_HW {
    BC250_DEVICE* Device;
    ULONG Level;                    // the level this start runs at
    ULONG Reached;                  // the highest level whose step passed
    BOOLEAN Recorded;               // this start wrote the durable "being tried" record
    BOOLEAN Confirmed;              // and has cleared it again

    // BAR5.
    volatile UCHAR* Mmio;
    ULONG MmioBytes;
    PHYSICAL_ADDRESS MmioPhysical;
    volatile LONG WritesRefused;    // by LvpWriteAllowed
    volatile LONG OutOfRange;       // accesses past the end of the BAR
    BOOLEAN InterruptIsMessage;

    // Memory controller.
    ULONGLONG VramMc, VramCpu, VramBytes;
    volatile ULONGLONG* GartTable;  // its mapping: VRAM, write combined; the whole range this stage owns, table first
    ULONG GartTableProtect;
    ULONGLONG GartTableMc;
    ULONG GartNextPage;             // bump allocation of GART pages; stage 1 never returns one
    LVP_MEM Dummy;                  // where a faulting access goes
    BOOLEAN GartSaved, GartEnabled;
    ULONG SavedL1Tlb, SavedL2Cntl, SavedL2Cntl3, SavedContext0Cntl, SavedContext0Cntl2;
    ULONG SavedContext0Start, SavedContext0End, SavedContext0Base, SavedContext0Fault;
    BOOLEAN ApertureSaved;          // level 2 programmed the system aperture and closed the AGP window
    ULONG SavedApertureLow, SavedApertureHigh, SavedApertureDefault, SavedAgpBase, SavedAgpTop, SavedAgpBot;

    // Interrupt ring.
    LVP_MEM Ih;                     // the ring and, in its last page, the write pointer the GPU writes back
    volatile ULONG* IhWptr;
    ULONG IhRptr;                   // bytes
    KSPIN_LOCK IhLock;              // the drain: the DPC, and the start thread before the interrupt is connected
    volatile LONG IhEnabled;
    BOOLEAN IhProgrammed;
    volatile LONG IhInterrupts, IhDpcs, IhEntries, IhEop, IhSdmaTrap, IhOther, IhOverflows;
    volatile LONG IhVUpdate;            // V_UPDATE entries (source 7, CRTC 1) since the DPC last took them: the vertical blank
    volatile LONG IhLastSource;
    // Per source id below 64, where the display controller's sources are: how many entries, and the last one's data
    // word. The firmware leaves display interrupts of CRTC 0 enabled; they arrive here and are counted, no more.
    volatile LONG IhSource[64];
    volatile LONG IhUvdTrap;        // IH source 124 entries: UVD traps, one at the end of each video node job
    ULONG IhSourceData[64];
    ULONGLONG IhSince;              // interrupt time at the enable
    BOOLEAN IhReported;
    ULONG SavedInterruptCntl, SavedInterruptCntl2;

    // Firmware.
    LVP_FW Fw[LVP_FW_COUNT];
    BOOLEAN FwLoaded;

    // GFX.
    LVP_MEM Wb;                     // the write-back page
    volatile ULONG* WbData;
    LVP_RING Gfx;
    BOOLEAN RlcTouched, CpTouched, GfxRunning;
    // What level 4 programmed into the 3D engine and read back (liverpool_constants.c); the caps blob reports it.
    struct {
        BOOLEAN Valid;
        ULONG AddrConfig, CapsAddrConfig, LiveAddrConfig, HdpAddrConfig, McArbRamcfg, RasterConfig, RbMask;
        ULONG CuMask[LVP_MAX_SHADER_ENGINES];
        ULONG TileMode[LVP_TILE_MODES], MacroTileMode[LVP_MACROTILE_MODES];
    } Gb;
    ULONG FenceSequence;
    // The interrupt test of level 4 that could not be decided inside StartDevice (liverpool_gfx.c).
    BOOLEAN DeferredPending;
    ULONG DeferredSequence;
    LONG DeferredEopBefore;
    ULONGLONG DeferredSince;

    // Level 6: the address spaces of VMID 1 to 15 (liverpool_vm.c).
    BOOLEAN VmSaved;
    ULONG SavedContextsDisable;
    ULONG SavedContext1Cntl, SavedContext1Cntl2, SavedContext1Start, SavedContext1End, SavedContext1Base, SavedContext1Fault;

    // SDMA.
    LVP_RING Sdma[2];
    BOOLEAN SdmaTouched, SdmaRunning;

    // Stage 2, the full WDDM table (liverpool_wddm.c): the paging node on SDMA0.
    LVP_MEM PagingFence;            // the SDMA fence slots gfx.c's builders and fences name (BC250_SDMA_FENCE_SLOTS)
    LVP_MEM PagingIb;               // the WRITE packets of the job in flight (WRITE does not run from the ring)
    unsigned int* PagingScratch;    // nonpaged: one job's ring words
    BOOLEAN PagingStarted;          // GfxLiverpoolStart succeeded: GfxLiverpoolStop is owed
    volatile LONG PagingJobs, PagingRefused, PagingWrites, PagingTraps;
    ULONGLONG PagingLargest;        // dwords of the largest job
    ULONG InjectPagingHang;         // test only (liverpool_hw.c): the job number that waits forever, 0 = none
    // Node 0 of the full table (liverpool_wddm.c): IBs of user-mode contexts on the GFX ring, in VMID 1.
    LVP_MEM Node0Fence;             // dword 0: the sequence of the last finished job (EOP write)
    BOOLEAN Node0Ready;
    ULONG Node0Seq;                 // the last sequence on the ring
    ULONGLONG Node0Root;            // the page directory VMID 1 points at (physical, as GMC v7 takes it)
    volatile LONG Node0Jobs, Node0Busy, Node0Resets, Node0Chained;
    // The present copy on SDMA1 (liverpool_wddm.c, Node0SubmitCopy).
    BOOLEAN CopyOnSdma;             // the start's test passed: SDMA1 waits for a fence in memory before it goes on
    BOOLEAN Node0SdmaLast;          // the last node 0 job ran on SDMA1: the next GFX job waits for its fence in the ring
    ULONGLONG CopyIbVa, CopyIbRoot; // the DMA buffer wddm.c named as a present copy for the submission that follows
    ULONG CopyIbDwords;             // how many of its dwords are in use (a multiple of eight)
    ULONGLONG CopyVmidRoot[14];     // the page directories VMID 2..15 point at, for the copies' indirect buffers
    ULONG CopyVmidSeq[14];          // the node 0 sequence of the last copy that used each
    volatile LONG Node0SdmaJobs, Node0SdmaBusy;
    // Copies that wait for the node 0 job before them: submitted to SDMA1 when that job's fence is seen (CopyPump).
    KSPIN_LOCK CopyLock;
    struct { ULONG After, Count, Vmid; ULONG Packet[16]; } CopyQueue[8];
    ULONG CopyHead, CopyCount;
    volatile LONG Node0SdmaDeferred;
    ULONG InjectGfxHang;            // test only: the node 0 job number whose CP waits forever, 0 = none
} LVP_HW;

void LvpWddmRelease(_Inout_ LVP_HW* Hw);   // liverpool_wddm.c: after SDMA is halted (Teardown)

// ---- liverpool_hw.c --------------------------------------------------------------------------------------------
ULONG LvpRead(_In_ LVP_HW* Hw, ULONG Reg);
void LvpWrite(_In_ LVP_HW* Hw, ULONG Reg, ULONG Value);
// Poll until (register & Mask) == Value, for at most LVP_POLL_US. PASSIVE_LEVEL.
BOOLEAN LvpWait(_In_ LVP_HW* Hw, ULONG Reg, ULONG Mask, ULONG Value);
NTSTATUS LvpMemAllocate(_Out_ LVP_MEM* Mem, ULONG Bytes);
void LvpMemFree(_Inout_ LVP_MEM* Mem);
// Ring helpers: all callers are serialized (the start, the stop and the present thread never overlap).
NTSTATUS LvpRingCreate(_In_ LVP_HW* Hw, _Out_ LVP_RING* Ring, _In_z_ const char* Name, ULONG Bytes, ULONG AlignMask,
                       ULONG Nop);
void LvpRingDestroy(_In_ LVP_HW* Hw, _Inout_ LVP_RING* Ring);
void LvpRingReset(_Inout_ LVP_RING* Ring);
// Write Count dwords and hand the padded write pointer to the engine. FALSE when the ring has no room.
BOOLEAN LvpRingSubmit(_In_ LVP_HW* Hw, _Inout_ LVP_RING* Ring, _In_reads_(Count) const ULONG* Dwords, ULONG Count);

// ---- liverpool_gmc.c -------------------------------------------------------------------------------------------
NTSTATUS LvpGmcVerify(_Inout_ LVP_HW* Hw);                  // level 1: reads only
NTSTATUS LvpGartEnable(_Inout_ LVP_HW* Hw);                 // level 2
void LvpGartDisable(_Inout_ LVP_HW* Hw, BOOLEAN Quiet);     // back to what level 2 found
NTSTATUS LvpGartMap(_Inout_ LVP_HW* Hw, _Inout_ LVP_MEM* Mem);
void LvpGartUnmap(_Inout_ LVP_HW* Hw, _Inout_ LVP_MEM* Mem);
void LvpGartFlush(_In_ LVP_HW* Hw, ULONG Vmid);
// The page table of a VMID from 1 to 15, for stage 2. Stage 1 never calls it.
NTSTATUS LvpVmSetPageTable(_In_ LVP_HW* Hw, ULONG Vmid, ULONGLONG TableMc);

// ---- liverpool_ih.c --------------------------------------------------------------------------------------------
NTSTATUS LvpIhStart(_Inout_ LVP_HW* Hw);                    // level 3
void LvpIhStop(_Inout_ LVP_HW* Hw, BOOLEAN Quiet);
void LvpIhReport(_Inout_ LVP_HW* Hw, _In_z_ const char* When);     // the per-source counts, one line; PASSIVE_LEVEL
void LvpIhDrain(_Inout_ LVP_HW* Hw);                        // the DPC's work; also callable at PASSIVE_LEVEL

// ---- liverpool_ucode.c -----------------------------------------------------------------------------------------
NTSTATUS LvpUcodeLoad(_Inout_ LVP_HW* Hw);
// liverpool_uvd.c: the video decoder's bring-up, once at start behind Ps4GpuUvd
extern volatile LONG g_LiverpoolUvd;
void LiverpoolUvdTry(_Inout_ LVP_HW* Hw);
void LiverpoolUvdShutdown(_Inout_ LVP_HW* Hw);
BOOLEAN LiverpoolUvdRunning(void);
// The video decode node (docs/uvd-video-node.md in ps4-uefi): node 2 on Liverpool.
struct _BC250_DEVICE;
BOOLEAN LiverpoolUvdNodeSubmit(_Inout_ struct _BC250_DEVICE* Device, ULONGLONG Root, ULONGLONG Va, ULONG Bytes, UINT Fence);
void LiverpoolUvdNodePoll(_Inout_ struct _BC250_DEVICE* Device);
BOOLEAN LiverpoolUvdNodeBusy(void);
UINT LiverpoolUvdNodeReset(_Inout_ struct _BC250_DEVICE* Device);
void LvpUcodeFree(_Inout_ LVP_HW* Hw);
// Write one validated image into a microcode RAM through its address and data registers, as every loader of
// this chip does: address 0, the words, then the version into the address register.
void LvpUcodeWrite(_In_ LVP_HW* Hw, _In_ const LVP_FW* Fw, ULONG AddrReg, ULONG DataReg);

// ---- liverpool_gfx.c -------------------------------------------------------------------------------------------
NTSTATUS LvpGfxStart(_Inout_ LVP_HW* Hw);                   // level 4
NTSTATUS LvpGfxConstantsInit(_Inout_ LVP_HW* Hw);           // liverpool_constants.c, part of level 4
NTSTATUS LvpGfxRestart(_Inout_ LVP_HW* Hw);                 // node 0 recovery: soft reset to ring test, PASSIVE_LEVEL
void LvpGfxStop(_Inout_ LVP_HW* Hw, BOOLEAN Quiet);
void LvpGfxDeferredTest(_Inout_ LVP_HW* Hw);                // from the present path, PASSIVE_LEVEL

// ---- liverpool_vm.c --------------------------------------------------------------------------------------------
NTSTATUS LvpVmStart(_Inout_ LVP_HW* Hw);                    // level 6: contexts 1-15 on, an IB in VMID 1
void LvpVmStop(_Inout_ LVP_HW* Hw, BOOLEAN Quiet);
// A page of the VRAM this stage owns, by its byte offset in that range: CPU pointer and MC address.
volatile ULONGLONG* LvpOwnedVram(_In_ LVP_HW* Hw, ULONG Offset, _Out_ ULONGLONG* Mc);

// ---- liverpool_paging.c ----------------------------------------------------------------------------------------
NTSTATUS LvpPagingTest(_Inout_ LVP_HW* Hw);                 // level 7: copy, fill and entry writes on SDMA through IBs

// ---- liverpool_sdma.c ------------------------------------------------------------------------------------------
NTSTATUS LvpSdmaStart(_Inout_ LVP_HW* Hw);                  // level 5
void LvpSdmaStop(_Inout_ LVP_HW* Hw, BOOLEAN Quiet);
NTSTATUS LvpSdmaResume(_Inout_ LVP_HW* Hw);                 // halt, soft reset, microcode, rings from 0, run
