// SPDX-License-Identifier: MIT
// Liverpool (PS4) chip layer of the ps4gpu port. Derived in part from the MIT-licensed Linux amdgpu driver
// (Copyright Advanced Micro Devices, Inc.); usable outside the PolyForm-NC tree it is compiled into.
// PlayStation 4 "Liverpool": the logic of the stage 1 engine bring-up that touches no hardware and no operating
// system, so that a host program can run it (the PS4 repository's windows/ps4gpu/test does, against the real
// firmware files and against values computed the way Linux computes them).
//
// Plain C, no headers: LVP_U32 is 32 bits and unsigned long long 64 bits on every compiler this is built with.
// The packet layouts and the page table entry follow the Linux amdgpu driver (cikd.h, amdgpu_vm.h, amdgpu_gmc.c,
// amdgpu_ring.c, amdgpu_ucode.h, MIT license); the code is this project's.
#pragma once
#include "liverpool_regs.h"

// 32 bits under the name each side already uses for its register values: ULONG in the driver, where long is 32
// bits, and unsigned int in a host test, where it is not.
#ifdef _MSC_VER
typedef unsigned long LVP_U32;
#else
typedef unsigned int LVP_U32;
#endif

// ---- which registers may be written ----------------------------------------------------------------------------
//
// The display must survive whatever a bring-up step gets wrong, so the write accessor asks this before every write.
// Refused: the dword ranges in which the DCE 8 register header (dce/dce_8_0_d.h) places a register - VGA and the
// clock generators, DMIF, the DCE blocks themselves, the second DCE bank - and the registers that say where VRAM
// is (FB_LOCATION, FB_OFFSET, CONFIG_MEMSIZE). The system aperture and the AGP window are not among them: level 2
// programs both as gmc_v7_0_mc_program does, which leaves VRAM, and the scan-out in it, where it is.
#define LVP_mmGRPH_PRIMARY_SURFACE_ADDRESS       0x1A04u     // dce_8_0_d.h, CRTC 0
#define LVP_mmGRPH_PRIMARY_SURFACE_ADDRESS_HIGH  0x1A07u
#define LVP_mmGRPH_UPDATE                        0x1A11u     // read only here
#define LVP_mmGRPH_FLIP_CONTROL                  0x1A12u
#define LVP_mmGRPH_SWAP_CNTL                     0x1A03u     // dce_8_0_d.h: which stored channel feeds red, green, blue
#define LVP_GRPH_SWAP_CROSSBAR_MASK              0x00000330u // GRPH_RED_CROSSBAR (5:4), GRPH_BLUE_CROSSBAR (9:8)
#define LVP_GRPH_SWAP_RED_BLUE                   0x00000220u // red from B, blue from R (cikd.h GRPH_RED_SEL_B, GRPH_BLUE_SEL_R)
#define LVP_GRPH_SURFACE_UPDATE_PENDING          0x00000004u
#define LVP_GRPH_UPDATE_LOCK                     0x00010000u
static __inline int LvpWriteAllowed(LVP_U32 Reg)
{
    if (Reg <= 0x017Fu) return 0;                       // MM_INDEX, VGA, DCCG, pixel clocks
    if (Reg >= 0x02F0u && Reg <= 0x036Fu) return 0;     // DMIF
    if (Reg >= 0x03E0u && Reg <= 0x03FFu) return 0;     // display clock gating
    // The page flip of CRTC 0 (dce_v8_0_page_flip): where the primary surface is and when the change is taken. Not
    // GRPH_PITCH, not GRPH_CONTROL: a surface that needs either is shown by the copy instead.
    if (Reg == LVP_mmGRPH_PRIMARY_SURFACE_ADDRESS || Reg == LVP_mmGRPH_PRIMARY_SURFACE_ADDRESS_HIGH ||
        Reg == LVP_mmGRPH_FLIP_CONTROL) return 1;
    // The crossbar of the same plane: an R8G8B8A8 primary is scanned out as it is (LiverpoolFlipTo).
    if (Reg == LVP_mmGRPH_SWAP_CNTL) return 1;
    if (Reg >= 0x1600u && Reg <= 0x1FFFu) return 0;     // DCE: PLL, audio, DCP, GRPH, LB, SCL, CRTC, FMT, DIG, AUX
    if (Reg >= 0x4000u && Reg <= 0x4FFFu) return 0;     // DCE, second bank
    if (Reg == LVP_mmMC_VM_FB_LOCATION || Reg == LVP_mmMC_VM_FB_OFFSET) return 0;
    if (Reg == LVP_mmCONFIG_MEMSIZE) return 0;
    return 1;
}

