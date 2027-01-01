cmake_minimum_required(VERSION 3.24)

project(vision_pipeline LANGUAGES C CXX)

add_compile_definitions(NOMINMAX WIN32_LEAN_AND_MEAN)

if(NOT WIN32)
    option(vision_pipeline_PORTABLE_ESP32_TESTS "Build only the portable ESP32 bridge tests" OFF)
    if(NOT vision_pipeline_PORTABLE_ESP32_TESTS)
        message(FATAL_ERROR "vision_pipeline currently supports Windows builds only.")
    endif()
    include(CTest)
    find_package(Threads REQUIRED)
    add_executable(esp32_hid_input_tests
        tests/esp32_hid_input_tests.cpp
        vision_pipeline/input/esp32_hid_input.cpp
        vision_pipeline/runtime/input_state.cpp)
    target_compile_features(esp32_hid_input_tests PRIVATE cxx_std_20)
    target_include_directories(esp32_hid_input_tests PRIVATE vision_pipeline vision_pipeline/input vision_pipeline/input_devices)
    target_link_libraries(esp32_hid_input_tests PRIVATE Threads::Threads)
    add_test(NAME esp32_hid_input_regressions COMMAND esp32_hid_input_tests)
    add_executable(esp32_firmware_tests firmware/esp32_s3/tests/firmware_protocol_test.cpp)
    target_compile_features(esp32_firmware_tests PRIVATE cxx_std_20)
    target_include_directories(esp32_firmware_tests PRIVATE firmware/esp32_s3/tests/fakes)
    add_test(NAME esp32_firmware_regressions COMMAND esp32_firmware_tests)
    add_executable(esp32_firmware_host_tests firmware/esp32_s3/tests/firmware_protocol_test.cpp)
    target_compile_features(esp32_firmware_host_tests PRIVATE cxx_std_20)
    target_include_directories(esp32_firmware_host_tests PRIVATE firmware/esp32_s3/tests/fakes/host firmware/esp32_s3/tests/fakes)
    target_compile_definitions(esp32_firmware_host_tests PRIVATE ENABLE_USB_HOST_VICTRIX)
    add_test(NAME esp32_firmware_host_regressions COMMAND esp32_firmware_host_tests)
    add_executable(pipeline_diagnostics_tests tests/pipeline_diagnostics_tests.cpp)
    target_compile_features(pipeline_diagnostics_tests PRIVATE cxx_std_20)
    target_include_directories(pipeline_diagnostics_tests PRIVATE vision_pipeline)
    add_test(NAME pipeline_diagnostics_regressions COMMAND pipeline_diagnostics_tests)
    find_package(OpenCV QUIET COMPONENTS core imgproc dnn)
    if(OpenCV_FOUND)
        add_executable(inference_hotpath_tests
            tests/inference_hotpath_tests.cpp
            vision_pipeline/object_detection/inference_hotpath.cpp
            vision_pipeline/object_detection/postProcess.cpp)
        target_compile_features(inference_hotpath_tests PRIVATE cxx_std_20)
        target_include_directories(inference_hotpath_tests PRIVATE
            vision_pipeline vision_pipeline/object_detection ${OpenCV_INCLUDE_DIRS})
        target_link_libraries(inference_hotpath_tests PRIVATE ${OpenCV_LIBS})
        if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
            target_compile_options(inference_hotpath_tests PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
            target_link_options(inference_hotpath_tests PRIVATE -fsanitize=address,undefined)
        endif()
        add_test(NAME inference_hotpath_regressions COMMAND inference_hotpath_tests)
    else()
        message(WARNING "Skipping inference_hotpath_regressions because OpenCV was not found.")
    endif()
    return()
endif()

if(NOT CMAKE_GENERATOR MATCHES "^Ninja")
    message(FATAL_ERROR "Only Ninja generators are supported by the automated build. Current generator: ${CMAKE_GENERATOR}")
endif()

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(vision_pipeline_USE_CUDA "Enable CUDA backend (USE_CUDA)" OFF)
option(vision_pipeline_COPY_RUNTIME_DLLS "Copy required runtime DLLs next to ai.exe after build" ON)

if(USE_DML AND USE_CUDA)
    message(FATAL_ERROR "USE_DML and USE_CUDA cannot both be enabled.")
elseif(USE_DML)
    set(vision_pipeline_USE_CUDA OFF CACHE BOOL "Enable CUDA backend (USE_CUDA)" FORCE)
elseif(DEFINED USE_CUDA)
    set(vision_pipeline_USE_CUDA "${USE_CUDA}" CACHE BOOL "Enable CUDA backend (USE_CUDA)" FORCE)
endif()

if(vision_pipeline_USE_CUDA)
    unset(vision_pipeline_PACKAGES_DIR CACHE)
    unset(vision_pipeline_OPENCV_DML_ROOT CACHE)
    unset(vision_pipeline_ONNXRUNTIME_DIR CACHE)
    unset(vision_pipeline_DIRECTML_DIR CACHE)
    set(vision_pipeline_OPENCV_CUDA_ROOT
        "${CMAKE_SOURCE_DIR}/vision_pipeline/modules/opencv/build/cuda/install"
        CACHE PATH "Path to CUDA OpenCV install root")
    set(vision_pipeline_TENSORRT_ROOT "" CACHE PATH "Path to TensorRT root directory")
    set(vision_pipeline_CUDNN_ROOT "$ENV{ProgramW6432}/NVIDIA/CUDNN/v9.17" CACHE PATH "Path to cuDNN root directory (optional)")
else()
    unset(vision_pipeline_OPENCV_CUDA_ROOT CACHE)
    unset(vision_pipeline_TENSORRT_ROOT CACHE)
    unset(vision_pipeline_CUDNN_ROOT CACHE)
    set(vision_pipeline_PACKAGES_DIR "${CMAKE_SOURCE_DIR}/packages" CACHE PATH "Directory with restored NuGet packages")
    set(vision_pipeline_OPENCV_DML_ROOT
        "${CMAKE_SOURCE_DIR}/vision_pipeline/modules/opencv/build/dml"
        CACHE PATH "Path to DML OpenCV build root")
endif()
set(vision_pipeline_OPENCV_INCLUDE_DIR "" CACHE PATH "Path to OpenCV include directory")
set(vision_pipeline_OPENCV_LIBRARY "" CACHE FILEPATH "Path to opencv_world*.lib")
set(vision_pipeline_OPENCV_DLL "" CACHE FILEPATH "Path to opencv_world*.dll")
set(vision_pipeline_GHUB_MOUSE_DLL "${CMAKE_SOURCE_DIR}/vision_pipeline/ghub_mouse.dll" CACHE FILEPATH "Path to ghub_mouse.dll")
set(vision_pipeline_RZCTL_DLL "${CMAKE_SOURCE_DIR}/vision_pipeline/rzctl.dll" CACHE FILEPATH "Path to rzctl.dll")
set(vision_pipeline_CPPWINRT_INCLUDE_DIR "" CACHE PATH "Path to Windows SDK cppwinrt include directory")

function(vision_pipeline_pick_latest_dir out_var glob_pattern)
    file(GLOB _candidates LIST_DIRECTORIES true "${glob_pattern}")
    set(_dirs "")
    foreach(_candidate IN LISTS _candidates)
        if(IS_DIRECTORY "${_candidate}")
            list(APPEND _dirs "${_candidate}")
        endif()
    endforeach()
    if(_dirs)
        list(SORT _dirs COMPARE NATURAL ORDER DESCENDING)
        list(GET _dirs 0 _latest)
    else()
        set(_latest "")
    endif()
    set(${out_var} "${_latest}" PARENT_SCOPE)
endfunction()

function(vision_pipeline_find_opencv out_include out_library out_dll)
    set(_found_include "")
    set(_found_library "")
    set(_found_dll "")

    foreach(_root IN LISTS ARGN)
        if(_found_library)
            break()
        endif()
        if(NOT EXISTS "${_root}/include/opencv2/opencv.hpp")
            continue()
        endif()

        file(GLOB _vc_dirs LIST_DIRECTORIES true "${_root}/x64/vc*")
        if(NOT _vc_dirs)
            continue()
        endif()
        list(SORT _vc_dirs COMPARE NATURAL ORDER DESCENDING)

        foreach(_vc_dir IN LISTS _vc_dirs)
            file(GLOB _opencv_world_libs "${_vc_dir}/lib/opencv_world*.lib")
            if(NOT _opencv_world_libs)
                continue()
            endif()
            list(SORT _opencv_world_libs COMPARE NATURAL ORDER DESCENDING)
            foreach(_lib IN LISTS _opencv_world_libs)
                get_filename_component(_stem "${_lib}" NAME_WE)
                if(NOT CMAKE_BUILD_TYPE STREQUAL "Debug" AND NOT CMAKE_CONFIGURATION_TYPES)
                    if(_stem MATCHES "d$")
                        continue()
                    endif()
                endif()
                if(CMAKE_CONFIGURATION_TYPES)
                    if(_stem MATCHES "d$")
                        continue()
                    endif()
                endif()
                set(_dll "${_vc_dir}/bin/${_stem}.dll")
                if(EXISTS "${_dll}")
                    set(_found_include "${_root}/include")
                    set(_found_library "${_lib}")
                    set(_found_dll "${_dll}")
                    break()
                endif()
            endforeach()
            if(_found_library)
                break()
            endif()
        endforeach()
    endforeach()

    set(${out_include} "${_found_include}" PARENT_SCOPE)
    set(${out_library} "${_found_library}" PARENT_SCOPE)
    set(${out_dll} "${_found_dll}" PARENT_SCOPE)
endfunction()

function(vision_pipeline_require_file path description)
    if(NOT EXISTS "${path}")
        message(FATAL_ERROR "${description} not found: ${path}")
    endif()
endfunction()

function(vision_pipeline_copy_if_exists target path)
    if(EXISTS "${path}")
        add_custom_command(
            TARGET ${target}
            POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different "${path}" "$<TARGET_FILE_DIR:${target}>"
            VERBATIM
        )
    endif()
endfunction()

function(vision_pipeline_remove_runtime_files target)
    set(_script "${CMAKE_CURRENT_BINARY_DIR}/${target}_remove_stale_runtime.cmake")
    file(WRITE "${_script}" "if(NOT DEFINED TARGET_DIR)\n  message(FATAL_ERROR \"TARGET_DIR is not set\")\nendif()\nset(_patterns\n")
    foreach(_pattern IN LISTS ARGN)
        file(APPEND "${_script}" "  \"${_pattern}\"\n")
    endforeach()
    file(APPEND "${_script}" [=[
)
foreach(_pattern IN LISTS _patterns)
  file(GLOB _matches "${TARGET_DIR}/${_pattern}")
  if(_matches)
    file(REMOVE ${_matches})
  endif()
endforeach()
]=])
    add_custom_command(
        TARGET ${target}
        POST_BUILD
        COMMAND ${CMAKE_COMMAND} "-DTARGET_DIR=$<TARGET_FILE_DIR:${target}>" -P "${_script}"
        VERBATIM
    )
