#ifndef MAINWINDOW_H
#define MAINWINDOW_H

#include <QElapsedTimer>
#include <QMap>
#include <QMainWindow>
#include <QSerialPort>
#include <QVariantList>
#include <QtCharts/QChart>
#include <QtCharts/QLineSeries>
#include <QtCharts/QValueAxis>

#include "gatewayclient.h"
#include "modbusrtu.h"
#include "multichannel.h"
#include "seriesbuffer.h"
#include "udpreceiver.h"
#include "udppipeline.h"
#include "udpportpipeline.h"

QT_BEGIN_NAMESPACE
namespace Ui {
class MainWindow;
}
QT_END_NAMESPACE

class WaveformGLWidget;
class QTimer;
class QChartView;
class ModbusRtuParser;
class TcpClient;
class MqttClient;
class QGroupBox;
class QLineEdit;
class QSpinBox;
class QDoubleSpinBox;
class QComboBox;
class QPushButton;
class QLabel;
class QTableWidget;
class QLineEdit;

class MainWindow : public QMainWindow
{
    Q_OBJECT

public:
    explicit MainWindow(QWidget *parent = nullptr);
    ~MainWindow() override;

protected:
    // 挂在图表 viewport 上数 Paint 事件，用来统计 QtCharts 的真实刷新帧率
    bool eventFilter(QObject *watched, QEvent *event) override;

private slots:
    void on_refreshButton_clicked();    // 刷新串口
    void on_openButton_clicked();       // 打开/关闭串口（二次点击为关闭）
    void on_searchButton_clicked();     // 主动要一帧：发任意字节，STM32 立即补发（并入库）
    void on_exportButton_clicked();     // 导出数据库为 CSV
    void on_clearButton_clicked();      // 清空数据库
    void on_stressButton_clicked();     // 压测开关：合成数据灌给两边，放大性能差异
    void on_tcpButton_clicked();        // 连接/断开 TCP 数据源（二次点击为断开）
    void onModbusModeChanged(int index); // Modbus 链路切换：串口 RTU / TCP·RTU / TCP·MBAP
    void onModbusConnClicked();          // Modbus 卡片内的 TCP 连接/断开
    void startModbusPoll();              // 真正启动轮询（连接就绪后才调）
    void onMqttMessage(const QString &topic, const QByteArray &payload); // MQTT 订阅收到 AO 数据
    void on_mqttButton_clicked();       // 连接/断开 MQTT Broker（二次点击为断开）
    void on_modbusButton_clicked();     // 启动/停止 Modbus 主站轮询
    void onReadyRead();                 // 收到字节 → 喂给 ModbusRtuParser 切帧
    void onFrameParsed(qint64 value);   // 解析出一帧 → 显示/入库/喂波形
    void onModbusDecoded(const ModbusFrame &frame);  // 完整帧信息（功能码/异常）
    void on_udpButton_clicked();        // 启动/停止 UDP 多通道采集（并发管线）
    void onPipelineResult(const UdpChannelResult &r); // worker 加工结果 → 时基对齐/入库/显示
    void onPipelineError(const QString &why);         // 管线坏帧/异常
    void onPipelineStarted(quint16 port);
    void onPipelineStopped();
    void onUdpChannelData(int ch, qint64 value);      // 保留：旧接收路径（回退/对照）
    void onUdpBadData(const QString &why);           // 保留：旧 UDP 坏报文（兼容）
    void on_exportMultiButton_clicked(); // 导出多通道数据为 CSV

    void on_mpButton_clicked();                        // 启动/停止 UDP 多端口采集
    void onPortResult(const UdpPortResult &r);         // 某端口加工结果 → 缓冲/入库/显示
    void onPortStarted(quint16 basePort, int portsBound);
    void onPortStopped();
    void on_exportPortButton_clicked();                // 导出多端口数据为 CSV