// ---- GART page table entry (amdgpu_gmc_set_pte_pde, gmc_v7_0: 40 bit physical addresses) ------------------------
#define LVP_PTE_VALID       (1ull << 0)
#define LVP_PTE_SYSTEM      (1ull << 1)
#define LVP_PTE_SNOOPED     (1ull << 2)
#define LVP_PTE_READABLE    (1ull << 5)
#define LVP_PTE_WRITEABLE   (1ull << 6)
#define LVP_PTE_ADDR_MASK   0x000000FFFFFFF000ull
// What amdgpu_ttm_tt_pte_flags gives a writable, cached system page in the GART (TTM_PL_TT, ttm_cached): 0x67.
// SNOOPED makes the chip's accesses coherent with the CPU's caches, which is what lets rings and write-back pages
// be ordinary cached memory, as they are on Linux.
#define LVP_PTE_FLAGS_SYSTEM (LVP_PTE_VALID | LVP_PTE_SYSTEM | LVP_PTE_SNOOPED | LVP_PTE_READABLE | LVP_PTE_WRITEABLE)
#define LVP_GPU_PAGE_SIZE   4096u

static __inline unsigned long long LvpPte(unsigned long long Physical, unsigned long long Flags)
{
    return (Physical & LVP_PTE_ADDR_MASK) | Flags;
}

// ---- PM4 (cikd.h) ----------------------------------------------------------------------------------------------
static __inline LVP_U32 LvpPacket3(LVP_U32 Opcode, LVP_U32 Count)
{
    return (3u << 30) | ((Opcode & 0xFFu) << 8) | ((Count & 0x3FFFu) << 16);
}
#define LVP_GFX_NOP LvpPacket3(LVP_PACKET3_NOP, 0x3FFF)

// gfx_v7_0_ring_test_ring: three dwords that make the CP write Value into a UCONFIG register.
static __inline LVP_U32 LvpEmitSetUconfig(LVP_U32* Out, LVP_U32 Reg, LVP_U32 Value)
{
    Out[0] = LvpPacket3(LVP_PACKET3_SET_UCONFIG_REG, 1);
    Out[1] = Reg - LVP_PACKET3_SET_UCONFIG_REG_START;
    Out[2] = Value;
    return 3;
}

// One EVENT_WRITE_EOP of gfx_v7_0_ring_emit_fence_gfx: the CP writes the 32 bit Value to Address when the pipe has
// drained, and raises the end-of-pipe interrupt if Interrupt.
static __inline LVP_U32 LvpEmitEop(LVP_U32* Out, unsigned long long Address, LVP_U32 Value, int Interrupt)
{
    Out[0] = LvpPacket3(LVP_PACKET3_EVENT_WRITE_EOP, 4);
    Out[1] = LVP_EOP_TCL1_ACTION_EN | LVP_EOP_TC_ACTION_EN | LVP_EVENT_CACHE_FLUSH_AND_INV_TS | (5u << 8);
    Out[2] = (LVP_U32)Address & 0xFFFFFFFCu;
    Out[3] = ((LVP_U32)(Address >> 32) & 0xFFFFu) | (1u << 29) | ((Interrupt ? 2u : 0u) << 24);
    Out[4] = Value;
    Out[5] = 0;
    return 6;
}

// The fence of gfx_v7_0_ring_emit_fence_gfx: a dummy EOP with the previous value first (its cache flush
// workaround), then the real one. 12 dwords.
static __inline LVP_U32 LvpEmitFence(LVP_U32* Out, unsigned long long Address, LVP_U32 Sequence,
                                          int Interrupt)
{
    LVP_U32 n = LvpEmitEop(Out, Address, Sequence - 1, 0);
    return n + LvpEmitEop(Out + n, Address, Sequence, Interrupt);
}

