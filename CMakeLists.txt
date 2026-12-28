cmake_minimum_required(VERSION 3.19)
project(AoMonitor LANGUAGES CXX)

find_package(Qt6 6.5 REQUIRED COMPONENTS Core Widgets SerialPort Charts Sql OpenGL OpenGLWidgets Network LinguistTools Test)

qt_standard_project_setup()

# 界面主题写在外面的 theme.qss 里便于调色，通过 theme.qrc 打进 :/theme.qss
set(CMAKE_AUTORCC ON)

qt_add_executable(AoMonitor
    WIN32 MACOSX_BUNDLE
    main.cpp
    mainwindow.cpp
    mainwindow.h
    mainwindow.ui
    theme.qrc
    waveformglwidget.cpp
    waveformglwidget.h
    modbusrtu.cpp
    modbusrtu.h
    tcpclient.cpp
    tcpclient.h
    gatewayclient.cpp
    gatewayclient.h
    mqttclient.cpp
    mqttclient.h
    multichannel.cpp
    multichannel.h
    udpreceiver.cpp
    udpreceiver.h
    seqproto.cpp
    seqproto.h
    seqreceiver.cpp
    seqreceiver.h
    sequencechecker.cpp
    sequencechecker.h
    spscqueue.h
    timealigner.cpp
    timealigner.h
    udppipeline.cpp
    udppipeline.h
    udpportpipeline.cpp
    udpportpipeline.h
    seriesbuffer.cpp
    seriesbuffer.h
)

qt_add_translations(
    TARGETS AoMonitor
    TS_FILES AoMonitor_zh_CN.ts
)

target_link_libraries(AoMonitor
    PRIVATE
        Qt::Core
        Qt::Widgets
        Qt::SerialPort
        Qt::Charts
        Qt::Sql
        Qt::OpenGL
        Qt::OpenGLWidgets
        Qt::Network
)

# uic 生成的 ui_mainwindow.h 在 build 目录，它 include 了项目内的自定义控件头，
# 必须把源码目录显式加进搜索路径，否则报 "waveformglwidget.h: No such file"
target_include_directories(AoMonitor PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})

# ---------- Windows：每次构建后把 Qt 运行库拷到 exe 旁 ----------
# 本机系统 PATH 里有 "C:\Program Files\010 Editor"，它自带 Qt 6.4.3 的 Qt6Core.dll，
# 且系统 PATH 恒排在用户 PATH 之前。exe 旁边没有 DLL 时 Windows 会先命中 6.4.3，
# 报 "无法定位程序输入点 _Z11qt_assert_xPKcS0_S0_i"（进程退出码 0xc0000139）。
# 部署到 exe 旁可彻底规避。
if(WIN32)
    get_target_property(_qmake_exe Qt6::qmake IMPORTED_LOCATION)
    get_filename_component(_qt_bin_dir "${_qmake_exe}" DIRECTORY)
    find_program(WINDEPLOYQT_EXECUTABLE windeployqt HINTS "${_qt_bin_dir}" NO_DEFAULT_PATH)
    # 部署后 app 目录里有 platforms\qwindows.dll，其搜索优先级最高；
    # ctest 的 offscreen 平台会因此找不到 qoffscreen.dll 而 fail-fast。
    # 记录完整插件目录，等 add_test 之后统一设置（顺序不能反）。
    get_filename_component(_qt_plugin_dir "${_qt_bin_dir}/../plugins" REALPATH)
endif()

# 每个可执行目标都要单独部署，不能只挂在 AoMonitor 上：
# build/、build-test/、build-cov/ 是三个互不相干的目录，各自需要一份 DLL。
# 只挂 AoMonitor 的话，在 build-cov 里 "只编测试目标"（--target aomonitor_tests）
# 就不会触发部署，测试进程退回 PATH 命中别人的 Qt → 0xc0000139。
function(aomonitor_deploy_qt target)
    if(WIN32 AND WINDEPLOYQT_EXECUTABLE)
        add_custom_command(TARGET ${target} POST_BUILD
            COMMAND "${WINDEPLOYQT_EXECUTABLE}"
                    --no-translations
                    --no-opengl-sw              # 用系统 OpenGL（本程序跑真实 GL 波形）
                    --no-system-d3d-compiler
                    "$<TARGET_FILE:${target}>"
            COMMENT "windeployqt: 部署 ${target} 的 Qt 运行库到 exe 旁（防止 PATH 上其他软件的 Qt 抢占）"
            VERBATIM)
    endif()
