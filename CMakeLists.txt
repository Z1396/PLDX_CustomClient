# ---------------------------------------------------------------------------
# 工程与全局语言设置
# ---------------------------------------------------------------------------
# 最低 CMake 版本需兼容 FetchContent、target_precompile_headers 等现有用法。
cmake_minimum_required(VERSION 3.12)
# 主程序工程名；SDK 作为子目录加入，不单独定义 project。
project(RoboGo)

# 所有未单独覆盖语言标准的 C++ 目标统一使用 C++23。
set(CMAKE_CXX_STANDARD 23)
# 编译器不支持 C++23 时直接报错，而不是静默降级到旧标准。
set(CMAKE_CXX_STANDARD_REQUIRED ON)
# 编译器诊断始终带颜色，便于在终端定位警告和错误。
set(CMAKE_COLOR_DIAGNOSTICS ON)
# 导出完整 compile_commands.json，供 clangd_db 目标裁剪后建立代码索引。
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# ---------------------------------------------------------------------------
# 编译/链接加速（可选，未安装对应工具时自动跳过）：
# · ccache —— 缓存每个 TU 的目标文件；改一个文件只重编它，清理重建/切分支命中率高。
#   注意：项目使用 PCH，ccache 需要 sloppiness=pch_defines,time_macros 才能命中；
#   tools/setup_ubuntu.sh 会自动写入该配置。
# · mold   —— 并行链接器；本项目要链入静态 protobuf/Boost，ld 链接偏慢。
# 关闭：-DROBOGO_USE_CCACHE=OFF / -DROBOGO_USE_MOLD=OFF。
# ---------------------------------------------------------------------------
option(ROBOGO_USE_CCACHE "用 ccache 缓存编译结果（若已安装）" ON)
# 条件判断：if(ROBOGO_USE_CCACHE)。
if(ROBOGO_USE_CCACHE)
    # 查找可执行程序：find_program(ROBOGO_CCACHE_PROGRAM ccache)。
    find_program(ROBOGO_CCACHE_PROGRAM ccache)
    # 条件判断：if(ROBOGO_CCACHE_PROGRAM AND NOT CMAKE_CXX_COMPILER_LAUNCHER)。
    if(ROBOGO_CCACHE_PROGRAM AND NOT CMAKE_CXX_COMPILER_LAUNCHER)
        # 设置变量 CMAKE_CXX_COMPILER_LAUNCHER。
        set(CMAKE_CXX_COMPILER_LAUNCHER "${ROBOGO_CCACHE_PROGRAM}" CACHE STRING "C++ 编译器启动器" FORCE)
        # 设置变量 CMAKE_C_COMPILER_LAUNCHER。
        set(CMAKE_C_COMPILER_LAUNCHER "${ROBOGO_CCACHE_PROGRAM}" CACHE STRING "C 编译器启动器" FORCE)
        # 输出配置阶段状态/错误信息。
        message(STATUS "编译加速：ccache = ${ROBOGO_CCACHE_PROGRAM}")
    # 代码块结束。
    endif()
# 代码块结束。
endif()

# 声明构建选项 ROBOGO_USE_MOLD。
option(ROBOGO_USE_MOLD "用 mold 作为链接器（若已安装）" ON)
# 条件判断：if(ROBOGO_USE_MOLD)。
if(ROBOGO_USE_MOLD)
    # 查找可执行程序：find_program(ROBOGO_MOLD_PROGRAM mold)。
    find_program(ROBOGO_MOLD_PROGRAM mold)
    # 条件判断：if(ROBOGO_MOLD_PROGRAM)。
    if(ROBOGO_MOLD_PROGRAM)
        # 用 CMAKE_*_LINKER_FLAGS 而不是 add_link_options：后者要 CMake 3.13。
        set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -fuse-ld=mold")
        # 设置变量 CMAKE_SHARED_LINKER_FLAGS。
        set(CMAKE_SHARED_LINKER_FLAGS "${CMAKE_SHARED_LINKER_FLAGS} -fuse-ld=mold")
        # 设置变量 CMAKE_MODULE_LINKER_FLAGS。
        set(CMAKE_MODULE_LINKER_FLAGS "${CMAKE_MODULE_LINKER_FLAGS} -fuse-ld=mold")
        # 输出配置阶段状态/错误信息。
        message(STATUS "链接加速：mold")
    # 代码块结束。
    endif()
# 代码块结束。
endif()

# ---------------------------------------------------------------------------
# 第三方依赖：优先使用仓库内源码，缺失时由 FetchContent 按声明下载
# ---------------------------------------------------------------------------
include(FetchContent)

# 3rdparty_downloads 中已有源码时直接复用，不再联网下载（兼容代理不可用/离线环境）。
# dep_names 是 FetchContent 使用的依赖名，dep_dirs 是对应的本地目录名，两者按下标配对。
set(dep_names glfw abseil-cpp spdlog boost async_mqtt readerwriterqueue protobuf stb_src imgui_src)
# 设置变量 dep_dirs。
set(dep_dirs glfw abseil-cpp spdlog boost async_mqtt readerwriterqueue protobuf stb imgui)
# 计算依赖列表长度。
list(LENGTH dep_names dep_count)
# 计算列表末尾下标。
math(EXPR dep_last "${dep_count} - 1")
# 逐对检查依赖目录；目录中有任意条目就把对应 FETCHCONTENT_SOURCE_DIR_* 指向本地。
foreach(i RANGE 0 ${dep_last})
    # 按下标取出依赖名或目录名。
    list(GET dep_names ${i} dep_name)
    # 按下标取出依赖名或目录名。
    list(GET dep_dirs ${i} dep_dir)
    # GLOB 只用于判断目录是否非空，不把依赖源文件加入本项目目标。
    file(GLOB dep_entries "${CMAKE_CURRENT_SOURCE_DIR}/3rdparty_downloads/${dep_dir}/*")
    # 条件判断：if(dep_entries)。
    if(dep_entries)
        # FetchContent 的源码目录变量名要求依赖名全大写。
        string(TOUPPER "${dep_name}" dep_upper)
        # FORCE 确保 CMake 缓存中的旧下载路径不会覆盖当前仓库位置。
        set(FETCHCONTENT_SOURCE_DIR_${dep_upper} "${CMAKE_CURRENT_SOURCE_DIR}/3rdparty_downloads/${dep_dir}" CACHE PATH "本地依赖源码目录" FORCE)
    # 代码块结束。
    endif()
# 代码块结束。
endforeach()