// gfx_v7_0_ring_emit_wreg on the GFX ring: the PFP writes Value to a register. Five dwords.
static __inline LVP_U32 LvpEmitWreg(LVP_U32* Out, LVP_U32 Reg, LVP_U32 Value)
{
    Out[0] = LvpPacket3(LVP_PACKET3_WRITE_DATA, 3);
    Out[1] = (1u << 30) | (0u << 8);            // WRITE_DATA_ENGINE_SEL(pfp) | WRITE_DATA_DST_SEL(register)
    Out[2] = Reg;
    Out[3] = 0;
    Out[4] = Value;
    return 5;
}

// gfx_v7_0_ring_emit_vm_flush with gmc_v7_0_emit_flush_gpu_tlb: the page directory of a VMID into its base register,
// the TLB invalidate for that VMID, a wait for the invalidate, PFP synchronized to ME. Nineteen dwords.
static __inline LVP_U32 LvpEmitVmFlush(LVP_U32* Out, LVP_U32 Vmid, unsigned long long DirectoryMc)
{
    LVP_U32 n = LvpEmitWreg(Out, Vmid < 8 ? LVP_mmVM_CONTEXT0_PAGE_TABLE_BASE_ADDR + Vmid
                                           : LVP_mmVM_CONTEXT8_PAGE_TABLE_BASE_ADDR + Vmid - 8,
                            (LVP_U32)(DirectoryMc >> 12));
    n += LvpEmitWreg(Out + n, LVP_mmVM_INVALIDATE_REQUEST, 1u << Vmid);
    Out[n++] = LvpPacket3(LVP_PACKET3_WAIT_REG_MEM, 5);
    Out[n++] = 0;                               // operation wait, function always, engine me
    Out[n++] = LVP_mmVM_INVALIDATE_REQUEST;
    Out[n++] = 0;
    Out[n++] = 0;                               // reference
    Out[n++] = 0;                               // mask
    Out[n++] = 0x20;                            // poll interval
    Out[n++] = LvpPacket3(LVP_PACKET3_PFP_SYNC_ME, 0);
    Out[n++] = 0;
    return n;
}

// gfx_v7_0_ring_emit_pipeline_sync: the PFP waits until the fence dword at Address reads Sequence, that is until the
// job that ends with that fence has left the pipeline (its end-of-pipe event wrote it). What follows in the ring -
// the page directory of another process - then cannot reach draws that are still in flight. Seven dwords.
static __inline LVP_U32 LvpEmitPipelineSync(LVP_U32* Out, unsigned long long Address, LVP_U32 Sequence)
{
    Out[0] = LvpPacket3(LVP_PACKET3_WAIT_REG_MEM, 5);
    Out[1] = 3u | (1u << 4) | (1u << 8);        // function equal, memory space, engine pfp
    Out[2] = (LVP_U32)Address & 0xFFFFFFFCu;
    Out[3] = (LVP_U32)(Address >> 32) & 0xFFFFu;
    Out[4] = Sequence;
    Out[5] = 0xFFFFFFFFu;
    Out[6] = 4;                                 // poll interval
    return 7;
}

// gfx_v7_0_ring_emit_ib_gfx: run Dwords dwords at Address in the address space of Vmid. Four dwords.
static __inline LVP_U32 LvpEmitIb(LVP_U32* Out, unsigned long long Address, LVP_U32 Dwords, LVP_U32 Vmid)
{
    Out[0] = LvpPacket3(LVP_PACKET3_INDIRECT_BUFFER, 2);
    Out[1] = (LVP_U32)Address & 0xFFFFFFFCu;
    Out[2] = (LVP_U32)(Address >> 32) & 0xFFFFu;
    Out[3] = Dwords | (Vmid << 24);
    return 4;
}

