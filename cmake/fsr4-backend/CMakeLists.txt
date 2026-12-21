# Fsr4D3D12Interop.cpp owns an SEH boundary around FidelityFX API 2.4.0 calls.
# This subdirectory gives the translation unit a directory-scoped CMAKE_CXX_FLAGS
# snapshot with /EHsc removed before /EHa is selected, avoiding D9025 under /WX.

set(_UPSCALER_ROOT "${CMAKE_CURRENT_LIST_DIR}/../..")
set(_UPSCALER_FSR4_SOURCE "${_UPSCALER_ROOT}/src/Upscaler/Backend/Fsr4D3D12Interop.cpp")
set(_UPSCALER_FSR4_HEADER "${_UPSCALER_ROOT}/src/Upscaler/Backend/Fsr4D3D12Interop.h")

if(MSVC)
	string(REGEX REPLACE "(^|[ \t])/EHsc([ \t]|$)" " " CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS}")
endif()

add_library(upscaler_fsr4_backend STATIC ${_UPSCALER_FSR4_HEADER} ${_UPSCALER_FSR4_SOURCE})
target_compile_features(upscaler_fsr4_backend PRIVATE cxx_std_23)
target_include_directories(upscaler_fsr4_backend
	PUBLIC "${_UPSCALER_ROOT}/src"
	PRIVATE
		"${_UPSCALER_ROOT}/external/ffx-api/api/include"
		"${_UPSCALER_ROOT}/external/ffx-api/upscalers/include"
)
target_link_libraries(upscaler_fsr4_backend
	PUBLIC
		spdlog::spdlog
		d3d11.lib
		d3d12.lib
		dxgi.lib
		d3dcompiler.lib
)
if(MSVC)
	target_compile_options(upscaler_fsr4_backend PRIVATE /EHa /W4 /WX)
endif()
