#===============================================================================
#= PXView QTest Unit Tests
#-------------------------------------------------------------------------------
# Qt6 Test framework + CTest integration.
# Each test file compiles as an independent executable, auto-registered with CTest.
#
# This directory is only added when -DENABLE_TESTS=ON is passed to CMake.
# Tests are compiled as part of the default build (no EXCLUDE_FROM_ALL),
# so `ninja` builds them and `ninja test` / `ctest` runs them.
#
#   # Configure with tests:
#   cmake -DENABLE_TESTS=ON -B build -G Ninja
#
#   # Build (tests are included in default target):
#   cmake --build build
#
#   # Run all tests:
#   cd build && ctest --output-on-failure
#
#   # Run a single test:
#   cd build && ctest -R test_cursor_registry --output-on-failure
#
# Directory structure:
#   tests/qtest/
#   ├── CMakeLists.txt           (this file)
#   ├── core/
#   │   └── test_cursor_registry.cpp    (29 tests)
#   ├── data/
#   │   └── test_trigger_config.cpp     (27 tests)
#   ├── api/
#   │   ├── test_result_types.cpp       (15 tests)
#   │   └── test_binary_codec.cpp       (26 tests)
#   └── view/
#       ├── test_view_layout.cpp        (30 tests)
#       └── test_trace_visitor.cpp      (18 tests)
#===============================================================================

find_package(Qt6 REQUIRED COMPONENTS Test Core Gui Widgets)

# ==== Memory/UB sanitizer gate (harden-review-findings T13 / R5) ====
# Enable with: cmake .. -DPXVIEW_ENABLE_SANITIZERS=ON
# Applies -fsanitize=address,undefined to every pv_add_qtest target. Default
# OFF so normal builds are unaffected. Sources compiled directly into a test
# executable (e.g. logicsnapshot.cpp) get instrumented, exposing leaks/UAF/UB.
option(PXVIEW_ENABLE_SANITIZERS
    "Build PXView qtest targets with AddressSanitizer + UBSan" OFF)

set(PXVIEW_INCLUDE_DIR "${CMAKE_SOURCE_DIR}/PXView")

# ---- Helper: add a QTest executable with optional extra source files ----
# Usage:
#   pv_add_qtest(target_name source_file [extra_source1 ...])
function(pv_add_qtest target_name)
    set(_sources ${ARGN})
    add_executable(${target_name} ${_sources})
    # Enable AUTOMOC so Q_OBJECT classes in .cpp files get .moc generated
    set_target_properties(${target_name} PROPERTIES AUTOMOC ON)
    target_include_directories(${target_name} PRIVATE
        ${PXVIEW_INCLUDE_DIR}
    )
    # Link Qt6::Widgets + Qt6::Gui because the parent project globally defines
    # QT_WIDGETS_LIB / QT_GUI_LIB via add_definitions(), which makes QTEST_MAIN
    # expand to QApplication(argc, argv) — requiring Widgets.
    target_link_libraries(${target_name} PRIVATE
        Qt6::Test
        Qt6::Core
        Qt6::Gui
        Qt6::Widgets
        ${MIMALLOC_LIB}
    )
    # C++23 for std::expected (used by api/types.h Result<T>)
    target_compile_features(${target_name} PRIVATE cxx_std_23)
    # Force console subsystem on MinGW (otherwise linker looks for WinMain)
    if(MINGW)
        target_link_options(${target_name} PRIVATE -mconsole)
    endif()
    # Memory/UB sanitizer gate (see option above).
    if(PXVIEW_ENABLE_SANITIZERS)
        target_compile_options(${target_name} PRIVATE
            -fsanitize=address,undefined -fno-omit-frame-pointer)
        target_link_options(${target_name} PRIVATE
            -fsanitize=address,undefined)
    endif()
    # Register with CTest
    add_test(NAME ${target_name} COMMAND ${target_name})
    # Offscreen platform for headless CI
    set_tests_properties(${target_name} PROPERTIES
        ENVIRONMENT "QT_QPA_PLATFORM=offscreen"
    )
endfunction()

# ==== Core layer tests ====
pv_add_qtest(test_user_decoder_import
    core/test_user_decoder_import.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/utility/path.cpp
)
set_tests_properties(test_user_decoder_import PROPERTIES TIMEOUT 20)

pv_add_qtest(test_cursor_registry
    core/test_cursor_registry.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/core/cursorregistry.cpp
)

# ==== P1-d DSO 电压换算因子契约（含已知缺陷表征）====
# 审计结论见 devdoc/P0-P1-P2架构设计与实施计划.md §4.9:
# 4 处 V/div 换算不是重复实现; convert_voltage 里 vfactor 被乘了两次(已知缺陷)。
# 依赖: measure_format.cpp (纯函数) + pxvdef.h (kDsoVdivs 等常量)。
pv_add_qtest(test_voltage_scale_factors
    core/test_voltage_scale_factors.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/core/measure_format.cpp
)

# ==== 性能指标注册表契约 ====
# 计数类指标是确定性的，断言精确值（驱动 N 次 → calls==N）；耗时类依赖墙钟，
# 只断言不变量（min<=avg<=max、窗口清零、无负数），绝不断言数值。注册表刻意
# Qt-free，所以直接编 perf.cpp 即可，无需链接 pxview-core。
pv_add_qtest(test_perf_registry
    core/test_perf_registry.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/base/perf.cpp
)
target_compile_definitions(test_perf_registry PRIVATE PXV_PERF)

# 不定义 PXV_PERF：证明关闭时宏展开为空操作，且不产生 unused-variable 告警、
# 不需要 #ifdef/#else（旧 perflog.h 迫使每个调用点写 15 行分支）。
pv_add_qtest(test_perf_noop
    core/test_perf_noop.cpp
)

# ==== 语言文件契约（顶层数组 + 注册页齐全 + 导入选项 id 三语齐全）====
# 回归保护：lang/cn/input_output.json 曾用 {"language":…,"items":[…]} 包装，而
# LangResource::load_page() 只认顶层数组 → 整页静默不加载，导入选项对话框全部
# 回退英文（文件语法合法，普通 JSON 检查发现不了）。只需 Qt，不链接核心库。
pv_add_qtest(test_lang_files
    core/test_lang_files.cpp
)
target_compile_definitions(test_lang_files PRIVATE
    PXVIEW_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
)