// WRITE_DATA to memory (destination 5, asynchronous, with write confirm): the ME writes one dword. Five dwords.
static __inline LVP_U32 LvpEmitWriteMemory(LVP_U32* Out, unsigned long long Address, LVP_U32 Value)
{
    Out[0] = LvpPacket3(LVP_PACKET3_WRITE_DATA, 3);
    Out[1] = (5u << 8) | (1u << 20);            // WRITE_DATA_DST_SEL(memory) | WR_CONFIRM
    Out[2] = (LVP_U32)Address & 0xFFFFFFFCu;
    Out[3] = (LVP_U32)(Address >> 32);
    Out[4] = Value;
    return 5;
}

// The two levels of a GMC v7 address space with block size 9: a directory entry names a 4 KiB page table by its MC
// address and maps 2 MiB; a table entry is a GART-style entry (LvpPte). amdgpu_vm's PDE for this chip is the table
// address with VALID.
#define LVP_VM_BLOCK_BITS 9u
static __inline unsigned long long LvpPde(unsigned long long TableMc)
{
    return (TableMc & LVP_PTE_ADDR_MASK) | LVP_PTE_VALID;
}
static __inline LVP_U32 LvpVmDirectoryIndex(unsigned long long Va) { return (LVP_U32)(Va >> (12 + LVP_VM_BLOCK_BITS)); }
static __inline LVP_U32 LvpVmTableIndex(unsigned long long Va) { return (LVP_U32)(Va >> 12) & ((1u << LVP_VM_BLOCK_BITS) - 1); }

// ---- SDMA (cikd.h) ---------------------------------------------------------------------------------------------
static __inline LVP_U32 LvpSdmaPacket(LVP_U32 Opcode, LVP_U32 SubOpcode, LVP_U32 Extra)
{
    return ((Extra & 0xFFFFu) << 16) | ((SubOpcode & 0xFFu) << 8) | (Opcode & 0xFFu);
}
#define LVP_SDMA_NOP LvpSdmaPacket(LVP_SDMA_OPCODE_NOP, 0, 0)

// cik_sdma_ring_test_ring on Liverpool: CONSTANT_FILL, because WRITE does not work in the ring on this chip. Extra
// size 2 selects a 32 bit fill value (0, which cik_sdma_emit_fill_buffer passes, is a byte fill); Bytes is the length
// of the range, at most LVP_SDMA_COPY_MAX_BYTES. Five dwords.
static __inline LVP_U32 LvpEmitSdmaFill(LVP_U32* Out, unsigned long long Address, LVP_U32 Value,
                                             LVP_U32 Bytes)
{
    Out[0] = LvpSdmaPacket(LVP_SDMA_OPCODE_CONSTANT_FILL, 0, 2u << 14);
    Out[1] = (LVP_U32)Address;
    Out[2] = (LVP_U32)(Address >> 32);
    Out[3] = Value;
    Out[4] = Bytes;
    return 5;
}

// cik_sdma_ring_emit_ib: the nops that make the four dword IB packet end on an 8 dword boundary, then the packet.
// At most eleven dwords. The IB itself must be a multiple of 8 dwords at a 32 byte aligned address.
static __inline LVP_U32 LvpEmitSdmaIb(LVP_U32* Out, LVP_U32 Wptr, unsigned long long Address, LVP_U32 Dwords, LVP_U32 Vmid)
{
    LVP_U32 n = 0, pad = (4u - Wptr) & 7u;
    while (pad--) Out[n++] = LVP_SDMA_NOP;
    Out[n++] = LvpSdmaPacket(LVP_SDMA_OPCODE_INDIRECT_BUFFER, 0, Vmid & 0xFu);
    Out[n++] = (LVP_U32)Address & 0xFFFFFFE0u;
    Out[n++] = (LVP_U32)(Address >> 32);
    Out[n++] = Dwords;
    return n;
}

// cik_sdma_emit_copy_buffer: COPY, linear, at most LVP_SDMA_COPY_MAX_BYTES. Seven dwords.
static __inline LVP_U32 LvpEmitSdmaCopy(LVP_U32* Out, unsigned long long Source, unsigned long long Destination,
                                        LVP_U32 Bytes)
{
    Out[0] = LvpSdmaPacket(LVP_SDMA_OPCODE_COPY, 0, 0);
    Out[1] = Bytes;
    Out[2] = 0;                                 // no endian swap
    Out[3] = (LVP_U32)Source;
    Out[4] = (LVP_U32)(Source >> 32);
    Out[5] = (LVP_U32)Destination;
    Out[6] = (LVP_U32)(Destination >> 32);
    return 7;
}

