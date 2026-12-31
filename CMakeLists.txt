## This file is part of the PXView project.
##
## Copyright (C) 2012 Joel Holdsworth <joel@airwebreathe.org.uk>
## Copyright (C) 2012-2013 Alexandru Gagniuc <mr.nuke.me@gmail.com>
## Copyright (C) 2013-2022 DreamSourceLab <support@dreamsourcelab.com>
##
## This program is free software: you can redistribute it and/or modify
## it under the terms of the GNU General Public License as published by
## the Free Software Foundation, either version 2 of the License, or
## (at your option) any later version.
##
## This program is distributed in the hope that it will be useful,
## but WITHOUT ANY WARRANTY; without even the implied warranty of
## MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
## GNU General Public License for more details.
##
## You should have received a copy of the GNU General Public License
## along with this program.  If not, see <http://www.gnu.org/licenses/>.
##

cmake_minimum_required(VERSION 3.10)

project(PXView)

#===============================================================================
#= Config Header
#-------------------------------------------------------------------------------

set(DS_TITLE PXView)
set(DS_DESCRIPTION "A GUI for instruments of PXTOOL")

set(DS_VERSION_MAJOR 1)
set(DS_VERSION_MINOR 6)
set(DS_VERSION_MICRO 10)
# 开发构建（nightly）在配置时传 -DDS_VERSION_SUFFIX=-rc.0：这样 App 内显示的版本号（About 对话框 / --version / MCP serverInfo / 启动日志）就是 1.6.6-rc.0，
# 而下面三个数字字段与 macOS bundle 版本保持纯数值。正式版（tag/main）后缀留空。
set(DS_VERSION_SUFFIX "" CACHE STRING "开发构建的版本后缀，如 -rc.0；正式版留空")
set(DS_VERSION_STRING  ${DS_VERSION_MAJOR}.${DS_VERSION_MINOR}.${DS_VERSION_MICRO}${DS_VERSION_SUFFIX})
# 纯数值形式：CPack 与 macOS bundle 用（CFBundleVersion 只允许数字和点，不能带后缀）。
set(DS_VERSION_NUMERIC ${DS_VERSION_MAJOR}.${DS_VERSION_MINOR}.${DS_VERSION_MICRO})

configure_file (
	${PROJECT_SOURCE_DIR}/PXView/config.h.in
	${PROJECT_BINARY_DIR}/PXView/config.h
)

#===============================================================================
#= MCP instructions — embed mcp_instructions.txt as a compile-time C++ constant
# Single source of truth: PXView/pv/mcp/mcp_instructions.txt
# At configure time, the file content is read and baked into a generated header
# (pv/mcp/mcp_instructions_gen.h) via configure_file + raw string literal.
# This avoids any runtime file I/O in mcpcontroldock.cpp.
#-------------------------------------------------------------------------------
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/PXView/pv/mcp/mcp_instructions.txt" MCP_INSTRUCTIONS_CONTENT)
configure_file(
	"${CMAKE_CURRENT_SOURCE_DIR}/PXView/pv/mcp/mcp_instructions_gen.h.in"
	"${CMAKE_CURRENT_BINARY_DIR}/pv/mcp/mcp_instructions_gen.h"
	@ONLY
)
# Re-run configure when the txt file changes
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
	"${CMAKE_CURRENT_SOURCE_DIR}/PXView/pv/mcp/mcp_instructions.txt"
)

#===============================================================================
#=pkg config
#-------------------------------------------------------------------------------
include(FindPkgConfig)
include(GNUInstallDirs)

list(APPEND CMAKE_MODULE_PATH "${CMAKE_SOURCE_DIR}/CMake")
#list(APPEND CMAKE_PREFIX_PATH "xxx.cmake find path")

find_package(PkgConfig)

if(NOT PKG_CONFIG_FOUND)
	message(FATAL_ERROR  "Please install pkg-config!")
endif()

#===============================================================================
#= Modular includes — split into cmake/*.cmake files (C2)
# Variable visibility is preserved across include() (same scope), so the
# split is purely mechanical: same options, sources, flags, install rules.
#-------------------------------------------------------------------------------

