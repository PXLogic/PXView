#===============================================================================
#= first search path
#-------------------------------------------------------------------------------
include_directories(
   ./PXView
   ./libsigrok/include
   ./libsigrokdecode
   ./common
)

#===============================================================================
#= UCRT64 prefix detection (needed by both glib path fix and Python3)
#-------------------------------------------------------------------------------
set(_ucrt64_prefix "")
# Detect UCRT64 prefix on Windows. CMake's EXISTS uses Windows paths,
# so /ucrt64 (MSYS2 internal path) won't work outside the MSYS2 shell.
if(EXISTS "/ucrt64/bin")
	# Inside MSYS2 shell — Unix-style path works
	set(_ucrt64_prefix "/ucrt64")
elseif(EXISTS "C:/msys64/ucrt64/bin")
	# Windows native — common MSYS2 installation path
	set(_ucrt64_prefix "C:/msys64/ucrt64")
else()
	# Try to derive from MSYSTEM_PREFIX or C compiler path
	if(DEFINED ENV{MSYSTEM_PREFIX} AND EXISTS "$ENV{MSYSTEM_PREFIX}/bin")
		set(_ucrt64_prefix "$ENV{MSYSTEM_PREFIX}")
	elseif(CMAKE_C_COMPILER)
		get_filename_component(_cc_dir "${CMAKE_C_COMPILER}" DIRECTORY)
		get_filename_component(_cc_parent "${_cc_dir}" DIRECTORY)
		if(EXISTS "${_cc_parent}/bin/python3.exe")
			set(_ucrt64_prefix "${_cc_parent}")
		endif()
	endif()
endif()

#===============================================================================
#= glib-2.0
#-------------------------------------------------------------------------------
pkg_search_module(GLIB glib-2.0)

if(NOT GLIB_FOUND)
	message(FATAL_ERROR  "Please install glib!")
endif()

message("----- glib-2.0:")
message(STATUS "	 includes:" ${GLIB_INCLUDE_DIRS})
message(STATUS "	 libraries:" ${GLIB_LIBDIR}/libglib-2.0.*)
# FindPkgConfig (pkg_search_module) on this setup can emit MSYS-style paths
# (/ucrt64/...) which the native Windows compiler cannot resolve. Convert any
# such prefix back to the real MSYS2 install path when detected.
if(CMAKE_HOST_WIN32 AND _ucrt64_prefix AND GLIB_INCLUDE_DIRS MATCHES "^/ucrt64/")
	string(REPLACE "/ucrt64/" "${_ucrt64_prefix}/" GLIB_INCLUDE_DIRS "${GLIB_INCLUDE_DIRS}")
	string(REPLACE "/ucrt64/" "${_ucrt64_prefix}/" GLIB_LIBDIR "${GLIB_LIBDIR}")
	message(STATUS "	 [fixed] glib paths -> ${GLIB_INCLUDE_DIRS}")
endif()
include_directories(${GLIB_INCLUDE_DIRS})
link_directories(${GLIB_LIBDIR})

#===============================================================================
#= python3
#-------------------------------------------------------------------------------
# On MSYS2/MinGW (GitHub Actions windows-2022 runners pre-install python.org
# MSVC Python at C:/hostedtoolcache/), CMake's find_package(Python3) would find
# the MSVC build first (via registry + PATH), linking PXView.exe against
# python314.dll (MSVC naming). The MinGW build produces libpython3.14.dll
# instead. Mixing them causes "python314.dll not found" at runtime because
# package.sh only copies MinGW DLLs.
#
# Fix: detect UCRT64 prefix directly (not just $ENV{MSYSTEM}) so this works
# even when running CMake from PowerShell with UCRT64 tools in PATH.
# Use standard GIL Python (not free-threaded) — MSYS2's free-threaded Python
# (python3.14t) has broken sys.path and ABI conflicts in extension modules.