// COPY, linear sub-window (sub-opcode 4), 32 bits a pixel: a rectangle between two linear surfaces of different
// pitches in one packet. The layout is Mesa's ac_emit_sdma_copy_linear_sub_window for SDMA 2.0 (CIK): pitches in
// pixels minus one at bit 16 (14 bits), the size as it is (not minus one). Both surfaces start at the rectangle's
// first pixel, so every offset is 0. The caller keeps the CIK limits: pitches <= 16384 pixels, width and height
// below 16384. Thirteen dwords.
static __inline LVP_U32 LvpEmitSdmaCopyRect32(LVP_U32* Out, unsigned long long Source, LVP_U32 SourcePitchPixels,
                                              unsigned long long Destination, LVP_U32 DestinationPitchPixels,
                                              LVP_U32 Width, LVP_U32 Height)
{
    Out[0] = LvpSdmaPacket(LVP_SDMA_OPCODE_COPY, 4, 0) | (2u << 29);   // log2(4 bytes a pixel)
    Out[1] = (LVP_U32)Source;
    Out[2] = (LVP_U32)(Source >> 32);
    Out[3] = 0;                                                         // x, y
    Out[4] = (SourcePitchPixels - 1) << 16;                             // z 0
    Out[5] = SourcePitchPixels * Height - 1;                            // slice pitch
    Out[6] = (LVP_U32)Destination;
    Out[7] = (LVP_U32)(Destination >> 32);
    Out[8] = 0;
    Out[9] = (DestinationPitchPixels - 1) << 16;
    Out[10] = DestinationPitchPixels * Height - 1;
    Out[11] = Width | (Height << 16);
    Out[12] = 1;                                                        // depth
    return 13;
}

// cik_sdma_vm_write_pte: WRITE, linear, of Count 64 bit values Value, Value + Increment, ... This is the packet that
// does not work directly in the ring on Liverpool; Linux uses it inside IBs. 4 + 2 * Count dwords.
static __inline LVP_U32 LvpEmitSdmaWriteEntries(LVP_U32* Out, unsigned long long Destination, unsigned long long Value,
                                                LVP_U32 Count, LVP_U32 Increment)
{
    LVP_U32 n = 0;
    Out[n++] = LvpSdmaPacket(LVP_SDMA_OPCODE_WRITE, 0, 0);
    Out[n++] = (LVP_U32)Destination;
    Out[n++] = (LVP_U32)(Destination >> 32);
    Out[n++] = Count * 2;
    for (; Count != 0; Count--, Value += Increment) {
        Out[n++] = (LVP_U32)Value;
        Out[n++] = (LVP_U32)(Value >> 32);
    }
    return n;
}

// cik_sdma_vm_set_pte_pde: GENERATE_PTE_PDE, Count entries (Address + i * Increment) | Flags. Ten dwords.
static __inline LVP_U32 LvpEmitSdmaGenerateEntries(LVP_U32* Out, unsigned long long Destination, unsigned long long Address,
                                                   LVP_U32 Count, LVP_U32 Increment, unsigned long long Flags)
{
    Out[0] = LvpSdmaPacket(LVP_SDMA_OPCODE_GENERATE_PTE_PDE, 0, 0);
    Out[1] = (LVP_U32)Destination;
    Out[2] = (LVP_U32)(Destination >> 32);
    Out[3] = (LVP_U32)Flags;
    Out[4] = (LVP_U32)(Flags >> 32);
    Out[5] = (LVP_U32)Address;
    Out[6] = (LVP_U32)(Address >> 32);
    Out[7] = Increment;
    Out[8] = 0;
    Out[9] = Count;
    return 10;
}