# 关闭全局 install 规则：async_mqtt 的部分 Boost 目标不可导出，其安装规则会导致 install 失败。
# 因此本工程只生成构建树内的可执行文件/库，不提供系统安装步骤。
set(CMAKE_SKIP_INSTALL_RULES ON)
# 启用 Boost 兼容目标名，满足 async_mqtt 对旧版 Boost CMake 目标的引用。
set(BOOST_ENABLE_COMPATIBILITY_TARGETS ON)
# async_mqtt 使用静态 Boost，并构建自身库目标。
set(ASYNC_MQTT_USE_STATIC_BOOST ON)
# 设置变量 ASYNC_MQTT_BUILD_LIB。
set(ASYNC_MQTT_BUILD_LIB ON)
# 只构建 protobuf Lite 运行时所需部分；关闭安装、测试、protoc 与共享库，
# 避免引入本项目未使用的工具和依赖，也缩小构建范围。
set(protobuf_INSTALL OFF)
# 设置变量 protobuf_BUILD_TESTS。
set(protobuf_BUILD_TESTS OFF)
# 设置变量 protobuf_BUILD_PROTOC_BINARIES。
set(protobuf_BUILD_PROTOC_BINARIES OFF)
# 设置变量 protobuf_BUILD_LIBPROTOC。
set(protobuf_BUILD_LIBPROTOC OFF)
# 设置变量 protobuf_BUILD_LIBUPB。
set(protobuf_BUILD_LIBUPB OFF)
# 设置变量 protobuf_LOCAL_DEPENDENCIES_ONLY。
set(protobuf_LOCAL_DEPENDENCIES_ONLY ON)
# 设置变量 protobuf_BUILD_SHARED_LIBS。
set(protobuf_BUILD_SHARED_LIBS OFF)
# 设置变量 protobuf_BUILD_PROTOBUF_LIBRARIES。
set(protobuf_BUILD_PROTOBUF_LIBRARIES OFF)
# 设置变量 protobuf_WITH_ZLIB。
set(protobuf_WITH_ZLIB OFF)
# GLFW 只构建静态库，不生成文档、安装规则；窗口/输入后端由其自身 CMake 检测。
set(GLFW_BUILD_DOCS OFF)
# 设置变量 GLFW_INSTALL。
set(GLFW_INSTALL OFF)
# 设置变量 GLFW_LIBRARY_TYPE。
set(GLFW_LIBRARY_TYPE STATIC)

