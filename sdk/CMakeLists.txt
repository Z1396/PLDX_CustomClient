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
    # 读取 CMake 目标/目录属性。
    get_property(_targets DIRECTORY "${directory}" PROPERTY BUILDSYSTEM_TARGETS)
    # 循环遍历：foreach(_target IN LISTS _targets)。
    foreach(_target IN LISTS _targets)
        # 条件判断：if(NOT TARGET "${_target}")。
        if(NOT TARGET "${_target}")
            # 跳过当前循环项。
            continue()
        # 代码块结束。
        endif()
        # 读取目标属性。
        get_target_property(_type "${_target}" TYPE)
        # 条件判断：if(_type STREQUAL "STATIC_LIBRARY" OR _type STREQUAL "OBJECT_LIBRARY")。
        if(_type STREQUAL "STATIC_LIBRARY" OR _type STREQUAL "OBJECT_LIBRARY")
            # 将变量内容转为小写。
            string(TOLOWER "${_target}" _lower_name)
            # 条件判断：if(_lower_name MATCHES "protobuf" OR _lower_name MATCHES "absl"。
            if(_lower_name MATCHES "protobuf" OR _lower_name MATCHES "absl"
               # 构建配置项。
               OR _lower_name MATCHES "utf8")
                # 读取目标属性。
                get_target_property(_alias "${_target}" ALIASED_TARGET)
                # 条件判断：if(_alias)。
                if(_alias)
                    # 设置目标属性。
                    set_target_properties("${_alias}" PROPERTIES POSITION_INDEPENDENT_CODE ON)
                # 条件不成立时的兜底分支。
                else()
                    # 设置目标属性。
                    set_target_properties("${_target}" PROPERTIES POSITION_INDEPENDENT_CODE ON)
                # 代码块结束。
                endif()
            # 代码块结束。
            endif()
        # 代码块结束。
        endif()
    # 代码块结束。
    endforeach()
    # 读取 CMake 目标/目录属性。
    get_property(_subdirs DIRECTORY "${directory}" PROPERTY SUBDIRECTORIES)
    # 循环遍历：foreach(_subdir IN LISTS _subdirs)。
    foreach(_subdir IN LISTS _subdirs)
        # 递归为子目录目标开启 PIC。
        _rm2027_enable_pic_for_subtree("${_subdir}")
    # 代码块结束。
    endforeach()
# 代码块结束。
endfunction()
# 递归为子目录目标开启 PIC。
_rm2027_enable_pic_for_subtree("${CMAKE_BINARY_DIR}")