    void on_gwButton_clicked();                        // 连接/断开 TCP 采集网关
    void onGatewaySample(int deviceId, qint64 ts, int val, bool alert);
    void onGatewayStatus(const QJsonObject &obj);
    void onGatewayDisconnected();
    void onGatewayError(const QString &why);

private:
    void refreshPorts(const QString &preferPort = QString());   // 枚举可用串口，填充 chuankouBox
    void initDatabase();                // 打开 SQLite + 建表（仅启动时一次）
    void insertRecord(qint64 value);    // 写一条记录

    void addSample(qint64 value);       // 同一份数据同时喂给 QtCharts 缓冲与 OpenGL 波形
    void updatePerfLabel();             // 刷新两侧卡片的帧率/耗时文字

    // ---- 数据与渲染解耦：采样只写环形缓冲，绘制由固定频率定时器统一驱动 ----
    void redrawCharts();                // 图表唯一入口：取快照 → 降采样 → replace()
    int  redrawSingle();                // 单通道（串口/TCP/Modbus）
    int  redrawMqtt();                  // MQTT 多设备
    int  redrawMulti();                 // UDP 8 通道
    int  redrawPorts();                 // UDP 多端口（每端口 1 通道）
    int  redrawGateway();               // TCP 采集网关（按 device_id 分线）
    int  plotBudget(int fallback) const;// 按绘图区像素宽算"最多画多少点"
    void applyFilterSetting(int index);// 顶部"滤波"下拉 → Decimate::Filter，并触发全量重画
    void flushMultiDb();                // 多通道入库：攒批 + 单事务 + execBatch
    void setConnectionUi(bool connected, const QString &detail);   // 状态胶囊 + 打开按钮联动
    void setSourceUi(int index);        // 数据源切换：7 项联动（控件组 + 显示区卡片）
    void initSourceExtras();            // 设备卡补充控件：Modbus 链路选择 + 非链路源提示标签
    void applySourceDisplay(int index); // 显示区按数据源只显示对应采集卡片/波形
    void resetMqttSeries();             // 清空 MQTT 设备曲线并恢复单通道 X 轴
    void initMqttCard();                // 创建 IoT 上报卡片（MQTT 网关，代码构建不进 .ui）
    void updateMqttLabel();             // 刷新 MQTT 状态行：在线/离线/缓存水位/补发计数
    void initModbusCard();              // 创建 Modbus 主站卡片（代码构建，不进 .ui）
    void sendModbusPoll();              // 组一帧 03 请求并按当前数据源发出
    void writeModbusWire(const QByteArray &wire);   // 把线上帧写到当前数据源（RTU 或 MBAP）
    void updateModbusLabel();           // 刷新 Modbus 状态行：轮询/帧数/异常数
    void updateModbusLinkUi();          // Modbus 卡片内 TCP 端点控件显隐 + 按钮文案
    void initMultiChannelCard();        // 创建 UDP 多通道采集卡片（端口/死区/曲线/统计表）
    void insertMultiRecord(int ch, qint64 value, const MultiChannelProcessor::ChannelStats &st); // 多通道入库
    void refreshMultiTable();           // 刷新 8 通道统计表
    void updateMultiLabel();            // 刷新 UDP 采集状态行

    void initMultiPortCard();           // 创建 UDP 多端口卡片（只有波形，没有统计表）
    void rebuildPortSeries(int portCount, quint16 basePort);  // 按端口数重建曲线/缓冲
    void insertPortRecord(quint16 port, qint64 value, const MultiChannelProcessor::ChannelStats &st);
    void flushPortDb();                 // 多端口入库：攒批 + 单事务 + execBatch
    void updatePortLabel();             // 刷新多端口状态行

    void initGatewayCard();             // 创建 TCP 采集网关卡片（REST + SSE 实时流）
    void updateGatewayLabel();          // 刷新网关状态行（从 /api/status 缓存读）

