#include "mainwindow.h"
#include "ui_mainwindow.h"
#include "waveformglwidget.h"
#include "tcpclient.h"
#include "mqttclient.h"
#include "multichannel.h"
#include "udpreceiver.h"

#include <QSerialPortInfo>
#include <QSqlDatabase>
#include <QSqlQuery>
#include <QSqlError>
#include <QDateTime>
#include <QCoreApplication>
#include <QFileDialog>
#include <QMessageBox>
#include <QFile>
#include <QTextStream>
#include <QTimer>
#include <QtMath>
#include <QWindow>
#include <QFont>
#include <QMargins>
#include <QPen>
#include <QStyle>
#include <QGroupBox>
#include <QLineEdit>
#include <QSpinBox>
#include <QDoubleSpinBox>
#include <QComboBox>

// Modbus 卡片里的链路下拉：0=串口 RTU  1=TCP·RTU  2=TCP·MBAP
static inline bool mbLinkIsTcp(const QComboBox *c)
{
    return c && c->currentIndex() >= 1;
}

#include <QPushButton>
#include <QLabel>
#include <QTableWidget>
#include <QGraphicsView>
#include <QGraphicsScene>
#include <QTableWidgetItem>
#include <QHeaderView>
#include <QAbstractItemView>
#include <QChartView>
#include <QChart>
#include <QBoxLayout>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonArray>

#include <cstdio>

MainWindow::MainWindow(QWidget *parent)
    : QMainWindow(parent)
    , ui(new Ui::MainWindow)
    , m_serial(new QSerialPort(this))   // 挂到对象树，窗口析构时自动删除
    , m_tcp(new TcpClient(this))        // TCP 数据源：与串口同级，喂同一个 FrameParser
    , m_parser(new ModbusRtuParser(this)) // Modbus RTU 切帧：CRC+长度推断，与 UI 解耦可单测
    , m_tcpFramer(new ModbusTcpFramer(this))
    , m_retry(new ModbusRetryController(this))
    , m_pipe(new UdpPipeline(this))     // UDP 并发管线：RX 线程 + SPSC + 线程池
    , m_portPipe(new UdpPortPipeline(this)) // UDP 多端口管线：每端口一个 socket/队列/worker
    , m_udp(new UdpReceiver(this))      // 旧单线程接收器（保留兼容）
    , m_mc(new MultiChannelProcessor(this)) // 旧 8 通道加工（保留兼容）
    , m_gw(new GatewayClient(this))     // Linux epoll 网关：REST 状态 + SSE 实时流
{
    ui->setupUi(this);

    // 每切出一帧有效数据 → 显示、按需入库、喂两个波形
    connect(m_parser, &ModbusRtuParser::frameParsed,
            this, &MainWindow::onFrameParsed);
    connect(m_parser, &ModbusRtuParser::frameDecoded,
            this, &MainWindow::onModbusDecoded);
    connect(m_parser, &ModbusRtuParser::badFrame, this, [this](const QByteArray &, const QString &why) {
        ++m_pollErrors;
        updateModbusLabel();
        ui->statusbar->showMessage(QStringLiteral("Modbus 坏帧：%1").arg(why), 2500);
    });

    // UDP 并发管线：worker 加工结果 → 主线程时基对齐/入库/显示
    connect(m_pipe, &UdpPipeline::channelResult, this, &MainWindow::onPipelineResult);
    connect(m_pipe, &UdpPipeline::pipelineError, this, &MainWindow::onPipelineError);
    connect(m_pipe, &UdpPipeline::started, this, &MainWindow::onPipelineStarted);
    connect(m_pipe, &UdpPipeline::stopped, this, &MainWindow::onPipelineStopped);

    // UDP 多端口管线：每端口一路，结果直接进该端口的缓冲/曲线
    connect(m_portPipe, &UdpPortPipeline::portResult, this, &MainWindow::onPortResult);
    connect(m_portPipe, &UdpPortPipeline::pipelineError, this, &MainWindow::onPipelineError);
    connect(m_portPipe, &UdpPortPipeline::started, this, &MainWindow::onPortStarted);
    connect(m_portPipe, &UdpPortPipeline::stopped, this, &MainWindow::onPortStopped);

    // 波特率下拉框：常用值，默认 9600（与 STM32 端 Serial.c 一致）
    const QList<qint32> bauds = {
        QSerialPort::Baud1200,  QSerialPort::Baud2400,  QSerialPort::Baud4800,
        QSerialPort::Baud9600,  QSerialPort::Baud19200, QSerialPort::Baud38400,
        QSerialPort::Baud57600, QSerialPort::Baud115200
    };
    for (qint32 b : bauds)
        ui->botelvBox->addItem(QString::number(b), b);
    ui->botelvBox->setCurrentText(QStringLiteral("9600"));

    refreshPorts();     // 启动时先扫一遍串口
    initDatabase();     // 打开 SQLite + 建表（仅启动时一次）
    setConnectionUi(false, QStringLiteral("串口未连接"));

    // ---- 波形图 ----
    // 背景交给卡片，图表本身透明；配色按深色主题调，避免白底刺眼
    m_series = new QLineSeries(this);
    m_series->setPen(QPen(QColor(0x38, 0xbd, 0xf8), 2));

    m_chart = new QChart();
    m_chart->addSeries(m_series);
    m_chart->legend()->hide();
    m_chart->setBackgroundVisible(false);
    m_chart->setPlotAreaBackgroundVisible(false);
    m_chart->setAnimationOptions(QChart::NoAnimation);    // 实时波形不要动画，省 CPU
    m_chart->setMargins(QMargins(0, 6, 0, 0));

    m_axisX = new QValueAxis(this);
    m_axisX->setRange(0, 300);                      // 横轴：最近 300 个点
    m_axisX->setLabelsVisible(false);               // 滚动窗口没有固定时间轴，标数字只会晃眼
    m_axisX->setGridLineVisible(false);
    m_axisX->setLinePenColor(QColor(0x26, 0x35, 0x4f));

    m_axisY = new QValueAxis(this);
    m_axisY->setRange(0, 4095);                     // 纵轴：12 位 ADC 满量程
    m_axisY->setTickCount(5);
    m_axisY->setLabelFormat(QStringLiteral("%d"));
    m_axisY->setGridLineColor(QColor(0x1b, 0x27, 0x40));
    m_axisY->setLinePenColor(QColor(0x26, 0x35, 0x4f));
    m_axisY->setLabelsColor(QColor(0x7f, 0x92, 0xb4));
    m_axisY->setLabelsFont(QFont(QStringLiteral("Consolas"), 8));

    m_chart->addAxis(m_axisX, Qt::AlignBottom);
    m_chart->addAxis(m_axisY, Qt::AlignLeft);
    m_series->attachAxis(m_axisX);
    m_series->attachAxis(m_axisY);

    ui->chartArea->setChart(m_chart);
    ui->chartArea->setRenderHint(QPainter::Antialiasing);
    ui->chartArea->setFrameShape(QFrame::NoFrame);
    ui->chartArea->setStyleSheet(QStringLiteral("background: transparent; border: none;"));
    ui->chartArea->setOptimizationFlags(QGraphicsView::DontSavePainterState
                                        | QGraphicsView::DontAdjustForAntialiasing);

    // ---- OpenGL 波形：与 QtCharts 并排，喂同一份数据 ----
    m_glWidget = ui->glArea;
    m_glWidget->setWindowSize(300);          // 窗口点数与图表一致，才有可比性
    ui->chartSplitLayout->setStretch(0, 1);  // 图表与 GL 各占一半；不设 stretch 时
    ui->chartSplitLayout->setStretch(1, 1);  // GL 控件的 sizeHint 为 0，宽度会被压成 0
    ui->chartCardLayout->setStretch(1, 1);   // 卡片里第 1 项是波形本体：多余高度全给它，
    ui->glCardLayout->setStretch(1, 1);      // 否则会被上下两行文字分走，波形区留白

    connect(m_glWidget, &WaveformGLWidget::glReady, this, [this](const QString &info){
        ui->statusbar->showMessage(info, 8000);   // 启动时打印 GL 版本/渲染器，出问题好排查
        fprintf(stderr, "[gl] %s\n", info.toUtf8().constData());
        fflush(stderr);
    });
    connect(m_glWidget, &WaveformGLWidget::statsUpdated, this, [this](double fps, double ms){
        m_glFps = fps;
        m_glMs  = ms;
        updatePerfLabel();
    });

    // QtCharts 内部 paint 无法直接计时，改为数 viewport 的 Paint 事件算真实刷新率
    m_chartViewport = ui->chartArea->viewport();
    m_chartViewport->installEventFilter(this);
    m_chartTimer.start();
    updatePerfLabel();

    // 串口每来一批字节就触发 onReadyRead（相当于 STM32 的接收中断）
    connect(m_serial, &QSerialPort::readyRead, this, &MainWindow::onReadyRead);

    // ---- TCP 数据源 ----
    // RTU over TCP：字节直接喂 RTU 解析器；Modbus TCP：先经 MBAP 分帧器剥 7B 头再喂。
    // 两条路最终都进同一个 ModbusRtuParser，帧体解析完全复用。
    connect(m_tcp, &TcpClient::bytesReceived, this, [this](const QByteArray &bytes) {
        if (m_mbapMode)
            m_tcpFramer->feed(bytes);
        else
            m_parser->feed(bytes);
    });
    // MBAP 的 PDU 无 CRC：转成带 CRC 的 RTU 帧再喂老解析器（帧体解析一行不改）
    connect(m_tcpFramer, &ModbusTcpFramer::aduReady, this,
            [this](const QByteArray &adu, quint16 txId, quint8) {
                // 事务 ID 不符 = 上一轮超时后迟到的响应，丢弃，别误判成本轮成功
                if (txId != m_mbapExpectTx) {
                    ui->statusbar->showMessage(
                        QStringLiteral("丢弃过期 Modbus TCP 响应：事务 ID %1（期望 %2）")
                            .arg(txId).arg(m_mbapExpectTx), 2000);
                    return;
                }
                const QByteArray rtu = ModbusTcpFramer::mbapToRtu(adu);
                if (!rtu.isEmpty())
                    m_parser->feed(rtu);
            });
    connect(m_tcpFramer, &ModbusTcpFramer::badAdu, this,
            [this](const QByteArray &, const QString &why) {
                ++m_pollErrors;
                updateModbusLabel();
                ui->statusbar->showMessage(QStringLiteral("Modbus TCP 坏 ADU：%1").arg(why), 2500);
            });
    connect(m_tcp, &TcpClient::connected, this, [this](const QString &peer) {
        m_parser->reset();                              // 不带上一轮残留
        m_tcpFramer->reset();
        m_parser->setBaudRate(0);                       // TCP 无波特率，用固定 10ms 静默窗口
        setConnectionUi(true, QStringLiteral("TCP %1").arg(peer));
        ui->statusbar->showMessage(QStringLiteral("已连接 %1，等待 $DATA 帧…").arg(peer), 5000);
        updateModbusLinkUi();
        updateModbusLabel();
        // Modbus 源：刚才是"点了轮询但链路没连"，现在连上了就别让用户再点一次
        if (m_sourceIndex == 3 && m_mbPollAfterConnect) {
            m_mbPollAfterConnect = false;
            startModbusPoll();
        }
    });
    connect(m_tcp, &TcpClient::disconnected, this, [this]() {
        setConnectionUi(false, QStringLiteral("TCP 未连接"));
        ui->statusbar->showMessage(QStringLiteral("TCP 已断开"), 3000);
        m_mbPollAfterConnect = false;
        if (m_pollTimer && m_pollTimer->isActive()) {    // 链路断了，轮询空转发没有意义
            m_pollTimer->stop();
            m_retry->abort();
            if (m_modbusButton)
                m_modbusButton->setText(QStringLiteral("开始轮询"));
        }
        updateModbusLinkUi();
        updateModbusLabel();
    });
    connect(m_tcp, &TcpClient::errorOccurred, this, [this](const QString &why) {
        setConnectionUi(false, QStringLiteral("TCP 未连接"));
        ui->statusbar->showMessage(QStringLiteral("TCP 错误：%1").arg(why), 8000);
        m_mbPollAfterConnect = false;
        updateModbusLinkUi();
        updateModbusLabel();
    });

    // 数据源切换：5 项（串口 / TCP / MQTT / Modbus / UDP多通道）联动控件组与显示区
    initSourceExtras();                                 // 设备卡补充：Modbus 链路选择 + MQTT/UDP 提示
    connect(ui->sourceBox, &QComboBox::currentIndexChanged,
            this, &MainWindow::setSourceUi);
    setSourceUi(0);                                     // 启动时按默认项摆好控件

    // 滤波下拉：只改显示路径（Decimate::window 内部先滤波再降采样），入库数据不动。
    // 默认 index=0 与 m_filter 的默认值（None）一致，构造期不必回填。
    connect(ui->filterBox, &QComboBox::currentIndexChanged,
            this, &MainWindow::applyFilterSetting);

    // IoT 上报：MQTT 网关卡片（代码构建，插在设备卡片与波形卡片之间）
    initMqttCard();

    // Modbus RTU 主站卡片（代码构建，插在 MQTT 卡片与波形卡片之间）
    initModbusCard();

    // UDP 多通道采集卡片（代码构建，插在波形卡片之前）
    initMultiChannelCard();

    // UDP 多端口采集卡片（每端口 1 通道，只画波形不显示统计表）
    initMultiPortCard();

    // TCP 采集网关卡片（Linux epoll 服务，按 device_id 分线）
    initGatewayCard();
    connect(m_gw, &GatewayClient::sample, this, &MainWindow::onGatewaySample);
    connect(m_gw, &GatewayClient::statusUpdated, this, &MainWindow::onGatewayStatus);
    connect(m_gw, &GatewayClient::disconnected, this, &MainWindow::onGatewayDisconnected);
    connect(m_gw, &GatewayClient::errorOccurred, this, &MainWindow::onGatewayError);
    const QString gwUrl = qEnvironmentVariable("AO_GW_URL");
    if (!gwUrl.isEmpty()) {
        const QStringList parts = gwUrl.split(':');
        if (parts.size() == 2) {
            m_gwHost->setText(parts.at(0));
            m_gwPort->setValue(parts.at(1).toInt());
        }
        ui->sourceBox->setCurrentIndex(6);
        on_gwButton_clicked();
    }

    // 三张卡片都是构造期后建的，上面 setSourceUi(0) 执行时它们还不存在，
    // 这里卡片齐了再按当前数据源摆一次显示区（默认只留单通道波形）
    applySourceDisplay(m_sourceIndex);

    // ---- 渲染节拍器：图表不再跟着数据走，而是固定频率统一重绘 ----
    // 采样只写 SeriesBuffer（O(1) 无分配），这里每 33ms 取一次快照批量 replace()。
    // 好处：采样率 20kHz 和 20Hz 对主线程的压力几乎一样，QtCharts 永远只画 ~绘图区宽度 个点。
    int drawFps = qEnvironmentVariableIntValue("AO_DRAW_FPS");
    if (drawFps < 1 || drawFps > 120)
        drawFps = 30;
    m_drawTimer = new QTimer(this);
    m_drawTimer->setTimerType(Qt::PreciseTimer);
    m_drawTimer->setInterval(qMax(1, 1000 / drawFps));
    connect(m_drawTimer, &QTimer::timeout, this, &MainWindow::redrawCharts);
    m_drawTimer->start();
    m_rateTimer.start();

    // 脚本化/截图用：AO_FILTER=ma:10 | ma:50 | median:10 | median:50，
    // 走下拉框的既有信号链路，保证环境变量与界面状态永远一致
    const QString filterSpec = qEnvironmentVariable("AO_FILTER").trimmed().toLower();
    if (!filterSpec.isEmpty()) {
        static const char *kSpecs[] = { "", "ma:10", "ma:50", "median:10", "median:50" };
        for (int i = 1; i < int(sizeof(kSpecs) / sizeof(kSpecs[0])); ++i) {
            if (filterSpec == QLatin1String(kSpecs[i])) {
                ui->filterBox->setCurrentIndex(i);
                break;
            }
        }
    }

    // 多通道/多端口入库攒批：500ms 一次事务提交，不再每帧 prepare/exec
    m_dbTimer = new QTimer(this);
    m_dbTimer->setInterval(500);
    connect(m_dbTimer, &QTimer::timeout, this, [this]() {
        flushMultiDb();
        flushPortDb();
    });
    m_dbTimer->start();

    // 无人值守：AO_UDP_PORT=9001 启动即自动绑定 UDP 多通道采集
    const int autoUdpPort = qEnvironmentVariableIntValue("AO_UDP_PORT");
    if (autoUdpPort > 0) {
        m_mcPort->setValue(autoUdpPort);
        ui->sourceBox->setCurrentIndex(4);              // 切到 UDP 数据源，显示多通道卡片
        QTimer::singleShot(600, this, [this]() {
            if (!m_pipe->isRunning())
                on_udpButton_clicked();
        });
    }

    // 无人值守：AO_UDP_PORTS=9001[:10] 启动即绑多端口采集（默认 9001 起 10 个端口）
    const QString autoPorts = qEnvironmentVariable("AO_UDP_PORTS").trimmed();
    if (!autoPorts.isEmpty()) {
        const int colon = autoPorts.indexOf(QLatin1Char(':'));
        const int base = (colon > 0 ? autoPorts.left(colon) : autoPorts).toInt();
        const int cnt  = colon > 0 ? autoPorts.mid(colon + 1).toInt() : 10;
        if (base > 0) {
            m_mpBasePort->setValue(base);
            m_mpCount->setValue(qBound(1, cnt, UdpPortPipeline::kMaxPorts));
            ui->sourceBox->setCurrentIndex(5);          // 切到「UDP多端口」数据源
            QTimer::singleShot(600, this, [this]() {
                if (!m_portPipe->isRunning())
                    on_mpButton_clicked();
            });
        }
    }

    // 自测模式（无人值守验证）：AO_AUTO_TCP=host:port 启动后自动连 TCP 数据源，
    // 用于与 AOSimulator 做端到端联调（AO_SELFTEST 仍可叠加）
    const QString autoTcp = qEnvironmentVariable("AO_AUTO_TCP");
    if (!autoTcp.isEmpty()) {
        const int colon = autoTcp.lastIndexOf(QLatin1Char(':'));
        const QString host = colon > 0 ? autoTcp.left(colon) : autoTcp;
        const quint16 port = colon > 0 ? autoTcp.mid(colon + 1).toUShort() : 9000;
        QTimer::singleShot(600, this, [this, host, port]() {
            ui->sourceBox->setCurrentIndex(1);          // 触发 setSourceUi
            m_tcp->connectTo(host, port);
        });
    }

    // 自测模式（无人值守验证）：AO_SELFTEST=<秒数>，自动开压测、每秒打一次帧率、到点退出
    const int selfTestSec = qEnvironmentVariableIntValue("AO_SELFTEST");
    if (selfTestSec > 0) {
        const int lv = qEnvironmentVariableIntValue("AO_STRESS_LEVEL");   // 1 低 / 2 中 / 3 高
        const int clicks = (lv >= 1 && lv <= 3) ? lv : 1;
        QTimer::singleShot(500, this, [this, clicks]() {
            for (int i = 0; i < clicks; ++i)
                on_stressButton_clicked();
        });

        auto *report = new QTimer(this);
        report->setInterval(1000);
        connect(report, &QTimer::timeout, this, [this]() {
            fprintf(stderr,
                    "[selftest] 采样=%.0f/s  绘制=%d 点/%.1f fps/%.2f ms  "
                    "QtCharts视图=%.1f fps  OpenGL=%.1f fps/%.3f ms\n",
                    m_sampleRate, m_drawnPoints, m_drawFps, m_redrawMs, m_viewFps,
                    m_glFps, m_glMs);
            fflush(stderr);
        });
        report->start();

        QTimer::singleShot(selfTestSec * 1000, qApp, &QCoreApplication::quit);

        // 可选：退出前抓图验证渲染（AO_SCREENSHOT=<路径>）
        const QString shot = qEnvironmentVariable("AO_SCREENSHOT");
        if (!shot.isEmpty()) {
            QTimer::singleShot(selfTestSec * 1000 - 300, this, [this, shot]() {
                grab().save(shot);
                m_glWidget->grabFramebuffer().save(shot + ".gl.png");
                fprintf(stderr, "[selftest] 截图已保存：%s\n", shot.toUtf8().constData());
                fflush(stderr);
            });
        }
    }
}