# 每个 FetchContent_Declare 固定版本 URL 或 Git commit，并指定 SOURCE_DIR；
# URL_HASH 用于校验下载包，本地已有源码时上述 SOURCE_DIR/FETCHCONTENT 覆盖优先生效。
FetchContent_Declare(
    # 依赖名：glfw。
    glfw
    URL https://github.com/glfw/glfw/archive/refs/tags/3.4.tar.gz
    # 构建配置项。
    URL_HASH SHA256=c038d34200234d071fae9345bc455e4a8f2f544ab60150765d7704e08f3dac01
    # 构建配置项。
    SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/3rdparty_downloads/glfw"
    # 构建配置项。
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
# 代码块结束。
)
# 声明 FetchContent 依赖的下载来源与校验参数。
FetchContent_Declare(
    # 依赖名：abseil-cpp。
    abseil-cpp
    GIT_REPOSITORY https://github.com/abseil/abseil-cpp.git
    # May 29, 2026
    GIT_TAG fe126c727b925b7c3b2742f6f54690973216952b
    # 构建配置项。
    SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/3rdparty_downloads/abseil-cpp"
# 代码块结束。
)
# 声明 FetchContent 依赖的下载来源与校验参数。
FetchContent_Declare(
    # 依赖名：spdlog。
    spdlog
    URL https://github.com/gabime/spdlog/archive/refs/tags/v1.17.0.tar.gz
    # 构建配置项。
    URL_HASH SHA256=d8862955c6d74e5846b3f580b1605d2428b11d97a410d86e2fb13e857cd3a744
    # 构建配置项。
    SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/3rdparty_downloads/spdlog"
    # 构建配置项。
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
# 代码块结束。
)
# 声明 FetchContent 依赖的下载来源与校验参数。
FetchContent_Declare(
    # 依赖名：boost。
    boost
    URL https://github.com/boostorg/boost/releases/download/boost-1.91.0-1/boost-1.91.0-1-cmake.tar.xz
    # 构建配置项。
    URL_HASH SHA256=cc5dc5006ecbdf0051f90979be31b4eee5987d9ae14ae9fb9c03cfa43fa3cdad
    # 构建配置项。
    SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/3rdparty_downloads/boost"
    # 构建配置项。
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
    # 列表项：OVERRIDE_FIND_PACKAGE。
    OVERRIDE_FIND_PACKAGE
# 代码块结束。
)
# 声明 FetchContent 依赖的下载来源与校验参数。
FetchContent_Declare(
    # 依赖名：async_mqtt。
    async_mqtt
    URL https://github.com/redboltz/async_mqtt/archive/refs/tags/10.3.0.tar.gz
    # 构建配置项。
    URL_HASH SHA256=01daa741f970a04551c8375553bc96ce66a0bf542466a88a141863cc8c2a690c
    # 构建配置项。
    SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/3rdparty_downloads/async_mqtt"
    # 构建配置项。
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
# 代码块结束。
)
# 声明 FetchContent 依赖的下载来源与校验参数。
FetchContent_Declare(
    # 依赖名：readerwriterqueue。
    readerwriterqueue
    GIT_REPOSITORY https://github.com/cameron314/readerwriterqueue.git
    # Mar 29, 2026
    GIT_TAG 131af2c479c6ba36142ee9805e9f60fc4adfa22c
    # 构建配置项。
    SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/3rdparty_downloads/readerwriterqueue"
# 代码块结束。
)
# 声明 FetchContent 依赖的下载来源与校验参数。
FetchContent_Declare(
    # 依赖名：protobuf。
    protobuf
    URL https://github.com/protocolbuffers/protobuf/archive/refs/tags/v35.0.tar.gz
    # 构建配置项。
    URL_HASH SHA256=e127ea69dd7be4e88abdd95845fb6c30d25d96971d95827e92b70e2e910d46a1
    # 构建配置项。
    SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/3rdparty_downloads/protobuf"
    # 构建配置项。
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
# 代码块结束。
)
# 声明 FetchContent 依赖的下载来源与校验参数。
FetchContent_Declare(
    # 依赖名：stb_src。
    stb_src
    GIT_REPOSITORY https://github.com/nothings/stb.git
    # Apr 16, 2026
    GIT_TAG 31c1ad37456438565541f4919958214b6e762fb4
    # 构建配置项。
    SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/3rdparty_downloads/stb"
# 代码块结束。
)
# 声明 FetchContent 依赖的下载来源与校验参数。
FetchContent_Declare(
    # 依赖名：imgui_src。
    imgui_src
    URL https://github.com/ocornut/imgui/archive/refs/tags/v1.92.8.tar.gz
    # 构建配置项。
    URL_HASH SHA256=fecb33d33930e12ff53a34064e9d3a06c8f7c3e04408f14cd36c80e3faac863b
    # 构建配置项。
    SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/3rdparty_downloads/imgui"
    # 构建配置项。
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
# 代码块结束。
)
# 先单独展开 glfw，再展开其余依赖；MakeAvailable 会执行各第三方自己的 CMake 配置。
FetchContent_MakeAvailable(glfw)
# 拉取并加载依赖的 CMake 工程。
FetchContent_MakeAvailable(abseil-cpp spdlog boost async_mqtt readerwriterqueue protobuf imgui_src stb_src)
# stb 是头文件库：INTERFACE 目标只传播 include 路径，不产生二进制产物。
add_library(stb INTERFACE)
# 设置目标头文件搜索路径。
target_include_directories(stb INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/3rdparty_downloads/stb)
# imgui 由本项目只编译实际使用的核心 widgets/tables 与 Vulkan/GLFW 后端，
# 不直接采用上游完整示例构建，以避免不需要的演示和平台后端。
add_library(imgui STATIC
    # 变量/生成内容项。
    ${CMAKE_CURRENT_SOURCE_DIR}/3rdparty_downloads/imgui/imgui.cpp
    # 变量/生成内容项。
    ${CMAKE_CURRENT_SOURCE_DIR}/3rdparty_downloads/imgui/imgui_draw.cpp
    # 变量/生成内容项。
    ${CMAKE_CURRENT_SOURCE_DIR}/3rdparty_downloads/imgui/imgui_widgets.cpp
    # 变量/生成内容项。
    ${CMAKE_CURRENT_SOURCE_DIR}/3rdparty_downloads/imgui/imgui_tables.cpp
    # imgui_demo.cpp 未被使用（没有 ShowDemoWindow），不编入以缩短构建。
    ${CMAKE_CURRENT_SOURCE_DIR}/3rdparty_downloads/imgui/misc/cpp/imgui_stdlib.cpp
# 代码块结束。
)
# PUBLIC 使所有链接 imgui 的目标都使用同一份自定义 ImGui 配置。
target_compile_definitions(imgui PUBLIC
    # 指定项目自定义 ImGui 配置文件。
    IMGUI_USER_CONFIG="my_imgui_config.h"
# 代码块结束。
)
# 向目标追加源文件。
target_sources(imgui PRIVATE
    # 变量/生成内容项。
    ${CMAKE_CURRENT_SOURCE_DIR}/3rdparty_downloads/imgui/backends/imgui_impl_vulkan.cpp
    # 变量/生成内容项。
    ${CMAKE_CURRENT_SOURCE_DIR}/3rdparty_downloads/imgui/backends/imgui_impl_glfw.cpp
# 代码块结束。
)
# 设置目标头文件搜索路径。
target_include_directories(imgui PUBLIC
    # 变量/生成内容项。
    ${CMAKE_CURRENT_SOURCE_DIR}/3rdparty_downloads/imgui
    # 变量/生成内容项。
    ${CMAKE_CURRENT_SOURCE_DIR}/3rdparty_downloads/imgui/backends
    # 变量/生成内容项。
    ${CMAKE_CURRENT_SOURCE_DIR}/3rdparty_downloads/imgui/misc/cpp
    # 变量/生成内容项。
    ${CMAKE_CURRENT_SOURCE_DIR}/3rdparty/imgui/include
# 代码块结束。
)
# Linux：走 CMake 官方 FindVulkan 的 imported target。
# 原来直接写裸库名 vulkan，等价于 -lvulkan，依赖 loader 恰好在系统默认搜索路径里；
# 换发行版 / 交叉编译 / SDK 装在非标准位置时会静默链接失败，且拿不到头文件路径。
find_package(Vulkan REQUIRED)
# libyuv：YUV(NV12/I420)->RGBA 的 SIMD 加速转换（系统包 libyuv-dev）。
find_path(LIBYUV_INCLUDE_DIR NAMES libyuv.h)
# 查找库文件：find_library(LIBYUV_LIBRARY NAMES yuv)。
find_library(LIBYUV_LIBRARY NAMES yuv)
# 条件判断：if(NOT LIBYUV_INCLUDE_DIR OR NOT LIBYUV_LIBRARY)。
if(NOT LIBYUV_INCLUDE_DIR OR NOT LIBYUV_LIBRARY)
    # 输出配置阶段状态/错误信息。
    message(FATAL_ERROR "未找到 libyuv：请安装 libyuv-dev（sudo apt install libyuv-dev）")
# 代码块结束。
endif()
# 定义库目标。
add_library(libyuv::libyuv UNKNOWN IMPORTED)
# 设置目标属性。
set_target_properties(libyuv::libyuv PROPERTIES
    # 目标/源文件属性项。
    IMPORTED_LOCATION "${LIBYUV_LIBRARY}"
    # 目标/源文件属性项。
    INTERFACE_INCLUDE_DIRECTORIES "${LIBYUV_INCLUDE_DIR}"
# 代码块结束。
)
# glfw 与 Vulkan 是 imgui 后端的公共链接依赖，因此使用 PUBLIC 传播给 RoboGo。
target_link_libraries(imgui PUBLIC
    # 依赖名：glfw。
    glfw
    # 链接库：Vulkan::Vulkan。
    Vulkan::Vulkan
# 代码块结束。
)
# 随仓库提供的 FFmpeg 静态库/导入目标定义在独立子目录。
add_subdirectory(3rdparty/ffmpeg)