endfunction()

if(vision_pipeline_USE_CUDA)
    vision_pipeline_pick_latest_dir(_tensorrt_default "${CMAKE_SOURCE_DIR}/vision_pipeline/modules/TensorRT-*")
    if(vision_pipeline_TENSORRT_ROOT STREQUAL "" OR
       NOT EXISTS "${vision_pipeline_TENSORRT_ROOT}/include/NvInfer.h" OR
       NOT EXISTS "${vision_pipeline_TENSORRT_ROOT}/lib/nvinfer_10.lib")
        set(vision_pipeline_TENSORRT_ROOT "${_tensorrt_default}" CACHE PATH "Path to TensorRT root directory" FORCE)
    endif()
endif()

if(NOT vision_pipeline_USE_CUDA)
    vision_pipeline_pick_latest_dir(_onnxruntime_default "${vision_pipeline_PACKAGES_DIR}/Microsoft.ML.OnnxRuntime.DirectML.*")
    vision_pipeline_pick_latest_dir(_directml_default "${vision_pipeline_PACKAGES_DIR}/Microsoft.AI.DirectML.*")
    set(vision_pipeline_ONNXRUNTIME_DIR "${_onnxruntime_default}" CACHE PATH "Path to Microsoft.ML.OnnxRuntime.DirectML.* package")
    set(vision_pipeline_DIRECTML_DIR "${_directml_default}" CACHE PATH "Path to Microsoft.AI.DirectML.* package")
