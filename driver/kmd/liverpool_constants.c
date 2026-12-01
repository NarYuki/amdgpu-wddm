// PlayStation 4 "Liverpool", stage 1, level 4: the 3D engine's constants (gfx_v7_0_constants_init).
//
// Follows gfx_v7_0.c of the PS4 Linux tree (MIT license, Copyright Advanced Micro Devices, Inc.):
// gfx_v7_0_gpu_early_init (CHIP_LIVERPOOL: 2 SE, 1 SH per SE, 2 RB per SE, 8 tile pipes, the Hawaii golden
// GB_ADDR_CONFIG), gfx_v7_0_constants_init, gfx_v7_0_tiling_mode_table_init (the CHIP_LIVERPOOL table),
// gfx_v7_0_setup_rb / gfx_v7_0_raster_config (CHIP_LIVERPOOL), gfx_v7_0_init_compute_vmid, gfx_v7_0_init_gds_vmid
// and gfx_v7_0_liverpool_constants_init (the VGT CAM). Register offsets are those of gca/gfx_7_0_d.h,
// gmc/gmc_7_0_d.h and oss/oss_2_0_d.h; field values were computed from the kernel's own macros and enums.
//
// Left out, and why:
//   - DMIF_ADDR_CALC: a display register (LvpWriteAllowed refuses it anyway). The display engine keeps the
//     firmware's scan-out, which is linear and does not use the tiling configuration.
//   - HDP_ADDR_CONFIG: the host data path's tiling, used only by CPU accesses through BAR0. Nothing of this driver
//     accesses VRAM through BAR0 (the CPU reaches VRAM at its system physical address), so it is read and logged,
//     not written: the firmware's value stays.
//   - The harvested raster configuration (gfx_v7_0_write_harvested_raster_configs). When a render backend is
//     fused off the raster configuration is not written at all and the log says so; Mesa then derives it from the
//     RB mask the caps blob reports.
// The values programmed and the masks read are kept in LVP_HW for the caps blob of the full table.
#include "bc250kmd.h"
#include "liverpool_hw.h"

#define LVP_mmGB_ADDR_CONFIG                0x263Eu
#define LVP_mmGB_TILE_MODE0                 0x2644u
#define LVP_mmGB_MACROTILE_MODE0            0x2664u
#define LVP_mmMC_ARB_RAMCFG                 0x09D8u
#define LVP_mmHDP_ADDR_CONFIG               0x0BD2u
#define LVP_mmCC_RB_BACKEND_DISABLE         0x263Du
#define LVP_mmGC_USER_RB_BACKEND_DISABLE    0x26DFu
#define LVP_mmCC_GC_SHADER_ARRAY_CONFIG     0x226Fu
#define LVP_mmGC_USER_SHADER_ARRAY_CONFIG   0x2270u
#define LVP_mmPA_SC_RASTER_CONFIG           0xA0D4u
#define LVP_mmPA_SC_RASTER_CONFIG_1         0xA0D5u
#define LVP_mmCP_MEQ_THRESHOLDS             0x21D9u
#define LVP_mmSH_STATIC_MEM_CONFIG          0x2581u
#define LVP_mmSH_MEM_BASES                  0x230Au
#define LVP_mmSH_MEM_APE1_BASE              0x230Bu
#define LVP_mmSH_MEM_APE1_LIMIT             0x230Cu
#define LVP_mmSH_MEM_CONFIG                 0x230Du
#define LVP_mmSX_DEBUG_1                    0x2418u
#define LVP_mmTA_CNTL_AUX                   0x2542u
#define LVP_mmSPI_CONFIG_CNTL               0x2440u
#define LVP_mmSPI_CONFIG_CNTL_1             0x244Fu
#define LVP_mmSQ_CONFIG                     0x2300u
#define LVP_mmDB_DEBUG                      0x260Cu
#define LVP_mmDB_DEBUG2                     0x260Du
#define LVP_mmDB_DEBUG3                     0x260Eu
#define LVP_mmCB_HW_CONTROL                 0x2684u
#define LVP_mmPA_SC_FIFO_SIZE               0x22F3u
#define LVP_mmVGT_NUM_INSTANCES             0xC24Du
#define LVP_mmCP_PERFMON_CNTL               0xD808u
#define LVP_mmPA_SC_FORCE_EOV_MAX_CNTS      0x22C9u
#define LVP_mmVGT_CACHE_INVALIDATION        0x2231u
#define LVP_mmVGT_GS_VERTEX_REUSE           0x2235u
#define LVP_mmPA_SC_LINE_STIPPLE_STATE      0xC281u
#define LVP_mmPA_CL_ENHANCE                 0x2285u
#define LVP_mmPA_SC_ENHANCE                 0x22FCu
#define LVP_mmSPI_ARB_PRIORITY              0x31C0u
#define LVP_mmGRBM_CAM_INDEX                0x3000u
#define LVP_mmGRBM_CAM_DATA                 0x3001u
#define LVP_mmGDS_VMID0_BASE                0x3300u     // BASE and SIZE interleaved per VMID
#define LVP_mmGDS_GWS_VMID0                 0x3320u
#define LVP_mmGDS_OA_VMID0                  0x3330u

