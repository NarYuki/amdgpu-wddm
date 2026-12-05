// SPDX-License-Identifier: MIT
#pragma once
// DDI build 0073 (interface R7): the build the d3d12.dll of Windows 10 2004 to 22H2 negotiates (19041 to 19045; it
// knows no R8 build, so a driver that lists only 0092 and later gets no CreateDevice at all and D3D12CreateDevice
// answers DXGI_ERROR_UNSUPPORTED). Its device core table differs from the 0088 table this shell composes in six
// members whose argument structure grew, and has four members fewer; its command list table (0062) is the 0092
// table without DispatchMesh, Barrier and OMSetAlphaBlendFactor. ddi-0073-downlevel.h (generated) copies what is
// the same; the six are here. Each calls the 0088 entry the shell published for this process (the tables are
// process-wide, as the engine resolver is), with the argument widened: a field 0073 does not have is zero, which
// is what a 0088 runtime passes for "none".
#include <windows.h>
#include <d3d12umddi.h>
namespace native12::downlevel {
// The 0088 core table the 0073 thunks call. Written under the adapter's table fill, before the 0073 table that
// refers to it is handed to the runtime.
inline D3D12DDI_DEVICE_FUNCS_CORE_0088& core88() noexcept {
    static D3D12DDI_DEVICE_FUNCS_CORE_0088 table{};
    return table;
}
// The barrier layout a 0088 create carries for the legacy state a 0073 create carries. The engine reads the
// layout back into a legacy state for the five DDI-only layouts (engine-ddi/internal.h, legacy_initial_state) and
// takes the shared ones as they are; a buffer's is ignored. A combination no single layout names is COMMON, the
// state every resource can be created in.
inline D3D12DDI_BARRIER_LAYOUT layout_of(D3D12DDI_RESOURCE_STATES state) noexcept {
    const unsigned s = static_cast<unsigned>(state);
    const unsigned read = D3D12DDI_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER | D3D12DDI_RESOURCE_STATE_INDEX_BUFFER |
        D3D12DDI_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12DDI_RESOURCE_STATE_PIXEL_SHADER_RESOURCE |
        D3D12DDI_RESOURCE_STATE_INDIRECT_ARGUMENT | D3D12DDI_RESOURCE_STATE_COPY_SOURCE;
    const unsigned shader = D3D12DDI_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12DDI_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    if (s == 0) return D3D12DDI_BARRIER_LAYOUT_COMMON;
    if (s == D3D12DDI_RESOURCE_STATE_RENDER_TARGET) return D3D12DDI_BARRIER_LAYOUT_RENDER_TARGET;
    if (s == D3D12DDI_RESOURCE_STATE_UNORDERED_ACCESS) return D3D12DDI_BARRIER_LAYOUT_UNORDERED_ACCESS;
    if (s == D3D12DDI_RESOURCE_STATE_DEPTH_WRITE) return D3D12DDI_BARRIER_LAYOUT_DEPTH_STENCIL_WRITE;
    if ((s & D3D12DDI_RESOURCE_STATE_DEPTH_READ) && !(s & ~(D3D12DDI_RESOURCE_STATE_DEPTH_READ | shader)))
        return D3D12DDI_BARRIER_LAYOUT_DEPTH_STENCIL_READ;
    if (s == D3D12DDI_RESOURCE_STATE_COPY_DEST) return D3D12DDI_BARRIER_LAYOUT_LEGACY_COPY_DEST;
    if (s == D3D12DDI_RESOURCE_STATE_COPY_SOURCE) return D3D12DDI_BARRIER_LAYOUT_LEGACY_COPY_SOURCE;
    if (s == D3D12DDI_RESOURCE_STATE_RESOLVE_DEST) return D3D12DDI_BARRIER_LAYOUT_RESOLVE_DEST;
    if (s == D3D12DDI_RESOURCE_STATE_RESOLVE_SOURCE) return D3D12DDI_BARRIER_LAYOUT_RESOLVE_SOURCE;
    if (s == D3D12DDI_RESOURCE_STATE_0062_SHADING_RATE_SOURCE) return D3D12DDI_BARRIER_LAYOUT_SHADING_RATE_SOURCE;
    if (s == D3D12DDI_RESOURCE_STATE_PIXEL_SHADER_RESOURCE) return D3D12DDI_BARRIER_LAYOUT_LEGACY_PIXEL_SHADER_RESOURCE;
    if (!(s & ~shader)) return D3D12DDI_BARRIER_LAYOUT_LEGACY_SHADER_RESOURCE;
    if (s == read) return D3D12DDI_BARRIER_LAYOUT_LEGACY_DIRECT_QUEUE_GENERIC_READ_COMPUTE_QUEUE_ACCESSIBLE;
    return D3D12DDI_BARRIER_LAYOUT_COMMON;
}
inline D3D12DDIARG_CREATERESOURCE_0088 widen(const D3D12DDIARG_CREATERESOURCE_0073& a) noexcept {
    D3D12DDIARG_CREATERESOURCE_0088 r{};
    r.ReuseBufferGPUVA = a.ReuseBufferGPUVA; r.ResourceType = a.ResourceType; r.Width = a.Width; r.Height = a.Height;
    r.DepthOrArraySize = a.DepthOrArraySize; r.MipLevels = a.MipLevels; r.Format = a.Format; r.SampleDesc = a.SampleDesc;
    r.Layout = a.Layout; r.Flags = a.Flags; r.InitialBarrierLayout = layout_of(a.InitialResourceState);
    r.pRowMajorLayout = a.pRowMajorLayout;
    // Sampler feedback is not offered at 0073 (the caps type answers "not supported"), so its region stays empty.
    return r;
}
inline D3D12DDIARG_CREATE_PIPELINE_STATE_0075 widen(const D3D12DDIARG_CREATE_PIPELINE_STATE_0033& a) noexcept {
    D3D12DDIARG_CREATE_PIPELINE_STATE_0075 r{};
    r.hComputeShader = a.hComputeShader; r.hVertexShader = a.hVertexShader; r.hPixelShader = a.hPixelShader;
    r.hDomainShader = a.hDomainShader; r.hHullShader = a.hHullShader; r.hGeometryShader = a.hGeometryShader;
    r.hRootSignature = a.hRootSignature; r.hBlendState = a.hBlendState; r.SampleMask = a.SampleMask;
    r.hRasterizerState = a.hRasterizerState; r.hDepthStencilState = a.hDepthStencilState;
    r.hElementLayout = a.hElementLayout; r.IBStripCutValue = a.IBStripCutValue;
    r.PrimitiveTopologyType = a.PrimitiveTopologyType; r.NumRenderTargets = a.NumRenderTargets;
    for (unsigned i = 0; i < 8; ++i) r.RTVFormats[i] = a.RTVFormats[i];
    r.DSVFormat = a.DSVFormat; r.SampleDesc = a.SampleDesc; r.NodeMask = a.NodeMask;
    r.LibraryReference = a.LibraryReference; r.ViewInstancingDesc = a.ViewInstancingDesc;
    return r;
}
inline SIZE_T APIENTRY calc_pipeline_state_size_0033(D3D12DDI_HDEVICE d, const D3D12DDIARG_CREATE_PIPELINE_STATE_0033* a) {
    if (!a) return 0;
    const auto w = widen(*a);
    return core88().pfnCalcPrivatePipelineStateSize(d, &w);
}
inline HRESULT APIENTRY create_pipeline_state_0033(D3D12DDI_HDEVICE d, const D3D12DDIARG_CREATE_PIPELINE_STATE_0033* a,
                                                   D3D12DDI_HPIPELINESTATE p, D3D12DDI_HRTPIPELINESTATE rt) {
    if (!a) return E_INVALIDARG;
    const auto w = widen(*a);
    return core88().pfnCreatePipelineState(d, &w, p, rt);
}
inline D3D12DDI_HEAP_AND_RESOURCE_SIZES APIENTRY calc_heap_and_resource_sizes_0073(
    D3D12DDI_HDEVICE d, const D3D12DDIARG_CREATEHEAP_0001* heap, const D3D12DDIARG_CREATERESOURCE_0073* resource,
    D3D12DDI_HPROTECTEDRESOURCESESSION_0030 session) {
    if (!resource) return core88().pfnCalcPrivateHeapAndResourceSizes(d, heap, nullptr, session);
    const auto w = widen(*resource);
    return core88().pfnCalcPrivateHeapAndResourceSizes(d, heap, &w, session);
}
inline HRESULT APIENTRY create_heap_and_resource_0073(
    D3D12DDI_HDEVICE d, const D3D12DDIARG_CREATEHEAP_0001* heap, D3D12DDI_HHEAP hheap, D3D12DDI_HRTRESOURCE rt,
    const D3D12DDIARG_CREATERESOURCE_0073* resource, const D3D12DDI_CLEAR_VALUES* clear,
    D3D12DDI_HPROTECTEDRESOURCESESSION_0030 session, D3D12DDI_HRESOURCE hresource) {
    if (!resource) return core88().pfnCreateHeapAndResource(d, heap, hheap, rt, nullptr, clear, session, hresource);
    const auto w = widen(*resource);
    return core88().pfnCreateHeapAndResource(d, heap, hheap, rt, &w, clear, session, hresource);
}
inline void APIENTRY check_resource_allocation_info_0073(
    D3D12DDI_HDEVICE d, const D3D12DDIARG_CREATERESOURCE_0073* resource, D3D12DDI_RESOURCE_OPTIMIZATION_FLAGS flags,
    UINT32 alignment, UINT nodes, D3D12DDI_RESOURCE_ALLOCATION_INFO_0022* info) {
    if (!resource) { core88().pfnCheckResourceAllocationInfo(d, nullptr, flags, alignment, nodes, info); return; }
    const auto w = widen(*resource);
    core88().pfnCheckResourceAllocationInfo(d, &w, flags, alignment, nodes, info);
}
// 0073 returns a status where 0075 reports through the device error callback. Sampler feedback is not offered, so
// a runtime that follows the caps never calls this.
inline HRESULT APIENTRY create_sampler_feedback_uav_0073(D3D12DDI_HDEVICE, D3D12DDI_HRESOURCE, D3D12DDI_HRESOURCE,
                                                         D3D12DDI_CPU_DESCRIPTOR_HANDLE) {
    return E_NOTIMPL;
}
} // namespace native12::downlevel
