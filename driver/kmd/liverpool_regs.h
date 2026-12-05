// SPDX-License-Identifier: MIT
// Liverpool (PS4) chip layer of the ps4gpu port. Derived in part from the MIT-licensed Linux amdgpu driver
// (Copyright Advanced Micro Devices, Inc.); usable outside the PolyForm-NC tree it is compiled into.
// PlayStation 4 "Liverpool": the registers and packet encodings that the stage 1 engine bring-up uses, and nothing
// else. Every value is a dword index into BAR5 (byte offset = index * 4), under the name the Linux amdgpu register
// headers give it:
//   gmc/gmc_7_1_d.h, gmc/gmc_7_1_sh_mask.h   memory controller, VM contexts
//   gca/gfx_7_2_d.h, gca/gfx_7_2_sh_mask.h   GRBM, CP, RLC
//   oss/oss_2_0_d.h, oss/oss_2_0_sh_mask.h   SRBM, IH, SDMA
//   bif/bif_4_1_d.h, bif/bif_4_1_sh_mask.h   INTERRUPT_CNTL, CONFIG_MEMSIZE
//   amdgpu/cikd.h                            PM4 and SDMA packet layout
// Those headers are under the MIT license (Copyright Advanced Micro Devices, Inc.). This file takes numbers from
// them and no text; the names are AMD's so that a reader can find each one in the reference.
//
// No display register is named here: no DCE, CRTC, GRPH, DIG, UNIPHY, PLL, AUX, DMIF or VGA register. The write
// accessor refuses the ranges those live in as well (liverpool_pure.h, LvpWriteAllowed).
#pragma once

// ---- memory controller and VM (gmc_7_1) ------------------------------------------------------------------------
#define LVP_mmVM_L2_CNTL                                0x0500
#define LVP_mmVM_L2_CNTL2                               0x0501
#define LVP_mmVM_L2_CNTL3                               0x0502
#define LVP_mmVM_CONTEXT0_CNTL                          0x0504
#define LVP_mmVM_CONTEXT1_CNTL                          0x0505
#define LVP_mmVM_CONTEXT0_CNTL2                         0x050C
#define LVP_mmVM_CONTEXT1_CNTL2                         0x050D
#define LVP_mmVM_CONTEXT8_PAGE_TABLE_BASE_ADDR          0x050E
#define LVP_mmVM_INVALIDATE_REQUEST                     0x051E
#define LVP_mmVM_INVALIDATE_RESPONSE                    0x051F
#define LVP_mmVM_CONTEXTS_DISABLE                       0x0535
#define LVP_mmVM_CONTEXT0_PROTECTION_FAULT_STATUS       0x0536
#define LVP_mmVM_CONTEXT1_PROTECTION_FAULT_STATUS       0x0537
#define LVP_mmVM_CONTEXT1_PROTECTION_FAULT_MCCLIENT     0x0539
#define LVP_mmVM_CONTEXT0_PROTECTION_FAULT_ADDR         0x053E
#define LVP_mmVM_CONTEXT1_PROTECTION_FAULT_ADDR         0x053F
#define LVP_mmVM_CONTEXT0_PROTECTION_FAULT_DEFAULT_ADDR 0x0546
#define LVP_mmVM_CONTEXT1_PROTECTION_FAULT_DEFAULT_ADDR 0x0547
#define LVP_mmVM_CONTEXT0_PAGE_TABLE_BASE_ADDR          0x054F
#define LVP_mmVM_CONTEXT0_PAGE_TABLE_START_ADDR         0x0557
#define LVP_mmVM_CONTEXT1_PAGE_TABLE_START_ADDR         0x0558
#define LVP_mmVM_CONTEXT0_PAGE_TABLE_END_ADDR           0x055F
#define LVP_mmVM_CONTEXT1_PAGE_TABLE_END_ADDR           0x0560
#define LVP_mmVM_UNNAMED_575                            0x0575      // gmc_v7_0_gart_enable writes 0 to 0x575..0x577
#define LVP_mmMC_VM_FB_LOCATION                         0x0809
#define LVP_mmMC_VM_AGP_TOP                             0x080A
#define LVP_mmMC_VM_AGP_BOT                             0x080B
#define LVP_mmMC_VM_AGP_BASE                            0x080C
#define LVP_mmMC_VM_SYSTEM_APERTURE_LOW_ADDR            0x080D
#define LVP_mmMC_VM_SYSTEM_APERTURE_HIGH_ADDR           0x080E
#define LVP_mmMC_VM_SYSTEM_APERTURE_DEFAULT_ADDR        0x080F
#define LVP_mmMC_VM_MX_L1_TLB_CNTL                      0x0819
#define LVP_mmMC_VM_FB_OFFSET                           0x081A
#define LVP_mmGMCON_DEBUG                               0x0D5F