    Ui::MainWindow *ui;
    // 数据源切换辅助（设备卡内，代码构建）
    QLabel    *m_sourceHint = nullptr;  // MQTT/UDP 源的提示：连接操作在下方卡片
    int        m_sourceIndex = 0;       // 当前数据源下拉索引
    bool       m_mqttSubscribed = false;// MQTT 源是否已订阅 ao/#

    QSerialPort *m_serial = nullptr;    // 以 this 为父对象，窗口析构自动回收
    TcpClient   *m_tcp    = nullptr;    // TCP 数据源：与串口同级，喂同一个 FrameParser
    ModbusRtuParser *m_parser = nullptr; // Modbus RTU 切帧（CRC+长度推断），可脱离界面单测
    ModbusTcpFramer *m_tcpFramer = nullptr;  // Modbus TCP：MBAP 分帧 + 与 RTU 互转
    ModbusRetryController *m_retry = nullptr; // 主站超时重发状态机
    qint64 m_lastValue = -1;            // 最近一次成功解析的光照值
    QChart      *m_chart  = nullptr;    // 单通道波形图表（MQTT 多设备曲线也挂它上面）
    QLineSeries *m_series = nullptr;    // 单通道曲线（串口/TCP/Modbus）
    QValueAxis  *m_axisX  = nullptr;
    QValueAxis  *m_axisY  = nullptr;
    qint64 m_pointCount = 0;

    // ---- 采样缓冲：数据路径只碰这里，一次 push 是 O(1)、零分配 ----
    // 单通道 ts = 采样序号（沿用"300 点窗口"语义）；UDP/MQTT ts = 报文毫秒时标
    SeriesBuffer m_singleBuf{ 8192 };
    SeriesBuffer m_mcBuf[8];
    QMap<QString, SeriesBuffer> m_mqttBuf;   // 设备名 → 缓冲区（与曲线同序）
    QTimer *m_drawTimer = nullptr;           // 固定 30Hz（可用 AO_DRAW_FPS 改）批量重绘
    bool    m_dirtySingle = false;
    bool    m_dirtyMqtt   = false;
    bool    m_dirtyMc[8]  = { false };
    qint64  m_mcDrawnTs[8] = { 0 };          // 上次已画的最后时标，没新数据就不重画
    qint64  m_mcDrawnOrigin = -1;            // 上次绘制用的窗口左端（窗口滑动时所有曲线都要重画）
    Decimate::Filter m_filter;               // 绘制前滤波（关/滑动平均/中值），只在显示路径生效
    QChartView *m_mcChartView = nullptr;
    QValueAxis *m_mcAxisX     = nullptr;

    // ---- MQTT 数据源：每台设备一条曲线（多设备上报必须分线，混一条没有物理意义） ----
    QMap<QString, QLineSeries *> m_mqttSeries;   // 设备名 → 曲线（QMap 有序，图例顺序稳定）
    bool m_pendingLog = false;          // 点了"查询一次"后置位：下一帧解析成功即入库

    WaveformGLWidget *m_glWidget = nullptr;
    QObject *m_chartViewport = nullptr; // chartArea->viewport()，接收 Paint 事件计数

    QTimer *m_stressTimer = nullptr;    // 压测定时器
    int     m_stressLevel = 0;          // 0 关 / 1 低 / 2 中 / 3 高
    int     m_stressBatch = 0;          // 每次定时器触发灌多少点
    qint64  m_stressSeq   = 0;

    // ---- IoT 上报：MQTT 网关（与串口/TCP 数据源方向相反，是"出口"）----
    MqttClient  *m_mqtt         = nullptr;
    QGroupBox   *m_mqttCard     = nullptr;
    QLineEdit   *m_mqttHost     = nullptr;
    QSpinBox    *m_mqttPort     = nullptr;
    QPushButton *m_mqttButton   = nullptr;
    QLabel      *m_mqttStatus   = nullptr;
    QTimer      *m_mqttLabelTimer = nullptr;   // 状态行 1s 刷新一次，避免每帧 setText
    int          m_mqttPublished = 0;         // broker 已确认（PUBACK）的消息数