MainWindow::~MainWindow()
{
    // 先停两条 UDP 管线再拆界面：它们 stop() 时会 emit stopped()，而 stopped 接的
    // 是 MainWindow 的成员槽。如果等到子对象析构阶段再停，MainWindow 的析构已经跑过，
    // 那个槽会命中 Qt 的 "Called object is not of the correct type" 断言（已在退出时踩到）。
    if (m_pipe && m_pipe->isRunning())
        m_pipe->stop();
    if (m_portPipe && m_portPipe->isRunning())
        m_portPipe->stop();
    if (m_gw)
        m_gw->disconnectFromHost();

    flushMultiDb();     // 退出前把没落盘的数据补交，别丢最后半秒
    flushPortDb();      // 必须在 delete ui 之前：入库失败要往状态栏写提示
    delete ui;          // m_serial 有父对象，不用手动 delete
}

// ---------- 数据库 ----------

void MainWindow::initDatabase()
{
    // SQLite：单文件、零部署。文件放 exe 同目录，避免"运行目录"不一致找不到文件
    QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"));
    db.setDatabaseName(QCoreApplication::applicationDirPath() + QStringLiteral("/ao_data.db"));
    if (!db.open()) {
        ui->statusbar->showMessage(QStringLiteral("数据库打开失败：%1").arg(db.lastError().text()));
        return;
    }
    QSqlQuery query(db);
    if (!query.exec(QStringLiteral(
            "CREATE TABLE IF NOT EXISTS light_log ("
            "id      INTEGER PRIMARY KEY AUTOINCREMENT,"
            "ts      TEXT    NOT NULL,"      // 采集时间
            "value   INTEGER NOT NULL)")))   // AO 光照值
        ui->statusbar->showMessage(QStringLiteral("建表失败：%1").arg(query.lastError().text()));

    // 多通道 UDP 采集表：每通道一条，带加工后的统计字段
    if (!query.exec(QStringLiteral(
            "CREATE TABLE IF NOT EXISTS multich_log ("
            "id      INTEGER PRIMARY KEY AUTOINCREMENT,"
            "ts      TEXT    NOT NULL,"
            "ch      INTEGER NOT NULL,"      // 通道号 0~7
            "value   INTEGER NOT NULL,"      // 原始 AO
            "mean    REAL,"
            "peak    INTEGER,"
            "minv    INTEGER,"
            "diff    INTEGER,"
            "lux     REAL)")))
        ui->statusbar->showMessage(QStringLiteral("多通道建表失败：%1").arg(query.lastError().text()));

    // UDP 多端口采集表：每端口一条（port 是端口号，不是 0~7 的通道号），
    // 单独一张表，避免和 8 通道 multich_log 混在一起分不清来源
    if (!query.exec(QStringLiteral(
            "CREATE TABLE IF NOT EXISTS port_log ("
            "id      INTEGER PRIMARY KEY AUTOINCREMENT,"
            "ts      TEXT    NOT NULL,"
            "port    INTEGER NOT NULL,"      // UDP 端口号 9001~9010
            "value   INTEGER NOT NULL,"
            "mean    REAL,"
            "peak    INTEGER,"
            "minv    INTEGER,"
            "diff    INTEGER,"
            "lux     REAL)")))
        ui->statusbar->showMessage(QStringLiteral("多端口建表失败：%1").arg(query.lastError().text()));
}

void MainWindow::insertRecord(qint64 value)
{
    QSqlDatabase db = QSqlDatabase::database();          // 取默认连接
    if (!db.isOpen()) return;

    QSqlQuery insert(db);
    insert.prepare(QStringLiteral(
        "INSERT INTO light_log (ts, value) VALUES (:ts, :value)"));
    insert.bindValue(":ts", QDateTime::currentDateTime().toString(Qt::ISODateWithMs));
    insert.bindValue(":value", value);
    if (!insert.exec())
        ui->statusbar->showMessage(QStringLiteral("入库失败：%1").arg(insert.lastError().text()));
}

void MainWindow::on_exportButton_clicked()
{
    const QString path = QFileDialog::getSaveFileName(
        this, QStringLiteral("导出数据"),
        QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd_hhmmss")) + QStringLiteral(".csv"),
        QStringLiteral("CSV 文件 (*.csv)"));
    if (path.isEmpty()) return;                          // 用户点了取消

    QSqlDatabase db = QSqlDatabase::database();
    if (!db.isOpen()) {
        ui->statusbar->showMessage(QStringLiteral("数据库未打开"), 3000);
        return;
    }

    QSqlQuery query(db);
    if (!query.exec(QStringLiteral("SELECT ts, value FROM light_log ORDER BY id"))) {
        ui->statusbar->showMessage(QStringLiteral("查询失败：%1").arg(query.lastError().text()), 5000);
        return;
    }

    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Text)) {
        ui->statusbar->showMessage(QStringLiteral("无法创建文件：%1").arg(file.errorString()), 5000);
        return;
    }
    QTextStream out(&file);
    out.setEncoding(QStringConverter::Utf8);
    out.setGenerateByteOrderMark(true);                  // 带 BOM，Excel 打开中文不乱码
    out << QStringLiteral("时间,光照值\n");
    qint64 rows = 0;
    while (query.next())
        out << query.value(0).toString() << ','
            << query.value(1).toString() << '\n', ++rows;
    file.close();

    ui->statusbar->showMessage(QStringLiteral("已导出 %1 条记录 → %2").arg(rows).arg(path), 5000);
}