#===============================================================================
#= libusb — project-internal submodule (v1.0.30 with Windows event abstraction)
#= Built as a static library, linked into libsigrok. Replaces system libusb
#= 1.0.27 which lacks events_windows.c (the merged form of dickens/libusb's
#= event-abstraction-v4 branch). This eliminates the root cause of 24MHz
#= streaming failures on Windows (libusb_get_pollfds() returns NULL on WinUSB).
#= Conditionally built only when the submodule is initialized; otherwise the
#= system package is used (with a warning).
#= IMPORTANT: add_subdirectory(libusb) MUST run BEFORE include(deps.cmake) so
#= that the `usb-1.0` target exists when deps.cmake performs its
#= `if(TARGET usb-1.0)` check. Otherwise deps.cmake falls back to the system
#= libusb DLL (1.0.27), defeating the purpose of the submodule.
#-------------------------------------------------------------------------------
include(${CMAKE_SOURCE_DIR}/CMake/options.cmake)

#===============================================================================
#= libusb — project-internal submodule (v1.0.30 with Windows event abstraction)
#= Built as a static library, linked into libsigrok. Replaces system libusb
#= 1.0.27 which lacks events_windows.c (the merged form of dickens/libusb's
#= event-abstraction-v4 branch). This eliminates the root cause of 24MHz
#= streaming failures on Windows (libusb_get_pollfds() returns NULL on WinUSB).
#=
#= Windows-only: event-abstraction-v4 的核心改动仅在 Windows 后端
#= (events_windows.c / threads_windows.c / windows_hotplug.c)。Linux/macOS
#= 走 events_posix.c / threads_posix.c,与上游 libusb 1.0.x 无差异,直接用
#= 系统 libusb-1.0 包即可(参考 sigrok-build 工作流:Linux 用 apt
#= libusb-1.0-0-dev,macOS 用 brew libusb)。Linux/macOS 自建 submodule 反而
#= 需要 config.h 生成逻辑(libusb 源码无条件 #include <config.h>),而当前
#= libusb/CMakeLists.txt 只在 WIN32 下 configure_file 生成 config.h。
#=
#= Conditionally built only on Windows when the submodule is initialized;
#= otherwise (Linux/macOS) deps.cmake 的 find_package(libusb-1.0) 会
#= fallback 到系统包 (with a warning).
#=
#= IMPORTANT: add_subdirectory(libusb) MUST run BEFORE include(deps.cmake) so
#= that the `usb-1.0` target exists when deps.cmake performs its
#= `if(TARGET usb-1.0)` check. Otherwise deps.cmake falls back to the system
#= libusb DLL (1.0.27), defeating the purpose of the submodule — and the
#= system header lacks the libusb_endpoint_set_raw_io() declaration added
#= in 1.0.30, causing implicit-declaration compile errors in fx2lafw.
#-------------------------------------------------------------------------------
if(WIN32 AND EXISTS "${CMAKE_SOURCE_DIR}/libusb/CMakeLists.txt" AND EXISTS "${CMAKE_SOURCE_DIR}/libusb/libusb/libusb.h")
	add_subdirectory(libusb)
endif()

include(${CMAKE_SOURCE_DIR}/CMake/deps.cmake)
include(${CMAKE_SOURCE_DIR}/CMake/flags.cmake)
include(${CMAKE_SOURCE_DIR}/CMake/core_sources.cmake)
include(${CMAKE_SOURCE_DIR}/CMake/gui_sources.cmake)
include(${CMAKE_SOURCE_DIR}/CMake/render_sources.cmake)

#===============================================================================
#= libsigrok — upstream libsigrok 0.6.0 as a STATIC library (100% unmodified
#= upstream source). Driver registration via upstream SR_REGISTER_DEV_DRIVER
#= section mechanism. PXView links with --whole-archive to retain all driver
#= objects in the __sr_driver_list section.
add_subdirectory(libsigrok)

#===============================================================================
#= pxview-interface: callback + event interfaces (headers only, INTERFACE lib)
#-------------------------------------------------------------------------------
add_subdirectory(PXView/pv/interface)

#===============================================================================
#= pxview-utility: leaf utilities (encoding, path, array) — STATIC lib
#-------------------------------------------------------------------------------
add_subdirectory(PXView/pv/utility)

#===============================================================================
#= pxview-config: app config + shortcut definitions — STATIC lib
#-------------------------------------------------------------------------------
add_subdirectory(PXView/pv/config)

#===============================================================================
#= pxview-data: data layer (snapshots, models, stacks, decode/) — STATIC lib
#-------------------------------------------------------------------------------
add_subdirectory(PXView/pv/data)