endfunction()

aomonitor_deploy_qt(AoMonitor)

# ---------- 单元测试（Qt Test） ----------
# FrameParser 是纯逻辑类，测试不创建窗口，无显示环境（CI）也能跑：
#   ctest 或 ./aomonitor_tests 直接执行
enable_testing()
qt_add_executable(aomonitor_tests
    tests/test_ao_monitor.cpp
    frameparser.cpp
    frameparser.h
)
target_link_libraries(aomonitor_tests PRIVATE Qt6::Core Qt6::Test)
target_include_directories(aomonitor_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
aomonitor_deploy_qt(aomonitor_tests)
add_test(NAME aomonitor_tests COMMAND aomonitor_tests)

# TCP 数据源测试：测试内起一个 QTcpServer 做真实环回（不 mock），
# 验证 连接/断开/收字节/断线重连 与 FrameParser 组合切帧
qt_add_executable(aomonitor_tcp_tests
    tests/test_tcpclient.cpp
    tcpclient.cpp
    tcpclient.h
    frameparser.cpp
    frameparser.h
)
target_link_libraries(aomonitor_tcp_tests PRIVATE Qt6::Core Qt6::Test Qt6::Network)
target_include_directories(aomonitor_tcp_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
aomonitor_deploy_qt(aomonitor_tcp_tests)
add_test(NAME aomonitor_tcp_tests COMMAND aomonitor_tcp_tests)

# Modbus RTU 解析器测试：CRC16 标准向量 / 组帧 / 03/04/06 响应 / 异常帧 /
# 半包重组 / 多帧粘连 / 前导噪声 / 坏 CRC / 静默超时失步恢复
qt_add_executable(aomonitor_modbus_tests
    tests/test_modbusrtu.cpp
    modbusrtu.cpp
    modbusrtu.h
)
target_link_libraries(aomonitor_modbus_tests PRIVATE Qt6::Core Qt6::Test)
target_include_directories(aomonitor_modbus_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
aomonitor_deploy_qt(aomonitor_modbus_tests)
add_test(NAME aomonitor_modbus_tests COMMAND aomonitor_modbus_tests)

# MQTT 上报测试：编解码单测 + FakeBroker（QTcpServer 真实环回）测
# 连接/PUBACK/重传 DUP/离线缓存补发/遗嘱字段/拔线重连
qt_add_executable(aomonitor_mqtt_tests
    tests/test_mqttclient.cpp
    mqttclient.cpp
    mqttclient.h
)
target_link_libraries(aomonitor_mqtt_tests PRIVATE Qt6::Core Qt6::Test Qt6::Network)
target_include_directories(aomonitor_mqtt_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
aomonitor_deploy_qt(aomonitor_mqtt_tests)
add_test(NAME aomonitor_mqtt_tests COMMAND aomonitor_mqtt_tests)

# 多通道 UDP 采集测试：UdpReceiver 文本切帧/半包/连包/坏报文 +
# MultiChannelProcessor 范围校验/死区/滑动均值/峰谷/差分/lux 换算
qt_add_executable(aomonitor_multichannel_tests
    tests/test_multichannel.cpp
    multichannel.cpp
    multichannel.h
    udpreceiver.cpp
    udpreceiver.h
)
target_link_libraries(aomonitor_multichannel_tests PRIVATE Qt6::Core Qt6::Test Qt6::Network)
target_include_directories(aomonitor_multichannel_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
aomonitor_deploy_qt(aomonitor_multichannel_tests)
add_test(NAME aomonitor_multichannel_tests COMMAND aomonitor_multichannel_tests)

# SEQ 二进制管线纯逻辑测试：编解码/切帧重同步/序号校验/时基对齐/SPSC。
qt_add_executable(aomonitor_seqpipeline_tests
    tests/test_seqpipeline.cpp
    seqproto.cpp
    seqproto.h
    seqreceiver.cpp
    seqreceiver.h
    sequencechecker.cpp
    sequencechecker.h
    timealigner.cpp
    timealigner.h
    spscqueue.h
)
target_link_libraries(aomonitor_seqpipeline_tests PRIVATE Qt6::Core Qt6::Test Qt6::Network)
target_include_directories(aomonitor_seqpipeline_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
aomonitor_deploy_qt(aomonitor_seqpipeline_tests)
add_test(NAME aomonitor_seqpipeline_tests COMMAND aomonitor_seqpipeline_tests)

# 采样缓冲 + 降采样测试：环形回绕顺序/丢弃计数/时间窗裁剪/桶内极值保尖峰/
# 抽样上限与 x 单调性/入队 O(1)。渲染脱离主线程的前提就是这个类足够"笨"。
qt_add_executable(aomonitor_seriesbuffer_tests
    tests/test_seriesbuffer.cpp
    seriesbuffer.cpp
    seriesbuffer.h
)
target_link_libraries(aomonitor_seriesbuffer_tests PRIVATE Qt6::Core Qt6::Test)
target_include_directories(aomonitor_seriesbuffer_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
aomonitor_deploy_qt(aomonitor_seriesbuffer_tests)
add_test(NAME aomonitor_seriesbuffer_tests COMMAND aomonitor_seriesbuffer_tests)

# 多端口 UDP 采集测试：真实 UDP 环回。验证 N 个端口各自绑定/分流到正确槽位、
# 每端口序号流互不干扰、端口被占用时只报错不影响其余端口、stop 后端口可重新绑定。
qt_add_executable(aomonitor_udpports_tests
    tests/test_udpportpipeline.cpp
    udpportpipeline.cpp
    udpportpipeline.h
    seqproto.cpp
    seqproto.h
    seqreceiver.cpp
    seqreceiver.h
    sequencechecker.cpp
    sequencechecker.h
    spscqueue.h
    multichannel.cpp
    multichannel.h
)
target_link_libraries(aomonitor_udpports_tests PRIVATE Qt6::Core Qt6::Test Qt6::Network)
target_include_directories(aomonitor_udpports_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
aomonitor_deploy_qt(aomonitor_udpports_tests)
add_test(NAME aomonitor_udpports_tests COMMAND aomonitor_udpports_tests)

# Linux epoll 网关客户端测试：假 HTTP 服务用 QTcpServer 真实环回，
# 验证 SSE 增量行解析、alert 标志、/api/status 缓存轮询与主动断连不重连。
qt_add_executable(aomonitor_gatewayclient_tests
    tests/test_gatewayclient.cpp
    gatewayclient.cpp
    gatewayclient.h
)
target_link_libraries(aomonitor_gatewayclient_tests PRIVATE Qt6::Core Qt6::Test Qt6::Network)
target_include_directories(aomonitor_gatewayclient_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
aomonitor_deploy_qt(aomonitor_gatewayclient_tests)
add_test(NAME aomonitor_gatewayclient_tests COMMAND aomonitor_gatewayclient_tests)

# 所有测试都用 offscreen 平台跑（无需显示器）。注意 windeployqt 部署后，
# app 目录的 platforms\ 搜索优先级最高，里面只有 qwindows.dll，
# 不补 QT_PLUGIN_PATH 就会找不到 qoffscreen.dll 直接 fail-fast。
if(WIN32 AND _qt_plugin_dir)
    set_tests_properties(aomonitor_tests aomonitor_tcp_tests aomonitor_modbus_tests aomonitor_mqtt_tests aomonitor_multichannel_tests aomonitor_seqpipeline_tests aomonitor_seriesbuffer_tests aomonitor_udpports_tests aomonitor_gatewayclient_tests PROPERTIES
        ENVIRONMENT "QT_QPA_PLATFORM=offscreen;QT_PLUGIN_PATH=${_qt_plugin_dir}")
endif()

# ---------- 覆盖率（gcov/gcovr） ----------
# -DENABLE_COVERAGE=ON 时只给测试目标插桩（--coverage 编译+链接都要加），
# 主程序 AoMonitor 保持干净。跑完测试后在 build 目录会生成 .gcda，
# 再用 gcovr 出 HTML（手顺见 QTest执行手顺.md 第 7 节）。
option(ENABLE_COVERAGE "Enable gcov coverage instrumentation for tests" OFF)
if(ENABLE_COVERAGE)
    target_compile_options(aomonitor_tests PRIVATE --coverage -fno-inline -fno-inline-small-functions)
    target_link_options(aomonitor_tests PRIVATE --coverage)
endif()

install(TARGETS AoMonitor
    BUNDLE  DESTINATION .
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
)

qt_generate_deploy_app_script(
    TARGET AoMonitor
    OUTPUT_SCRIPT deploy_script
    NO_UNSUPPORTED_PLATFORM_ERROR
)
install(SCRIPT ${deploy_script})