void MainWindow::on_clearButton_clicked()
{
    const auto answer = QMessageBox::question(
        this, QStringLiteral("清空数据"),
        QStringLiteral("确定删除 light_log 表中的全部记录吗？此操作不可恢复。"),
        QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
    if (answer != QMessageBox::Yes) return;

    QSqlQuery query(QSqlDatabase::database());
    if (!query.exec(QStringLiteral("DELETE FROM light_log"))) {
        ui->statusbar->showMessage(QStringLiteral("清空失败：%1").arg(query.lastError().text()), 5000);
        return;
    }
    ui->statusbar->showMessage(QStringLiteral("已清空全部记录"), 3000);
}

// ---------- 串口枚举 ----------

void MainWindow::refreshPorts(const QString &preferPort)
{
    ui->chuankouBox->clear();

    const QList<QSerialPortInfo> ports = QSerialPortInfo::availablePorts();
    if (ports.isEmpty()) {
        // 没插设备时给个可见的占位项，用户不会以为程序坏了
        ui->chuankouBox->addItem(QStringLiteral("未检测到串口"));
        ui->chuankouBox->setEnabled(false);
        return;
    }

    ui->chuankouBox->setEnabled(true);
    for (const QSerialPortInfo &info : ports) {
        QString label = info.portName();                 // Windows: "COM4"，Linux: "ttyUSB0"
        if (!info.description().isEmpty())
            label += QStringLiteral("  —  ") + info.description();  // 如 "USB-SERIAL CH340"
        ui->chuankouBox->addItem(label, info.portName()); // 显示带描述的全文，userData 存干净的端口名
    }

    // 重建后尽量还原原选择：端口还在就选回来（刷新不该丢掉用户的选择）
    if (!preferPort.isEmpty()) {
        const int idx = ui->chuankouBox->findData(preferPort);
        if (idx >= 0)
            ui->chuankouBox->setCurrentIndex(idx);
    }
}

void MainWindow::on_refreshButton_clicked()
{
    refreshPorts();
}

// ---------- 打开 / 关闭串口 ----------

void MainWindow::on_openButton_clicked()
{
    if (m_serial->isOpen()) {                    // 已开着 → 这次点击是"关闭"
        m_serial->close();
        m_parser->reset();
        setConnectionUi(false, QStringLiteral("串口未连接"));
        ui->statusbar->showMessage(QStringLiteral("串口已关闭"), 3000);
        return;
    }

    // 串口列表是"上次刷新"的快照。换 USB 口后 Windows 会重新分配端口号（COM7 → COM3 这种），
    // 对着已经不存在的旧端口 open() 只会拿到"拒绝访问"，看起来像驱动/权限问题。
    // 所以打开前按系统实时状态重建列表：端口还在就保留，变了就自动切到唯一的 USB 转串口。
    const QString want = ui->chuankouBox->currentData().toString();
    refreshPorts(want);
    QString portName = ui->chuankouBox->currentData().toString();

    // 未检测到串口时 currentData 是无效的，取出来是空串
    if (portName.isEmpty()) {
        ui->statusbar->showMessage(
            QStringLiteral("未检测到串口：确认 USB-TTL 插好（设备管理器里无黄色感叹号），再点【刷新】"), 8000);
        return;
    }

    if (!want.isEmpty() && portName != want) {
        // 旧端口消失了：只有"新列表里恰好一个 USB 转串口"才自动切，多个让用户自己选，免得开错口
        int usbCount = 0;
        QString usbPort;
        for (int i = 0; i < ui->chuankouBox->count(); ++i) {
            const QString label = ui->chuankouBox->itemText(i);
            if (label.contains(QStringLiteral("USB"), Qt::CaseInsensitive)
                || label.contains(QStringLiteral("CH340"), Qt::CaseInsensitive)
                || label.contains(QStringLiteral("CP210"), Qt::CaseInsensitive)
                || label.contains(QStringLiteral("FTDI"), Qt::CaseInsensitive)) {
                ++usbCount;
                usbPort = ui->chuankouBox->itemData(i).toString();
            }
        }
        if (usbCount == 1 && !usbPort.isEmpty()) {
            ui->chuankouBox->setCurrentIndex(ui->chuankouBox->findData(usbPort));
            portName = usbPort;
            ui->statusbar->showMessage(
                QStringLiteral("端口随 USB 口变了：%1 → %2，已自动切换").arg(want, portName), 6000);
        } else {
            ui->statusbar->showMessage(
                QStringLiteral("端口 %1 已不存在（换 USB 口会重新分配），请在设备卡重新选择")
                    .arg(want), 8000);
            return;
        }
    }

    m_serial->setPortName(portName);
    m_serial->setBaudRate(ui->botelvBox->currentData().toInt());
    m_serial->setDataBits(QSerialPort::Data8);          // 8
    m_serial->setParity(QSerialPort::NoParity);         // N
    m_serial->setStopBits(QSerialPort::OneStop);        // 1
    m_serial->setFlowControl(QSerialPort::NoFlowControl);

    m_parser->reset();                                  // 不带上一轮的残留数据
    m_parser->setBaudRate(ui->botelvBox->currentData().toInt());  // 3.5字符静默按实际波特率算
    if (!m_serial->open(QIODevice::ReadWrite)) {
        // 按错误类型给排查提示，和 Windows 上"拒绝访问"的经验对上
        QString why;
        if (m_serial->error() == QSerialPort::PermissionError)
            why = QStringLiteral("端口被另一个程序独占");
        else if (m_serial->error() == QSerialPort::DeviceNotFoundError)
            why = QStringLiteral("设备不存在（可能已被拔出，或换了 USB 口后端口号变了）");
        else
            why = m_serial->errorString();
        setConnectionUi(false, QStringLiteral("打开失败"));
        ui->statusbar->showMessage(QStringLiteral("打开失败：%1").arg(why), 5000);

        // 原因藏在窗口最底部状态栏，很容易被忽略（"打开失败"胶囊只说明结果不说明原因），
        // 所以失败时直接弹出来，并给出按命中率排序的排查项。
        QMessageBox::warning(
            this, QStringLiteral("打开 %1 失败").arg(portName),
            QStringLiteral("%1\n\n原因：%2\n\n"
                           "排查顺序：\n"
                           "1. 串口同一时刻只能被一个程序占用 —— 关掉「串口调试助手」并确认进程已退出"
                           "（这类应用点关闭窗口不一定退进程，任务管理器里结束它）\n"
                           "2. 另一个 AoMonitor 实例可能已经开着这个口\n"
                           "3. 换过 USB 口的话端口号会重新分配，点【刷新】重新选\n"
                           "4. 设备管理器里看 CH340 有没有黄色感叹号（驱动）")
                .arg(portName, why));
        return;
    }

    setConnectionUi(true, QStringLiteral("%1 @ %2")
                            .arg(portName, ui->botelvBox->currentText()));
    ui->statusbar->showMessage(QStringLiteral("%1 @ %2 已打开")
                                   .arg(portName, ui->botelvBox->currentText()));
}

// 状态胶囊与"打开/关闭串口"按钮同步；connected 是动态属性，改完必须重新抛光
void MainWindow::setConnectionUi(bool connected, const QString &detail)
{
    ui->statusDot->setStyleSheet(connected ? QStringLiteral("color:#22c55e;")
                                           : QStringLiteral("color:#5b6b87;"));
    ui->statusLabel->setText(detail);

    // 当前生效链路是 TCP 时（TCP 源，或 Modbus 选了 TCP 链路），状态胶囊挂 tcpButton
    const bool tcpActive = (m_sourceIndex == 1) ||
                           (m_sourceIndex == 3 && mbLinkIsTcp(m_modbusMode));
    if (tcpActive) {
        ui->tcpButton->setText(connected ? QStringLiteral("断开 TCP")
                                         : QStringLiteral("连接 TCP"));
    } else {
        ui->openButton->setText(connected ? QStringLiteral("关闭串口")
                                          : QStringLiteral("打开串口"));
        ui->openButton->setProperty("connected", connected);
        ui->openButton->style()->unpolish(ui->openButton);
        ui->openButton->style()->polish(ui->openButton);
        ui->openButton->update();
    }
}

// ---------- 数据源切换（5 项） ----------

void MainWindow::initSourceExtras()
{
    // Modbus 的链路选择（串口/TCP+地址端口）已经放进 Modbus 卡片内，
    // 设备卡只放非链路源的提示标签，避免两处"链路"下拉各说一套。
    m_sourceHint = new QLabel(ui->deviceCard);
    m_sourceHint->setObjectName(QStringLiteral("sourceHint"));

    // deviceLayout 里 sourceBox 是第 2 个 item（前面是 sourceLabel），插在其后
    ui->deviceLayout->insertWidget(2, m_sourceHint);
    m_sourceHint->setVisible(false);
}


// 显示区只显示当前数据源对应采集的数据：
// 0串口 / 1TCP / 2MQTT / 3Modbus → 单通道波形(chart+GL)+数值卡
// 4UDP多通道 → 多通道卡片(8曲线+统计表)，单通道波形隐藏
// 5UDP多端口 → 多端口卡片(N 端口各一条曲线，无统计表)，单通道波形隐藏
// 6TCP网关   → 网关卡片(按 device_id 分线)，单通道波形隐藏
void MainWindow::applySourceDisplay(int index)
{
    const bool isMqtt   = (index == 2);
    const bool isModbus = (index == 3);
    const bool isMc     = (index == 4);
    const bool isMp     = (index == 5);
    const bool isGw     = (index == 6);
    const bool showSingle = !isMc && !isMp && !isGw;

    if (m_mqttCard)
        m_mqttCard->setVisible(isMqtt);
    if (m_modbusCard)
        m_modbusCard->setVisible(isModbus);
    if (m_mcCard)
        m_mcCard->setVisible(isMc);
    if (m_mpCard)
        m_mpCard->setVisible(isMp);
    if (m_gwCard)
        m_gwCard->setVisible(isGw);
    ui->dataCard->setVisible(showSingle);

    // chartSplitLayout 是布局，不能 setVisible；逐个隐藏其中的 widget
    ui->chartCard->setVisible(showSingle);
    // OpenGL 波形只有一条缓冲区，画不了多设备；MQTT 模式藏掉，交给 QtCharts 多线
    ui->glCard->setVisible(showSingle && !isMqtt);

    if (m_chart) {
        if (isMqtt) {
            m_chart->legend()->setVisible(true);        // 图例 = 设备名
            m_chart->legend()->setAlignment(Qt::AlignBottom);
            m_axisX->setLabelsVisible(true);            // MQTT 的 X 是真实时间，标出来
            m_axisX->setLabelFormat(QStringLiteral("%.0f s"));
            m_axisX->setRange(0, 12);                   // 12s 时间窗，单位秒
            m_series->setVisible(false);                // 单通道数据不混进设备时间轴
            m_dirtyMqtt = true;                         // 让重绘立即按新坐标轴出图
        } else {
            resetMqttSeries();
            m_chart->legend()->hide();
            m_axisX->setLabelsVisible(false);
            m_axisX->setRange(0, 300);
            m_series->setVisible(true);
            m_dirtySingle = true;
        }
    }
}

void MainWindow::setSourceUi(int index)
{
    m_sourceIndex = index;

    // 切数据源就把轮询停掉：发送通道变了，继续轮询会往错的一路写
    if (m_pollTimer && m_pollTimer->isActive()) {
        m_pollTimer->stop();
        if (m_retry)
            m_retry->abort();
        if (m_modbusButton)
            m_modbusButton->setText(QStringLiteral("开始轮询"));
    }
    if (m_tcpFramer)
        m_tcpFramer->reset();

    // index: 0=串口 1=TCP 2=MQTT 3=Modbus 4=UDP多通道 5=UDP多端口 6=TCP网关
    // 串口/TCP 是物理链路；Modbus 的链路(串口/TCP+地址端口)在 Modbus 卡片里选，
    // 因此 Modbus 源只借用设备卡的串口控件组，TCP 端点不在这里显示（卡片内自带）。
    const bool isModbus = (index == 3);
    const bool isHint   = (index == 2 || index == 3 || index == 4 || index == 5 || index == 6);
    const bool useSerial = (index == 0) ||
                           (isModbus && !mbLinkIsTcp(m_modbusMode));
    const bool useTcp    = (index == 1);
    const bool tcpInUse  = useTcp || (isModbus && mbLinkIsTcp(m_modbusMode));

    // 设备卡控件互斥"显示"而不是只禁用：两组合计约 1540px，卡片只有 1160px，
    // 同时显示会让布局把控件压到重叠（串口下拉框的长文本会糊到"波特率"上）
    const QList<QWidget *> serialWidgets = {
        ui->hSep1, ui->label_2, ui->chuankouBox, ui->refreshButton,
        ui->label_3, ui->botelvBox, ui->openButton, ui->hSep2
    };
    for (QWidget *w : serialWidgets)
        w->setVisible(useSerial);

    const QList<QWidget *> tcpWidgets = {
        ui->hostLabel, ui->hostEdit, ui->portLabel, ui->portSpin, ui->tcpButton
    };
    for (QWidget *w : tcpWidgets)
        w->setVisible(useTcp);

    if (m_sourceHint) {
        m_sourceHint->setVisible(isHint);
        if (isHint) {
            m_sourceHint->setText(index == 2
                ? QStringLiteral("MQTT 源：在下方「IoT 上报·MQTT」卡片连接 Broker，自动订阅 ao/#")
                : index == 3
                    ? QStringLiteral("链路/主机/端口 → 下方 Modbus 卡片")
                : index == 4
                    ? QStringLiteral("UDP 源：在下方「多通道光敏采集·UDP」卡片点【启动采集】")
                    : index == 5
                        ? QStringLiteral("UDP 多端口源：在下方「多端口光敏采集·UDP」卡片点【启动采集】")
                        : QStringLiteral("TCP 网关源：在下方「采集网关 · epoll / REST」卡片填地址并连接"));
        }
    }

    ui->deviceCard->setToolTip(useSerial
        ? QStringLiteral("8 数据位 · 无校验 · 1 停止位")
        : (useTcp ? QStringLiteral("TCP Client · 连 AOSimulator 模拟器")
                  : QStringLiteral("连接操作在下方对应数据源卡片")));

    // 切走时把不该在用的链路断干净：连接态只允许存在一个物理链路
    if (!useSerial && m_serial->isOpen()) {
        m_serial->close();
        m_parser->reset();
        ui->statusbar->showMessage(QStringLiteral("链路已切换，串口关闭"), 3000);
    }
    if (!tcpInUse && m_tcp->isConnected()) {
        m_tcp->disconnectFromHost();
        ui->statusbar->showMessage(QStringLiteral("链路已切换，TCP 断开"), 3000);
    }

    // 摆正状态胶囊
    if (m_serial->isOpen()) {
        setConnectionUi(true, QStringLiteral("%1 @ %2")
                                .arg(ui->chuankouBox->currentData().toString(),
                                     ui->botelvBox->currentText()));
    } else if (m_tcp->isConnected()) {
        setConnectionUi(true, QStringLiteral("TCP %1").arg(m_tcp->peer()));
    } else {
        setConnectionUi(false, index == 2 ? QStringLiteral("MQTT 未连接")
                         : index == 4 ? QStringLiteral("UDP 未启动")
                         : index == 5 ? QStringLiteral("UDP 多端口 未启动")
                         : index == 6 ? QStringLiteral("TCP 网关 未连接")
                         : tcpInUse ? QStringLiteral("TCP 未连接")
                                    : QStringLiteral("串口未连接"));
    }

    applySourceDisplay(index);              // 显示区只留当前数据源的卡片
    updateModbusLabel();                    // 卡片已建好时才生效，构造早期自动跳过
}

// ---------- 连接 / 断开 TCP ----------

void MainWindow::on_tcpButton_clicked()
{
    if (m_tcp->isConnected()) {                 // 已连接 → 这次点击是"断开"
        m_tcp->disconnectFromHost();
        return;
    }

    const QString host = ui->hostEdit->text().trimmed();
    if (host.isEmpty()) {
        ui->statusbar->showMessage(QStringLiteral("请先填写模拟器地址"), 3000);
        return;
    }

    // connectToHost 是异步的：成功/失败都走 TcpClient 的信号，这里不判断结果
    ui->statusbar->showMessage(
        QStringLiteral("正在连接 %1:%2 …").arg(host).arg(ui->portSpin->value()), 5000);
    m_tcp->connectTo(host, static_cast<quint16>(ui->portSpin->value()));
}

// MQTT 数据源：订阅 ao/# 收设备农场数据。
// 多台设备各自上报，必须按设备分曲线——全塞进一条线只是把各设备数值按到达顺序
// 交替串起来，既不是任何一台的真实趋势，也没有物理意义。
// 时间轴用报文 ts（各设备共享同一绝对时钟，才能对齐），首帧作相对零点。
void MainWindow::onMqttMessage(const QString &topic, const QByteArray &payload)
{
    if (m_sourceIndex != 2)                 // 非 MQTT 数据源：MQTT 只作上报出口
        return;
    if (topic.startsWith(QStringLiteral("ao/gateway/")))
        return;                             // 本机网关自己的回声

    QJsonParseError err;
    const QJsonDocument doc = QJsonDocument::fromJson(payload, &err);
    if (err.error != QJsonParseError::NoError || !doc.isObject())
        return;
    const QJsonObject obj = doc.object();
    const QJsonValue aoVal = obj.value(QStringLiteral("ao"));
    if (!aoVal.isDouble())
        return;

    // 设备标识：优先 payload.device，缺省取 topic 第二段（ao/<device>/light）
    QString dev = obj.value(QStringLiteral("device")).toString();
    if (dev.isEmpty()) {
        const QStringList parts = topic.split(QLatin1Char('/'));
        if (parts.size() >= 2)
            dev = parts.at(1);
    }
    if (dev.isEmpty())
        dev = QStringLiteral("mqtt");

    // X = 相对时间（ms）。报文无 ts 时退回本机时钟，保证同一时间基准
    double absMs = double(QDateTime::currentMSecsSinceEpoch());
    const QDateTime dt = QDateTime::fromString(
        obj.value(QStringLiteral("ts")).toString(), Qt::ISODateWithMs);
    if (dt.isValid())
        absMs = double(dt.toMSecsSinceEpoch());

    const qint64 ao = qBound<qint64>(qint64(0),
                                     static_cast<qint64>(aoVal.toDouble()),
                                     qint64(4095));

    // 按设备取/建曲线（最多 8 台，对应的颜色与 UDP 通道一致）
    QLineSeries *s = m_mqttSeries.value(dev, nullptr);
    if (!s) {
        if (m_mqttSeries.size() >= 8)
            return;
        static const QColor colors[8] = {
            QColor(0x38,0xbd,0xf8), QColor(0xff,0x6b,0x6b), QColor(0x4d,0xe0,0x9a),
            QColor(0xff,0xc1,0x07), QColor(0xb3,0x88,0xff), QColor(0xff,0x8a,0x3d),
            QColor(0x26,0xc6,0xda), QColor(0xf4,0x72,0xa0)
        };
        s = new QLineSeries(m_chart);
        s->setName(dev);
        s->setPen(QPen(colors[m_mqttSeries.size() % 8], 2));
        s->setUseOpenGL(false);
        m_chart->addSeries(s);
        s->attachAxis(m_axisX);
        s->attachAxis(m_axisY);
        m_mqttSeries.insert(dev, s);
        ui->statusbar->showMessage(
            QStringLiteral("MQTT 设备接入：%1（共 %2 台）").arg(dev).arg(m_mqttSeries.size()), 3000);
    }

    // 只写该设备的环形缓冲（存绝对时标，绘制时再换算成相对秒），
    // 12s 淘汰、轴滚动全部挪到 30Hz 重绘里统一做
    m_mqttBuf[dev].push(qint64(absMs), double(ao));
    m_dirtyMqtt = true;
    ++m_samplesIn;
    ++m_samplesTotal;

    m_lastValue = ao;
    ui->AONumber->setText(ModbusRtuParser::formatValue(ao));
}

// 切出 MQTT 数据源：拆掉按设备的曲线，恢复单通道 X 轴（点计数模式）
void MainWindow::resetMqttSeries()
{
    for (QLineSeries *s : m_mqttSeries) {
        m_chart->removeSeries(s);
        s->deleteLater();
    }
    m_mqttSeries.clear();
    m_mqttBuf.clear();
    m_dirtyMqtt = false;
}

// ---------- IoT 上报：MQTT 网关 ----------
//
// 方向与数据源相反：串口/TCP 是"入口"（收 STM32 的帧），MQTT 是"出口"（把帧发出去）。
//   主题    ao/gateway/light  payload = {"ts":...,"ao":NNNN}  QoS1
//   在线状态 ao/gateway/status "online"/"offline"（retain），offline 由遗嘱代发
//   离线时 publish() 自动进缓存（上限 500），CONNACK 后按序补发（转 QoS1）
void MainWindow::initMqttCard()
{
    m_mqtt = new MqttClient(this);
    m_mqtt->setClientId(QStringLiteral("aomonitor-gateway"));
    m_mqtt->setKeepAlive(10);           // 心跳 10s，broker ~15s 判死，遗嘱演示不用干等

    MqttWill will;
    will.topic   = QStringLiteral("ao/gateway/status");
    will.payload = QByteArrayLiteral("offline");
    will.qos     = 1;
    will.retain  = true;                // retain 的遗嘱：订阅者晚上线也能看到"网关是离线的"
    m_mqtt->setWill(will);

    connect(m_mqtt, &MqttClient::connected, this, [this](const QString &peer) {
        // 上线即宣告（retain 覆盖掉遗嘱留下的 offline）
        m_mqtt->publish(QStringLiteral("ao/gateway/status"),
                        QByteArrayLiteral("online"), 1, true);
        // MQTT 作为数据源：订阅模拟器设备农场的光照主题。
        // 过滤在 onMqttMessage 里做：跳过 ao/gateway/（自己发的回声）。
        m_mqtt->subscribe(QStringLiteral("ao/#"), 0);
        m_mqttSubscribed = true;
        if (m_sourceIndex == 2)                     // MQTT 数据源：胶囊同步在线
            setConnectionUi(true, QStringLiteral("MQTT %1").arg(peer));
        if (m_mqttButton) {                         // 已连接 → 按钮变"断开 Broker"
            m_mqttButton->setText(QStringLiteral("断开 Broker"));
            m_mqttButton->setProperty("connected", true);
            m_mqttButton->style()->unpolish(m_mqttButton);   // 动态属性改完必须重新抛光
            m_mqttButton->style()->polish(m_mqttButton);
            m_mqttButton->update();
        }
        ui->statusbar->showMessage(
            QStringLiteral("MQTT 已连接 %1 · 已订阅 ao/# · 遗嘱已挂载 · 离线缓存 %2 条")
                .arg(peer).arg(m_mqtt->offlineCount()), 5000);
        updateMqttLabel();
    });
    connect(m_mqtt, &MqttClient::messageReceived,
            this, &MainWindow::onMqttMessage);
    connect(m_mqtt, &MqttClient::disconnected, this, [this]() {
        m_mqttSubscribed = false;               // 会话失效，重连后由 connected 重新订阅
        if (m_sourceIndex == 2)                 // MQTT 数据源：胶囊回离线
            setConnectionUi(false, QStringLiteral("MQTT 未连接"));
        if (m_mqttButton) {                     // 断开 → 按钮回"连接 Broker"
            m_mqttButton->setText(QStringLiteral("连接 Broker"));
            m_mqttButton->setProperty("connected", false);
            m_mqttButton->style()->unpolish(m_mqttButton);
            m_mqttButton->style()->polish(m_mqttButton);
            m_mqttButton->update();
        }
        ui->statusbar->showMessage(
            QStringLiteral("MQTT 断开：后续数据进离线缓存，重连后自动补发"), 4000);
        updateMqttLabel();
    });
    connect(m_mqtt, &MqttClient::published, this, [this](const QString &) {
        ++m_mqttPublished;              // broker PUBACK 确认过才算数
        updateMqttLabel();
    });
    connect(m_mqtt, &MqttClient::errorOccurred, this, [this](const QString &why) {
        if (m_mqttButton && !m_mqtt->isConnected()) {   // 连接失败：按钮回"连接 Broker"
            m_mqttButton->setText(QStringLiteral("连接 Broker"));
            m_mqttButton->setProperty("connected", false);
            m_mqttButton->style()->unpolish(m_mqttButton);
            m_mqttButton->style()->polish(m_mqttButton);
            m_mqttButton->update();
        }
        ui->statusbar->showMessage(QStringLiteral("MQTT：%1").arg(why), 6000);
        updateMqttLabel();
    });

    // 状态行 1s 刷新：缓存水位/在途/重发都是动态值，逐帧 setText 太浪费
    m_mqttLabelTimer = new QTimer(this);
    m_mqttLabelTimer->setInterval(1000);
    connect(m_mqttLabelTimer, &QTimer::timeout, this, &MainWindow::updateMqttLabel);
    m_mqttLabelTimer->start();

    m_mqttCard = new QGroupBox(QStringLiteral("IoT 上报 · MQTT"), this);
    auto *row = new QHBoxLayout();
    auto *hostLabel = new QLabel(QStringLiteral("Broker"), m_mqttCard);
    row->addWidget(hostLabel);

    m_mqttHost = new QLineEdit(QStringLiteral("192.168.5.50"), m_mqttCard);
    m_mqttHost->setObjectName(QStringLiteral("mqttHostEdit"));
    m_mqttHost->setToolTip(QStringLiteral("Mosquitto / EMQX 等 broker 地址"));
    row->addWidget(m_mqttHost, 2);

    m_mqttPort = new QSpinBox(m_mqttCard);
    m_mqttPort->setObjectName(QStringLiteral("mqttPortSpin"));
    m_mqttPort->setRange(1, 65535);
    m_mqttPort->setValue(1883);
    row->addWidget(m_mqttPort, 1);

    m_mqttButton = new QPushButton(QStringLiteral("连接 Broker"), m_mqttCard);
    m_mqttButton->setObjectName(QStringLiteral("mqttButton"));
    connect(m_mqttButton, &QPushButton::clicked, this, &MainWindow::on_mqttButton_clicked);
    row->addWidget(m_mqttButton);

    auto *col = new QVBoxLayout(m_mqttCard);
    col->setSpacing(4);
    col->addLayout(row);
    m_mqttStatus = new QLabel(m_mqttCard);
    m_mqttStatus->setObjectName(QStringLiteral("mqttStatus"));
    col->addWidget(m_mqttStatus);
    m_mqttCard->setToolTip(QStringLiteral(
        "主题 ao/gateway/light · QoS1 · 离线缓存 500 条 · 遗嘱 ao/gateway/status = offline"));

    // mainLayout：0=标题行 1=设备卡片 2=波形区 3=数据区 → 插在波形区前面
    ui->mainLayout->insertWidget(2, m_mqttCard);
    updateMqttLabel();

    // 无人值守联调：AO_MQTT=host:port 启动即连 broker
    const QString autoMqtt = qEnvironmentVariable("AO_MQTT");
    if (!autoMqtt.isEmpty()) {
        const int colon = autoMqtt.lastIndexOf(QLatin1Char(':'));
        const QString host = colon > 0 ? autoMqtt.left(colon) : autoMqtt;
        const quint16 port = colon > 0 ? autoMqtt.mid(colon + 1).toUShort() : 1883;
        m_mqttHost->setText(host);
        m_mqttPort->setValue(port);
        ui->sourceBox->setCurrentIndex(2);              // 切到 MQTT 数据源，显示 MQTT 卡片
        QTimer::singleShot(800, this, [this, host, port]() {
            m_mqtt->connectTo(host, port);
        });
    }
}

void MainWindow::on_mqttButton_clicked()
{
    if (m_mqtt->isConnected()) {        // 已连接 → 这次点击是"断开"
        m_mqtt->disconnectFromHost();
        return;
    }

    const QString host = m_mqttHost->text().trimmed();
    if (host.isEmpty()) {
        ui->statusbar->showMessage(QStringLiteral("请先填写 Broker 地址"), 3000);
        return;
    }
    ui->statusbar->showMessage(
        QStringLiteral("正在连接 MQTT %1:%2 …").arg(host).arg(m_mqttPort->value()), 5000);
    m_mqtt->connectTo(host, static_cast<quint16>(m_mqttPort->value()));
}

void MainWindow::updateMqttLabel()
{
    if (!m_mqttStatus)
        return;
    if (m_mqtt->isConnected()) {
        m_mqttStatus->setText(QStringLiteral(
            "已连接 %1 · %2 · 已确认 %3 · 在途 %4")
            .arg(m_mqtt->peer())
            .arg(m_mqttSubscribed ? QStringLiteral("已订阅 ao/#")
                                  : QStringLiteral("订阅中…"))
            .arg(m_mqttPublished)
            .arg(m_mqtt->inflightCount()));
    } else if (!m_mqtt->peer().isEmpty()) {
        m_mqttStatus->setText(QStringLiteral(
            "离线（自动重连中）· 缓存 %1 条 · 丢弃 %2 · 补发 %3")
            .arg(m_mqtt->offlineCount()).arg(m_mqtt->droppedTotal())
            .arg(m_mqtt->retransTotal()));
    } else {
        m_mqttStatus->setText(QStringLiteral(
            "未连接 · QoS1 · 离线缓存 500 · 遗嘱 ao/gateway/status"));
    }
}

// ---------- Modbus RTU 主站 ----------
//
// 方向与 MQTT 相反：这里是"问"（主站发 03 请求），STM32/模拟器做从站回响应。
//   请求  [addr][03][regHi][regLo][00][01][crcLo][crcHi]        8 字节
//   响应  [addr][03][02][valHi][valLo][crcLo][crcHi]            7 字节
//   异常  [addr][83][exCode][crcLo][crcHi]                      5 字节
// 轮询开关与"查询一次"共用同一条发送路径，串口/TCP 任选其一。
void MainWindow::initModbusCard()
{
    m_modbusCard = new QGroupBox(QStringLiteral("数据采集 · Modbus 主站"), this);
    auto *row = new QHBoxLayout();
    row->setSpacing(6);

    row->addWidget(new QLabel(QStringLiteral("从站"), m_modbusCard));
    m_modbusAddr = new QSpinBox(m_modbusCard);
    m_modbusAddr->setRange(1, 247);                     // Modbus 从站地址 1~247
    m_modbusAddr->setValue(1);
    m_modbusAddr->setToolTip(QStringLiteral("从站地址：STM32 固件里配置的 slave id"));
    row->addWidget(m_modbusAddr);

    row->addWidget(new QLabel(QStringLiteral("寄存器"), m_modbusCard));
    m_modbusReg = new QSpinBox(m_modbusCard);
    m_modbusReg->setRange(0, 65535);
    m_modbusReg->setValue(0);
    m_modbusReg->setToolTip(QStringLiteral("保持寄存器起始地址（0-based，与固件 Register_Read 对应）"));
    row->addWidget(m_modbusReg);

    row->addWidget(new QLabel(QStringLiteral("周期"), m_modbusCard));
    m_modbusPeriod = new QSpinBox(m_modbusCard);
    m_modbusPeriod->setRange(50, 60000);
    m_modbusPeriod->setSingleStep(100);
    m_modbusPeriod->setValue(200);                      // 默认 200ms：与固件 AO 刷新周期一致
    m_modbusPeriod->setSuffix(QStringLiteral(" ms"));
    row->addWidget(m_modbusPeriod);

    row->addWidget(new QLabel(QStringLiteral("超时"), m_modbusCard));
    m_modbusTimeout = new QSpinBox(m_modbusCard);
    m_modbusTimeout->setRange(50, 60000);
    m_modbusTimeout->setSingleStep(50);
    m_modbusTimeout->setValue(100);                     // 默认 100ms：9600 下一帧往返约 25ms，留 4 倍余量
    m_modbusTimeout->setSuffix(QStringLiteral(" ms"));
    m_modbusTimeout->setToolTip(QStringLiteral("发出请求后等多久判丢帧；超时即重发。"
                                              "9600 下 8 字节请求 + 7 字节响应约 25ms，100ms 够用"));
    row->addWidget(m_modbusTimeout);

    row->addWidget(new QLabel(QStringLiteral("重发"), m_modbusCard));
    m_modbusRetries = new QSpinBox(m_modbusCard);
    m_modbusRetries->setRange(0, 10);
    m_modbusRetries->setValue(3);
    m_modbusRetries->setSuffix(QStringLiteral(" 次"));
    m_modbusRetries->setToolTip(QStringLiteral("最多重发次数，0 = 不重发"));
    row->addWidget(m_modbusRetries);

    row->addWidget(new QLabel(QStringLiteral("链路"), m_modbusCard));
    m_modbusMode = new QComboBox(m_modbusCard);
    m_modbusMode->addItem(QStringLiteral("串口 RTU"), static_cast<int>(0));  // 串口直接 RTU
    m_modbusMode->addItem(QStringLiteral("TCP·RTU"), static_cast<int>(1));   // RTU over TCP
    m_modbusMode->addItem(QStringLiteral("TCP·MBAP"), static_cast<int>(2));  // 标准 Modbus TCP
    m_modbusMode->setToolTip(QStringLiteral(
        "串口 RTU：走设备卡的串口；TCP·RTU：RTU 帧套在 TCP 上（从站要支持）；"
        "TCP·MBAP：标准 Modbus TCP（7 字节 MBAP 头，无 CRC），配 AOSimulator 4 · Modbus TCP 从站"));
    row->addWidget(m_modbusMode);

    m_modbusButton = new QPushButton(QStringLiteral("开始轮询"), m_modbusCard);
    m_modbusButton->setObjectName(QStringLiteral("modbusButton"));
    connect(m_modbusButton, &QPushButton::clicked,
            this, &MainWindow::on_modbusButton_clicked);
    row->addWidget(m_modbusButton);
    row->addStretch(1);

    // TCP 链路的端点：就放在 Modbus 卡片里，选 TCP·RTU / TCP·MBAP 时才出现，
    // 不用回顶部设备卡找"链路"再找端口（之前就是这么漏掉端口输入的）
    auto *tcpRow = new QHBoxLayout();
    tcpRow->setSpacing(6);
    m_modbusHostLabel = new QLabel(QStringLiteral("主机"), m_modbusCard);
    m_modbusHost = new QLineEdit(QStringLiteral("127.0.0.1"), m_modbusCard);
    m_modbusHost->setObjectName(QStringLiteral("modbusHost"));
    m_modbusHost->setMinimumWidth(160);
    m_modbusHost->setPlaceholderText(QStringLiteral("从站 IP，如 127.0.0.1"));
    m_modbusPortLabel = new QLabel(QStringLiteral("端口"), m_modbusCard);
    m_modbusPort = new QSpinBox(m_modbusCard);
    m_modbusPort->setRange(1, 65535);
    // 端口默认按链路走，和 AOSimulator 两端对齐（onModbusModeChanged 里还会双向联动）：
    //   TCP·RTU  → 9502（AOSimulator --modbus 缺省）
    //   TCP·MBAP → 9503（AOSimulator 「4 · Modbus TCP 从站」/ --mbap 缺省）
    m_modbusPort->setValue(9502);
    m_modbusConn = new QPushButton(QStringLiteral("连接"), m_modbusCard);
    m_modbusConn->setObjectName(QStringLiteral("modbusConnButton"));
    m_modbusConn->setToolTip(QStringLiteral("建立 Modbus TCP 链路（只连一次，之后点【开始轮询】）"));
    connect(m_modbusConn, &QPushButton::clicked, this, &MainWindow::onModbusConnClicked);
    tcpRow->addWidget(m_modbusHostLabel);
    tcpRow->addWidget(m_modbusHost);
    tcpRow->addWidget(m_modbusPortLabel);
    tcpRow->addWidget(m_modbusPort);
    tcpRow->addWidget(m_modbusConn);
    tcpRow->addStretch(1);

    auto *col = new QVBoxLayout(m_modbusCard);
    col->setSpacing(4);
    col->addLayout(row);
    col->addLayout(tcpRow);
    m_modbusStatus = new QLabel(m_modbusCard);
    m_modbusStatus->setObjectName(QStringLiteral("modbusStatus"));
    col->addWidget(m_modbusStatus);

    // TCP 端点控件跟随链路下拉显隐（串口模式全藏起来，卡片只留串口相关的）
    updateModbusLinkUi();
    m_modbusCard->setToolTip(QStringLiteral(
        "03 读保持寄存器 · CRC16 0xA001 · 异常 0x80+功能码 · RTU 3.5 字符静默 / TCP MBAP 长度字段分帧 · 超时重发"));

    // 控件按配置初始化重试状态机
    auto applyRetryCfg = [this]() {
        m_retry->configure(m_modbusTimeout->value(), m_modbusRetries->value());
    };
    applyRetryCfg();
    connect(m_modbusTimeout, qOverload<int>(&QSpinBox::valueChanged), this, [applyRetryCfg](int) {
        applyRetryCfg();
    });
    connect(m_modbusRetries, qOverload<int>(&QSpinBox::valueChanged), this, [applyRetryCfg](int) {
        applyRetryCfg();
    });
    connect(m_modbusMode, qOverload<int>(&QComboBox::currentIndexChanged), this,
            &MainWindow::onModbusModeChanged);

    // 状态机：每次要发帧都走 writeModbusWire；收到响应/耗尽都记状态
    connect(m_retry, &ModbusRetryController::sendFrame,
            this, &MainWindow::writeModbusWire);
    connect(m_retry, &ModbusRetryController::retryScheduled, this, [this](int attempt) {
        ++m_pollResends;
        ui->statusbar->showMessage(
            QStringLiteral("Modbus 第 %1 次重发（共 %2 次）")
                .arg(attempt).arg(m_modbusRetries->value()), 2000);
        updateModbusLabel();
    });
    connect(m_retry, &ModbusRetryController::timedOut, this, [this](int attempts) {
        ++m_pollTimeouts;
        ++m_pollErrors;
        ui->statusbar->showMessage(
            QStringLiteral("Modbus 超时：重发 %1 次仍无响应").arg(attempts), 5000);
        updateModbusLabel();
    });

    m_pollTimer = new QTimer(this);
    m_pollTimer->setTimerType(Qt::CoarseTimer);
    connect(m_pollTimer, &QTimer::timeout, this, &MainWindow::sendModbusPoll);

    // mainLayout：0=标题 1=设备卡 2=MQTT卡 3=波形区 → 插在 MQTT 之后、波形之前
    ui->mainLayout->insertWidget(3, m_modbusCard);
    updateModbusLabel();

    // 无人值守联调：AO_MODBUS_POLL=1 启动即自动轮询；AO_MODBUS_TCP=1 走 TCP·MBAP；
    // AO_MODBUS_HOST/AO_MODBUS_PORT 可改从站端点；AO_MODBUS_TIMEOUT/RETRIES 调超时重发。
    if (qEnvironmentVariableIntValue("AO_MODBUS_TCP") > 0)
        m_modbusMode->setCurrentIndex(2);
    if (!qEnvironmentVariable("AO_MODBUS_HOST").isEmpty())
        m_modbusHost->setText(qEnvironmentVariable("AO_MODBUS_HOST"));
    if (qEnvironmentVariableIntValue("AO_MODBUS_PORT") > 0)
        m_modbusPort->setValue(qEnvironmentVariableIntValue("AO_MODBUS_PORT"));
    if (qEnvironmentVariableIntValue("AO_MODBUS_TIMEOUT") > 0)
        m_modbusTimeout->setValue(qEnvironmentVariableIntValue("AO_MODBUS_TIMEOUT"));
    if (qEnvironmentVariableIntValue("AO_MODBUS_RETRIES") > 0)
        m_modbusRetries->setValue(qEnvironmentVariableIntValue("AO_MODBUS_RETRIES"));
    if (qEnvironmentVariableIntValue("AO_MODBUS_POLL") > 0) {
        ui->sourceBox->setCurrentIndex(3);              // 切到 Modbus 数据源
        QTimer::singleShot(1500, this, [this]() {
            if (!m_pollTimer->isActive())
                on_modbusButton_clicked();              // TCP 未连时它会先连再开轮
        });
    }
}

void MainWindow::on_modbusButton_clicked()
{
    if (m_pollTimer->isActive()) {
        m_pollTimer->stop();
        m_mbPollAfterConnect = false;
        m_retry->abort();                               // 停轮询即取消在途重发
        m_modbusButton->setText(QStringLiteral("开始轮询"));
        ui->statusbar->showMessage(QStringLiteral("Modbus 轮询已停止"), 3000);
        updateModbusLabel();
        return;
    }

    // TCP 链路还没连：先连，连上后由 connected 信号接着开轮（不用手点两次）
    if (mbLinkIsTcp(m_modbusMode) && !m_tcp->isConnected()) {
        m_mbPollAfterConnect = true;
        onModbusConnClicked();
        return;
    }

    if (!m_serial->isOpen() && !m_tcp->isConnected()) {
        // 串口链路：用户已选好端口就直接帮他打开。原来是弹"串口未打开，无法轮询"，
        // 但 Modbus 卡片上看不到【打开串口】按钮（在设备卡里），很容易被当成"连不上"。
        if (!mbLinkIsTcp(m_modbusMode)) {
            on_openButton_clicked();                     // 内部失败会在状态栏给出原因
            if (!m_serial->isOpen()) {
                ui->statusbar->showMessage(
                    QStringLiteral("串口未就绪：设备卡里要选到 USB-TTL 的 COM 口"
                                   "（只有蓝牙 COM5/COM6 说明 CH340 没被识别）"), 8000);
                return;
            }
        } else {
            ui->statusbar->showMessage(
                QStringLiteral("Modbus TCP 未连接：先填主机/端口再点【连接】"), 4000);
            return;
        }
    }

    startModbusPoll();
}

void MainWindow::startModbusPoll()
{
    m_pollTimer->start(m_modbusPeriod->value());
    m_modbusButton->setText(QStringLiteral("停止轮询"));
    sendModbusPoll();                                    // 立即发第一帧，不等一个周期
    ui->statusbar->showMessage(
        QStringLiteral("Modbus 轮询已启动：%1 ms/次").arg(m_modbusPeriod->value()), 3000);
    updateModbusLabel();
}

// Modbus 卡片内链路下拉切换：串口 RTU / TCP·RTU / TCP·MBAP
void MainWindow::onModbusModeChanged(int index)
{
    m_mbapMode = (index == 2);                           // 只有 TCP·MBAP 才剥 MBAP 头
    m_tcpFramer->reset();
    m_parser->reset();

    // 链路切换就把轮询停掉：帧格式都变了，继续发只会全喂错
    if (m_pollTimer && m_pollTimer->isActive()) {
        m_pollTimer->stop();
        m_retry->abort();
        if (m_modbusButton)
            m_modbusButton->setText(QStringLiteral("开始轮询"));
    }

    // 端口默认值跟着链路走，和 AOSimulator 的两个默认对齐：
    //   TCP·RTU  → 9502（--modbus 不带 --mbap）
    //   TCP·MBAP → 9503（GUI「4 · Modbus TCP 从站」/ --modbus --mbap）
    // 只有当前值还是"某个默认值"时才自动切，用户手填过的端口不动。
    if (m_modbusPort) {
        const int cur  = m_modbusPort->value();
        const int want = (index == 2) ? 9503 : 9502;
        if ((cur == 9502 || cur == 9503) && cur != want)
            m_modbusPort->setValue(want);
    }

    // 串口链路上不该挂着 TCP 连接（只允许一条物理链路活着）
    if (!mbLinkIsTcp(m_modbusMode) && m_tcp->isConnected())
        m_tcp->disconnectFromHost();

    updateModbusLinkUi();
    if (m_sourceIndex == 3)
        setSourceUi(3);                                  // 刷新设备卡串口组 + 状态胶囊
    updateModbusLabel();
}

void MainWindow::onModbusConnClicked()
{
    if (!m_modbusHost || !m_modbusPort || !m_modbusConn)
        return;

    if (m_tcp->isConnected()) {
        m_mbPollAfterConnect = false;
        m_tcp->disconnectFromHost();
        return;
    }

    const QString host = m_modbusHost->text().trimmed();
    if (host.isEmpty()) {
        ui->statusbar->showMessage(QStringLiteral("请先填写从站 IP"), 3000);
        return;
    }
    ui->statusbar->showMessage(
        QStringLiteral("正在连接 Modbus TCP 从站 %1:%2 …")
            .arg(host).arg(m_modbusPort->value()), 5000);
    m_tcp->connectTo(host, static_cast<quint16>(m_modbusPort->value()));
}

// TCP 端点控件的显隐与按钮文案（Modbus 卡片内）
void MainWindow::updateModbusLinkUi()
{
    if (!m_modbusMode || !m_modbusHost || !m_modbusPort || !m_modbusConn)
        return;
    const bool tcp = (m_modbusMode->currentIndex() >= 1);
    m_modbusHostLabel->setVisible(tcp);
    m_modbusHost->setVisible(tcp);
    m_modbusPortLabel->setVisible(tcp);
    m_modbusPort->setVisible(tcp);
    m_modbusConn->setVisible(tcp);
    m_modbusConn->setText(m_tcp->isConnected() ? QStringLiteral("断开")
                                              : QStringLiteral("连接"));
}

void MainWindow::sendModbusPoll()
{
    // 上一轮还在等响应/重发：不叠发新请求，否则事务 ID 和响应匹配全乱
    if (m_retry->active())
        return;

    const quint8  addr = static_cast<quint8>(m_modbusAddr->value());
    const quint16 reg  = static_cast<quint16>(m_modbusReg->value());
    const QByteArray rtu = ModbusRtuParser::buildReadHoldings(addr, reg, 1);

    // 串口永远是 RTU；TCP 才看链路下拉是 RTU over TCP 还是 Modbus TCP(MBAP)
    QByteArray wire = rtu;
    if (m_tcp->isConnected() && m_mbapMode) {
        wire = ModbusTcpFramer::rtuToMbap(rtu, m_mbapTxId);
        m_mbapExpectTx = m_mbapTxId;                     // 本轮在途事务 ID
        ++m_mbapTxId;
    }

    // 交给重试状态机发：它负责首帧 + 超时重发，重发时复用同一帧（含同一事务 ID）
    m_retry->start(wire);
    updateModbusLabel();
}

void MainWindow::writeModbusWire(const QByteArray &wire)
{
    if (m_serial->isOpen()) {
        m_serial->write(wire);
    } else if (m_tcp->isConnected()) {
        m_tcp->send(wire);
    } else {
        m_pollTimer->stop();                             // 连接掉了，别空转
        m_retry->abort();
        m_modbusButton->setText(QStringLiteral("开始轮询"));
        updateModbusLabel();
    }
}

void MainWindow::onModbusDecoded(const ModbusFrame &frame)
{
    // 收到从站响应（正常帧或异常帧都算"回应了"）→ 结束本轮，取消未发的重发
    // 地址不符的是别的从站，不当作本轮响应
    if (frame.addr == static_cast<quint8>(m_modbusAddr->value()))
        m_retry->onResponse();

    if (frame.exception) {
        ++m_pollErrors;
        ui->statusbar->showMessage(
            QStringLiteral("Modbus 异常响应：从站 %1 功能码 0x%2 异常码 0x%3")
                .arg(frame.addr)
                .arg(frame.func, 2, 16, QLatin1Char('0'))
                .arg(frame.exCode, 2, 16, QLatin1Char('0')), 6000);
    } else {
        ++m_pollFrames;
    }
    updateModbusLabel();
}

// ==================== UDP 多通道光敏采集 ====================

void MainWindow::initMultiChannelCard()
{
    m_mcCard = new QGroupBox(QStringLiteral("多通道光敏采集 · UDP（8 通道并发）"), this);

    // --- 第一行：控制参数 ---
    auto *ctrl = new QHBoxLayout();
    ctrl->setSpacing(6);
    ctrl->addWidget(new QLabel(QStringLiteral("端口"), m_mcCard));
    m_mcPort = new QSpinBox(m_mcCard);
    m_mcPort->setObjectName(QStringLiteral("mcPort"));
    m_mcPort->setRange(1024, 65535);
    m_mcPort->setValue(9001);
    m_mcPort->setToolTip(QStringLiteral("UDP 监听端口，AOSimulator 的 UDP 推流往这里发"));
    ctrl->addWidget(m_mcPort);

    ctrl->addWidget(new QLabel(QStringLiteral("死区"), m_mcCard));
    m_mcDeadzone = new QSpinBox(m_mcCard);
    m_mcDeadzone->setObjectName(QStringLiteral("mcDeadzone"));
    m_mcDeadzone->setRange(0, 4095);
    m_mcDeadzone->setValue(8);
    m_mcDeadzone->setToolTip(QStringLiteral("同通道相邻两值差 < 死区则丢弃（抖动抑制），0=不过滤"));
    ctrl->addWidget(m_mcDeadzone);

    ctrl->addWidget(new QLabel(QStringLiteral("窗口"), m_mcCard));
    m_mcWindow = new QSpinBox(m_mcCard);
    m_mcWindow->setRange(2, 512);
    m_mcWindow->setValue(64);
    m_mcWindow->setToolTip(QStringLiteral("滑动均值/峰谷统计的窗口点数"));
    ctrl->addWidget(m_mcWindow);

    ctrl->addWidget(new QLabel(QStringLiteral("lux满程"), m_mcCard));
    m_mcLuxScale = new QDoubleSpinBox(m_mcCard);
    m_mcLuxScale->setRange(1.0, 1000000.0);
    m_mcLuxScale->setValue(10000.0);
    m_mcLuxScale->setDecimals(0);
    m_mcLuxScale->setToolTip(QStringLiteral("AO=4095 时换算的照度 lux（平方曲线）"));
    ctrl->addWidget(m_mcLuxScale);

    m_udpButton = new QPushButton(QStringLiteral("启动采集"), m_mcCard);
    m_udpButton->setObjectName(QStringLiteral("udpButton"));
    connect(m_udpButton, &QPushButton::clicked, this, &MainWindow::on_udpButton_clicked);
    ctrl->addWidget(m_udpButton);

    auto *exportBtn = new QPushButton(QStringLiteral("导出多通道 CSV"), m_mcCard);
    exportBtn->setObjectName(QStringLiteral("exportMultiButton"));
    connect(exportBtn, &QPushButton::clicked, this, &MainWindow::on_exportMultiButton_clicked);
    ctrl->addWidget(exportBtn);
    ctrl->addStretch(1);

    // --- 第二行：8 通道曲线（QtCharts，8 条 QLineSeries） ---
    auto *chart = new QChart();
    // 不再用 chart title（省 ~24px 纵向空间给绘图区），通道含义由图例表达
    chart->legend()->setVisible(true);
    chart->legend()->setAlignment(Qt::AlignBottom);
    chart->legend()->setLabelColor(QColor(0x7f, 0x92, 0xb4));
    chart->setAnimationOptions(QChart::NoAnimation);
    chart->setBackgroundVisible(false);

    static const QColor chColors[8] = {
        QColor(0x38,0xbd,0xf8), QColor(0xff,0x6b,0x6b), QColor(0x4d,0xe0,0x9a),
        QColor(0xff,0xc1,0x07), QColor(0xb3,0x88,0xff), QColor(0xff,0x8a,0x3d),
        QColor(0x26,0xc6,0xda), QColor(0xf4,0x72,0xa0)
    };
    m_mcSeries.clear();
    for (int ch = 0; ch < MultiChannelProcessor::kChannels; ++ch) {
        auto *s = new QLineSeries(chart);
        s->setName(QStringLiteral("CH%1").arg(ch));
        s->setPen(QPen(chColors[ch], 2));
        chart->addSeries(s);
        m_mcSeries.append(s);
    }
    auto *axisX = new QValueAxis(chart);
    axisX->setRange(0, 12);                       // 12s 时间窗，单位秒（相对窗口左端）
    axisX->setTickCount(7);
    axisX->setLabelFormat(QStringLiteral("%.0f s"));
    axisX->setLabelsColor(QColor(0x7f, 0x92, 0xb4));
    axisX->setLabelsFont(QFont(QStringLiteral("Consolas"), 8));
    axisX->setGridLineVisible(false);
    m_mcAxisX = axisX;
    auto *axisY = new QValueAxis(chart);
    axisY->setRange(0, 4095);
    axisY->setLabelFormat(QStringLiteral("%d"));
    axisY->setTitleText(QStringLiteral("AO"));
    chart->addAxis(axisX, Qt::AlignBottom);
    chart->addAxis(axisY, Qt::AlignLeft);
    for (QLineSeries *s : m_mcSeries) {
        s->attachAxis(axisX);
        s->attachAxis(axisY);
    }

    auto *chartView = new QChartView(chart, m_mcCard);
    chartView->setObjectName(QStringLiteral("mcChart"));
    // 曲线固定 250（无 chart title，绘图区约 200px），剩余纵向空间全给 8 行统计表
    chartView->setFixedHeight(250);
    chartView->setRenderHint(QPainter::Antialiasing);
    // 视图侧优化：不保存/恢复 painter 状态，省掉每次重绘的栈式状态来回；
    // 更新模式保持 QtCharts 默认的整块重绘（Minimal 模式在整条曲线滚动时反而会留残影）
    chartView->setOptimizationFlags(QGraphicsView::DontSavePainterState
                                    | QGraphicsView::DontAdjustForAntialiasing);
    m_mcChartView = chartView;

    // --- 第三行：8 通道统计表 ---
    m_mcTable = new QTableWidget(MultiChannelProcessor::kChannels, 8, m_mcCard);
    m_mcTable->setObjectName(QStringLiteral("mcTable"));
    m_mcTable->setVerticalHeaderLabels({
        QStringLiteral("CH0"), QStringLiteral("CH1"), QStringLiteral("CH2"), QStringLiteral("CH3"),
        QStringLiteral("CH4"), QStringLiteral("CH5"), QStringLiteral("CH6"), QStringLiteral("CH7")});
    m_mcTable->setHorizontalHeaderLabels({
        QStringLiteral("当前"), QStringLiteral("均值"), QStringLiteral("峰值"), QStringLiteral("最小"),
        QStringLiteral("差分"), QStringLiteral("lux"), QStringLiteral("接受"), QStringLiteral("过滤")});
    m_mcTable->horizontalHeader()->setSectionResizeMode(QHeaderView::Stretch);
    m_mcTable->verticalHeader()->setSectionResizeMode(QHeaderView::Fixed);
    m_mcTable->verticalHeader()->setDefaultSectionSize(28);   // 8 行 × 28 + 表头 ≈ 264
    m_mcTable->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_mcTable->setSelectionMode(QAbstractItemView::NoSelection);
    // 不再限高：8 通道一次全显示，纵向滚动条常关（行数固定就 8 行）
    m_mcTable->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_mcTable->setMinimumHeight(264);
    for (int r = 0; r < m_mcTable->rowCount(); ++r)
        for (int c = 0; c < m_mcTable->columnCount(); ++c)
            m_mcTable->setItem(r, c, new QTableWidgetItem(QStringLiteral("--")));
    refreshMultiTable();

    m_mcStatus = new QLabel(m_mcCard);
    m_mcStatus->setObjectName(QStringLiteral("mcStatus"));

    auto *col = new QVBoxLayout(m_mcCard);
    col->setSpacing(6);
    col->addLayout(ctrl);
    col->addWidget(chartView);          // 曲线固定 150~190
    col->addWidget(m_mcTable, 1);       // 表格吃掉剩余高度，8 行一次全显示
    col->addWidget(m_mcStatus);
    m_mcCard->setToolTip(QStringLiteral(
        "报文 AO,<ch>,<val>; · 分号分隔，一包可含多帧 · 范围校验 0~4095 + 死区过滤 · 加工后入库 multich_log"));

    // mainLayout 顶层：0=标题 1=设备卡 2=MQTT卡 3=Modbus卡 4=波形卡 → 插在波形前
    ui->mainLayout->insertWidget(4, m_mcCard);

    // 统计表 1s 刷一次，别每帧刷 UI（8 通道高频时 UI 会成为瓶颈）
    m_mcRefreshTimer = new QTimer(this);
    m_mcRefreshTimer->setInterval(1000);
    connect(m_mcRefreshTimer, &QTimer::timeout, this, [this]() {
        refreshMultiTable();
        updateMultiLabel();
    });

    updateMultiLabel();
}

void MainWindow::on_udpButton_clicked()
{
    if (m_pipe->isRunning()) {
        m_pipe->stop();
        m_mcRefreshTimer->stop();
        return;                                   // stopped 信号里收尾 UI
    }

    // 并发管线：RX 线程绑定 + 起 N 个 worker（每通道一个私有 processor）
    const quint16 port = m_pipe->start(
        static_cast<quint16>(m_mcPort->value()),
        m_mcDeadzone->value(), m_mcWindow->value(), m_mcLuxScale->value(), true, 8);
    if (port == 0)
        return;                                   // pipelineError 已提示
}

void MainWindow::onPipelineStarted(quint16 port)
{
    // 新一轮采集：清掉上一轮的缓冲，避免旧时标把新时间窗拖到左边
    for (int ch = 0; ch < 8; ++ch) {
        m_mcBuf[ch].clear();
        m_dirtyMc[ch] = false;
        m_mcDrawnTs[ch] = 0;
        if (ch < m_mcSeries.size())
            m_mcSeries[ch]->clear();
    }
    m_mcDrawnOrigin = -1;
    m_mcRefreshTimer->start();
    m_udpButton->setText(QStringLiteral("停止采集"));
    if (m_sourceIndex == 4)                     // UDP 数据源：胶囊同步为"采集中"
        setConnectionUi(true, QStringLiteral("UDP :%1").arg(port));
    ui->statusbar->showMessage(
        QStringLiteral("SEQ 并发采集已启动 · 0.0.0.0:%1 · RX线程+8 worker").arg(port), 4000);
    updateMultiLabel();
}

void MainWindow::onPipelineStopped()
{
    flushMultiDb();                             // 停机即落盘，别等 500ms 定时器
    m_mcRefreshTimer->stop();
    for (int i = 0; i < 8; ++i) m_hasResult[i] = false;
    refreshMultiTable();
    m_udpButton->setText(QStringLiteral("启动采集"));
    if (m_sourceIndex == 4)                     // UDP 数据源：胶囊回"未启动"
        setConnectionUi(false, QStringLiteral("UDP 未启动"));
    updateMultiLabel();
}

void MainWindow::onPipelineResult(const UdpChannelResult &r)
{
    // 主线程：worker 已完成死区/统计/lux 加工，这里只做入库入队 + 写环形缓冲。
    // 注意这里不碰 QLineSeries / QValueAxis —— 那是 30Hz 重绘定时器的事。
    if (r.ch < 0 || r.ch >= 8)
        return;
    m_latestResult[r.ch] = r;                 // 缓存给统计表
    m_hasResult[r.ch] = true;

    insertMultiRecord(r.ch, r.raw, r.stats);  // 只是攒进队列，500ms 后批量提交

    m_mcBuf[r.ch].push(r.ts, double(r.raw));  // X 轴用报文统一时标 ts（毫秒）
    m_dirtyMc[r.ch] = true;
    ++m_samplesIn;
    ++m_samplesTotal;
}

void MainWindow::onPipelineError(const QString &why)
{
    ui->statusbar->showMessage(why, 3000);
}

void MainWindow::onUdpChannelData(int ch, qint64 value)
{
    // 兼容旧路径（单线程接收器，GUI 不再走这里；留作回退/对照）
    Q_UNUSED(ch); Q_UNUSED(value);
}

void MainWindow::onUdpBadData(const QString &why)
{
    ui->statusbar->showMessage(why, 3000);
}

void MainWindow::insertMultiRecord(int ch, qint64 value,
                                   const MultiChannelProcessor::ChannelStats &st)
{
    // 只入队，不落盘：原来每帧一次 prepare() + exec()，8 通道高频时
    // 光 SQL 语句编译就能把主线程吃掉几十毫秒；改成排队 + 单事务 execBatch。
    if (m_dbPending.size() >= 20000)          // 兜底：极端情况下不让内存无限涨
        return;
    m_dbPending.append(QVariantList{
        QDateTime::currentDateTime().toString(Qt::ISODateWithMs),
        ch, value, st.mean, st.peak, st.minimum, st.diff, st.lux });
}

void MainWindow::flushMultiDb()
{
    if (m_dbPending.isEmpty())
        return;
    QSqlDatabase db = QSqlDatabase::database();
    if (!db.isOpen()) {
        m_dbPending.clear();
        return;
    }

    // 列式绑定 + execBatch：一条预编译语句 + 一个事务提交整批
    QVariantList ts, ch, value, mean, peak, minv, diff, lux;
    ts.reserve(m_dbPending.size());
    ch.reserve(m_dbPending.size());
    value.reserve(m_dbPending.size());
    mean.reserve(m_dbPending.size());
    peak.reserve(m_dbPending.size());
    minv.reserve(m_dbPending.size());
    diff.reserve(m_dbPending.size());
    lux.reserve(m_dbPending.size());
    for (const QVariantList &row : m_dbPending) {
        ts.append(row.at(0));
        ch.append(row.at(1));
        value.append(row.at(2));
        mean.append(row.at(3));
        peak.append(row.at(4));
        minv.append(row.at(5));
        diff.append(row.at(6));
        lux.append(row.at(7));
    }

    const bool inTx = db.transaction();
    QSqlQuery q(db);
    q.prepare(QStringLiteral(
        "INSERT INTO multich_log (ts, ch, value, mean, peak, minv, diff, lux) "
        "VALUES (?,?,?,?,?,?,?,?)"));
    q.addBindValue(ts);
    q.addBindValue(ch);
    q.addBindValue(value);
    q.addBindValue(mean);
    q.addBindValue(peak);
    q.addBindValue(minv);
    q.addBindValue(diff);
    q.addBindValue(lux);
    if (!q.execBatch()) {
        ui->statusbar->showMessage(QStringLiteral("多通道批量入库失败：%1").arg(q.lastError().text()), 5000);
        if (inTx)
            db.rollback();
    } else if (inTx) {
        db.commit();
    }
    m_dbPending.clear();
}

void MainWindow::refreshMultiTable()
{
    if (!m_mcTable) return;
    for (int ch = 0; ch < MultiChannelProcessor::kChannels; ++ch) {
        auto set = [this, ch](int col, const QString &v) {
            if (QTableWidgetItem *it = m_mcTable->item(ch, col))
                it->setText(v);
        };
        // 优先读并发管线 worker 的最新加工结果；未收到则回退旧 processor
        if (!m_hasResult[ch]) {
            const auto stOld = m_mc->stats(ch);
            if (!stOld.valid) {
                for (int c = 0; c < 8; ++c) set(c, QStringLiteral("--"));
                continue;
            }
            set(0, QString::number(stOld.current));
            set(1, QString::number(stOld.mean, 'f', 1));
            set(2, QString::number(stOld.peak));
            set(3, QString::number(stOld.minimum));
            set(4, QString::number(stOld.diff));
            set(5, QString::number(stOld.lux, 'f', 0));
            set(6, QString::number(stOld.accepted));
            set(7, QString::number(stOld.filtered));
            continue;
        }
        const auto st = m_latestResult[ch].stats;
        set(0, QString::number(st.current));
        set(1, QString::number(st.mean, 'f', 1));
        set(2, QString::number(st.peak));
        set(3, QString::number(st.minimum));
        set(4, QString::number(st.diff));
        set(5, QString::number(st.lux, 'f', 0));
        set(6, QString::number(st.accepted));
        set(7, QString::number(st.filtered));
    }
}


void MainWindow::on_exportMultiButton_clicked()
{
    const QString path = QFileDialog::getSaveFileName(
        this, QStringLiteral("导出多通道数据"),
        QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd_hhmmss")) + QStringLiteral("_multi.csv"),
        QStringLiteral("CSV 文件 (*.csv)"));
    if (path.isEmpty()) return;

    flushMultiDb();                             // 先把攒着的行落盘，否则导出会少最后半秒
    QSqlDatabase db = QSqlDatabase::database();
    if (!db.isOpen()) {
        ui->statusbar->showMessage(QStringLiteral("数据库未打开"), 3000);
        return;
    }
    QSqlQuery q(db);
    if (!q.exec(QStringLiteral("SELECT ts,ch,value,mean,peak,minv,diff,lux FROM multich_log ORDER BY id"))) {
        ui->statusbar->showMessage(QStringLiteral("查询失败：%1").arg(q.lastError().text()), 5000);
        return;
    }
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Text)) {
        ui->statusbar->showMessage(QStringLiteral("无法创建文件：%1").arg(f.errorString()), 5000);
        return;
    }
    QTextStream out(&f);
    out.setEncoding(QStringConverter::Utf8);
    out.setGenerateByteOrderMark(true);
    out << QStringLiteral("时间,通道,原始值,均值,峰值,最小,差分,lux\n");
    qint64 rows = 0;
    while (q.next()) {
        for (int c = 0; c < 8; ++c) {
            out << q.value(c).toString();
            if (c < 7) out << ',';
        }
        out << '\n';
        ++rows;
    }
    f.close();
    ui->statusbar->showMessage(QStringLiteral("已导出 %1 条多通道记录 → %2").arg(rows).arg(path), 5000);
}

