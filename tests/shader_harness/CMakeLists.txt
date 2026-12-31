add_executable(CemuShaderOldFE
	oldfe.cpp
)

set_target_properties(CemuShaderOldFE PROPERTIES
	OUTPUT_NAME "shader_oldfe"
)

target_include_directories(CemuShaderOldFE PRIVATE
	${CMAKE_SOURCE_DIR}/src
)

if(MSVC)
	set_property(TARGET CemuShaderOldFE PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
	target_compile_definitions(CemuShaderOldFE PRIVATE WIN32_LEAN_AND_MEAN CURL_STATICLIB)
elseif(UNIX)
	if(CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
		target_compile_options(CemuShaderOldFE PRIVATE -Wno-ambiguous-reversed-operator)
	endif()
	target_compile_options(CemuShaderOldFE PRIVATE
		-Wno-multichar
		-Wno-invalid-offsetof
		-Wno-switch
		-Wno-ignored-attributes
		-Wno-deprecated-enum-enum-conversion
	)
endif()

if(glslang_VERSION VERSION_LESS "15.0.0")
	set(_shader_harness_glslang_target "glslang::SPIRV")
else()
	set(_shader_harness_glslang_target "glslang::glslang")
endif()

target_link_libraries(CemuShaderOldFE PRIVATE
	CemuCafe
	CemuGui
	CemuAudio
	CemuInput
	CemuConfig
	CemuComponents
	CemuCommon
	CemuUtil
	${_shader_harness_glslang_target}
	glslang::glslang-default-resource-limits
)

if(ENABLE_SDL)
	target_link_libraries(CemuShaderOldFE PRIVATE SDL3::SDL3)
endif()

if(UNIX AND NOT APPLE)
	target_link_options(CemuShaderOldFE PRIVATE -z noexecstack)
	target_link_options(CemuShaderOldFE PRIVATE "$<$<CONFIG:Release>:-Xlinker;--strip-debug>")
endif()

if(BSD)
	target_link_libraries(CemuShaderOldFE PRIVATE execinfo SPIRV-Tools SPIRV-Tools-opt)
endif()

if(ENABLE_VULKAN)
	find_library(SHADER_HARNESS_VULKAN_LIB NAMES vulkan vulkan-1)
	if(SHADER_HARNESS_VULKAN_LIB)
		add_executable(CemuShaderDrvBench
			drvbench.cpp
		)
		set_target_properties(CemuShaderDrvBench PROPERTIES
			OUTPUT_NAME "shader_drvbench"
		)
		target_include_directories(CemuShaderDrvBench BEFORE PRIVATE
			${CMAKE_SOURCE_DIR}/dependencies/Vulkan-Headers/include
		)
		if(MSVC)
			set_property(TARGET CemuShaderDrvBench PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
		endif()
		target_link_libraries(CemuShaderDrvBench PRIVATE
			${SHADER_HARNESS_VULKAN_LIB}
			Threads::Threads
		)

		add_executable(CemuShaderOracle
			oracle.cpp
		)
		set_target_properties(CemuShaderOracle PROPERTIES
			OUTPUT_NAME "shader_oracle"
		)
		target_include_directories(CemuShaderOracle BEFORE PRIVATE
			${CMAKE_SOURCE_DIR}/dependencies/Vulkan-Headers/include
		)
		if(MSVC)
			set_property(TARGET CemuShaderOracle PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
		endif()
		target_link_libraries(CemuShaderOracle PRIVATE
			${SHADER_HARNESS_VULKAN_LIB}
			${_shader_harness_glslang_target}
			glslang::glslang-default-resource-limits
			Threads::Threads
		)
	else()
		message(WARNING "Vulkan loader library not found; skipping CemuShaderDrvBench")
	endif()
endif()
