# RM2027 独立通信 SDK（Task15/16）。
#
# 目标：
#   rm2027_sdk     —— 静态 C++ 库（pimpl Client + 原生消息结构）
#   rm2027_c       —— 共享库，句柄式 C ABI（供 ctypes/其他语言加载）
#
# 复用仓库已有的 async_mqtt / protobuf Lite / spdlog 与 gen/messages.pb.cc、
# src/protocol/message_metadata.cpp；不复制协议定义。

# ---------------------------------------------------------------------------
# PIC：C ABI 共享库必须链接 PIC 版 protobuf。仓库默认构建静态 protobuf/absl
# 时未开 PIC，这里只对 protobuf/utf8/absl 目标打开 POSITION_INDEPENDENT_CODE，
# 不修改任何源码或协议。
# ---------------------------------------------------------------------------
function(_rm2027_enable_pic_for_subtree directory)
    get_property(_targets DIRECTORY "${directory}" PROPERTY BUILDSYSTEM_TARGETS)
    foreach(_target IN LISTS _targets)
        if(NOT TARGET "${_target}")
            continue()
        endif()
        get_target_property(_type "${_target}" TYPE)
        if(_type STREQUAL "STATIC_LIBRARY" OR _type STREQUAL "OBJECT_LIBRARY")
            string(TOLOWER "${_target}" _lower_name)
            if(_lower_name MATCHES "protobuf" OR _lower_name MATCHES "absl"
               OR _lower_name MATCHES "utf8")
                get_target_property(_alias "${_target}" ALIASED_TARGET)
                if(_alias)
                    set_target_properties("${_alias}" PROPERTIES POSITION_INDEPENDENT_CODE ON)
                else()
                    set_target_properties("${_target}" PROPERTIES POSITION_INDEPENDENT_CODE ON)
                endif()
            endif()
        endif()
    endforeach()
    get_property(_subdirs DIRECTORY "${directory}" PROPERTY SUBDIRECTORIES)
    foreach(_subdir IN LISTS _subdirs)
        _rm2027_enable_pic_for_subtree("${_subdir}")
    endforeach()
endfunction()
_rm2027_enable_pic_for_subtree("${CMAKE_BINARY_DIR}")

