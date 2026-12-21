#include "Upscaler/Backend/Fsr4D3D12Interop.h"

#include <spdlog/spdlog.h>

#ifndef WIN32_LEAN_AND_MEAN
#	define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#	define NOMINMAX
#endif
#include <Windows.h>
#include <d3d11_4.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <limits>
#include <new>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#ifndef _WINDOWS
#	define _WINDOWS
#endif
#include <dx12/ffx_api_dx12.h>
#include <ffx_api.h>
#include <ffx_api_loader.h>
#include <ffx_api_types.h>
#include <ffx_upscale.h>

namespace Upscaler::Backend
{
	namespace
	{
		using Microsoft::WRL::ComPtr;

		constexpr std::uint32_t kMaxViews = 2;
		constexpr std::uint32_t kRingSize = 3;
		constexpr std::string_view kDefaultVersion = "FSR 4.1.2 (DX12 interop)";
		constexpr std::string_view kNeedsInitialization =
			"FSR 4.1.2 DX12 interop backend has not initialized on a matching D3D11 device";

		// Keeps optional built-in HDR-spike reactive mask live-toggleable without
		// widening IBackend.
		std::atomic<bool> g_autoReactiveMask{ true };

		// Lightweight DX11 full-screen pass run before handing color to DX12:
		// 1. Sanitizes NaN -> 0 and +Inf -> 65024.0 (max finite R11G11B10_FLOAT) so
		//    INT8 / INT8-Lite FSR 4 models never suffer spreading white blocks.
		// 2. Generates a conservative R8_UNORM reactive mask for extreme HDR energy
		//    (muzzle flash, sparks, bright emissive reticles) without disturbing skies.
		constexpr char kPrepShaderSource[] = R"(
Texture2D<float3> sourceColor : register(t0);

cbuffer PrepParams : register(b0)
{
    uint generateReactive;
    uint3 padding;
};

float4 VSMain(uint vertexId : SV_VertexID) : SV_Position
{
    float2 corner = float2((vertexId << 1) & 2, vertexId & 2);
    return float4(corner.x * 2.0 - 1.0, 1.0 - corner.y * 2.0, 0.0, 1.0);
}

struct PrepOut
{
    float3 color : SV_Target0;
    float reactive : SV_Target1;
};

PrepOut PSMain(float4 position : SV_Position)
{
    PrepOut output;
    int3 coord = int3(int2(position.xy), 0);
    float3 c = sourceColor.Load(coord);

    // Clamp non-finite / negative values safely for R11G11B10_FLOAT and FSR 4 INT8.
    c.r = isfinite(c.r) ? clamp(c.r, 0.0, 65024.0) : 0.0;
    c.g = isfinite(c.g) ? clamp(c.g, 0.0, 65024.0) : 0.0;
    c.b = isfinite(c.b) ? clamp(c.b, 0.0, 65024.0) : 0.0;
    output.color = c;

    if (generateReactive != 0)
    {
        float maxChan = max(c.r, max(c.g, c.b));
        float luma = dot(c, float3(0.2126, 0.7152, 0.0722));
        float energy = max(luma, maxChan * 0.5);
        // Very conservative ramp: leaves ordinary daylight/interiors at 0.0 and ramps
        // smoothly on extreme emissives/transients (sparks, muzzle flash, holo reticles).
        float r = saturate((energy - 10.0) / 38.0);
        output.reactive = r * 0.65;
    }
    else
    {
        output.reactive = 0.0;
    }
    return output;
}
)";

		struct SharedTexture
		{
			ComPtr<ID3D11Texture2D> d3d11;
			ComPtr<ID3D11RenderTargetView> rtv;
			ComPtr<ID3D12Resource> d3d12;
			std::uint32_t width = 0;
			std::uint32_t height = 0;
			DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
		};

		struct CommandSlot
		{
			ComPtr<ID3D12CommandAllocator> allocator;
			ComPtr<ID3D12GraphicsCommandList> cmdList;
			std::uint64_t fenceValue = 0;
		};

		struct EyeViewState
		{
			ffxContext context = nullptr;
			bool created = false;

			SharedTexture color;
			SharedTexture depth;
			SharedTexture motionVectors;
			SharedTexture reactiveMask;
			SharedTexture output;

			CommandSlot slots[kRingSize]{};
			std::uint32_t slotIndex = 0;
		};

		struct PrepPipeline
		{
			ComPtr<ID3D11VertexShader> vs;
			ComPtr<ID3D11PixelShader> ps;
			ComPtr<ID3D11Buffer> cb;
			ComPtr<ID3D11RasterizerState> raster;
			ComPtr<ID3D11BlendState> blend;
			ComPtr<ID3D11DepthStencilState> depth;
			bool ready = false;
		};

		struct ProviderVersion
		{
			std::uint64_t id = 0;
			std::string name;
			int major = 0;
			int minor = 0;
			int patch = 0;
		};

		struct State
		{
			// DX11 borrowed/QI interfaces
			ComPtr<ID3D11Device> d3d11Device;
			ComPtr<ID3D11Device5> d3d11Device5;
			ComPtr<ID3D11DeviceContext> d3d11Context;
			ComPtr<ID3D11DeviceContext4> d3d11Context4;

			// Headless DX12 bridge on matching adapter LUID
			ComPtr<ID3D12Device> d3d12Device;
			ComPtr<ID3D12CommandQueue> d3d12Queue;

			// Dual GPU-only shared fences:
			// dx11ToDx12: signaled by DX11, waited on by DX12
			// dx12ToDx11: signaled by DX12, waited on by DX11
			ComPtr<ID3D11Fence> dx11ToDx12Fence11;
			ComPtr<ID3D12Fence> dx11ToDx12Fence12;
			std::uint64_t dx11ToDx12Value = 0;

			ComPtr<ID3D12Fence> dx12ToDx11Fence12;
			ComPtr<ID3D11Fence> dx12ToDx11Fence11;
			std::uint64_t dx12ToDx11Value = 0;

			HANDLE cpuWaitEvent = nullptr;

			// FidelityFX SDK 2.4.0 dynamic loader (explicit full path)
			HMODULE upscalerDll = nullptr;
			HMODULE loaderDll = nullptr;
			ffxFunctions ffx{};
			std::filesystem::path loadedRuntimeDir;
			std::filesystem::path loadedLoaderPath;
			std::vector<ProviderVersion> providers;
			std::uint64_t selectedVersionId = 0;
			bool hasVersionOverride = false;
			std::string activeVersionName;

			// Color sanitizer + optional reactive mask pass
			PrepPipeline prep;

			// Per-eye isolated contexts, textures, and command allocator rings
			std::vector<EyeViewState> views;
			Config config;
			Caps caps;
			bool hasConfig = false;
			bool quarantined = false;
		};

		[[nodiscard]] State* GetState(void* a_state) noexcept
		{
			return static_cast<State*>(a_state);
		}

		[[nodiscard]] const State* GetState(const void* a_state) noexcept
		{
			return static_cast<const State*>(a_state);
		}

		void SetUnavailable(State& a_state, std::string_view a_reason) noexcept
		{
			a_state.caps.available = false;
			SetText(a_state.caps.unavailableReason, a_reason);
		}

		void FfxDebugMessage(std::uint32_t a_type, const wchar_t* a_message) noexcept
		{
			if (!a_message) {
				return;
			}
			// Convert narrowly for spdlog without throwing.
			char utf8[512]{};
			const int n = ::WideCharToMultiByte(
				CP_UTF8, 0, a_message, -1, utf8, static_cast<int>(sizeof(utf8)) - 1, nullptr, nullptr);
			if (n <= 0) {
				return;
			}
			if (a_type == FFX_API_MESSAGE_TYPE_ERROR) {
				spdlog::warn("fsr4 backend [FFX ERROR]: {}", utf8);
			} else {
				spdlog::info("fsr4 backend [FFX]: {}", utf8);
			}
		}

		[[nodiscard]] bool ContextBelongsTo(ID3D11DeviceContext* a_context, ID3D11Device* a_device) noexcept
		{
			if (!a_context || !a_device) {
				return false;
			}
			ID3D11Device* owner = nullptr;
			a_context->GetDevice(&owner);
			const bool same = owner == a_device;
			if (owner) {
				owner->Release();
			}
			return same;
		}

		[[nodiscard]] bool ValidQuality(QualityMode a_quality) noexcept
		{
			switch (a_quality) {
			case QualityMode::kNativeAA:
			case QualityMode::kQuality:
			case QualityMode::kBalanced:
			case QualityMode::kPerformance:
			case QualityMode::kUltraPerformance:
				return true;
			default:
				return false;
			}
		}

		[[nodiscard]] std::uint32_t ToFfxQuality(QualityMode a_quality) noexcept
		{
			switch (a_quality) {
			case QualityMode::kNativeAA:
				return FFX_UPSCALE_QUALITY_MODE_NATIVEAA;
			case QualityMode::kQuality:
				return FFX_UPSCALE_QUALITY_MODE_QUALITY;
			case QualityMode::kBalanced:
				return FFX_UPSCALE_QUALITY_MODE_BALANCED;
			case QualityMode::kPerformance:
				return FFX_UPSCALE_QUALITY_MODE_PERFORMANCE;
			case QualityMode::kUltraPerformance:
				return FFX_UPSCALE_QUALITY_MODE_ULTRA_PERFORMANCE;
			default:
				return FFX_UPSCALE_QUALITY_MODE_NATIVEAA;
			}
		}