# 设置变量 RM2027_SDK_INCLUDE_DIR。
set(RM2027_SDK_INCLUDE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/include")
# 设置变量 RM2027_SDK_SOURCE_DIR。
set(RM2027_SDK_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/src")
# 设置变量 RM2027_SDK_COMMON_SOURCES。
set(RM2027_SDK_COMMON_SOURCES
    # 变量/生成内容项。
    "${RM2027_SDK_SOURCE_DIR}/client.cpp"
    # 变量/生成内容项。
    "${RM2027_SDK_SOURCE_DIR}/message_codec.cpp"
    # 变量/生成内容项。
    "${RM2027_SDK_SOURCE_DIR}/message_codec_decode.cpp"
    # 变量/生成内容项。
    "${RM2027_SDK_SOURCE_DIR}/video_receiver.cpp"
    # 变量/生成内容项。
    "${CMAKE_CURRENT_SOURCE_DIR}/../src/protocol/message_metadata.cpp"
    # 变量/生成内容项。
    "${CMAKE_CURRENT_SOURCE_DIR}/../gen/messages.pb.cc"
# 代码块结束。
)

# Task 15b：复用主程序的 UDP 分片重组 / codec 探测 / FFmpeg 解码实现。
# RM2027_SDK_BUILD 关闭主程序日志抓包；perf_stats 仅提供计数，不链接 ImGui。
set(RM2027_SDK_VIDEO_SOURCES
    # 变量/生成内容项。
    "${CMAKE_CURRENT_SOURCE_DIR}/../src/io/video_stream_receiver.cpp"
    # 变量/生成内容项。
    "${CMAKE_CURRENT_SOURCE_DIR}/../src/video/video_stream_manager.cpp"
    # 变量/生成内容项。
    "${CMAKE_CURRENT_SOURCE_DIR}/../src/video/video_shards_manager.cpp"
    # 变量/生成内容项。
    "${CMAKE_CURRENT_SOURCE_DIR}/../src/video/video_decoder.cpp"
    # 变量/生成内容项。
    "${CMAKE_CURRENT_SOURCE_DIR}/../src/video/video_types.cpp"
    # 变量/生成内容项。
    "${CMAKE_CURRENT_SOURCE_DIR}/../src/video/video_stats.cpp"
    # 变量/生成内容项。
    "${CMAKE_CURRENT_SOURCE_DIR}/../src/app/perf_stats.cpp"
    # 变量/生成内容项。
    ${EMBEDDED_RESOURCE_SOURCES}
# 代码块结束。
)

# ---------------------------------------------------------------------------
# 静态 C++ SDK
# ---------------------------------------------------------------------------
add_library(rm2027_sdk STATIC ${RM2027_SDK_COMMON_SOURCES} ${RM2027_SDK_VIDEO_SOURCES})
# 设置目标头文件搜索路径。
target_include_directories(rm2027_sdk
    # 作用域关键字。
    PUBLIC
        # 变量/生成内容项。
        "${RM2027_SDK_INCLUDE_DIR}"
    # 作用域关键字。
    PRIVATE
        # 变量/生成内容项。
        "${CMAKE_CURRENT_SOURCE_DIR}/../gen"
        # 变量/生成内容项。
        "${RM2027_SDK_SOURCE_DIR}"
        # 变量/生成内容项。
        "${CMAKE_CURRENT_SOURCE_DIR}/../src"
        # 变量/生成内容项。
        "${CMAKE_CURRENT_SOURCE_DIR}/../include"
        # 变量/生成内容项。
        "${CMAKE_CURRENT_SOURCE_DIR}/../3rdparty_downloads/imgui"
        # 变量/生成内容项。
        "${GENERATED_RESOURCE_DIR}"
# 代码块结束。
)
# 设置目标编译宏定义。
target_compile_definitions(rm2027_sdk PRIVATE SPDLOG_ACTIVE_LEVEL=SPDLOG_LEVEL_INFO
                                              # 编译宏定义项。
                                              RM2027_SDK_BUILD=1)
# 设置目标链接库。
target_link_libraries(rm2027_sdk
    # 作用域关键字。
    PRIVATE
        # 链接库：spdlog::spdlog。
        spdlog::spdlog
        # 链接库：protobuf::libprotobuf-lite。
        protobuf::libprotobuf-lite
        # 链接库：async_mqtt_asio_bind。
        async_mqtt_asio_bind
        # 链接库：ffmpeg。
        ffmpeg
        # 依赖名：readerwriterqueue。
        readerwriterqueue
        # 链接库：libyuv::libyuv。
        libyuv::libyuv
# 代码块结束。
)
# 条件判断：if(TARGET utf8_validity)。
if(TARGET utf8_validity)
    # 设置目标链接库。
    target_link_libraries(rm2027_sdk PRIVATE utf8_validity)
# 代码块结束。
endif()

# ---------------------------------------------------------------------------
# 共享 C ABI：同样编译一份 SDK 源码，但使用 header-only async_mqtt/spdlog，
# 避免把未开 PIC 的 async_mqtt/boost/spdlog 静态库链进 .so。
# ---------------------------------------------------------------------------
add_library(rm2027_c SHARED
    # 变量/生成内容项。
    ${RM2027_SDK_COMMON_SOURCES}
    # 变量/生成内容项。
    ${RM2027_SDK_VIDEO_SOURCES}
    # 变量/生成内容项。
    "${RM2027_SDK_SOURCE_DIR}/rm2027_c.cpp"
    # 变量/生成内容项。
    "${RM2027_SDK_SOURCE_DIR}/rm2027_c_json.cpp"
    # 变量/生成内容项。
    "${RM2027_SDK_SOURCE_DIR}/rm2027_c_fields.cpp"
    # 变量/生成内容项。
    "${RM2027_SDK_SOURCE_DIR}/rm2027_c_video.cpp"
# 代码块结束。
)
# 设置目标属性。
set_target_properties(rm2027_c PROPERTIES
    # 目标/源文件属性项。
    POSITION_INDEPENDENT_CODE ON
    # 目标/源文件属性项。
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}"
    # 目标/源文件属性项。
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}"
# 代码块结束。
)
# 设置目标头文件搜索路径。
target_include_directories(rm2027_c
    # 作用域关键字。
    PRIVATE
        # 变量/生成内容项。
        "${RM2027_SDK_INCLUDE_DIR}"
        # 变量/生成内容项。
        "${RM2027_SDK_SOURCE_DIR}"
        # 变量/生成内容项。
        "${CMAKE_CURRENT_SOURCE_DIR}/../gen"
        # 变量/生成内容项。
        "${CMAKE_CURRENT_SOURCE_DIR}/../src"
        # 变量/生成内容项。
        "${CMAKE_CURRENT_SOURCE_DIR}/../include"
        # 变量/生成内容项。
        "${CMAKE_CURRENT_SOURCE_DIR}/../3rdparty_downloads/imgui"
        # 变量/生成内容项。
        "${GENERATED_RESOURCE_DIR}"
# 代码块结束。
)
# 设置目标编译宏定义。
target_compile_definitions(rm2027_c PRIVATE
    # 编译宏定义项。
    RM2027_C_BUILD
    # 编译宏定义项。
    RM2027_SDK_BUILD=1
    # 编译宏定义项。
    SPDLOG_HEADER_ONLY
    # 编译宏定义项。
    SPDLOG_ACTIVE_LEVEL=SPDLOG_LEVEL_INFO
# 代码块结束。
)
# 设置目标链接库。
target_link_libraries(rm2027_c
    # 作用域关键字。
    PRIVATE
        # 链接库：protobuf::libprotobuf-lite。
        protobuf::libprotobuf-lite
        # 链接库：ffmpeg。
        ffmpeg
        # 依赖名：readerwriterqueue。
        readerwriterqueue
        # 链接库：libyuv::libyuv。
        libyuv::libyuv
# 代码块结束。
)
# 条件判断：if(TARGET spdlog::spdlog_header_only)。
if(TARGET spdlog::spdlog_header_only)
    # 设置目标链接库。
    target_link_libraries(rm2027_c PRIVATE spdlog::spdlog_header_only)