# ==== CaptureManager 离线状态机/查询单测 (Spec harden-review T7) ====
# MockSessionState 实现完整 ISessionState (pv::) + ISessionCoordination。链接方式:
#   * pxview-core 静态库 (capturemanager/eventbus/log/deviceagent + pxview-data/
#     config 传递提供) —— 复用预编译对象, 不重新枚举 core/data 源码。
#   * AUTOMOC 为 test.cpp 直接/间接包含的 QObject 头 (dstimer/decoderstack/
#     signalmodel/spectrumstack/mathstack/lissajousmodel 等) 生成 moc, 补上静态库
#     不携带的 QObject vtable/meta 符号 (静态库只带方法体, moc 在 exe 侧编译)。
#   * libsigrokdecode + common/*.c 直接编入目标, 提供 decoderstack 的 srd_* 与
#     deviceagent/驱动 的 unz_*/xlog_*。
#   * libsigrok 以 --whole-archive 链接 (对齐主 exe, deviceagent 的 sr_* 依赖)。
# GUI 的 LangResource/MsgBox 在测试内打桩 (离线路径不触达)。
# pxv_log 由 pxview-core 的 log.cpp 提供, 测试不再自行定义。
set(_CM_TEST_COMMON_SOURCES
    ${common_SOURCES}
    ${libsigrokdecode_SOURCES}
)
pv_add_qtest(test_capture_manager
    core/test_capture_manager.cpp
    ${_CM_TEST_COMMON_SOURCES}
    # pv/base/perf.cpp must be listed EXPLICITLY, not just inherited from
    # libpxview-core.a: these tests put libpxview-core BEFORE
    # libpxview-data on the link line, while pxview-data translation units
    # (decoderstack.cpp) reference the perf registry. A static archive can
    # only resolve against what it has already seen, so the reference stays
    # undefined — and with `-Wl,--whole-archive libsigrok` this ld fails
    # SILENTLY (`ld returned 5`, zero diagnostics).
    ${PXVIEW_INCLUDE_DIR}/pv/base/perf.cpp
)
target_include_directories(test_capture_manager PRIVATE
    ${CMAKE_SOURCE_DIR}/libsigrok/include
    ${CMAKE_SOURCE_DIR}/common
    ${CMAKE_SOURCE_DIR}/libsigrokdecode
)
# 显式把被间接包含的 QObject 头列为源, 让 AUTOMOC 为主被拉取的 core/data 类
# (DsTimer / DecoderStack) 生成 vtable + metaobject (静态库只带方法体, 不携带 moc)。
target_sources(test_capture_manager PRIVATE
    ${PXVIEW_INCLUDE_DIR}/pv/base/dstimer.h
    ${PXVIEW_INCLUDE_DIR}/pv/data/stack/decoderstack.h
)
# 顺序: 须把 Qt6::Gui 放在静态库之后, 否则 MinGW 的 --as-needed 会在静态库对象
# (pxview-config 的 QColor::fromString/lightness) 引用到之前就丢弃 Qt6Gui 导入库。
target_link_libraries(test_capture_manager PRIVATE pxview-core Qt6::Gui)
# 一锤定音: CMake 会把 pxview-core 的传递静态库 (config/data) 追加在显式 Qt6Gui
# 之后, 主 exe 靠自身 GUI 符号保住 Qt6Gui, 本测试自身对象很少引 QtGui → --as-needed
# 仍可能在 config 需要 QColor 前丢弃 Qt6Gui。显式关闭 --as-needed 确保 Qt6Gui 保留。
target_link_options(test_capture_manager PRIVATE $<$<NOT:$<BOOL:${ENABLE_LLD}>>:-Wl,--no-as-needed>)
if(WIN32)
    target_link_libraries(test_capture_manager PRIVATE
        "-Wl,--whole-archive" libsigrok "-Wl,--no-whole-archive")
elseif(NOT APPLE)
    target_link_libraries(test_capture_manager PRIVATE
        "-Wl,--whole-archive" libsigrok "-Wl,--no-whole-archive")
else()
    target_link_libraries(test_capture_manager PRIVATE libsigrok)
endif()

# ==== DecodeTaskManager 离线状态机/查询单测 (Spec harden-review T8) ====
# 与 test_capture_manager 同一套"链接桩外壳": 复用 pre-编译的 pxview-core +
# pxview-data + Hermes对象 (mock), 不重新枚举 core/data 源码。
#   * pxview-core 静态库 (decodetaskmanager/eventbus/documentregistry/log +
#     pxview-data/config 传递提供) —— 复用预编译对象。
#   * AUTOMOC 为被间接包含的 QObject 头 (dstimer/decoderstack) 生成 moc, 补上静态库
#     不携带的 vtable/meta 符号。
#   * libsigrokdecode + common/*.c 直接编入目标, 提供 decoderstack 的 srd_* 与
#     xlog_* (pxv_log 由 pxview-core 的 log.cpp 提供)。
#   * libsigrok 以 --whole-archive 链接 (对齐主 exe / test_capture_manager)。
pv_add_qtest(test_decode_task_manager
    core/test_decode_task_manager.cpp
    ${_CM_TEST_COMMON_SOURCES}
    # pv/base/perf.cpp must be listed EXPLICITLY, not just inherited from
    # libpxview-core.a: these tests put libpxview-core BEFORE
    # libpxview-data on the link line, while pxview-data translation units
    # (decoderstack.cpp) reference the perf registry. A static archive can
    # only resolve against what it has already seen, so the reference stays
    # undefined — and with `-Wl,--whole-archive libsigrok` this ld fails
    # SILENTLY (`ld returned 5`, zero diagnostics).
    ${PXVIEW_INCLUDE_DIR}/pv/base/perf.cpp
)
target_include_directories(test_decode_task_manager PRIVATE
    ${CMAKE_SOURCE_DIR}/libsigrok/include
    ${CMAKE_SOURCE_DIR}/common
    ${CMAKE_SOURCE_DIR}/libsigrokdecode
)
target_sources(test_decode_task_manager PRIVATE
    ${PXVIEW_INCLUDE_DIR}/pv/base/dstimer.h
    ${PXVIEW_INCLUDE_DIR}/pv/data/stack/decoderstack.h
    ${PXVIEW_INCLUDE_DIR}/pv/data/model/signalmodel.h
)
target_link_libraries(test_decode_task_manager PRIVATE pxview-core Qt6::Gui)
target_link_options(test_decode_task_manager PRIVATE $<$<NOT:$<BOOL:${ENABLE_LLD}>>:-Wl,--no-as-needed>)
if(WIN32)
    target_link_libraries(test_decode_task_manager PRIVATE
        "-Wl,--whole-archive" libsigrok "-Wl,--no-whole-archive")
elseif(NOT APPLE)
    target_link_libraries(test_decode_task_manager PRIVATE
        "-Wl,--whole-archive" libsigrok "-Wl,--no-whole-archive")
endif()

# ==== FilterProcessor 离线并发/排队单测（缺口审计③）====
# 覆盖此前只有手工 MCP pytest 套件才碰得到、CTest 零覆盖的 Core 逻辑：
# 清除排队（park 在 _edit_mutex）、_edit_intent_seq 最新写者优先、
# 同步清除等待真实还原、无活动时空操作。外壳同 test_decode_task_manager：
# FakeDispatcher 排队异步事件（测试内 drain 显式投递，不需要 Qt 事件循环），
# StubSession 提供真实 SessionData（内含真实 LogicSnapshot）。
pv_add_qtest(test_filter_processor
    core/test_filter_processor.cpp
    ${_CM_TEST_COMMON_SOURCES}
    # pv/base/perf.cpp must be listed EXPLICITLY, not just inherited from
    # libpxview-core.a: these tests put libpxview-core BEFORE
    # libpxview-data on the link line, while pxview-data translation units
    # (decoderstack.cpp) reference the perf registry. A static archive can
    # only resolve against what it has already seen, so the reference stays
    # undefined — and with `-Wl,--whole-archive libsigrok` this ld fails
    # SILENTLY (`ld returned 5`, zero diagnostics).
    ${PXVIEW_INCLUDE_DIR}/pv/base/perf.cpp
)
target_include_directories(test_filter_processor PRIVATE
    ${CMAKE_SOURCE_DIR}/libsigrok/include
    ${CMAKE_SOURCE_DIR}/common
    ${CMAKE_SOURCE_DIR}/libsigrokdecode
)
target_sources(test_filter_processor PRIVATE
    ${PXVIEW_INCLUDE_DIR}/pv/base/dstimer.h
    ${PXVIEW_INCLUDE_DIR}/pv/data/stack/decoderstack.h
    ${PXVIEW_INCLUDE_DIR}/pv/data/model/signalmodel.h
)
target_link_libraries(test_filter_processor PRIVATE pxview-core Qt6::Gui)
target_link_options(test_filter_processor PRIVATE $<$<NOT:$<BOOL:${ENABLE_LLD}>>:-Wl,--no-as-needed>)
if(WIN32)
    target_link_libraries(test_filter_processor PRIVATE
        "-Wl,--whole-archive" libsigrok "-Wl,--no-whole-archive")
elseif(NOT APPLE)
    target_link_libraries(test_filter_processor PRIVATE
        "-Wl,--whole-archive" libsigrok "-Wl,--no-whole-archive")