endif()

if(vision_pipeline_USE_CUDA)
    set(_opencv_candidate_roots
        "${vision_pipeline_OPENCV_CUDA_ROOT}"
        "${CMAKE_SOURCE_DIR}/vision_pipeline/modules/opencv/build/install")
else()
    set(_opencv_candidate_roots
        "${vision_pipeline_OPENCV_DML_ROOT}"
        "${CMAKE_SOURCE_DIR}/vision_pipeline/modules/opencv/prebuilt/opencv/build")
endif()

if(vision_pipeline_OPENCV_INCLUDE_DIR STREQUAL "" OR
   vision_pipeline_OPENCV_LIBRARY STREQUAL "" OR
   vision_pipeline_OPENCV_DLL STREQUAL "" OR
   NOT EXISTS "${vision_pipeline_OPENCV_INCLUDE_DIR}/opencv2/opencv.hpp" OR
   NOT EXISTS "${vision_pipeline_OPENCV_LIBRARY}" OR
   NOT EXISTS "${vision_pipeline_OPENCV_DLL}")
    vision_pipeline_find_opencv(_opencv_include_detected _opencv_library_detected _opencv_dll_detected ${_opencv_candidate_roots})
    if(NOT _opencv_library_detected STREQUAL "")
        set(vision_pipeline_OPENCV_INCLUDE_DIR "${_opencv_include_detected}" CACHE PATH "Path to OpenCV include directory" FORCE)
        set(vision_pipeline_OPENCV_LIBRARY "${_opencv_library_detected}" CACHE FILEPATH "Path to opencv_world*.lib" FORCE)
        set(vision_pipeline_OPENCV_DLL "${_opencv_dll_detected}" CACHE FILEPATH "Path to opencv_world*.dll" FORCE)
    endif()
endif()

if(vision_pipeline_CPPWINRT_INCLUDE_DIR STREQUAL "")
    if(DEFINED CMAKE_VS_WINDOWS_TARGET_PLATFORM_VERSION AND DEFINED ENV{WindowsSdkDir})
        file(TO_CMAKE_PATH "$ENV{WindowsSdkDir}" _winsdk_dir)
        set(vision_pipeline_CPPWINRT_INCLUDE_DIR "${_winsdk_dir}/Include/${CMAKE_VS_WINDOWS_TARGET_PLATFORM_VERSION}/cppwinrt")
    endif()
endif()

if(vision_pipeline_CPPWINRT_INCLUDE_DIR STREQUAL "")
    if(DEFINED CMAKE_VS_WINDOWS_TARGET_PLATFORM_VERSION)
        set(_vs_sdk_candidate "C:/Program Files (x86)/Windows Kits/10/Include/${CMAKE_VS_WINDOWS_TARGET_PLATFORM_VERSION}/cppwinrt")
        if(EXISTS "${_vs_sdk_candidate}/winrt/base.h")
            set(vision_pipeline_CPPWINRT_INCLUDE_DIR "${_vs_sdk_candidate}")
        endif()
    endif()
endif()

if(vision_pipeline_CPPWINRT_INCLUDE_DIR STREQUAL "")
    file(GLOB _winsdk_cppwinrt_candidates LIST_DIRECTORIES true "C:/Program Files (x86)/Windows Kits/10/Include/*/cppwinrt")
    if(_winsdk_cppwinrt_candidates)
        list(SORT _winsdk_cppwinrt_candidates COMPARE NATURAL ORDER DESCENDING)
        list(GET _winsdk_cppwinrt_candidates 0 vision_pipeline_CPPWINRT_INCLUDE_DIR)
    endif()
endif()

if(NOT vision_pipeline_USE_CUDA)
    if(vision_pipeline_ONNXRUNTIME_DIR STREQUAL "")
        message(FATAL_ERROR "Microsoft.ML.OnnxRuntime.DirectML package directory was not found. Set vision_pipeline_ONNXRUNTIME_DIR manually.")
    endif()
    if(vision_pipeline_DIRECTML_DIR STREQUAL "")
        message(FATAL_ERROR "Microsoft.AI.DirectML package directory was not found. Set vision_pipeline_DIRECTML_DIR manually.")
    endif()
endif()

set(SRC_DIR "${CMAKE_SOURCE_DIR}/vision_pipeline")