    // 帧率/吞吐统计（全部在重绘侧统计，与采样路径无关）
    QElapsedTimer m_chartTimer;         // 视图 Paint 计数窗口
    QElapsedTimer m_rateTimer;          // 采样率 / 重绘率统计窗口
    int    m_paintFrames  = 0;
    double m_viewFps      = 0.0;        // 图表 viewport 实际重绘频率
    qint64 m_samplesIn    = 0;          // 统计窗口内入缓冲的样本数
    qint64 m_samplesTotal = 0;          // 累计入缓冲样本数
    int    m_redraws      = 0;          // 统计窗口内重绘次数
    int    m_drawnPoints  = 0;          // 最近一次提交给 QtCharts 的点数
    double m_sampleRate   = 0.0;        // 样本/秒
    double m_drawFps      = 0.0;        // 重绘/秒
    double m_redrawMs     = 0.0;        // 单次重绘平均耗时
    double m_glFps        = 0.0;
    double m_glMs         = 0.0;

    // 多通道入库：攒批 + 单事务 execBatch（逐帧 prepare/exec 会直接拖死主线程）
    QTimer *m_dbTimer = nullptr;
    QVector<QVariantList> m_dbPending;

    // ---- Modbus RTU 主站轮询 ----
    QGroupBox   *m_modbusCard   = nullptr;
    QSpinBox    *m_modbusAddr   = nullptr;   // 从站地址
    QSpinBox    *m_modbusReg    = nullptr;   // 起始寄存器（保持寄存器）
    QSpinBox    *m_modbusPeriod = nullptr;   // 轮询周期 ms
    QSpinBox    *m_modbusTimeout = nullptr;  // 响应超时 ms
    QSpinBox    *m_modbusRetries = nullptr;  // 最大重发次数
    QComboBox   *m_modbusMode    = nullptr;  // 链路：0=串口RTU 1=TCP·RTU 2=TCP·MBAP
    QLineEdit   *m_modbusHost    = nullptr;  // TCP 链路目标地址（仅 TCP 模式显示）
    QSpinBox    *m_modbusPort    = nullptr;  // TCP 链路目标端口（TCP·RTU=9502 / TCP·MBAP=9503，随链路联动）
    QPushButton *m_modbusConn    = nullptr;  // 卡片内 TCP 连接/断开
    QLabel      *m_modbusHostLabel = nullptr;
    QLabel      *m_modbusPortLabel = nullptr;
    bool         m_mbPollAfterConnect = false; // 点了轮询但链路未连：连上后自动开轮
    QPushButton *m_modbusButton = nullptr;
    QLabel      *m_modbusStatus = nullptr;
    QTimer      *m_pollTimer    = nullptr;
    int          m_pollFrames   = 0;         // 累计成功解析帧数
    int          m_pollErrors   = 0;         // 累计异常/坏帧数
    int          m_pollResends  = 0;         // 累计重发次数
    int          m_pollTimeouts = 0;         // 累计重发耗尽次数
    quint16      m_mbapTxId     = 0;         // Modbus TCP 事务 ID（每轮轮询递增）
    quint16      m_mbapExpectTx = 0;         // 当前在途请求的事务 ID（重发不变，仅校验响应）
    bool         m_mbapMode     = false;     // TCP 链路上是否走 MBAP（否则 RTU over TCP）