		[[nodiscard]] bool SameConfig(const Config& a_lhs, const Config& a_rhs) noexcept
		{
			return a_lhs.renderWidth == a_rhs.renderWidth &&
			       a_lhs.renderHeight == a_rhs.renderHeight &&
			       a_lhs.outputWidth == a_rhs.outputWidth &&
			       a_lhs.outputHeight == a_rhs.outputHeight &&
			       a_lhs.quality == a_rhs.quality &&
			       a_lhs.hdr == a_rhs.hdr &&
			       a_lhs.invertedDepth == a_rhs.invertedDepth &&
			       a_lhs.jitteredMV == a_rhs.jitteredMV &&
			       a_lhs.lowResMV == a_rhs.lowResMV &&
			       a_lhs.autoExposure == a_rhs.autoExposure &&
			       a_lhs.preExposure == a_rhs.preExposure &&
			       a_lhs.exposureScale == a_rhs.exposureScale &&
			       a_lhs.enableSubrects == a_rhs.enableSubrects &&
			       a_lhs.cropWidth == a_rhs.cropWidth &&
			       a_lhs.cropHeight == a_rhs.cropHeight;
		}

		[[nodiscard]] bool Describe(ID3D11Resource* a_resource, D3D11_TEXTURE2D_DESC& a_out) noexcept
		{
			if (!a_resource) {
				return false;
			}
			ID3D11Texture2D* texture = nullptr;
			const HRESULT hr = a_resource->QueryInterface(
				__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&texture));
			if (FAILED(hr) || !texture) {
				return false;
			}
			texture->GetDesc(&a_out);
			texture->Release();
			return true;
		}

		[[nodiscard]] bool IsPlainTexture(const D3D11_TEXTURE2D_DESC& a_desc) noexcept
		{
			return a_desc.MipLevels == 1 && a_desc.ArraySize == 1 &&
			       a_desc.SampleDesc.Count == 1 && a_desc.Usage == D3D11_USAGE_DEFAULT &&
			       a_desc.CPUAccessFlags == 0 && a_desc.MiscFlags == 0;
		}

		[[nodiscard]] bool ExactRect(const Rect& a_rect, std::uint32_t a_width, std::uint32_t a_height) noexcept
		{
			return a_rect.x == 0 && a_rect.y == 0 && a_rect.w == a_width && a_rect.h == a_height;
		}

		void ParseVersionTuple(const std::string& a_name, int& a_major, int& a_minor, int& a_patch) noexcept
		{
			a_major = 0;
			a_minor = 0;
			a_patch = 0;
			for (std::size_t i = 0; i < a_name.size(); ++i) {
				if (a_name[i] >= '0' && a_name[i] <= '9') {
					int m = 0;
					int n = 0;
					int p = 0;
					if (std::sscanf(a_name.c_str() + i, "%d.%d.%d", &m, &n, &p) >= 2) {
						a_major = m;
						a_minor = n;
						a_patch = p;
						return;
					}
				}
			}
		}

		[[nodiscard]] bool IsNewerVersion(const ProviderVersion& a_lhs, const ProviderVersion& a_rhs) noexcept
		{
			if (a_lhs.major != a_rhs.major) {
				return a_lhs.major > a_rhs.major;
			}
			if (a_lhs.minor != a_rhs.minor) {
				return a_lhs.minor > a_rhs.minor;
			}
			return a_lhs.patch > a_rhs.patch;
		}

		// ---- POD-only SEH wrappers (compiled with /EHa in cmake/fsr4-backend) ----

		struct SehInfo
		{
			bool fault = false;
			std::uint32_t code = 0;
			std::uintptr_t address = 0;
		};

		int CaptureExceptionInfo(EXCEPTION_POINTERS* a_ep, SehInfo* a_info) noexcept
		{
			if (a_info && a_ep && a_ep->ExceptionRecord) {
				a_info->fault = true;
				a_info->code = static_cast<std::uint32_t>(a_ep->ExceptionRecord->ExceptionCode);
				a_info->address = reinterpret_cast<std::uintptr_t>(a_ep->ExceptionRecord->ExceptionAddress);
			}
			return EXCEPTION_EXECUTE_HANDLER;
		}

		[[nodiscard]] ffxReturnCode_t ProtectedQuery(
			PfnFfxQuery a_fn,
			ffxContext* a_context,
			ffxQueryDescHeader* a_desc,
			SehInfo& a_seh) noexcept
		{
			a_seh = {};
			ffxReturnCode_t result = FFX_API_RETURN_ERROR_RUNTIME_ERROR;
			__try {
				result = a_fn(a_context, a_desc);
			} __except (CaptureExceptionInfo(GetExceptionInformation(), &a_seh)) {
			}
			return result;
		}

		[[nodiscard]] ffxReturnCode_t ProtectedCreate(
			PfnFfxCreateContext a_fn,
			ffxContext* a_context,
			ffxCreateContextDescHeader* a_desc,
			SehInfo& a_seh) noexcept
		{
			a_seh = {};
			ffxReturnCode_t result = FFX_API_RETURN_ERROR_RUNTIME_ERROR;
			__try {
				result = a_fn(a_context, a_desc, nullptr);
			} __except (CaptureExceptionInfo(GetExceptionInformation(), &a_seh)) {
			}
			return result;
		}

		[[nodiscard]] ffxReturnCode_t ProtectedDispatch(
			PfnFfxDispatch a_fn,
			ffxContext* a_context,
			const ffxDispatchDescHeader* a_desc,
			SehInfo& a_seh) noexcept
		{
			a_seh = {};
			ffxReturnCode_t result = FFX_API_RETURN_ERROR_RUNTIME_ERROR;
			__try {
				result = a_fn(a_context, a_desc);
			} __except (CaptureExceptionInfo(GetExceptionInformation(), &a_seh)) {
			}
			return result;
		}

		[[nodiscard]] ffxReturnCode_t ProtectedDestroy(
			PfnFfxDestroyContext a_fn,
			ffxContext* a_context,
			SehInfo& a_seh) noexcept
		{
			a_seh = {};
			ffxReturnCode_t result = FFX_API_RETURN_ERROR_RUNTIME_ERROR;
			__try {
				result = a_fn(a_context, nullptr);
			} __except (CaptureExceptionInfo(GetExceptionInformation(), &a_seh)) {
			}
			return result;
		}

		void LogSehDetails(std::string_view a_op, const SehInfo& a_seh) noexcept
		{
			HMODULE mod = nullptr;
			char modPath[MAX_PATH]{};
			std::uintptr_t offset = a_seh.address;
			if (::GetModuleHandleExA(
					GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
					reinterpret_cast<LPCSTR>(a_seh.address),
					&mod) &&
				mod) {
				::GetModuleFileNameA(mod, modPath, sizeof(modPath) - 1);
				offset = a_seh.address - reinterpret_cast<std::uintptr_t>(mod);
			}
			spdlog::warn("fsr4 backend: SEH during {} code=0x{:08X} addr=0x{:016X} mod='{}'+0x{:X}",
				a_op,
				a_seh.code,
				a_seh.address,
				modPath[0] ? modPath : "unknown",
				offset);
		}

		// ---- DX12 fence & resource helpers ----

		[[nodiscard]] bool WaitFenceCpu(ID3D12Fence* a_fence, HANDLE a_event, std::uint64_t a_target, DWORD a_timeoutMs) noexcept
		{
			if (!a_fence || a_target == 0) {
				return true;
			}
			if (a_fence->GetCompletedValue() >= a_target) {
				return true;
			}
			if (FAILED(a_fence->SetEventOnCompletion(a_target, a_event))) {
				return false;
			}
			return ::WaitForSingleObject(a_event, a_timeoutMs) == WAIT_OBJECT_0;
		}

		[[nodiscard]] bool WaitForDx12Idle(State& a_state, DWORD a_timeoutMs = 3000) noexcept
		{
			if (!a_state.d3d12Queue || !a_state.dx12ToDx11Fence12) {
				return true;
			}
			const std::uint64_t waitVal = ++a_state.dx12ToDx11Value;
			if (FAILED(a_state.d3d12Queue->Signal(a_state.dx12ToDx11Fence12.Get(), waitVal))) {
				return false;
			}
			return WaitFenceCpu(a_state.dx12ToDx11Fence12.Get(), a_state.cpuWaitEvent, waitVal, a_timeoutMs);
		}

		void LogMemorySnapshot(const State& a_state, std::string_view a_stage) noexcept
		{
			MEMORYSTATUSEX mem{};
			mem.dwLength = sizeof(mem);
			double freeRamMb = -1.0;
			double freeCommitMb = -1.0;
			double totalCommitMb = -1.0;
			if (::GlobalMemoryStatusEx(&mem)) {
				constexpr double kMb = 1024.0 * 1024.0;
				freeRamMb = static_cast<double>(mem.ullAvailPhys) / kMb;
				freeCommitMb = static_cast<double>(mem.ullAvailPageFile) / kMb;
				totalCommitMb = static_cast<double>(mem.ullTotalPageFile) / kMb;
			}
			double vramUsedMb = -1.0;
			double vramBudgetMb = -1.0;
			ComPtr<IDXGIDevice> dxgiDev;
			if (a_state.d3d11Device && SUCCEEDED(a_state.d3d11Device.As(&dxgiDev)) && dxgiDev) {
				ComPtr<IDXGIAdapter> adapter;
				if (SUCCEEDED(dxgiDev->GetAdapter(adapter.GetAddressOf())) && adapter) {
					ComPtr<IDXGIAdapter3> adapter3;
					if (SUCCEEDED(adapter.As(&adapter3)) && adapter3) {
						DXGI_QUERY_VIDEO_MEMORY_INFO info{};
						if (SUCCEEDED(adapter3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info))) {
							constexpr double kMb = 1024.0 * 1024.0;
							vramUsedMb = static_cast<double>(info.CurrentUsage) / kMb;
							vramBudgetMb = static_cast<double>(info.Budget) / kMb;
						}
					}
				}
			}
			if (freeCommitMb >= 0.0 && freeCommitMb < 1200.0) {
				spdlog::warn("fsr4 backend: mem [{}] ramFree={:.1f} MB commitFree={:.1f}/{:.1f} MB vram={:.1f}/{:.1f} MB - low Windows virtual commit (two FSR 4.1.2 views need ~950-1050 MB commit; ensure a Windows pagefile is enabled)",
					a_stage, freeRamMb, freeCommitMb, totalCommitMb, vramUsedMb, vramBudgetMb);
			} else {
				spdlog::warn("fsr4 backend: mem [{}] ramFree={:.1f} MB commitFree={:.1f}/{:.1f} MB vram={:.1f}/{:.1f} MB",
					a_stage, freeRamMb, freeCommitMb, totalCommitMb, vramUsedMb, vramBudgetMb);
			}
		}

		[[nodiscard]] bool CreateSharedTexture(
			State& a_state,
			std::uint32_t a_width,
			std::uint32_t a_height,
			DXGI_FORMAT a_format,
			UINT a_bindFlags,
			bool a_createRtv,
			SharedTexture& a_out) noexcept
		{
			a_out = {};

			D3D11_TEXTURE2D_DESC desc{};
			desc.Width = a_width;
			desc.Height = a_height;
			desc.MipLevels = 1;
			desc.ArraySize = 1;
			desc.Format = a_format;
			desc.SampleDesc = { 1, 0 };
			desc.Usage = D3D11_USAGE_DEFAULT;
			desc.BindFlags = a_bindFlags;
			desc.CPUAccessFlags = 0;
			desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;

			HRESULT hr = a_state.d3d11Device5->CreateTexture2D(&desc, nullptr, a_out.d3d11.GetAddressOf());
			if (FAILED(hr) || !a_out.d3d11) {
				spdlog::warn("fsr4 backend: CreateTexture2D (shared {}x{} fmt={}) failed hr=0x{:08X}",
					a_width, a_height, static_cast<std::uint32_t>(a_format), static_cast<std::uint32_t>(hr));
				return false;
			}

			if (a_createRtv) {
				hr = a_state.d3d11Device5->CreateRenderTargetView(a_out.d3d11.Get(), nullptr, a_out.rtv.GetAddressOf());
				if (FAILED(hr) || !a_out.rtv) {
					spdlog::warn("fsr4 backend: CreateRenderTargetView failed hr=0x{:08X}", static_cast<std::uint32_t>(hr));
					a_out = {};
					return false;
				}
			}

			ComPtr<IDXGIResource1> dxgiRes;
			hr = a_out.d3d11.As(&dxgiRes);
			if (FAILED(hr) || !dxgiRes) {
				spdlog::warn("fsr4 backend: QI IDXGIResource1 failed hr=0x{:08X}", static_cast<std::uint32_t>(hr));
				a_out = {};
				return false;
			}

			HANDLE sharedHandle = nullptr;
			hr = dxgiRes->CreateSharedHandle(
				nullptr,
				DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE,
				nullptr,
				&sharedHandle);
			if (FAILED(hr) || !sharedHandle) {
				spdlog::warn("fsr4 backend: CreateSharedHandle failed hr=0x{:08X}", static_cast<std::uint32_t>(hr));
				a_out = {};
				return false;
			}

			hr = a_state.d3d12Device->OpenSharedHandle(sharedHandle, IID_PPV_ARGS(a_out.d3d12.GetAddressOf()));
			::CloseHandle(sharedHandle);
			if (FAILED(hr) || !a_out.d3d12) {
				spdlog::warn("fsr4 backend: ID3D12Device::OpenSharedHandle failed hr=0x{:08X}", static_cast<std::uint32_t>(hr));
				a_out = {};
				return false;
			}

			a_out.width = a_width;
			a_out.height = a_height;
			a_out.format = a_format;
			return true;
		}

		[[nodiscard]] bool CreateCommandRing(State& a_state, EyeViewState& a_eye) noexcept
		{
			for (std::uint32_t s = 0; s < kRingSize; ++s) {
				auto& slot = a_eye.slots[s];
				slot = {};
				HRESULT hr = a_state.d3d12Device->CreateCommandAllocator(
					D3D12_COMMAND_LIST_TYPE_DIRECT,
					IID_PPV_ARGS(slot.allocator.GetAddressOf()));
				if (FAILED(hr) || !slot.allocator) {
					spdlog::warn("fsr4 backend: CreateCommandAllocator failed hr=0x{:08X}", static_cast<std::uint32_t>(hr));
					return false;
				}
				hr = a_state.d3d12Device->CreateCommandList(
					0,
					D3D12_COMMAND_LIST_TYPE_DIRECT,
					slot.allocator.Get(),
					nullptr,
					IID_PPV_ARGS(slot.cmdList.GetAddressOf()));
				if (FAILED(hr) || !slot.cmdList) {
					spdlog::warn("fsr4 backend: CreateCommandList failed hr=0x{:08X}", static_cast<std::uint32_t>(hr));
					return false;
				}
				hr = slot.cmdList->Close();
				if (FAILED(hr)) {
					return false;
				}
			}
			a_eye.slotIndex = 0;
			return true;
		}

		[[nodiscard]] bool InitPrepPipeline(State& a_state) noexcept
		{
			a_state.prep = {};
			ComPtr<ID3DBlob> vsBlob;
			ComPtr<ID3DBlob> psBlob;
			ComPtr<ID3DBlob> errBlob;

			HRESULT hr = ::D3DCompile(
				kPrepShaderSource,
				sizeof(kPrepShaderSource) - 1,
				"Fo4VR_FSR4_Prep",
				nullptr,
				nullptr,
				"VSMain",
				"vs_5_0",
				D3DCOMPILE_OPTIMIZATION_LEVEL3,
				0,
				vsBlob.GetAddressOf(),
				errBlob.GetAddressOf());
			if (FAILED(hr) || !vsBlob) {
				if (errBlob) {
					spdlog::warn("fsr4 backend: prep VS compile failed: {}",
						std::string_view{ static_cast<const char*>(errBlob->GetBufferPointer()), errBlob->GetBufferSize() });
				}
				return false;
			}

			errBlob.Reset();
			hr = ::D3DCompile(
				kPrepShaderSource,
				sizeof(kPrepShaderSource) - 1,
				"Fo4VR_FSR4_Prep",
				nullptr,
				nullptr,
				"PSMain",
				"ps_5_0",
				D3DCOMPILE_OPTIMIZATION_LEVEL3,
				0,
				psBlob.GetAddressOf(),
				errBlob.GetAddressOf());
			if (FAILED(hr) || !psBlob) {
				if (errBlob) {
					spdlog::warn("fsr4 backend: prep PS compile failed: {}",
						std::string_view{ static_cast<const char*>(errBlob->GetBufferPointer()), errBlob->GetBufferSize() });
				}
				return false;
			}

			if (FAILED(a_state.d3d11Device->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, a_state.prep.vs.GetAddressOf())) ||
				FAILED(a_state.d3d11Device->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr, a_state.prep.ps.GetAddressOf()))) {
				a_state.prep = {};
				return false;
			}

			D3D11_BUFFER_DESC cbDesc{};
			cbDesc.ByteWidth = 16;
			cbDesc.Usage = D3D11_USAGE_DEFAULT;
			cbDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
			if (FAILED(a_state.d3d11Device->CreateBuffer(&cbDesc, nullptr, a_state.prep.cb.GetAddressOf()))) {
				a_state.prep = {};
				return false;
			}

			D3D11_RASTERIZER_DESC rast{};
			rast.FillMode = D3D11_FILL_SOLID;
			rast.CullMode = D3D11_CULL_NONE;
			rast.DepthClipEnable = TRUE;
			if (FAILED(a_state.d3d11Device->CreateRasterizerState(&rast, a_state.prep.raster.GetAddressOf()))) {
				a_state.prep = {};
				return false;
			}

			D3D11_BLEND_DESC blend{};
			blend.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
			blend.RenderTarget[1].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
			if (FAILED(a_state.d3d11Device->CreateBlendState(&blend, a_state.prep.blend.GetAddressOf()))) {
				a_state.prep = {};
				return false;
			}

			D3D11_DEPTH_STENCIL_DESC ds{};
			ds.DepthEnable = FALSE;
			ds.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
			ds.StencilEnable = FALSE;
			if (FAILED(a_state.d3d11Device->CreateDepthStencilState(&ds, a_state.prep.depth.GetAddressOf()))) {
				a_state.prep = {};
				return false;
			}

			a_state.prep.ready = true;
			return true;
		}

		[[nodiscard]] bool RunPrepPass(
			State& a_state,
			ID3D11DeviceContext* a_ctx,
			ID3D11Resource* a_srcColor,
			EyeViewState& a_eye,
			bool a_generateReactive) noexcept
		{
			if (!a_state.prep.ready || !a_eye.color.rtv || !a_eye.reactiveMask.rtv) {
				return false;
			}

			ComPtr<ID3D11ShaderResourceView> srcSrv;
			D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
			srvDesc.Format = DXGI_FORMAT_R11G11B10_FLOAT;
			srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
			srvDesc.Texture2D.MipLevels = 1;
			srvDesc.Texture2D.MostDetailedMip = 0;
			if (FAILED(a_state.d3d11Device->CreateShaderResourceView(a_srcColor, &srvDesc, srcSrv.GetAddressOf())) || !srcSrv) {
				return false;
			}

			const std::uint32_t params[4] = { a_generateReactive ? 1u : 0u, 0u, 0u, 0u };
			a_ctx->UpdateSubresource(a_state.prep.cb.Get(), 0, nullptr, params, 0, 0);

			D3D11_VIEWPORT vp{};
			vp.Width = static_cast<float>(a_eye.color.width);
			vp.Height = static_cast<float>(a_eye.color.height);
			vp.MaxDepth = 1.0f;

			ID3D11RenderTargetView* rtvs[2] = { a_eye.color.rtv.Get(), a_eye.reactiveMask.rtv.Get() };
			ID3D11ShaderResourceView* srvs[1] = { srcSrv.Get() };
			ID3D11Buffer* cbs[1] = { a_state.prep.cb.Get() };
			const FLOAT blendFactor[4] = { 0.0f, 0.0f, 0.0f, 0.0f };

			a_ctx->IASetInputLayout(nullptr);
			a_ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
			a_ctx->VSSetShader(a_state.prep.vs.Get(), nullptr, 0);
			a_ctx->PSSetShader(a_state.prep.ps.Get(), nullptr, 0);
			a_ctx->PSSetConstantBuffers(0, 1, cbs);
			a_ctx->PSSetShaderResources(0, 1, srvs);
			a_ctx->RSSetState(a_state.prep.raster.Get());
			a_ctx->RSSetViewports(1, &vp);
			a_ctx->OMSetBlendState(a_state.prep.blend.Get(), blendFactor, 0xFFFFFFFFu);
			a_ctx->OMSetDepthStencilState(a_state.prep.depth.Get(), 0);
			a_ctx->OMSetRenderTargets(2, rtvs, nullptr);
			a_ctx->Draw(3, 0);

			ID3D11RenderTargetView* nullRtvs[2] = { nullptr, nullptr };
			ID3D11ShaderResourceView* nullSrvs[1] = { nullptr };
			a_ctx->OMSetRenderTargets(2, nullRtvs, nullptr);
			a_ctx->PSSetShaderResources(0, 1, nullSrvs);
			return true;
		}

		[[nodiscard]] bool ReleaseViews(State& a_state) noexcept
		{
			if (a_state.views.empty()) {
				a_state.config = {};
				a_state.hasConfig = false;
				return true;
			}

			if (!WaitForDx12Idle(a_state)) {
				spdlog::warn("fsr4 backend: DX12 idle wait timed out; retaining contexts and shared textures");
				return false;
			}

			bool allDestroyed = true;
			for (auto& eye : a_state.views) {
				if (eye.created && a_state.ffx.DestroyContext) {
					SehInfo seh{};
					const ffxReturnCode_t rc = ProtectedDestroy(a_state.ffx.DestroyContext, &eye.context, seh);
					if (seh.fault || rc != FFX_API_RETURN_OK) {
						allDestroyed = false;
						if (seh.fault) {
							LogSehDetails("ffxDestroyContext", seh);
						} else {
							spdlog::warn("fsr4 backend: ffxDestroyContext failed (code={})", rc);
						}
					} else {
						eye.context = nullptr;
						eye.created = false;
					}
				}
			}
			if (!allDestroyed) {
				a_state.quarantined = true;
				SetUnavailable(a_state, "a FidelityFX context failed or faulted during destruction");
				return false;
			}

			a_state.views.clear();
			a_state.config = {};
			a_state.hasConfig = false;
			a_state.activeVersionName.clear();
			return true;
		}

		void QueryAvailableProviders(State& a_state) noexcept
		{
			a_state.providers.clear();
			a_state.selectedVersionId = 0;
			a_state.hasVersionOverride = false;

			if (!a_state.ffx.Query || !a_state.d3d12Device) {
				return;
			}

			std::uint64_t count = 0;
			ffxQueryDescGetVersions desc{};
			desc.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
			desc.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
			desc.device = a_state.d3d12Device.Get();
			desc.outputCount = &count;

			SehInfo seh{};
			ffxReturnCode_t rc = ProtectedQuery(a_state.ffx.Query, nullptr, &desc.header, seh);
			if (seh.fault || rc != FFX_API_RETURN_OK || count == 0) {
				if (seh.fault) {
					LogSehDetails("ffxQueryDescGetVersions(count)", seh);
				} else {
					spdlog::warn("fsr4 backend: ffxQueryDescGetVersions (count) returned code={} count={}", rc, count);
				}
				return;
			}

			std::vector<std::uint64_t> ids(count);
			std::vector<const char*> names(count, nullptr);
			desc.versionIds = ids.data();
			desc.versionNames = names.data();

			rc = ProtectedQuery(a_state.ffx.Query, nullptr, &desc.header, seh);
			if (seh.fault || rc != FFX_API_RETURN_OK) {
				if (seh.fault) {
					LogSehDetails("ffxQueryDescGetVersions(list)", seh);
				} else {
					spdlog::warn("fsr4 backend: ffxQueryDescGetVersions (list) returned code={}", rc);
				}
				return;
			}

			const ProviderVersion* bestFsr4 = nullptr;
			const ProviderVersion* bestAny = nullptr;
			a_state.providers.reserve(count);
			for (std::uint64_t i = 0; i < count; ++i) {
				ProviderVersion pv{};
				pv.id = ids[i];
				pv.name = names[i] ? names[i] : "unknown";
				ParseVersionTuple(pv.name, pv.major, pv.minor, pv.patch);
				spdlog::info("fsr4 backend: available provider [{}] id=0x{:016X} name='{}' (v{}.{}.{})",
					i, pv.id, pv.name, pv.major, pv.minor, pv.patch);
				a_state.providers.push_back(std::move(pv));
			}

			for (const auto& pv : a_state.providers) {
				if (!bestAny || IsNewerVersion(pv, *bestAny)) {
					bestAny = &pv;
				}
				if (pv.major == 4 && (!bestFsr4 || IsNewerVersion(pv, *bestFsr4))) {
					bestFsr4 = &pv;
				}
			}

			if (bestFsr4) {
				a_state.selectedVersionId = bestFsr4->id;
				a_state.hasVersionOverride = true;
				spdlog::info("fsr4 backend: selecting FSR 4.x provider '{}' (id=0x{:016X})",
					bestFsr4->name, bestFsr4->id);
			} else if (bestAny) {
				a_state.selectedVersionId = bestAny->id;
				a_state.hasVersionOverride = true;
				spdlog::warn("fsr4 backend: no FSR 4.x provider exposed on this GPU/driver; falling back to DX12 provider '{}' (id=0x{:016X})",
					bestAny->name, bestAny->id);
			}
		}

		[[nodiscard]] bool MatchAdapterByLuid(ID3D11Device* a_d3d11Device, ComPtr<IDXGIAdapter1>& a_outAdapter, DXGI_ADAPTER_DESC1& a_outDesc) noexcept
		{
			a_outAdapter.Reset();
			a_outDesc = {};

			ComPtr<IDXGIDevice> dxgiDevice;
			if (FAILED(a_d3d11Device->QueryInterface(IID_PPV_ARGS(dxgiDevice.GetAddressOf()))) || !dxgiDevice) {
				return false;
			}
			ComPtr<IDXGIAdapter> dx11Adapter;
			if (FAILED(dxgiDevice->GetAdapter(dx11Adapter.GetAddressOf())) || !dx11Adapter) {
				return false;
			}
			DXGI_ADAPTER_DESC dx11Desc{};
			if (FAILED(dx11Adapter->GetDesc(&dx11Desc))) {
				return false;
			}

			ComPtr<IDXGIFactory1> factory;
			if (FAILED(::CreateDXGIFactory1(IID_PPV_ARGS(factory.GetAddressOf()))) || !factory) {
				return false;
			}

			ComPtr<IDXGIAdapter1> candidate;
			for (UINT i = 0; factory->EnumAdapters1(i, candidate.ReleaseAndGetAddressOf()) != DXGI_ERROR_NOT_FOUND; ++i) {
				DXGI_ADAPTER_DESC1 desc{};
				if (FAILED(candidate->GetDesc1(&desc))) {
					continue;
				}
				if (desc.AdapterLuid.LowPart == dx11Desc.AdapterLuid.LowPart &&
					desc.AdapterLuid.HighPart == dx11Desc.AdapterLuid.HighPart) {
					a_outAdapter = candidate;
					a_outDesc = desc;
					return true;
				}
			}
			return false;
		}
	}

	Fsr4D3D12InteropBackend::~Fsr4D3D12InteropBackend()
	{
		Shutdown();
	}

	void Fsr4D3D12InteropBackend::SetAutoReactiveMaskEnabled(bool a_enabled) noexcept
	{
		g_autoReactiveMask.store(a_enabled, std::memory_order_release);
	}

	bool Fsr4D3D12InteropBackend::AutoReactiveMaskEnabled() noexcept
	{
		return g_autoReactiveMask.load(std::memory_order_acquire);
	}

	std::string_view Fsr4D3D12InteropBackend::Name() const noexcept
	{
		return "fsr4";
	}

	Caps Fsr4D3D12InteropBackend::Probe(ID3D11Device* a_device) const noexcept
	{
		if (!a_device) {
			Caps caps{};
			caps.supportsSubrects = false;
			caps.needsDeviceCreation = false;
			caps.supportsExposure = false;
			caps.supportsReactiveMask = true;
			caps.ownsSharpening = false;
			SetText(caps.runtimeVersion, kDefaultVersion);
			SetText(caps.unavailableReason, "a device-bound probe is required; asynchronous reports do not inspect live FSR 4 state");
			return caps;
		}
		const State* state = GetState(_state);
		if (!state) {
			Caps caps{};
			caps.supportsSubrects = false;
			caps.needsDeviceCreation = false;
			caps.supportsExposure = false;
			caps.supportsReactiveMask = true;
			caps.ownsSharpening = false;
			SetText(caps.runtimeVersion, kDefaultVersion);
			SetText(caps.unavailableReason, kNeedsInitialization);
			return caps;
		}
		Caps caps = state->caps;
		if (caps.available && state->d3d11Device.Get() != a_device) {
			caps.available = false;
			SetText(caps.unavailableReason, "FSR 4.1.2 backend was initialized for a different D3D11 device");
		}
		return caps;
	}

	bool Fsr4D3D12InteropBackend::Initialize(
		ID3D11Device* a_device,
		ID3D11DeviceContext* a_immediate,
		const std::filesystem::path& a_runtimeDir) noexcept
	{
		Shutdown();
		if (_state) {
			spdlog::warn("fsr4 backend: Initialize declined because prior live state could not be released safely");
			return false;
		}

		_state = new (std::nothrow) State{};
		State* state = GetState(_state);
		if (!state) {
			spdlog::warn("fsr4 backend: state allocation failed");
			return false;
		}

		state->caps.supportsSubrects = false;
		state->caps.needsDeviceCreation = false;
		state->caps.supportsExposure = false;
		state->caps.supportsReactiveMask = true;
		state->caps.ownsSharpening = false;
		SetText(state->caps.runtimeVersion, kDefaultVersion);

		if (!a_device || !a_immediate || !ContextBelongsTo(a_immediate, a_device) ||
			a_device->GetFeatureLevel() < D3D_FEATURE_LEVEL_11_0) {
			SetUnavailable(*state, "Initialize requires a matching feature-level-11 D3D11 device and immediate context");
			return false;
		}

		if (a_runtimeDir.empty()) {
			SetUnavailable(*state, "runtimeDir is empty; cannot load AMD FidelityFX SDK 2.4.0 DLLs");
			return false;
		}

		// Resolve runtime DLLs strictly by full path inside runtimeDir so root-folder
		// proxies can never hijack or collide with our backend.
		std::filesystem::path resolvedDir = a_runtimeDir;
		std::error_code ec;
		if (const auto abs = std::filesystem::absolute(a_runtimeDir, ec); !ec) {
			resolvedDir = abs;
		}
		const auto upscalerPath = resolvedDir / L"amd_fidelityfx_upscaler_dx12.dll";
		const auto loaderPath = resolvedDir / L"amd_fidelityfx_loader_dx12.dll";

		if (!std::filesystem::exists(upscalerPath, ec) || ec) {
			SetUnavailable(*state, "amd_fidelityfx_upscaler_dx12.dll is absent from runtimeDir");
			spdlog::warn("fsr4 backend: missing {}", upscalerPath.string());
			return false;
		}
		if (!std::filesystem::exists(loaderPath, ec) || ec) {
			SetUnavailable(*state, "amd_fidelityfx_loader_dx12.dll is absent from runtimeDir");
			spdlog::warn("fsr4 backend: missing {}", loaderPath.string());
			return false;
		}

		// Match exact DXGI adapter LUID from FO4VR's DX11 device.
		ComPtr<IDXGIAdapter1> matchedAdapter;
		DXGI_ADAPTER_DESC1 adapterDesc{};
		if (!MatchAdapterByLuid(a_device, matchedAdapter, adapterDesc)) {
			SetUnavailable(*state, "failed to locate the DXGI adapter matching FO4VR's D3D11 device LUID");
			return false;
		}

		char adapterName[256]{};
		::WideCharToMultiByte(CP_UTF8, 0, adapterDesc.Description, -1, adapterName, sizeof(adapterName) - 1, nullptr, nullptr);
		spdlog::info("fsr4 backend: matched adapter '{}' (Vendor=0x{:04X}, Device=0x{:04X}, LUID={:08X}:{:08X})",
			adapterName,
			adapterDesc.VendorId,
			adapterDesc.DeviceId,
			static_cast<std::uint32_t>(adapterDesc.AdapterLuid.HighPart),
			adapterDesc.AdapterLuid.LowPart);

		// Query ID3D11Device5 and ID3D11DeviceContext4 for shared NT-handle fences.
		if (FAILED(a_device->QueryInterface(IID_PPV_ARGS(state->d3d11Device5.GetAddressOf()))) || !state->d3d11Device5 ||
			FAILED(a_immediate->QueryInterface(IID_PPV_ARGS(state->d3d11Context4.GetAddressOf()))) || !state->d3d11Context4) {
			SetUnavailable(*state, "ID3D11Device5 / ID3D11DeviceContext4 are required for GPU-side shared fence interop");
			return false;
		}
		state->d3d11Device = a_device;
		state->d3d11Context = a_immediate;

		// Create headless DX12 device & direct command queue on the exact same adapter.
		HRESULT hr = ::D3D12CreateDevice(matchedAdapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(state->d3d12Device.GetAddressOf()));
		if (FAILED(hr) || !state->d3d12Device) {
			SetUnavailable(*state, "D3D12CreateDevice (FL 12_0) failed on the matched adapter");
			spdlog::warn("fsr4 backend: D3D12CreateDevice failed hr=0x{:08X}", static_cast<std::uint32_t>(hr));
			return false;
		}

		D3D12_COMMAND_QUEUE_DESC qDesc{};
		qDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
		qDesc.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
		qDesc.Flags = D3D12_COMMAND_QUEUE_FLAG_NONE;
		qDesc.NodeMask = 0;
		hr = state->d3d12Device->CreateCommandQueue(&qDesc, IID_PPV_ARGS(state->d3d12Queue.GetAddressOf()));
		if (FAILED(hr) || !state->d3d12Queue) {
			SetUnavailable(*state, "ID3D12Device::CreateCommandQueue failed");
			return false;
		}

		// Create CPU event used only when reclaiming an in-flight ring slot or during teardown/resize.
		state->cpuWaitEvent = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
		if (!state->cpuWaitEvent) {
			SetUnavailable(*state, "failed to create DX12 fence wait event");
			return false;
		}

		// Fence 1: DX11 -> DX12 (created on DX11, opened on DX12).
		hr = state->d3d11Device5->CreateFence(0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(state->dx11ToDx12Fence11.GetAddressOf()));
		if (FAILED(hr) || !state->dx11ToDx12Fence11) {
			SetUnavailable(*state, "failed to create shared dx11ToDx12 ID3D11Fence");
			return false;
		}
		HANDLE h11to12 = nullptr;
		hr = state->dx11ToDx12Fence11->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &h11to12);
		if (FAILED(hr) || !h11to12) {
			SetUnavailable(*state, "failed to export shared handle for dx11ToDx12 fence");
			return false;
		}
		hr = state->d3d12Device->OpenSharedHandle(h11to12, IID_PPV_ARGS(state->dx11ToDx12Fence12.GetAddressOf()));
		::CloseHandle(h11to12);
		if (FAILED(hr) || !state->dx11ToDx12Fence12) {
			SetUnavailable(*state, "failed to open dx11ToDx12 fence on DX12 device");
			return false;
		}

		// Fence 2: DX12 -> DX11 (created on DX12, opened on DX11).
		hr = state->d3d12Device->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(state->dx12ToDx11Fence12.GetAddressOf()));
		if (FAILED(hr) || !state->dx12ToDx11Fence12) {
			SetUnavailable(*state, "failed to create shared dx12ToDx11 ID3D12Fence");
			return false;
		}
		HANDLE h12to11 = nullptr;
		hr = state->d3d12Device->CreateSharedHandle(state->dx12ToDx11Fence12.Get(), nullptr, GENERIC_ALL, nullptr, &h12to11);
		if (FAILED(hr) || !h12to11) {
			SetUnavailable(*state, "failed to export shared handle for dx12ToDx11 fence");
			return false;
		}
		hr = state->d3d11Device5->OpenSharedFence(h12to11, IID_PPV_ARGS(state->dx12ToDx11Fence11.GetAddressOf()));
		::CloseHandle(h12to11);
		if (FAILED(hr) || !state->dx12ToDx11Fence11) {
			SetUnavailable(*state, "failed to open dx12ToDx11 fence on DX11 device");
			return false;
		}

		// Pre-load provider DLL first, then loader DLL (matching twisted-shaders-fsr4).
		state->upscalerDll = ::LoadLibraryExW(upscalerPath.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
		if (!state->upscalerDll) {
			SetUnavailable(*state, "LoadLibraryExW failed for amd_fidelityfx_upscaler_dx12.dll");
			spdlog::warn("fsr4 backend: LoadLibraryExW({}) failed err={}", upscalerPath.string(), ::GetLastError());
			return false;
		}
		state->loaderDll = ::LoadLibraryExW(loaderPath.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
		if (!state->loaderDll) {
			SetUnavailable(*state, "LoadLibraryExW failed for amd_fidelityfx_loader_dx12.dll");
			spdlog::warn("fsr4 backend: LoadLibraryExW({}) failed err={}", loaderPath.string(), ::GetLastError());
			return false;
		}

		ffxLoadFunctions(&state->ffx, state->loaderDll);
		if (!state->ffx.CreateContext || !state->ffx.DestroyContext || !state->ffx.Query || !state->ffx.Dispatch) {
			SetUnavailable(*state, "amd_fidelityfx_loader_dx12.dll is missing required FFX API exports");
			return false;
		}

		state->loadedRuntimeDir = resolvedDir;
		state->loadedLoaderPath = loaderPath;
		SetText(state->caps.runtimePath, upscalerPath.string());

		// Query available upscaler providers on this DX12 device.
		QueryAvailableProviders(*state);
		if (state->providers.empty()) {
			spdlog::warn("fsr4 backend: no provider list returned; will let FFX loader choose default provider");
		}

		// Compile DX11 color sanitizer + optional reactive mask shader (non-fatal fallback to CopyResource).
		if (!InitPrepPipeline(*state)) {
			spdlog::warn("fsr4 backend: DX11 color-sanitize / reactive-mask shader failed to compile; falling back to raw CopyResource");
		}

		state->caps.available = true;
		state->caps.unavailableReason[0] = '\0';
		spdlog::info("fsr4 backend: initialized headless DX11-DX12 interop from {}", resolvedDir.string());
		return true;
	}

	bool Fsr4D3D12InteropBackend::CreateViews(const Config& a_config, std::uint32_t a_viewCount) noexcept
	{
		State* state = GetState(_state);
		if (!state || !state->caps.available || state->quarantined || !state->d3d12Device || !state->d3d11Device5) {
			spdlog::warn("fsr4 backend: CreateViews declined before successful Initialize");
			return false;
		}
		if (a_viewCount == 0 || a_viewCount > kMaxViews ||
			a_config.renderWidth == 0 || a_config.renderHeight == 0 ||
			a_config.outputWidth == 0 || a_config.outputHeight == 0 ||
			a_config.renderWidth > a_config.outputWidth || a_config.renderHeight > a_config.outputHeight ||
			!ValidQuality(a_config.quality) ||
			!IsBackendAutoExposureContract(a_config, nullptr) ||
			a_config.enableSubrects || HasCrop(a_config)) {
			spdlog::warn("fsr4 backend: CreateViews declined an unsupported config or view count ({})", a_viewCount);
			return false;
		}

		try {
			if (state->hasConfig && state->views.size() == a_viewCount && SameConfig(state->config, a_config)) {
				return true;
			}
			if (!ReleaseViews(*state)) {
				return false;
			}

			state->views.resize(a_viewCount);
			for (std::uint32_t index = 0; index < a_viewCount; ++index) {
				auto& eye = state->views[index];

				if (!CreateCommandRing(*state, eye) ||
					!CreateSharedTexture(*state, a_config.renderWidth, a_config.renderHeight, DXGI_FORMAT_R11G11B10_FLOAT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, true, eye.color) ||
					!CreateSharedTexture(*state, a_config.renderWidth, a_config.renderHeight, DXGI_FORMAT_R32_FLOAT, D3D11_BIND_SHADER_RESOURCE, false, eye.depth) ||
					!CreateSharedTexture(*state, a_config.renderWidth, a_config.renderHeight, DXGI_FORMAT_R16G16_FLOAT, D3D11_BIND_SHADER_RESOURCE, false, eye.motionVectors) ||
					!CreateSharedTexture(*state, a_config.renderWidth, a_config.renderHeight, DXGI_FORMAT_R8_UNORM, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, true, eye.reactiveMask) ||
					!CreateSharedTexture(*state, a_config.outputWidth, a_config.outputHeight, DXGI_FORMAT_R11G11B10_FLOAT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, false, eye.output)) {
					SetUnavailable(*state, "failed to allocate per-eye shared DX11-DX12 interop resources");
					static_cast<void>(ReleaseViews(*state));
					return false;
				}

				// FSR 4.1.2's ML upscaler may require even maxRenderSize / maxUpscaleSize dimensions.
				// Rounding maxRenderSize UP to even keeps exact renderSize <= maxRenderSize.
				const std::uint32_t maxRenderW = (a_config.renderWidth + 1u) & ~1u;
				const std::uint32_t maxRenderH = (a_config.renderHeight + 1u) & ~1u;
				const std::uint32_t maxUpscaleW = (a_config.outputWidth + 1u) & ~1u;
				const std::uint32_t maxUpscaleH = (a_config.outputHeight + 1u) & ~1u;
				ffxCreateContextDescUpscale createFsr{};
				createFsr.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
				createFsr.maxRenderSize = { maxRenderW, maxRenderH };
				createFsr.maxUpscaleSize = { maxUpscaleW, maxUpscaleH };
				// Views are recreated whenever render/output dimensions change, so dynamic
				// resolution resizing inside a single context is not required.
				createFsr.flags = 0;
				if (a_config.hdr) {
					createFsr.flags |= FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE;
				} else {
					createFsr.flags |= FFX_UPSCALE_ENABLE_NON_LINEAR_COLORSPACE;
				}
				if (!a_config.lowResMV) {
					createFsr.flags |= FFX_UPSCALE_ENABLE_DISPLAY_RESOLUTION_MOTION_VECTORS;
				}
				if (a_config.jitteredMV) {
					createFsr.flags |= FFX_UPSCALE_ENABLE_MOTION_VECTORS_JITTER_CANCELLATION;
				}
				if (a_config.invertedDepth) {
					createFsr.flags |= FFX_UPSCALE_ENABLE_DEPTH_INVERTED;
				}
				if (a_config.autoExposure) {
					createFsr.flags |= FFX_UPSCALE_ENABLE_AUTO_EXPOSURE;
				}
				createFsr.fpMessage = &FfxDebugMessage;

				ffxCreateBackendDX12Desc backendDesc{};
				backendDesc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
				backendDesc.device = state->d3d12Device.Get();

				ffxCreateContextDescUpscaleVersion versionDesc{};
				versionDesc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE_VERSION;
				versionDesc.version = FFX_UPSCALER_VERSION;

				ffxOverrideVersion overrideDesc{};
				overrideDesc.header.type = FFX_API_DESC_TYPE_OVERRIDE_VERSION;
				overrideDesc.versionId = state->selectedVersionId;

				createFsr.header.pNext = &backendDesc.header;
				backendDesc.header.pNext = &versionDesc.header;
				versionDesc.header.pNext = state->hasVersionOverride ? &overrideDesc.header : nullptr;

				SehInfo seh{};
				const ffxReturnCode_t rc = ProtectedCreate(state->ffx.CreateContext, &eye.context, &createFsr.header, seh);
				if (seh.fault || rc != FFX_API_RETURN_OK || !eye.context) {
					LogMemorySnapshot(*state, index == 0 ? "eye0 create failed" : "eye1 create failed");
					if (seh.fault) {
						LogSehDetails("ffxCreateContext", seh);
					} else {
						spdlog::warn("fsr4 backend: ffxCreateContext (eye {}) failed with code {}", index, rc);
					}
					spdlog::warn("fsr4 backend: eye {} create params maxRender={}x{} maxUpscale={}x{} flags=0x{:X}",
						index, maxRenderW, maxRenderH, maxUpscaleW, maxUpscaleH, createFsr.flags);
					SetUnavailable(*state, seh.fault ? "an exception occurred while creating an FSR 4 context" : "FidelityFX rejected a per-eye FSR 4 context description");
					static_cast<void>(ReleaseViews(*state));
					return false;
				}
				eye.created = true;
			}

			// Query the exact provider version active on eye 0 and publish it for ImGui & logs.
			ffxQueryGetProviderVersion providerVersion{};
			providerVersion.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
			SehInfo seh{};
			const ffxReturnCode_t pvRc = ProtectedQuery(state->ffx.Query, &state->views[0].context, &providerVersion.header, seh);
			if (!seh.fault && pvRc == FFX_API_RETURN_OK && providerVersion.versionName && providerVersion.versionName[0] != '\0') {
				state->activeVersionName = providerVersion.versionName;
				SetText(state->caps.runtimeVersion, state->activeVersionName);
				SetText(state->caps.presetReported, state->activeVersionName);
			} else {
				state->activeVersionName = std::string(kDefaultVersion);
				SetText(state->caps.runtimeVersion, state->activeVersionName);
				SetText(state->caps.presetReported, "FSR4");
			}

			const char* bucket = "nativeaa";
			switch (a_config.quality) {
			case QualityMode::kQuality:
				bucket = "quality";
				break;
			case QualityMode::kBalanced:
				bucket = "balanced";
				break;
			case QualityMode::kPerformance:
				bucket = "performance";
				break;
			case QualityMode::kUltraPerformance:
				bucket = "ultraperformance";
				break;
			case QualityMode::kNativeAA:
			default:
				bucket = "nativeaa";
				break;
			}
			SetText(state->caps.bucketRequested, bucket);
			SetText(state->caps.bucketResolved, bucket);

			state->config = a_config;
			state->hasConfig = true;
			spdlog::info("fsr4 backend: created {} independent '{}' view(s), {}x{} in -> {}x{} out (hdr={}, invertedDepth={}, lowResMV={}, jitteredMV={})",
				a_viewCount,
				state->activeVersionName,
				a_config.renderWidth,
				a_config.renderHeight,
				a_config.outputWidth,
				a_config.outputHeight,
				a_config.hdr,
				a_config.invertedDepth,
				a_config.lowResMV,
				a_config.jitteredMV);
			return true;
		} catch (...) {
			SetUnavailable(*state, "a C++ exception occurred while creating FSR 4 views");
			static_cast<void>(ReleaseViews(*state));
			return false;
		}
	}

	std::pair<std::uint32_t, std::uint32_t> Fsr4D3D12InteropBackend::QueryRenderSize(
		std::uint32_t a_outputWidth,
		std::uint32_t a_outputHeight,
		QualityMode a_quality) const noexcept
	{
		if (a_outputWidth == 0 || a_outputHeight == 0 || !ValidQuality(a_quality)) {
			return { a_outputWidth, a_outputHeight };
		}
		const State* state = GetState(_state);
		if (state && state->ffx.Query && !state->views.empty() && state->views[0].created) {
			std::uint32_t w = a_outputWidth;
			std::uint32_t h = a_outputHeight;
			ffxQueryDescUpscaleGetRenderResolutionFromQualityMode q{};
			q.header.type = FFX_API_QUERY_DESC_TYPE_UPSCALE_GETRENDERRESOLUTIONFROMQUALITYMODE;
			q.displayWidth = a_outputWidth;
			q.displayHeight = a_outputHeight;
			q.qualityMode = ToFfxQuality(a_quality);
			q.pOutRenderWidth = &w;
			q.pOutRenderHeight = &h;

			SehInfo seh{};
			if (ProtectedQuery(state->ffx.Query, const_cast<ffxContext*>(&state->views[0].context), &q.header, seh) == FFX_API_RETURN_OK &&
				!seh.fault && w > 0 && h > 0) {
				return { w, h };
			}
		}

		// Fallback using the documented FSR scaling ratio.
		const float ratio = VendorScalingRatio(a_quality);
		if (ratio <= 1.0f) {
			return { a_outputWidth, a_outputHeight };
		}
		const auto w = static_cast<std::uint32_t>(static_cast<float>(a_outputWidth) / ratio + 0.5f);
		const auto h = static_cast<std::uint32_t>(static_cast<float>(a_outputHeight) / ratio + 0.5f);
		return { (std::max)(1u, w), (std::max)(1u, h) };
	}

	float Fsr4D3D12InteropBackend::RecommendedMipBias(
		std::uint32_t a_renderWidth,
		std::uint32_t a_outputWidth) const noexcept
	{
		if (a_renderWidth == 0 || a_outputWidth == 0) {
			return 0.0f;
		}
		return static_cast<float>(std::log2(static_cast<double>(a_renderWidth) / a_outputWidth) - 1.0);
	}

	std::uint32_t Fsr4D3D12InteropBackend::JitterPhaseCount(
		std::uint32_t a_renderWidth,
		std::uint32_t a_outputWidth) const noexcept
	{
		if (a_renderWidth == 0 || a_outputWidth == 0) {
			return 1u;
		}
		const State* state = GetState(_state);
		if (state && state->ffx.Query && !state->views.empty() && state->views[0].created) {
			std::int32_t phases = 0;
			ffxQueryDescUpscaleGetJitterPhaseCount q{};
			q.header.type = FFX_API_QUERY_DESC_TYPE_UPSCALE_GETJITTERPHASECOUNT;
			q.renderWidth = a_renderWidth;
			q.displayWidth = a_outputWidth;
			q.pOutPhaseCount = &phases;

			SehInfo seh{};
			if (ProtectedQuery(state->ffx.Query, const_cast<ffxContext*>(&state->views[0].context), &q.header, seh) == FFX_API_RETURN_OK &&
				!seh.fault && phases > 0) {
				return static_cast<std::uint32_t>(phases);
			}
		}

		const double ratio = static_cast<double>(a_outputWidth) / static_cast<double>(a_renderWidth);
		const auto phases = static_cast<std::uint32_t>(std::ceil(8.0 * ratio * ratio));
		return (std::max)(1u, phases);
	}

	void Fsr4D3D12InteropBackend::JitterOffset(
		std::uint32_t a_frameIndex,
		std::uint32_t a_phaseCount,
		float& a_outX,
		float& a_outY) const noexcept
	{
		a_outX = 0.0f;
		a_outY = 0.0f;
		if (a_phaseCount == 0) {
			return;
		}
		const State* state = GetState(_state);
		if (state && state->ffx.Query && !state->views.empty() && state->views[0].created) {
			float ffxX = 0.0f;
			float ffxY = 0.0f;
			ffxQueryDescUpscaleGetJitterOffset q{};
			q.header.type = FFX_API_QUERY_DESC_TYPE_UPSCALE_GETJITTEROFFSET;
			q.index = static_cast<std::int32_t>(a_frameIndex);
			q.phaseCount = static_cast<std::int32_t>(a_phaseCount);
			q.pOutX = &ffxX;
			q.pOutY = &ffxY;

			SehInfo seh{};
			if (ProtectedQuery(state->ffx.Query, const_cast<ffxContext*>(&state->views[0].context), &q.header, seh) == FFX_API_RETURN_OK &&
				!seh.fault) {
				// Match FO4VR's engine-facing canonical seam sign (verified in FidelityFxD3D11.cpp).
				a_outX = -ffxX;
				a_outY = -ffxY;
				return;
			}
		}

		// Halton(2, 3) fallback matching FSR's documented sequence.
		auto halton = [](std::int32_t a_index, std::int32_t a_base) noexcept {
			float f = 1.0f;
			float result = 0.0f;
			std::int32_t current = a_index;
			while (current > 0) {
				f /= static_cast<float>(a_base);
				result += f * static_cast<float>(current % a_base);
				current /= a_base;
			}
			return result;
		};
		const std::int32_t idx = static_cast<std::int32_t>(a_frameIndex % a_phaseCount) + 1;
		a_outX = -(halton(idx, 2) - 0.5f);
		a_outY = -(halton(idx, 3) - 0.5f);
	}

	bool Fsr4D3D12InteropBackend::Evaluate(
		ID3D11DeviceContext* a_immediate,
		const EyeView& a_view) noexcept
	{
		State* state = GetState(_state);
		if (!state || !state->caps.available || state->quarantined || !state->hasConfig || !a_immediate ||
			a_immediate != state->d3d11Context.Get() || a_view.index >= state->views.size() ||
			!state->views[a_view.index].created || !ContextBelongsTo(a_immediate, state->d3d11Device.Get())) {
			spdlog::warn("fsr4 backend: Evaluate declined before matching Initialize and CreateViews");
			return false;
		}

		const Config& config = state->config;
		if (!a_view.color || !a_view.depth || !a_view.motionVectors || !a_view.output ||
			!IsBackendAutoExposureContract(config, a_view.exposure) ||
			!ExactRect(a_view.colorRect, config.renderWidth, config.renderHeight) ||
			!ExactRect(a_view.depthRect, config.renderWidth, config.renderHeight) ||
			!ExactRect(a_view.mvRect, config.renderWidth, config.renderHeight) ||
			!ExactRect(a_view.outputRect, config.outputWidth, config.outputHeight) ||
			!std::isfinite(a_view.jitterX) || !std::isfinite(a_view.jitterY) ||
			!std::isfinite(a_view.mvScaleX) || !std::isfinite(a_view.mvScaleY) ||
			!std::isfinite(a_view.frameTimeDeltaMs) || a_view.frameTimeDeltaMs < 0.0f ||
			!std::isfinite(a_view.cameraNear) || !std::isfinite(a_view.cameraFar) ||
			!std::isfinite(a_view.cameraFovAngleVertical) || !std::isfinite(a_view.viewSpaceToMetersFactor) ||
			!(a_view.cameraNear > 0.0f) || !(a_view.cameraFar > a_view.cameraNear) ||
			!(a_view.cameraFovAngleVertical > 0.0f) ||
			!(a_view.cameraFovAngleVertical < 3.14159265358979323846f) ||
			!(a_view.viewSpaceToMetersFactor > 0.0f)) {
			spdlog::warn("fsr4 backend: Evaluate declined an incomplete or inconsistent per-eye contract");
			return false;
		}

		D3D11_TEXTURE2D_DESC colorDesc{};
		D3D11_TEXTURE2D_DESC depthDesc{};
		D3D11_TEXTURE2D_DESC motionDesc{};
		D3D11_TEXTURE2D_DESC outputDesc{};
		if (!Describe(a_view.color, colorDesc) || !Describe(a_view.depth, depthDesc) ||
			!Describe(a_view.motionVectors, motionDesc) || !Describe(a_view.output, outputDesc) ||
			!IsPlainTexture(colorDesc) || !IsPlainTexture(depthDesc) ||
			!IsPlainTexture(motionDesc) || !IsPlainTexture(outputDesc) ||
			colorDesc.Width != config.renderWidth || colorDesc.Height != config.renderHeight ||
			depthDesc.Width != config.renderWidth || depthDesc.Height != config.renderHeight ||
			motionDesc.Width != config.renderWidth || motionDesc.Height != config.renderHeight ||
			outputDesc.Width != config.outputWidth || outputDesc.Height != config.outputHeight ||
			colorDesc.Format != DXGI_FORMAT_R11G11B10_FLOAT ||
			depthDesc.Format != DXGI_FORMAT_R32_FLOAT ||
			motionDesc.Format != DXGI_FORMAT_R16G16_FLOAT ||
			outputDesc.Format != DXGI_FORMAT_R11G11B10_FLOAT) {
			spdlog::warn("fsr4 backend: Evaluate declined incompatible D3D11 resource descriptors");
			return false;
		}

		EyeViewState& eye = state->views[a_view.index];
		const bool hasExternalReactive = a_view.reactiveMask != nullptr;
		const bool wantAutoReactive = !hasExternalReactive && AutoReactiveMaskEnabled();

		// 1. Copy/sanitize color + build reactive mask on DX11 into this eye's shared interop textures.
		if (!RunPrepPass(*state, a_immediate, a_view.color, eye, wantAutoReactive)) {
			a_immediate->CopyResource(eye.color.d3d11.Get(), a_view.color);
		}
		if (hasExternalReactive) {
			a_immediate->CopyResource(eye.reactiveMask.d3d11.Get(), a_view.reactiveMask);
		}
		a_immediate->CopyResource(eye.depth.d3d11.Get(), a_view.depth);
		a_immediate->CopyResource(eye.motionVectors.d3d11.Get(), a_view.motionVectors);

		// 2. GPU-only DX11 -> DX12 handoff.
		const std::uint64_t toDx12Val = ++state->dx11ToDx12Value;
		if (FAILED(state->d3d11Context4->Signal(state->dx11ToDx12Fence11.Get(), toDx12Val))) {
			spdlog::warn("fsr4 backend: ID3D11DeviceContext4::Signal failed");
			return false;
		}
		if (FAILED(state->d3d12Queue->Wait(state->dx11ToDx12Fence12.Get(), toDx12Val))) {
			spdlog::warn("fsr4 backend: ID3D12CommandQueue::Wait failed");
			return false;
		}

		// 3. Reclaim ring slot (CPU wait only if GPU is still executing that old slot).
		CommandSlot& slot = eye.slots[eye.slotIndex];
		if (!WaitFenceCpu(state->dx12ToDx11Fence12.Get(), state->cpuWaitEvent, slot.fenceValue, 2000)) {
			spdlog::warn("fsr4 backend: timed out waiting to reclaim DX12 command allocator slot {} for eye {}", eye.slotIndex, a_view.index);
			return false;
		}
		if (FAILED(slot.allocator->Reset()) || FAILED(slot.cmdList->Reset(slot.allocator.Get(), nullptr))) {
			spdlog::warn("fsr4 backend: failed to reset DX12 command allocator/list for eye {}", a_view.index);
			return false;
		}

		// 4. Record FSR 4.1.2 dispatch. All shared interop resources enter and exit in COMMON.
		ffxDispatchDescUpscale dispatch{};
		dispatch.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
		dispatch.commandList = slot.cmdList.Get();
		dispatch.color = ffxApiGetResourceDX12(eye.color.d3d12.Get(), FFX_API_RESOURCE_STATE_COMMON);
		dispatch.depth = ffxApiGetResourceDX12(eye.depth.d3d12.Get(), FFX_API_RESOURCE_STATE_COMMON);
		dispatch.motionVectors = ffxApiGetResourceDX12(eye.motionVectors.d3d12.Get(), FFX_API_RESOURCE_STATE_COMMON);
		dispatch.exposure = ffxApiGetResourceDX12(nullptr, FFX_API_RESOURCE_STATE_COMMON);
		dispatch.reactive = ffxApiGetResourceDX12(
			(hasExternalReactive || (wantAutoReactive && state->prep.ready)) ? eye.reactiveMask.d3d12.Get() : nullptr,
			FFX_API_RESOURCE_STATE_COMMON);
		dispatch.transparencyAndComposition = ffxApiGetResourceDX12(nullptr, FFX_API_RESOURCE_STATE_COMMON);
		dispatch.output = ffxApiGetResourceDX12(eye.output.d3d12.Get(), FFX_API_RESOURCE_STATE_COMMON);
		// FO4VR projection translation and FSR documented jitter have opposite signs.
		dispatch.jitterOffset = { -a_view.jitterX, -a_view.jitterY };
		dispatch.motionVectorScale = { a_view.mvScaleX, a_view.mvScaleY };
		dispatch.renderSize = { config.renderWidth, config.renderHeight };
		dispatch.upscaleSize = { config.outputWidth, config.outputHeight };
		// Plugin's own RCAS pass owns sharpening at the TemporalAA seam.
		dispatch.enableSharpening = false;
		dispatch.sharpness = 0.0f;
		dispatch.frameTimeDelta = a_view.frameTimeDeltaMs;
		dispatch.preExposure = (std::max)(config.preExposure, 1e-4f);
		dispatch.reset = a_view.resetHistory;
		dispatch.cameraNear = a_view.cameraNear;
		dispatch.cameraFar = a_view.cameraFar;
		dispatch.cameraFovAngleVertical = a_view.cameraFovAngleVertical;
		dispatch.viewSpaceToMetersFactor = a_view.viewSpaceToMetersFactor;
		dispatch.flags = 0;

		SehInfo seh{};
		const ffxReturnCode_t rc = ProtectedDispatch(state->ffx.Dispatch, &eye.context, &dispatch.header, seh);
		if (seh.fault || rc != FFX_API_RETURN_OK) {
			static_cast<void>(slot.cmdList->Close());
			if (seh.fault) {
				LogSehDetails("ffxDispatch", seh);
				state->quarantined = true;
				SetUnavailable(*state, "a structured exception occurred during FSR 4.1.2 dispatch");
				spdlog::warn("fsr4 backend: structured exception quarantined the backend");
			} else {
				spdlog::warn("fsr4 backend: ffxDispatch (eye {}) failed with code {}", a_view.index, rc);
			}
			return false;
		}

		if (FAILED(slot.cmdList->Close())) {
			spdlog::warn("fsr4 backend: ID3D12GraphicsCommandList::Close failed for eye {}", a_view.index);
			return false;
		}
		ID3D12CommandList* lists[1] = { slot.cmdList.Get() };
		state->d3d12Queue->ExecuteCommandLists(1, lists);

		// 5. GPU-only DX12 -> DX11 handoff.
		const std::uint64_t toDx11Val = ++state->dx12ToDx11Value;
		if (FAILED(state->d3d12Queue->Signal(state->dx12ToDx11Fence12.Get(), toDx11Val))) {
			spdlog::warn("fsr4 backend: ID3D12CommandQueue::Signal failed");
			return false;
		}
		slot.fenceValue = toDx11Val;
		eye.slotIndex = (eye.slotIndex + 1u) % kRingSize;

		if (FAILED(state->d3d11Context4->Wait(state->dx12ToDx11Fence11.Get(), toDx11Val))) {
			spdlog::warn("fsr4 backend: ID3D11DeviceContext4::Wait failed");
			return false;
		}

		// 6. Copy reconstructed output back to caller's zero-origin DX11 output texture.
		a_immediate->CopyResource(a_view.output, eye.output.d3d11.Get());
		return true;
	}

	bool Fsr4D3D12InteropBackend::DestroyViews() noexcept
	{
		State* state = GetState(_state);
		return !state || ReleaseViews(*state);
	}

	bool Fsr4D3D12InteropBackend::Shutdown() noexcept
	{
		State* state = GetState(_state);
		if (!state) {
			return true;
		}
		if (!ReleaseViews(*state)) {
			spdlog::warn("fsr4 backend: shutdown retained unsafe live state for a later retry");
			return false;
		}
		if (state->cpuWaitEvent) {
			::CloseHandle(state->cpuWaitEvent);
			state->cpuWaitEvent = nullptr;
		}
		// Intentionally do not FreeLibrary loader/upscaler DLLs while any driver thread may
		// still hold internal references; process unload cleans them up safely.
		delete state;
		_state = nullptr;
		spdlog::info("fsr4 backend: shut down");
		return true;
	}
}