else()
    target_link_libraries(test_filter_processor PRIVATE libsigrok)
endif()

# ==== Data layer tests ====
pv_add_qtest(test_trigger_config
    data/test_trigger_config.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/triggerconfig.cpp
)

# ==== API layer tests ====
pv_add_qtest(test_result_types
    api/test_result_types.cpp
)
# test_result_types.cpp includes pv/api/types.h, which transitively pulls in
# pv/interface/event_notification.h -> <nlohmann/json.hpp>. On MSYS2/Windows
# nlohmann_json is fetched via FetchContent; its include path is only exposed
# through the nlohmann_json::nlohmann_json imported target (linked INTERFACE by
# pxview-interface). Without this link the MinGW CI build fails with
# "fatal error: nlohmann/json.hpp: No such file or directory".
target_link_libraries(test_result_types PRIVATE pxview-interface)

pv_add_qtest(test_binary_codec
    api/test_binary_codec.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/api/binary_codec.cpp
)

# ==== workspace 序列化往返 + 降级分支（tab 会话持久化）====
# 直接编译 workspace_io.cpp —— 它被刻意设计成零 View/QWidget 依赖，正是为了能
# 这样单测（per-tab 视图密度的 ViewLayout 转换留在 tab_manager.cpp）。路径经
# set_workspace_path_override 注入 QTemporaryDir，绝不触碰真实用户 profile；
# config 层只 stub 一个 GetProfileDir()。
# 覆盖：往返保真（含 connid / isFileDevice / session 内嵌 uiLayout）、文件缺失 /
# JSON 损坏 / 版本不支持 / tabs 为空 → 一律 false（降级不致命）。
pv_add_qtest(test_workspace_io
    mainwindow/test_workspace_io.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/mainwindow/workspace_io.cpp
)
target_include_directories(test_workspace_io PRIVATE
    ${CMAKE_SOURCE_DIR}/common
)

# ==== view_index / 信号分组不变量（widget-free 自由函数）====
# 校验逻辑已从 ViewSignalSync 抽到 view_index_invariants.cpp，其核心判定只吃
# std::vector<int>（零 View/QWidget/Trace 依赖），因此本测试目标只需编译该
# 核心 TU —— Trace/SignalGroup 适配层在 view_index_invariants_adapters.cpp，
# 由 GUI 目标编译，本测试不引用。
# 锁死两条契约：
#   1) view_index 必须是 0..n-1 的排列（无重复、无空洞）；
#   2) 每个 group 内的 view_index 必须连续 —— 且【只能对当轮分组判定】。
# 原始 bug 形态：不变量 2 的校验被塞在 normalize_view_indices() 末尾（即
# compute_signal_groups() 之前），读到上一轮陈旧分组 → 切 tab / 增删通道时
# 刷出 "group 5 内 view_index 不连续（9 后跟 15）" 的假告警。
pv_add_qtest(test_view_index_invariants
    view/test_view_index_invariants.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/view/view_index_invariants.cpp
)

# ==== 通道顺序归一化 / 信号分组自动归类（Core data 层纯算法）====
# Issue #25 回归防线：order 算法位于 data 层 pv/data/model/signal_order.cpp
# （零 Trace/QWidget 依赖），顺序权威为同层 SignalLayoutModel。
# 锁死：
#   1) 新添加的解码行默认锚定到其绑定逻辑通道中最后一条之后（不是列表末尾）；
#   2) 已有显式 view_index（拖动/配置恢复）的解码行永不被锚定拉回；
#   3) 解码行与包含其绑定通道的相邻组自动归并；不归并时独立成组；
#   4) 任何情况下 view_index 都是 0..n-1 排列且每组内序号连续（不变量 1/2）。
pv_add_qtest(test_signal_order
    view/test_signal_order.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/model/signal_order.cpp
)

# ==== Core 布局模型（顺序唯一权威 / 几何镜像 / 跨模式失效）====
pv_add_qtest(test_signal_layout_model
    data/test_signal_layout_model.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/model/signallayoutmodel.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/model/signal_order.cpp
)
target_include_directories(test_signal_layout_model PRIVATE
    ${CMAKE_SOURCE_DIR}/libsigrok/include
    ${CMAKE_SOURCE_DIR}/common
)
target_link_libraries(test_signal_layout_model PRIVATE -lglib-2.0)

# ==== View layer tests (header-only mocks) ====
pv_add_qtest(test_view_layout
    view/test_view_layout.cpp
)

# SignalFactory change-event classification — pure header-only function
# (change_event.h), zero View-layer concrete dependencies.
pv_add_qtest(test_change_event
    view/test_change_event.cpp
)

pv_add_qtest(test_trace_visitor
    view/test_trace_visitor.cpp
)

# 浮窗局部坐标钳制（毛刺滤波浮窗跨 DPI 飘到屏幕顶部的回归契约）
pv_add_qtest(test_popup_position
    view/test_popup_position.cpp
)

# ==== 通道拖动动画：双层 y 坐标契约 ====
# 直接测试 Trace 的双层 y 坐标（_v_offset / _visual_v_offset）与动画入口。
# 无 Widget / 数据源依赖: 测试内 MockRenderView + ProbeTrace 承接 repaint 回调
# 与 IRenderView 抽象接口。锁死"无动画时两层同步 / 有动画时 visual 不被拽走 /
# 哨兵不插值"这几条只在运行时才会被违反、且破坏了就是"通道瞬移"的不变量。
#
# 链接 pxview-render（而不是像 test_rasterize 那样只编 trace.cpp）：
#   Trace / SelectableItem 都是 QObject，二者的 moc 由 pxview-render 统一持有
#   （"moc follows impl"，见 CMake/render_sources.cmake 的 PXVIEW_RENDER_HEADERS_MOC）。
#   若让本目标自行 AUTOMOC，只会为 trace.h 生成 moc，而它引用的
#   SelectableItem::staticMetaObject / qt_metacall 无处解析 —— 链接期报出无字的
#   `collect2: ld returned 5`（ld 的真实诊断被 collect2 吞掉）。
#   --no-as-needed 保底：本目标对象很少引 QtGui，MinGW 可能在静态库需要前就丢弃它。
pv_add_qtest(test_v_offset_animation
    view/test_v_offset_animation.cpp
)
target_include_directories(test_v_offset_animation PRIVATE
    ${CMAKE_SOURCE_DIR}/libsigrok/include
    ${CMAKE_SOURCE_DIR}/common
)
target_link_libraries(test_v_offset_animation PRIVATE pxview-render Qt6::Gui)
target_link_options(test_v_offset_animation PRIVATE $<$<NOT:$<BOOL:${ENABLE_LLD}>>:-Wl,--no-as-needed>)

# ==== 滚轮缩放动画状态机：复合目标累计契约 ====
# 纯逻辑、零依赖（zoom_animation.h 只依赖 <cstdint>），因此不需要链接任何
# 静态库，也不会拖入 Widget / 数据源。锁死的核心不变量是"连续快速滚动 N 格，
# 交付缩放量必须恰为 zoom_factor^N"——实测缺陷版本（基准取当前显示值而非旧
# 目标）在 29 个手势上只交付了 26% 的缩放量，表现就是"缩放明显跟不上滚轮"。
pv_add_qtest(test_zoom_animation
    view/test_zoom_animation.cpp
)

# ==== 拖拽释放惯性滚动积分器：指数衰减位移契约 ====
# 纯逻辑、零依赖（pan_decay.h 只依赖 <cmath>/<cstdint>）。锁死"帧位移之和
# 必须精确等于解析值 v0·τ"（积分是精确的，不是每帧 v·dt 的近似累加）、逐帧
# 减速单调、停止阈值结算尾差、时钟跳跃一帧收敛这几条惯性手感的不变量。
pv_add_qtest(test_pan_decay
    view/test_pan_decay.cpp
)

