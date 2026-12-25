# =============================================================================
#  交叉编译工具链：Windows 主机 -> Linux armv7-A（Cortex-A9）
#
#  对应 SDK: D:\ProgramData\gcc-arm-linux-gnueabi   （**2024 版**，GCC 13.3）
#    bin/arm-linux-gnueabihf-gcc.exe
#    cortexa9t2hf-neon-xilinx-linux-gnueabi/      （目标 sysroot，glibc 2.39）
#
#  ⚠ 这个 sysroot 的 glibc 是 2.39。PetaLinux 2020.2 的板子只有 glibc 2.30，
#    动态链接产物上板会报 GLIBC_2.38 not found。所以本工具链的定位是
#    "编译/链接验证"，要上板请二选一：
#      * cmake --preset linux-armv7-static     （全静态，板上不依赖任何库）
#      * cmake --preset linux-armv7-sdk2020    （用板子配套的 2020.2 SDK）
#
#  Cortex-A9 要点：-mcpu=cortex-a9 已经隐含 armv7-a + NEON，
#  不要再同时写 -march=armv7-a —— GCC 会把它规范化成 armv7-a+simd，
#  然后每个编译单元报一条 "conflicts with -march" 的告警。
# =============================================================================
set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR arm)

set(MYLIB_TOOLCHAIN_ROOT "D:/ProgramData/gcc-arm-linux-gnueabi"
    CACHE PATH "PetaLinux SDK 根目录")
set(MYLIB_TARGET_SYSROOT
    "${MYLIB_TOOLCHAIN_ROOT}/cortexa9t2hf-neon-xilinx-linux-gnueabi"
    CACHE PATH "目标 sysroot")

# bin/ 下的 arm-linux-gnueabihf-gcc/g++.exe 是 27KB 的**命令行启动器**（不是真编译器）：
# 它的参数解析不遵守 MSVC 的 \" 转义规则，会把 -DMACRO=\"path\" 的引号剥掉，
# 于是 MYLIB_TEST_MODELS_DIR 这类字符串宏展开成裸路径，test_ml/test_infer 编译失败
# （2026-12 实测；其余编译器——宿主 GCC/ARM GNU/Ubuntu 交叉——都正常）。
# 启动器下面的真编译器（x86_64-petalinux-mingw32）解析正确，但要求
# <root>/x86_64-petalinux-mingw32/usr/bin 在 PATH 上（它依赖那儿的 DLL）。
# 本选项打开后改用真编译器；构建侧必须同时把 usr/bin 加进 PATH
# （本仓库的 CMakeUserPresets.json 已为本机这么做；CI 不用本工具链，走 apt 交叉版）。
option(MYLIB_ARMV7_REAL_COMPILER
    "绕过 Xilinx 启动器，直接用真编译器（修复 -D 引号剥离；需 PATH 含 SDK 的 usr/bin）"
    OFF)
if(MYLIB_ARMV7_REAL_COMPILER)
    set(_mylib_real_bin
        "${MYLIB_TOOLCHAIN_ROOT}/x86_64-petalinux-mingw32/usr/bin/arm-xilinx-linux-gnueabi")
    # fail-closed：选项开了但真编译器不在（SDK 版本变了/路径不对）时，
    # 明确报错，而不是悄悄退回有引号缺陷的启动器
    if(NOT EXISTS "${_mylib_real_bin}/arm-xilinx-linux-gnueabi-g++.exe")
        message(FATAL_ERROR
            "MYLIB_ARMV7_REAL_COMPILER=ON 但找不到真编译器: "
            "${_mylib_real_bin}/arm-xilinx-linux-gnueabi-g++.exe\n"
            "  检查 MYLIB_TOOLCHAIN_ROOT 是否指向完整的 PetaLinux SDK"
            "（需要 x86_64-petalinux-mingw32 子目录）；或改回 OFF 用启动器。")
    endif()
    set(CMAKE_C_COMPILER   "${_mylib_real_bin}/arm-xilinx-linux-gnueabi-gcc.exe")
    set(CMAKE_CXX_COMPILER "${_mylib_real_bin}/arm-xilinx-linux-gnueabi-g++.exe")
else()
    set(CMAKE_C_COMPILER   "${MYLIB_TOOLCHAIN_ROOT}/bin/arm-linux-gnueabihf-gcc.exe")
    set(CMAKE_CXX_COMPILER "${MYLIB_TOOLCHAIN_ROOT}/bin/arm-linux-gnueabihf-g++.exe")
endif()

set(CMAKE_SYSROOT "${MYLIB_TARGET_SYSROOT}")

set(_mylib_arm_flags "-mcpu=cortex-a9 -mfpu=neon -mfloat-abi=hard -fno-pie")
set(CMAKE_C_FLAGS_INIT   "${_mylib_arm_flags}")
set(CMAKE_CXX_FLAGS_INIT "${_mylib_arm_flags}")
set(CMAKE_EXE_LINKER_FLAGS_INIT    "-no-pie")
set(CMAKE_SHARED_LINKER_FLAGS_INIT "-no-pie")

set(CMAKE_FIND_ROOT_PATH "${CMAKE_SYSROOT}")
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)

set(MYLIB_TARGET_TRIPLE "arm-linux-gnueabihf")