if(_ucrt64_prefix)
	set(Python3_FIND_REGISTRY NEVER)
	if(EXISTS "${_ucrt64_prefix}/bin/python3.exe")
		set(Python3_ROOT_DIR "${_ucrt64_prefix}")
		set(_py_source "ucrt64-standard")
		message(STATUS "UCRT64 standard Python detected")
	endif()
endif()

if(NOT Python3_FOUND)
	find_package(Python3 COMPONENTS Interpreter Development)
endif()

if (Python3_FOUND)
	message("----- python3:")
	message(STATUS "	 includes:" ${Python3_INCLUDE_DIRS})
	message(STATUS "	 libraries:" ${Python3_LIBRARIES})
	# Diagnostic: verify we got the MinGW Python, not python.org MSVC build
	if(_ucrt64_prefix)
		get_filename_component(_py_lib_dir "${Python3_LIBRARIES}" DIRECTORY)
		if(_py_lib_dir MATCHES "hostedtoolcache|Python3[0-9]+\\\\libs|Program Files")
			message(FATAL_ERROR "FATAL: CMake found python.org MSVC Python at ${Python3_LIBRARIES} "
				"instead of MinGW Python. PXView.exe would link against python314.dll "
				"(MSVC build) which is not available at runtime. "
				"Check Python3_ROOT_DIR=${Python3_ROOT_DIR}")
		endif()
		message(STATUS "	 [OK] MinGW Python confirmed (source: ${_py_source})")
	endif()
 include_directories(${Python3_INCLUDE_DIRS})
	set(PY_LIB ${Python3_LIBRARIES})

	# Detect free-threaded Python (PEP 703, Python 3.13t+).
	# Py_GIL_DISABLED is defined by Python.h when the GIL is disabled.
	# Our C code uses #ifdef Py_GIL_DISABLED to switch between explicit
	# locking (free-threaded) and GIL-reliant code paths.
	include(CheckCSourceCompiles)
	set(CMAKE_REQUIRED_INCLUDES "${Python3_INCLUDE_DIRS}")
	check_c_source_compiles("
		#include <Python.h>
		#if !defined(Py_GIL_DISABLED)
		#error GIL not disabled
		#endif
		int main(void) { return 0; }"
		SRD_FREE_THREADED_PYTHON)
	set(CMAKE_REQUIRED_INCLUDES)
	if(SRD_FREE_THREADED_PYTHON)
		message(STATUS "	 [OK] Free-threaded Python detected (PEP 703) — decoders run truly parallel")
		add_compile_definitions(SRD_FREE_THREADED_PYTHON=1)
	else()
		message(STATUS "	 [OK] Standard GIL Python — Python decoders serialised by GIL, C decoders parallel")
	endif()
else()
	message(FATAL_ERROR  "Please install lib python3!")
endif()

#===============================================================================
#= FFTW
#-------------------------------------------------------------------------------
find_package(FFTW)

if(NOT FFTW_FOUND)
	message(FATAL_ERROR  "Please install lib fftw!")
endif()

message("----- FFTW:")
message(STATUS "	 includes:" ${FFTW_INCLUDE_DIRS})
message(STATUS "	 libraries:" ${FFTW_LIBRARIES})
include_directories(${FFTW_INCLUDE_DIRS})

#===============================================================================
#= libusb-1.0
#-------------------------------------------------------------------------------
# Priority 1: project-internal libusb submodule. The root CMakeLists.txt
# calls add_subdirectory(libusb) BEFORE include(deps.cmake), so the usb-1.0
# target already exists here. When detected, set the variables directly and
# skip find_package to bypass the system-search fallback path in
# Findlibusb-1.0.cmake (which would warn about 24MHz streaming on Windows).
# Priority 2: fall back to find_package(libusb-1.0) (system libusb).
#-------------------------------------------------------------------------------
if(TARGET usb-1.0)
	set(LIBUSB_1_INTERNAL TRUE)
	set(LIBUSB_1_FOUND TRUE)
	set(LIBUSB_1_INCLUDE_DIRS "${CMAKE_SOURCE_DIR}/libusb/libusb")
	set(LIBUSB_1_LIBRARIES usb-1.0)