set(vision_pipeline_SOURCES
    "${SRC_DIR}/benchmarks/provider_benchmark.cpp"
    "${SRC_DIR}/capture/capture.cpp"
    "${SRC_DIR}/capture/duplication_api_capture.cpp"
    "${SRC_DIR}/capture/udp_capture.cpp"
    "${SRC_DIR}/capture/virtual_camera.cpp"
    "${SRC_DIR}/capture/winrt_capture.cpp"
    "${SRC_DIR}/config/config.cpp"
    "${SRC_DIR}/object_detection/detection_buffer.cpp"
    "${SRC_DIR}/object_detection/inference_hotpath.cpp"
    "${SRC_DIR}/object_detection/postProcess.cpp"
    "${SRC_DIR}/imgui/imgui.cpp"
    "${SRC_DIR}/imgui/imgui_draw.cpp"
    "${SRC_DIR}/imgui/imgui_impl_dx11.cpp"
    "${SRC_DIR}/imgui/imgui_impl_win32.cpp"
    "${SRC_DIR}/imgui/imgui_tables.cpp"
    "${SRC_DIR}/imgui/imgui_widgets.cpp"
    "${SRC_DIR}/keyboard/keyboard_listener.cpp"
    "${SRC_DIR}/keyboard/graph_key_state.cpp"
    "${SRC_DIR}/keyboard/keycodes.cpp"
    "${SRC_DIR}/modules/makcu/src/makcu.cpp"
    "${SRC_DIR}/modules/makcu/src/makcu_c.cpp"
    "${SRC_DIR}/modules/makcu/src/serialport.cpp"
    "${SRC_DIR}/mem/cpu_affinity_manager.cpp"
    "${SRC_DIR}/input_devices/ghub.cpp"
    "${SRC_DIR}/input_devices/hid.c"
    "${SRC_DIR}/input_devices/KmboxAConnection.cpp"
    "${SRC_DIR}/input_devices/kmboxA.cpp"
    "${SRC_DIR}/input_devices/kmboxNetConnection.cpp"
    "${SRC_DIR}/input_devices/kmbox_net/kmboxNet.cpp"
    "${SRC_DIR}/input_devices/Makcu.cpp"
    "${SRC_DIR}/input_devices/MouseInput.cpp"
    "${SRC_DIR}/input/esp32_hid_input.cpp"
    "${SRC_DIR}/input_devices/mouse.cpp"
    "${SRC_DIR}/input_devices/rzctl.cpp"
    "${SRC_DIR}/input_devices/Teensy41RawHid.cpp"
    "${SRC_DIR}/input_devices/Arduino.cpp"
    "${SRC_DIR}/input_devices/RP2350.cpp"
    "${SRC_DIR}/input_devices/trackerTarget.cpp"
    "${SRC_DIR}/nodes/node_graph.cpp"
    "${SRC_DIR}/mcp/workflow_host.cpp"
    "${SRC_DIR}/nodes/node_config_bridge.cpp"
    "${SRC_DIR}/nodes/vision_runtime.cpp"
    "${SRC_DIR}/nodes/vision_outputs.cpp"
    "${SRC_DIR}/overlay/node_editor.cpp"
    "${SRC_DIR}/overlay/node_preview.cpp"
    "${SRC_DIR}/nodes/preview_image.cpp"
    "${SRC_DIR}/overlay/draw_model_export.cpp"
    "${SRC_DIR}/overlay/draw_input_device.cpp"
    "${SRC_DIR}/overlay/source_choices.cpp"
    "${SRC_DIR}/overlay/draw_buttons.cpp"
    "${SRC_DIR}/overlay/config_dirty.cpp"
    "${SRC_DIR}/overlay/draw_ally_panel.cpp"
    "${SRC_DIR}/overlay/draw_debug.cpp"
    "${SRC_DIR}/overlay/draw_overlay.cpp"
    "${SRC_DIR}/overlay/draw_system.cpp"
    "${SRC_DIR}/overlay/draw_stats.cpp"
    "${SRC_DIR}/overlay/Game_overlay.cpp"
    "${SRC_DIR}/overlay/overlay.cpp"
    "${SRC_DIR}/runtime/input_state.cpp"
    "${SRC_DIR}/runtime/thread_loops_shared.cpp"
    "${SRC_DIR}/runtime/mouse_thread_loop.cpp"
    "${SRC_DIR}/runtime/game_overlay_loop.cpp"
    "${SRC_DIR}/scr/data_collector.cpp"
    "${SRC_DIR}/scr/other_tools.cpp"
    "${SRC_DIR}/cv_vision_pipeline.cpp"
)

if(vision_pipeline_USE_CUDA)
    if(NOT CMAKE_CUDA_FLAGS MATCHES "(^| )--allow-unsupported-compiler($| )")
        set(CMAKE_CUDA_FLAGS "${CMAKE_CUDA_FLAGS} --allow-unsupported-compiler")
    endif()
    if(NOT CUDA_NVCC_FLAGS MATCHES "(^| )--allow-unsupported-compiler($| )")
        set(CUDA_NVCC_FLAGS "${CUDA_NVCC_FLAGS} --allow-unsupported-compiler")
    endif()
    enable_language(CUDA)
    list(APPEND vision_pipeline_SOURCES
        "${SRC_DIR}/depth/depth_anything_trt.cpp"
        "${SRC_DIR}/depth/depth_mask.cpp"
        "${SRC_DIR}/depth/depth_utils.cpp"
        "${SRC_DIR}/object_detection/cuda_preprocess.cu"
        "${SRC_DIR}/object_detection/trt_detector.cpp"
        "${SRC_DIR}/mem/gpu_resource_manager.cpp"
        "${SRC_DIR}/tensorrt/nvinf.cpp"
    )
else()
    list(APPEND vision_pipeline_SOURCES
        "${SRC_DIR}/object_detection/dml_detector.cpp"
    )
endif()

if(NOT EXISTS "${SRC_DIR}/modules/serial/src/serial.cc" OR
   NOT EXISTS "${SRC_DIR}/modules/serial/include/serial/serial.h")
    message(FATAL_ERROR
        "The serial module is not prepared.\n"
        "Run: powershell -ExecutionPolicy Bypass -File tools/build_dml.ps1\n"
        "or:  powershell -ExecutionPolicy Bypass -File tools/build_cuda.ps1")
endif()

add_library(serial_embedded STATIC
    "${SRC_DIR}/modules/serial/src/serial.cc"
    "${SRC_DIR}/modules/serial/src/impl/win.cc"
    "${SRC_DIR}/modules/serial/src/impl/list_ports/list_ports_win.cc"
)

target_include_directories(serial_embedded PUBLIC "${SRC_DIR}/modules/serial/include")
target_link_libraries(serial_embedded PUBLIC setupapi)

if(MSVC)
    set_target_properties(serial_embedded PROPERTIES
        MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
    )
endif()

add_executable(ai ${vision_pipeline_SOURCES})
add_custom_command(TARGET ai POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:ai>/firmware/esp32_s3"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${CMAKE_SOURCE_DIR}/firmware/esp32_s3/esp32_s3_bridge.ino"
        "$<TARGET_FILE_DIR:ai>/firmware/esp32_s3/esp32_s3_bridge.ino"
    VERBATIM)
foreach(_mcp_configuration IN LISTS CMAKE_CONFIGURATION_TYPES)
    configure_file("${CMAKE_SOURCE_DIR}/tools/workflow_mcp.py" "${CMAKE_CURRENT_BINARY_DIR}/${_mcp_configuration}/workflow_mcp.py" COPYONLY)
endforeach()

set_target_properties(ai PROPERTIES
    OUTPUT_NAME "ai"
)