# ---------------------------------------------------------------------------
# 资源嵌入：配置阶段把图片、字体、proto 和参数集转成 C 字节数组
# ---------------------------------------------------------------------------
# 生成文件放在构建树，避免污染源码目录；所有生成源码加入主程序/SDK。
set(GENERATED_RESOURCE_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated/resource")
# 确保输出目录存在。
file(MAKE_DIRECTORY "${GENERATED_RESOURCE_DIR}")

# 仅当内容变化时替换输出文件，减少不必要的重编；temp 文件随后删除。
function(write_file_if_different output_path content)
    # 设置变量 temp_file。
    set(temp_file "${output_path}.tmp")
    # 写入临时文件。
    file(WRITE "${temp_file}" "${content}")
    # 调用外部进程执行操作。
    execute_process(
        # 外部命令参数。
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${temp_file}" "${output_path}"
        # 构建配置项。
        COMMAND_ERROR_IS_FATAL ANY
    # 代码块结束。
    )
    # 删除临时文件。
    file(REMOVE "${temp_file}")
# 代码块结束。
endfunction()

# 将一个源码树内二进制资源转换为 <generated_name>.h/.cpp 中的字节数组。
# input_relative_path 相对仓库根；generated_name 同时作为符号名前缀。
function(add_embedded_resource input_relative_path generated_name)
    # 设置变量 input_file。
    set(input_file "${CMAKE_CURRENT_SOURCE_DIR}/${input_relative_path}")
    # 设置变量 output_header。
    set(output_header "${GENERATED_RESOURCE_DIR}/${generated_name}.h")
    # 设置变量 output_source。
    set(output_source "${GENERATED_RESOURCE_DIR}/${generated_name}.cpp")

    # 读取原始字节数与十六进制内容；长度用于生成 *_data_len。
    file(SIZE "${input_file}" embedded_resource_size)
    # 读取资源文件为十六进制字符串。
    file(READ "${input_file}" embedded_resource_hex HEX)
    # 将变量内容转为小写。
    string(TOLOWER "${embedded_resource_hex}" embedded_resource_hex)

    # 每两个 hex 字符转成一个 0xNN 字节，并每 32 字节换行以控制源码行宽。
    string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1, " embedded_resource_bytes "${embedded_resource_hex}")
    # 正则转换嵌入字节数组格式。
    string(REGEX REPLACE "((0x[0-9a-f][0-9a-f], ){32})" "\\1\n    " embedded_resource_bytes "${embedded_resource_bytes}")

    # 头文件只暴露数据数组与长度两个 extern 符号。
    string(CONCAT output_header_content
        # 变量/生成内容项。
        "#pragma once\n\n"
        # 构建配置项。
        "extern const unsigned char ${generated_name}_data[];\n"
        # 构建配置项。
        "extern const unsigned int ${generated_name}_data_len;\n"
    # 代码块结束。
    )
    # 内容变化时才替换输出文件。
    write_file_if_different("${output_header}" "${output_header_content}")

    # 源文件写入实际数组与无符号 int 长度；长度必须与输入文件字节数一致。
    string(CONCAT output_source_content
        # 变量/生成内容项。
        "#include \"${generated_name}.h\"\n\n"
        # 构建配置项。
        "const unsigned char ${generated_name}_data[] = {\n"
        # 构建配置项。
        "    ${embedded_resource_bytes}\n"
        # 构建配置项。
        "};\n\n"
        # 构建配置项。
        "const unsigned int ${generated_name}_data_len = ${embedded_resource_size}u;\n"
    # 代码块结束。
    )
    # 内容变化时才替换输出文件。
    write_file_if_different("${output_source}" "${output_source_content}")

    # 输入资源变化时自动重新配置，从而重新生成数组。
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
        # 变量/生成内容项。
        "${input_file}"
    # 代码块结束。
    )
    # 累积生成的 .cpp 到调用方作用域，供主程序和 SDK 源文件列表引用。
    set(EMBEDDED_RESOURCE_SOURCES ${EMBEDDED_RESOURCE_SOURCES} "${output_source}" PARENT_SCOPE)
# 代码块结束。
endfunction()

# 必须先清空列表，再逐项追加，避免重复配置时累积旧值。
set(EMBEDDED_RESOURCE_SOURCES "")
# 注册一个需要嵌入的二进制资源。
add_embedded_resource("resources/map.png" "embedded_map_png")
# 地形分层叠加层（由 2027 高度掩膜生成，带 alpha）
add_embedded_resource("resources/map_terrain.png" "embedded_map_terrain_png")
# 注册一个需要嵌入的二进制资源。
add_embedded_resource("resources/zcool.ttf" "embedded_zcool_font")
# 注册一个需要嵌入的二进制资源。
add_embedded_resource("proto/messages.proto" "embedded_messages_proto")
# 注册一个需要嵌入的二进制资源。
add_embedded_resource("resources/hevc_param_sets_2026.h265" "embedded_hevc_param_sets_2026")