    // ---- UDP 多通道光敏采集（并发管线：RX 线程 + SPSC + 线程池）----
    UdpPipeline *m_pipe    = nullptr;   // 并发管线总控
    UdpReceiver *m_udp     = nullptr;   // 旧单线程接收器（保留兼容，GUI 不再用）
    MultiChannelProcessor *m_mc = nullptr; // 旧 8 通道加工（保留兼容）
    QGroupBox   *m_mcCard        = nullptr;
    QSpinBox    *m_mcPort        = nullptr;  // 监听端口
    QSpinBox    *m_mcDeadzone    = nullptr;  // 死区阈值
    QSpinBox    *m_mcWindow      = nullptr;  // 滑动窗口点数
    QDoubleSpinBox *m_mcLuxScale = nullptr;  // lux 满量程
    QPushButton *m_udpButton     = nullptr;
    QLabel      *m_mcStatus      = nullptr;
    QTableWidget *m_mcTable      = nullptr;  // 8 通道统计表
    QVector<QLineSeries *> m_mcSeries;       // 8 条通道曲线（QtCharts）
    qint64       m_mcPointCount = 0;         // 兼容旧路径的 X 计数（新路径用 ts）
    QTimer      *m_mcRefreshTimer = nullptr; // 统计表 1s 刷新，避免每帧刷 UI
    // 并发管线每通道最新加工结果（worker → 主线程，表格读此缓存）
    UdpChannelResult m_latestResult[8];
    bool             m_hasResult[8] = {false};

    // ---- UDP 多端口采集（每端口 1 通道：与多通道管线同构，只是分流键换成端口号）----
    UdpPortPipeline *m_portPipe    = nullptr;
    QGroupBox    *m_mpCard         = nullptr;
    QSpinBox     *m_mpBasePort     = nullptr;   // 起始端口（默认 9001）
    QSpinBox     *m_mpCount        = nullptr;   // 端口数（默认 10 → 9001~9010）
    QSpinBox     *m_mpDeadzone     = nullptr;
    QSpinBox     *m_mpWindow       = nullptr;
    QPushButton  *m_mpButton       = nullptr;
    QLabel       *m_mpStatus       = nullptr;
    QChart       *m_mpChart        = nullptr;
    QChartView   *m_mpChartView    = nullptr;
    QValueAxis   *m_mpAxisX        = nullptr;
    QVector<QLineSeries *> m_mpSeries;          // 每端口一条曲线
    QVector<SeriesBuffer>  m_mpBuf;             // 每端口一个环形缓冲（ts 为报文毫秒时标）
    QVector<quint16>       m_mpPorts;           // 槽位 → 端口号（图例/入库用）
    QVector<bool>          m_mpDirty;           // 槽位是否有新数据待画
    QVector<qint64>        m_mpDrawnTs;         // 上次已画的最后时标
    qint64        m_mpDrawnOrigin = -1;         // 上次绘制的窗口左端
    QTimer       *m_mpLabelTimer  = nullptr;    // 状态行 1s 刷新
    QVector<QVariantList> m_portPending;        // 端口入库攒批

    // ---- TCP 采集网关（Linux epoll 服务：REST + SSE，按 device_id 分线）----
    GatewayClient *m_gw = nullptr;
    QGroupBox   *m_gwCard      = nullptr;
    QLineEdit   *m_gwHost      = nullptr;
    QSpinBox    *m_gwPort      = nullptr;
    QPushButton *m_gwButton    = nullptr;
    QLabel      *m_gwStatus    = nullptr;
    QChart      *m_gwChart     = nullptr;
    QChartView  *m_gwChartView = nullptr;
    QValueAxis  *m_gwAxisX     = nullptr;
    QValueAxis  *m_gwAxisY     = nullptr;
    QMap<int, SeriesBuffer>    m_gwBuf;             // device_id → 环形缓冲
    QMap<int, QLineSeries *>   m_gwSeries;          // device_id → 曲线（QMap 保图例序）
    bool        m_gwDirty = false;
    qint64      m_gwDrawnOrigin = -1;
    QJsonObject m_gwLastStatus;
    QTimer     *m_gwLabelTimer = nullptr;
};
#endif // MAINWINDOW_H
