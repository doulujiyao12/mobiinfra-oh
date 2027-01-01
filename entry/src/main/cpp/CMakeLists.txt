cmake_minimum_required(VERSION 3.19)
project(mnnllm)

if(OHOS_ARCH STREQUAL "x86_64")
    add_library(entry SHARED napi_stub.cpp)
elseif(OHOS_ARCH STREQUAL "arm64-v8a")
    include(inference_sdk/verify.cmake)
    include(pc_npu/verify.cmake)
    add_library(entry SHARED napi_init.cpp)
    target_include_directories(entry PRIVATE inference_sdk/include)
    target_link_directories(entry PRIVATE "${MOBI_SDK_LIB_DIR}")
    target_link_libraries(entry PRIVATE mobi_inference librawfile.z.so dl)
else()
    message(FATAL_ERROR "Unsupported inference architecture: ${OHOS_ARCH}")
endif()

target_link_libraries(entry PUBLIC libace_napi.z.so libhilog_ndk.z.so)
target_sources(entry PRIVATE recording/RecordingScreenCapture.cpp recording/RecordingCpu.cpp)
target_link_libraries(entry PUBLIC libnative_avscreen_capture.so libnative_media_core.so)
target_compile_features(entry PRIVATE cxx_std_17)

# Do not let this module's static runtime interpose C++ exceptions in other engines.
set_property(TARGET entry APPEND_STRING PROPERTY LINK_FLAGS
    " -Wl,--exclude-libs=libc++_static.a -Wl,--exclude-libs=libc++abi.a -Wl,--exclude-libs=libunwind.a")