#===============================================================================
#= pxview-core static library — Core layer (no Qt Widgets dependency)
#-------------------------------------------------------------------------------
# Compiles the Core layer sources (SigSession, DeviceAgent, Data layer, API
# layer, utility, config) into a standalone static library that depends only
# on Qt6::Core/Gui/Network/Concurrent/WebSockets/HttpServer (NOT Qt6::Widgets/Svg).
# Q_OBJECT meta-object implementations for Core classes are generated here and
# compiled into this library (PXVIEW_CORE_HEADERS_MOC), so both the GUI
# executable and the console pxviewd daemon resolve them from pxview-core.
qt6_wrap_cpp(PXVIEW_CORE_MOC_OUTPUT ${PXVIEW_CORE_HEADERS_MOC})
add_library(pxview-core STATIC ${PXVIEW_CORE_SOURCES} ${PXVIEW_CORE_MOC_OUTPUT})
target_link_libraries(pxview-core PUBLIC
	${QT_CORE_LIBS}
	${PXVIEW_LINK_LIBS}
	nlohmann_json::nlohmann_json
	pxview-interface
	pxview-utility
	pxview-config
	pxview-data
)
# Expose libsigrok/include/ headers so sigsession.cpp / deviceagent.cpp
# (compiled into pxview-core) can include <libsigrok/libsigrok.h>.
# PUBLIC so the executable inherits the include path too.
target_include_directories(pxview-core PUBLIC
	${CMAKE_SOURCE_DIR}/libsigrok/include
)
# PCH for pxview-core: use the same PCH header directly (not REUSE_FROM,
# which would create a circular dependency since PXView links pxview-core).
target_precompile_headers(pxview-core PRIVATE
	${CMAKE_CURRENT_SOURCE_DIR}/PXView/pv/base/common_pch.h
)

#===============================================================================
#= pxview-render static library — widget-free rendering assets (Phase 3, Task 3.0)
#-------------------------------------------------------------------------------
# Rendering assets shared by the Widgets shell (PXView) and any future front-end
# shell — compiled exactly once. Depends only on pxview-core (which
# transitively provides the data layer, Qt Core/Gui/Network/... and libsigrok
# include paths) and Qt6::Gui for the QPainter/QColor painting types. Qt6::Gui
# is restated explicitly to document the hard ceiling: NO Qt6::Widgets here.
# Sources/debt ledger: CMake/render_sources.cmake.
qt6_wrap_cpp(PXVIEW_RENDER_MOC_OUTPUT ${PXVIEW_RENDER_HEADERS_MOC})
add_library(pxview-render STATIC ${PXVIEW_RENDER_SOURCES} ${PXVIEW_RENDER_MOC_OUTPUT})
target_link_libraries(pxview-render PUBLIC
	pxview-core
	Qt6::Gui
)
# Same PCH as pxview-core / the GUI executable so migrated translation units
# keep their previous precompiled-header semantics.
target_precompile_headers(pxview-render PRIVATE
	${CMAKE_CURRENT_SOURCE_DIR}/PXView/pv/base/common_pch.h
)

#===============================================================================
#= Strict modernization warnings — core leaf libraries + pxview-core
#-------------------------------------------------------------------------------
# Applied per-target rather than via global CMAKE_CXX_FLAGS: enabling
# -Wconversion tree-wide yields ~9k hits, while these targets are clean.
# The option and the full measurement live in CMake/flags.cmake.
#
# pxview-interface is INTERFACE-only (no sources compiled), so it is not listed.
#
# pxview-render is also a no-Widgets layer and is now GATED (2026-09-20).
# Measured 2026-09-19: it produced 633 -Wconversion hits from our own files,
# all under pv/view/ (dsosignal_paint.cpp 81, logicsignal.cpp 78,
# decodetrace.cpp 63, analogsignal.cpp 55, mathtrace.cpp 48, trace.cpp 46, ...).
# dsosignal_paint.cpp and the shared header trace.h were cleaned first; the
# remainder is burned down to 0 so the gate covers the whole render pipeline.
# The View executable stays ungated: it pulls in Widgets-heavy TUs whose
# baseline is not 0.
#-------------------------------------------------------------------------------
if(PXVIEW_CORE_STRICT_FLAGS)
	foreach(_strict_target pxview-core pxview-data pxview-utility pxview-config pxview-render)
		if(TARGET ${_strict_target})
			target_compile_options(${_strict_target} PRIVATE ${PXVIEW_CORE_STRICT_FLAGS})
		endif()
	endforeach()
endif()

