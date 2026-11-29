# ARMSX2 Switch application

add_executable(armsx2
	main.cpp
	HorizonCores.cpp
	HorizonHost.cpp
	HorizonUpdater.cpp
	HorizonUsbStorage.cpp
	HorizonException.cpp
	HorizonExceptionEntry.S
)

# Self-updater: the CI workflow publishes each build as a GitHub release asset and passes these.
# Local builds leave ARMSX2_BUILD_SHA empty, so they only check for updates on request.
set(ARMSX2_BUILD_SHA "" CACHE STRING "Commit this build was made from (used by the updater)")
set(ARMSX2_UPDATE_REPO "berlint-hub/Yadokari" CACHE STRING "GitHub repository (owner/name) the updater downloads from")
set(ARMSX2_UPDATE_TAG "nightly" CACHE STRING "Release tag (update channel) the updater follows")
set_source_files_properties(HorizonUpdater.cpp PROPERTIES COMPILE_DEFINITIONS
	"ARMSX2_BUILD_SHA=\"${ARMSX2_BUILD_SHA}\";ARMSX2_UPDATE_REPO=\"${ARMSX2_UPDATE_REPO}\";ARMSX2_UPDATE_TAG=\"${ARMSX2_UPDATE_TAG}\"")

include("${CMAKE_CURRENT_SOURCE_DIR}/../cmake/UsbHsFs.cmake")

set_source_files_properties(HorizonCores.cpp HorizonException.cpp HorizonExceptionEntry.S
	PROPERTIES COMPILE_OPTIONS "-fno-lto")

target_include_directories(armsx2 PRIVATE ${CMAKE_SOURCE_DIR})

# HorizonCores intercepts every thread creation and affinity syscall across ARMSX2, PCSX2,
# libnx newlib, libusbhsfs, Mesa/NXVK, and curl so all auxiliary threads are born directly
# on Core 3 (mask 0x8) and never disturb dedicated Cores 0 (EE), 1 (MTVU), or 2 (MTGS).
target_link_options(armsx2 PRIVATE
	"-Wl,--wrap=pthread_create"
	"-Wl,--wrap=threadCreate"
	"-Wl,--wrap=svcSetThreadCoreMask"
	"-Wl,--wrap=threadClose"
)

set(ARMSX2_CORE_LINK_TARGETS PCSX2)
if(TARGET PCSX2_LTO)
	list(APPEND ARMSX2_CORE_LINK_TARGETS PCSX2_LTO)
endif()

target_link_libraries(armsx2 PRIVATE
	-Wl,--start-group
	${ARMSX2_CORE_LINK_TARGETS}
	PCSX2_FLAGS
	-Wl,--end-group
	# Must precede the toolchain's -lnx
	usbhsfs
	curl # HorizonUpdater (libnx TLS backend)
)
if(USE_DK3D)
	target_link_libraries(armsx2 PRIVATE deko3d)
endif()

if(USE_VULKAN OR USE_OPENGL)
	find_package(PkgConfig REQUIRED)
	if(USE_OPENGL)
		pkg_check_modules(NXVK REQUIRED nxvk-gl)
	else()
		pkg_check_modules(NXVK REQUIRED nxvk)
	endif()

	# newlib shims required by NXVK.
	target_sources(armsx2 PRIVATE nvk_compat.cpp)
	target_include_directories(armsx2 PRIVATE ${NXVK_INCLUDE_DIRS})
	target_compile_options(armsx2 PRIVATE ${NXVK_CFLAGS_OTHER})

	target_link_libraries(armsx2 PRIVATE
		${NXVK_LDFLAGS})
endif()

# romfs: runtime resources, plus the deko3d shaders when that renderer is built.
set(DK3D_ROMFS_DIR "${CMAKE_CURRENT_BINARY_DIR}/romfs")