#define LVP_L1_TLB_ENABLE                               0x00000001u
#define LVP_L1_TLB_FRAGMENT_PROCESSING                  0x00000002u
#define LVP_L1_TLB_SYSTEM_ACCESS_MODE_MASK              0x00000018u
#define LVP_L1_TLB_SYSTEM_ACCESS_MODE_SHIFT             3
#define LVP_L1_TLB_SYSTEM_APERTURE_UNMAPPED_ACCESS      0x00000020u
#define LVP_L1_TLB_ADVANCED_DRIVER_MODEL                0x00000040u
#define LVP_L2_ENABLE_CACHE                             0x00000001u
#define LVP_L2_FRAGMENT_PROCESSING                      0x00000002u
#define LVP_L2_PTE_CACHE_LRU_UPDATE_BY_WRITE            0x00000200u
#define LVP_L2_PDE0_CACHE_LRU_UPDATE_BY_WRITE           0x00000400u
#define LVP_L2_DEFAULT_PAGE_OUT_TO_SYSTEM_MEMORY        0x00000800u
#define LVP_L2_EFFECTIVE_QUEUE_SIZE_MASK                0x00038000u
#define LVP_L2_EFFECTIVE_QUEUE_SIZE_SHIFT               15
#define LVP_L2_CONTEXT1_IDENTITY_ACCESS_MODE_MASK       0x00180000u
#define LVP_L2_CONTEXT1_IDENTITY_ACCESS_MODE_SHIFT      19
#define LVP_L2_CNTL2_INVALIDATE_ALL_L1_TLBS             0x00000001u
#define LVP_L2_CNTL2_INVALIDATE_L2_CACHE                0x00000002u
#define LVP_L2_CNTL3_BANK_SELECT_MASK                   0x0000003Fu
#define LVP_L2_CNTL3_BIGK_FRAGMENT_SIZE_MASK            0x000F8000u
#define LVP_L2_CNTL3_BIGK_FRAGMENT_SIZE_SHIFT           15
#define LVP_L2_CNTL3_BIGK_ASSOCIATIVITY                 0x00100000u
#define LVP_VM_CONTEXT_ENABLE                           0x00000001u
#define LVP_VM_CONTEXT_PAGE_TABLE_DEPTH_MASK            0x00000006u
#define LVP_VM_CONTEXT_RANGE_FAULT_ENABLE_DEFAULT       0x00000010u
#define LVP_VM_CONTEXT_PAGE_TABLE_DEPTH_SHIFT           1
#define LVP_VM_CONTEXT_PAGE_TABLE_BLOCK_SIZE_MASK       0x0F000000u
// gmc_v7_0_set_fault_enable_default(true): range, dummy page, PDE0, valid, read and write faults go to the default page
#define LVP_VM_CONTEXT1_FAULT_ENABLE_DEFAULTS           0x00092490u

