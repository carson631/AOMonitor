#ifndef MAINWINDOW_H
#define MAINWINDOW_H

#include <QElapsedTimer>
#include <QMainWindow>
#include <QSerialPort>
#include <QtCharts/QLineSeries>
#include <QtCharts/QValueAxis>

#include "modbusrtu.h"

QT_BEGIN_NAMESPACE
namespace Ui {
class MainWindow;
}
QT_END_NAMESPACE

class WaveformGLWidget;
class QTimer;
class ModbusRtuParser;
class TcpClient;
class MqttClient;
class QGroupBox;
class QLineEdit;
class QSpinBox;
class QComboBox;
class QPushButton;
class QLabel;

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
    void on_mqttButton_clicked();       // 连接/断开 MQTT Broker（二次点击为断开）
    void on_modbusButton_clicked();     // 启动/停止 Modbus 主站轮询
    void onReadyRead();                 // 收到字节 → 喂给 ModbusRtuParser 切帧
    void onFrameParsed(qint64 value);   // 解析出一帧 → 显示/入库/喂波形
    void onModbusDecoded(const ModbusFrame &frame);  // 完整帧信息（功能码/异常）

private:
    void refreshPorts();                // 枚举可用串口，填充 chuankouBox
    void initDatabase();                // 打开 SQLite + 建表（仅启动时一次）
    void insertRecord(qint64 value);    // 写一条记录

    void addSample(qint64 value);       // 同一份数据同时喂给 QtCharts 与 OpenGL 波形
    void updatePerfLabel();             // 刷新两侧卡片的帧率/耗时文字
    void setConnectionUi(bool connected, const QString &detail);   // 状态胶囊 + 打开按钮联动
    void setSourceUi(int index);        // 数据源切换：串口组 / TCP 组互斥启停
    void initMqttCard();                // 创建 IoT 上报卡片（MQTT 网关，代码构建不进 .ui）
    void updateMqttLabel();             // 刷新 MQTT 状态行：在线/离线/缓存水位/补发计数
    void initModbusCard();              // 创建 Modbus 主站卡片（代码构建，不进 .ui）
    void sendModbusPoll();              // 组一帧 03 请求并按当前数据源发出
    void writeModbusWire(const QByteArray &wire);   // 把线上帧写到当前数据源（RTU 或 MBAP）
    void updateModbusLabel();           // 刷新 Modbus 状态行：轮询/帧数/异常数

    Ui::MainWindow *ui;
    QSerialPort *m_serial = nullptr;    // 以 this 为父对象，窗口析构自动回收
    TcpClient   *m_tcp    = nullptr;    // TCP 数据源：与串口同级，喂同一个 FrameParser
    ModbusRtuParser *m_parser = nullptr; // Modbus RTU 切帧（CRC+长度推断），可脱离界面单测
    ModbusTcpFramer *m_tcpFramer = nullptr;  // Modbus TCP：MBAP 分帧 + 与 RTU 互转
    ModbusRetryController *m_retry = nullptr; // 主站超时重发状态机
    qint64 m_lastValue = -1;            // 最近一次成功解析的光照值
    QLineSeries *m_series = nullptr;
    QValueAxis  *m_axisX  = nullptr;
    qint64 m_pointCount = 0;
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

    // 帧率统计
    QElapsedTimer m_chartTimer;
    QElapsedTimer m_ingestTimer;        // 计时：QtCharts 的单点入列成本
    qint64 m_chartUs     = 0;           // 本统计窗口内图表数据处理累计耗时（微秒）
    int    m_chartFrames = 0;
    double m_chartFps    = 0.0;
    double m_chartMs     = 0.0;         // QtCharts 每帧平均数据处理耗时
    double m_glFps       = 0.0;
    double m_glMs        = 0.0;

    // ---- Modbus RTU 主站轮询 ----
    QGroupBox   *m_modbusCard   = nullptr;
    QSpinBox    *m_modbusAddr   = nullptr;   // 从站地址
    QSpinBox    *m_modbusReg    = nullptr;   // 起始寄存器（保持寄存器）
    QSpinBox    *m_modbusPeriod = nullptr;   // 轮询周期 ms
    QSpinBox    *m_modbusTimeout = nullptr;  // 响应超时 ms
    QSpinBox    *m_modbusRetries = nullptr;  // 最大重发次数
    QComboBox   *m_modbusMode    = nullptr;  // 链路：RTU over TCP / Modbus TCP(MBAP)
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
};
#endif // MAINWINDOW_H
