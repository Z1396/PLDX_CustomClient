cmake_minimum_required(VERSION 3.12)
project(ffmpeg VERSION 8.1)

add_library(ffmpeg INTERFACE)
target_include_directories(ffmpeg INTERFACE include)
if(WIN32)
    set(FFMEPG_LIB_PATH lib/windows_x86_64)
    find_library(AVCODEC_LIB NAMES avcodec.lib PATHS ${FFMEPG_LIB_PATH} NO_DEFAULT_PATH)
    find_library(SWSCALE_LIB NAMES swscale.lib PATHS ${FFMEPG_LIB_PATH} NO_DEFAULT_PATH)
    find_library(AVUTIL_LIB NAMES avutil.lib PATHS ${FFMEPG_LIB_PATH} NO_DEFAULT_PATH)
else()
    set(FFMEPG_LIB_PATH lib/linux_x86_64)
    find_library(AVCODEC_LIB NAMES libavcodec.a PATHS ${FFMEPG_LIB_PATH} NO_DEFAULT_PATH)
    find_library(SWSCALE_LIB NAMES libswscale.a PATHS ${FFMEPG_LIB_PATH} NO_DEFAULT_PATH)
    find_library(AVUTIL_LIB NAMES libavutil.a PATHS ${FFMEPG_LIB_PATH} NO_DEFAULT_PATH)
    # Linux 静态库必须补链系统依赖，否则链接期报 undefined reference：
    #   pthread_create（FFmpeg 内部线程）/ dlopen（硬解驱动加载）/ 数学库。
    # zlib 只在 FFmpeg 构建启用时才是必需，这里用 QUIET 探测，找到才链。
    find_package(Threads REQUIRED)
    find_package(ZLIB QUIET)
    set(FFMPEG_SYSTEM_LIBS Threads::Threads ${CMAKE_DL_LIBS} m)
    if(ZLIB_FOUND)
        list(APPEND FFMPEG_SYSTEM_LIBS ZLIB::ZLIB)
    endif()
    # 2026-12-05 重建：启用 libx265 编码器（GPL）。静态 libavcodec.a 仍保留
    # 对 x265 的未解析符号，最终可执行文件/共享库必须显式链接。
    find_library(X265_LIB NAMES x265)
    if(NOT X265_LIB)
        message(FATAL_ERROR "未找到 libx265：当前 libavcodec.a 含 HEVC 编码器，需要安装 libx265-dev")
    endif()
    list(APPEND FFMPEG_SYSTEM_LIBS ${X265_LIB})
endif()
target_link_libraries(ffmpeg INTERFACE ${AVCODEC_LIB} ${SWSCALE_LIB} ${AVUTIL_LIB} ${FFMPEG_SYSTEM_LIBS})
