// PlayStation 4 "Liverpool", stage 1, level 3: the interrupt ring.
//
// Follows cik_ih.c of the Linux amdgpu driver (MIT license, Copyright Advanced Micro Devices, Inc.):
// cik_ih_irq_init, cik_ih_disable_interrupts, cik_ih_get_wptr, cik_ih_decode_iv, cik_ih_set_rptr. The ring is
// 64 KiB of system memory reached through the GART, with the write pointer the chip writes back in the page
// behind it, as amdgpu_ih_ring_init lays it out.
//
// The interrupt is the device's one MSI message. This level refuses a line interrupt: IH_CNTL's RPTR_REARM, which
// is what makes "write the read pointer" a complete acknowledge, only works with MSI (cik_ih.c says so), and a
// level-triggered line that an acknowledge does not release is a storm.
//
// Nothing enables an interrupt source at this level, so the ring stays empty: the test is the registers. The
// first source is the CP's end-of-pipe interrupt of level 4, which is also the proof that a message arrives.
#include "bc250kmd.h"
#include "liverpool_hw.h"

#define LVP_PCI_COMMAND            0x04
#define LVP_PCI_COMMAND_BUS_MASTER 0x0004

static void DisableInterrupts(_In_ LVP_HW* Hw)      // cik_ih_disable_interrupts
{
    LvpWrite(Hw, LVP_mmIH_RB_CNTL, LvpRead(Hw, LVP_mmIH_RB_CNTL) & ~LVP_IH_RB_CNTL_ENABLE);
    LvpWrite(Hw, LVP_mmIH_CNTL, LvpRead(Hw, LVP_mmIH_CNTL) & ~LVP_IH_CNTL_ENABLE_INTR);
    LvpWrite(Hw, LVP_mmIH_RB_RPTR, 0);
    LvpWrite(Hw, LVP_mmIH_RB_WPTR, 0);
}

