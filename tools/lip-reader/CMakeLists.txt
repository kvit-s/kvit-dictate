# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at https://mozilla.org/MPL/2.0/.
cmake_minimum_required(VERSION 3.24)
project(kd_lip_reader LANGUAGES C CXX)

# LibTorch uses the dynamic Release runtime. Keep it separate from Dictate's static runtime.
if(NOT MSVC OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "Use Visual Studio 2022 x64 and the Release configuration")
endif()
set(CMAKE_CONFIGURATION_TYPES Release)
set(CMAKE_CXX_STANDARD 20)
include(FetchContent)
FetchContent_Declare(libtorch
    URL "https://download.pytorch.org/libtorch/cpu/libtorch-win-shared-with-deps-2.8.0%2Bcpu.zip"
    URL_HASH SHA256=bf0079104e068dcbd60b2f8de589dc725282cbe865a85016cc5b8aa46cab519d)
FetchContent_Declare(miniz
    URL "https://github.com/richgel999/miniz/releases/download/3.0.2/miniz-3.0.2.zip"
    URL_HASH SHA256=ada38db0b703a56d3dd6d57bf84a9c5d664921d870d8fea4db153979fb5332c5)
FetchContent_MakeAvailable(libtorch miniz)
find_package(Torch REQUIRED CONFIG PATHS "${libtorch_SOURCE_DIR}" NO_DEFAULT_PATH)

add_library(zip STATIC "${miniz_SOURCE_DIR}/miniz.c")
target_include_directories(zip PUBLIC "${miniz_SOURCE_DIR}")
target_compile_definitions(zip PUBLIC MINIZ_NO_ZLIB_COMPATIBLE_NAMES)

add_library(reader STATIC archive.cpp model.cpp search.cpp)
target_link_libraries(reader PUBLIC ${TORCH_LIBRARIES} PRIVATE zip bcrypt)
target_compile_options(reader PUBLIC /utf-8 /bigobj /permissive- /W4 /MP)
target_compile_definitions(reader PUBLIC NOMINMAX WIN32_LEAN_AND_MEAN)

add_executable(kd_lip_reader main.cpp)
target_link_libraries(kd_lip_reader PRIVATE reader)

# Keep a single copy of the runtime next to the command and its tests.
set(runtime)
foreach(dll IN ITEMS asmjit c10 fbgemm libiomp5md torch_cpu)
    list(APPEND runtime "${libtorch_SOURCE_DIR}/lib/${dll}.dll")
endforeach()
add_custom_command(TARGET kd_lip_reader POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different ${runtime} "$<TARGET_FILE_DIR:kd_lip_reader>"
    VERBATIM)

include(CTest)
option(KD_LIP_CAMERA "Build the webcam and video reader" ON)
if(KD_LIP_CAMERA)
    include(camera.cmake)
endif()
if(BUILD_TESTING)
    add_executable(reader_test test.cpp)
    target_link_libraries(reader_test PRIVATE reader zip)
    add_dependencies(reader_test kd_lip_reader)
    add_test(NAME lip_reader.reader COMMAND reader_test)
    if(KD_LIP_CAMERA)
        add_dependencies(app_files reader_test)
    endif()
endif()