# ==== 水平平移动画状态机：缓出过渡契约 ====
# 纯逻辑、零依赖（pan_animation.h 只依赖 <cmath>/<cstdint>）。锁死"终点精确、
# 全程单调逼近不回弹、缓出前段快、时钟跳跃一帧收敛、双向对称、重定目标不回跳"
# 这几条程序化跳转（边沿导航等）过渡手感的不变量。
pv_add_qtest(test_pan_animation
    view/test_pan_animation.cpp
)

# ==== 让位拖动"整列平移"复现器 ====
# 按生产代码的真实调用顺序（mousePress 采锚点 → mouseMove 逐帧 force + 让位）
# 串起来跑一次拖动，验证"其余通道的槽位集合不随被拖项移动而整体平移"。
pv_add_qtest(test_make_way_drag_sim
    view/test_make_way_drag_sim.cpp
)
target_include_directories(test_make_way_drag_sim PRIVATE
    ${CMAKE_SOURCE_DIR}/libsigrok/include
    ${CMAKE_SOURCE_DIR}/common
)
target_link_libraries(test_make_way_drag_sim PRIVATE pxview-render Qt6::Gui)
target_link_options(test_make_way_drag_sim PRIVATE $<$<NOT:$<BOOL:${ENABLE_LLD}>>:-Wl,--no-as-needed>)

# ==== 波形光栅化纯函数直测 (modernize-thread-model Task 2.6) ====
# 直接编译 rasterize.cpp + 三个快照数据层源文件, 内部 stub xlog。
# 无 View/QWidget 依赖: 直接构造 snapshot + 值参数, 用 QImage 承载 QPainter
# 调 rasterize_logic_channel / rasterize_dso_channel / rasterize_analog_channel
# 并断言像素 (logic 波形/glitch live-preview overlay/DSO+Analog 双模式)。
pv_add_qtest(test_rasterize
    view/test_rasterize.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/view/renderer/rasterize.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/snapshot.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/logicsnapshot.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/logicsnapshot_diskcache_writer.cpp
    # The perf registry is now a real library (pv/base/perf.cpp) rather
    # than header-only globals: copy_audit.h / perflog.h forward into it,
    # so every target that compiles a snapshot/capture source directly
    # must carry the implementation too.
    ${PXVIEW_INCLUDE_DIR}/pv/base/perf.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/logicsnapshot_glitch_filter.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/logicsnapshot_pattern_search.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/logicsnapshot_edge_scan.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/dsosnapshot.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/analogsnapshot.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/cache/mmap_allocator.cpp
)
target_include_directories(test_rasterize PRIVATE
    ${CMAKE_SOURCE_DIR}/libsigrok/include
    ${CMAKE_SOURCE_DIR}/common
)

# ==== logic 模式渲染成本量化（决策门禁：先量化再改代码）====
# 直接调用 rasterize_logic_channel / LogicSnapshot::get_display_edges 的纯路径,
# 矩阵化测量 {缩放级别 × 数据密度 × 通道数} 下的每通道与整帧重建耗时, 用于判定
# logic 模式低帧率的瓶颈在「mipmap 边沿扫描」还是「绘制/整帧重建」, 而不是靠
# 静态阅读猜测。依赖链同 test_rasterize（纯数据层 + QtGui, 无 QWidget）。
# 强制 -O2: 成本数据必须反映 Release 行为, 否则 DEBUG(-O0) 的绝对耗时会被放大
# 数倍而失去决策价值（相对缩放趋势不受构建类型影响）。
#
# 【默认不构建/不注册】本用例断言的是**墙钟耗时预算**：并行跑全量 ctest 时 CPU
# 争用会让它超预算而必然误报失败（单独跑约 25s 可过）。它只是当初定位瓶颈用的
# 一次性量化工具，不是回归门禁 —— 每次都误报会淹没真正的失败信号。
# 需要测量时用：cmake -DPXVIEW_BUILD_RENDER_COST_TEST=ON .. && ninja test_logic_render_cost
option(PXVIEW_BUILD_RENDER_COST_TEST
    "构建墙钟耗时的渲染成本量化用例 test_logic_render_cost（默认关闭，见上方说明）"
    OFF)

if(PXVIEW_BUILD_RENDER_COST_TEST)
pv_add_qtest(test_logic_render_cost
    view/test_logic_render_cost.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/view/renderer/rasterize.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/snapshot.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/logicsnapshot.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/logicsnapshot_diskcache_writer.cpp
    # The perf registry is now a real library (pv/base/perf.cpp) rather
    # than header-only globals: copy_audit.h / perflog.h forward into it,
    # so every target that compiles a snapshot/capture source directly
    # must carry the implementation too.
    ${PXVIEW_INCLUDE_DIR}/pv/base/perf.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/logicsnapshot_glitch_filter.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/logicsnapshot_pattern_search.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/logicsnapshot_edge_scan.cpp
    # rasterize.cpp 同时定义 dso/analog 栅格化, 链接需要这两个快照的符号
    # (本测试只调用 logic 路径, 但目标文件整体链接)。
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/dsosnapshot.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/analogsnapshot.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/cache/mmap_allocator.cpp
)
target_include_directories(test_logic_render_cost PRIVATE
    ${CMAKE_SOURCE_DIR}/libsigrok/include
    ${CMAKE_SOURCE_DIR}/common
)
target_compile_options(test_logic_render_cost PRIVATE -O2)
endif()

# ==== LogicSnapshot raw 存储路径 (P5 diff+ctz 毛刺滤波) ====
# 直接编译 raw 数据层源文件 (不链接 pxview-data), 内部 stub xlog.
# 依赖: snapshot / logicsnapshot / diskcache_writer / glitch_filter / mmap_allocator
#       + leaf_block_pool (header-only) + libsigrok 头 + common (xlog.h).
pv_add_qtest(test_logic_snapshot_raw
    data/test_logic_snapshot_raw.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/snapshot.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/logicsnapshot.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/logicsnapshot_diskcache_writer.cpp
    # The perf registry is now a real library (pv/base/perf.cpp) rather
    # than header-only globals: copy_audit.h / perflog.h forward into it,
    # so every target that compiles a snapshot/capture source directly
    # must carry the implementation too.
    ${PXVIEW_INCLUDE_DIR}/pv/base/perf.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/logicsnapshot_glitch_filter.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/logicsnapshot_pattern_search.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/logicsnapshot_edge_scan.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/cache/mmap_allocator.cpp
)
target_include_directories(test_logic_snapshot_raw PRIVATE
    ${CMAKE_SOURCE_DIR}/libsigrok/include
    ${CMAKE_SOURCE_DIR}/common
)

# ==== 实时采集逐样本一致性回归 (v1.6.8 "滤毛刺后变 0x55 交替" 现场 bug) ====
# 按设备真实节奏(65536 样本/包、跨未写满的 leaf block)分包喂入 LA_SPLIT_DATA,
# 采集结束后回读并断言 mem[s] == src[s]。依赖链同 test_logic_snapshot_raw。
pv_add_qtest(test_logic_snapshot_live_fill
    data/test_logic_snapshot_live_fill.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/snapshot.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/logicsnapshot.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/logicsnapshot_diskcache_writer.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/base/perf.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/logicsnapshot_glitch_filter.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/logicsnapshot_pattern_search.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/logicsnapshot_edge_scan.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/cache/mmap_allocator.cpp
)
target_include_directories(test_logic_snapshot_live_fill PRIVATE
    ${CMAKE_SOURCE_DIR}/libsigrok/include
    ${CMAKE_SOURCE_DIR}/common
)

