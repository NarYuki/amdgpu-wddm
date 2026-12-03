// SPDX-License-Identifier: MIT
// Run-from-DriverStore names. SourceDisksFiles requires unique basenames across
// both architectures; CopyFiles must not rename a DIRID 13 file at installation.
#pragma once

#ifdef _WIN64
#define AMDGPU_CPU_UMD_FILE L"bc250d3d.dll"
// ps4: the hosted (desktop, dwm.exe) UMD is radeonsi too; Zink is not shipped.
#define AMDGPU_HOSTED_UMD_FILE L"bc250d3d_radeonsi.dll"
// ps4: the application GPU UMD the router loads, next to the router (radeonsi on the WDDM winsys).
#define AMDGPU_ROUTER_APP_UMD_RELATIVE L"amdgpu_wddm_d3d11.dll"   /* ps4: the D3D11.1 shell (DXVK engine + hosted RADV) */
#define AMDGPU_APP_UMD_RELATIVE L"..\\d3d11\\amdgpu_wddm_d3d11.dll"
#define AMDGPU_D3D11_CONFIG_FILE L"amdgpu_wddm_d3d11.config"
#define AMDGPU_DXVK_FILE L"amdgpu_wddm_dxvk.dll"
#define AMDGPU_D3D11_ICD_FILE L"amdgpu_wddm_radv_d3d11.dll"
#define AMDGPU_VKD3D_FILE L"amdgpu_wddm_vkd3d.dll"
#define AMDGPU_D3D12_ICD_FILE L"amdgpu_wddm_radv_d3d12.dll"
#else
#define AMDGPU_CPU_UMD_FILE L"bc250d3d32.dll"
// ps4: radeonsi for 32-bit processes too, next to the 32-bit router (one flat DriverStore directory: the 32 suffix).
#define AMDGPU_HOSTED_UMD_FILE L"bc250d3d_radeonsi32.dll"
#define AMDGPU_APP_UMD_RELATIVE L"..\\d3d11\\amdgpu_wddm_d3d1132.dll"
#define AMDGPU_ROUTER_APP_UMD_RELATIVE L"amdgpu_wddm_d3d1132.dll"   /* ps4: the D3D11.1 shell, x86 */
#define AMDGPU_D3D11_CONFIG_FILE L"amdgpu_wddm_d3d1132.config"
#define AMDGPU_DXVK_FILE L"amdgpu_wddm_dxvk32.dll"
#define AMDGPU_D3D11_ICD_FILE L"amdgpu_wddm_radv_d3d1132.dll"
#define AMDGPU_VKD3D_FILE L"amdgpu_wddm_vkd3d32.dll"
#define AMDGPU_D3D12_ICD_FILE L"amdgpu_wddm_radv_d3d1232.dll"
#endif