if(MSVC)
    set_target_properties(ai PROPERTIES
        MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
    )
endif()

if(vision_pipeline_USE_CUDA)
    set_target_properties(ai PROPERTIES
        CUDA_STANDARD 17
        CUDA_STANDARD_REQUIRED ON
    )
endif()

target_include_directories(ai PRIVATE
    "${SRC_DIR}"
    "${SRC_DIR}/benchmarks"
    "${SRC_DIR}/capture"
    "${SRC_DIR}/config"
    "${SRC_DIR}/object_detection"
    "${SRC_DIR}/imgui"
    "${SRC_DIR}/keyboard"
    "${SRC_DIR}/include"
    "${SRC_DIR}/mem"
    "${SRC_DIR}/input_devices"
    "${SRC_DIR}/overlay"
    "${SRC_DIR}/scr"
    "${SRC_DIR}/modules/serial/include"
    "${SRC_DIR}/modules/makcu/include"
    "${SRC_DIR}/modules/stb"
    "${SRC_DIR}/modules/imgui-1.92.8"
    "${SRC_DIR}/modules/imgui-1.92.8/backends"
)

target_compile_definitions(ai PRIVATE
    UNICODE
    _UNICODE
    _CONSOLE
    NOMINMAX
)

if(MSVC)
    target_compile_options(ai PRIVATE
        $<$<COMPILE_LANGUAGE:CXX>:/W3>
        $<$<COMPILE_LANGUAGE:CXX>:/sdl>
        $<$<COMPILE_LANGUAGE:CXX>:/permissive->
        $<$<COMPILE_LANGUAGE:CXX>:/EHsc>
        $<$<COMPILE_LANGUAGE:CXX>:/utf-8>
    )
endif()

if(vision_pipeline_USE_CUDA)
    target_compile_definitions(ai PRIVATE USE_CUDA)
    target_include_directories(ai PRIVATE
        "${SRC_DIR}/depth"
        "${SRC_DIR}/tensorrt"
    )
endif()

if(NOT vision_pipeline_USE_CUDA)
    if(NOT EXISTS "${vision_pipeline_OPENCV_INCLUDE_DIR}/opencv2/opencv.hpp" OR
       NOT EXISTS "${vision_pipeline_OPENCV_LIBRARY}" OR
       NOT EXISTS "${vision_pipeline_OPENCV_DLL}")
        message(FATAL_ERROR
            "DML build requires prebuilt OpenCV package.\n"
            "Run: powershell -ExecutionPolicy Bypass -File tools/setup_opencv_dml.ps1\n"
            "Or set custom paths via:\n"
            "  -Dvision_pipeline_OPENCV_INCLUDE_DIR=...\n"
            "  -Dvision_pipeline_OPENCV_LIBRARY=...\n"
            "  -Dvision_pipeline_OPENCV_DLL=...")
    endif()
endif()

vision_pipeline_require_file("${vision_pipeline_OPENCV_INCLUDE_DIR}/opencv2/opencv.hpp" "OpenCV headers")
vision_pipeline_require_file("${vision_pipeline_OPENCV_LIBRARY}" "OpenCV library")
vision_pipeline_require_file("${vision_pipeline_OPENCV_DLL}" "OpenCV runtime DLL")
if(vision_pipeline_CPPWINRT_INCLUDE_DIR STREQUAL "")
    message(FATAL_ERROR "C++/WinRT include directory is not set. Set vision_pipeline_CPPWINRT_INCLUDE_DIR manually.")
endif()
vision_pipeline_require_file("${vision_pipeline_CPPWINRT_INCLUDE_DIR}/winrt/base.h" "C++/WinRT headers")

target_include_directories(ai PRIVATE
    "${vision_pipeline_OPENCV_INCLUDE_DIR}"
    "${vision_pipeline_CPPWINRT_INCLUDE_DIR}"
    "${CMAKE_SOURCE_DIR}/vision_pipeline/modules/medius-capi/medius-capi-x86_64-pc-windows-msvc/include"
)
vision_pipeline_require_file(
    "${CMAKE_SOURCE_DIR}/vision_pipeline/modules/medius-capi/medius-capi-x86_64-pc-windows-msvc/lib/medius_capi.dll.lib"
    "Medius import library"
)
vision_pipeline_require_file(
    "${CMAKE_SOURCE_DIR}/vision_pipeline/modules/medius-capi/medius-capi-x86_64-pc-windows-msvc/lib/medius_capi.dll"
    "Medius runtime DLL"
)

if(NOT vision_pipeline_USE_CUDA)
    vision_pipeline_require_file("${vision_pipeline_ONNXRUNTIME_DIR}/build/native/include/onnxruntime_cxx_api.h" "ONNX Runtime headers")
    vision_pipeline_require_file("${vision_pipeline_ONNXRUNTIME_DIR}/runtimes/win-x64/native/onnxruntime.lib" "ONNX Runtime import library")
    vision_pipeline_require_file("${vision_pipeline_DIRECTML_DIR}/bin/x64-win/DirectML.dll" "DirectML runtime DLL")
    target_include_directories(ai PRIVATE "${vision_pipeline_ONNXRUNTIME_DIR}/build/native/include")
endif()

target_link_libraries(ai PRIVATE
    serial_embedded
    "${vision_pipeline_OPENCV_LIBRARY}"
    "${CMAKE_SOURCE_DIR}/vision_pipeline/modules/medius-capi/medius-capi-x86_64-pc-windows-msvc/lib/medius_capi.dll.lib"
    d3d11
    dxgi
    dwmapi
    d2d1
    setupapi
    WindowsApp
    advapi32
    comdlg32
)

if(NOT vision_pipeline_USE_CUDA)
    target_link_libraries(ai PRIVATE
        "${vision_pipeline_ONNXRUNTIME_DIR}/runtimes/win-x64/native/onnxruntime.lib"
    )
endif()

if(NOT vision_pipeline_USE_CUDA AND
   EXISTS "${vision_pipeline_DIRECTML_DIR}/include/DirectML.h" AND
   EXISTS "${vision_pipeline_DIRECTML_DIR}/bin/x64-win/DirectML.lib")
    target_include_directories(ai PRIVATE "${vision_pipeline_DIRECTML_DIR}/include")
    target_link_libraries(ai PRIVATE
        d3d12
        "${vision_pipeline_DIRECTML_DIR}/bin/x64-win/DirectML.lib"
    )
    target_compile_definitions(ai PRIVATE vision_pipeline_HAS_DIRECTML_EX)
