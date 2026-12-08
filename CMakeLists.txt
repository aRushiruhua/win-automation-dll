cmake_minimum_required(VERSION 3.15)
project(opencv_findimage VERSION 1.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# OpenCV路径（使用本仓库下载的预编译包）
set(OpenCV_DIR "${CMAKE_CURRENT_SOURCE_DIR}/tools/opencv/build/x64/vc16/lib")
find_package(OpenCV REQUIRED)
include_directories(${OpenCV_INCLUDE_DIRS})

# DLL源文件
set(SOURCES
        src/opencv_findimage.cpp
        src/opencv_findimage.h
        src/opencv_findimage.def
        src/wgc_capture.cpp
        src/wgc_capture.h
        src/input_ops.cpp
        src/msaa_ops.cpp
        src/ocr.cpp
        src/ocr.h
        src/ocr_resources.rc
        src/capture_ops.cpp
        src/capture_ops.h
        src/dbg_view_ops.cpp
        src/dbg_view_ops.h
        src/vision_ops.cpp
        src/vision_ops.h
)

# ONNX Runtime (PP-OCRv5 OCR 推理引擎)
set(ORT_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/third_party/onnxruntime/onnxruntime-win-x64-1.20.1")
include_directories(${ORT_ROOT}/include)

# 创建共享库(DLL)
add_library(opencv_findimage SHARED ${SOURCES})

# 定义导出宏 (OPENCV_FINDIMAGE_EXPORTS 用于 opencv_findimage.cpp, INPUT_OPS_EXPORTS 用于 input_ops.cpp)
target_compile_definitions(opencv_findimage PRIVATE OPENCV_FINDIMAGE_EXPORTS INPUT_OPS_EXPORTS MSAA_OPS_EXPORTS)

# 源文件使用UTF-8编码
target_compile_options(opencv_findimage PRIVATE /utf-8)

# 链接OpenCV库 + onnxruntime（OCR）
#target_link_libraries(opencv_findimage ${OpenCV_LIBS} d3d11.lib dxgi.lib windowsapp.lib oleacc.lib ole32.lib oleaut32.lib
#        "${ORT_ROOT}/lib/onnxruntime.lib")


# 链接OpenCV库 + onnxruntime（OCR）+ Media Foundation（视频采集设备枚举）
target_link_libraries(opencv_findimage ${OpenCV_LIBS} d3d11.lib dxgi.lib windowsapp.lib oleacc.lib ole32.lib oleaut32.lib mf.lib mfplat.lib
        "${ORT_ROOT}/lib/onnxruntime.lib")


# C++/WinRT 头文件路径（Windows SDK 自带）
# 根据当前使用的 Windows SDK 版本定位 cppwinrt 目录
if (CMAKE_VS_WINDOWS_TARGET_PLATFORM_VERSION)
    set(WINRT_INCLUDE "$ENV{WindowsSdkDir}Include/${CMAKE_VS_WINDOWS_TARGET_PLATFORM_VERSION}/cppwinrt")
    if (EXISTS "${WINRT_INCLUDE}")
        target_include_directories(opencv_findimage PRIVATE "${WINRT_INCLUDE}")
    endif ()
endif ()

# 设置输出目录
set_target_properties(opencv_findimage PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin
        LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib
        ARCHIVE_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib
)

# 生成后复制OpenCV运行时DLL + onnxruntime DLL到输出目录（方便Go调用）
# 注意：VS 多配置生成器会在 bin/ 下加 Release/ 子目录，使用 $<CONFIG> 适配
add_custom_command(TARGET opencv_findimage POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${OpenCV_DIR}/../bin/opencv_world4100.dll"
        "$<TARGET_FILE_DIR:opencv_findimage>/opencv_world4100.dll"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${OpenCV_DIR}/../bin/opencv_videoio_ffmpeg4100_64.dll"
        "$<TARGET_FILE_DIR:opencv_findimage>/opencv_videoio_ffmpeg4100_64.dll"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${ORT_ROOT}/lib/onnxruntime.dll"
        "$<TARGET_FILE_DIR:opencv_findimage>/onnxruntime.dll"
        COMMENT "复制OpenCV和onnxruntime运行时DLL到输出目录"
)