void MainWindow::updateMultiLabel()
{
    if (!m_mcStatus) return;
    const auto st = m_pipe->status();
    m_mcStatus->setText(QStringLiteral(
        "%1 · :%2 · 收包%3 帧%4 · 坏%5 · 丢%6 乱%7 重%8 · 加工%9 溢%10")
        .arg(st.running ? QStringLiteral("采集中") : QStringLiteral("已停止"))
        .arg(st.running ? QString::number(st.port) : QStringLiteral("--"))
        .arg(st.frames)
        .arg(st.fields)
        .arg(st.bad)
        .arg(st.lost)
        .arg(st.outOfOrder)
        .arg(st.duplicate)
        .arg(st.processed)
        .arg(st.dropped));
}

// ==================== UDP 多端口光敏采集（每端口 1 通道） ====================
//
// 与「UDP 多通道」的关系：处理链路同构（RX 线程 → 每路一条 SPSC → worker 池 →
// 主线程），区别只在分流键 —— 那边是一个 socket 按报文 ch 分 8 路，这边是 N 个
// socket、端口号本身就是通道号。所以显示上只保留波形图：每端口一条曲线，
// N 路共享同一时基（发送端用同一个毫秒时钟打 ts），不需要统计表。

void MainWindow::initMultiPortCard()
{
    m_mpCard = new QGroupBox(QStringLiteral("多端口光敏采集 · UDP（每端口 1 通道）"), this);

    auto *ctrl = new QHBoxLayout();
    ctrl->setSpacing(6);
    ctrl->addWidget(new QLabel(QStringLiteral("起始端口"), m_mpCard));
    m_mpBasePort = new QSpinBox(m_mpCard);
    m_mpBasePort->setObjectName(QStringLiteral("mpBasePort"));
    m_mpBasePort->setRange(1024, 65500);
    m_mpBasePort->setValue(9001);
    m_mpBasePort->setToolTip(QStringLiteral("AOSimulator 多端口推流的目标端口从这里开始"));
    ctrl->addWidget(m_mpBasePort);

    ctrl->addWidget(new QLabel(QStringLiteral("端口数"), m_mpCard));
    m_mpCount = new QSpinBox(m_mpCard);
    m_mpCount->setObjectName(QStringLiteral("mpPortCount"));
    m_mpCount->setRange(1, UdpPortPipeline::kMaxPorts);
    m_mpCount->setValue(10);                       // 默认 9001~9010
    m_mpCount->setSuffix(QStringLiteral(" 个"));
    m_mpCount->setToolTip(QStringLiteral("从起始端口起连续绑这么多个端口，每个端口一路数据"));
    ctrl->addWidget(m_mpCount);

    ctrl->addWidget(new QLabel(QStringLiteral("死区"), m_mpCard));
    m_mpDeadzone = new QSpinBox(m_mpCard);
    m_mpDeadzone->setObjectName(QStringLiteral("mpDeadzone"));
    m_mpDeadzone->setRange(0, 4095);
    m_mpDeadzone->setValue(8);
    ctrl->addWidget(m_mpDeadzone);

    ctrl->addWidget(new QLabel(QStringLiteral("窗口"), m_mpCard));
    m_mpWindow = new QSpinBox(m_mpCard);
    m_mpWindow->setObjectName(QStringLiteral("mpWindow"));
    m_mpWindow->setRange(2, 512);
    m_mpWindow->setValue(64);
    ctrl->addWidget(m_mpWindow);

    m_mpButton = new QPushButton(QStringLiteral("启动采集"), m_mpCard);
    m_mpButton->setObjectName(QStringLiteral("mpButton"));
    connect(m_mpButton, &QPushButton::clicked, this, &MainWindow::on_mpButton_clicked);
    ctrl->addWidget(m_mpButton);

    auto *exportBtn = new QPushButton(QStringLiteral("导出端口 CSV"), m_mpCard);
    exportBtn->setObjectName(QStringLiteral("exportPortButton"));
    connect(exportBtn, &QPushButton::clicked, this, &MainWindow::on_exportPortButton_clicked);
    ctrl->addWidget(exportBtn);
    ctrl->addStretch(1);

    // ---- 波形区（只有波形，没有统计表）----
    m_mpChart = new QChart();
    m_mpChart->legend()->setVisible(false);         // 还没建曲线（启动采集时才按端口数建）
    m_mpChart->legend()->setAlignment(Qt::AlignBottom);
    m_mpChart->legend()->setLabelColor(QColor(0x7f, 0x92, 0xb4));
    m_mpChart->legend()->setFont(QFont(QStringLiteral("Consolas"), 8));
    m_mpChart->setAnimationOptions(QChart::NoAnimation);
    m_mpChart->setBackgroundVisible(false);

    auto *axisX = new QValueAxis(m_mpChart);
    axisX->setRange(0, 12);                        // 12s 时间窗（相对窗口左端）
    axisX->setTickCount(7);
    axisX->setLabelFormat(QStringLiteral("%.0f s"));
    axisX->setLabelsColor(QColor(0x7f, 0x92, 0xb4));
    axisX->setLabelsFont(QFont(QStringLiteral("Consolas"), 8));
    axisX->setGridLineVisible(false);
    m_mpAxisX = axisX;

    auto *axisY = new QValueAxis(m_mpChart);
    axisY->setRange(0, 4095);
    axisY->setLabelFormat(QStringLiteral("%d"));
    axisY->setTitleText(QStringLiteral("AO"));
    m_mpChart->addAxis(axisX, Qt::AlignBottom);
    m_mpChart->addAxis(axisY, Qt::AlignLeft);

    m_mpChartView = new QChartView(m_mpChart, m_mpCard);
    m_mpChartView->setObjectName(QStringLiteral("mpChart"));
    m_mpChartView->setRenderHint(QPainter::Antialiasing);
    // 与多通道卡片相同的两个优化标志；MinimalViewportUpdate 滚动时会留残影，不加
    m_mpChartView->setOptimizationFlags(QGraphicsView::DontSavePainterState
                                        | QGraphicsView::DontAdjustForAntialiasing);
    m_mpChartView->setMinimumHeight(260);

    m_mpStatus = new QLabel(m_mpCard);
    m_mpStatus->setObjectName(QStringLiteral("mpStatus"));
    m_mpStatus->setWordWrap(true);

    auto *col = new QVBoxLayout(m_mpCard);
    col->setSpacing(6);
    col->addLayout(ctrl);
    col->addWidget(m_mpChartView, 1);               // 没有表格，曲线吃掉整个剩余高度
    col->addWidget(m_mpStatus);
    m_mpCard->setToolTip(QStringLiteral(
        "每个端口一条独立 SEQ 二进制流（ch 恒 0，端口号即通道号）· 端口各自一份序号校验 · "
        "加工后入库 port_log"));

    // mainLayout：0=标题 1=设备卡 2=MQTT 3=Modbus 4=多通道卡 → 插在多通道之后、波形之前
    ui->mainLayout->insertWidget(5, m_mpCard);

    // 状态行 1s 刷一次（10 路高频时别每帧 setText）
    m_mpLabelTimer = new QTimer(this);
    m_mpLabelTimer->setInterval(1000);
    connect(m_mpLabelTimer, &QTimer::timeout, this, &MainWindow::updatePortLabel);
    updatePortLabel();
}