// HAWAII_GB_ADDR_CONFIG_GOLDEN with ROW_SIZE (bits 29:28) = 1, 2 KiB: NUM_PIPES 8, PIPE_INTERLEAVE 256 B, 2 SE.
// The ROW_SIZE of 2 KiB is the one the firmware's HDP_ADDR_CONFIG of this chip has (LIVERPOOL_HDP_ADDR_CONFIG
// 0x12010001 in the Linux tree); the log shows the live HDP value next to it.
#define LVP_GB_ADDR_CONFIG                  0x12011003u
#define LVP_GB_ADDR_CONFIG_ROW_SIZE_SHIFT   28
#define LVP_SH_MEM_CONFIG_GFX               0x0000019Cu     // UNALIGNED, DEFAULT_MTYPE NC, APE1_MTYPE UC
#define LVP_SH_MEM_BASES_GFX                0x00002000u     // gmc_v7 shared_aperture_start >> 48
#define LVP_SH_MEM_CONFIG_COMPUTE           0x0000003Cu     // gfx_v7_0_init_compute_vmid: UNALIGNED, NONCACHED
#define LVP_SH_MEM_BASES_COMPUTE            0x60006000u
#define LVP_FIRST_COMPUTE_VMID              8u              // amdgpu first_kfd_vmid on CIK

// gfx_v7_0_tiling_mode_table_init, CHIP_LIVERPOOL, with mem_row_size_in_kb = 2 (entries 4 and 7 depend on it).
static const ULONG LvpTileMode[LVP_TILE_MODES] = {
    0x00800310, 0x00800B10, 0x00801310, 0x00801B10, 0x00802B10, 0x00800308, 0x00801318, 0x00802B18,
    0x00000304, 0x00000308, 0x02000310, 0x02000294, 0x02000318, 0x00400308, 0x02400310, 0x024002B0,
    0x02400294, 0x02400318, 0x0240032C, 0x0100030C, 0x0100031C, 0x010002B4, 0x010002A4, 0x01000328,
    0x010002BC, 0x01000320, 0x010002B8, 0x00C00308, 0x02C00310, 0x02C00294, 0x02C00318, 0x00000000,
};
static const ULONG LvpMacroTileMode[LVP_MACROTILE_MODES] = {   // entry 7 is never written (as in Linux)
    0x000000E8, 0x000000D4, 0x000000D0, 0x000000D0, 0x00000080, 0x00000040, 0x00000000, 0x00000000,
    0x000000EC, 0x000000E8, 0x000000D4, 0x000000D0, 0x00000080, 0x00000040, 0x00000000, 0x00000000,
};
// gfx_v7_0_liverpool_init_vgt_cam: UCONFIG register, the CONFIG register it is remapped to.
static const struct { USHORT Uconfig, Config; } LvpVgtCam[] = {
    { 0xC240, 0x2232 }, { 0xC241, 0x2233 }, { 0xC24E, 0x2262 }, { 0xC24F, 0x226C }, { 0xC250, 0x226E },
};

