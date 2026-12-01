// SPDX-License-Identifier: MIT
// Liverpool (PS4) chip layer of the ps4gpu port. Derived in part from the MIT-licensed Linux amdgpu driver
// (Copyright Advanced Micro Devices, Inc.); usable outside the PolyForm-NC tree it is compiled into.
// PlayStation 4 "Liverpool", stage 2: the user-mode driver's caps blob (DXGKQAITYPE_UMDRIVERPRIVATE).
//
// The layout is upstream's contract, driver/contract/bc250_umd_private.h version 3, unchanged. What RADV needs from
// it on GCN2 is in windows/ps4gpu/umd/CAPS.md of the PS4 repository; this file fills it:
//   - from the chip as level 4 programmed and read it (liverpool_constants.c): GB_ADDR_CONFIG, MC_ARB_RAMCFG, the
//     tile and macro-tile tables, the CU mask of each shader engine, the render backend mask;
//   - from the PCI configuration: device id and revision;
//   - from the microcode headers (liverpool_ucode.c): ME, PFP, CE and MEC versions;
//   - constants of this chip otherwise (gfx_v7_0.c gpu_early_init CHIP_LIVERPOOL, cik.c external_rev_id).
// The memory heaps are set by wddm.c afterwards (VramPatchCaps), as for every device.
#include "bc250kmd.h"
#include "liverpool_hw.h"
#include "../contract/bc250_umd_private.h"
#include "umd_caps.h"

C_ASSERT(sizeof(struct bc250_umd_private) == UMD_CAPS_BYTES);
C_ASSERT(FIELD_OFFSET(struct bc250_umd_private, memory.vram.total_heap_size) == UMD_CAPS_VRAM_TOTAL_OFFSET);
C_ASSERT(FIELD_OFFSET(struct bc250_umd_private, submittable_node_mask) == UMD_CAPS_SUBMITTABLE_NODE_MASK_OFFSET);

#define LVP_CAPS_VA_MAX         (1ull << LVP_VM_VA_BITS)    // the GpuMmu caps (wddm.c): 64 GiB
#define LVP_CAPS_GFX_IBS        192u                // Mesa's GFX7 default; the ring takes more

static ULONG Popcount(ULONG v)
{
    ULONG n = 0;
    for (; v != 0; v &= v - 1) n++;
    return n;
}