endif()

if(vision_pipeline_USE_CUDA)
    find_package(CUDAToolkit REQUIRED)

    vision_pipeline_require_file("${vision_pipeline_TENSORRT_ROOT}/include/NvInfer.h" "TensorRT headers")
    vision_pipeline_require_file("${vision_pipeline_TENSORRT_ROOT}/lib/nvinfer_10.lib" "TensorRT nvinfer_10.lib")
    vision_pipeline_require_file("${vision_pipeline_TENSORRT_ROOT}/lib/nvonnxparser_10.lib" "TensorRT nvonnxparser_10.lib")

    target_include_directories(ai PRIVATE "${vision_pipeline_TENSORRT_ROOT}/include")
    target_link_directories(ai PRIVATE "${vision_pipeline_TENSORRT_ROOT}/lib")
    target_link_libraries(ai PRIVATE
        CUDA::cuda_driver
        CUDA::cudart
        nvinfer_10
        nvonnxparser_10
    )

    if(EXISTS "${vision_pipeline_CUDNN_ROOT}/include/13.1/cudnn.h")
        target_include_directories(ai PRIVATE "${vision_pipeline_CUDNN_ROOT}/include/13.1")
    endif()
endif()

if(vision_pipeline_COPY_RUNTIME_DLLS)
    vision_pipeline_copy_if_exists(ai "${vision_pipeline_OPENCV_DLL}")
    vision_pipeline_copy_if_exists(ai "${vision_pipeline_GHUB_MOUSE_DLL}")
    vision_pipeline_copy_if_exists(ai "${vision_pipeline_RZCTL_DLL}")
    vision_pipeline_copy_if_exists(ai "${CMAKE_SOURCE_DIR}/vision_pipeline/modules/medius-capi/medius-capi-x86_64-pc-windows-msvc/lib/medius_capi.dll")
    vision_pipeline_copy_if_exists(ai "${CMAKE_SOURCE_DIR}/vision_pipeline/modules/makcu/lib/makcu.dll")

    if(NOT vision_pipeline_USE_CUDA)
        vision_pipeline_copy_if_exists(ai "${vision_pipeline_ONNXRUNTIME_DIR}/runtimes/win-x64/native/onnxruntime.dll")
        vision_pipeline_copy_if_exists(ai "${vision_pipeline_ONNXRUNTIME_DIR}/runtimes/win-x64/native/onnxruntime_providers_shared.dll")
        vision_pipeline_copy_if_exists(ai "${vision_pipeline_ONNXRUNTIME_DIR}/runtimes/win-x64/native/onnxruntime_providers_dml.dll")
        vision_pipeline_copy_if_exists(ai "${vision_pipeline_DIRECTML_DIR}/bin/x64-win/DirectML.dll")
    endif()

    if(vision_pipeline_USE_CUDA)
        file(GLOB _tensorrt_builder_resources "${vision_pipeline_TENSORRT_ROOT}/bin/nvinfer_builder_resource_*.dll")
        foreach(_resource IN LISTS _tensorrt_builder_resources)
            vision_pipeline_copy_if_exists(ai "${_resource}")
        endforeach()

        set(_vision_pipeline_cudnn_runtime_dll "")
        set(_vision_pipeline_cudnn_runtime_candidates
            "${vision_pipeline_CUDNN_ROOT}/bin/13.1/cudnn64_9.dll"
            "${vision_pipeline_CUDNN_ROOT}/bin/12.9/cudnn64_9.dll"
            "${vision_pipeline_CUDNN_ROOT}/bin/cudnn64_9.dll"
            "${vision_pipeline_CUDNN_ROOT}/lib/13.1/x64/cudnn64_9.dll"
            "${vision_pipeline_CUDNN_ROOT}/lib/12.9/x64/cudnn64_9.dll"
            "${vision_pipeline_CUDNN_ROOT}/lib/x64/cudnn64_9.dll"
        )
        foreach(_candidate IN LISTS _vision_pipeline_cudnn_runtime_candidates)
            if(EXISTS "${_candidate}")
                set(_vision_pipeline_cudnn_runtime_dll "${_candidate}")
                break()
            endif()
        endforeach()
        if(NOT _vision_pipeline_cudnn_runtime_dll STREQUAL "")
            vision_pipeline_copy_if_exists(ai "${_vision_pipeline_cudnn_runtime_dll}")
        endif()

        vision_pipeline_copy_if_exists(ai "${vision_pipeline_TENSORRT_ROOT}/bin/nvinfer_10.dll")
        vision_pipeline_copy_if_exists(ai "${vision_pipeline_TENSORRT_ROOT}/bin/nvonnxparser_10.dll")
    endif()
endif()

if(vision_pipeline_USE_CUDA)
    vision_pipeline_remove_runtime_files(ai
        "DirectML.dll"
        "onnxruntime.dll"
        "onnxruntime_providers_*.dll")
else()
    vision_pipeline_remove_runtime_files(ai
        "cudart*.dll"
        "cudnn*.dll"
        "nvinfer*.dll"
        "nvonnxparser*.dll"
        "onnxruntime_providers_cuda.dll")
endif()

if(vision_pipeline_USE_CUDA)
    message(STATUS "vision_pipeline backend: CUDA/TensorRT")
else()
    message(STATUS "vision_pipeline backend: DirectML")
endif()
message(STATUS "OpenCV include: ${vision_pipeline_OPENCV_INCLUDE_DIR}")
message(STATUS "OpenCV lib: ${vision_pipeline_OPENCV_LIBRARY}")
if(NOT vision_pipeline_USE_CUDA)
    message(STATUS "ONNX Runtime package: ${vision_pipeline_ONNXRUNTIME_DIR}")
    message(STATUS "DirectML package: ${vision_pipeline_DIRECTML_DIR}")
endif()
message(STATUS "C++/WinRT include: ${vision_pipeline_CPPWINRT_INCLUDE_DIR}")