// ---- SRBM, IH, SDMA (oss_2_0) and BIF (bif_4_1) ---------------------------------------------------------------
#define LVP_mmSRBM_GFX_CNTL                             0x0391
#define LVP_mmSRBM_STATUS2                              0x0393
#define LVP_mmSRBM_STATUS                               0x0394
#define LVP_mmSRBM_SOFT_RESET                           0x0398
#define LVP_mmIH_RB_CNTL                                0x0F80
#define LVP_mmIH_RB_BASE                                0x0F81
#define LVP_mmIH_RB_RPTR                                0x0F82
#define LVP_mmIH_RB_WPTR                                0x0F83
#define LVP_mmIH_RB_WPTR_ADDR_HI                        0x0F84
#define LVP_mmIH_RB_WPTR_ADDR_LO                        0x0F85
#define LVP_mmIH_CNTL                                   0x0F86
#define LVP_mmCONFIG_MEMSIZE                            0x150A
#define LVP_mmINTERRUPT_CNTL                            0x151A
#define LVP_mmINTERRUPT_CNTL2                           0x151B

#define LVP_SRBM_STATUS_MC_BUSY_MASK                    0x00001B00u     // VMC, MCB, MCC, MCD
#define LVP_SRBM_GFX_CNTL_VMID_SHIFT                    4
#define LVP_SRBM_SOFT_RESET_DC                          0x00000020u     // the display controller: never set
#define LVP_SRBM_STATUS_DIRTY_MASK                      0x00001F00u     // the above and MCB non-display; IH busy (bit 17) is set on every start, the firmware leaves display interrupts pending
#define LVP_SRBM_SOFT_RESET_IH                          0x00000400u
#define LVP_SRBM_SOFT_RESET_VMC                         0x00020000u
#define LVP_SRBM_SOFT_RESET_SDMA1                       0x00000040u
#define LVP_SRBM_SOFT_RESET_GRBM                        0x00000100u
#define LVP_SRBM_SOFT_RESET_SEM                         0x00008000u
#define LVP_SRBM_SOFT_RESET_SDMA                        0x00100000u
#define LVP_IH_RB_CNTL_ENABLE                           0x00000001u
#define LVP_IH_RB_CNTL_WPTR_WRITEBACK_ENABLE            0x00000100u
#define LVP_IH_RB_CNTL_WPTR_OVERFLOW_ENABLE             0x00010000u
#define LVP_IH_RB_CNTL_WPTR_OVERFLOW_CLEAR              0x80000000u
#define LVP_IH_RB_WPTR_OVERFLOW                         0x00000001u
#define LVP_IH_CNTL_ENABLE_INTR                         0x00000001u
#define LVP_IH_CNTL_RPTR_REARM                          0x00000010u
#define LVP_IH_CNTL_MC_WRREQ_CREDIT_SHIFT               15
#define LVP_IH_CNTL_MC_WR_CLEAN_CNT_SHIFT               20
#define LVP_INTERRUPT_CNTL_IH_DUMMY_RD_OVERRIDE         0x00000001u
#define LVP_INTERRUPT_CNTL_IH_REQ_NONSNOOP_EN           0x00000008u

#define LVP_SDMA1_REGISTER_OFFSET                       0x0200
#define LVP_mmSDMA0_UCODE_ADDR                          0x3400
#define LVP_mmSDMA0_UCODE_DATA                          0x3401
#define LVP_mmSDMA0_CNTL                                0x3404
#define LVP_mmSDMA0_TILING_CONFIG                       0x3406
#define LVP_mmSDMA0_SEM_INCOMPLETE_TIMER_CNTL           0x3408
#define LVP_mmSDMA0_SEM_WAIT_FAIL_TIMER_CNTL            0x3409
#define LVP_mmSDMA0_STATUS_REG                          0x340D
#define LVP_mmSDMA0_F32_CNTL                            0x3412
#define LVP_mmSDMA0_PHASE0_QUANTUM                      0x3414
#define LVP_mmSDMA0_PHASE1_QUANTUM                      0x3415
#define LVP_mmSDMA0_GFX_RB_CNTL                         0x3480
#define LVP_mmSDMA0_GFX_RB_BASE                         0x3481
#define LVP_mmSDMA0_GFX_RB_BASE_HI                      0x3482
#define LVP_mmSDMA0_GFX_RB_RPTR                         0x3483
#define LVP_mmSDMA0_GFX_RB_WPTR                         0x3484
#define LVP_mmSDMA0_GFX_RB_RPTR_ADDR_HI                 0x3488
#define LVP_mmSDMA0_GFX_RB_RPTR_ADDR_LO                 0x3489
#define LVP_mmSDMA0_GFX_IB_CNTL                         0x348A
#define LVP_mmSDMA0_GFX_IB_RPTR                         0x348B
#define LVP_mmSDMA0_GFX_IB_OFFSET                       0x348C
#define LVP_mmSDMA0_GFX_VIRTUAL_ADDR                    0x34A7
#define LVP_mmSDMA0_GFX_APE1_CNTL                       0x34A8