# ==== LogicSnapshot 查询原语对拍 (B5: get_samples / nxt/pre edge / display edges) ====
# 依赖链同 test_logic_snapshot_raw。
pv_add_qtest(test_logic_snapshot_query
    data/test_logic_snapshot_query.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/snapshot.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/logicsnapshot.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/logicsnapshot_diskcache_writer.cpp
    # The perf registry is now a real library (pv/base/perf.cpp) rather
    # than header-only globals: copy_audit.h / perflog.h forward into it,
    # so every target that compiles a snapshot/capture source directly
    # must carry the implementation too.
    ${PXVIEW_INCLUDE_DIR}/pv/base/perf.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/logicsnapshot_glitch_filter.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/logicsnapshot_pattern_search.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/logicsnapshot_edge_scan.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/cache/mmap_allocator.cpp
)
target_include_directories(test_logic_snapshot_query PRIVATE
    ${CMAKE_SOURCE_DIR}/libsigrok/include
    ${CMAKE_SOURCE_DIR}/common
)

# ==== C1/C2 性能门禁 + B5 mmap round-trip ====
# CROSS 位拷贝吞吐 / mmap 持续写吞吐 / mmap 读回哈希一致。
# 依赖链同 test_logic_snapshot_raw。
pv_add_qtest(test_logic_snapshot_cross_throughput
    data/test_logic_snapshot_cross_throughput.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/snapshot.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/logicsnapshot.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/logicsnapshot_diskcache_writer.cpp
    # The perf registry is now a real library (pv/base/perf.cpp) rather
    # than header-only globals: copy_audit.h / perflog.h forward into it,
    # so every target that compiles a snapshot/capture source directly
    # must carry the implementation too.
    ${PXVIEW_INCLUDE_DIR}/pv/base/perf.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/logicsnapshot_glitch_filter.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/logicsnapshot_pattern_search.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/logicsnapshot_edge_scan.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/cache/mmap_allocator.cpp
)
target_include_directories(test_logic_snapshot_cross_throughput PRIVATE
    ${CMAKE_SOURCE_DIR}/libsigrok/include
    ${CMAKE_SOURCE_DIR}/common
)

# ==== P2 决策门禁: 采集入队 staging 拷贝成本量化 ====
# 量化 logicsnapshot_diskcache_writer.cpp:140 那笔唯一整包拷贝的 CPU/内存代价,
# 对比 现状 / A3 池化 / A1 零拷贝 三个变体, 为"是否改动 libsigrok 数据包契约"
# 提供数据。依赖链同 test_logic_snapshot_cross_throughput。
pv_add_qtest(test_feed_staging_copy_cost
    data/test_feed_staging_copy_cost.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/snapshot.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/logicsnapshot.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/logicsnapshot_diskcache_writer.cpp
    # The perf registry is now a real library (pv/base/perf.cpp) rather
    # than header-only globals: copy_audit.h / perflog.h forward into it,
    # so every target that compiles a snapshot/capture source directly
    # must carry the implementation too.
    ${PXVIEW_INCLUDE_DIR}/pv/base/perf.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/logicsnapshot_glitch_filter.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/logicsnapshot_pattern_search.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/logicsnapshot_edge_scan.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/cache/mmap_allocator.cpp
)
target_include_directories(test_feed_staging_copy_cost PRIVATE
    ${CMAKE_SOURCE_DIR}/libsigrok/include
    ${CMAKE_SOURCE_DIR}/common
)

# ==== Demo 模式 1GHz 125ms 采集性能全链路量化测试 ====
pv_add_qtest(test_demo_1ghz_benchmark
    data/test_demo_1ghz_benchmark.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/snapshot.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/logicsnapshot.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/logicsnapshot_diskcache_writer.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/base/perf.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/logicsnapshot_glitch_filter.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/logicsnapshot_pattern_search.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/logicsnapshot_edge_scan.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/cache/mmap_allocator.cpp
)
target_include_directories(test_demo_1ghz_benchmark PRIVATE
    ${CMAKE_SOURCE_DIR}/libsigrok/include
    ${CMAKE_SOURCE_DIR}/common
)
target_compile_options(test_demo_1ghz_benchmark PRIVATE -O2)

# ==== PXL 外部导入回放性能全链路量化测试 ====
pv_add_qtest(test_pxl_import_benchmark
    data/test_pxl_import_benchmark.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/snapshot.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/logicsnapshot.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/logicsnapshot_diskcache_writer.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/base/perf.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/logicsnapshot_glitch_filter.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/logicsnapshot_pattern_search.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/logicsnapshot_edge_scan.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/cache/mmap_allocator.cpp
)
target_include_directories(test_pxl_import_benchmark PRIVATE
    ${CMAKE_SOURCE_DIR}/libsigrok/include
    ${CMAKE_SOURCE_DIR}/common
)
target_compile_options(test_pxl_import_benchmark PRIVATE -O2)



# ==== P1-a 解码 chunk 对齐契约回归 ====
# 锁定 decoderstack.cpp P1-a 修复依赖的两条不变式:
#   1) 迭代器指针按字节向下取整 (非 8 对齐起点 == 对齐起点同指针)
#   2) get_iterator_valid_length() 精确到 leaf block 末尾, 窗口不跨块
# 覆盖 2 个 leaf block + 非 8 对齐起点。依赖链同 test_logic_snapshot_query。
pv_add_qtest(test_decode_chunk_alignment
    data/test_decode_chunk_alignment.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/snapshot.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/logicsnapshot.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/logicsnapshot_diskcache_writer.cpp
    # The perf registry is now a real library (pv/base/perf.cpp) rather
    # than header-only globals: copy_audit.h / perflog.h forward into it,
    # so every target that compiles a snapshot/capture source directly
    # must carry the implementation too.
    ${PXVIEW_INCLUDE_DIR}/pv/base/perf.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/logicsnapshot_glitch_filter.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/logicsnapshot_pattern_search.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/logicsnapshot_edge_scan.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/cache/mmap_allocator.cpp
)
target_include_directories(test_decode_chunk_alignment PRIVATE
    ${CMAKE_SOURCE_DIR}/libsigrok/include
    ${CMAKE_SOURCE_DIR}/common
)

# ==== P1-b mmap 区域生命周期契约回归 ====
# 锁定 mmap_region() 的引用计数语义: 读者钉住的映射在释放前不被解除;
# 几何变更重建 allocator 而旧映射存活; 几何一致复用同一 allocator。
# 依赖链同 test_logic_snapshot_query。
pv_add_qtest(test_mmap_region_lifetime
    data/test_mmap_region_lifetime.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/snapshot.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/logicsnapshot.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/logicsnapshot_diskcache_writer.cpp
    # The perf registry is now a real library (pv/base/perf.cpp) rather
    # than header-only globals: copy_audit.h / perflog.h forward into it,
    # so every target that compiles a snapshot/capture source directly
    # must carry the implementation too.
    ${PXVIEW_INCLUDE_DIR}/pv/base/perf.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/logicsnapshot_glitch_filter.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/logicsnapshot_pattern_search.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/logicsnapshot_edge_scan.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/cache/mmap_allocator.cpp
)
target_include_directories(test_mmap_region_lifetime PRIVATE
    ${CMAKE_SOURCE_DIR}/libsigrok/include
    ${CMAKE_SOURCE_DIR}/common
)