else()
	find_package(libusb-1.0)
endif()

if(NOT LIBUSB_1_FOUND)
	message(FATAL_ERROR  "Please install libusb!")
endif()

message("----- libusb-1.0:")
message(STATUS "	 includes:" ${LIBUSB_1_INCLUDE_DIRS})
message(STATUS "	 libraries:" ${LIBUSB_1_LIBRARIES})
include_directories(${LIBUSB_1_INCLUDE_DIRS})

#===============================================================================
#= zlib
#-------------------------------------------------------------------------------
find_package(ZLIB QUIET)

if(NOT ZLIB_FOUND)
	message(FATAL_ERROR  "Please install zlib!")
endif()

message("----- zlib:")
message(STATUS "	 includes:" ${ZLIB_INCLUDE_DIRS})
message(STATUS "	 libraries:" ${ZLIB_LIBRARIES})
include_directories(${ZLIB_INCLUDE_DIRS})

#===============================================================================
#= Qt6
#-------------------------------------------------------------------------------

set(QT_NO_PRIVATE_MODULE_WARNING ON)
# Qt 6.11 provides QHttpServerResponder::isResponseCanceled for MCP streams.
find_package(Qt6 6.11 REQUIRED COMPONENTS Core Widgets Gui GuiPrivate Svg Concurrent WebSockets Multimedia SerialPort HttpServer)
message("----- Qt6:")
message(STATUS "	 includes:" ${Qt6Core_INCLUDE_DIRS})
set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} ${Qt6Widgets_EXECUTABLE_COMPILE_FLAGS}")
set(QT_INCLUDE_DIRS ${Qt6Gui_INCLUDE_DIRS} ${Qt6Widgets_INCLUDE_DIRS} ${Qt6Svg_INCLUDE_DIRS} ${Qt6Concurrent_INCLUDE_DIRS})
set(QT_LIBRARIES Qt6::Gui Qt6::GuiPrivate Qt6::Widgets Qt6::Svg Qt6::Concurrent Qt6::WebSockets Qt6::SerialPort)
# Qt libraries split by Core/View layer:
# - pxview-core (Core layer): QtCore + QtGui + QtNetwork + QtConcurrent + QtWebSockets + QtHttpServer (NO QtWidgets, NO QtSvg)
# - pxview executable (View layer): adds QtWidgets + QtSvg on top of QT_CORE_LIBS
set(QT_CORE_LIBS Qt6::Core Qt6::Gui Qt6::GuiPrivate Qt6::Network Qt6::Concurrent Qt6::WebSockets Qt6::HttpServer)
# View 层额外需要 Qt6::SerialPort：CH32H417 IAP 升级走 CDC 虚拟串口
# （PV/pv/dialogs/iapdialog.cpp，按 VID/PID 找口 + 收发帧）。
set(QT_GUI_LIBS Qt6::Widgets Qt6::Svg Qt6::Multimedia Qt6::SerialPort)
add_definitions(${Qt6Gui_DEFINITIONS} ${Qt6Widgets_DEFINITIONS})
if(APPLE)
	find_package(Qt6DBus REQUIRED)
	set(QT_LIBRARIES ${QT_LIBRARIES} Qt6::DBus)
	set(QT_CORE_LIBS ${QT_CORE_LIBS} Qt6::DBus)
endif()


#===============================================================================
#= nlohmann/json (header-only JSON library for API layer)
#-------------------------------------------------------------------------------
# Try system package first, fall back to FetchContent
find_package(nlohmann_json 3.2.0 QUIET)
if(NOT nlohmann_json_FOUND)
    include(FetchContent)
    FetchContent_Declare(
        nlohmann_json
        GIT_REPOSITORY https://github.com/nlohmann/json.git
        GIT_TAG v3.11.3
    )
    FetchContent_MakeAvailable(nlohmann_json)
