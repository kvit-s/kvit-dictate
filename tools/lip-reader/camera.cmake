# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at https://mozilla.org/MPL/2.0/.

# Google distributes the native Windows library inside its wheel. Only unpack
# the DLL and licence. The matching C headers come from the tagged source.
set(deps "${CMAKE_CURRENT_BINARY_DIR}/camera-deps")
file(MAKE_DIRECTORY "${deps}")
function(camera_package name url digest)
    file(DOWNLOAD "${url}" "${deps}/${name}" EXPECTED_HASH "SHA256=${digest}" TLS_VERIFY ON)
    if(ARGN AND NOT EXISTS "${deps}/${digest}.done")
        file(ARCHIVE_EXTRACT INPUT "${deps}/${name}" DESTINATION "${deps}" PATTERNS ${ARGN})
        file(TOUCH "${deps}/${digest}.done")
    endif()
endfunction()

camera_package(mediapipe.zip
    https://files.pythonhosted.org/packages/fe/63/c9172142521fc334fa891be9ef6259a3790502041b395127d63755cb3f0b/mediapipe-0.10.32-py3-none-win_amd64.whl
    438d98977a4e1b0f88070ad16537a328912f847ce9debf236da047b0b483cbfd
    mediapipe/tasks/c/libmediapipe.dll mediapipe-0.10.32.dist-info/licenses/LICENSE)
camera_package(headers.tar.gz
    https://codeload.github.com/google-ai-edge/mediapipe/tar.gz/refs/tags/v0.10.32
    fa4272055992cc2d42d615a6ed2870f5607067bcdde9eea20bba569bc1e5454e
    "mediapipe-0.10.32/mediapipe/tasks/c/*.h" mediapipe-0.10.32/LICENSE)
camera_package(opencv.exe
    https://github.com/opencv/opencv/releases/download/4.11.0/opencv-4.11.0-windows.exe
    7c9d1c0b70db1b1952cc815252fced9a07f51267563cf3eaa1674d734c49b8e4
    "opencv/build/include/*" opencv/build/x64/vc16/lib/opencv_world4110.lib
    opencv/build/x64/vc16/bin/opencv_world4110.dll opencv/LICENSE.txt)
camera_package(face_landmarker.task
    https://storage.googleapis.com/mediapipe-models/face_landmarker/face_landmarker/float16/1/face_landmarker.task
    64184e229b263107bc2b804c6625db1341ff2bb731874b0bcc2fe6544e0bc9ff)

# Generate the Windows import library for the C API.
add_custom_command(OUTPUT "${deps}/mediapipe.lib"
    COMMAND "${CMAKE_AR}" /nologo /machine:x64 "/def:${CMAKE_CURRENT_SOURCE_DIR}/mediapipe.def"
            "/out:${deps}/mediapipe.lib"
    DEPENDS mediapipe.def VERBATIM)

set(app "${CMAKE_CURRENT_SOURCE_DIR}/../../src")
add_library(camera STATIC tracking.cpp crops.cpp motion.cpp
    "${app}/webcam.cpp" "${app}/util/utf8.cpp" "${app}/util/json.cpp" "${app}/util/log.cpp"
    "${deps}/mediapipe.lib")
target_include_directories(camera PUBLIC "${app}")
target_include_directories(camera SYSTEM PUBLIC "${deps}/opencv/build/include" "${deps}/mediapipe-0.10.32")
target_compile_definitions(camera PUBLIC UNICODE _UNICODE)
target_link_libraries(camera PUBLIC reader mf mfplat mfreadwrite mfuuid ole32 ksuser
    "${deps}/mediapipe.lib" "${deps}/opencv/build/x64/vc16/lib/opencv_world4110.lib")

add_executable(kd_lip_camera live.cpp)
target_link_libraries(kd_lip_camera PRIVATE camera)
add_dependencies(kd_lip_camera kd_lip_reader)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${app}/lips/sentences.txt" tokens.txt)
file(READ "${app}/lips/sentences.txt" prompts)
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/tokens.txt" tokens)
configure_file(prompts.h.in prompts.h @ONLY)
add_library(training STATIC files.cpp fit.cpp training.cpp)
target_include_directories(training PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
target_link_libraries(training PUBLIC camera PRIVATE zip)
add_executable(kvit-lips worker.cpp)
target_link_libraries(kvit-lips PRIVATE training)
add_custom_target(app_files DEPENDS kvit-lips)
set(camera_runtime
    "${deps}/mediapipe/tasks/c/libmediapipe.dll"
    "${deps}/opencv/build/x64/vc16/bin/opencv_world4110.dll")
install(TARGETS kvit-lips RUNTIME DESTINATION .)
install(FILES ${camera_runtime} ${runtime} Hush-LICENSE.txt DESTINATION .)
install(FILES "${deps}/opencv/LICENSE.txt" DESTINATION . RENAME OpenCV-LICENSE.txt)
install(FILES "${deps}/mediapipe-0.10.32/LICENSE" DESTINATION . RENAME MediaPipe-LICENSE.txt)
install(FILES "${miniz_SOURCE_DIR}/LICENSE" DESTINATION . RENAME miniz-LICENSE.txt)
add_custom_command(TARGET kvit-lips POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different ${runtime} ${camera_runtime}
        "$<TARGET_FILE_DIR:kvit-lips>" VERBATIM)
add_custom_command(TARGET kd_lip_camera POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        ${camera_runtime}
        "${deps}/face_landmarker.task" "$<TARGET_FILE_DIR:kd_lip_camera>"
    VERBATIM)

if(BUILD_TESTING)
    add_executable(camera_test camera_test.cpp)
    target_link_libraries(camera_test PRIVATE camera)
    add_dependencies(camera_test kd_lip_camera)
    add_test(NAME lip_reader.camera COMMAND camera_test WORKING_DIRECTORY "$<TARGET_FILE_DIR:kd_lip_camera>")
    add_executable(training_test training_test.cpp)
    target_link_libraries(training_test PRIVATE training)
    add_dependencies(training_test kvit-lips)
    add_test(NAME lip_reader.training COMMAND training_test)
    add_test(NAME lip_reader.helper COMMAND powershell.exe -NoProfile -NonInteractive
        -File "${CMAKE_CURRENT_SOURCE_DIR}/protocol-test.ps1" "$<TARGET_FILE:kvit-lips>"
        "${deps}/face_landmarker.task")
    set_tests_properties(lip_reader.helper PROPERTIES TIMEOUT 30)
    add_dependencies(app_files camera_test training_test)
endif()