include(CTest)
if(BUILD_TESTING)
    add_executable(pipeline_diagnostics_tests "${CMAKE_SOURCE_DIR}/tests/pipeline_diagnostics_tests.cpp")
    target_include_directories(pipeline_diagnostics_tests PRIVATE "${SRC_DIR}")
    add_test(NAME pipeline_diagnostics_regressions COMMAND pipeline_diagnostics_tests)
    add_executable(esp32_hid_input_tests
        "${CMAKE_SOURCE_DIR}/tests/esp32_hid_input_tests.cpp"
        "${SRC_DIR}/input/esp32_hid_input.cpp"
        "${SRC_DIR}/runtime/input_state.cpp")
    target_include_directories(esp32_hid_input_tests PRIVATE "${SRC_DIR}" "${SRC_DIR}/input" "${SRC_DIR}/input_devices")
    target_link_libraries(esp32_hid_input_tests PRIVATE setupapi)
    if(MSVC)
        set_target_properties(esp32_hid_input_tests PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
        target_compile_options(esp32_hid_input_tests PRIVATE /W3 /permissive- /EHsc)
    endif()
    add_test(NAME esp32_hid_input_regressions COMMAND esp32_hid_input_tests)
    add_executable(esp32_firmware_tests "${CMAKE_SOURCE_DIR}/firmware/esp32_s3/tests/firmware_protocol_test.cpp")
    target_include_directories(esp32_firmware_tests PRIVATE "${CMAKE_SOURCE_DIR}/firmware/esp32_s3/tests/fakes")
    if(MSVC)
        set_target_properties(esp32_firmware_tests PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
        target_compile_options(esp32_firmware_tests PRIVATE /W3 /permissive- /EHsc)
    endif()
    add_test(NAME esp32_firmware_regressions COMMAND esp32_firmware_tests)
    add_executable(esp32_firmware_host_tests "${CMAKE_SOURCE_DIR}/firmware/esp32_s3/tests/firmware_protocol_test.cpp")
    target_include_directories(esp32_firmware_host_tests PRIVATE "${CMAKE_SOURCE_DIR}/firmware/esp32_s3/tests/fakes/host" "${CMAKE_SOURCE_DIR}/firmware/esp32_s3/tests/fakes")
    target_compile_definitions(esp32_firmware_host_tests PRIVATE ENABLE_USB_HOST_VICTRIX)
    if(MSVC)
        set_target_properties(esp32_firmware_host_tests PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
        target_compile_options(esp32_firmware_host_tests PRIVATE /W3 /permissive- /EHsc)
    endif()
    add_test(NAME esp32_firmware_host_regressions COMMAND esp32_firmware_host_tests)
    find_package(Python3 COMPONENTS Interpreter QUIET)
    if(Python3_Interpreter_FOUND)
        add_test(NAME workflow_mcp_protocol_regressions COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/tests/workflow_mcp_tests.py")
    endif()
    add_executable(overlay_window_geometry_tests "${CMAKE_SOURCE_DIR}/tests/overlay_window_geometry_tests.cpp")
    target_include_directories(overlay_window_geometry_tests PRIVATE "${SRC_DIR}")
    if(MSVC)
        set_target_properties(overlay_window_geometry_tests PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
        target_compile_options(overlay_window_geometry_tests PRIVATE /W3 /permissive- /EHsc)
    endif()
    add_test(NAME overlay_window_geometry_regressions COMMAND overlay_window_geometry_tests)
    # Exercise the real worker and control loop against fake input. This target
    # is backend independent and does not initialize CUDA, ORT or capture.
    add_executable(input_runtime_tests
        "${CMAKE_SOURCE_DIR}/tests/input_runtime_tests.cpp"
        "${SRC_DIR}/input_devices/mouse.cpp"
        "${SRC_DIR}/input_devices/trackerTarget.cpp"
        "${SRC_DIR}/runtime/input_state.cpp"
        "${SRC_DIR}/runtime/mouse_thread_loop.cpp"
        "${SRC_DIR}/config/config.cpp"
        "${SRC_DIR}/object_detection/detection_buffer.cpp"
        "${SRC_DIR}/nodes/node_graph.cpp"
        "${SRC_DIR}/nodes/node_config_bridge.cpp"
        "${SRC_DIR}/keyboard/keycodes.cpp"
        "${SRC_DIR}/keyboard/graph_key_state.cpp"
    )
    target_include_directories(input_runtime_tests PRIVATE
        "${SRC_DIR}"
        "${SRC_DIR}/capture"
        "${SRC_DIR}/config"
        "${SRC_DIR}/object_detection"
        "${SRC_DIR}/include"
        "${SRC_DIR}/input_devices"
        "${vision_pipeline_OPENCV_INCLUDE_DIR}"
    )
    target_compile_definitions(input_runtime_tests PRIVATE UNICODE _UNICODE _CONSOLE)
    target_link_libraries(input_runtime_tests PRIVATE "${vision_pipeline_OPENCV_LIBRARY}")
    if(MSVC)
        set_target_properties(input_runtime_tests PROPERTIES
            MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
        target_compile_options(input_runtime_tests PRIVATE /W3 /sdl /permissive- /EHsc)
    endif()
    # Both executables use the same runtime directory. Let ai stage its DLLs
    # first instead of concurrently copying the same OpenCV DLL twice.
    add_dependencies(input_runtime_tests ai)
    add_test(NAME input_runtime_regressions COMMAND input_runtime_tests)
    set_tests_properties(input_runtime_regressions PROPERTIES TIMEOUT 30)
    add_executable(node_graph_tests
        "${CMAKE_SOURCE_DIR}/tests/node_graph_tests.cpp"
        "${SRC_DIR}/nodes/node_graph.cpp")
    target_include_directories(node_graph_tests PRIVATE "${SRC_DIR}")
    if(MSVC)
        set_target_properties(node_graph_tests PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
        target_compile_options(node_graph_tests PRIVATE /W3 /permissive- /EHsc /utf-8)
    endif()
    add_test(NAME node_graph_regressions COMMAND node_graph_tests)
    add_executable(node_config_bridge_tests
        "${CMAKE_SOURCE_DIR}/tests/node_config_bridge_tests.cpp"
        "${SRC_DIR}/nodes/node_graph.cpp"
        "${SRC_DIR}/nodes/node_config_bridge.cpp"
        "${SRC_DIR}/keyboard/keycodes.cpp")
    target_include_directories(node_config_bridge_tests PRIVATE "${SRC_DIR}" "${SRC_DIR}/config")
    if(MSVC)
        set_target_properties(node_config_bridge_tests PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
        target_compile_options(node_config_bridge_tests PRIVATE /W3 /permissive- /EHsc /utf-8)
    endif()
    add_test(NAME node_config_migration COMMAND node_config_bridge_tests)
    add_executable(vision_outputs_tests
        "${CMAKE_SOURCE_DIR}/tests/vision_outputs_tests.cpp"
        "${SRC_DIR}/nodes/preview_image.cpp"
        "${SRC_DIR}/nodes/vision_outputs.cpp"
        "${SRC_DIR}/nodes/node_graph.cpp"
        "${SRC_DIR}/scr/data_collector.cpp")
    target_include_directories(vision_outputs_tests PRIVATE
        "${SRC_DIR}" "${SRC_DIR}/capture" "${SRC_DIR}/config"
        "${SRC_DIR}/include" "${SRC_DIR}/object_detection" "${SRC_DIR}/input_devices" "${vision_pipeline_OPENCV_INCLUDE_DIR}")
    target_link_libraries(vision_outputs_tests PRIVATE "${vision_pipeline_OPENCV_LIBRARY}")
    target_compile_definitions(vision_outputs_tests PRIVATE UNICODE _UNICODE _CONSOLE NOMINMAX)
    if(MSVC)
        set_target_properties(vision_outputs_tests PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
        target_compile_options(vision_outputs_tests PRIVATE /W3 /permissive- /EHsc)
    endif()
    add_dependencies(vision_outputs_tests ai)
    add_test(NAME vision_outputs_regressions COMMAND vision_outputs_tests)
    add_executable(inference_hotpath_tests
        "${CMAKE_SOURCE_DIR}/tests/inference_hotpath_tests.cpp"
        "${SRC_DIR}/object_detection/inference_hotpath.cpp"
        "${SRC_DIR}/object_detection/postProcess.cpp")
    target_include_directories(inference_hotpath_tests PRIVATE
        "${SRC_DIR}" "${SRC_DIR}/object_detection" "${vision_pipeline_OPENCV_INCLUDE_DIR}")
    target_link_libraries(inference_hotpath_tests PRIVATE "${vision_pipeline_OPENCV_LIBRARY}")
    if(MSVC)
        set_target_properties(inference_hotpath_tests PROPERTIES
            MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
        target_compile_options(inference_hotpath_tests PRIVATE /W3 /sdl /permissive- /EHsc)
    endif()
    add_dependencies(inference_hotpath_tests ai)
    add_test(NAME inference_hotpath_regressions COMMAND inference_hotpath_tests)
    set_tests_properties(inference_hotpath_regressions PROPERTIES TIMEOUT 30)
    # Exercise the actual canvas with queued ImGui input, without a native
    # window, capture, providers or physical input devices. The optional
    # --benchmark mode also measures the real D3D11 renderer offscreen.
    add_executable(node_editor_input_tests
        "${CMAKE_SOURCE_DIR}/tests/node_editor_input_tests.cpp"
        "${SRC_DIR}/config/config.cpp"
        "${SRC_DIR}/overlay/config_dirty.cpp"
        "${SRC_DIR}/overlay/node_preview.cpp"
        "${SRC_DIR}/nodes/node_graph.cpp"
        "${SRC_DIR}/nodes/node_config_bridge.cpp"
        "${SRC_DIR}/keyboard/keycodes.cpp"
        "${SRC_DIR}/imgui/imgui.cpp"
        "${SRC_DIR}/imgui/imgui_draw.cpp"
        "${SRC_DIR}/imgui/imgui_tables.cpp"
        "${SRC_DIR}/imgui/imgui_impl_dx11.cpp"
        "${SRC_DIR}/imgui/imgui_widgets.cpp")
    target_link_libraries(node_editor_input_tests PRIVATE d3d11 dxgi WindowsApp)
    set(_node_benchmark_commit "unknown")
    set(_node_benchmark_dirty "unknown")
    find_package(Git QUIET)
    if(GIT_FOUND)
        execute_process(COMMAND "${GIT_EXECUTABLE}" rev-parse --short HEAD WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
            OUTPUT_VARIABLE _node_benchmark_commit OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
        execute_process(COMMAND "${GIT_EXECUTABLE}" status --porcelain WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
            OUTPUT_VARIABLE _node_benchmark_status ERROR_QUIET)
        if(_node_benchmark_status)
            set(_node_benchmark_dirty "true")
        else()
            set(_node_benchmark_dirty "false")
        endif()
    endif()
    target_compile_definitions(node_editor_input_tests PRIVATE
        NODE_BENCHMARK_COMMIT="${_node_benchmark_commit}" NODE_BENCHMARK_DIRTY="${_node_benchmark_dirty}"
        NODE_BENCHMARK_BACKEND="$<IF:$<BOOL:${vision_pipeline_USE_CUDA}>,cuda,dml>")
    target_include_directories(node_editor_input_tests PRIVATE
        "${SRC_DIR}" "${SRC_DIR}/config" "${SRC_DIR}/keyboard"
        "${SRC_DIR}/imgui" "${vision_pipeline_OPENCV_INCLUDE_DIR}" "${vision_pipeline_CPPWINRT_INCLUDE_DIR}")
    target_compile_definitions(node_editor_input_tests PRIVATE UNICODE _UNICODE _CONSOLE NOMINMAX)
    if(MSVC)
        set_target_properties(node_editor_input_tests PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
        target_compile_options(node_editor_input_tests PRIVATE /W3 /permissive- /EHsc /utf-8)
    endif()
    add_test(NAME node_editor_input_regressions COMMAND node_editor_input_tests)
    set_tests_properties(node_editor_input_regressions PROPERTIES TIMEOUT 30)
endif()