endif()

#===============================================================================
#= boost
#-------------------------------------------------------------------------------
if(POLICY CMP0167)
	cmake_policy(SET CMP0167 NEW)
endif()
find_package(Boost 1.42 QUIET)

if(NOT Boost_FOUND)
	message(FATAL_ERROR  "Please install boost!")
endif()

message("----- boost:")
message(STATUS "	 includes:" ${Boost_INCLUDE_DIRS})
include_directories(${Boost_INCLUDE_DIRS})

#===============================================================================
#= Dependencies
#-------------------------------------------------------------------------------

find_package(Threads)

#===============================================================================
#= mimalloc (performance allocator) — built from source (vendored submodule)
#= Used by libsigrokdecode/ann_batch.c and
#= PXView/pv/data/decode/annotation_heap.cpp for per-session annotation heaps.
#=
#= Built from the vendored submodule (mimalloc/, pinned to v3.5.0) with the
#= global malloc override DISABLED (MI_OVERRIDE=OFF and, on macOS,
#= MI_OSX_ZONE/MI_OSX_INTERPOSE=OFF).
#=
#= Why: Homebrew's prebuilt mimalloc is compiled with MI_OVERRIDE=ON, which on
#= macOS installs a global malloc-zone override. The embedded Python 3.14 then
#= dispatches its malloc (from ctypes struct init during decoder import)
#= through libsystem_malloc into the mimalloc zone, where the allocation
#= faults (EXC_BAD_ACCESS), crashing startup at srd_decoder_load_all.
#=
#= Building with the override off keeps the explicit mi_heap_* API (used by
#= the annotation heaps) but registers no malloc override — one code path on
#= all platforms, no per-platform #ifdefs.
#=
#= IMPORTANT — vendored headers must win over any system-installed mimalloc.h.
#= The include_directories() calls earlier in this file inject prefix dirs such
#= as /opt/homebrew/include (Boost/ZLIB/libusb/FFTW on macOS, /ucrt64/include on
#= MSYS2), and CMake emits *directory-level* -I flags BEFORE *target-level*
#= ones — so mimalloc's own
#=     target_include_directories(mimalloc-static PUBLIC .../mimalloc/include)
#= is searched LAST and loses to the system header. When the system mimalloc is
#= not exactly v3.5.0, vendored sources compile against a foreign header:
#= macOS runners hit `static declaration of 'mi_theap_alloc_new' follows
#= non-static declaration` (Homebrew's newer mimalloc.h declares it
#= mi_decl_export, v3.5.0 src/alloc.c defines it static).
#= Fix: push the vendored include dir to the FRONT of the directory-level list
#= (BEFORE) so every target — mimalloc's own objects AND PXView/pxviewd, which
#= consume <mimalloc.h> through MIMALLOC_LIB's PUBLIC interface — sees the
#= header matching the library that is actually linked.
#-------------------------------------------------------------------------------
if(EXISTS "${CMAKE_SOURCE_DIR}/mimalloc/include/mimalloc.h")
	include_directories(BEFORE ${CMAKE_SOURCE_DIR}/mimalloc/include)
else()
	message(WARNING "mimalloc submodule not initialized (mimalloc/include/mimalloc.h missing) "
	                "— falling back to any system mimalloc.h, which may not match the vendored sources.")
endif()

