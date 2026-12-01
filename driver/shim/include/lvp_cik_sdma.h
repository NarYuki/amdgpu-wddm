/* SPDX-License-Identifier: MIT */
/* Derived in part from the MIT-licensed Linux amdgpu driver (cik_sdma.c, Copyright Advanced Micro Devices, Inc.);
 * usable outside the PolyForm-NC tree it is compiled into. */
/*
 * Liverpool (PS4, GCN2, CIK SDMA 2.1): the SDMA packets the paging builders of this tree emit, in the CIK form.
 *
 * A Liverpool image (/DPS4_LIVERPOOL=1, driver/kmd/liverpool.h) compiles the paging emitters of
 * bc250_sdma_copy.c, bc250_sdma.c and bc250_sdma_paging.c with these encoders instead of the SDMA 5.0 ones; a
 * BC-250 image never includes this header. Every packet keeps the dword count of its SDMA 5.0 counterpart, so that
 * the size arithmetic of the builders (gfx.c, bc250_sdma_paging.c) holds unchanged:
 *
 *   packet              SDMA 5.0 (sdma_v5_0.c)           CIK (cik_sdma.c, cikd.h)
 *   COPY linear         7 dw, count = bytes - 1          7 dw, count = bytes, at most 0x1FFFFF
 *   CONSTANT_FILL       5 dw, count = bytes - 1          5 dw, count = bytes, dword fill (extra 2 << 14)
 *   WRITE linear        4 + n dw, count = n - 1          4 + n dw, count = n
 *   SRBM_WRITE          3 dw                             3 dw (extra BYTE_ENABLE 0xF)
 *   POLL_REGMEM         6 dw                             6 dw (POLL_REG_MEM, extra FUNC / M)
 *   FENCE               4 dw                             4 dw
 *   TRAP                2 dw                             1 dw   (the one size that differs: fence_size says so)
 *
 * The facts (opcodes, field positions, maximum counts) are those of Linux's MIT-licensed cikd.h and cik_sdma.c.
 * Liverpool needs a dword fill (extra size 2): the byte fill that cik_sdma_emit_fill_buffer asks for leaves
 * everything but the low byte of the pattern behind (stage 1 level 7, verified on the console).
 *
 * Host-testable: no kernel type, no WDK header.
 */
#ifndef LVP_CIK_SDMA_H
#define LVP_CIK_SDMA_H

#define LVP_CIK_SDMA_OP_NOP             0u
#define LVP_CIK_SDMA_OP_COPY            1u
#define LVP_CIK_SDMA_OP_WRITE           2u
#define LVP_CIK_SDMA_OP_IB              4u
#define LVP_CIK_SDMA_OP_FENCE           5u
#define LVP_CIK_SDMA_OP_TRAP            6u
#define LVP_CIK_SDMA_OP_POLL_REG_MEM    8u
#define LVP_CIK_SDMA_OP_CONSTANT_FILL   11u
#define LVP_CIK_SDMA_OP_GENERATE_PTE    12u
#define LVP_CIK_SDMA_OP_SRBM_WRITE      14u

#define LVP_CIK_SDMA_COPY_MAX_BYTES     0x1FFFFFu       /* cik_sdma_buffer_funcs.copy_max_bytes / fill_max_bytes */
#define LVP_CIK_SDMA_ALIGN_MASK         0xFu            /* cik_sdma_ring_funcs.align_mask */
#define LVP_CIK_SDMA_NOP                0u              /* SDMA_PACKET(SDMA_OPCODE_NOP, 0, 0) */
#define LVP_CIK_SDMA_WRITE_MAX_DWORDS   0xFFFFFu        /* cik: the WRITE count field, 20 bits */

/* gmc_v7_0: the one register an SDMA stream writes, VM_INVALIDATE_REQUEST (dword index), bit n invalidates VMID n. */
#define LVP_CIK_mmVM_INVALIDATE_REQUEST 0x051Eu

static __inline unsigned int LvpCikSdmaPacket(unsigned int Op, unsigned int SubOp, unsigned int Extra)
{
    return ((Extra & 0xFFFFu) << 16) | ((SubOp & 0xFFu) << 8) | (Op & 0xFFu);
}

static __inline unsigned int LvpCikLo(unsigned long long Value) { return (unsigned int)Value; }
static __inline unsigned int LvpCikHi(unsigned long long Value) { return (unsigned int)(Value >> 32); }

