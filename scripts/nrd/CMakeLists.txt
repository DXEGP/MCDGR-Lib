cmake_minimum_required(VERSION 3.30)
project(MCDR_NRD LANGUAGES CXX)

string(REPLACE "/EHsc" "" CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS}")
set(NRD_STATIC_LIBRARY ON CACHE BOOL "" FORCE)
set(NRD_EMBEDS_DXIL_SHADERS ON CACHE BOOL "" FORCE)
set(NRD_EMBEDS_DXBC_SHADERS OFF CACHE BOOL "" FORCE)
set(NRD_EMBEDS_SPIRV_SHADERS OFF CACHE BOOL "" FORCE)
set(NRD_SHADERS_PATH "${CMAKE_BINARY_DIR}/shaders" CACHE PATH "" FORCE)
set(SHADERMAKE_FIND_FXC OFF CACHE BOOL "" FORCE)
set(SHADERMAKE_FIND_DXC_VK OFF CACHE BOOL "" FORCE)

# NRD generates Shaders/NRDConfig.hlsli next to its inputs.
set(nrd_source "${CMAKE_BINARY_DIR}/source")
file(COPY "${MCDR_NRD_SOURCE}/CMakeLists.txt"
    "${MCDR_NRD_SOURCE}/Include" "${MCDR_NRD_SOURCE}/Integration"
    "${MCDR_NRD_SOURCE}/Resources" "${MCDR_NRD_SOURCE}/Shaders"
    "${MCDR_NRD_SOURCE}/Source" DESTINATION "${nrd_source}")
set(nrd_version_header "${nrd_source}/Resources/version.h")
file(READ "${nrd_version_header}" nrd_version_text)
if(NOT nrd_version_text MATCHES "\n$")
    file(APPEND "${nrd_version_header}" "\n")
endif()
add_subdirectory("${nrd_source}" "${CMAKE_BINARY_DIR}/nrdbuild")

foreach(runtime_target IN ITEMS NRD ShaderMakeBlob)
    target_compile_options(${runtime_target} PRIVATE /EHs-c- /GR-)
    target_compile_definitions(${runtime_target} PRIVATE _HAS_EXCEPTIONS=0 _HAS_STATIC_RTTI=0)
    set_target_properties(${runtime_target} PROPERTIES
        ARCHIVE_OUTPUT_DIRECTORY "${MCDR_NRD_LIBRARY_DIR}")
endforeach()