set(MI_OVERRIDE      OFF CACHE BOOL "Override standard malloc interface (disabled)" FORCE)
set(MI_OSX_ZONE      OFF CACHE BOOL "macOS malloc-zone override (disabled)" FORCE)
set(MI_OSX_INTERPOSE OFF CACHE BOOL "macOS interpose override (disabled)" FORCE)
set(MI_BUILD_SHARED  OFF CACHE BOOL "Build shared library (not needed)" FORCE)
set(MI_BUILD_OBJECT  OFF CACHE BOOL "Build object library (not needed)" FORCE)
set(MI_BUILD_TESTS   OFF CACHE BOOL "Build test executables (not needed)" FORCE)
add_subdirectory(${CMAKE_SOURCE_DIR}/mimalloc EXCLUDE_FROM_ALL)
set(MIMALLOC_LIB mimalloc-static)

#= mimalloc 仅通过 $ENV{MSYSTEM} 识别 MSYS2 UCRT64（mimalloc/CMakeLists.txt 的
#= `if("$ENV{MSYSTEM}" STREQUAL "UCRT64")`），而本项目通常在普通 PowerShell/cmd 里
#= configure，该环境变量不存在 —— 于是 MI_MINGW_UCRT64 缺失，mimalloc 在 MinGW 下
#= 会同时编译两条初始化路径：
#=   * src/prim/prim.c 的 GCC 构造函数 mi_process_attach（因 MI_PRIM_HAS_PROCESS_ATTACH
#=     未定义而被启用），
#=   * src/prim/windows/prim.c 里 .CRT$XLB/.CRT$XLY/.CRT$XIB 的 TLS 回调注册
#=     （该注册不受同一宏保护）。
#= 两条路径都会调用 _mi_auto_process_init() → _mi_options_post_init() →
#= mi_add_stderr_output()，第二次调用触发 options.c 的
#= `mi_assert_internal(mi_out_default == NULL)`。Release 构建 MI_DEBUG=0 断言被编译
#= 掉所以一直静默，Debug 构建（MI_DEBUG=2）则直接 abort（0xC0000409）。
#= 这里按编译器实际 CRT 显式补上该宏，使 mimalloc 只保留 TLS/CRT 单一路径。
if(WIN32 AND MINGW)
	include(CheckCSourceCompiles)
	check_c_source_compiles("#include <_mingw.h>
#ifndef _UCRT
#error not a UCRT based toolchain
#endif
int main(void) { return 0; }" PXVIEW_MINGW_UCRT_TOOLCHAIN)
	if(PXVIEW_MINGW_UCRT_TOOLCHAIN)
		target_compile_definitions(mimalloc-static PRIVATE MI_MINGW_UCRT64=1)
	endif()
endif()

message("----- mimalloc:")
message(STATUS "	 library: ${MIMALLOC_LIB} (vendored submodule, MI_OVERRIDE=OFF)")
message(STATUS "	 init path: ${PXVIEW_MINGW_UCRT_TOOLCHAIN} (UCRT toolchain → MI_MINGW_UCRT64)")

#===============================================================================
#= Aggregated link libraries for pxview-core / PXView executable
# This was lost when the original monolithic CMakeLists.txt was split into
# cmake/*.cmake modules. Restored here so pxview-core (CMakeLists.txt:107)
# gets glib/FFTW/zlib/boost/Python3 link libs.
# NOTE: libusb-1.0 is NOT linked here — it is an internal dependency of
# libsigrok.dll. PXView code only uses LIBUSB_SPEED_* compile-time enum
# constants from <libusb-1.0/libusb.h> (include path is in
# include_directories above). Linking libusb here would cause PXView.exe
# to load a second libusb-1.0.dll instance, creating two independent
# libusb contexts that conflict with libsigrok's context (manifests as
# LIBUSB_ERROR_ACCESS during scan and "Failed to get libusb file
# descriptors" during capture).
#-------------------------------------------------------------------------------
set(PXVIEW_LINK_LIBS
	${GLIB_LIBRARIES}
	${FFTW_LIBRARIES}
	${ZLIB_LIBRARIES}
	${Boost_LIBRARIES}
	${PY_LIB}
	${CMAKE_THREAD_LIBS_INIT}
)