set(RM2027_SDK_INCLUDE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/include")
set(RM2027_SDK_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/src")
set(RM2027_SDK_COMMON_SOURCES
    "${RM2027_SDK_SOURCE_DIR}/client.cpp"
    "${RM2027_SDK_SOURCE_DIR}/message_codec.cpp"
    "${RM2027_SDK_SOURCE_DIR}/message_codec_decode.cpp"
    "${RM2027_SDK_SOURCE_DIR}/video_receiver.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../src/protocol/message_metadata.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../gen/messages.pb.cc"
)

# Task 15b：复用主程序的 UDP 分片重组 / codec 探测 / FFmpeg 解码实现。
# RM2027_SDK_BUILD 关闭主程序日志抓包；perf_stats 仅提供计数，不链接 ImGui。
set(RM2027_SDK_VIDEO_SOURCES
    "${CMAKE_CURRENT_SOURCE_DIR}/../src/io/video_stream_receiver.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../src/video/video_stream_manager.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../src/video/video_shards_manager.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../src/video/video_decoder.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../src/video/video_types.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../src/video/video_stats.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../src/app/perf_stats.cpp"
    ${EMBEDDED_RESOURCE_SOURCES}
)

# ---------------------------------------------------------------------------
# 静态 C++ SDK
# ---------------------------------------------------------------------------
add_library(rm2027_sdk STATIC ${RM2027_SDK_COMMON_SOURCES} ${RM2027_SDK_VIDEO_SOURCES})
target_include_directories(rm2027_sdk
    PUBLIC
        "${RM2027_SDK_INCLUDE_DIR}"
    PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/../gen"
        "${RM2027_SDK_SOURCE_DIR}"
        "${CMAKE_CURRENT_SOURCE_DIR}/../src"
        "${CMAKE_CURRENT_SOURCE_DIR}/../include"
        "${CMAKE_CURRENT_SOURCE_DIR}/../3rdparty_downloads/imgui"
        "${GENERATED_RESOURCE_DIR}"
)
target_compile_definitions(rm2027_sdk PRIVATE SPDLOG_ACTIVE_LEVEL=SPDLOG_LEVEL_INFO
                                              RM2027_SDK_BUILD=1)
target_link_libraries(rm2027_sdk
    PRIVATE
        spdlog::spdlog
        protobuf::libprotobuf-lite
        async_mqtt_asio_bind
        ffmpeg
        readerwriterqueue
        libyuv::libyuv
)
if(TARGET utf8_validity)
    target_link_libraries(rm2027_sdk PRIVATE utf8_validity)
endif()

# ---------------------------------------------------------------------------
# 共享 C ABI：同样编译一份 SDK 源码，但使用 header-only async_mqtt/spdlog，
# 避免把未开 PIC 的 async_mqtt/boost/spdlog 静态库链进 .so。
# ---------------------------------------------------------------------------
add_library(rm2027_c SHARED
    ${RM2027_SDK_COMMON_SOURCES}
    ${RM2027_SDK_VIDEO_SOURCES}
    "${RM2027_SDK_SOURCE_DIR}/rm2027_c.cpp"
    "${RM2027_SDK_SOURCE_DIR}/rm2027_c_json.cpp"
    "${RM2027_SDK_SOURCE_DIR}/rm2027_c_fields.cpp"
    "${RM2027_SDK_SOURCE_DIR}/rm2027_c_video.cpp"
)
set_target_properties(rm2027_c PROPERTIES
    POSITION_INDEPENDENT_CODE ON
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}"
)
target_include_directories(rm2027_c
    PRIVATE
        "${RM2027_SDK_INCLUDE_DIR}"
        "${RM2027_SDK_SOURCE_DIR}"
        "${CMAKE_CURRENT_SOURCE_DIR}/../gen"
        "${CMAKE_CURRENT_SOURCE_DIR}/../src"
        "${CMAKE_CURRENT_SOURCE_DIR}/../include"
        "${CMAKE_CURRENT_SOURCE_DIR}/../3rdparty_downloads/imgui"
        "${GENERATED_RESOURCE_DIR}"
)
target_compile_definitions(rm2027_c PRIVATE
    RM2027_C_BUILD
    RM2027_SDK_BUILD=1
    SPDLOG_HEADER_ONLY
    SPDLOG_ACTIVE_LEVEL=SPDLOG_LEVEL_INFO
)
target_link_libraries(rm2027_c
    PRIVATE
        protobuf::libprotobuf-lite
        ffmpeg
        readerwriterqueue
        libyuv::libyuv
)
if(TARGET spdlog::spdlog_header_only)
    target_link_libraries(rm2027_c PRIVATE spdlog::spdlog_header_only)
else()
    target_include_directories(rm2027_c PRIVATE
        "${CMAKE_SOURCE_DIR}/3rdparty_downloads/spdlog/include")
endif()
if(TARGET utf8_validity)
    target_link_libraries(rm2027_c PRIVATE utf8_validity)
endif()
if(TARGET async_mqtt_iface)
    # header-only async_mqtt：只取 include 目录与 Boost/Threads 依赖。
    target_link_libraries(rm2027_c PRIVATE async_mqtt_iface)
else()
    target_include_directories(rm2027_c PRIVATE
        "${CMAKE_SOURCE_DIR}/3rdparty_downloads/async_mqtt/include")
    target_link_libraries(rm2027_c PRIVATE Threads::Threads)
endif()

if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    target_compile_options(rm2027_sdk PRIVATE -Wno-everything)
    target_compile_options(rm2027_c PRIVATE -Wno-everything -fvisibility=hidden)
elseif(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    target_compile_options(rm2027_c PRIVATE -fvisibility=hidden)
endif()

# 只导出 rm_client_* 符号，静态依赖（protobuf/absl/Boost）不进入动态符号表。
target_link_options(rm2027_c PRIVATE
    "-Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/rm2027_c.map")

# ---------------------------------------------------------------------------
# 示例：只包含公开头文件。
# ---------------------------------------------------------------------------
add_executable(rm2027_sdk_api_demo examples/api_demo.cpp)
target_link_libraries(rm2027_sdk_api_demo PRIVATE rm2027_sdk)
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    target_compile_options(rm2027_sdk_api_demo PRIVATE -Wno-everything)
endif()

# ---------------------------------------------------------------------------
# 单元测试：编码/解码边界、JSON 解析、C ABI 空指针/非法输入/重复 stop。
# ---------------------------------------------------------------------------
add_executable(rm2027_sdk_test tests/sdk_test.cpp)
target_include_directories(rm2027_sdk_test PRIVATE
    "${RM2027_SDK_SOURCE_DIR}"
    "${RM2027_SDK_INCLUDE_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/../gen"
)
target_link_libraries(rm2027_sdk_test PRIVATE rm2027_sdk rm2027_c)
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    target_compile_options(rm2027_sdk_test PRIVATE -Wno-everything)
endif()
add_test(NAME sdk_unit COMMAND rm2027_sdk_test)

# Task 15b：视频接收器 C ABI 集成测试（UDP 分片 -> 解码 -> RGBA）。
add_executable(rm2027_video_test tests/video_receiver_test.cpp)
target_include_directories(rm2027_video_test PRIVATE
    "${RM2027_SDK_INCLUDE_DIR}"
)
target_compile_definitions(rm2027_video_test PRIVATE
    "RM2027_TEST_DATA_DIR=\"${CMAKE_CURRENT_SOURCE_DIR}/../tests/data\""
)
target_link_libraries(rm2027_video_test PRIVATE rm2027_c async_mqtt_asio_bind)
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    target_compile_options(rm2027_video_test PRIVATE -Wno-everything)
endif()
add_test(NAME sdk_video COMMAND rm2027_video_test)