#===============================================================================
#= common + libsigrokdecode source lists
# These were lost when the original monolithic CMakeLists.txt (~2000 lines) was
# split into cmake/*.cmake modules. Restored here so common/log/xlog.c (pxv_log
# backend) and the libsigrokdecode engine (srd_session_*, srd_inst_*) compile
# into the executable. Without these the linker fails with undefined xlog_*
# and srd_* references from decoderstack.cpp / decoder.cpp.
#-------------------------------------------------------------------------------
set(common_SOURCES
	${CMAKE_CURRENT_SOURCE_DIR}/common/minizip/zip.c
	${CMAKE_CURRENT_SOURCE_DIR}/common/minizip/unzip.c
	${CMAKE_CURRENT_SOURCE_DIR}/common/minizip/ioapi.c
	${CMAKE_CURRENT_SOURCE_DIR}/common/log/xlog.c
)

set(libsigrokdecode_SOURCES
	${CMAKE_CURRENT_SOURCE_DIR}/libsigrokdecode/decoder.c
	${CMAKE_CURRENT_SOURCE_DIR}/libsigrokdecode/instance.c
	${CMAKE_CURRENT_SOURCE_DIR}/libsigrokdecode/type_decoder.c
	${CMAKE_CURRENT_SOURCE_DIR}/libsigrokdecode/session.c
	${CMAKE_CURRENT_SOURCE_DIR}/libsigrokdecode/ann_batch.c
	${CMAKE_CURRENT_SOURCE_DIR}/libsigrokdecode/module_sigrokdecode.c
	${CMAKE_CURRENT_SOURCE_DIR}/libsigrokdecode/srd.c
	${CMAKE_CURRENT_SOURCE_DIR}/libsigrokdecode/log.c
	${CMAKE_CURRENT_SOURCE_DIR}/libsigrokdecode/dll_registry.c
	${CMAKE_CURRENT_SOURCE_DIR}/libsigrokdecode/version.c
	${CMAKE_CURRENT_SOURCE_DIR}/libsigrokdecode/util.c
	${CMAKE_CURRENT_SOURCE_DIR}/libsigrokdecode/exception.c
	${CMAKE_CURRENT_SOURCE_DIR}/libsigrokdecode/error.c
)

#===============================================================================
#= PXView executable — GUI/View layer linking pxview-core
#-------------------------------------------------------------------------------
add_executable(${PROJECT_NAME}
	${common_SOURCES}
	${PXVIEW_GUI_SOURCES}
	${PXView_HEADERS_MOC}
	${PXView_HEADERS_NO_MOC}
	${PXView_FORMS_HEADERS}
	${PXView_RESOURCES_RCC}
	${libsigrokdecode_SOURCES}
)

# Include dirs for common/ (xlog.h, ds_types.h) and libsigrokdecode/ (config.h,
# libsigrokdecode.h, internal headers) so the sources above find their headers.
target_include_directories(${PROJECT_NAME} PRIVATE
	${CMAKE_CURRENT_SOURCE_DIR}/common
	${CMAKE_CURRENT_SOURCE_DIR}/libsigrokdecode
)

# Executable links pxview-core (which transitively provides Qt Core/Gui/Network
# /WebSockets + external libs + nlohmann_json via PUBLIC linkage) and adds the
# Qt Widgets + Svg modules that the View layer needs.
# libsigrok is a STATIC library; using --whole-archive ensures all driver
# objects (registered via __attribute__((section("__sr_driver_list"))) are
# retained. Without --whole-archive the linker drops unreferenced objects and
# the driver section becomes empty, resulting in "Device list is empty".
target_link_libraries(${PROJECT_NAME}
	pxview-core
	pxview-render
	${QT_GUI_LIBS}
	${MIMALLOC_LIB}
)

# CH32H417 IAP 固件升级（PXView/pv/dialogs/iapdialog.cpp）走 CDC 虚拟串口：
#   APP  = 1A86:5537 (USB2) / 1A86:5538 (USB3)  → 需 WinUSB，供 libusb 采集
#   IAP  = 1A86:5539                            → USB CDC ACM，系统自带 usbser 免驱
# 找口/收发用 Qt6::SerialPort（见 cmake/deps.cmake），进 IAP 用已有 libusb。
# 不需要 hidapi：那是旧 1v0 固件（IAP=HID 1A86:FE17）才用的通道。
if(WIN32)
	target_link_libraries(${PROJECT_NAME}
		"-Wl,--whole-archive" libsigrok "-Wl,--no-whole-archive")