// cik_sdma_ring_emit_pipeline_sync: the engine waits until the dword at Address reads Reference (function "equal",
// memory), polling every Interval units, at most 0xFFF times; after that it goes on. Six dwords.
static __inline LVP_U32 LvpEmitSdmaPoll(LVP_U32* Out, unsigned long long Address, LVP_U32 Reference, LVP_U32 Interval)
{
    Out[0] = LvpSdmaPacket(LVP_SDMA_OPCODE_POLL_REG_MEM, 0, (3u << 12) | (1u << 15));   // FUNC(3) equal, M memory (cikd.h)
    Out[1] = (LVP_U32)Address & 0xFFFFFFFCu;
    Out[2] = (LVP_U32)(Address >> 32);
    Out[3] = Reference;
    Out[4] = 0xFFFFFFFFu;
    Out[5] = (0xFFFu << 16) | (Interval & 0xFFFFu);
    return 6;
}

// cik_sdma_ring_emit_fence, 32 bit, and the trap that follows it. Five dwords.
static __inline LVP_U32 LvpEmitSdmaFence(LVP_U32* Out, unsigned long long Address, LVP_U32 Sequence)
{
    Out[0] = LvpSdmaPacket(LVP_SDMA_OPCODE_FENCE, 0, 0);
    Out[1] = (LVP_U32)Address;
    Out[2] = (LVP_U32)(Address >> 32);
    Out[3] = Sequence;
    Out[4] = LvpSdmaPacket(LVP_SDMA_OPCODE_TRAP, 0, 0);
    return 5;
}

// ---- ring arithmetic (amdgpu_ring.c) ---------------------------------------------------------------------------
//
// A ring of Dwords dwords, a power of two. Wptr and rptr count dwords and wrap at Dwords.
static __inline LVP_U32 LvpLog2(LVP_U32 Value)        // order_base_2: the smallest n with 2^n >= Value
{
    LVP_U32 n = 0;
    while (n < 31 && (1u << n) < Value) n++;
    return n;
}

// amdgpu_ring_commit: the nops that bring the write pointer to the engine's fetch alignment.
static __inline LVP_U32 LvpRingPad(LVP_U32 Wptr, LVP_U32 AlignMask)
{
    return (AlignMask + 1 - (Wptr & AlignMask)) & AlignMask;
}

// Dwords that may be written without the write pointer reaching the read pointer (one dword always stays free).
static __inline LVP_U32 LvpRingFree(LVP_U32 Wptr, LVP_U32 Rptr, LVP_U32 Dwords)
{
    return ((Rptr - Wptr - 1) & (Dwords - 1));
}

// CP_RB0_CNTL of gfx_v7_0_cp_gfx_resume: the ring size as log2 of its quad words, and the rptr report interval.
static __inline LVP_U32 LvpGfxRbCntl(LVP_U32 RingBytes)
{
    return (LvpLog2(LVP_GPU_PAGE_SIZE / 8) << 8) | LvpLog2(RingBytes / 8);
}
// SDMA0_GFX_RB_CNTL of cik_sdma_gfx_resume and IH_RB_CNTL of cik_ih_irq_init: the size as log2 of dwords, at bit 1.
static __inline LVP_U32 LvpDwordRbSize(LVP_U32 RingBytes)
{
    return LvpLog2(RingBytes / 4) << 1;
}

// ---- IH ring (cik_ih.c) ----------------------------------------------------------------------------------------
typedef struct _LVP_IH_ENTRY {
    LVP_U32 Source, Data, Ring, Vmid, Pasid;
} LVP_IH_ENTRY;

static __inline void LvpIhDecode(const LVP_U32* Entry, LVP_IH_ENTRY* Out)     // cik_ih_decode_iv
{
    Out->Source = Entry[0] & 0xFFu;
    Out->Data = Entry[1] & 0x0FFFFFFFu;
    Out->Ring = Entry[2] & 0xFFu;
    Out->Vmid = (Entry[2] >> 8) & 0xFFu;
    Out->Pasid = (Entry[2] >> 16) & 0xFFFFu;
}

// cik_ih_get_wptr: the write pointer in bytes as the write-back word holds it. On an overflow the read pointer
// moves to the oldest entry that was not overwritten, and *Overflow tells the caller to clear the flag.
static __inline LVP_U32 LvpIhWptr(LVP_U32 WriteBack, LVP_U32 RingBytes, LVP_U32* Rptr, int* Overflow)
{
    LVP_U32 mask = RingBytes - 1;
    *Overflow = (WriteBack & LVP_IH_RB_WPTR_OVERFLOW) != 0;
    if (*Overflow) {
        WriteBack &= ~LVP_IH_RB_WPTR_OVERFLOW;
        *Rptr = (WriteBack + 16) & mask;
    }
    return WriteBack & mask;
}

