cmake_minimum_required(VERSION 3.24)
project(libjpeg_turbo_cpp LANGUAGES C CXX)

include(FetchContent)
include(GNUInstallDirs)
FetchContent_Declare(libjpeg_turbo
    GIT_REPOSITORY https://github.com/libjpeg-turbo/libjpeg-turbo.git
    GIT_TAG        3.2.2 # .github/upstream-check.sh reads and bumps this line
    GIT_SHALLOW    TRUE
    SOURCE_SUBDIR  none # only downloads: libjpeg-turbo stops with an error under add_subdirectory
)
# C++17 stand-ins for std::expected and std::span (header-only; the header picks std:: when it can).
# SOURCE_SUBDIR points nowhere on purpose: we only need their headers, not their CMake projects.
FetchContent_Declare(tl_expected
    GIT_REPOSITORY https://github.com/TartanLlama/expected.git
    GIT_TAG        v1.3.1
    GIT_SHALLOW    TRUE
    SOURCE_SUBDIR  none)
FetchContent_Declare(span_lite
    GIT_REPOSITORY https://github.com/martinmoene/span-lite.git
    GIT_TAG        v0.11.0
    GIT_SHALLOW    TRUE
    SOURCE_SUBDIR  none)
FetchContent_MakeAvailable(libjpeg_turbo tl_expected span_lite)

# libjpeg-turbo allows only ExternalProject_Add: its own CMake run, at build time. It knows nothing of this project,
# so whatever must be the same on both sides is passed on here.
set(jpeg_args -DENABLE_SHARED=OFF -DWITH_TOOLS=OFF -DWITH_TESTS=OFF -DWITH_FUZZ=OFF)
if(MSVC) # else it always takes the static runtime library; this way it follows CMAKE_MSVC_RUNTIME_LIBRARY
    list(APPEND jpeg_args -DWITH_CRT_DLL=ON)
endif()
set(jpeg_vars CMAKE_BUILD_TYPE CMAKE_CONFIGURATION_TYPES CMAKE_C_COMPILER CMAKE_C_FLAGS CMAKE_MAKE_PROGRAM
    CMAKE_TOOLCHAIN_FILE CMAKE_MSVC_RUNTIME_LIBRARY CMAKE_POSITION_INDEPENDENT_CODE
    CMAKE_OSX_ARCHITECTURES CMAKE_OSX_DEPLOYMENT_TARGET CMAKE_OSX_SYSROOT)
if(CMAKE_CROSSCOMPILING)
    list(APPEND jpeg_vars CMAKE_SYSTEM_NAME CMAKE_SYSTEM_PROCESSOR)
endif()
foreach(var ${jpeg_vars})
    if(NOT "${${var}}" STREQUAL "")
        # As written: a $<...> is for the other CMake run, and a list must stay one argument.
        string(REPLACE "$<" "$<1:$><" value "${${var}}")
        string(REPLACE ";" "|" value "${value}")
        list(APPEND jpeg_args "-D${var}=${value}")
    endif()
endforeach()

# On x86 the fast code is assembly. Without NASM the library works, but in plain C and several times slower: say so.
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^([xX]86|[xX]64|[aA][mM][dD]64|i[3-6]86)" AND NOT CMAKE_GENERATOR_PLATFORM MATCHES "ARM")
    include(CheckLanguage)
    check_language(ASM_NASM) # looks in PATH and in the environment variable ASM_NASM
    if(CMAKE_ASM_NASM_COMPILER)
        message(STATUS "libjpeg-turbo: NASM found, building with SIMD")
        list(APPEND jpeg_args "-DCMAKE_ASM_NASM_COMPILER=${CMAKE_ASM_NASM_COMPILER}")
    else()
        message(WARNING "libjpeg-turbo: NASM not found, so it is built WITHOUT SIMD and is several times slower. "
            "Install NASM (https://www.nasm.us) and configure in a new build folder.")
    endif()
endif()

set(jpeg_dir ${CMAKE_CURRENT_BINARY_DIR}/libjpeg-turbo)
get_property(multi_config GLOBAL PROPERTY GENERATOR_IS_MULTI_CONFIG)
if(multi_config)
    set(jpeg_lib_dir ${jpeg_dir}/$<CONFIG>)
else()
    set(jpeg_lib_dir ${jpeg_dir})
endif()
if(MSVC)
    set(jpeg_lib_name turbojpeg-static.lib)
else()
    set(jpeg_lib_name libturbojpeg.a)
endif()
if(CMAKE_GENERATOR MATCHES "Makefiles")
    set(jpeg_build $(MAKE)) # shares the --parallel of the outer make