NTSTATUS LvpIhStart(_Inout_ LVP_HW* Hw)
{
    BC250_DEVICE* device = Hw->Device;
    ULONG command = 0, bytes = 0, ringCntl, cntl, wptrAddressLow;
    ULONGLONG wptrAddress;
    NTSTATUS status;

    if (!Hw->InterruptIsMessage) {
        GuardLog("liverpool: ih: FAIL Windows assigned a line interrupt, this level needs the MSI");
        return STATUS_NOT_SUPPORTED;
    }
    // pci_set_master in Linux. Here PCI.SYS owns the command register: read it, and refuse rather than write it.
    status = device->Dxgk.DxgkCbReadDeviceSpace(device->Dxgk.DeviceHandle, DXGK_WHICHSPACE_CONFIG, &command,
                                                LVP_PCI_COMMAND, sizeof(USHORT), &bytes);
    if (!NT_SUCCESS(status) || bytes != sizeof(USHORT) || !(command & LVP_PCI_COMMAND_BUS_MASTER)) {
        GuardLog("liverpool: ih: FAIL bus mastering is off (command 0x%04X, read 0x%08X): no message could be sent",
                 command, (ULONG)status);
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    status = LvpMemAllocate(&Hw->Ih, LVP_IH_RING_BYTES + LVP_GPU_PAGE_SIZE);
    if (NT_SUCCESS(status)) status = LvpGartMap(Hw, &Hw->Ih);
    if (!NT_SUCCESS(status)) {
        GuardLog("liverpool: ih: FAIL no ring memory 0x%08X", (ULONG)status);
        return status;
    }
    Hw->IhWptr = (volatile ULONG*)((PUCHAR)Hw->Ih.Va + LVP_IH_RING_BYTES);
    wptrAddress = Hw->Ih.Gpu + LVP_IH_RING_BYTES;
    Hw->IhRptr = 0;
    Hw->IhInterrupts = Hw->IhDpcs = Hw->IhEntries = Hw->IhEop = Hw->IhSdmaTrap = Hw->IhOther = Hw->IhOverflows = 0;
    Hw->SavedInterruptCntl = LvpRead(Hw, LVP_mmINTERRUPT_CNTL);
    Hw->SavedInterruptCntl2 = LvpRead(Hw, LVP_mmINTERRUPT_CNTL2);
    Hw->IhProgrammed = TRUE;

    // cik_ih_irq_init.
    DisableInterrupts(Hw);
    LvpWrite(Hw, LVP_mmINTERRUPT_CNTL2, (ULONG)((ULONGLONG)Hw->Dummy.Pa.QuadPart >> 8));
    // No dummy read (MSI), and snooped requests: the ring is cached memory.
    LvpWrite(Hw, LVP_mmINTERRUPT_CNTL, Hw->SavedInterruptCntl &
             ~(LVP_INTERRUPT_CNTL_IH_DUMMY_RD_OVERRIDE | LVP_INTERRUPT_CNTL_IH_REQ_NONSNOOP_EN));
    LvpWrite(Hw, LVP_mmIH_RB_BASE, (ULONG)(Hw->Ih.Gpu >> 8));
    ringCntl = LVP_IH_RB_CNTL_WPTR_OVERFLOW_ENABLE | LVP_IH_RB_CNTL_WPTR_OVERFLOW_CLEAR |
               LvpDwordRbSize(LVP_IH_RING_BYTES) | LVP_IH_RB_CNTL_WPTR_WRITEBACK_ENABLE;
    wptrAddressLow = (ULONG)wptrAddress;
    LvpWrite(Hw, LVP_mmIH_RB_WPTR_ADDR_LO, wptrAddressLow);
    LvpWrite(Hw, LVP_mmIH_RB_WPTR_ADDR_HI, (ULONG)(wptrAddress >> 32) & 0xFF);
    LvpWrite(Hw, LVP_mmIH_RB_CNTL, ringCntl);
    LvpWrite(Hw, LVP_mmIH_RB_RPTR, 0);
    LvpWrite(Hw, LVP_mmIH_RB_WPTR, 0);
    cntl = (0x10u << LVP_IH_CNTL_MC_WRREQ_CREDIT_SHIFT) | (0x10u << LVP_IH_CNTL_MC_WR_CLEAN_CNT_SHIFT) |
           LVP_IH_CNTL_RPTR_REARM;
    LvpWrite(Hw, LVP_mmIH_CNTL, cntl);
    // cik_ih_enable_interrupts. From here on the interrupt routine queues the DPC.
    InterlockedExchange(&Hw->IhEnabled, 1);
    LvpWrite(Hw, LVP_mmIH_CNTL, cntl | LVP_IH_CNTL_ENABLE_INTR);
    LvpWrite(Hw, LVP_mmIH_RB_CNTL, ringCntl | LVP_IH_RB_CNTL_ENABLE);

    ringCntl = LvpRead(Hw, LVP_mmIH_RB_CNTL);
    cntl = LvpRead(Hw, LVP_mmIH_CNTL);
    GuardLog("liverpool: ih: ring MC 0x%llX base 0x%08X cntl 0x%08X ih 0x%08X rptr 0x%X wptr 0x%X write-back 0x%X",
             Hw->Ih.Gpu, LvpRead(Hw, LVP_mmIH_RB_BASE), ringCntl, cntl, LvpRead(Hw, LVP_mmIH_RB_RPTR),
             LvpRead(Hw, LVP_mmIH_RB_WPTR), *Hw->IhWptr);
    if (LvpRead(Hw, LVP_mmIH_RB_BASE) != (ULONG)(Hw->Ih.Gpu >> 8) || !(ringCntl & LVP_IH_RB_CNTL_ENABLE) ||
        !(cntl & LVP_IH_CNTL_ENABLE_INTR)) {
        GuardLog("liverpool: ih: FAIL the registers do not read back");
        return STATUS_DEVICE_HARDWARE_ERROR;
    }
    GuardLog("liverpool: ih: PASS, enabled on the MSI, no source enabled yet");
    return STATUS_SUCCESS;
}

// amdgpu_ih_process with cik_ih's callbacks. DISPATCH_LEVEL or below.
void LvpIhDrain(_Inout_ LVP_HW* Hw)
{
    const ULONG mask = LVP_IH_RING_BYTES - 1;
    const volatile ULONG* ring = (const volatile ULONG*)Hw->Ih.Va;
    ULONG wptr, pass;
    int overflow;
    KIRQL irql;

    KeAcquireSpinLock(&Hw->IhLock, &irql);
    // Two passes: an entry that arrives while the read pointer is being written is taken by the second.
    for (pass = 0; pass < 2 && InterlockedCompareExchange(&Hw->IhEnabled, 0, 0) && Hw->Ih.Va != NULL; pass++) {
        wptr = LvpIhWptr(*Hw->IhWptr, LVP_IH_RING_BYTES, &Hw->IhRptr, &overflow);
        if (overflow) {
            // cik_ih_get_wptr: clear the flag, and take the clear bit away again at once.
            const ULONG cntl = LvpRead(Hw, LVP_mmIH_RB_CNTL);
            LvpWrite(Hw, LVP_mmIH_RB_CNTL, cntl | LVP_IH_RB_CNTL_WPTR_OVERFLOW_CLEAR);
            LvpWrite(Hw, LVP_mmIH_RB_CNTL, cntl & ~LVP_IH_RB_CNTL_WPTR_OVERFLOW_CLEAR);
            InterlockedIncrement(&Hw->IhOverflows);
        }
        while (Hw->IhRptr != wptr) {
            ULONG words[4];
            LVP_IH_ENTRY entry;
            ULONG i;
            for (i = 0; i < 4; i++) words[i] = ring[((Hw->IhRptr >> 2) + i) & (mask >> 2)];
            LvpIhDecode(words, &entry);
            InterlockedIncrement(&Hw->IhEntries);
            InterlockedExchange(&Hw->IhLastSource, (LONG)entry.Source);
            if (entry.Source == LVP_IH_SRC_CP_EOP) InterlockedIncrement(&Hw->IhEop);
            else if (entry.Source == LVP_IH_SRC_SDMA_TRAP) InterlockedIncrement(&Hw->IhSdmaTrap);
            else InterlockedIncrement(&Hw->IhOther);
            Hw->IhRptr = (Hw->IhRptr + 16) & mask;
        }
        LvpWrite(Hw, LVP_mmIH_RB_RPTR, Hw->IhRptr);    // cik_ih_set_rptr: the acknowledge, and with REARM the re-arm
    }
    KeReleaseSpinLock(&Hw->IhLock, irql);
}

void LvpIhStop(_Inout_ LVP_HW* Hw, BOOLEAN Quiet)
{
    const BOOLEAN programmed = Hw->IhProgrammed;

    InterlockedExchange(&Hw->IhEnabled, 0);         // the interrupt routine and the DPC stand down first
    if (programmed && Hw->Mmio != NULL) DisableInterrupts(Hw);
    if (Quiet) return;
    KeFlushQueuedDpcs();                            // a DPC that was already queued has finished
    if (programmed && Hw->Mmio != NULL) {
        LvpWrite(Hw, LVP_mmINTERRUPT_CNTL, Hw->SavedInterruptCntl);
        LvpWrite(Hw, LVP_mmINTERRUPT_CNTL2, Hw->SavedInterruptCntl2);
        GuardLog("liverpool: ih: stopped after %ld interrupts, %ld DPCs, %ld entries (eop %ld, sdma %ld, other %ld, last %ld)",
                 Hw->IhInterrupts, Hw->IhDpcs, Hw->IhEntries, Hw->IhEop, Hw->IhSdmaTrap, Hw->IhOther, Hw->IhLastSource);
    }
    Hw->IhProgrammed = FALSE;
    Hw->IhWptr = NULL;
    LvpGartUnmap(Hw, &Hw->Ih);
    LvpMemFree(&Hw->Ih);
}