if(USE_DK3D)
	# uam compiled into the NRO
	if(DK3D_RUNTIME_SHADERS)
		include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/Uam.cmake")
		target_link_libraries(armsx2 PRIVATE uam)
	endif()

	# Pre-compile deko3d shaders with uam
	find_program(UAM_EXE NAMES uam PATHS "$ENV{DEVKITPRO}/tools/bin" "${DEVKITPRO}/tools/bin" "/opt/devkitpro/tools/bin")
	if(NOT UAM_EXE)
		message(FATAL_ERROR "uam not found. This is required to build the DK3D backend")
	endif()

	set(DK3D_SHADER_SRC_DIR "${CMAKE_SOURCE_DIR}/pcsx2/GS/Renderers/DK3D/shaders")
	set(DK3D_ROMFS_SHADER_DIR "${DK3D_ROMFS_DIR}/shaders")
	file(MAKE_DIRECTORY "${DK3D_ROMFS_SHADER_DIR}")

	set(DK3D_DKSH_FILES "")

	# Compile each glsl to dksh with uam. STAGE is the -s argument.
	function(dk3d_add_shader NAME STAGE)
		add_custom_command(
			OUTPUT "${DK3D_ROMFS_SHADER_DIR}/${NAME}.dksh"
			COMMAND "${UAM_EXE}" -s ${STAGE} -o "${DK3D_ROMFS_SHADER_DIR}/${NAME}.dksh" "${DK3D_SHADER_SRC_DIR}/${NAME}.glsl"
			DEPENDS "${DK3D_SHADER_SRC_DIR}/${NAME}.glsl"
			COMMENT "uam ${STAGE}: ${NAME}.glsl -> ${NAME}.dksh"
			VERBATIM
		)
		set(DK3D_DKSH_FILES ${DK3D_DKSH_FILES} "${DK3D_ROMFS_SHADER_DIR}/${NAME}.dksh" PARENT_SCOPE)
	endfunction()

	# Generate specialised shaders for cheaper draws over the ubershader
	function(dk3d_add_tfx_variant OUT_NAME DEFINE)
		set(GEN "${CMAKE_CURRENT_BINARY_DIR}/${OUT_NAME}.gen.glsl")
		add_custom_command(
			OUTPUT "${GEN}"
			COMMAND "${CMAKE_COMMAND}"
				-DIN=${DK3D_SHADER_SRC_DIR}/tfx_fsh.glsl
				-DDEF=${DEFINE}
				-DOUT=${GEN}
				-P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/prepend_define.cmake"
			DEPENDS "${DK3D_SHADER_SRC_DIR}/tfx_fsh.glsl"
				"${CMAKE_CURRENT_SOURCE_DIR}/cmake/prepend_define.cmake"
			COMMENT "gen tfx variant ${OUT_NAME} (${DEFINE})"
			VERBATIM
		)
		add_custom_command(
			OUTPUT "${DK3D_ROMFS_SHADER_DIR}/${OUT_NAME}.dksh"
			COMMAND "${UAM_EXE}" -s frag -o "${DK3D_ROMFS_SHADER_DIR}/${OUT_NAME}.dksh" "${GEN}"
			DEPENDS "${GEN}"
			COMMENT "uam frag: ${OUT_NAME}.dksh"
			VERBATIM
		)
		set(DK3D_DKSH_FILES ${DK3D_DKSH_FILES} "${DK3D_ROMFS_SHADER_DIR}/${OUT_NAME}.dksh" PARENT_SCOPE)
	endfunction()

	dk3d_add_shader(convert_vsh vert)
	dk3d_add_shader(texture_fsh frag)
	dk3d_add_shader(convert_fsh frag)
	dk3d_add_shader(convert_int_fsh frag)
	dk3d_add_shader(downsample_fsh frag)
	dk3d_add_shader(clut_fsh frag)
	dk3d_add_shader(convert_8i_fsh frag)
	dk3d_add_shader(date_fsh frag)
	dk3d_add_shader(primid_init_fsh frag)
	dk3d_add_shader(tfx_vsh vert)
	dk3d_add_shader(tfx_fsh frag)
	# Specialised tfx fragment variants
	dk3d_add_tfx_variant(tfx_fsh_opaque TFX_VARIANT_OPAQUE)
	dk3d_add_tfx_variant(tfx_fsh_palette TFX_VARIANT_PALETTE)
	dk3d_add_tfx_variant(tfx_fsh_fast TFX_VARIANT_FAST)
	dk3d_add_tfx_variant(tfx_fsh_feedback TFX_VARIANT_FEEDBACK)
	dk3d_add_tfx_variant(tfx_fsh_feedback_palette TFX_VARIANT_FEEDBACK_PALETTE)
	dk3d_add_tfx_variant(tfx_fsh_feedback_fast TFX_VARIANT_FEEDBACK_FAST)
	dk3d_add_shader(interlace_fsh frag)
	dk3d_add_shader(shadeboost_fsh frag)
	dk3d_add_shader(fxaa_fsh frag)
	dk3d_add_shader(merge_fsh frag)
	dk3d_add_shader(yuv_fsh frag)
	dk3d_add_shader(imgui_vsh vert)
	dk3d_add_shader(imgui_fsh frag)

	# CAS needs the AMD FidelityFX headers inlined
	set(DK3D_FFX_DIR "${CMAKE_SOURCE_DIR}/../assets/resources/shaders/common")
	set(DK3D_CAS_GEN "${CMAKE_CURRENT_BINARY_DIR}/cas_csh.gen.glsl")
	add_custom_command(
		OUTPUT "${DK3D_CAS_GEN}"
		COMMAND "${CMAKE_COMMAND}"
			-DIN=${DK3D_SHADER_SRC_DIR}/cas_csh.glsl
			-DFFX_A=${DK3D_FFX_DIR}/ffx_a.h
			-DFFX_CAS=${DK3D_FFX_DIR}/ffx_cas.h
			-DOUT=${DK3D_CAS_GEN}
			-P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/inline_shader_includes.cmake"
		DEPENDS "${DK3D_SHADER_SRC_DIR}/cas_csh.glsl" "${DK3D_FFX_DIR}/ffx_a.h" "${DK3D_FFX_DIR}/ffx_cas.h"
			"${CMAKE_CURRENT_SOURCE_DIR}/cmake/inline_shader_includes.cmake"
		COMMENT "Inlining ffx includes"
		VERBATIM
	)
	add_custom_command(
		OUTPUT "${DK3D_ROMFS_SHADER_DIR}/cas_csh.dksh"
		COMMAND "${UAM_EXE}" -s comp -o "${DK3D_ROMFS_SHADER_DIR}/cas_csh.dksh" "${DK3D_CAS_GEN}"
		DEPENDS "${DK3D_CAS_GEN}"
		COMMENT "uam comp cas_csh.dksh"
		VERBATIM
	)
	list(APPEND DK3D_DKSH_FILES "${DK3D_ROMFS_SHADER_DIR}/cas_csh.dksh")

	if(DK3D_RUNTIME_SHADERS)
		add_custom_command(
			OUTPUT "${DK3D_ROMFS_SHADER_DIR}/tfx_fsh.glsl"
			COMMAND "${CMAKE_COMMAND}" -E copy_if_different
				"${DK3D_SHADER_SRC_DIR}/tfx_fsh.glsl" "${DK3D_ROMFS_SHADER_DIR}/tfx_fsh.glsl"
			DEPENDS "${DK3D_SHADER_SRC_DIR}/tfx_fsh.glsl"
			COMMENT "Staging tfx_fsh.glsl for runtime compilation"
			VERBATIM
		)
		list(APPEND DK3D_DKSH_FILES "${DK3D_ROMFS_SHADER_DIR}/tfx_fsh.glsl")
	endif()

	add_custom_target(armsx2_shaders DEPENDS ${DK3D_DKSH_FILES})