// ---------- TCP 采集网关（Linux epoll 服务：REST + SSE，按 device_id 分线）----------

void MainWindow::initGatewayCard()
{
    m_gwCard = new QGroupBox(QStringLiteral("采集网关 · epoll / REST（几十台设备长连接）"), this);

    auto *ctrl = new QHBoxLayout();
    ctrl->setSpacing(6);
    ctrl->addWidget(new QLabel(QStringLiteral("网关地址"), m_gwCard));
    m_gwHost = new QLineEdit(QStringLiteral("192.168.5.50"), m_gwCard);
    m_gwHost->setObjectName(QStringLiteral("gwHost"));
    m_gwHost->setFixedWidth(150);
    m_gwHost->setToolTip(QStringLiteral("跑 ao-gateway 的 Linux 主机 IP"));
    ctrl->addWidget(m_gwHost);

    ctrl->addWidget(new QLabel(QStringLiteral("HTTP 端口"), m_gwCard));
    m_gwPort = new QSpinBox(m_gwCard);
    m_gwPort->setObjectName(QStringLiteral("gwPort"));
    m_gwPort->setRange(1, 65535);
    m_gwPort->setValue(8080);
    ctrl->addWidget(m_gwPort);

    m_gwButton = new QPushButton(QStringLiteral("连接网关"), m_gwCard);
    m_gwButton->setObjectName(QStringLiteral("gwButton"));
    connect(m_gwButton, &QPushButton::clicked, this, &MainWindow::on_gwButton_clicked);
    ctrl->addWidget(m_gwButton);
    ctrl->addStretch(1);

    m_gwChart = new QChart();
    m_gwChart->legend()->setVisible(true);
    m_gwChart->legend()->setAlignment(Qt::AlignBottom);
    m_gwChart->legend()->setLabelColor(QColor(0x7f, 0x92, 0xb4));
    m_gwChart->legend()->setFont(QFont(QStringLiteral("Consolas"), 8));
    m_gwChart->setAnimationOptions(QChart::NoAnimation);
    m_gwChart->setBackgroundVisible(false);

    m_gwAxisX = new QValueAxis(m_gwChart);
    m_gwAxisX->setRange(0, 12);
    m_gwAxisX->setTickCount(7);
    m_gwAxisX->setLabelFormat(QStringLiteral("%.0f s"));
    m_gwAxisX->setLabelsColor(QColor(0x7f, 0x92, 0xb4));
    m_gwAxisX->setLabelsFont(QFont(QStringLiteral("Consolas"), 8));
    m_gwAxisX->setGridLineVisible(false);

    m_gwAxisY = new QValueAxis(m_gwChart);
    m_gwAxisY->setRange(0, 4095);
    m_gwAxisY->setLabelFormat(QStringLiteral("%d"));
    m_gwAxisY->setTitleText(QStringLiteral("AO"));
    m_gwChart->addAxis(m_gwAxisX, Qt::AlignBottom);
    m_gwChart->addAxis(m_gwAxisY, Qt::AlignLeft);

    m_gwChartView = new QChartView(m_gwChart, m_gwCard);
    m_gwChartView->setObjectName(QStringLiteral("gwChart"));
    m_gwChartView->setRenderHint(QPainter::Antialiasing);
    m_gwChartView->setOptimizationFlags(QGraphicsView::DontSavePainterState
                                        | QGraphicsView::DontAdjustForAntialiasing);
    m_gwChartView->setMinimumHeight(260);

    m_gwStatus = new QLabel(m_gwCard);
    m_gwStatus->setObjectName(QStringLiteral("gwStatus"));
    m_gwStatus->setWordWrap(true);

    auto *col = new QVBoxLayout(m_gwCard);
    col->setSpacing(6);
    col->addLayout(ctrl);
    col->addWidget(m_gwChartView, 1);
    col->addWidget(m_gwStatus);
    m_gwCard->setToolTip(QStringLiteral(
        "Linux 侧 ao-gateway：epoll ET + 非阻塞长连接 → 每设备独立环形缓冲 → "
        "固定线程池 → SQLite WAL 批量事务；/api/status 走缓存，/api/history 按天分库"));

    ui->mainLayout->insertWidget(6, m_gwCard);

    m_gwLabelTimer = new QTimer(this);
    m_gwLabelTimer->setInterval(1000);
    connect(m_gwLabelTimer, &QTimer::timeout, this, &MainWindow::updateGatewayLabel);
    updateGatewayLabel();
}