# ---------------------------------------------------------------------------
# 主程序目标：应用、协议、MQTT、视频、UI、平台后端与生成 protobuf
# ---------------------------------------------------------------------------
add_executable(RoboGo
    # 构建配置项。
    src/main.cpp
    # 构建配置项。
    src/app/application.cpp
    # 构建配置项。
    src/app/background_services.cpp
    # 构建配置项。
    src/app/config.cpp
    # 构建配置项。
    src/app/custom_control_publisher.cpp
    # 构建配置项。
    src/app/launch_options.cpp
    # 构建配置项。
    src/app/metrics_writer.cpp
    # 构建配置项。
    src/app/robot_registry.cpp
    # 构建配置项。
    src/app/perf_stats.cpp
    # 构建配置项。
    src/app/serial_bridge.cpp
    # 构建配置项。
    src/app/video_frame_converter.cpp
    # 构建配置项。
    src/app/imgui_setup.cpp
    # 构建配置项。
    src/custom_control_payload.cpp
    # 构建配置项。
    src/protocol/outgoing_validator.cpp
    # 构建配置项。
    src/protocol/radar_wire.cpp
    # 构建配置项。
    src/protocol/message_metadata.cpp
    # 构建配置项。
    src/main_window.cpp
    # 构建配置项。
    src/main_window_overlays.cpp
    # 构建配置项。
    src/mqtt/event_formatter.cpp
    # 构建配置项。
    src/mqtt/event_dedup.cpp
    # 构建配置项。
    src/mqtt/handlers_match.cpp
    # 构建配置项。
    src/mqtt/handlers_robot.cpp
    # 构建配置项。
    src/mqtt/handlers_ui.cpp
    # 构建配置项。
    src/mqtt/mqtt_router.cpp
    # 构建配置项。
    src/mqtt/protocol_stats.cpp
    # 构建配置项。
    src/keyboard_mouse_state_manager.cpp
    # 构建配置项。
    src/keyboard_mouse_publisher.cpp
    # 构建配置项。
    src/panel/bottom_panel.cpp
    # 构建配置项。
    src/panel/buff_panel.cpp
    # 构建配置项。
    src/panel/commander_panel.cpp
    # 构建配置项。
    src/panel/commander_panel_center.cpp
    # 构建配置项。
    src/panel/commander_panel_controls.cpp
    # 构建配置项。
    src/panel/commander_panel_layout.cpp
    # 构建配置项。
    src/panel/commander_panel_left.cpp
    # 构建配置项。
    src/panel/commander_panel_map.cpp
    # 构建配置项。
    src/panel/commander_panel_right.cpp
    # 构建配置项。
    src/panel/commander_panel_tabs.cpp
    # 构建配置项。
    src/panel/crosshair.cpp
    # 构建配置项。
    src/panel/header_panel.cpp
    # 构建配置项。
    src/panel/header_panel_banners.cpp
    # 构建配置项。
    src/panel/log_panel.cpp
    # 构建配置项。
    src/panel/mini_map.cpp
    # 构建配置项。
    src/panel/panel_layout.cpp
    # 构建配置项。
    src/panel/perf_panel.cpp
    # 构建配置项。
    src/panel/protocol_panel.cpp
    # 构建配置项。
    src/panel/robot_status_panel.cpp
    # 构建配置项。
    src/panel/start_panel.cpp
    # 构建配置项。
    src/panel/start_panel_assembly_panel.cpp
    # 构建配置项。
    src/panel/start_panel_common.cpp
    # 构建配置项。
    src/panel/start_panel_rows.cpp
    # 构建配置项。
    src/panel/start_panel_sections.cpp
    # 构建配置项。
    src/panel/start_panel_assembly.cpp
    # 构建配置项。
    src/panel/start_panel_login.cpp
    # 构建配置项。
    src/panel/start_panel_login_state.cpp
    # 构建配置项。
    src/logging/logging.cpp
    # 构建配置项。
    src/logging/network_capture.cpp
    # 构建配置项。
    src/io/mqtt_client.cpp
    # 构建配置项。
    src/io/mqtt_client_session.cpp
    # 构建配置项。
    src/io/mqtt_message_queue.cpp
    # 构建配置项。
    src/io/command_actions.cpp
    # 构建配置项。
    src/io/command_service.cpp
    # 构建配置项。
    src/io/serial_controller.cpp
    # 构建配置项。
    src/io/video_stream_receiver.cpp
    # 构建配置项。
    src/state/timed_state.cpp
    # 构建配置项。
    src/video/video_types.cpp
    # 构建配置项。
    src/video/video_stats.cpp
    # 构建配置项。
    src/video/video_decoder.cpp
    # 构建配置项。
    src/video/video_shards_manager.cpp
    # 构建配置项。
    src/video/video_stream_manager.cpp
    # 构建配置项。
    src/platform/linux_platform_backend.cpp
    # 构建配置项。
    src/platform/linux_platform_backend_init.cpp
    # 构建配置项。
    src/platform/linux_platform_backend_vulkan.cpp
    # 构建配置项。
    src/platform/linux_platform_backend_vulkan_setup.cpp
    # 构建配置项。
    src/platform/linux_platform_backend_frame.cpp
    # 构建配置项。
    src/platform/gpu_timestamp_pool.cpp
    # 构建配置项。
    src/platform/vulkan_texture.cpp
    # 构建配置项。
    src/platform/vulkan_texture_upload.cpp
    # 构建配置项。
    src/platform/vulkan_texture_static.cpp
    # 构建配置项。
    src/platform/vulkan_texture_video.cpp
    # 构建配置项。
    src/resource/resources.cpp
    # 构建配置项。
    gen/messages.pb.cc
    # 变量/生成内容项。
    ${EMBEDDED_RESOURCE_SOURCES}
# 代码块结束。
)
# 使用项目统一 PCH 加速编译；生成的资源 C++ 在后面单独排除 PCH。
target_precompile_headers(RoboGo PRIVATE "$<$<COMPILE_LANGUAGE:CXX>:${CMAKE_CURRENT_SOURCE_DIR}/include/pch.hpp>")
# include/ 提供公共 PCH，gen/ 提供 messages.pb.h，src/ 允许按模块路径包含，
# GENERATED_RESOURCE_DIR 提供嵌入资源声明；均仅用于 RoboGo 自身编译。
target_include_directories(RoboGo PRIVATE
    # 列表项：include。
    include
    # 列表项：gen。
    gen
    # 列表项：src。
    src
    # 变量/生成内容项。
    ${GENERATED_RESOURCE_DIR}
# 代码块结束。
)

# 日志级别：Release 只编到 INFO，DEBUG/TRACE 语句会被编译器整条剔除（连参数都不求值）；
# Debug 构建保留 TRACE 便于排查。
# 这一条直接影响帧时间：视频路径里原本每帧都有一条 SPDLOG_DEBUG，Release 下等于每帧白做一次字符串格式化。
if(CMAKE_BUILD_TYPE STREQUAL "Debug")
    # 设置目标编译宏定义。
    target_compile_definitions(RoboGo PRIVATE SPDLOG_ACTIVE_LEVEL=SPDLOG_LEVEL_TRACE)
# 条件不成立时的兜底分支。
else()
    # 设置目标编译宏定义。
    target_compile_definitions(RoboGo PRIVATE SPDLOG_ACTIVE_LEVEL=SPDLOG_LEVEL_INFO)
# 代码块结束。
endif()

# 资源实现与生成数组不使用 PCH，避免巨大字节数组受强制包含头影响。
set_source_files_properties(
    # 构建配置项。
    src/resource/resources.cpp
    # 变量/生成内容项。
    ${EMBEDDED_RESOURCE_SOURCES}
    # 目标/源文件属性项。
    PROPERTIES
    # 目标/源文件属性项。
    SKIP_PRECOMPILE_HEADERS ON
# 代码块结束。
)

# 主程序私有链接：日志、protobuf Lite、MQTT/Boost、FFmpeg、UI、
# 无锁队列、stb 与 libyuv；静态依赖不通过主程序对外传播。
target_link_libraries(RoboGo PRIVATE
    # 链接库：spdlog::spdlog。
    spdlog::spdlog
    # 链接库：utf8_validity。
    utf8_validity
    # 链接库：protobuf::libprotobuf-lite。
    protobuf::libprotobuf-lite
    # 链接库：async_mqtt_asio_bind。
    async_mqtt_asio_bind
    # 链接库：ffmpeg。
    ffmpeg
    # 链接库：imgui。
    imgui
    # 依赖名：readerwriterqueue。
    readerwriterqueue
    # 链接库：stb。
    stb
    # 链接库：libyuv::libyuv。
    libyuv::libyuv
# 代码块结束。
)