// ---- firmware files (amdgpu_ucode.h) ---------------------------------------------------------------------------
enum {
    LVP_FW_PFP, LVP_FW_ME, LVP_FW_CE, LVP_FW_MEC, LVP_FW_MEC2, LVP_FW_RLC, LVP_FW_SDMA, LVP_FW_SDMA1, LVP_FW_COUNT
};
enum { LVP_FW_KIND_GFX, LVP_FW_KIND_RLC, LVP_FW_KIND_SDMA };

typedef struct _LVP_FW_INFO {
    LVP_U32 Version;           // ucode_version
    LVP_U32 Feature;           // ucode_feature_version
    LVP_U32 Offset, Words;     // the microcode: byte offset in the file, length in dwords
    LVP_U32 JtOffset, JtSize;  // jump table, in dwords (gfx and sdma headers); 0 for the RLC
    LVP_U32 IpMajor, IpMinor;
    LVP_U32 Crc;               // the header's crc32 field, reported and not checked (Linux does not check it)
} LVP_FW_INFO;

static __inline const char* LvpFwName(LVP_U32 Index)
{
    static const char* const names[LVP_FW_COUNT] = {
        "liverpool_pfp.bin", "liverpool_me.bin", "liverpool_ce.bin", "liverpool_mec.bin", "liverpool_mec2.bin",
        "liverpool_rlc.bin", "liverpool_sdma.bin", "liverpool_sdma1.bin" };
    return Index < LVP_FW_COUNT ? names[Index] : "";
}
static __inline LVP_U32 LvpFwKind(LVP_U32 Index)
{
    return Index == LVP_FW_RLC ? LVP_FW_KIND_RLC : Index >= LVP_FW_SDMA ? LVP_FW_KIND_SDMA : LVP_FW_KIND_GFX;
}

static __inline LVP_U32 LvpLe32(const unsigned char* At)
{
    return At[0] | ((LVP_U32)At[1] << 8) | ((LVP_U32)At[2] << 16) | ((LVP_U32)At[3] << 24);
}

#define LVP_FW_MAX_BYTES 0x10000u

// 0 when the file is a version 1.0 firmware image of the kind its name says, of exactly the size its header
// states, with the microcode inside the file; otherwise the number of the check that failed. Linux checks the
// size only (amdgpu_ucode_validate); everything else here is this driver's own caution before it writes a
// microcode RAM from the file.
static __inline int LvpFwParse(const unsigned char* Data, LVP_U32 Bytes, LVP_U32 Kind, LVP_FW_INFO* Info)
{
    // common_firmware_header is 32 bytes; the 1.0 headers add 12 (gfx), 20 (rlc) and 16 (sdma).
    static const LVP_U32 headerBytes[3] = { 44, 52, 48 };
    LVP_U32 header, payload, offset;

    Info->Version = Info->Feature = Info->Offset = Info->Words = Info->JtOffset = Info->JtSize = 0;
    Info->IpMajor = Info->IpMinor = Info->Crc = 0;
    if (Kind > LVP_FW_KIND_SDMA) return 1;
    if (Bytes < headerBytes[Kind] || Bytes > LVP_FW_MAX_BYTES || (Bytes & 3) != 0) return 2;
    if (LvpLe32(Data) != Bytes) return 3;                                   // size_bytes
    header = LvpLe32(Data + 4);                                             // header_size_bytes
    if (header != headerBytes[Kind]) return 4;
    if ((LvpLe32(Data + 8) & 0xFFFFu) != 1 || (LvpLe32(Data + 8) >> 16) != 0) return 5;    // header version 1.0
    payload = LvpLe32(Data + 20);                                           // ucode_size_bytes
    offset = LvpLe32(Data + 24);                                            // ucode_array_offset_bytes
    if (payload == 0 || (payload & 3) != 0 || (offset & 3) != 0) return 6;
    if (offset < header || offset > Bytes || payload > Bytes - offset) return 7;
    Info->IpMajor = LvpLe32(Data + 12) & 0xFFFFu;
    Info->IpMinor = LvpLe32(Data + 12) >> 16;
    Info->Version = LvpLe32(Data + 16);
    Info->Crc = LvpLe32(Data + 28);
    Info->Feature = LvpLe32(Data + 32);
    Info->Offset = offset;
    Info->Words = payload / 4;
    if (Kind == LVP_FW_KIND_GFX) { Info->JtOffset = LvpLe32(Data + 36); Info->JtSize = LvpLe32(Data + 40); }
    if (Kind == LVP_FW_KIND_SDMA) { Info->JtOffset = LvpLe32(Data + 40); Info->JtSize = LvpLe32(Data + 44); }
    // A jump table lies inside the microcode.
    if (Info->JtSize != 0 && (Info->JtOffset > Info->Words || Info->JtSize > Info->Words - Info->JtOffset)) return 8;
    return 0;
}