void MainWindow::on_gwButton_clicked()
{
    if (m_gw->isConnected()) {
        m_gw->disconnectFromHost();
        return;
    }
    m_gwLastStatus = QJsonObject();
    m_gw->connectTo(m_gwHost->text(), static_cast<quint16>(m_gwPort->value()));
    m_gwButton->setText(QStringLiteral("断开网关"));
    updateGatewayLabel();
    ui->statusbar->showMessage(QStringLiteral("正在连接采集网关 %1:%2...")
                                   .arg(m_gwHost->text()).arg(m_gwPort->value()), 3000);
}

void MainWindow::onGatewaySample(int deviceId, qint64 ts, int val, bool alert)
{
    if (!m_gwBuf.contains(deviceId)) {
        auto *s = new QLineSeries(m_gwChart);
        s->setName(QStringLiteral("%1").arg(deviceId));
        s->setColor(QColor::fromHsv((deviceId * 67) % 360, 210, 225));
        s->setPen(QPen(s->color(), 1.5));
        m_gwChart->addSeries(s);
        // QChart 不会给"后加的 series"自动挂坐标轴，必须显式 attach，否则数据进了
        // 曲线也不画（图例有名字、画面空白就是这件事）
        s->attachAxis(m_gwAxisX);
        s->attachAxis(m_gwAxisY);
        m_gwChart->legend()->setVisible(true);
        m_gwSeries.insert(deviceId, s);
        m_gwBuf.insert(deviceId, SeriesBuffer{ 8192 });
    }
    const qint64 v = qBound<qint64>(qint64(0), qint64(val), qint64(4095));
    m_gwBuf[deviceId].push(ts, static_cast<float>(v));
    m_samplesIn += 1;
    m_samplesTotal += 1;
    m_gwDirty = true;
    Q_UNUSED(alert);      // 告警详情在网关 /api/alerts 里，这里只画波形
}