# 拆分全局 PCH 后，第三方头改由各 TU 显式包含，原本只在构建 PCH 时报一次的风格类诊断
# 会成倍放大（实测 99% 的 warning 来自 boost/spdlog/imgui/ffmpeg，而非项目源码）。
# 先关掉全部诊断组，随后再开 -Wall/-Wextra，保留项目代码的基础诊断；不改变生成代码。
# 注意顺序：-Wno-everything 必须在 -Wall/-Wextra 之前，否则会把它们一起关掉。
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    # 设置目标编译选项。
    target_compile_options(RoboGo PRIVATE -Wno-everything)
# 代码块结束。
endif()

# 条件判断：if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" OR CMAKE_CXX_COMPILER_ID STREQUAL "Clang")。
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" OR CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
    # 项目代码保留基础警告；Clang 已在上面先屏蔽第三方诊断组。
    target_compile_options(RoboGo PRIVATE -Wall -Wextra)
    # 嵌入资源是大段只读字节，关闭其调试信息以减小 Debug 产物和链接开销。
    set_source_files_properties(
        # 变量/生成内容项。
        ${EMBEDDED_RESOURCE_SOURCES}
        # 目标/源文件属性项。
        PROPERTIES
        # 目标/源文件属性项。
        COMPILE_FLAGS -g0
    # 代码块结束。
    )
# 代码块结束。
endif()

# ---------------------------------------------------------------------------
# 单元测试：只覆盖纯逻辑（载荷布局 / 发布节流 / 事件文案 / ID 映射），不依赖 ImGui 与平台后端。
# 构建：cmake --build build/linux-release --target RoboGoTests
# 运行：ctest --test-dir build/linux-release --output-on-failure
# ---------------------------------------------------------------------------
# 启用 CTest；下列每个 add_test 对应一个独立测试可执行文件或测试组。
enable_testing()

# 主逻辑单元测试：复用少量协议/状态源文件，避免链接整个 UI 和平台后端。
add_executable(RoboGoTests
    # 构建配置项。
    tests/test_main.cpp
    # 构建配置项。
    tests/test_ui_text.cpp
    # 构建配置项。
    tests/test_identity.cpp
    # 构建配置项。
    tests/test_referee.cpp
    # 构建配置项。
    tests/test_publish_gate.cpp
    # 构建配置项。
    src/app/robot_registry.cpp
    # 构建配置项。
    src/custom_control_payload.cpp
    # 构建配置项。
    src/protocol/outgoing_validator.cpp
    # 构建配置项。
    src/protocol/radar_wire.cpp
    # 构建配置项。
    src/protocol/message_metadata.cpp
    # 构建配置项。
    src/mqtt/event_formatter.cpp
    # 构建配置项。
    src/mqtt/event_dedup.cpp
    # 构建配置项。
    gen/messages.pb.cc
# 代码块结束。
)
# 设置目标头文件搜索路径。
target_include_directories(RoboGoTests PRIVATE include gen src tests)
# 为目标启用预编译头。
target_precompile_headers(RoboGoTests PRIVATE "$<$<COMPILE_LANGUAGE:CXX>:${CMAKE_CURRENT_SOURCE_DIR}/include/pch.hpp>")
# 条件判断：if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")。
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    # 设置目标编译选项。
    target_compile_options(RoboGoTests PRIVATE -Wno-everything -Wall -Wextra)
# 代码块结束。
endif()
# 设置目标编译宏定义。
target_compile_definitions(RoboGoTests PRIVATE SPDLOG_ACTIVE_LEVEL=SPDLOG_LEVEL_INFO)
# 设置目标链接库。
target_link_libraries(RoboGoTests PRIVATE
    # 链接库：spdlog::spdlog。
    spdlog::spdlog
    # 链接库：utf8_validity。
    utf8_validity
    # 链接库：protobuf::libprotobuf-lite。
    protobuf::libprotobuf-lite
    # 链接库：async_mqtt_asio_bind。
    async_mqtt_asio_bind
    # 链接库：ffmpeg。
    ffmpeg
    # 链接库：imgui。
    imgui
    # 依赖名：readerwriterqueue。
    readerwriterqueue
    # 链接库：stb。
    stb
# 代码块结束。
)
# 注册 CTest 测试项。
add_test(NAME robogo_unit COMMAND RoboGoTests)

# ---------------------------------------------------------------------------
# 视频独立测试：固定 Annex-B 字节序列、可控时钟速率、UDP 分片计数和 FFmpeg 能力探测。
# 不依赖网络、窗口、GPU 或真实相机。
# ---------------------------------------------------------------------------
add_executable(VideoStatsTests
    # 构建配置项。
    tests/video_stats_test.cpp
    # 构建配置项。
    src/app/perf_stats.cpp
    # 构建配置项。
    src/video/video_types.cpp
    # 构建配置项。
    src/video/video_stats.cpp
# 代码块结束。
)
# 设置目标头文件搜索路径。
target_include_directories(VideoStatsTests PRIVATE include src ${GENERATED_RESOURCE_DIR})
# 为目标启用预编译头。
target_precompile_headers(VideoStatsTests PRIVATE "$<$<COMPILE_LANGUAGE:CXX>:${CMAKE_CURRENT_SOURCE_DIR}/include/pch.hpp>")
# 设置目标编译宏定义。
target_compile_definitions(VideoStatsTests PRIVATE SPDLOG_ACTIVE_LEVEL=SPDLOG_LEVEL_INFO)
# 条件判断：if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")。
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    # 设置目标编译选项。
    target_compile_options(VideoStatsTests PRIVATE -Wno-everything -Wall -Wextra)
# 代码块结束。
endif()
# 设置目标链接库。
target_link_libraries(VideoStatsTests PRIVATE spdlog::spdlog imgui readerwriterqueue ffmpeg)
# 注册 CTest 测试项。
add_test(NAME video_stats COMMAND VideoStatsTests)

# 性能配置：TOML 往返保留、范围校验和命令行覆盖；使用临时工作目录，不读写仓库 config.toml。
add_executable(ConfigTests
    # 构建配置项。
    tests/config_test.cpp
    # 构建配置项。
    src/app/config.cpp
    # 构建配置项。
    src/app/string_utils.hpp
# 代码块结束。
)
# 设置目标头文件搜索路径。
target_include_directories(ConfigTests PRIVATE include src ${GENERATED_RESOURCE_DIR})
# 为目标启用预编译头。
target_precompile_headers(ConfigTests PRIVATE "$<$<COMPILE_LANGUAGE:CXX>:${CMAKE_CURRENT_SOURCE_DIR}/include/pch.hpp>")
# 设置目标编译宏定义。
target_compile_definitions(ConfigTests PRIVATE SPDLOG_ACTIVE_LEVEL=SPDLOG_LEVEL_INFO)
# 条件判断：if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")。
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    # 设置目标编译选项。
    target_compile_options(ConfigTests PRIVATE -Wno-everything -Wall -Wextra)