endif()

# Bundle the runtime resources into the romfs.
set(ARMSX2_RESOURCES_SRC "${CMAKE_SOURCE_DIR}/../assets/resources")
set(ARMSX2_RESOURCES_DST "${DK3D_ROMFS_DIR}/resources")
file(GLOB_RECURSE ARMSX2_RESOURCE_FILES CONFIGURE_DEPENDS "${ARMSX2_RESOURCES_SRC}/*")

set(ARMSX2_STAGED_RESOURCES "")
foreach(_src IN LISTS ARMSX2_RESOURCE_FILES)
	file(RELATIVE_PATH _rel "${ARMSX2_RESOURCES_SRC}" "${_src}")
	set(_dst "${ARMSX2_RESOURCES_DST}/${_rel}")
	get_filename_component(_dstdir "${_dst}" DIRECTORY)
	add_custom_command(
		OUTPUT "${_dst}"
		COMMAND "${CMAKE_COMMAND}" -E make_directory "${_dstdir}"
		COMMAND "${CMAKE_COMMAND}" -E copy "${_src}" "${_dst}"
		DEPENDS "${_src}"
		VERBATIM
	)
	list(APPEND ARMSX2_STAGED_RESOURCES "${_dst}")
endforeach()
add_custom_target(armsx2_resources DEPENDS ${ARMSX2_STAGED_RESOURCES})