elseif(APPLE)
	# macOS ld64 不支持 --whole-archive；用 -all_load 强制保留所有静态库 object，
	# 防止驱动段 __DATA,__sr_driver_list 被链接器丢弃导致设备列表为空。
	target_link_libraries(${PROJECT_NAME} "-Wl,-all_load" libsigrok)
else()
	# Linux: --whole-archive 强制保留所有 driver objects（通过
	# __attribute__((section("__sr_driver_list"))) 注册），否则链接器
	# 会丢弃未引用的驱动 object，导致 __sr_driver_list 段为空、设备列表为空。
	target_link_libraries(${PROJECT_NAME}
		"-Wl,--whole-archive" libsigrok "-Wl,--no-whole-archive")
endif()

if(NOT WIN32 AND NOT APPLE)
	target_link_libraries(${PROJECT_NAME} "-Wl,--export-dynamic")
endif()

#===============================================================================
#= pxviewd — console headless daemon (same pxview-core, NO Qt Widgets)
#-------------------------------------------------------------------------------
# pxviewd is the CLI/automation entry point. It links the same pxview-core +
# libsigrok + libsigrokdecode as the GUI executable, but:
#
#   * NO ${QT_GUI_LIBS}: the Qt Widgets/Svg modules are never linked, so a
#     GUI-less process cannot accidentally pull in GUI code. (Qt Core/Gui/
#     Network/WebSockets arrive transitively through pxview-core's PUBLIC
#     linkage, which is exactly the core-layer dependency set.)
#   * NO "-mwindows" on Windows: it stays a console-subsystem binary, so
#     stdout reaches the terminal, the shell can wait for it, and Ctrl+C
#     delivers a clean shutdown -- the three things the GUI binary cannot do
#     when driven headlessly (see PXView/main_daemon.cpp).
#
# Its runtime is pv::run_headless() (pv/core/headless_run.cpp), the very same
# function `PXView --headless` runs, so the two entry points cannot drift.
add_executable(pxviewd
	${common_SOURCES}
	PXView/main_daemon.cpp
	${libsigrokdecode_SOURCES}
)

if(WIN32)
	# Same Explorer/taskbar icon as the GUI binary (logo-win.ico via windres).
	# As a console binary pxviewd has no window chrome, so the icon appears in
	# Explorer, shortcuts and the task manager -- which is exactly where a
	# user looks for it.
	target_sources(pxviewd PRIVATE applogo.rc)
endif()

target_include_directories(pxviewd PRIVATE
	${CMAKE_CURRENT_SOURCE_DIR}/common
	${CMAKE_CURRENT_SOURCE_DIR}/libsigrokdecode
)

# Same whole-archive treatment as the GUI executable: libsigrok registers its
# drivers via __attribute__((section("__sr_driver_list"))), and unreferenced
# objects would otherwise be dropped, yielding an empty device list.
target_link_libraries(pxviewd
	pxview-core
	${MIMALLOC_LIB}
)
if(WIN32)
	target_link_libraries(pxviewd
		"-Wl,--whole-archive" libsigrok "-Wl,--no-whole-archive")
elseif(APPLE)
	target_link_libraries(pxviewd "-Wl,-all_load" libsigrok)
else()
	target_link_libraries(pxviewd
		"-Wl,--whole-archive" libsigrok "-Wl,--no-whole-archive")
endif()

if(CMAKE_SYSTEM_NAME MATCHES "Linux")
	# Same relocatable layout as the GUI binary: bin/pxviewd -> ../lib.
	set_target_properties(pxviewd PROPERTIES
		INSTALL_RPATH "\$ORIGIN/../lib"
		BUILD_RPATH "\$ORIGIN/../lib"
	)
endif()

#===============================================================================
#= Precompiled Headers (PCH) + Unity Build
#-------------------------------------------------------------------------------
# PCH: Precompiles the most frequently included headers (vector, QString,
#   log.h, pxvdef.h, etc.) into a single .gch file, eliminating redundant
#   parsing across ~130 compilation units. Expected 20-40% build speedup.
# C sources (common/*.c, libsigrokdecode/*.c) cannot use C++ PCH — exclude them.
set_source_files_properties(${common_SOURCES} ${libsigrokdecode_SOURCES}
	PROPERTIES SKIP_PRECOMPILE_HEADERS ON)
target_precompile_headers(${PROJECT_NAME} PRIVATE
	${CMAKE_CURRENT_SOURCE_DIR}/PXView/pv/base/common_pch.h
)
if(CMAKE_UNITY_BUILD)
	set_target_properties(${PROJECT_NAME} PROPERTIES
		UNITY_BUILD_BATCH_SIZE 8
	)