// ---- the stage record ------------------------------------------------------------------------------------------
//
// What a start does with the level the registry asks for, given the durable record of an earlier attempt
// (liverpool_hw.c says where both live). The record holds the level that was being tried and the arm value it was
// tried under; set-stage.cmd writes a new arm value, which is how the owner asks for another attempt.
// ---- the scan-out as the display engine has it (liverpool.c LiverpoolProbe) -----------------------------------
// When dxgkrnl hands over no POST display, the driver inherits what the hardware shows, if it is a plain running
// one: CRTC master enable (CRTC_CONTROL bit 0), not blanked (CRTC_BLANK_CONTROL CRTC_BLANK_DATA_EN, bit 8), primary
// surface on (GRPH_ENABLE bit 0), 32 bits a pixel (GRPH_CONTROL GRPH_DEPTH 2), a sane size, inside VRAM (Cpu != 0).
// Returns the pitch in bytes, 0 when the scan-out is not one to inherit.
static __inline LVP_U32 LvpScanoutPitch(LVP_U32 Crtc, LVP_U32 Blank, LVP_U32 Enable, LVP_U32 Control, LVP_U32 PitchPixels,
                                        LVP_U32 Width, LVP_U32 Height, unsigned long long Cpu)
{
    if (!(Crtc & 1u) || (Blank & 0x100u) || !(Enable & 1u) || (Control & 3u) != 2u || Cpu == 0) return 0;
    if (Width < 640 || Height < 480 || Width > 4096 || Height > 4096 || PitchPixels < Width) return 0;
    return PitchPixels * 4u;
}

#define LVP_STAGE_MAX 7u
#define LVP_STAGE_FULL_TABLE 8u         // the level that asks for the full WDDM table instead of a bring-up level
#define LVP_RECORD_HANDLED 0x100u       // in the record's level: a later start has already answered this attempt

typedef struct _LVP_STAGE_DECISION {
    LVP_U32 Level;         // the level this start runs at
    int Died;                   // an attempt under the same arm value never reached its confirmation
    int FirstAfterDeath;        // and this is the first start to see that
} LVP_STAGE_DECISION;

// DriverEntry's choice of the DDI table. The full table is taken when a display-only start armed it (ArmPresent, under
// arm value Arm) and no record says that an attempt under that same arm value died.
static __inline int LvpEntryFullTable(int ArmPresent, LVP_U32 Arm, int RecordPresent, LVP_U32 RecordArm)
{
    return ArmPresent && !(RecordPresent && RecordArm == Arm);
}

static __inline LVP_STAGE_DECISION LvpStageDecide(LVP_U32 Requested, LVP_U32 Arm, int RecordPresent,
                                                  LVP_U32 RecordLevel, LVP_U32 RecordArm)
{
    LVP_STAGE_DECISION d;
    d.Level = Requested > LVP_STAGE_MAX ? 0 : Requested;    // an unknown level is not "the highest one"
    d.Died = RecordPresent && RecordArm == Arm;
    d.FirstAfterDeath = d.Died && !(RecordLevel & LVP_RECORD_HANDLED);
    if (d.Died) d.Level = 0;
    return d;
}