/* cik_sdma_emit_copy_buffer. Seven dwords; Bytes in 1..LVP_CIK_SDMA_COPY_MAX_BYTES. */
static __inline unsigned int LvpCikCopy(unsigned int* Out, unsigned long long Src, unsigned long long Dst,
                                        unsigned int Bytes)
{
    Out[0] = LvpCikSdmaPacket(LVP_CIK_SDMA_OP_COPY, 0, 0);
    Out[1] = Bytes;
    Out[2] = 0;                                         /* no endian swap */
    Out[3] = LvpCikLo(Src);
    Out[4] = LvpCikHi(Src);
    Out[5] = LvpCikLo(Dst);
    Out[6] = LvpCikHi(Dst);
    return 7;
}

/* cik_sdma_emit_fill_buffer with a 32 bit fill value (extra size 2). Five dwords; Bytes a multiple of 4. */
static __inline unsigned int LvpCikFill(unsigned int* Out, unsigned long long Dst, unsigned int Value,
                                        unsigned int Bytes)
{
    Out[0] = LvpCikSdmaPacket(LVP_CIK_SDMA_OP_CONSTANT_FILL, 0, 2u << 14);
    Out[1] = LvpCikLo(Dst);
    Out[2] = LvpCikHi(Dst);
    Out[3] = Value;
    Out[4] = Bytes;
    return 5;
}

/* cik_sdma_vm_write_pte: the header of a linear WRITE of Dwords dwords; the data follows. Four dwords. */
static __inline unsigned int LvpCikWriteHeader(unsigned int* Out, unsigned long long Dst, unsigned int Dwords)
{
    Out[0] = LvpCikSdmaPacket(LVP_CIK_SDMA_OP_WRITE, 0, 0);
    Out[1] = LvpCikLo(Dst);
    Out[2] = LvpCikHi(Dst);
    Out[3] = Dwords;
    return 4;
}

/* cik_sdma_ring_emit_wreg. Three dwords. */
static __inline unsigned int LvpCikSrbmWrite(unsigned int* Out, unsigned int Reg, unsigned int Value)
{
    Out[0] = LvpCikSdmaPacket(LVP_CIK_SDMA_OP_SRBM_WRITE, 0, 0xF000u);
    Out[1] = Reg;
    Out[2] = Value;
    return 3;
}

/* POLL_REG_MEM (cik_sdma_ring_emit_pipeline_sync for memory, cik_sdma_ring_emit_vm_flush for a register).
 * Function 3 is "equal". Memory: Address is a byte address, 4 aligned. Register: Address is the dword index.
 * Six dwords. */
static __inline unsigned int LvpCikPoll(unsigned int* Out, int Memory, unsigned long long Address,
                                        unsigned int Reference, unsigned int Mask, unsigned int Interval)
{
    Out[0] = LvpCikSdmaPacket(LVP_CIK_SDMA_OP_POLL_REG_MEM, 0, (3u << 12) | (Memory ? (1u << 15) : 0u));
    if (Memory) {
        Out[1] = LvpCikLo(Address) & 0xFFFFFFFCu;
        Out[2] = LvpCikHi(Address);
    } else {
        Out[1] = (unsigned int)Address << 2;
        Out[2] = 0;
    }
    Out[3] = Reference;
    Out[4] = Mask;
    Out[5] = (0xFFFu << 16) | (Interval & 0xFFFFu);     /* retry count, poll interval */
    return 6;
}

/* cik_sdma_ring_emit_fence, one 32 bit value. Four dwords. */
static __inline unsigned int LvpCikFence(unsigned int* Out, unsigned long long Address, unsigned int Value)
{
    Out[0] = LvpCikSdmaPacket(LVP_CIK_SDMA_OP_FENCE, 0, 0);
    Out[1] = LvpCikLo(Address) & 0xFFFFFFFCu;
    Out[2] = LvpCikHi(Address);
    Out[3] = Value;
    return 4;
}

/* cik_sdma_ring_emit_fence's interrupt. One dword. */
static __inline unsigned int LvpCikTrap(unsigned int* Out)
{
    Out[0] = LvpCikSdmaPacket(LVP_CIK_SDMA_OP_TRAP, 0, 0);
    return 1;
}

/* cik_sdma_ring_emit_ib: the nops that make the four dword packet end on an 8 dword boundary, then the packet.
 * Wptr is the ring position the first dword lands at. At most eleven dwords. */
static __inline unsigned int LvpCikIb(unsigned int* Out, unsigned int Wptr, unsigned long long Address,
                                      unsigned int Dwords, unsigned int Vmid)
{
    unsigned int n = 0, pad = (4u - Wptr) & 7u;
    while (pad--) Out[n++] = LVP_CIK_SDMA_NOP;
    Out[n++] = LvpCikSdmaPacket(LVP_CIK_SDMA_OP_IB, 0, Vmid & 0xFu);
    Out[n++] = LvpCikLo(Address) & 0xFFFFFFE0u;
    Out[n++] = LvpCikHi(Address);
    Out[n++] = Dwords;
    return n;
}

