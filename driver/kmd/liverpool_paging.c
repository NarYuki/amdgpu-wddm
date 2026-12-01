// SPDX-License-Identifier: MIT
// Liverpool (PS4) chip layer of the ps4gpu port. Derived in part from the MIT-licensed Linux amdgpu driver
// (Copyright Advanced Micro Devices, Inc.); usable outside the PolyForm-NC tree it is compiled into.
// PlayStation 4 "Liverpool", level 7: what DxgkDdiBuildPagingBuffer needs from the SDMA engines.
//
// The paging operations of a WDDM driver come down to four things an engine must do with memory: copy a range
// (TRANSFER), fill a range (FILL), write page table entries from a list (UPDATE_PAGE_TABLE for scattered pages) and
// generate page table entries for a contiguous run. This level runs each once on each SDMA engine and compares
// the result on the CPU. The packets are cik_sdma.c's (MIT license, Copyright Advanced Micro Devices, Inc.):
// cik_sdma_emit_copy_buffer, cik_sdma_emit_fill_buffer, cik_sdma_vm_write_pte, cik_sdma_vm_set_pte_pde, run from an
// indirect buffer (cik_sdma_ring_emit_ib) with cik_sdma_ring_emit_fence behind it.
//
// From an IB, because the WRITE packet does not work directly in the ring on this chip (Linux's ring test avoids it
// for that reason, while its IB test and its page table updates use it inside IBs): the IB path is the one a
// paging buffer will take.
#include "bc250kmd.h"
#include "liverpool_hw.h"

#define LVP_PAGING_BYTES   0x10000u     // each test buffer
#define LVP_PAGING_ENTRIES 8u

static NTSTATUS PagingRun(_Inout_ LVP_HW* Hw, ULONG Engine, _In_ LVP_MEM* Source, _In_ LVP_MEM* Target, _In_ LVP_MEM* Ib)
{
    static const ULONG fenceSlot[2] = { LVP_WB_SDMA0_FENCE, LVP_WB_SDMA1_FENCE };
    LVP_RING* ring = &Hw->Sdma[Engine];
    volatile ULONG *source = (volatile ULONG*)Source->Va, *target = (volatile ULONG*)Target->Va, *ib = (volatile ULONG*)Ib->Va;
    volatile ULONGLONG* entries;
    const ULONG copyBytes = 0x8000, fillAt = 0x8000, fillBytes = 0x4000, writeAt = 0xC000, generateAt = 0xD000;
    const ULONGLONG writeValue = 0x0000001234567067ull, generateBase = 0x0000000F7FC00000ull;
    ULONG packet[32], body[64], n, i, waited, sequence, bad = 0;

    for (i = 0; i < LVP_PAGING_BYTES / 4; i++) { source[i] = 0xA5000000u ^ (i * 2654435761u); target[i] = 0x11111111u; }
    n = LvpEmitSdmaCopy(body, Source->Gpu, Target->Gpu, copyBytes);
    // Extra size 2: a fill with a 32 bit value, which is what a WDDM fill pattern is. (Linux's buffer fill passes 0,
    // a byte fill; measured here, it writes the value's low byte to every byte.)
    n += LvpEmitSdmaFill(body + n, Target->Gpu + fillAt, 0x5EED5EEDu, fillBytes);
    n += LvpEmitSdmaWriteEntries(body + n, Target->Gpu + writeAt, writeValue, LVP_PAGING_ENTRIES, LVP_GPU_PAGE_SIZE);
    n += LvpEmitSdmaGenerateEntries(body + n, Target->Gpu + generateAt, generateBase, LVP_PAGING_ENTRIES, LVP_GPU_PAGE_SIZE,
                                    LVP_PTE_VALID | LVP_PTE_READABLE | LVP_PTE_WRITEABLE);
    for (i = 0; i < n; i++) ib[i] = body[i];
    for (; i & 7; i++) ib[i] = LVP_SDMA_NOP;        // cik_sdma_ring_pad_ib
    sequence = 0x7000 + Engine;
    Hw->WbData[fenceSlot[Engine]] = 0;
    KeMemoryBarrier();

    n = LvpEmitSdmaIb(packet, ring->Wptr, Ib->Gpu, i, 0);
    n += LvpEmitSdmaFence(packet + n, Hw->Wb.Gpu + fenceSlot[Engine] * 4, sequence);
    if (!LvpRingSubmit(Hw, ring, packet, n)) return STATUS_IO_TIMEOUT;
    for (waited = 0; waited < LVP_POLL_US && Hw->WbData[fenceSlot[Engine]] != sequence; waited += 10) KeStallExecutionProcessor(10);
    if (Hw->WbData[fenceSlot[Engine]] != sequence) {
        GuardLog("liverpool: paging: sdma%lu FAIL the fence behind the IB did not arrive (0x%X), rptr 0x%X status 0x%08X",
                 Engine, Hw->WbData[fenceSlot[Engine]],
                 LvpRead(Hw, LVP_mmSDMA0_GFX_RB_RPTR + (Engine ? LVP_SDMA1_REGISTER_OFFSET : 0)),
                 LvpRead(Hw, LVP_mmSDMA0_STATUS_REG + (Engine ? LVP_SDMA1_REGISTER_OFFSET : 0)));
        return STATUS_IO_TIMEOUT;
    }

    for (i = 0; i < copyBytes / 4; i++) if (target[i] != source[i]) bad |= 1;
    for (i = fillAt / 4; i < (fillAt + fillBytes) / 4; i++) if (target[i] != 0x5EED5EEDu) bad |= 2;
    entries = (volatile ULONGLONG*)((PUCHAR)Target->Va + writeAt);
    for (i = 0; i < LVP_PAGING_ENTRIES; i++) if (entries[i] != writeValue + (ULONGLONG)i * LVP_GPU_PAGE_SIZE) bad |= 4;
    if (entries[LVP_PAGING_ENTRIES] != 0x1111111111111111ull) bad |= 16;       // nothing past the end
    entries = (volatile ULONGLONG*)((PUCHAR)Target->Va + generateAt);
    for (i = 0; i < LVP_PAGING_ENTRIES; i++)
        if (entries[i] != ((generateBase + (ULONGLONG)i * LVP_GPU_PAGE_SIZE) | LVP_PTE_VALID | LVP_PTE_READABLE | LVP_PTE_WRITEABLE))
            bad |= 8;
    GuardLog("liverpool: paging: sdma%lu after %lu us: copy %s, fill %s, entry write %s (0x%llX), entry generate %s (0x%llX)",
             Engine, waited, (bad & 1) ? "WRONG" : "ok", (bad & 2) ? "WRONG" : "ok", (bad & 20) ? "WRONG" : "ok",
             *(volatile ULONGLONG*)((PUCHAR)Target->Va + writeAt), (bad & 8) ? "WRONG" : "ok", entries[1]);
    return bad ? STATUS_DEVICE_DATA_ERROR : STATUS_SUCCESS;
}