#define LVP_SDMA_CNTL_AUTO_CTXSW_ENABLE                 0x00040000u
#define LVP_SDMA_F32_CNTL_HALT                          0x00000001u
#define LVP_SDMA_RB_CNTL_RB_ENABLE                      0x00000001u
#define LVP_SDMA_RB_CNTL_RPTR_WRITEBACK_ENABLE          0x00001000u
#define LVP_SDMA_IB_CNTL_IB_ENABLE                      0x00000001u
#define LVP_SDMA_PHASE_QUANTUM                          (32u << 8)      // amdgpu_sdma_phase_quantum 32, unit 0
#define LVP_SDMA_TILING_CONFIG                          (0x12011003u & 0x70u)   // HAWAII_GB_ADDR_CONFIG_GOLDEN & 0x70

// ---- GRBM, CP, RLC (gfx_7_2) -----------------------------------------------------------------------------------
#define LVP_mmGRBM_CNTL                                 0x2000
#define LVP_mmGRBM_STATUS2                              0x2002
#define LVP_mmGRBM_STATUS                               0x2004
#define LVP_mmGRBM_SOFT_RESET                           0x2008
#define LVP_mmCP_MEC_CNTL                               0x208D
#define LVP_mmCP_STAT                                   0x21A0
#define LVP_mmCP_ME_CNTL                                0x21B6
#define LVP_mmCP_RB0_RPTR                               0x21C0
#define LVP_mmCP_RB_WPTR_DELAY                          0x21C1
#define LVP_mmCP_RB0_BASE                               0x3040
#define LVP_mmCP_RB0_CNTL                               0x3041
#define LVP_mmCP_RB0_RPTR_ADDR                          0x3043
#define LVP_mmCP_RB0_RPTR_ADDR_HI                       0x3044
#define LVP_mmCP_RB0_WPTR                               0x3045
#define LVP_mmCP_DEVICE_ID                              0x304B
#define LVP_mmCP_ENDIAN_SWAP                            0x3050
#define LVP_mmCP_RB_VMID                                0x3051
#define LVP_mmCP_PFP_UCODE_ADDR                         0x3054
#define LVP_mmCP_PFP_UCODE_DATA                         0x3055
#define LVP_mmCP_ME_RAM_WADDR                           0x3057
#define LVP_mmCP_ME_RAM_DATA                            0x3058
#define LVP_mmCP_CE_UCODE_ADDR                          0x305A
#define LVP_mmCP_CE_UCODE_DATA                          0x305B
#define LVP_mmCP_INT_CNTL_RING0                         0x306A
#define LVP_mmCP_MAX_CONTEXT                            0x30AE
#define LVP_mmCP_RB0_BASE_HI                            0x30B1
#define LVP_mmRLC_CNTL                                  0x30C0
#define LVP_mmRLC_MC_CNTL                               0x30C3
#define LVP_mmRLC_LB_CNTR_MAX                           0x30D2
#define LVP_mmRLC_LB_CNTL                               0x30D9
#define LVP_mmRLC_LB_CNTR_INIT                          0x30DB
#define LVP_mmRLC_GPM_UCODE_ADDR                        0x30E2
#define LVP_mmRLC_GPM_UCODE_DATA                        0x30E3
#define LVP_mmRLC_GPU_CLOCK_COUNT_LSB                   0x30E4
#define LVP_mmRLC_GPU_CLOCK_COUNT_MSB                   0x30E5
#define LVP_mmRLC_CAPTURE_GPU_CLOCK_COUNT               0x30E6
#define LVP_mmRLC_UCODE_CNTL                            0x30E7
#define LVP_mmRLC_GPM_STAT                              0x3100
#define LVP_mmRLC_CGCG_CGLS_CTRL                        0x3109
#define LVP_mmRLC_LB_INIT_CU_MASK                       0x310F
#define LVP_mmRLC_LB_PARAMS                             0x3111
#define LVP_mmRLC_SERDES_CU_MASTER_BUSY                 0x3121
#define LVP_mmRLC_SERDES_NONCU_MASTER_BUSY              0x3122
#define LVP_mmPA_SC_RASTER_CONFIG                       0xA0D4      // context register: a packet operand, never a write
#define LVP_mmSCRATCH_REG0                              0xC040
#define LVP_mmSCRATCH_UMSK                              0xC050
#define LVP_mmSCRATCH_ADDR                              0xC051
#define LVP_mmCP_SEM_WAIT_TIMER                         0xC06F
#define LVP_mmCP_SEM_INCOMPLETE_TIMER_CNTL              0xC072
#define LVP_mmGRBM_GFX_INDEX                            0xC200