# 条件不成立时的兜底分支。
else()
    # 设置目标头文件搜索路径。
    target_include_directories(rm2027_c PRIVATE
        # 变量/生成内容项。
        "${CMAKE_SOURCE_DIR}/3rdparty_downloads/spdlog/include")
# 代码块结束。
endif()
# 条件判断：if(TARGET utf8_validity)。
if(TARGET utf8_validity)
    # 设置目标链接库。
    target_link_libraries(rm2027_c PRIVATE utf8_validity)
# 代码块结束。
endif()
# 条件判断：if(TARGET async_mqtt_iface)。
if(TARGET async_mqtt_iface)
    # header-only async_mqtt：只取 include 目录与 Boost/Threads 依赖。
    target_link_libraries(rm2027_c PRIVATE async_mqtt_iface)
# 条件不成立时的兜底分支。
else()
    # 设置目标头文件搜索路径。
    target_include_directories(rm2027_c PRIVATE
        # 变量/生成内容项。
        "${CMAKE_SOURCE_DIR}/3rdparty_downloads/async_mqtt/include")
    # 设置目标链接库。
    target_link_libraries(rm2027_c PRIVATE Threads::Threads)
# 代码块结束。
endif()

# 条件判断：if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")。
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    # 设置目标编译选项。
    target_compile_options(rm2027_sdk PRIVATE -Wno-everything)
    # 设置目标编译选项。
    target_compile_options(rm2027_c PRIVATE -Wno-everything -fvisibility=hidden)
# 其他条件分支。
elseif(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    # 设置目标编译选项。
    target_compile_options(rm2027_c PRIVATE -fvisibility=hidden)
# 代码块结束。
endif()

# 只导出 rm_client_* 符号，静态依赖（protobuf/absl/Boost）不进入动态符号表。
target_link_options(rm2027_c PRIVATE
    # 构建配置项。
    "-Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/rm2027_c.map")

# ---------------------------------------------------------------------------
# 示例：只包含公开头文件。
# ---------------------------------------------------------------------------
add_executable(rm2027_sdk_api_demo examples/api_demo.cpp)
# 设置目标链接库。
target_link_libraries(rm2027_sdk_api_demo PRIVATE rm2027_sdk)
# 条件判断：if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")。
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    # 设置目标编译选项。
    target_compile_options(rm2027_sdk_api_demo PRIVATE -Wno-everything)
# 代码块结束。
endif()

# ---------------------------------------------------------------------------
# 单元测试：编码/解码边界、JSON 解析、C ABI 空指针/非法输入/重复 stop。
# ---------------------------------------------------------------------------
add_executable(rm2027_sdk_test tests/sdk_test.cpp)
# 设置目标头文件搜索路径。
target_include_directories(rm2027_sdk_test PRIVATE
    # 变量/生成内容项。
    "${RM2027_SDK_SOURCE_DIR}"
    # 变量/生成内容项。
    "${RM2027_SDK_INCLUDE_DIR}"
    # 变量/生成内容项。
    "${CMAKE_CURRENT_SOURCE_DIR}/../gen"
# 代码块结束。
)
# 设置目标链接库。
target_link_libraries(rm2027_sdk_test PRIVATE rm2027_sdk rm2027_c)
# 条件判断：if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")。
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    # 设置目标编译选项。
    target_compile_options(rm2027_sdk_test PRIVATE -Wno-everything)
# 代码块结束。
endif()
# 注册 CTest 测试项。
add_test(NAME sdk_unit COMMAND rm2027_sdk_test)

# Task 15b：视频接收器 C ABI 集成测试（UDP 分片 -> 解码 -> RGBA）。
add_executable(rm2027_video_test tests/video_receiver_test.cpp)
# 设置目标头文件搜索路径。
target_include_directories(rm2027_video_test PRIVATE
    # 变量/生成内容项。
    "${RM2027_SDK_INCLUDE_DIR}"
# 代码块结束。
)
# 设置目标编译宏定义。
target_compile_definitions(rm2027_video_test PRIVATE
    # 构建配置项。
    "RM2027_TEST_DATA_DIR=\"${CMAKE_CURRENT_SOURCE_DIR}/../tests/data\""
# 代码块结束。
)
# 设置目标链接库。
target_link_libraries(rm2027_video_test PRIVATE rm2027_c async_mqtt_asio_bind)
# 条件判断：if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")。
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    # 设置目标编译选项。
    target_compile_options(rm2027_video_test PRIVATE -Wno-everything)
# 代码块结束。
endif()
# 注册 CTest 测试项。
add_test(NAME sdk_video COMMAND rm2027_video_test)
