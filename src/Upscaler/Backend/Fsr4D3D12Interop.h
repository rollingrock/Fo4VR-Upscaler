#pragma once

#include "Upscaler/Backend/IBackend.h"

#include <cstdint>
#include <filesystem>
#include <string_view>
#include <utility>

#ifndef WIN32_LEAN_AND_MEAN
#	define WIN32_LEAN_AND_MEAN
#endif
#include <d3d11.h>

namespace Upscaler::Backend
{
	// Native FSR 4.1.2 backend via a headless DX11-to-DX12 interop bridge and
	// AMD FidelityFX SDK 2.4.0 (amd_fidelityfx_loader_dx12.dll +
	// amd_fidelityfx_upscaler_dx12.dll).
	//
	// Invariants:
	// - Each eye owns an independent ffxContext, shared NT-handle interop textures,
	//   and a ring of 3 DX12 command allocator/list pairs.
	// - Cross-API synchronization uses GPU-side shared fences (ID3D11Fence / ID3D12Fence);
	//   the CPU waits only when reclaiming an in-flight ring slot or during teardown/resize.
	// - Caps::supportsSubrects is permanently false: Evaluate receives zero-origin per-eye
	//   intermediates from the stage layer.
	// - Caps::ownsSharpening is false: the plugin's own RCAS pass at the TemporalAA seam
	//   owns sharpening so live slider changes never recreate FSR contexts.
	// - FidelityFX DLLs are loaded explicitly by full path from runtimeDir.
	class Fsr4D3D12InteropBackend final : public IBackend
	{
	public:
		~Fsr4D3D12InteropBackend() override;

		[[nodiscard]] std::string_view Name() const noexcept override;
		[[nodiscard]] Caps Probe(ID3D11Device* a_device) const noexcept override;

		[[nodiscard]] bool Initialize(
			ID3D11Device* a_device,
			ID3D11DeviceContext* a_immediate,
			const std::filesystem::path& a_runtimeDir) noexcept override;

		[[nodiscard]] bool CreateViews(
			const Config& a_config,
			std::uint32_t a_viewCount) noexcept override;

		[[nodiscard]] std::pair<std::uint32_t, std::uint32_t> QueryRenderSize(
			std::uint32_t a_outputWidth,
			std::uint32_t a_outputHeight,
			QualityMode a_quality) const noexcept override;

		[[nodiscard]] float RecommendedMipBias(
			std::uint32_t a_renderWidth,
			std::uint32_t a_outputWidth) const noexcept override;

		[[nodiscard]] std::uint32_t JitterPhaseCount(
			std::uint32_t a_renderWidth,
			std::uint32_t a_outputWidth) const noexcept override;

		void JitterOffset(
			std::uint32_t a_frameIndex,
			std::uint32_t a_phaseCount,
			float& a_outX,
			float& a_outY) const noexcept override;

		[[nodiscard]] bool Evaluate(
			ID3D11DeviceContext* a_immediate,
			const EyeView& a_view) noexcept override;

		[[nodiscard]] bool DestroyViews() noexcept override;
		bool Shutdown() noexcept override;

		// Optional live control for the built-in HDR-spike reactive mask pass when no
		// explicit EyeView::reactiveMask texture is supplied by the stage layer.
		static void SetAutoReactiveMaskEnabled(bool a_enabled) noexcept;
		[[nodiscard]] static bool AutoReactiveMaskEnabled() noexcept;

	private:
		void* _state = nullptr;
	};
}