#define LVP_GRBM_CNTL_READ_TIMEOUT_SHIFT                0
#define LVP_GRBM_SOFT_RESET_CP                          0x00000001u
#define LVP_GRBM_SOFT_RESET_RLC                         0x00000004u
#define LVP_GRBM_SOFT_RESET_GFX                         0x00010000u
#define LVP_GRBM_SOFT_RESET_CPF                         0x00020000u
#define LVP_GRBM_SOFT_RESET_CPC                         0x00040000u
#define LVP_GRBM_SOFT_RESET_CPG                         0x00080000u
#define LVP_GMCON_DEBUG_GFX_STALL                       0x00000001u
#define LVP_GMCON_DEBUG_GFX_CLEAR                       0x00000002u
#define LVP_GRBM_GFX_INDEX_SH_INDEX_SHIFT               8
#define LVP_GRBM_GFX_INDEX_SE_INDEX_SHIFT               16
#define LVP_GRBM_GFX_INDEX_SH_BROADCAST_WRITES          0x20000000u
#define LVP_GRBM_GFX_INDEX_INSTANCE_BROADCAST_WRITES    0x40000000u
#define LVP_GRBM_GFX_INDEX_SE_BROADCAST_WRITES          0x80000000u
#define LVP_CP_ME_CNTL_CE_HALT                          0x01000000u
#define LVP_CP_ME_CNTL_PFP_HALT                         0x04000000u
#define LVP_CP_ME_CNTL_ME_HALT                          0x10000000u
#define LVP_CP_MEC_CNTL_ME2_HALT                        0x10000000u
#define LVP_CP_MEC_CNTL_ME1_HALT                        0x40000000u
#define LVP_CP_RB0_CNTL_RB_RPTR_WR_ENA                  0x80000000u
#define LVP_CP_INT_CNTL_CNTX_BUSY_INT_ENABLE            0x00080000u
#define LVP_CP_INT_CNTL_CNTX_EMPTY_INT_ENABLE           0x00100000u
#define LVP_CP_INT_CNTL_TIME_STAMP_INT_ENABLE           0x04000000u
#define LVP_RLC_CNTL_ENABLE_F32                         0x00000001u
#define LVP_RLC_LB_CNTL_LOAD_BALANCE_ENABLE             0x00000001u
#define LVP_RLC_GPM_STAT_RLC_BUSY                       0x00000001u
#define LVP_RLC_SERDES_NONCU_BUSY_MASK                  0x0007FFFFu     // SE, GC, TC0, TC1 master busy

