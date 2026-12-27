cmake_minimum_required(VERSION 3.25)
project(FreeflowCombat VERSION 1.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# CommonLibSSE-NG is built from a source checkout (alandtse/CommonLibSSE-NG, commit 6ef06fb); its dependencies come from
# vcpkg (vcpkg.json). Default location: a sibling folder of this one. See BUILDING.md.
set(COMMONLIB_DIR "${CMAKE_SOURCE_DIR}/../CommonLibSSE-NG" CACHE PATH "CommonLibSSE-NG source checkout")
# Optional shortcut: a finished build folder that holds CommonLibSSE/CommonLibSSE.lib and vcpkg_installed. Nothing of CommonLib is compiled then.
set(COMMONLIB_BUILD "" CACHE PATH "Existing CommonLibSSE-NG build folder")
if(NOT EXISTS "${COMMONLIB_DIR}/CMakeLists.txt")
	message(FATAL_ERROR "CommonLibSSE-NG not found at '${COMMONLIB_DIR}'. Set COMMONLIB_DIR (see BUILDING.md).")
endif()

file(GLOB_RECURSE TPC_SOURCES CONFIGURE_DEPENDS src/*.cpp)
add_library(FreeflowCombat SHARED ${TPC_SOURCES})
target_precompile_headers(FreeflowCombat PRIVATE src/pch.h)
target_include_directories(FreeflowCombat PRIVATE src extern)
target_compile_definitions(FreeflowCombat PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE)

# One DLL for Special Edition 1.5.97 and Anniversary Edition 1.6/1.7
if(COMMONLIB_BUILD)
	set(VCPKG_DIR "${COMMONLIB_BUILD}/vcpkg_installed/x64-windows-static-md")
	target_include_directories(FreeflowCombat PRIVATE "${COMMONLIB_DIR}/include" "${COMMONLIB_DIR}/extern/openvr/headers")
	target_include_directories(FreeflowCombat SYSTEM PRIVATE "${VCPKG_DIR}/include" "${VCPKG_DIR}/include/directxtk")
	target_compile_definitions(FreeflowCombat PRIVATE ENABLE_SKYRIM_AE=1 ENABLE_SKYRIM_SE=1 HAS_SKYRIM_MULTI_TARGETING=1 SKSE_SUPPORT_PATCH_SAFETY=1
		SPDLOG_COMPILED_LIB SPDLOG_FMT_EXTERNAL USING_XINPUT WINVER=0x0601 _WIN32_WINNT=0x0601)
	target_link_libraries(FreeflowCombat PRIVATE "${COMMONLIB_BUILD}/CommonLibSSE/CommonLibSSE.lib" "${VCPKG_DIR}/lib/spdlog.lib" "${VCPKG_DIR}/lib/fmt.lib"
		advapi32 bcrypt d3d11 d3dcompiler dbghelp dxgi ole32 version user32)
	set(_targets FreeflowCombat)
else()
	set(BUILD_TESTS OFF CACHE BOOL "" FORCE)
	set(ENABLE_SKYRIM_SE ON CACHE BOOL "" FORCE)
	set(ENABLE_SKYRIM_AE ON CACHE BOOL "" FORCE)
	set(ENABLE_SKYRIM_VR OFF CACHE BOOL "" FORCE)
	add_subdirectory("${COMMONLIB_DIR}" CommonLibSSE EXCLUDE_FROM_ALL)
	target_link_libraries(FreeflowCombat PRIVATE CommonLibSSE::CommonLibSSE bcrypt user32 version)
	set(_targets FreeflowCombat CommonLibSSE)
endif()

target_compile_options(FreeflowCombat PRIVATE
	/permissive- /EHsc /bigobj /utf-8 /Zc:preprocessor
	-Wno-overloaded-virtual -Wno-delete-non-abstract-non-virtual-dtor -Wno-inconsistent-missing-override
	-Wno-reinterpret-base-class -Wno-nonportable-include-path -Wno-deprecated-copy-with-user-provided-copy
	-Wno-invalid-offsetof -Wno-switch -Wno-unused-command-line-argument -Wno-deprecated-volatile
	-Wno-unused-private-field -Wno-unused-parameter -Wno-unused-function -Wno-microsoft-include)

# Keep the build machine's folder names out of the binary: file names that logging puts into it become relative
get_filename_component(_src_parent "${CMAKE_SOURCE_DIR}" DIRECTORY)
get_filename_component(_cl_parent "${COMMONLIB_DIR}" ABSOLUTE)
get_filename_component(_cl_parent "${_cl_parent}" DIRECTORY)
foreach(_p "${_src_parent}" "${_cl_parent}")
	file(TO_NATIVE_PATH "${_p}/" _native)
	foreach(_t ${_targets})
		target_compile_options(${_t} PRIVATE "/clang:-ffile-prefix-map=${_p}/=" "/clang:-ffile-prefix-map=${_native}=")
	endforeach()
endforeach()
target_link_options(FreeflowCombat PRIVATE "/PDBALTPATH:%_PDB%")