# ==== P1-c 统一读取抽象 SampleSpan 契约回归 ====
# 锁定三种存储布局（logic 位打包块树 / dso 通道平面 / analog 交织）经同一
# SampleSpan 结构暴露时的语义: start_sample 向下取整、contiguous_samples 硬上界、
# stride / bits_per_sample 正确, 并与旧 get_sample(s) 对拍。
pv_add_qtest(test_sample_span
    data/test_sample_span.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/snapshot.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/logicsnapshot.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/logicsnapshot_diskcache_writer.cpp
    # The perf registry is now a real library (pv/base/perf.cpp) rather
    # than header-only globals: copy_audit.h / perflog.h forward into it,
    # so every target that compiles a snapshot/capture source directly
    # must carry the implementation too.
    ${PXVIEW_INCLUDE_DIR}/pv/base/perf.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/logicsnapshot_glitch_filter.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/logicsnapshot_pattern_search.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/logicsnapshot_edge_scan.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/dsosnapshot.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/analogsnapshot.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/cache/mmap_allocator.cpp
)
target_include_directories(test_sample_span PRIVATE
    ${CMAKE_SOURCE_DIR}/libsigrok/include
    ${CMAKE_SOURCE_DIR}/common
)

# ==== EventBus 并发/析构语义 (harden-review-findings T6 / R2) ====
# 测试文件内定义 pxv_log 桩; 链接 eventbus + QtAsyncDispatcher + xlog.c 提供 xlog_warn。
pv_add_qtest(test_eventbus
    core/test_eventbus.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/core/eventbus.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/core/qt_async_dispatcher.cpp
    ${CMAKE_SOURCE_DIR}/common/log/xlog.c
)

# ==== LogicSnapshot cross 分块对齐 (harden-review-findings T5 / R3) ====
# 依赖链同 test_logic_snapshot_raw。
pv_add_qtest(test_logic_snapshot_cross_alignment
    data/test_logic_snapshot_cross_alignment.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/snapshot.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/logicsnapshot.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/logicsnapshot_diskcache_writer.cpp
    # The perf registry is now a real library (pv/base/perf.cpp) rather
    # than header-only globals: copy_audit.h / perflog.h forward into it,
    # so every target that compiles a snapshot/capture source directly
    # must carry the implementation too.
    ${PXVIEW_INCLUDE_DIR}/pv/base/perf.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/logicsnapshot_glitch_filter.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/logicsnapshot_pattern_search.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/logicsnapshot_edge_scan.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/cache/mmap_allocator.cpp
)
target_include_directories(test_logic_snapshot_cross_alignment PRIVATE
    ${CMAKE_SOURCE_DIR}/libsigrok/include
    ${CMAKE_SOURCE_DIR}/common
)

# ==== Glitch Filter 纯函数单测 (harden-review-findings T9 / R4) ====
# 依赖链同 test_logic_snapshot_raw; 覆盖 apply_glitch_filter_one_pass 阈值语义。
pv_add_qtest(test_glitch_filter
    data/test_glitch_filter.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/snapshot.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/logicsnapshot.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/logicsnapshot_diskcache_writer.cpp
    # The perf registry is now a real library (pv/base/perf.cpp) rather
    # than header-only globals: copy_audit.h / perflog.h forward into it,
    # so every target that compiles a snapshot/capture source directly
    # must carry the implementation too.
    ${PXVIEW_INCLUDE_DIR}/pv/base/perf.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/logicsnapshot_glitch_filter.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/logicsnapshot_pattern_search.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/logicsnapshot_edge_scan.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/cache/mmap_allocator.cpp
)
target_include_directories(test_glitch_filter PRIVATE
    ${CMAKE_SOURCE_DIR}/libsigrok/include
    ${CMAKE_SOURCE_DIR}/common
)

# ==== LogicSnapshot pattern 搜索子系统 + 显示边沿转发 (B5 扩展) ====
# pattern_search() / get_display_edges() / get_nxt_edge() / get_pre_edge()
# 的子系统实现 + 转发路径测试。依赖链同 test_logic_snapshot_query。
pv_add_qtest(test_logic_snapshot_pattern_search
    data/test_logic_snapshot_pattern_search.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/snapshot.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/logicsnapshot.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/logicsnapshot_diskcache_writer.cpp
    # The perf registry is now a real library (pv/base/perf.cpp) rather
    # than header-only globals: copy_audit.h / perflog.h forward into it,
    # so every target that compiles a snapshot/capture source directly
    # must carry the implementation too.
    ${PXVIEW_INCLUDE_DIR}/pv/base/perf.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/logicsnapshot_glitch_filter.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/logicsnapshot_pattern_search.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/logicsnapshot_edge_scan.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/cache/mmap_allocator.cpp
)
target_include_directories(test_logic_snapshot_pattern_search PRIVATE
    ${CMAKE_SOURCE_DIR}/libsigrok/include
    ${CMAKE_SOURCE_DIR}/common
)

# ==== AnalogSnapshot 数据层 (first_payload/append_payload/envelope/范围) ====
# 依赖: analogsnapshot + snapshot + libsigrok 头 + common (xlog.h)。内部 stub xlog。
pv_add_qtest(test_analog_snapshot
    data/test_analog_snapshot.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/snapshot.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/analogsnapshot.cpp
)
target_include_directories(test_analog_snapshot PRIVATE
    ${CMAKE_SOURCE_DIR}/libsigrok/include
    ${CMAKE_SOURCE_DIR}/common
)

# ==== DsoSnapshot 数据层 (first_payload/append_payload/envelope/instant) ====
# 依赖: dsosnapshot + snapshot + libsigrok 头 + common (xlog.h)。内部 stub xlog。
pv_add_qtest(test_dso_snapshot
    data/test_dso_snapshot.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/snapshot.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/dsosnapshot.cpp
    # measure_format.cpp: 测试用 core::convert_voltage 验证"测量档位上下文
    # (measure_voltage_factor + measure_probe_factor + data_scale) -> 伏特"
    # 的端到端量纲，与 test_voltage_scale_factors 共用同一实现。
    ${PXVIEW_INCLUDE_DIR}/pv/core/measure_format.cpp
)
target_include_directories(test_dso_snapshot PRIVATE
    ${CMAKE_SOURCE_DIR}/libsigrok/include
    ${CMAKE_SOURCE_DIR}/common
)

# ==== SignalModel / SignalConfigStore 数据层 ====
# signalmodel.cpp / signalconfigstore.cpp 使用 g_free/g_strdup (glib), 显式链接
# -lglib-2.0 (link_directories 已在 deps.cmake 全局设置)。snapshot.cpp 编译进目标
# 仅为提供 Snapshot 抽象基类的符号 (测试定义了 TestSnapshot 子类)。
pv_add_qtest(test_signal_model
    data/test_signal_model.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/model/signalmodel.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/model/signalconfigstore.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/model/signallayoutmodel.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/model/signal_order.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/snapshot/snapshot.cpp
)
target_include_directories(test_signal_model PRIVATE
    ${CMAKE_SOURCE_DIR}/libsigrok/include
    ${CMAKE_SOURCE_DIR}/common
)
target_link_libraries(test_signal_model PRIVATE -lglib-2.0)

# ==== RowData 批量/逐注解落库等价性（方案 E）====
# 直接编译 decode 数据层源文件（不链接 pxview-data），内部 stub xlog。
# 依赖: rowdata / annotation / annotationrestable / decoderstatus / annotation_heap
#       + libsigrokdecode 头 + common (xlog.h)。PXV_PERF 下 rowdata.cpp
#       经 perflog.h 引入 glib.h（全局 include/link dirs 已就绪，-lglib-2.0 显式链接）。
pv_add_qtest(test_rowdata_batch
    data/test_rowdata_batch.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/decode/rowdata.cpp
    # The perf registry is now a real library (pv/base/perf.cpp) rather
    # than header-only globals: copy_audit.h / perflog.h forward into it,
    # so every target that compiles a snapshot/capture source directly
    # must carry the implementation too.
    ${PXVIEW_INCLUDE_DIR}/pv/base/perf.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/decode/annotation.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/decode/annotationrestable.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/decode/decoderstatus.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/data/decode/annotation_heap.cpp
)
target_include_directories(test_rowdata_batch PRIVATE
    ${CMAKE_SOURCE_DIR}/libsigrokdecode
    ${CMAKE_SOURCE_DIR}/common
)
target_link_libraries(test_rowdata_batch PRIVATE -lglib-2.0)