else()
    set(jpeg_build ${CMAKE_COMMAND} --build <BINARY_DIR> --config $<CONFIG> --target)
endif()
include(ExternalProject)
ExternalProject_Add(libjpeg_turbo_build
    PREFIX           ${CMAKE_CURRENT_BINARY_DIR}/libjpeg-turbo-prefix
    SOURCE_DIR       ${libjpeg_turbo_SOURCE_DIR}
    BINARY_DIR       ${jpeg_dir}
    LIST_SEPARATOR   |
    CMAKE_ARGS       ${jpeg_args}
    BUILD_COMMAND    ${jpeg_build} turbojpeg-static
    BUILD_ALWAYS     TRUE # else a new GIT_TAG in an old build folder would keep the old library
    BUILD_BYPRODUCTS ${jpeg_lib_dir}/${jpeg_lib_name}
    INSTALL_COMMAND  ""
)
# Alone in a folder: its own one has jpeglib.h and more, which must not hide another libjpeg.
configure_file(${libjpeg_turbo_SOURCE_DIR}/src/turbojpeg.h ${CMAKE_CURRENT_BINARY_DIR}/include/turbojpeg.h COPYONLY)

add_library(libjpeg_turbo_cpp INTERFACE)
add_library(libjpeg_turbo_cpp::libjpeg_turbo_cpp ALIAS libjpeg_turbo_cpp) # same name as after find_package
add_dependencies(libjpeg_turbo_cpp libjpeg_turbo_build)
target_include_directories(libjpeg_turbo_cpp INTERFACE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<BUILD_INTERFACE:${CMAKE_CURRENT_BINARY_DIR}/include>
    $<BUILD_INTERFACE:${tl_expected_SOURCE_DIR}/include>
    $<BUILD_INTERFACE:${span_lite_SOURCE_DIR}/include>
    # libjpeg_turbo_cpp/ first: our turbojpeg.h and stand-ins win over other copies in the same prefix
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}/libjpeg_turbo_cpp>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_link_libraries(libjpeg_turbo_cpp INTERFACE
    $<BUILD_INTERFACE:${jpeg_lib_dir}/${jpeg_lib_name}>
    $<INSTALL_INTERFACE:$<INSTALL_PREFIX>/${CMAKE_INSTALL_LIBDIR}/libjpeg_turbo_cpp/${jpeg_lib_name}>)
target_compile_features(libjpeg_turbo_cpp INTERFACE cxx_std_17)

# cmake --install, then find_package(libjpeg_turbo_cpp CONFIG) + libjpeg_turbo_cpp::libjpeg_turbo_cpp.
install(FILES include/turbojpeg.hpp DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
# turbojpeg.h, the library and the stand-ins in subdirectories, so they never overwrite another package's copy of
# the same files (a system libjpeg-turbo installs turbojpeg.h and libturbojpeg.a too).
install(FILES ${libjpeg_turbo_SOURCE_DIR}/src/turbojpeg.h DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/libjpeg_turbo_cpp)
install(FILES ${tl_expected_SOURCE_DIR}/include/tl/expected.hpp DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/libjpeg_turbo_cpp/tl)
install(FILES ${span_lite_SOURCE_DIR}/include/nonstd/span.hpp DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/libjpeg_turbo_cpp/nonstd)
install(FILES ${jpeg_lib_dir}/${jpeg_lib_name} DESTINATION ${CMAKE_INSTALL_LIBDIR}/libjpeg_turbo_cpp)
# The licence texts that a program with this library must come with.
install(FILES ${libjpeg_turbo_SOURCE_DIR}/LICENSE.md ${libjpeg_turbo_SOURCE_DIR}/README.ijg
    DESTINATION ${CMAKE_INSTALL_DATADIR}/licenses/libjpeg_turbo_cpp)
install(TARGETS libjpeg_turbo_cpp EXPORT libjpeg_turbo_cpp-targets)
install(EXPORT libjpeg_turbo_cpp-targets NAMESPACE libjpeg_turbo_cpp:: DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/libjpeg_turbo_cpp)
install(FILES cmake/libjpeg_turbo_cpp-config.cmake DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/libjpeg_turbo_cpp)

enable_testing()
add_executable(turbojpeg_test test/turbojpeg_test.cpp)
target_link_libraries(turbojpeg_test PRIVATE libjpeg_turbo_cpp)
target_compile_definitions(turbojpeg_test PRIVATE TESTIMAGES="${libjpeg_turbo_SOURCE_DIR}/testimages")
add_test(NAME turbojpeg_test COMMAND turbojpeg_test)