static void SelectSe(_In_ LVP_HW* Hw, ULONG Se)        // gfx_v7_0_select_se_sh(se, 0, broadcast) or all
{
    ULONG data = LVP_GRBM_GFX_INDEX_INSTANCE_BROADCAST_WRITES;
    if (Se == 0xFFFFFFFFu) data |= LVP_GRBM_GFX_INDEX_SH_BROADCAST_WRITES | LVP_GRBM_GFX_INDEX_SE_BROADCAST_WRITES;
    else data |= Se << LVP_GRBM_GFX_INDEX_SE_INDEX_SHIFT;
    LvpWrite(Hw, LVP_mmGRBM_GFX_INDEX, data);
}

static ULONG Popcount(ULONG v)
{
    ULONG n = 0;
    for (; v != 0; v &= v - 1) n++;
    return n;
}

NTSTATUS LvpGfxConstantsInit(_Inout_ LVP_HW* Hw)
{
    ULONG i, se, tmp, bad = 0, camBad = 0, rbPipes;

    Hw->Gb.Valid = FALSE;
    Hw->Gb.LiveAddrConfig = LvpRead(Hw, LVP_mmGB_ADDR_CONFIG);
    Hw->Gb.HdpAddrConfig = LvpRead(Hw, LVP_mmHDP_ADDR_CONFIG);
    Hw->Gb.McArbRamcfg = LvpRead(Hw, LVP_mmMC_ARB_RAMCFG);
    Hw->Gb.AddrConfig = LVP_GB_ADDR_CONFIG;

    // Diagnostic (2026-12-02: 0x12011003 read back as 0x10000000 after the GFX soft reset): which fields take.
    {
        static const ULONG probe[] = { 0x00000003u, 0x00000070u, 0x00001000u, 0x00010000u, 0x02000000u, 0x12011003u };
        ULONG back[RTL_NUMBER_OF(probe)];
        for (i = 0; i < RTL_NUMBER_OF(probe); i++) {
            LvpWrite(Hw, LVP_mmGB_ADDR_CONFIG, probe[i]);
            back[i] = LvpRead(Hw, LVP_mmGB_ADDR_CONFIG);
        }
        GuardLog("liverpool: gfx: GB_ADDR_CONFIG probe: 3->0x%08X 70->0x%08X 1000->0x%08X 10000->0x%08X "
                 "2000000->0x%08X 12011003->0x%08X", back[0], back[1], back[2], back[3], back[4], back[5]);
    }
    LvpWrite(Hw, LVP_mmGB_ADDR_CONFIG, Hw->Gb.AddrConfig);
    for (i = 0; i < LVP_TILE_MODES; i++) LvpWrite(Hw, LVP_mmGB_TILE_MODE0 + i, LvpTileMode[i]);
    for (i = 0; i < LVP_MACROTILE_MODES; i++)
        if (i != 7) LvpWrite(Hw, LVP_mmGB_MACROTILE_MODE0 + i, LvpMacroTileMode[i]);

    // gfx_v7_0_setup_rb and gfx_v7_0_get_cu_info: the RBs and CUs each SE has, from the fuses and the user masks.
    Hw->Gb.RbMask = 0;
    for (se = 0; se < LVP_MAX_SHADER_ENGINES; se++) {
        SelectSe(Hw, se);
        tmp = LvpRead(Hw, LVP_mmCC_RB_BACKEND_DISABLE) | LvpRead(Hw, LVP_mmGC_USER_RB_BACKEND_DISABLE);
        Hw->Gb.RbMask |= (~(tmp >> 16) & 0x3u) << (se * 2);
        tmp = LvpRead(Hw, LVP_mmCC_GC_SHADER_ARRAY_CONFIG) | LvpRead(Hw, LVP_mmGC_USER_SHADER_ARRAY_CONFIG);
        Hw->Gb.CuMask[se] = ~(tmp >> 16) & ((1u << LVP_MAX_CU_PER_SH) - 1);
    }
    SelectSe(Hw, 0xFFFFFFFFu);
    rbPipes = Popcount(Hw->Gb.RbMask);
    if (rbPipes == 2 * LVP_MAX_SHADER_ENGINES) {
        LvpWrite(Hw, LVP_mmPA_SC_RASTER_CONFIG, LVP_RASTER_CONFIG);
        LvpWrite(Hw, LVP_mmPA_SC_RASTER_CONFIG_1, LVP_RASTER_CONFIG_1);
    } else {
        GuardLog("liverpool: gfx: note, %lu of 4 render backends (mask 0x%X): raster configuration left as it is",
                 rbPipes, Hw->Gb.RbMask);
    }

    LvpWrite(Hw, LVP_mmCP_MEQ_THRESHOLDS, 0x30u | (0x60u << 8));
    LvpWrite(Hw, LVP_mmSH_STATIC_MEM_CONFIG, 0x1Bu);   // SWIZZLE_ENABLE 1, ELEMENT_SIZE 1, INDEX_STRIDE 3
    for (i = 0; i < 16; i++) {
        LvpWrite(Hw, LVP_mmSRBM_GFX_CNTL, i << LVP_SRBM_GFX_CNTL_VMID_SHIFT);
        LvpWrite(Hw, LVP_mmSH_MEM_CONFIG, i < LVP_FIRST_COMPUTE_VMID ? LVP_SH_MEM_CONFIG_GFX : LVP_SH_MEM_CONFIG_COMPUTE);
        LvpWrite(Hw, LVP_mmSH_MEM_APE1_BASE, 1);
        LvpWrite(Hw, LVP_mmSH_MEM_APE1_LIMIT, 0);
        LvpWrite(Hw, LVP_mmSH_MEM_BASES, i == 0 ? 0 : i < LVP_FIRST_COMPUTE_VMID ? LVP_SH_MEM_BASES_GFX
                                                                                 : LVP_SH_MEM_BASES_COMPUTE);
    }
    LvpWrite(Hw, LVP_mmSRBM_GFX_CNTL, 0);
    for (i = 1; i < 16; i++) {          // gfx_v7_0_init_gds_vmid: no GDS, GWS or OA for VMIDs 1 to 15
        LvpWrite(Hw, LVP_mmGDS_VMID0_BASE + 2 * i, 0);
        LvpWrite(Hw, LVP_mmGDS_VMID0_BASE + 2 * i + 1, 0);
        LvpWrite(Hw, LVP_mmGDS_GWS_VMID0 + i, 0);
        LvpWrite(Hw, LVP_mmGDS_OA_VMID0 + i, 0);
    }

    LvpWrite(Hw, LVP_mmSX_DEBUG_1, 0x20);
    LvpWrite(Hw, LVP_mmTA_CNTL_AUX, 0x00010000);
    LvpWrite(Hw, LVP_mmSPI_CONFIG_CNTL, LvpRead(Hw, LVP_mmSPI_CONFIG_CNTL) | 0x03000000u);
    LvpWrite(Hw, LVP_mmDB_DEBUG, 0);
    LvpWrite(Hw, LVP_mmDB_DEBUG3, (LvpRead(Hw, LVP_mmDB_DEBUG3) & ~0x0002021Cu) | 0x00020200u);
    LvpWrite(Hw, LVP_mmSPI_CONFIG_CNTL_1, 4);           // VTX_DONE_DELAY
    // SC_FRONTEND_PRIM_FIFO_SIZE 0x20, SC_BACKEND_PRIM_FIFO_SIZE 0x100, SC_HIZ_TILE 0x30, SC_EARLYZ_TILE 0x130.
    LvpWrite(Hw, LVP_mmPA_SC_FIFO_SIZE, 0x20u | (0x100u << 6) | (0x30u << 15) | (0x130u << 23));
    LvpWrite(Hw, LVP_mmVGT_NUM_INSTANCES, 1);
    LvpWrite(Hw, LVP_mmCP_PERFMON_CNTL, 0);
    LvpWrite(Hw, LVP_mmVGT_CACHE_INVALIDATION, 2u | (3u << 6));     // VC_AND_TC, ES_AND_GS_AUTO
    LvpWrite(Hw, LVP_mmVGT_GS_VERTEX_REUSE, 16);
    LvpWrite(Hw, LVP_mmPA_SC_LINE_STIPPLE_STATE, 0);
    LvpWrite(Hw, LVP_mmPA_CL_ENHANCE, 1u | (3u << 1));             // CLIP_VTX_REORDER_ENA, NUM_CLIP_SEQ 3
    LvpWrite(Hw, LVP_mmPA_SC_ENHANCE, 1u);                         // ENABLE_PA_SC_OUT_OF_ORDER
    LvpWrite(Hw, LVP_mmSPI_ARB_PRIORITY, (LvpRead(Hw, LVP_mmSPI_ARB_PRIORITY) & ~0xFFFu) | 0x492u);   // TS0..3 = 2

    // gfx_v7_0_liverpool_constants_init, without its HDP_ADDR_CONFIG write (see the top of this file). Its
    // values replace those the generic sequence writes to the same four registers.
    LvpWrite(Hw, LVP_mmSQ_CONFIG, 1);
    LvpWrite(Hw, LVP_mmDB_DEBUG2, (LvpRead(Hw, LVP_mmDB_DEBUG2) & ~0xF00FFFFFu) | 0x00004400u);
    LvpWrite(Hw, LVP_mmCB_HW_CONTROL, 0x00058208);
    LvpWrite(Hw, LVP_mmPA_SC_FORCE_EOV_MAX_CNTS, 0x00FFFFFF);
    for (i = 0; i < RTL_NUMBER_OF(LvpVgtCam); i++) {
        const ULONG data = (ULONG)LvpVgtCam[i].Uconfig | ((ULONG)LvpVgtCam[i].Config << 16);
        LvpWrite(Hw, LVP_mmGRBM_CAM_INDEX, i);
        LvpWrite(Hw, LVP_mmGRBM_CAM_DATA, data);
        LvpWrite(Hw, LVP_mmGRBM_CAM_INDEX, i);
        if (LvpRead(Hw, LVP_mmGRBM_CAM_DATA) != data) camBad++;
    }
    KeStallExecutionProcessor(50);

    // Read everything back: this is what the caps blob will report.
    Hw->Gb.AddrConfig = LvpRead(Hw, LVP_mmGB_ADDR_CONFIG);
    for (i = 0; i < LVP_TILE_MODES; i++) {
        Hw->Gb.TileMode[i] = LvpRead(Hw, LVP_mmGB_TILE_MODE0 + i);
        if (Hw->Gb.TileMode[i] != LvpTileMode[i]) bad++;
    }
    for (i = 0; i < LVP_MACROTILE_MODES; i++) {
        Hw->Gb.MacroTileMode[i] = LvpRead(Hw, LVP_mmGB_MACROTILE_MODE0 + i);
        if (i != 7 && Hw->Gb.MacroTileMode[i] != LvpMacroTileMode[i]) bad++;
    }
    Hw->Gb.RasterConfig = LvpRead(Hw, LVP_mmPA_SC_RASTER_CONFIG);
    GuardLog("liverpool: gfx: constants: GB_ADDR_CONFIG 0x%08X (was 0x%08X, HDP 0x%08X), MC_ARB_RAMCFG 0x%08X, "
             "tile 4/14 0x%08X/0x%08X, %lu table entries differ, raster 0x%08X, RB mask 0x%X, CU masks 0x%03X 0x%03X, "
             "VGT CAM %lu bad",
             Hw->Gb.AddrConfig, Hw->Gb.LiveAddrConfig, Hw->Gb.HdpAddrConfig, Hw->Gb.McArbRamcfg, Hw->Gb.TileMode[4],
             Hw->Gb.TileMode[14], bad, Hw->Gb.RasterConfig, Hw->Gb.RbMask, Hw->Gb.CuMask[0], Hw->Gb.CuMask[1], camBad);
    if (Hw->Gb.AddrConfig != LVP_GB_ADDR_CONFIG)
        GuardLog("liverpool: gfx: note, GB_ADDR_CONFIG reads 0x%08X after a write of 0x%08X", Hw->Gb.AddrConfig,
                 LVP_GB_ADDR_CONFIG);
    if (bad != 0) {
        GuardLog("liverpool: gfx: FAIL the tiling configuration does not read back");
        return STATUS_DEVICE_HARDWARE_ERROR;
    }
    Hw->Gb.Valid = TRUE;
    return STATUS_SUCCESS;
}