endif()

if(WIN32)
# Pass -mwindows so that no "DOS box" will open when PXView is started.
set_target_properties(${PROJECT_NAME} PROPERTIES LINK_FLAGS "-mwindows")
endif()

if(APPLE)
    set_target_properties(${PROJECT_NAME} PROPERTIES
        BUNDLE TRUE
        MACOSX_BUNDLE TRUE
        MACOSX_BUNDLE_GUI_IDENTIFIER com.pxlogic.${PROJECT_NAME}
        MACOSX_BUNDLE_BUNDLE_NAME ${PROJECT_NAME}
        MACOSX_BUNDLE_BUNDLE_VERSION ${DS_VERSION_NUMERIC}
        MACOSX_BUNDLE_SHORT_VERSION_STRING ${DS_VERSION_NUMERIC}
        MACOSX_BUNDLE_INFO_PLIST ${CMAKE_SOURCE_DIR}/mac_appbundle_template.plist.in
        MACOSX_BUNDLE_ICON_FILE PXView.icns
        # Ensure the binary can find Qt frameworks bundled inside the .app
        # by macdeployqt. Without this, dyld fails with "Symbol not found"
        # because @rpath/QtCore.framework/... cannot be resolved.
        INSTALL_RPATH "@executable_path/../Frameworks"
        BUILD_RPATH "@executable_path/../Frameworks"
    )
endif()

if(CMAKE_SYSTEM_NAME MATCHES "Linux")
    # Installed layout is <prefix>/bin + <prefix>/lib + <prefix>/share. Resolve
    # the bundled libraries relative to the binary instead of exporting
    # LD_LIBRARY_PATH from a wrapper script: an exported LD_LIBRARY_PATH is
    # inherited by every child process, and that is how an install tree ends up
    # mixing bundled and system libraries inside WebKitGTK's helper processes --
    # the Tauri Agent renders a blank window while the UI process and the
    # headless PXView child keep running. See packaging/check-webkit-stack.sh.
    #
    # PXView also resolves the rest of the tree from applicationDirPath():
    #   <bindir>/../lib/python3.X   Python stdlib (appcontrol.cpp)
    #   <bindir>/../share/PXView    res/ lang/ demo/ (appconfig.cpp)
    #   <bindir>/../share/libsigrokdecode
    # so a relocatable <prefix> such as /opt/PXView works unchanged.
    #
    # $ORIGIN expands to the directory holding the *binary*, so:
    #   bin/PXView     -> $ORIGIN/../lib
    #   lib/lib*.so    -> $ORIGIN          (siblings)
    set_target_properties(${PROJECT_NAME} PROPERTIES
        INSTALL_RPATH "\$ORIGIN/../lib"
        BUILD_RPATH "\$ORIGIN/../lib"
    )

    # RPATH is not transitive: libsigrok's own dependencies are resolved with
    # libsigrok's RUNPATH, not the executable's.
    if(TARGET libsigrok)
        set_target_properties(libsigrok PROPERTIES
            INSTALL_RPATH "\$ORIGIN"
            BUILD_RPATH "\$ORIGIN"
        )
    endif()
endif()

if(ENABLE_COTIRE)
	include(cotire)
	cotire(${PROJECT_NAME})
endif()

message(STATUS "Output dir: ${CMAKE_CURRENT_SOURCE_DIR}/build.dir")
set(EXECUTABLE_OUTPUT_PATH "${CMAKE_CURRENT_SOURCE_DIR}/build.dir")

#===============================================================================
#= Decoders (C decoder DLLs + irmp + decoder_test) — needs EXECUTABLE_OUTPUT_PATH
#-------------------------------------------------------------------------------
include(${CMAKE_SOURCE_DIR}/CMake/decoders.cmake)

#===============================================================================
#= Installation + CPack packaging
#-------------------------------------------------------------------------------
include(${CMAKE_SOURCE_DIR}/CMake/install_packaging.cmake)

#===============================================================================
#= Tests
#-------------------------------------------------------------------------------
option(ENABLE_TESTS "Build test executables (QTest + CTest)" OFF)

if(ENABLE_TESTS)
	enable_testing()
	add_subdirectory(tests)
endif(ENABLE_TESTS)

#add_executable(test_font test_font.cpp)
#target_link_libraries(test_font Qt6::Gui Qt6::Widgets)