NTSTATUS LiverpoolUmdCaps(_In_ BC250_DEVICE* Device, _Out_writes_bytes_(Bytes) PVOID Out, ULONG Bytes)
{
    LVP_HW* hw = (LVP_HW*)Device->LiverpoolHw;
    struct bc250_umd_private* c = (struct bc250_umd_private*)Out;
    struct drm_amdgpu_info_device* d;
    ULONG config[2] = { 0, 0 }, se, i, cus = 0, rev;

    if (Bytes < sizeof(*c)) return STATUS_BUFFER_TOO_SMALL;
    if (hw == NULL || !hw->Gb.Valid) return STATUS_DEVICE_NOT_READY;
    // Dword 0 (vendor, device) and dword 2 (revision in its low byte) of the configuration space.
    if (Device->Dxgk.DxgkCbReadDeviceSpace != NULL) {
        ULONG got = 0;
        (void)Device->Dxgk.DxgkCbReadDeviceSpace(Device->Dxgk.DeviceHandle, DXGK_WHICHSPACE_CONFIG, &config[0], 0, 4, &got);
        (void)Device->Dxgk.DxgkCbReadDeviceSpace(Device->Dxgk.DeviceHandle, DXGK_WHICHSPACE_CONFIG, &config[1], 8, 4, &got);
    }
    if ((config[0] & 0xFFFFu) != 0x1002u) config[0] = LIVERPOOL_PCI_ID;
    rev = config[1] & 0xFFu;

    RtlZeroMemory(Out, Bytes);
    c->magic = BC250_UMD_PRIVATE_MAGIC;
    c->version = BC250_UMD_PRIVATE_VERSION;
    c->size = sizeof(*c);
    c->flags = BC250_UMD_F_APU | BC250_UMD_F_ALL_VRAM_VISIBLE | BC250_UMD_F_GOLDEN_GB_ADDR;

    d = &c->device;
    d->device_id = config[0] >> 16;
    d->chip_rev = rev;
    d->external_rev = rev + 0x61;               // cik.c, CHIP_LIVERPOOL
    d->pci_rev = rev;
    d->family = AMDGPU_FAMILY_KV;
    d->num_shader_engines = LVP_MAX_SHADER_ENGINES;
    d->num_shader_arrays_per_engine = LVP_MAX_SH_PER_SE;
    d->gpu_counter_freq = 100000;               // kHz: the RLC GPU clock counter (measured 99.7 MHz)
    d->max_engine_clock = 800000;               // kHz: not measurable here (SMC untouched); the published clock
    d->max_memory_clock = 1375000;              // kHz: GDDR5 at 5.5 Gbps
    for (se = 0; se < LVP_MAX_SHADER_ENGINES; se++) {
        d->cu_bitmap[se][0] = hw->Gb.CuMask[se];
        d->cu_ao_bitmap[se][0] = hw->Gb.CuMask[se];
        cus += Popcount(hw->Gb.CuMask[se]);
    }
    d->cu_active_number = cus;
    d->cu_ao_mask = hw->Gb.CuMask[0] | (hw->Gb.CuMask[1] << 16);
    d->enabled_rb_pipes_mask = hw->Gb.RbMask;
    d->num_rb_pipes = 2 * LVP_MAX_SHADER_ENGINES;
    d->num_hw_gfx_contexts = LVP_MAX_HW_CONTEXTS;
    d->ids_flags = AMDGPU_IDS_FLAGS_FUSION;
    d->virtual_address_offset = 0x200000000ull;
    d->virtual_address_max = LVP_CAPS_VA_MAX;
    d->virtual_address_alignment = 4096;
    d->pte_fragment_size = 65536;
    d->gart_page_size = 4096;
    d->ce_ram_size = 32768;
    d->vram_type = AMDGPU_VRAM_TYPE_GDDR5;
    d->vram_bit_width = 256;
    d->num_shader_visible_vgprs = 256;
    d->num_cu_per_sh = Popcount(hw->Gb.CuMask[0]) > Popcount(hw->Gb.CuMask[1]) ? Popcount(hw->Gb.CuMask[0])
                                                                               : Popcount(hw->Gb.CuMask[1]);
    d->num_tcc_blocks = 4;
    d->gs_vgt_table_depth = 32;
    d->gs_prim_buffer_depth = 1792;
    d->max_gs_waves_per_vgt = 32;

    // GFX 7.1 (gfx_v7_1_ip_block), compute 7.1 without a ring until node 2 runs MEC queues, SDMA 2.0.
    c->hw_ip[AMDGPU_HW_IP_GFX].hw_ip_version_major = 7;
    c->hw_ip[AMDGPU_HW_IP_GFX].hw_ip_version_minor = 1;
    c->hw_ip[AMDGPU_HW_IP_GFX].ib_start_alignment = 32;
    c->hw_ip[AMDGPU_HW_IP_GFX].ib_size_alignment = 32;
    c->hw_ip[AMDGPU_HW_IP_GFX].available_rings = 1;
    c->hw_ip[AMDGPU_HW_IP_COMPUTE].hw_ip_version_major = 7;
    c->hw_ip[AMDGPU_HW_IP_COMPUTE].hw_ip_version_minor = 1;
    c->hw_ip[AMDGPU_HW_IP_COMPUTE].ib_start_alignment = 32;
    c->hw_ip[AMDGPU_HW_IP_COMPUTE].ib_size_alignment = 32;
    c->hw_ip[AMDGPU_HW_IP_DMA].hw_ip_version_major = 2;
    c->hw_ip[AMDGPU_HW_IP_DMA].ib_start_alignment = 256;
    c->hw_ip[AMDGPU_HW_IP_DMA].ib_size_alignment = 4;
    c->hw_ip[AMDGPU_HW_IP_DMA].available_rings = 1;
    c->hw_ip_mask = (1u << AMDGPU_HW_IP_GFX) | (1u << AMDGPU_HW_IP_COMPUTE) | (1u << AMDGPU_HW_IP_DMA);
    c->hw_ip_instances[AMDGPU_HW_IP_GFX] = 1;
    c->hw_ip_instances[AMDGPU_HW_IP_COMPUTE] = 1;
    c->hw_ip_instances[AMDGPU_HW_IP_DMA] = 1;

    c->tiling.gb_addr_config = hw->Gb.CapsAddrConfig;      // see liverpool_constants.c
    c->tiling.mc_arb_ramcfg = hw->Gb.McArbRamcfg;
    for (i = 0; i < 32; i++) c->tiling.gb_tile_mode[i] = hw->Gb.TileMode[i];
    for (i = 0; i < 16; i++) c->tiling.gb_macro_tile_mode[i] = hw->Gb.MacroTileMode[i];

    c->firmware.me_version = hw->Fw[LVP_FW_ME].Info.Version;
    c->firmware.pfp_version = hw->Fw[LVP_FW_PFP].Info.Version;
    c->firmware.ce_version = hw->Fw[LVP_FW_CE].Info.Version;
    c->firmware.mec_version = hw->Fw[LVP_FW_MEC].Info.Version;

    c->kernel.drm_major = 3;
    c->kernel.drm_minor = 57;
    c->kernel.address32_hi = 1;
    c->max_submitted_ibs[AMDGPU_HW_IP_GFX] = LVP_CAPS_GFX_IBS;
    c->submittable_node_mask = 0x1;
    return STATUS_SUCCESS;
}