NTSTATUS LvpPagingTest(_Inout_ LVP_HW* Hw)
{
    LVP_MEM source, target, ib;
    NTSTATUS status, result = STATUS_SUCCESS;
    ULONG engine;

    if (!Hw->SdmaRunning) return STATUS_INVALID_DEVICE_STATE;
    RtlZeroMemory(&source, sizeof(source));
    RtlZeroMemory(&target, sizeof(target));
    RtlZeroMemory(&ib, sizeof(ib));
    status = LvpMemAllocate(&source, LVP_PAGING_BYTES);
    if (NT_SUCCESS(status)) status = LvpMemAllocate(&target, LVP_PAGING_BYTES);
    if (NT_SUCCESS(status)) status = LvpMemAllocate(&ib, LVP_GPU_PAGE_SIZE);
    if (NT_SUCCESS(status)) status = LvpGartMap(Hw, &source);
    if (NT_SUCCESS(status)) status = LvpGartMap(Hw, &target);
    if (NT_SUCCESS(status)) status = LvpGartMap(Hw, &ib);
    if (NT_SUCCESS(status)) {
        for (engine = 0; engine < 2; engine++) {
            status = PagingRun(Hw, engine, &source, &target, &ib);
            if (!NT_SUCCESS(status)) result = status;
            else GuardLog("liverpool: paging: sdma%lu PASS copy, fill, entry write and entry generate from an IB", engine);
        }
        status = result;
    }
    // An engine that did not answer may still hold these pages: it is halted before they go.
    if (status == STATUS_IO_TIMEOUT) LvpSdmaStop(Hw, FALSE);
    LvpGartUnmap(Hw, &source);
    LvpGartUnmap(Hw, &target);
    LvpGartUnmap(Hw, &ib);
    LvpMemFree(&source);
    LvpMemFree(&target);
    LvpMemFree(&ib);
    return status;
}
