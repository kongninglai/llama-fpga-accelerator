# Submission defaults for this Ultra96 fork. Toolchain files set the target CPU.
include_guard(GLOBAL)
string(TOLOWER "${CMAKE_SYSTEM_PROCESSOR}" Q3_TARGET_PROCESSOR)
set(Q3_TARGET_DEFAULT OFF)
if (CMAKE_SYSTEM_NAME STREQUAL "Linux" AND Q3_TARGET_PROCESSOR MATCHES "^(aarch64|arm64)$")
    set(Q3_TARGET_DEFAULT ON)
endif()
option(GGML_CPU_GEMV_Q3 "ggml: Ultra96 native Q2_K/Q3_K/Q6_K DMA" ${Q3_TARGET_DEFAULT})

if (GGML_CPU_GEMV_Q3)
    # CACHE defaults preserve explicit command-line choices.
    set(BUILD_SHARED_LIBS OFF CACHE BOOL "Build shared libraries")
    foreach(setting GGML_NATIVE GGML_CPU_REPACK GGML_BACKEND_DL GGML_CPU_ALL_VARIANTS
                    GGML_OPENMP GGML_BLAS GGML_LLAMAFILE)
        set(${setting} OFF CACHE BOOL "Ultra96 default: ${setting}")
    endforeach()
    set(GGML_CPU ON CACHE BOOL "Build CPU backend")
    if (Q3_TARGET_DEFAULT)
        set(GGML_CPU_ARM_ARCH "armv8-a" CACHE STRING "CPU architecture for ARM")
    endif()
    message(STATUS "GEMV Q3: compiled in, bundled HAL, runtime default ON (Q2/Q3/Q6), validation default OFF")
else()
    message(STATUS "GEMV Q3: not compiled (GGML_CPU_GEMV_Q3=OFF)")
endif()