# 代码块结束。
endif()
# 设置目标链接库。
target_link_libraries(ConfigTests PRIVATE spdlog::spdlog)
# 注册 CTest 测试项。
add_test(NAME config_tests COMMAND ConfigTests)

# 异步指标落盘：JSON 转义、后台 flush 和大小轮转。
add_executable(MetricsWriterTests
    # 构建配置项。
    tests/metrics_writer_test.cpp
    # 构建配置项。
    src/app/metrics_writer.cpp
    # 构建配置项。
    src/app/perf_stats.cpp
    # 构建配置项。
    src/video/video_types.cpp
    # 构建配置项。
    src/video/video_stats.cpp
# 代码块结束。
)
# 设置目标头文件搜索路径。
target_include_directories(MetricsWriterTests PRIVATE
    # 构建配置项。
    include src gen ${GENERATED_RESOURCE_DIR}
    # 变量/生成内容项。
    ${CMAKE_CURRENT_SOURCE_DIR}/3rdparty_downloads/imgui
    # 变量/生成内容项。
    ${CMAKE_CURRENT_SOURCE_DIR}/3rdparty/ffmpeg/include
# 代码块结束。
)
# 为目标启用预编译头。
target_precompile_headers(MetricsWriterTests PRIVATE "$<$<COMPILE_LANGUAGE:CXX>:${CMAKE_CURRENT_SOURCE_DIR}/include/pch.hpp>")
# 设置目标编译宏定义。
target_compile_definitions(MetricsWriterTests PRIVATE SPDLOG_ACTIVE_LEVEL=SPDLOG_LEVEL_INFO)
# 条件判断：if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")。
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    # 设置目标编译选项。
    target_compile_options(MetricsWriterTests PRIVATE -Wno-everything -Wall -Wextra)
# 代码块结束。
endif()
# 设置目标链接库。
target_link_libraries(MetricsWriterTests PRIVATE spdlog::spdlog imgui readerwriterqueue ffmpeg)
# 注册 CTest 测试项。
add_test(NAME metrics_writer_tests COMMAND MetricsWriterTests)

# 视频热路径纯策略：转换前水位、上传超时/设备错误分类。
add_executable(VideoFlowPolicyTests tests/video_flow_policy_test.cpp)
# 设置目标头文件搜索路径。
target_include_directories(VideoFlowPolicyTests PRIVATE include src)
# 指定目标所需的 C++ 标准特性。
target_compile_features(VideoFlowPolicyTests PRIVATE cxx_std_23)
# 注册 CTest 测试项。
add_test(NAME video_flow_policy COMMAND VideoFlowPolicyTests)

# 视频帧队列：验证满队列回收、清空与多线程生产/消费不会重复归还。
add_executable(VideoFrameQueueTests tests/video_frame_queue_test.cpp)
# 设置目标头文件搜索路径。
target_include_directories(VideoFrameQueueTests PRIVATE include src ${GENERATED_RESOURCE_DIR})
# 为目标启用预编译头。
target_precompile_headers(VideoFrameQueueTests PRIVATE "$<$<COMPILE_LANGUAGE:CXX>:${CMAKE_CURRENT_SOURCE_DIR}/include/pch.hpp>")
# 指定目标所需的 C++ 标准特性。
target_compile_features(VideoFrameQueueTests PRIVATE cxx_std_23)
# 设置目标链接库。
target_link_libraries(VideoFrameQueueTests PRIVATE spdlog::spdlog readerwriterqueue Threads::Threads)
# 注册 CTest 测试项。
add_test(NAME video_frame_queue COMMAND VideoFrameQueueTests)

# MQTT 有界合并队列：FIFO、最新状态覆盖、背压和停止唤醒。
add_executable(MqttMessageQueueTests
    # 构建配置项。
    tests/mqtt_message_queue_test.cpp
    # 构建配置项。
    src/io/mqtt_message_queue.cpp
# 代码块结束。
)
# 设置目标头文件搜索路径。
target_include_directories(MqttMessageQueueTests PRIVATE include src)
# 指定目标所需的 C++ 标准特性。
target_compile_features(MqttMessageQueueTests PRIVATE cxx_std_23)
# 查找外部包：find_package(Threads REQUIRED)。
find_package(Threads REQUIRED)
# 设置目标链接库。
target_link_libraries(MqttMessageQueueTests PRIVATE Threads::Threads)
# 注册 CTest 测试项。
add_test(NAME mqtt_message_queue COMMAND MqttMessageQueueTests)

# 呈现模式与 GPU timestamp 的纯函数契约，不创建 Vulkan 设备。
add_executable(PresentTimestampTests tests/present_timestamp_test.cpp)
# 设置目标头文件搜索路径。
target_include_directories(PresentTimestampTests PRIVATE include src)
# 指定目标所需的 C++ 标准特性。
target_compile_features(PresentTimestampTests PRIVATE cxx_std_23)
# 注册 CTest 测试项。
add_test(NAME present_timestamp COMMAND PresentTimestampTests)

# 定义可执行目标。
add_executable(VideoReceiverTests
    # 构建配置项。
    tests/video_receiver_test.cpp
    # 构建配置项。
    src/video/video_shards_manager.cpp
    # 构建配置项。
    src/video/video_types.cpp
    # 构建配置项。
    src/video/video_decoder.cpp
    # 构建配置项。
    src/video/video_stats.cpp
    # 构建配置项。
    src/app/perf_stats.cpp
    # 构建配置项。
    src/logging/logging.cpp
    # 构建配置项。
    src/logging/network_capture.cpp
    # 变量/生成内容项。
    ${EMBEDDED_RESOURCE_SOURCES}
# 代码块结束。
)
# 设置目标头文件搜索路径。
target_include_directories(VideoReceiverTests PRIVATE include gen src ${GENERATED_RESOURCE_DIR})
# 为目标启用预编译头。
target_precompile_headers(VideoReceiverTests PRIVATE "$<$<COMPILE_LANGUAGE:CXX>:${CMAKE_CURRENT_SOURCE_DIR}/include/pch.hpp>")
# 设置目标编译宏定义。
target_compile_definitions(VideoReceiverTests PRIVATE SPDLOG_ACTIVE_LEVEL=SPDLOG_LEVEL_INFO)
# 条件判断：if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")。
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    # 设置目标编译选项。
    target_compile_options(VideoReceiverTests PRIVATE -Wno-everything -Wall -Wextra)