namespace {
// /api/status 的 connections 是 TCP 连接条数，不是设备数；
// 在线设备数要看 devices[] 里 online==1 的槽位。
int gatewayOnlineDevices(const QJsonObject &obj)
{
    int n = 0;
    for (const QJsonValue &v : obj.value(QStringLiteral("devices")).toArray()) {
        if (v.toObject().value(QStringLiteral("online")).toInt() != 0)
            ++n;
    }
    return n;
}
} // namespace

void MainWindow::onGatewayStatus(const QJsonObject &obj)
{
    m_gwLastStatus = obj;
    m_gwLabelTimer->start();
    if (m_sourceIndex == 6)
        setConnectionUi(true, QStringLiteral("网关 在线%1/共%2")
                                  .arg(gatewayOnlineDevices(obj))
                                  .arg(obj.value(QStringLiteral("devices")).toArray().size()));
    updateGatewayLabel();
}

void MainWindow::onGatewayDisconnected()
{
    m_gwButton->setText(QStringLiteral("连接网关"));
    m_gwLabelTimer->stop();
    if (m_sourceIndex == 6)
        setConnectionUi(false, QStringLiteral("TCP 网关 未连接"));
    updateGatewayLabel();
}

void MainWindow::onGatewayError(const QString &why)
{
    ui->statusbar->showMessage(QStringLiteral("网关连接异常：%1").arg(why), 4000);
}

void MainWindow::updateGatewayLabel()
{
    if (!m_gwStatus) return;
    if (!m_gw->isConnected()) {
        m_gwStatus->setText(QStringLiteral("未连接 · 下位机用 27B 帧连网关 TCP:9100，"
                                           "上位机连 REST/SSE :8080"));
        return;
    }
    const QJsonObject db = m_gwLastStatus.value(QStringLiteral("db")).toObject();
    const QJsonObject pend = m_gwLastStatus.value(QStringLiteral("pending")).toObject();
    m_gwStatus->setText(QStringLiteral(
        "在线 %1/共 %2 台 · 连接 %3 条 · 帧 %4 · 处理 %5 · 入库 %6（%7 批） · 队列 工作%8/入库%9 · "
        "背压落盘 %10 · 回放 %11 · 坏帧 %12")
        .arg(gatewayOnlineDevices(m_gwLastStatus))
        .arg(m_gwLastStatus.value(QStringLiteral("devices")).toArray().size())
        .arg(m_gwLastStatus.value(QStringLiteral("connections")).toInt())
        .arg(m_gwLastStatus.value(QStringLiteral("frames")).toVariant().toLongLong())
        .arg(m_gwLastStatus.value(QStringLiteral("processed")).toVariant().toLongLong())
        .arg(db.value(QStringLiteral("rows")).toVariant().toLongLong())
        .arg(db.value(QStringLiteral("batches")).toVariant().toLongLong())
        .arg(pend.value(QStringLiteral("worker")).toVariant().toLongLong())
        .arg(pend.value(QStringLiteral("db")).toVariant().toLongLong())
        .arg(db.value(QStringLiteral("spill_records")).toVariant().toLongLong())
        .arg(db.value(QStringLiteral("spill_replays")).toVariant().toLongLong())
        .arg(m_gwLastStatus.value(QStringLiteral("bad_frames")).toVariant().toLongLong()));
}

void MainWindow::rebuildPortSeries(int portCount, quint16 basePort)
{
    if (!m_mpChart)
        return;

    for (QLineSeries *s : m_mpSeries) {
        m_mpChart->removeSeries(s);
        delete s;
    }
    m_mpSeries.clear();
    m_mpBuf.clear();
    m_mpPorts.clear();
    m_mpDirty.clear();
    m_mpDrawnTs.clear();

    // 10 路以上要保证颜色可分辨：前 8 个沿用多通道卡片的配色，之后补深绿/棕
    static const QColor kPal[16] = {
        QColor(0x38,0xbd,0xf8), QColor(0xff,0x6b,0x6b), QColor(0x4d,0xe0,0x9a),
        QColor(0xff,0xc1,0x07), QColor(0xb3,0x88,0xff), QColor(0xff,0x8a,0x3d),
        QColor(0x26,0xc6,0xda), QColor(0xf4,0x72,0xa0), QColor(0x9c,0xdc,0x14),
        QColor(0xc8,0x8a,0x4b), QColor(0x00,0xbf,0xa5), QColor(0xe8,0x7a,0x9c),
        QColor(0x7c,0x9c,0xff), QColor(0xd4,0x4d,0x8f), QColor(0x6e,0xd1,0x6e),
        QColor(0xb0,0xa0,0x60)
    };

    QValueAxis *axisY = qobject_cast<QValueAxis *>(m_mpChart->axes(Qt::Vertical).value(0));
    for (int i = 0; i < portCount; ++i) {
        const quint16 port = quint16(basePort + quint32(i));
        auto *s = new QLineSeries(m_mpChart);
        s->setName(QString::number(port));          // 图例直接用端口号
        s->setPen(QPen(kPal[i % 16], 2));
        m_mpChart->addSeries(s);
        s->attachAxis(m_mpAxisX);
        if (axisY)
            s->attachAxis(axisY);
        m_mpSeries.append(s);
        m_mpBuf.append(SeriesBuffer(8192));
        m_mpPorts.append(port);
        m_mpDirty.append(false);
        m_mpDrawnTs.append(0);
    }
    m_mpDrawnOrigin = -1;
    if (!m_mpSeries.isEmpty())
        m_mpChart->legend()->setVisible(true);      // 有曲线才显示图例（图例即端口号）
}

void MainWindow::on_mpButton_clicked()
{
    if (m_portPipe->isRunning()) {
        m_portPipe->stop();
        m_mpLabelTimer->stop();
        return;                                   // stopped 信号里收尾 UI
    }

    const quint16 base = static_cast<quint16>(m_mpBasePort->value());
    const int n = m_mpCount->value();
    rebuildPortSeries(n, base);                   // 端口数可改：曲线/缓冲按当前设置重建

    const int bound = m_portPipe->start(base, n, m_mpDeadzone->value(),
                                        m_mpWindow->value(), 10000.0, true);
    if (bound == 0)
        return;                                   // pipelineError 已提示
}

void MainWindow::onPortStarted(quint16 basePort, int portsBound)
{
    for (int i = 0; i < m_mpBuf.size(); ++i) {
        m_mpBuf[i].clear();
        m_mpDirty[i] = false;
        m_mpDrawnTs[i] = 0;
        if (i < m_mpSeries.size())
            m_mpSeries[i]->clear();
    }
    m_mpDrawnOrigin = -1;
    m_mpLabelTimer->start();
    m_mpButton->setText(QStringLiteral("停止采集"));
    if (m_sourceIndex == 5)                       // 胶囊同步为"采集中"
        setConnectionUi(true, QStringLiteral("UDP %1~%2")
                                .arg(basePort)
                                .arg(quint32(basePort) + quint32(portsBound) - 1u));
    ui->statusbar->showMessage(
        QStringLiteral("UDP 多端口采集已启动 · %1 个端口（:%2 起）· RX线程 + %1 worker")
            .arg(portsBound).arg(basePort), 4000);
    updatePortLabel();
}

void MainWindow::onPortStopped()
{
    flushPortDb();                                // 停机即落盘
    m_mpLabelTimer->stop();
    m_mpButton->setText(QStringLiteral("启动采集"));
    if (m_sourceIndex == 5)
        setConnectionUi(false, QStringLiteral("UDP 多端口 未启动"));
    updatePortLabel();
}

void MainWindow::onPortResult(const UdpPortResult &r)
{
    // 主线程：只入队 + 写该端口的环形缓冲，不碰 QLineSeries（30Hz 定时器统一画）
    if (r.index < 0 || r.index >= m_mpBuf.size())
        return;
    insertPortRecord(r.port, r.raw, r.stats);
    m_mpBuf[r.index].push(r.ts, double(r.raw));
    m_mpDirty[r.index] = true;
    ++m_samplesIn;
    ++m_samplesTotal;
}

void MainWindow::insertPortRecord(quint16 port, qint64 value,
                                  const MultiChannelProcessor::ChannelStats &st)
{
    if (m_portPending.size() >= 20000)            // 兜底：不让内存无限涨
        return;
    m_portPending.append(QVariantList{
        QDateTime::currentDateTime().toString(Qt::ISODateWithMs),
        int(port), value, st.mean, st.peak, st.minimum, st.diff, st.lux });
}

void MainWindow::flushPortDb()
{
    if (m_portPending.isEmpty())
        return;
    QSqlDatabase db = QSqlDatabase::database();
    if (!db.isOpen()) {
        m_portPending.clear();
        return;
    }

    QVariantList ts, port, value, mean, peak, minv, diff, lux;
    const int n = m_portPending.size();
    ts.reserve(n); port.reserve(n); value.reserve(n); mean.reserve(n);
    peak.reserve(n); minv.reserve(n); diff.reserve(n); lux.reserve(n);
    for (const QVariantList &row : m_portPending) {
        ts.append(row.at(0));
        port.append(row.at(1));
        value.append(row.at(2));
        mean.append(row.at(3));
        peak.append(row.at(4));
        minv.append(row.at(5));
        diff.append(row.at(6));
        lux.append(row.at(7));
    }

    const bool inTx = db.transaction();
    QSqlQuery q(db);
    q.prepare(QStringLiteral(
        "INSERT INTO port_log (ts, port, value, mean, peak, minv, diff, lux) "
        "VALUES (?,?,?,?,?,?,?,?)"));
    q.addBindValue(ts);
    q.addBindValue(port);
    q.addBindValue(value);
    q.addBindValue(mean);
    q.addBindValue(peak);
    q.addBindValue(minv);
    q.addBindValue(diff);
    q.addBindValue(lux);
    if (!q.execBatch()) {
        ui->statusbar->showMessage(QStringLiteral("多端口批量入库失败：%1").arg(q.lastError().text()), 5000);
        if (inTx)
            db.rollback();
    } else if (inTx) {
        db.commit();
    }
    m_portPending.clear();
}

void MainWindow::updatePortLabel()
{
    if (!m_mpStatus)
        return;
    const auto st = m_portPipe->status();
    const QString range = st.portsBound > 0
        ? QStringLiteral(":%1~%2").arg(st.basePort)
              .arg(quint32(st.basePort) + quint32(st.portsBound) - 1u)
        : QStringLiteral("--");
    m_mpStatus->setText(QStringLiteral(
        "%1 · %2（%3/%4 端口）· 收包%5 帧%6 · 坏%7 · 丢%8 乱%9 重%10 · 加工%11 溢%12")
        .arg(st.running ? QStringLiteral("采集中") : QStringLiteral("已停止"))
        .arg(range)
        .arg(st.portsBound)
        .arg(st.portCount)
        .arg(st.frames)
        .arg(st.fields)
        .arg(st.bad)
        .arg(st.lost)
        .arg(st.outOfOrder)
        .arg(st.duplicate)
        .arg(st.processed)
        .arg(st.dropped));
}

void MainWindow::on_exportPortButton_clicked()
{
    const QString path = QFileDialog::getSaveFileName(
        this, QStringLiteral("导出多端口数据"),
        QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd_hhmmss")) + QStringLiteral("_ports.csv"),
        QStringLiteral("CSV 文件 (*.csv)"));
    if (path.isEmpty()) return;

    flushPortDb();
    QSqlDatabase db = QSqlDatabase::database();
    if (!db.isOpen()) {
        ui->statusbar->showMessage(QStringLiteral("数据库未打开"), 3000);
        return;
    }
    QSqlQuery q(db);
    if (!q.exec(QStringLiteral("SELECT ts,port,value,mean,peak,minv,diff,lux FROM port_log ORDER BY id"))) {
        ui->statusbar->showMessage(QStringLiteral("查询失败：%1").arg(q.lastError().text()), 5000);
        return;
    }
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Text)) {
        ui->statusbar->showMessage(QStringLiteral("无法创建文件：%1").arg(f.errorString()), 5000);
        return;
    }
    QTextStream out(&f);
    out.setEncoding(QStringConverter::Utf8);
    out.setGenerateByteOrderMark(true);
    out << QStringLiteral("时间,端口,原始值,均值,峰值,最小,差分,lux\n");
    qint64 rows = 0;
    while (q.next()) {
        for (int c = 0; c < 8; ++c) {
            out << q.value(c).toString();
            if (c < 7) out << ',';
        }
        out << '\n';
        ++rows;
    }
    f.close();
    ui->statusbar->showMessage(QStringLiteral("已导出 %1 条多端口记录 → %2").arg(rows).arg(path), 5000);
}

void MainWindow::updateModbusLabel()
{
    if (!m_modbusStatus)
        return;
    const QString link = m_serial->isOpen()
                             ? QStringLiteral("串口 %1").arg(m_serial->portName())
                             : (m_tcp->isConnected()
                                    ? QStringLiteral("TCP %1").arg(m_tcp->peer())
                                    : (mbLinkIsTcp(m_modbusMode) && m_modbusHost
                                           ? QStringLiteral("TCP %1:%2 未连接")
                                                 .arg(m_modbusHost->text().trimmed())
                                                 .arg(m_modbusPort->value())
                                           : QStringLiteral("串口未打开")));
    const QString proto = m_mbapMode ? QStringLiteral("TCP/MBAP") : QStringLiteral("RTU");
    m_modbusStatus->setText(
        QStringLiteral("%1 · %2 %3 · 地址 %4 寄存器 %5 · 正常 %6 · 异常/坏帧 %7 · 重发 %8 超时 %9 · 最近值 %10")
            .arg(m_pollTimer && m_pollTimer->isActive() ? QStringLiteral("轮询中")
                                                        : QStringLiteral("已停止"))
            .arg(link)
            .arg(proto)
            .arg(m_modbusAddr->value())
            .arg(m_modbusReg->value())
            .arg(m_pollFrames)
            .arg(m_pollErrors)
            .arg(m_pollResends)
            .arg(m_pollTimeouts)
            .arg(m_lastValue >= 0 ? ModbusRtuParser::formatValue(m_lastValue)
                                  : QStringLiteral("--")));
}

// ---------- 主动查询一帧 ----------

void MainWindow::on_searchButton_clicked()
{
    // Modbus 模式下"查询一次"= 发一帧 03 请求，响应到达后入一条库
    if (!m_serial->isOpen() && !m_tcp->isConnected()) {
        ui->statusbar->showMessage(QStringLiteral("串口/TCP 均未连接"), 3000);
        return;
    }
    m_pendingLog = true;
    sendModbusPoll();
    ui->statusbar->showMessage(QStringLiteral("已发送 03 请求，响应到达即入库"), 3000);
}