dkp_add_asset_target(armsx2_romfs "${DK3D_ROMFS_DIR}")
add_dependencies(armsx2_romfs armsx2_resources)
set_property(TARGET armsx2_romfs APPEND PROPERTY DKP_ASSET_FILES ${ARMSX2_STAGED_RESOURCES})
if(USE_DK3D)
	add_dependencies(armsx2_romfs armsx2_shaders)
	set_property(TARGET armsx2_romfs APPEND PROPERTY DKP_ASSET_FILES ${DK3D_DKSH_FILES})
endif()

# Function symbols for the sampling profiler (pcsx2/Horizon/HorizonProfiler.cpp), taken from the linked ELF.
option(ARMSX2_EMBED_SYMBOLS "Put a function symbol table in the romfs so the profiler can name functions" ON)
if(ARMSX2_EMBED_SYMBOLS)
	if(CMAKE_NM)
		set(ARMSX2_NM "${CMAKE_NM}")
	else()
		find_program(ARMSX2_NM_PROGRAM NAMES aarch64-none-elf-nm PATHS "$ENV{DEVKITPRO}/devkitA64/bin" "${DEVKITPRO}/devkitA64/bin")
		set(ARMSX2_NM "${ARMSX2_NM_PROGRAM}")
	endif()
	if(ARMSX2_NM)
		set(ARMSX2_SYMBOLS_FILE "${DK3D_ROMFS_DIR}/symbols.txt")
		add_custom_command(
			OUTPUT "${ARMSX2_SYMBOLS_FILE}"
			COMMAND "${CMAKE_COMMAND}" "-DNM=${ARMSX2_NM}" "-DELF=$<TARGET_FILE:armsx2>" "-DOUT=${ARMSX2_SYMBOLS_FILE}"
				-P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/gen_symbols.cmake"
			DEPENDS armsx2 "${CMAKE_CURRENT_SOURCE_DIR}/cmake/gen_symbols.cmake"
			COMMENT "Generating the profiler symbol table"
			VERBATIM
		)
		add_custom_target(armsx2_symbols DEPENDS "${ARMSX2_SYMBOLS_FILE}")
		add_dependencies(armsx2_romfs armsx2_symbols)
		set_property(TARGET armsx2_romfs APPEND PROPERTY DKP_ASSET_FILES "${ARMSX2_SYMBOLS_FILE}")
	else()
		message(WARNING "nm not found, the profiler will report NRO offsets instead of function names")
	endif()
endif()

# Package an .nro
nx_generate_nacp(OUTPUT armsx2.nacp
	NAME "ARMSX2"
	AUTHOR "ARMSX2 Team \& PalindromicBreadLoaf"
	VERSION "3.0.0"
)
nx_create_nro(armsx2
	OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/armsx2nx.nro"
	NACP "${CMAKE_CURRENT_BINARY_DIR}/armsx2.nacp"
	ICON "${CMAKE_CURRENT_SOURCE_DIR}/icon.jpg"
	ROMFS armsx2_romfs)