# ==== SessionData/SessionDocument/SessionSnapshot (data 层 document trio) ====
# 走 Route B: 链接 pxview-core 静态库 (复用预编译 core/data/config 对象), 与
# test_capture_manager / test_decode_task_manager 同一套链接桩外壳:
#   * pxv_log 由 pxview-core 的 log.cpp 提供; xlog_* 由 common/log/xlog.c 提供
#     (测试文件内不再自行定义, 否则重复符号 —— 已从 test_session_document.cpp 移除)。
#   * libsigrokdecode + common/*.c 直接编入目标, 提供 decoderstack 的 srd_* 与
#     xlog_*; libsigrok 以 --whole-archive 链接。
#   * AUTOMOC 为被间接包含的 QObject 头 (dstimer/decoderstack) 生成 moc, 补上
#     静态库不携带的 vtable/meta 符号。
pv_add_qtest(test_session_document
    data/test_session_document.cpp
    ${_CM_TEST_COMMON_SOURCES}
    # pv/base/perf.cpp must be listed EXPLICITLY, not just inherited from
    # libpxview-core.a: these tests put libpxview-core BEFORE
    # libpxview-data on the link line, while pxview-data translation units
    # (decoderstack.cpp) reference the perf registry. A static archive can
    # only resolve against what it has already seen, so the reference stays
    # undefined — and with `-Wl,--whole-archive libsigrok` this ld fails
    # SILENTLY (`ld returned 5`, zero diagnostics).
    ${PXVIEW_INCLUDE_DIR}/pv/base/perf.cpp
)
target_include_directories(test_session_document PRIVATE
    ${CMAKE_SOURCE_DIR}/libsigrok/include
    ${CMAKE_SOURCE_DIR}/common
    ${CMAKE_SOURCE_DIR}/libsigrokdecode
)
target_sources(test_session_document PRIVATE
    ${PXVIEW_INCLUDE_DIR}/pv/base/dstimer.h
    ${PXVIEW_INCLUDE_DIR}/pv/data/stack/decoderstack.h
)
# 顺序: 须把 Qt6::Gui 放在静态库之后 (见 test_capture_manager 注释)。
target_link_libraries(test_session_document PRIVATE pxview-core Qt6::Gui)
target_link_options(test_session_document PRIVATE $<$<NOT:$<BOOL:${ENABLE_LLD}>>:-Wl,--no-as-needed>)
if(WIN32)
    target_link_libraries(test_session_document PRIVATE
        "-Wl,--whole-archive" libsigrok "-Wl,--no-whole-archive")
elseif(NOT APPLE)
    target_link_libraries(test_session_document PRIVATE
        "-Wl,--whole-archive" libsigrok "-Wl,--no-whole-archive")
endif()

# ==== 多 Tab (Session-Centric) 集成契约测试 ====
# 锁定 Session-Centric 演进引入的契约：per-tab 状态机、SignalModel
# stash/restore、CaptureBuffers 执行缓冲、DeviceManager handle 身份与
# 稳定性（原"关闭文件重开 handle 错位"回归保护）。
# 链接桩外壳同 test_session_document：复用 pxview-core 预编译对象 +
# libsigrokdecode/common 直编 + libsigrok --whole-archive。
pv_add_qtest(test_multi_tab_session
    core/test_multi_tab_session.cpp
    ${_CM_TEST_COMMON_SOURCES}
    # pv/base/perf.cpp must be listed EXPLICITLY, not just inherited from
    # libpxview-core.a: these tests put libpxview-core BEFORE
    # libpxview-data on the link line, while pxview-data translation units
    # (decoderstack.cpp) reference the perf registry. A static archive can
    # only resolve against what it has already seen, so the reference stays
    # undefined — and with `-Wl,--whole-archive libsigrok` this ld fails
    # SILENTLY (`ld returned 5`, zero diagnostics).
    ${PXVIEW_INCLUDE_DIR}/pv/base/perf.cpp
)
target_include_directories(test_multi_tab_session PRIVATE
    ${CMAKE_SOURCE_DIR}/libsigrok/include
    ${CMAKE_SOURCE_DIR}/common
    ${CMAKE_SOURCE_DIR}/libsigrokdecode
)
target_sources(test_multi_tab_session PRIVATE
    ${PXVIEW_INCLUDE_DIR}/pv/base/dstimer.h
    ${PXVIEW_INCLUDE_DIR}/pv/data/stack/decoderstack.h
    ${PXVIEW_INCLUDE_DIR}/pv/data/model/signalmodel.h
)
target_link_libraries(test_multi_tab_session PRIVATE pxview-core Qt6::Gui)
target_link_options(test_multi_tab_session PRIVATE $<$<NOT:$<BOOL:${ENABLE_LLD}>>:-Wl,--no-as-needed>)
if(WIN32)
    target_link_libraries(test_multi_tab_session PRIVATE
        "-Wl,--whole-archive" libsigrok "-Wl,--no-whole-archive")
elseif(NOT APPLE)
    target_link_libraries(test_multi_tab_session PRIVATE
        "-Wl,--whole-archive" libsigrok "-Wl,--no-whole-archive")
else()
    target_link_libraries(test_multi_tab_session PRIVATE libsigrok)
endif()

# ==== DiskCache 子系统 (config/mmap) ====
# P0 (零拷贝架构): DiskBufferManager / DiskWriteThread / DiskReadCache 三件套已删除
# —— 它们是被 MmapAllocator 取代的第二套（拷贝式）磁盘缓存实现，生产代码零调用，
# 设计方向与零拷贝相反（submit 内部 malloc 拷贝、load malloc 物化整块）。
# 保留的 cache 层只有 mmap_allocator.cpp（唯一存储后端，已由各 snapshot 测试覆盖）
# 与 disk_cache_config.h（MmapAllocator 的配置结构）。

# ==== PopupDlgList 遍历安全（重入 erase / 悬挂条目）====
# 直接编译 popupdlglist.cpp（含 pv/base/log.h，测试内 stub xlog）。
# 覆盖 0xc0000374 那一类生命周期 bug 中的"容器重入"分支：
#   * close() 经 closeEvent → ~PxDialog/~DSMessageBox → RemoveDlgFromList() 重入改同一个
#     vector —— 旧实现拿 begin()+i 跨过 close() 再 erase，会删掉旁观者甚至越界；
#   * 对话框被控件树销毁而没走 RemoveDlgFromList 时，裸指针条目会悬挂，
#     现已改 QPointer<QWidget> 自动置空并丢弃。
pv_add_qtest(test_popup_dlg_list
    ui/test_popup_dlg_list.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/ui/popupdlglist.cpp
)
target_include_directories(test_popup_dlg_list PRIVATE
    ${CMAKE_SOURCE_DIR}/common
)

# ==== csv 输出模块的通道计数 / 采样数契约（"导出 0 字节"回归）====
# 只走 libsigrok 公开 API 造一个假设备（sr_dev_inst_user_new +
# sr_dev_inst_channel_add / sr_dev_inst_channels_get / sr_dev_channel_enable），
# 再直接驱动 csv 输出模块，锁住两件事：
#   * 设备上还有本模块消费不了的类型（DSO）时，channel_count 与 channels_seen
#     必须同口径，否则每个数据包都被 "Discarding partial packet" 丢掉；
#   * 末尾短包必须按实际样本数输出，不能按上一包的 num_samples 补脏行。
# 旧实现在这些用例上确定性失败（24 行只写出 16 行 / 19 行变成 24 行）。
#
# 注意：这里**故意不**用 -Wl,--whole-archive（其它几个测试用）。本测试只用公开
# API，而 output.c 的 output_module_list[] 直接取 &output_csv 的地址，链接
# sr_output_find 就会把 csv.o 拉进来，无需全量保留。
# 反过来，本机 binutils（GNU ld 2.47.20260726）在 whole-archive 且存在未解析
# 符号时**静默失败**（collect2 只报 "ld returned 5 exit status"，零诊断），
# 而其它测试能过是因为它们额外编入了 common/ + libsigrokdecode/ 对象并链接
# pxview-core/pxview-data 等（已用最小对照实验定位）。
pv_add_qtest(test_csv_export_channels
    data/test_csv_export_channels.cpp
)
target_include_directories(test_csv_export_channels PRIVATE
    ${CMAKE_SOURCE_DIR}/libsigrok/include
    ${CMAKE_SOURCE_DIR}/common
)
# 普通链接（非 whole-archive）：只要被引用到的成员。
target_link_libraries(test_csv_export_channels PRIVATE libsigrok)