/* The length in dwords of the packet that starts with Header, as this tree emits them, Next being the dword after
 * the header (needed for WRITE only). 0: not a packet a paging stream of this tree contains. */
static __inline unsigned int LvpCikPacketDwords(unsigned int Header, unsigned int Second, unsigned int Fourth)
{
    (void)Second;
    switch (Header & 0xFFu) {
    case LVP_CIK_SDMA_OP_NOP: return 1;
    case LVP_CIK_SDMA_OP_COPY: return (Header & 0xFF00u) == 0 ? 7u : 0u;
    case LVP_CIK_SDMA_OP_WRITE: return (Header & 0xFF00u) == 0 && Fourth != 0 && Fourth <= LVP_CIK_SDMA_WRITE_MAX_DWORDS ?
                                       4u + Fourth : 0u;
    case LVP_CIK_SDMA_OP_FENCE: return 4;
    case LVP_CIK_SDMA_OP_TRAP: return 1;
    case LVP_CIK_SDMA_OP_POLL_REG_MEM: return 6;
    case LVP_CIK_SDMA_OP_CONSTANT_FILL: return 5;
    case LVP_CIK_SDMA_OP_GENERATE_PTE: return 10;
    case LVP_CIK_SDMA_OP_SRBM_WRITE: return 3;
    default: return 0;
    }
}

/* ---- one paging job into the ring (liverpool_wddm.c LiverpoolPagingRing) --------------------------------------
 *
 * Liverpool's SDMA does not run WRITE from its ring, only from an indirect buffer (stage 1 level 7). A job's packets
 * go to the ring as they are, but for each WRITE, which goes into the IB area padded to 8 dwords and is called from
 * the ring where it stood. The only register a job may write is VM_INVALIDATE_REQUEST.
 *
 * LvpCikJobPlan: the ring and IB dwords the job needs (fence, trap and the final padding not included). 0 when a
 * packet is not one this tree emits, overruns the job or writes another register; *BadAt names its first dword. */
static __inline int LvpCikJobPlan(const unsigned int* S, unsigned int N, unsigned int* RingDw, unsigned int* IbDw,
                                  unsigned int* BadAt)
{
    unsigned int i, len;
    *RingDw = *IbDw = 0;
    *BadAt = 0;
    for (i = 0; i < N; i += len) {
        len = LvpCikPacketDwords(S[i], i + 1 < N ? S[i + 1] : 0, i + 3 < N ? S[i + 3] : 0);
        if (len == 0 || len > N - i ||
            ((S[i] & 0xFFu) == LVP_CIK_SDMA_OP_SRBM_WRITE && S[i + 1] != LVP_CIK_mmVM_INVALIDATE_REQUEST)) {
            *BadAt = i;
            return 0;
        }
        if ((S[i] & 0xFFu) == LVP_CIK_SDMA_OP_WRITE) { *IbDw += (len + 7u) & ~7u; *RingDw += 11u; }
        else *RingDw += len;
    }
    return 1;
}

/* LvpCikJobEmit: a planned job as ring words (linear, Ring[0] lands at ring position RingPos) and IB words (Ib[0] is
 * at GPU address IbGpu, 32 byte aligned). Returns the ring dwords written; *IbUsed the IB dwords, *Writes the WRITEs. */
static __inline unsigned int LvpCikJobEmit(const unsigned int* S, unsigned int N, unsigned int RingPos,
                                           unsigned int* Ring, unsigned int* Ib, unsigned long long IbGpu,
                                           unsigned int* IbUsed, unsigned int* Writes)
{
    unsigned int i, j, len, r = 0, b = 0;
    *Writes = 0;
    for (i = 0; i < N; i += len) {
        len = LvpCikPacketDwords(S[i], i + 1 < N ? S[i + 1] : 0, i + 3 < N ? S[i + 3] : 0);
        if ((S[i] & 0xFFu) == LVP_CIK_SDMA_OP_WRITE) {
            const unsigned int start = b;
            for (j = 0; j < len; j++) Ib[b++] = S[i + j];
            while (b & 7u) Ib[b++] = LVP_CIK_SDMA_NOP;                      /* cik_sdma_ring_pad_ib */
            r += LvpCikIb(Ring + r, RingPos + r, IbGpu + (unsigned long long)start * 4u, b - start, 0);
            (*Writes)++;
        } else {
            for (j = 0; j < len; j++) Ring[r++] = S[i + j];
        }
    }
    *IbUsed = b;
    return r;
}

#endif /* LVP_CIK_SDMA_H */
