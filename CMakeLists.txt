cmake_minimum_required(VERSION 3.25)
project(FFXIVFrameGen LANGUAGES C CXX RC)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT WIN32)
	message(FATAL_ERROR "FFXIVFrameGen is a Windows x64 ReShade add-on.")
endif()

add_library(FFXIVFrameGen SHARED
	src/addon.cpp
	src/camera_provider.cpp
	src/composition_surface.cpp
	src/config.cpp
	src/d3d12_device.cpp
	src/dlssg_host.cpp
	src/environment.cpp
	src/external_fg.cpp
	src/inprocess_fg.cpp
	src/interop.cpp
	src/log.cpp
	src/ngx_dlssg.cpp
	src/nr_bridge.cpp
	src/overlay.cpp
	src/overlay_window.cpp
	src/presentation_owner.cpp
	src/version.rc
)

add_library(minhook STATIC
	third_party/dlss5-bridge/src/minhook.c
)
target_include_directories(minhook PUBLIC
	${CMAKE_CURRENT_SOURCE_DIR}/third_party/dlss5-bridge/src/minhook/include
)
target_include_directories(minhook PRIVATE
	${CMAKE_CURRENT_SOURCE_DIR}/third_party/dlss5-bridge/src/minhook/src
)

# The bridge fork, always built from the vendored source and placed where the
# add-on looks for it. Same options as third_party/dlss5-bridge/src/build.cmd.
add_library(FFXIVFrameGenBridge SHARED
	third_party/dlss5-bridge/src/dlss5-bridge.cpp
	third_party/dlss5-bridge/src/version.rc
)
target_include_directories(FFXIVFrameGenBridge PRIVATE
	${CMAKE_CURRENT_SOURCE_DIR}/third_party/dlss5-bridge/src/reshade
)
target_compile_options(FFXIVFrameGenBridge PRIVATE $<$<COMPILE_LANGUAGE:CXX>:/W4 /EHsc>)
target_link_libraries(FFXIVFrameGenBridge PRIVATE user32 advapi32 bcrypt)
set_target_properties(FFXIVFrameGenBridge PROPERTIES
	CXX_STANDARD 17
	MSVC_RUNTIME_LIBRARY "MultiThreaded"
	PREFIX ""
	OUTPUT_NAME "dlss5-bridge"
	SUFFIX ".addon64"
	RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/addon/$<CONFIG>/runtime"
	ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bridge"
)

target_include_directories(FFXIVFrameGen PRIVATE
	${CMAKE_CURRENT_SOURCE_DIR}/include
	${CMAKE_CURRENT_SOURCE_DIR}/third_party/reshade/include
	${CMAKE_CURRENT_SOURCE_DIR}/third_party/imgui
	${CMAKE_CURRENT_SOURCE_DIR}/third_party/streamline
	${CMAKE_CURRENT_SOURCE_DIR}/third_party/ngx
	${CMAKE_CURRENT_SOURCE_DIR}/third_party/dlss5-bridge/src
)

target_compile_definitions(FFXIVFrameGen PRIVATE
	UNICODE
	_UNICODE
	NOMINMAX
	WIN32_LEAN_AND_MEAN
)

target_compile_options(FFXIVFrameGen PRIVATE
	/utf-8
	/permissive-
	/W4
	/EHsc
)

target_link_libraries(FFXIVFrameGen PRIVATE
	minhook
	d3d11
	d3d12
	dxgi
	dxguid
	dcomp
	version
	psapi
	bcrypt
	advapi32
)

set_target_properties(FFXIVFrameGen PROPERTIES
	PREFIX ""
	OUTPUT_NAME "FFXIVFrameGen"
	SUFFIX ".addon64"
	RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/addon"
	ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/addon"
)

add_executable(FFXIVFrameGenPureLogicTests
	tests/pure_logic_tests.cpp
)
target_include_directories(FFXIVFrameGenPureLogicTests PRIVATE
	${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_compile_options(FFXIVFrameGenPureLogicTests PRIVATE /utf-8 /permissive- /W4 /EHsc)
set_target_properties(FFXIVFrameGenPureLogicTests PROPERTIES
	OUTPUT_NAME "pure_logic_tests"
	RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/tools"
)

add_executable(FFXIVFrameGenTestHost
	tools/test_host.cpp
)
target_compile_definitions(FFXIVFrameGenTestHost PRIVATE
	UNICODE
	_UNICODE
	NOMINMAX
	WIN32_LEAN_AND_MEAN
)
target_compile_options(FFXIVFrameGenTestHost PRIVATE /utf-8 /permissive- /W4 /EHsc)
target_link_libraries(FFXIVFrameGenTestHost PRIVATE d3d11 dxgi user32)
set_target_properties(FFXIVFrameGenTestHost PROPERTIES
	OUTPUT_NAME "ffxiv_dx11"
	RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/testhost"
)

add_executable(FFXIVFrameGenStreamlineProbe
	tools/streamline_probe.cpp
)
target_include_directories(FFXIVFrameGenStreamlineProbe PRIVATE
	${CMAKE_CURRENT_SOURCE_DIR}/third_party/streamline
)
target_compile_definitions(FFXIVFrameGenStreamlineProbe PRIVATE
	UNICODE
	_UNICODE
	NOMINMAX
	WIN32_LEAN_AND_MEAN
)
target_compile_options(FFXIVFrameGenStreamlineProbe PRIVATE /utf-8 /permissive- /W4 /EHsc)
target_link_libraries(FFXIVFrameGenStreamlineProbe PRIVATE d3d12 dxgi)
set_target_properties(FFXIVFrameGenStreamlineProbe PROPERTIES
	OUTPUT_NAME "streamline_probe"
	RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/tools"
)

add_executable(FFXIVFrameGenWorkerProbe
	tools/worker_probe.cpp
	src/dlssg_host.cpp
	src/log.cpp
)
target_include_directories(FFXIVFrameGenWorkerProbe PRIVATE
	${CMAKE_CURRENT_SOURCE_DIR}/include
	${CMAKE_CURRENT_SOURCE_DIR}/third_party/streamline
	${CMAKE_CURRENT_SOURCE_DIR}/third_party/ngx
)
target_compile_definitions(FFXIVFrameGenWorkerProbe PRIVATE
	UNICODE
	_UNICODE
	NOMINMAX
	WIN32_LEAN_AND_MEAN
)
target_compile_options(FFXIVFrameGenWorkerProbe PRIVATE /utf-8 /permissive- /W4 /EHsc)
target_link_libraries(FFXIVFrameGenWorkerProbe PRIVATE minhook d3d12 dxgi user32 advapi32)
set_target_properties(FFXIVFrameGenWorkerProbe PROPERTIES
	OUTPUT_NAME "worker_probe"
	RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/tools"
)

add_executable(FFXIVFrameGenIpcClientProbe
	tools/ipc_client_probe.cpp
)
target_include_directories(FFXIVFrameGenIpcClientProbe PRIVATE
	${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_compile_definitions(FFXIVFrameGenIpcClientProbe PRIVATE
	UNICODE
	_UNICODE
	NOMINMAX
	WIN32_LEAN_AND_MEAN
)
target_compile_options(FFXIVFrameGenIpcClientProbe PRIVATE /utf-8 /permissive- /W4 /EHsc)
target_link_libraries(FFXIVFrameGenIpcClientProbe PRIVATE d3d11 dxgi user32)
set_target_properties(FFXIVFrameGenIpcClientProbe PROPERTIES
	OUTPUT_NAME "ipc_client_probe"
	RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/tools"
)