// 4 位定宽显示（12 位 ADC 最大 4095），像仪表一样零填充，位数变化时单位不会左右跳
// （实现挪进 ModbusRtuParser::formatValue，逻辑类可测）

// ---------- 收数据与切帧 ----------

void MainWindow::onReadyRead()
{
    m_parser->feed(m_serial->readAll());                // 缓冲、切帧都在 Parser 里
}

void MainWindow::onFrameParsed(qint64 value)
{
    // 联调开关：AO_MODBUS_DEBUG=1 时把每帧打到 stderr，无头模式也能验证链路
    if (qEnvironmentVariableIsSet("AO_MODBUS_DEBUG")) {
        fprintf(stderr, "[modbus] value=%lld\n", static_cast<long long>(value));
        fflush(stderr);
    }

    m_lastValue = value;
    ui->AONumber->setText(ModbusRtuParser::formatValue(value));

    // 仅"查询一次"请求的下一帧才入库 + 刷新 AONumber_2
    if (m_pendingLog) {
        m_pendingLog = false;
        insertRecord(value);
        ui->AONumber_2->setText(ModbusRtuParser::formatValue(value));
    }

    // ---- IoT 上行：每帧一条 MQTT 消息（离线时自动进缓存，重连补发）----
    if (m_mqtt) {
        QJsonObject obj;
        obj.insert(QStringLiteral("ts"),
                   QDateTime::currentDateTime().toString(Qt::ISODateWithMs));
        obj.insert(QStringLiteral("ao"), double(value));
        m_mqtt->publish(QStringLiteral("ao/gateway/light"),
                        QJsonDocument(obj).toJson(QJsonDocument::Compact), 1);
    }

    addSample(value);                                   // 同一份数据喂给两个波形控件
}

// ---------- 数据分发：两份波形吃同一份数据 ----------

void MainWindow::addSample(qint64 value)
{
    // 关键改动：这里只做两件事 —— 写环形缓冲、喂 OpenGL。
    // 不再 m_series->append()（每次 append 都动内部 QVector 并触发信号），
    // 也不再 removePoints(0,1)（O(n) 搬移）。采样频率再高，这条路径都是常数开销。
    m_singleBuf.push(m_pointCount++, value);
    m_dirtySingle = true;
    ++m_samplesIn;
    ++m_samplesTotal;

    // OpenGL 路线本来就是环形 VBO 增量上传，保持不变
    if (m_glWidget)
        m_glWidget->appendValue(value);
}

// ---------- 渲染：固定频率统一重绘（图表的唯一入口） ----------

void MainWindow::applyFilterSetting(int index)
{
    switch (index) {
    case 1: m_filter = { Decimate::FilterMode::MovingAverage, 10.0 };  break;
    case 2: m_filter = { Decimate::FilterMode::MovingAverage, 50.0 };  break;
    case 3: m_filter = { Decimate::FilterMode::Median, 10.0 };         break;
    case 4: m_filter = { Decimate::FilterMode::Median, 50.0 };         break;
    default: m_filter = Decimate::Filter{};                            break;
    }

    // 参数一变，三路曲线全部作废重画。UDP 那一路还要复位"窗口左端"游标，
    // 否则它按"没新数据且窗口没动"把通道跳过，看起来像滤波没生效。
    m_dirtySingle = true;
    m_dirtyMqtt   = true;
    for (int ch = 0; ch < 8; ++ch)
        m_dirtyMc[ch] = true;
    m_mcDrawnOrigin = -1;
    for (int i = 0; i < m_mpDirty.size(); ++i)
        m_mpDirty[i] = true;
    m_mpDrawnOrigin = -1;
    m_gwDirty = true;
    m_gwDrawnOrigin = -1;

    // OpenGL 那块是环形 VBO 直接上传原始点、不做滤波（它本来就是"原始信号"对照），
    // 开着滤波时把徽标写明，免得上面对比时被当成 bug
    if (ui->badgeGpu)
        ui->badgeGpu->setText(m_filter.enabled()
                                  ? QStringLiteral("GPU 着色器 · 原始点")
                                  : QStringLiteral("GPU 着色器"));
    redrawCharts();
}

int MainWindow::plotBudget(int fallback) const
{
    // 一个点对一到两个像素就够了，画超过像素数没有意义（屏幕上根本分不出来）
    const QWidget *v = nullptr;
    if (m_sourceIndex == 6 && m_gwChartView)
        v = m_gwChartView->viewport();
    else if (m_sourceIndex == 5 && m_mpChartView)
        v = m_mpChartView->viewport();
    else if (m_sourceIndex == 4 && m_mcChartView)
        v = m_mcChartView->viewport();
    else
        v = ui->chartArea->viewport();
    int w = v ? v->width() : 0;
    if (w <= 0)
        w = fallback;
    return qBound(120, w, 1600);
}

void MainWindow::redrawCharts()
{
    QElapsedTimer t;
    t.start();

    int drawn = 0;
    switch (m_sourceIndex) {
    case 2:  drawn = redrawMqtt();   break;   // MQTT：多设备分线
    case 4:  drawn = redrawMulti();  break;   // UDP：8 通道
    case 5:  drawn = redrawPorts();  break;   // UDP：多端口（每端口 1 通道）
    case 6:  drawn = redrawGateway();break;   // TCP 网关：按 device_id 分线
    default: drawn = redrawSingle(); break;   // 串口 / TCP / Modbus
    }

    ++m_redraws;
    if (drawn > 0)
        m_drawnPoints = drawn;
    m_redrawMs = double(t.nsecsElapsed()) / 1e6;

    // 500ms 一个统计窗口：采样率、重绘率、单次重绘耗时
    const qint64 ms = m_rateTimer.elapsed();
    if (ms >= 500) {
        m_sampleRate = double(m_samplesIn) * 1000.0 / double(ms);
        m_drawFps    = double(m_redraws) * 1000.0 / double(ms);
        m_samplesIn  = 0;
        m_redraws    = 0;
        m_rateTimer.restart();
        updatePerfLabel();
    }
}

int MainWindow::redrawSingle()
{
    if (!m_series || !m_dirtySingle)
        return 0;
    m_dirtySingle = false;

    // 单通道沿用"最近 300 个采样点"的语义（X 是采样序号，不是时间）
    const int   kWide = 300;
    const qint64 last = m_singleBuf.lastTs();
    QVector<QPointF> pts = Decimate::window(m_singleBuf, last - (kWide - 1), last,
                                            kWide, Decimate::Mode::MinMax,
                                            0.0, 1.0, m_filter);
    m_series->replace(pts);

    const qreal x0 = pts.isEmpty() ? qreal(last - kWide + 1) : pts.first().x();
    if (!qFuzzyCompare(m_axisX->min() + 1.0, x0 + 1.0) ||
        !qFuzzyCompare(m_axisX->max() + 1.0, x0 + kWide - 1 + 1.0)) {
        m_axisX->setRange(x0, x0 + kWide - 1);
    }
    if (m_axisX->labelsVisible())
        m_axisX->setLabelsVisible(false);
    return pts.size();
}

int MainWindow::redrawMqtt()
{
    if (m_mqttSeries.isEmpty() || !m_dirtyMqtt)
        return 0;
    m_dirtyMqtt = false;

    // 所有设备共享同一个时基：窗口右端用"最新一帧"的绝对时标
    qint64 newest = 0;
    for (auto it = m_mqttBuf.constBegin(); it != m_mqttBuf.constEnd(); ++it)
        newest = qMax(newest, it.value().lastTs());
    if (newest <= 0)
        return 0;

    const qint64 kWin = 12000;                       // 12s 时间窗
    const int budget = plotBudget(600);
    int drawn = 0;
    for (auto it = m_mqttSeries.constBegin(); it != m_mqttSeries.constEnd(); ++it) {
        QVector<QPointF> pts;
        const auto bit = m_mqttBuf.constFind(it.key());
        if (bit != m_mqttBuf.constEnd()) {
            // x 换成"相对窗口左端"的秒数：0~12，刻度好读。
            // 注意 xOffset 只用窗口左端，不要再叠加首帧基准（会整体平移出屏幕）
            pts = Decimate::window(bit.value(), newest - kWin, newest, budget,
                                   Decimate::Mode::MinMax,
                                   double(newest - kWin), 0.001, m_filter);
        }
        it.value()->replace(pts);
        drawn += pts.size();
    }

    // 固定 0~12s：多设备共用一条轴，窗口不足 12s 时也不会被拉伸
    if (!qFuzzyCompare(m_axisX->min() + 1.0, 1.0) ||
        !qFuzzyCompare(m_axisX->max() + 1.0, 13.0))
        m_axisX->setRange(0.0, 12.0);
    if (!m_axisX->labelsVisible())
        m_axisX->setLabelsVisible(true);
    return drawn;
}

int MainWindow::redrawMulti()
{
    if (m_mcSeries.isEmpty())
        return 0;

    // 8 通道共用一条时间窗：以"所有通道里最新的时标"为右端，
    // 这样某一路掉线时其它路不会被它的老时标拖住（旧实现各算各的，轴会来回跳）
    qint64 newest = 0;
    for (int ch = 0; ch < 8; ++ch)
        newest = qMax(newest, m_mcBuf[ch].lastTs());
    if (newest <= 0)
        return 0;

    const qint64 kWin = 12000;
    const int budget = plotBudget(400);
    const qint64 origin = newest - kWin;
    // 窗口左端在滑动：即使某一路没有新样本，它的 x 坐标（相对窗口左端）也变了，
    // 必须跟着重画，否则掉线的那一路会"粘"在原位置不动
    const bool windowMoved = (origin != m_mcDrawnOrigin);
    int drawn = 0;
    for (int ch = 0; ch < 8 && ch < m_mcSeries.size(); ++ch) {
        if (!m_dirtyMc[ch] && !windowMoved && m_mcDrawnTs[ch] == m_mcBuf[ch].lastTs())
            continue;                                // 这路没新数据、窗口也没动，不重画
        const QVector<QPointF> pts = Decimate::window(m_mcBuf[ch], origin, newest,
                                                     budget, Decimate::Mode::MinMax,
                                                     double(origin), 0.001, m_filter);
        m_mcSeries[ch]->replace(pts);
        m_mcDrawnTs[ch] = m_mcBuf[ch].lastTs();
        m_dirtyMc[ch] = false;
        drawn += pts.size();
    }
    m_mcDrawnOrigin = origin;
    if (m_mcAxisX && !qFuzzyCompare(m_mcAxisX->max() + 1.0, 12.0 + 1.0))
        m_mcAxisX->setRange(0.0, 12.0);              // 固定 0~12s，横轴不抖
    return drawn;
}

int MainWindow::redrawPorts()
{
    if (m_mpSeries.isEmpty() || m_mpBuf.isEmpty())
        return 0;

    // N 个端口共享一条时间窗：右端取所有端口里最新的 ts，
    // 某一路掉线时不会被它的老时标把窗口拖回去
    qint64 newest = 0;
    for (int i = 0; i < m_mpBuf.size(); ++i)
        newest = qMax(newest, m_mpBuf[i].lastTs());
    if (newest <= 0)
        return 0;

    const qint64 kWin = 12000;
    // 预算按路数摊：N 条线分一块绘图区，摊完每路约 1 点/像素/N；
    // 下限 300 点，否则 10Hz 这类稀疏数据会被抽成折线框（画面上能直接看出来）
    const int perLine = qMax(300, plotBudget(400) / qMax(1, int(m_mpBuf.size())));
    const qint64 origin = newest - kWin;
    const bool windowMoved = (origin != m_mpDrawnOrigin);
    int drawn = 0;
    for (int i = 0; i < m_mpBuf.size() && i < m_mpSeries.size(); ++i) {
        if (!m_mpDirty[i] && !windowMoved && m_mpDrawnTs[i] == m_mpBuf[i].lastTs())
            continue;                                // 没新数据、窗口也没动，跳过
        const QVector<QPointF> pts = Decimate::window(m_mpBuf[i], origin, newest, perLine,
                                                      Decimate::Mode::MinMax,
                                                      double(origin), 0.001, m_filter);
        m_mpSeries[i]->replace(pts);
        m_mpDrawnTs[i] = m_mpBuf[i].lastTs();
        m_mpDirty[i] = false;
        drawn += pts.size();
    }
    m_mpDrawnOrigin = origin;
    if (m_mpAxisX && !qFuzzyCompare(m_mpAxisX->max() + 1.0, 13.0))
        m_mpAxisX->setRange(0.0, 12.0);
    return drawn;
}

int MainWindow::redrawGateway()
{
    if (!m_gwDirty && m_gwBuf.isEmpty())
        return 0;
    qint64 newest = 0;
    for (auto it = m_gwBuf.constBegin(); it != m_gwBuf.constEnd(); ++it)
        newest = qMax(newest, it.value().lastTs());
    if (newest <= 0)
        return 0;

    const qint64 kWin = 12000;
    const int perLine = qMax(120, plotBudget(400) / qMax(1, m_gwBuf.size()));
    const qint64 origin = newest - kWin;
    int drawn = 0;
    for (auto it = m_gwBuf.constBegin(); it != m_gwBuf.constEnd(); ++it) {
        QLineSeries *s = m_gwSeries.value(it.key(), nullptr);
        if (!s) continue;
        const QVector<QPointF> pts = Decimate::window(it.value(), origin, newest, perLine,
                                                      Decimate::Mode::MinMax,
                                                      double(origin), 0.001, m_filter);
        s->replace(pts);
        drawn += pts.size();
    }
    m_gwDirty = false;
    m_gwDrawnOrigin = origin;
    if (m_gwAxisX && !qFuzzyCompare(m_gwAxisX->max() + 1.0, 13.0))
        m_gwAxisX->setRange(0.0, 12.0);
    return drawn;
}

// ---------- 帧率统计 ----------

bool MainWindow::eventFilter(QObject *watched, QEvent *event)
{
    if (watched == m_chartViewport && event->type() == QEvent::Paint) {
        ++m_paintFrames;
        const qint64 ms = m_chartTimer.elapsed();
        if (ms >= 500) {
            m_viewFps = m_paintFrames * 1000.0 / double(ms);
            m_paintFrames = 0;
            m_chartTimer.restart();
        }
    }
    return QMainWindow::eventFilter(watched, event);
}

void MainWindow::updatePerfLabel()
{
    auto num = [](double v) {
        return v >= 10.0 ? QString::number(v, 'f', 1) : QString::number(v, 'f', 2);
    };
    // "送图"=把这一帧的点交给 QtCharts 的耗时（不含 paint，paint 由视图按需触发）。
    // 要表达的就是：采样率可以很高，但每次只送 ~绘图区宽度 个点，而且 30Hz 才送一次。
    const QString feed = m_redrawMs < 0.1
                             ? QStringLiteral("%1 µs").arg(m_redrawMs * 1000.0, 0, 'f', 1)
                             : QStringLiteral("%1 ms").arg(m_redrawMs, 0, 'f', 2);
    ui->chartStat->setText(QStringLiteral("采样 %1/s　绘制 %2 点　%3 fps　送图 %4")
                               .arg(num(m_sampleRate), QString::number(m_drawnPoints),
                                    num(m_drawFps), feed));
    ui->glStat->setText(QStringLiteral("300 点窗口　%1 fps　%2 ms/帧")
                            .arg(num(m_glFps), QString::number(m_glMs, 'f', 3)));
}

// ---------- 压测 ----------

void MainWindow::on_stressButton_clicked()
{
    // 三档压测：点一次升一档，循环。档位越高，QtCharts 退化越明显。
    //   低 ≈ 2k 点/秒   中 ≈ 3k 点/秒（单次 60 点）   高 ≈ 25k 点/秒（单次 500 点）
    static const int    kInterval[] = { 5, 5, 20, 20 };
    static const int    kBatch[]    = { 0, 10, 60, 500 };
    static const char  *kLabel[]    = { "关", "低", "中", "高" };

    m_stressLevel = (m_stressLevel + 1) % 4;

    if (!m_stressTimer) {
        m_stressTimer = new QTimer(this);
        connect(m_stressTimer, &QTimer::timeout, this, [this]() {
            qint64 v = 0;
            for (int i = 0; i < m_stressBatch; ++i) {
                const double t = double(m_stressSeq++) * 0.03;   // 相位步长固定，波形才看得出起伏
                v = qBound(qint64(0), qint64(2048 + 1600 * qSin(t) + 200 * qSin(t * 7.3)), qint64(4095));
                addSample(v);
            }
            ui->AONumber->setText(ModbusRtuParser::formatValue(v));  // 压测时大数字也跟着跳
        });
    }

    m_stressBatch = kBatch[m_stressLevel];
    if (m_stressLevel == 0) {
        m_stressTimer->stop();
    } else {
        m_stressTimer->setInterval(kInterval[m_stressLevel]);
        m_stressTimer->start();
    }
    ui->stressButton->setText(QStringLiteral("压测：%1")
                                  .arg(QString::fromUtf8(kLabel[m_stressLevel])));
}