# ==== 导入/导出模块选项 + 导出格式白名单回归（".srzip 为 0 字节"）====
# 锁定三件事：
#   * 导出格式白名单：枚举真实的 sr_output_list()，srzip/null 仍在列表里但必须
#     被拒绝（旧代码"枚举全部"就会把它们列出来 —— 0 字节文件的入口），
#     csv/binary/vcd 等仍可用，非逻辑数据只允许 csv；
#   * 选项值类型契约：make_variant() 必须按 sr_option::def 的类型产出，
#     错型返回 nullptr —— sr_input_new() 对混型/未知键是整单拒绝的；
#   * 端到端：binary 模块 + numchannels=16 → 实例 16 通道（模块默认是 8）。
# 只走 libsigrok 公开 API；链接方式同 test_csv_export_channels（普通链接）。
pv_add_qtest(test_sr_options
    data/test_sr_options.cpp
)
target_include_directories(test_sr_options PRIVATE
    ${CMAKE_SOURCE_DIR}/libsigrok/include
    ${CMAKE_SOURCE_DIR}/common
)
target_link_libraries(test_sr_options PRIVATE libsigrok)

# ==== 「打开 .pxl / .sr / .srzip」可读性回归 ====
# 文件 → 打开 的过滤串新增了 *.sr / *.srzip（加载器 sr_session_load_file_device
# 本来就支持 upstream sigrok 的 version/metadata + logic-N 容器）。本测试把
# srzip 输出模块（唯一的 SR_OUTPUT_INTERNAL_IO_HANDLING 模块，自己写文件）产出的
# 归档用**同一个 API** 读回来，锁住通道数与采样率的往返一致——任何让这两个后缀
# 变成"能选但读不了"的改动都会在 CI 里失败。
pv_add_qtest(test_srzip_load
    data/test_srzip_load.cpp
)
target_include_directories(test_srzip_load PRIVATE
    ${CMAKE_SOURCE_DIR}/libsigrok/include
    ${CMAKE_SOURCE_DIR}/common
)
target_link_libraries(test_srzip_load PRIVATE libsigrok)

# ==== pv::prop::Int 编辑器的取值范围契约（uint64 被钉死在 0 的回归）====
# 只编 property.cpp + int.cpp + dsspinbox.cpp，Qt Widgets 环境（ctest 已设
# QT_QPA_PLATFORM=offscreen），不链接 libsigrok。
pv_add_qtest(test_prop_int_widget
    ui/test_prop_int_widget.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/prop/property.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/prop/int.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/ui/dsspinbox.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/ui/intspinbox.cpp
)
# GVariant 用到 glib（该目标不经 libsigrok，需显式链接；link_directories 已在
# deps.cmake 全局设置，与 test_signal_model/test_rowdata_batch 同法）。
target_link_libraries(test_prop_int_widget PRIVATE -lglib-2.0)

# ==== 导出 CSV → 用 csv 输入模块默认选项读回（往返契约）====
# 锁定"用户什么都不改直接确定也能导入我们自己的 CSV"，以及 Auto detect 入口
# （sr_input_scan_file）把这种文件识别成 csv。链接方式同 test_csv_export_channels。
pv_add_qtest(test_csv_roundtrip
    data/test_csv_roundtrip.cpp
)
target_include_directories(test_csv_roundtrip PRIVATE
    ${CMAKE_SOURCE_DIR}/libsigrok/include
    ${CMAKE_SOURCE_DIR}/common
)
target_link_libraries(test_csv_roundtrip PRIVATE libsigrok)

# ==== raw binary 文件名的参数提示（通道数/采样率）====
# 约定 "<base>-<N>ch-<rate>Hz.binary"：导出时写入、导入时填入选项对话框。
# 纯逻辑（只用 QRegularExpression），不链接 libsigrok。
pv_add_qtest(test_binary_name_hints
    data/test_binary_name_hints.cpp
)

# ==== 用户解码器热重载与同名覆盖测试 ====
pv_add_qtest(test_user_decoder_reload
    core/test_user_decoder_reload.cpp
    ${_CM_TEST_COMMON_SOURCES}
    ${PXVIEW_INCLUDE_DIR}/pv/base/perf.cpp
)
target_include_directories(test_user_decoder_reload PRIVATE
    ${CMAKE_SOURCE_DIR}/libsigrok/include
    ${CMAKE_SOURCE_DIR}/common
    ${CMAKE_SOURCE_DIR}/libsigrokdecode
)
target_sources(test_user_decoder_reload PRIVATE
    ${PXVIEW_INCLUDE_DIR}/pv/base/dstimer.h
    ${PXVIEW_INCLUDE_DIR}/pv/data/stack/decoderstack.h
    ${PXVIEW_INCLUDE_DIR}/pv/data/model/signalmodel.h
)
target_link_libraries(test_user_decoder_reload PRIVATE pxview-core Qt6::Gui)
# srd_init() in this test probes relative decoder directories. From ctest's
# default working directory (build/tests/qtest) none of them resolve, so no
# system decoders load and test_system_decoders_loaded() fails on "i2c".
# Run it from the repository root, where package/decoders and
# install.dir/share/libsigrokdecode/decoders both exist (verified 6/6 there).
set_tests_properties(test_user_decoder_reload PROPERTIES
    WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
if(WIN32)
    target_link_libraries(test_user_decoder_reload PRIVATE
        "-Wl,--whole-archive" libsigrok "-Wl,--no-whole-archive")
elseif(NOT APPLE)
    target_link_libraries(test_user_decoder_reload PRIVATE
        "-Wl,--whole-archive" libsigrok "-Wl,--no-whole-archive")
endif()

# ==== 中文路径保存/打开往返（1.6.6 现场问题）====
# ConvertPath() 是 UTF-8、ToUnicodePath() 曾用 QStringEncoder::System(GBK)，
# 而 minizip / GLib / libzip / xlog 在 Windows 上统一按 UTF-8 解释 char* 路径。
# 这里把两个转换、ZipMaker 存→ZipReader 取、xlog 建文件放到同一个中文目录里
# 跑一遍，锁住「能存不能开」不再复现。
pv_add_qtest(test_path_encoding
    core/test_path_encoding.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/utility/path.cpp
    ${PXVIEW_INCLUDE_DIR}/pv/base/ZipMaker.cpp
    ${common_SOURCES}
)
target_include_directories(test_path_encoding PRIVATE
    ${CMAKE_SOURCE_DIR}/common
)
target_link_libraries(test_path_encoding PRIVATE -lz)

# ==== 跨屏 DPI 选屏判据（1.6.6 现场问题）====
# 锁住 HMONITOR 精确匹配与 DPR 兜底，以及「无匹配时不得默认回退主屏」。
# 纯逻辑、跨平台可编，不链接 winnativewidget.cpp 的 Win32 实现。
pv_add_qtest(test_dpi_screen_match
    ui/test_dpi_screen_match.cpp
)