// ---- the chip (gfx_v7_0.c gfx_v7_0_gpu_early_init, CHIP_LIVERPOOL) ---------------------------------------------
#define LVP_MAX_SHADER_ENGINES                          2
#define LVP_MAX_SH_PER_SE                               1
#define LVP_MAX_HW_CONTEXTS                             8
#define LVP_MAX_CU_PER_SH                               10      // fuse mask width; 9 are expected active
#define LVP_TILE_MODES                                  32
#define LVP_MACROTILE_MODES                             16
#define LVP_RASTER_CONFIG                               0x2A00161Au     // gfx_v7_0_get_csb_buffer, CHIP_LIVERPOOL
#define LVP_RASTER_CONFIG_1                             0x00000000u

// ---- interrupt sources (cik_ih.c ring entries; gfx_v7_0.c and cik_sdma.c source ids) -----------------------------
#define LVP_IH_SRC_CP_EOP                               181
#define LVP_IH_SRC_SDMA_TRAP                            224
#define LVP_IH_SRC_D1_V_UPDATE                          7       // ivsrcid: VISLANDS30_IV_SRCID_D1_V_UPDATE_INT (read only here)

// ---- PM4 (cikd.h) ----------------------------------------------------------------------------------------------
#define LVP_PACKET3_NOP                                 0x10
#define LVP_PACKET3_SET_BASE                            0x11
#define LVP_PACKET3_CLEAR_STATE                         0x12
#define LVP_PACKET3_CONTEXT_CONTROL                     0x28
#define LVP_PACKET3_WRITE_DATA                          0x37
#define LVP_PACKET3_WAIT_REG_MEM                        0x3C
#define LVP_PACKET3_INDIRECT_BUFFER                     0x3F
#define LVP_PACKET3_PFP_SYNC_ME                         0x42
#define LVP_PACKET3_EVENT_WRITE_EOP                     0x47
#define LVP_PACKET3_PREAMBLE_CNTL                       0x4A
#define LVP_PACKET3_SET_CONTEXT_REG                     0x69
#define LVP_PACKET3_SET_UCONFIG_REG                     0x79
#define LVP_PACKET3_SET_CONTEXT_REG_START               0xA000
#define LVP_PACKET3_SET_UCONFIG_REG_START               0xC000
#define LVP_PACKET3_CE_PARTITION_BASE                   3
#define LVP_PACKET3_PREAMBLE_BEGIN_CLEAR_STATE          (2u << 28)
#define LVP_PACKET3_PREAMBLE_END_CLEAR_STATE            (3u << 28)
#define LVP_EVENT_CACHE_FLUSH_AND_INV_TS                0x14
#define LVP_EOP_TCL1_ACTION_EN                          (1u << 16)
#define LVP_EOP_TC_ACTION_EN                            (1u << 17)

// ---- SDMA packets (cikd.h) -------------------------------------------------------------------------------------
#define LVP_SDMA_OPCODE_NOP                             0
#define LVP_SDMA_OPCODE_COPY                            1
#define LVP_SDMA_OPCODE_WRITE                           2
#define LVP_SDMA_OPCODE_INDIRECT_BUFFER                 4
#define LVP_SDMA_OPCODE_FENCE                           5
#define LVP_SDMA_OPCODE_TRAP                            6
#define LVP_SDMA_OPCODE_POLL_REG_MEM                    8
#define LVP_SDMA_OPCODE_CONSTANT_FILL                   11
#define LVP_SDMA_OPCODE_GENERATE_PTE_PDE                12
#define LVP_SDMA_COPY_MAX_BYTES                         0x1FFFFFu       // cik_sdma_buffer_funcs: copy and fill
