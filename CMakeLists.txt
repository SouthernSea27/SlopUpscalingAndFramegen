cmake_minimum_required(VERSION 3.21)

set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/VERSION")
file(READ "${CMAKE_SOURCE_DIR}/VERSION" FSR4_VERSION_RAW)
string(STRIP "${FSR4_VERSION_RAW}" FSR4_VERSION_STRING)
if(NOT FSR4_VERSION_STRING MATCHES "^([0-9]+)\\.([0-9]+)\\.([0-9]+)$")
	message(FATAL_ERROR "Invalid VERSION '${FSR4_VERSION_STRING}' (expected MAJOR.MINOR.PATCH)")
endif()
set(FSR4_VERSION_MAJOR "${CMAKE_MATCH_1}")
set(FSR4_VERSION_MINOR "${CMAKE_MATCH_2}")
set(FSR4_VERSION_PATCH "${CMAKE_MATCH_3}")

project(FSR4Standalone VERSION ${FSR4_VERSION_STRING} LANGUAGES CXX)

configure_file("${CMAKE_SOURCE_DIR}/src/version.rc.in" "${CMAKE_BINARY_DIR}/version.rc" @ONLY)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL")
set(BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(ENABLE_SKYRIM_VR OFF CACHE BOOL "" FORCE)

# CommonLibSSE-NG: reuse the local checkout if present, otherwise fetch the pinned commit.
set(COMMONLIB_DIR "C:/dev/FSR4_Skyrim/extern/CommonLibSSE-NG" CACHE PATH "Local CommonLibSSE-NG")
if(EXISTS "${COMMONLIB_DIR}/CMakeLists.txt")
	message(STATUS "Using CommonLibSSE-NG at ${COMMONLIB_DIR}")
	add_subdirectory("${COMMONLIB_DIR}" CommonLibSSE EXCLUDE_FROM_ALL)
else()
	include(FetchContent)
	FetchContent_Declare(CommonLibSSE
		GIT_REPOSITORY https://github.com/CharmedBaryon/CommonLibSSE-NG.git
		GIT_TAG b93280e832f263dbef44e44cbe2936622a02f91a)
	FetchContent_MakeAvailable(CommonLibSSE)
endif()

find_path(DETOURS_INCLUDE_DIR detours/detours.h REQUIRED)
find_library(DETOURS_LIBRARY detours REQUIRED)

add_library(${PROJECT_NAME} SHARED
	src/main.cpp
	src/Config.cpp
	src/Hotkeys.cpp
	src/Menu.cpp
	src/OptiScalerMenu.cpp
	src/Ffx.cpp
	src/Interop.cpp
	src/SwapChain.cpp
	src/Upscaler.cpp
	src/Spoof.cpp
	src/BackendFsr.cpp
	src/BackendXess.cpp
	src/BackendStreamline.cpp
	src/NeuralRendering.cpp
	src/Overlay.cpp
	src/Diagnostics.cpp
	src/EnbBridge.cpp
	src/OptiScalerBridge.cpp
	src/OptiScalerIni.cpp
	"${CMAKE_BINARY_DIR}/version.rc"
)

target_precompile_headers(${PROJECT_NAME} PRIVATE include/PCH.h)
target_include_directories(${PROJECT_NAME} PRIVATE include src extern extern/xess extern/streamline/include extern/streamline/ngx "${DETOURS_INCLUDE_DIR}")
target_compile_definitions(${PROJECT_NAME} PRIVATE
	SKYRIM UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN _WINDOWS
	FSR4_VERSION_MAJOR=${FSR4_VERSION_MAJOR}
	FSR4_VERSION_MINOR=${FSR4_VERSION_MINOR}
	FSR4_VERSION_PATCH=${FSR4_VERSION_PATCH}
	FSR4_VERSION_STRING="${FSR4_VERSION_STRING}"
)
target_compile_options(${PROJECT_NAME} PRIVATE /MP /W4 /permissive- /Zc:preprocessor /Zc:__cplusplus /utf-8 /wd4200 /wd4100 /wd4324 /wd4996)

set(FFX_BIN "${CMAKE_SOURCE_DIR}/extern/FidelityFX/bin")
target_link_libraries(${PROJECT_NAME} PRIVATE
	CommonLibSSE::CommonLibSSE
	"${DETOURS_LIBRARY}"
	"${FFX_BIN}/amd_fidelityfx_loader_dx12.lib"
	d3d11.lib d3d12.lib dxgi.lib dxguid.lib d3dcompiler.lib version.lib delayimp.lib runtimeobject.lib psapi.lib shell32.lib)
# The AMD loader is loaded from Data/SKSE/Plugins/FSR4Standalone/ by Ffx::Load() before first use.
# d3d11 is delay-loaded so a d3d11.dll wrapper (ENB) is never touched while SKSE loads plugins.
target_link_options(${PROJECT_NAME} PRIVATE "/DELAYLOAD:amd_fidelityfx_loader_dx12.dll" "/DELAYLOAD:d3d11.dll" "$<$<CONFIG:RelWithDebInfo>:/OPT:REF;/OPT:ICF>")