# 代码块结束。
endif()
# 设置目标链接库。
target_link_libraries(VideoReceiverTests PRIVATE
    # 链接库：spdlog::spdlog。
    spdlog::spdlog
    # 链接库：utf8_validity。
    utf8_validity
    # 链接库：protobuf::libprotobuf-lite。
    protobuf::libprotobuf-lite
    # 链接库：async_mqtt_asio_bind。
    async_mqtt_asio_bind
    # 链接库：ffmpeg。
    ffmpeg
    # 链接库：imgui。
    imgui
    # 依赖名：readerwriterqueue。
    readerwriterqueue
    # 链接库：stb。
    stb
    # 链接库：libyuv::libyuv。
    libyuv::libyuv
# 代码块结束。
)
# 注册 CTest 测试项。
add_test(NAME video_receiver COMMAND VideoReceiverTests)

# Task 12b：HEVC 编码参数矩阵。直接链接随附 FFmpeg 的 libx265，逐项验证
# 分辨率/GOP/B 帧/intra-refresh/10bit/4:4:4，并回读解码校验。
add_executable(HevcEncodeMatrix tests/hevc_encode_matrix.cpp)
# 设置目标链接库。
target_link_libraries(HevcEncodeMatrix PRIVATE ffmpeg)
# 条件判断：if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")。
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    # 设置目标编译选项。
    target_compile_options(HevcEncodeMatrix PRIVATE -Wno-everything)
# 代码块结束。
endif()
# 注册 CTest 测试项。
add_test(NAME hevc_encode_matrix COMMAND HevcEncodeMatrix)

# F04：能量机关字段、10Hz 限频、未连接与非法 topic/type 的独立回归。
add_executable(RuneCommandTests
    # 构建配置项。
    tests/rune_command_test.cpp
    # 构建配置项。
    src/io/command_service.cpp
    # 构建配置项。
    src/protocol/outgoing_validator.cpp
    # 构建配置项。
    gen/messages.pb.cc
# 代码块结束。
)
# 设置目标头文件搜索路径。
target_include_directories(RuneCommandTests PRIVATE include gen src)
# 为目标启用预编译头。
target_precompile_headers(RuneCommandTests PRIVATE "$<$<COMPILE_LANGUAGE:CXX>:${CMAKE_CURRENT_SOURCE_DIR}/include/pch.hpp>")
# 条件判断：if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")。
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    # 设置目标编译选项。
    target_compile_options(RuneCommandTests PRIVATE -Wno-everything -Wall -Wextra)
# 代码块结束。
endif()
# 设置目标编译宏定义。
target_compile_definitions(RuneCommandTests PRIVATE SPDLOG_ACTIVE_LEVEL=SPDLOG_LEVEL_INFO)
# 设置目标链接库。
target_link_libraries(RuneCommandTests PRIVATE
    # 链接库：spdlog::spdlog。
    spdlog::spdlog
    # 链接库：utf8_validity。
    utf8_validity
    # 链接库：protobuf::libprotobuf-lite。
    protobuf::libprotobuf-lite
    # 链接库：async_mqtt_asio_bind。
    async_mqtt_asio_bind
    # 链接库：ffmpeg。
    ffmpeg
    # 链接库：imgui。
    imgui
    # 依赖名：readerwriterqueue。
    readerwriterqueue
    # 链接库：stb。
    stb
# 代码块结束。
)
# 注册 CTest 测试项。
add_test(NAME rune_command COMMAND RuneCommandTests)

# P0：TimedState 时效判定 + CommandService 预检/限频/幂等/回执/超时。
add_executable(P0FeatureTests
    # 构建配置项。
    tests/p0_feature_test.cpp
    # 构建配置项。
    src/io/command_service.cpp
    # 构建配置项。
    src/state/timed_state.cpp
    # 构建配置项。
    src/protocol/message_metadata.cpp
    # 构建配置项。
    src/protocol/outgoing_validator.cpp
    # 构建配置项。
    gen/messages.pb.cc
# 代码块结束。
)
# 设置目标头文件搜索路径。
target_include_directories(P0FeatureTests PRIVATE include gen src)
# 为目标启用预编译头。
target_precompile_headers(P0FeatureTests PRIVATE "$<$<COMPILE_LANGUAGE:CXX>:${CMAKE_CURRENT_SOURCE_DIR}/include/pch.hpp>")
# 条件判断：if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")。
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    # 设置目标编译选项。
    target_compile_options(P0FeatureTests PRIVATE -Wno-everything -Wall -Wextra)
# 代码块结束。
endif()
# 设置目标编译宏定义。
target_compile_definitions(P0FeatureTests PRIVATE SPDLOG_ACTIVE_LEVEL=SPDLOG_LEVEL_INFO)
# 设置目标链接库。
target_link_libraries(P0FeatureTests PRIVATE
    # 链接库：spdlog::spdlog。
    spdlog::spdlog
    # 链接库：utf8_validity。
    utf8_validity
    # 链接库：protobuf::libprotobuf-lite。
    protobuf::libprotobuf-lite
# 代码块结束。
)
# 注册 CTest 测试项。
add_test(NAME p0_features COMMAND P0FeatureTests)

# ---------------------------------------------------------------------------
# 独立通信 SDK（Task15/16）：静态 C++ 库 + C ABI 共享库，不改变主程序链接关系。
# ---------------------------------------------------------------------------
add_subdirectory(sdk)

# ---------------------------------------------------------------------------
# clangd：CMake 导出的 compile_commands.json 有 800+ 条记录——同一个 src 文件被
# RoboGo/SDK/测试重复编译，还夹着 protobuf/boost 等第三方 TU。clangd 会把这些
# 全部索引，跨文件跳转因此很慢。构建时生成一份去重后的一方源码数据库（约 70 条）。
# ---------------------------------------------------------------------------
find_program(ROBOGO_PYTHON3 NAMES python3)
# 条件判断：if(ROBOGO_PYTHON3)。
if(ROBOGO_PYTHON3)
    # 定义自定义构建目标。
    add_custom_target(clangd_db
        # 外部命令参数。
        COMMAND "${ROBOGO_PYTHON3}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/gen_clangd_db.py"
                # 变量/生成内容项。
                "${CMAKE_CURRENT_SOURCE_DIR}"
                # 变量/生成内容项。
                "${CMAKE_BINARY_DIR}/compile_commands.json"
                # 变量/生成内容项。
                "${CMAKE_BINARY_DIR}/clangd"
        # 外部命令参数。
        VERBATIM)
    # 设置目标间构建依赖。
    add_dependencies(RoboGo clangd_db)
# 代码块结束。
endif()

