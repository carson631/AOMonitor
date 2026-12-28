# AoMonitor — STM32 光照强度采集上位机

基于 **Qt 6 / Widgets** 的桌面采集上位机，配套 STM32F103C8T6 光敏采集节点：实时显示 ADC 光照值、绘制滚动波形、按需存库、导出 CSV。
界面为深色仪表盘风格（QSS 主题化）。波形有两条渲染路径：**QtCharts（缓冲 + 降采样 + 30Hz 重绘）** 与 **OpenGL + GLSL 着色器（环形 VBO + 60Hz）**，并排跑同一份数据做性能对比。

**七种数据源**共用一套解析/显示/入库管线：

| # | 数据源 | 链路 | 说明 |
|---|---|---|---|
| 1 | 串口 | `QSerialPort`，9600-8-N-1 | 直连 CH340 + STM32 |
| 2 | TCP | `QTcpSocket`，可填主机/端口 | 单连接点对点，对接 AOSimulator 或任意按 RTU 帧推流的服务端 |
| 3 | IoT 上报 · Modbus | 串口 RTU / TCP·RTU / TCP·MBAP 三选一 | 主动轮询从站（本仓库固件就是 Modbus 从站） |
| 4 | IoT 上报 · MQTT | 订阅 `ao/#` | 多设备按 device 分线，网关卡片兼做发布端 |
| 5 | UDP 多通道 | 8 通道二进制 SEQ 帧 | 一包多帧按 ch 分流：序号校验 + 8 路 SPSC + 线程池 |
| 6 | UDP 多端口 | 10 端口（9001-9010）各 1 通道 | 端口即通道号：每端口独立 socket/序号流，同样 SPSC + 线程池，只画波形 |
| 7 | TCP网关(epoll) | 连 Linux `ao-gateway` 的 REST/SSE（HTTP 8080） | 几十台设备长连接汇聚到网关，上位机只消费 SSE，按 `device_id` 分线 |

下位机固件代码见同级仓库 `STM32-LightSensor`（江协科技 9-2 工程改造：光敏 DO 控蜂鸣器 + AO 上 OLED + **Modbus RTU 从站**）。

---

## 下载即用（Windows x64 免安装）

| 版本 | 内容 | 链接 |
|---|---|---|
| **v1.3.0**（最新） | 五种数据源（串口/TCP/MQTT/Modbus/UDP）+ UDP 二进制并发管线 + Modbus 主站 | [AoMonitor-1.3.0-win64.zip](https://github.com/carson631/AOMonitor/releases/latest) |
| v1.2.0 | Modbus RTU 主站 + MQTT 上报 + windeployqt 自部署 | [releases](https://github.com/carson631/AOMonitor/releases) |
| v1.1.0 | 深色界面 + OpenGL 双路波形对比 | [releases](https://github.com/carson631/AOMonitor/releases) |
| v1.0.0 | 首个可运行版本（功能可用、浅色界面） | [releases](https://github.com/carson631/AOMonitor/releases) |

解压后直接双击 `AoMonitor.exe`，无需安装 Qt（运行时 DLL 已随包）。数据库 `ao_data.db` 会自动生成在同目录。

> 直连 GitHub 下载慢时，可在地址前加镜像前缀：`https://gh-proxy.com/` + 原下载链接。

---

## 功能

| 功能 | 说明 |
|---|---|
| **串口枚举** | 启动自动扫描，`QSerialPortInfo` 枚举，显示 `COM4 — USB-SERIAL CH340`；跨平台（Linux 显示 `/dev/ttyUSB0`），无需改代码 |
| **打开 / 关闭串口** | 同一按钮二次点击为关闭；失败按错误类型给提示（`PermissionError` → 被其他程序占用，`DeviceNotFoundError` → 设备已拔出） |
| **连接状态胶囊** | 右上角圆点 + 文字实时反映连接状态（绿点=已连接），按钮同步变红显示「关闭串口」 |
| **实时数值** | 大号等宽数字显示每帧光照值（12 位 ADC，0~4095，四位定宽零填充，位数变化时不抖动），约 5 帧/秒 |
| **滚动波形** | 采样只进环形缓冲，图表按固定 30Hz 取快照 + 桶内极值降采样后 `replace()`；横轴窗口固定 300 点（示波器手感），纵轴 0~4095。见[「把 QtCharts 移出关键路径」](#波形渲染把-qtcharts-移出关键路径) |
| **滤波（可选）** | 顶部「滤波」下拉：关 / 滑动平均 10·50 ms / 中值 10·50 ms。在**降采样之前**作用于原始采样点，只改显示，入库与 `SeriesBuffer` 里的原始值不动；OpenGL 那一路保持原始点作对照 |
| **OpenGL 双路对比** | 并排一个 `QOpenGLWidget` 波形（VAO + VBO + GLSL），同一份数据、各自卡片脚注显示 fps 与单帧耗时；「压测」按钮三档调节数据率 |
| **查询一次** | 向上位机发一个字节，STM32 收到任意字节立即补发一帧 → 立刻刷新查询值并写入数据库 |
| **按需入库** | SQLite 单文件 `ao_data.db`，**只有点「查询一次」的那一帧才入库**，200 ms 自动帧不落库，避免刷屏 |
| **导出 CSV** | 全表导出，UTF-8 + BOM，Excel 打开中文不乱码 |
| **清空数据** | 二次确认后 `DELETE FROM light_log` |
| **深色主题** | 全部观感集中在 `theme.qss`（卡片/圆角/字号/按钮层级）+ Fusion 深色调色板，改配色只需动一个文件 |
| **数据源切换** | 顶部「数据源」下拉 7 项，显示区只留对应卡片（单通道波形 / Modbus 卡 / MQTT 多线 / UDP 8 通道表 / UDP 10 端口波形 / 采集网关多线），切源自动停掉上一条链路的轮询，避免两条链路抢同一个 socket |
| **Modbus RTU 主站** | 链路三选一（串口 RTU / TCP·RTU / TCP·MBAP），从站地址、寄存器、周期、超时、重发次数可调；默认 **周期 200 ms、超时 100 ms**，端口随链路联动 RTU **9502** / MBAP **9503** |
| **MQTT 订阅** | 手写 MQTT 3.1.1 客户端（QoS1 + 离线缓存 + 遗嘱），订阅 `ao/#` 后按 `device` 分线画多条曲线，自动跳过 `ao/gateway/*` 自身回声 |
| **UDP 多通道** | 8 通道 23 字节 SEQ 二进制帧：Magic + 序号 + 时间戳 + 通道 + 值 + CRC16；滑动窗口查丢包/乱序/重复，SPSC 无锁队列分流、线程池并行加工，按报文 ts 对齐 |
| **UDP 多端口** | 从起始端口起连续绑 N 个端口（默认 10 → 9001~9010），**一个端口一路数据**：每端口独立切帧缓冲与序号流，端口号即通道号；只画波形不摆统计表，10 路共用一条 12 s 时基 |
| **TCP 采集网关** | 对接 Linux `ao-gateway`（epoll ET + 每设备环形队列 + 固定线程池 + SQLite WAL 按天分库）：SSE 消费实时帧按 `device_id` 分线，1 s 轮询 `/api/status` 显示在线数 / 累计帧 / 入库行数 / 队列水位 / 背压落盘与回放 |

---

## 界面截图

![界面截图](docs/screenshot.png)

> 单通道模式（数据源 TCP / 串口）：标题栏（标题 / 副标题 / 连接状态胶囊）→ 数据源与链路卡片 → 左右波形卡片（QtCharts / OpenGL）→ 数据卡片（实时读数 / 最近一次查询 / 操作按钮）。

![Modbus 主站轮询中](docs/modbus-live.png)

> 数据源切到 **IoT 上报 · Modbus**：链路、主机端口、从站、寄存器、周期/超时/重发全在这张卡片里配；状态行实时给出 `正常帧 / 异常坏帧 / 重发 / 超时` 与最近值，一眼看出链路是否在跳。

![UDP 8 通道并发采集](docs/udp-multichannel.png)

> 数据源切到 **UDP 多通道**：上方一条 12 s 时间窗曲线（X 轴是报文时间戳，不是到达顺序），下方 8 行通道表给出最新值、丢包/乱序计数，配合 SPSC + 线程池做并发加工。

![MQTT 多设备分线](docs/mqtt-multidevice.png)

> 数据源切到 **IoT 上报 · MQTT**：订阅 `ao/#` 后按 `device` 分线（一台设备一条曲线、一个图例项），四台设备共用一条 0~12 s 时间轴；网关卡片同时仍可发布 `ao/gateway/light`。

![UDP 多端口 10 路采集](docs/udp-multiport.png)

> 数据源切到 **UDP 多端口**：AOSimulator 从 9001 起连发 10 个端口、每端口一路，这里 10 条曲线共用一条 12 s 时基（图例即端口号）。状态行 `10/10 端口 · 收包 1280 帧 1280 · 坏0 丢0 乱0 重0` —— 每个端口一份独立序号流，所以端口之间不会互相计丢包。

---

## 界面主题怎么做的

分两层，**样式与业务完全解耦**：所有控件 objectName 保持原样，QSS 只按 `#objectName` 选择器改外观，没有为美观改动任何逻辑。

| 层 | 位置 | 负责什么 |
|---|---|---|
| 调色板 | `main.cpp: applyTheme()` | Fusion 风格 + 完整深色 `QPalette`，管住样式表覆盖不到的原生控件：下拉箭头、菜单、滚动条、工具提示 |
| 样式表 | `theme.qss`（经 `theme.qrc` 编译进 `:/theme.qss`） | 卡片底色/圆角/描边、字号层级、按钮主次与悬停、状态胶囊、数值配色 |

几个具体做法：

- **卡片式分组**：`QFrame#deviceCard`、`chartCard`、`glCard`、`dataCard` 用 `background + border + border-radius` 做成卡片，窗口底色用 `qlineargradient` 竖向渐变；
- **按钮分级**：主操作「打开串口」实心蓝，`查询一次` 青色描边，`清空数据` 红色描边——靠 `#objectName` 区分，不改控件类型；
- **状态联动用动态属性**：连接后给按钮设 `connected=true`，再用 `style()->unpolish/polish` 触发重绘，QSS 里 `#openButton[connected="true"]` 才会生效（只改属性不 repolish 是不刷新的）；
- **数字从 `QLCDNumber` 换成 `QLabel`**：LCD 段码在深色底上对小尺寸不友好，换成 Consolas 40 px + `%1` 四位零填充，读数稳定、单位不左右跳；
- **QChart 深色化**：`setBackgroundVisible(false)` 让图表透明露出卡片底色，坐标轴 label/grid/line 全换深色，x 轴标签隐藏（滚动窗口下数字只会晃眼），y 轴 `%d`。
- **OpenGL 控件融入卡片**：`glClearColor` 取卡片同色 `#0d1626`，再加一套最简着色器画背景网格（顶点已是 NDC，静态 VBO，每帧只多一次 draw call）。

> ⚠️ 踩坑记录：卡片头部的 `QLabel` 默认 sizePolicy 带 `GrowFlag`，会把多余高度吃掉，导致徽标被拉成大方块、下面的波形区被顶下去。修法是标题/徽标/脚注一律 `vsizetype=Fixed`、波形控件 `Expanding`，并在代码里 `chartCardLayout->setStretch(1, 1)`、`glCardLayout->setStretch(1, 1)`。

---

## 波形渲染：把 QtCharts 移出关键路径

### 先说结论（同一台机器，压测「高」档 ≈ 25 000 点/秒）

| | 旧实现（每点 append） | 现在（缓冲 + 固定 30Hz 重绘） |
|---|---|---|
| 采样率 | 25 000/s 灌进来 | 25 048/s 入缓冲 |
| QtCharts 数据维护 | **271 ms/帧**（事件循环被堵死） | **0.9~1.5 ms/次**（30Hz 才做一次） |
| 实际绘制点数 | 300（但每次都 append+remove） | 300（窗口内取快照，只画 1 遍） |
| OpenGL 侧 fps | **1.7~3.6 fps**（抢不到主线程） | **62 fps**（满帧） |

旧实现在中/高档两条波形会一起掉到个位数，原因不是 GPU 慢，而是**同一个 UI 线程里每来一个点就 `QLineSeries::append()` + `removePoints(0,1)`**：前者维护内部索引并发信号，后者 O(n) 搬移，25000 点/秒就是每秒 25000 次这种操作 —— 换什么显卡都没用。

### 现在的三层结构

```
采样/接收 ──► SeriesBuffer::push()   O(1)、零分配、满了覆盖最老
                     │
                     ▼（30Hz 定时器，可用 AO_DRAW_FPS 改）
             时间窗裁剪 → 滤波（可选）→ 桶内极值降采样 → QLineSeries::replace(一次)
                     │
                     ▼
            数据库：攒 500ms → 单事务 execBatch
```

| 层 | 位置 | 关键点 |
|---|---|---|
| 采样 | `seriesbuffer.h/.cpp` | 定容环形缓冲（2 的幂容量 + 位与取模），`push` 只写一个槽，满则覆盖并累加 `dropped` |
| 重绘 | `MainWindow::redrawCharts()` | 单一定时器（默认 33 ms ≈ 30 fps），按数据源分派单通道 / MQTT 多设备 / UDP 8 通道 |
| 降采样 | `Decimate::window()` | 点数超过预算时按桶取**最小值和最大值**（示波器常用），尖峰不会被抽掉；`Stride` 模式用于"要看真实采样点"的场景 |
| 滤波 | `Decimate::applyFilter()` | 滑动平均 / 中值，**先于降采样**做；窗口按时间（ms）给，内部按采样间隔换算点数 |
| 入库 | `flushMultiDb()` | 逐帧 `prepare()+exec()` → 攒批 + 一个事务 + `execBatch()` |
| 视图 | `QChartView` | `DontSavePainterState \| DontAdjustForAntialiasing`，省掉每次重绘的 painter 状态往返 |

**点数预算按像素算**：一个采样点对一到两个像素就够了（`plotBudget()` 取绘图区宽度），画超过像素数在屏幕上看不出差别，纯粹是浪费 CPU。

### 为什么不是"简单少画几个点"

等间隔抽样会把毛刺抽掉，示波器上看不出真实峰值。桶内极值法每个桶保留 min/max 两个点，输出仍然 ≤ 预算，但**尖峰一定在**。这条规则有测试守着：

```cpp
// tests/test_seriesbuffer.cpp
void TestSeriesBuffer::minMaxKeepsSpike()   // 10000 点里只有 1 个尖峰，降采样后必须还在
void TestSeriesBuffer::minMaxRespectsBudgetAndStaysSorted()  // 点数 ≤ 预算、x 单调不减
void TestSeriesBuffer::pushIsConstantTime() // 10 万点入队，防 O(n) 退化回归
void TestSeriesBuffer::filterBeforeDecimateRemovesSpikeFromPlot() // 顺序不能反：先滤波则尖峰进不了图
void TestSeriesBuffer::medianKeepsStepEdge()  // 中值不能把阶跃抹成斜坡
void TestSeriesBuffer::filterOnLargeWindowStaysFast()  // 30 万点：MA 2ms / 中值 17ms（Release）
```

![压测高档：采样 25k/s，图表仍 30fps](docs/stress-high.png)

> 脚注里 `采样 25048.2/s　绘制 300 点　30.8 fps　送图 1.35 ms` 就是解耦后的状态：采样率是采样率，绘制是绘制，两个数字不再互相绑架。

### 滤波：先平滑，再降采样

降采样只是"少画点"，噪声还在；要看趋势就得滤波。顺序不能反：

```
原始点 → 滤波（可选）→ 桶内极值降采样 → 屏幕
```

先降采样再平滑有两个问题：被抽掉的毛刺再也回不来（MinMax 特意保尖峰，结果又被抹平），而且桶内只有两个点，平滑窗口会跨桶取值，时间轴会被拉歪。

两种模式的分工：

| 模式 | 适合 | 副作用 | 成本（30 万点，Release） |
|---|---|---|---|
| 滑动平均 | 随机噪声、读数抖动 | 阶跃边沿被抹圆，孤立毛刺会摊到邻域 | 2 ms（滑动和，O(n) 不是 O(n·k)） |
| 中值 | 孤立毛刺、ADC 偶发跳点 | 窗口越大越"钝"，细节丢失 | 17 ms（窗口夹在 31 点） |

滑动平均用**滑动和**实现：进一个点加、出一个点减，每帧只跟点数成正比，与窗口长度无关。两端窗口被缓冲边界截断时按**实际点数**归一化，不补零——补零会让曲线首尾往下掉一截，看起来像信号真的变了。

中值对每个点都要取窗口内的第 k 大，成本与窗口长度成正比，所以窗口夹在 31 点：再大只是慢，去毛刺效果不再增强（`kernelSize()` 里限的）。

**窗口按时间给，不按点数给。** 界面上是 `滑动平均 10 ms`，内部按窗口内的平均采样间隔换算成点数：

```cpp
// seriesbuffer.cpp：25 kHz 与 25 Hz 用同一个参数，时间常数一致
const double step = (lastTs - firstTs) / double(count - 1);
int k = qRound(windowMs / step);      // 10 ms / 0.04 ms = 250 → 251 点
```

单通道的 ts 是采样序号（间隔 1），`windowMs` 就自然退化成"点数"，同一个 API 两种语义都成立。

**只影响显示。** 滤波发生在 `redrawCharts()` 里，`SeriesBuffer` 和 SQLite 里仍是原始值；OpenGL 卡片走环形 VBO 原始点、不参与滤波，开着滤波时它的徽标会变成「GPU 着色器 · 原始点」，避免并排对比时被当成两条曲线对不上。

![同一套压测数据：关滤波 vs 滑动平均 50 ms](docs/filter-compare.png)

> 上：`滤波：关`，原始采样点里的高频纹波清晰可见；下：`滑动平均 50 ms`，同一路信号只剩趋势（送图耗时仍是 1 ms 量级）。OpenGL 卡片不参与滤波，徽标会变成「GPU 着色器 · 原始点」，两条路径的定位差异一眼能看出来。

脚本化复现/截图用环境变量，它走的是下拉框的同一个信号链路，界面状态不会和数据不一致：

```bash
AO_FILTER=median:10 ./AoMonitor.exe     # ma:10 | ma:50 | median:10 | median:50
```

### OpenGL 那条路（对照用，仍是 60Hz 固定节拍）

| 分组 | 实现 | 每帧做什么 |
|---|---|---|
| QtCharts（CPU 光栅化） | `QLineSeries` + `QChartView` | 30Hz 一次 `replace()`，只画降采样后的点 |
| OpenGL（GPU + 着色器） | `QOpenGLWidget` + VBO + GLSL 330 | 点写进环形缓冲，`glBufferSubData` 只传增量，`glDrawArrays` 一次画完 |

实现要点（`waveformglwidget.h/.cpp`）：

- **3.3 Core Profile + VAO**：`initializeGL()` 里编译 shader、建 VAO/VBO，`paintGL()` 里只绑定 + 画
- **环形顶点缓冲**：65536 个 `vec2`（512 KB），x 分量固定为槽位号，数据只覆盖 y
- **增量上传**：记录上次绘制后的写入区间，只 `glBufferSubData` 这一小段；写指针跨过缓冲尾时拆成两段上传
- **坐标变换在顶点着色器**：`(槽位 - u_left) / u_span` 映射到 NDC，滚动时只改 uniform，不重建顶点
- **跨尾绘制**：可见窗口跨过缓冲尾时，第二段整体 `+65536` 后直接接在第一段后面，两次 `glDrawArrays`
- **线宽**：Core profile 下 `glLineWidth > 1` 不可靠，用三次 `u_yOffset` 微偏移叠出约 2.5 px；边缘靠 4× MSAA
- **背景网格**：第二套最简着色器 + 静态 VBO（5 横 6 竖 `GL_LINES`），每帧只多一次 draw call

### 无人值守自测

```bash
# 启动即开压测、每秒打印"采样率/绘制点数/重绘 fps/送图耗时"、6 秒后退出
AO_SELFTEST=6 AO_STRESS_LEVEL=3 ./AoMonitor.exe

# 顺便抓图（窗口整图 + GL 控件单独一帧）
AO_SELFTEST=6 AO_STRESS_LEVEL=3 AO_SCREENSHOT=D:/tmp/shot.png ./AoMonitor.exe

# 重绘频率可调（1~120，默认 30）
AO_DRAW_FPS=60 ./AoMonitor.exe
```

`AO_STRESS_LEVEL`：1 低（≈2k 点/秒）/ 2 中（≈3k）/ 3 高（≈25k）。手动用时点「压测」按钮循环切档。
日志形如：

```
[selftest] 采样=25048/s  绘制=300 点/30.8 fps/1.35 ms  QtCharts视图=30.8 fps  OpenGL=63.1 fps/0.032 ms
```

---

## 硬件接线

主控为 STM32F103C8T6 最小系统板，上位机通过 **CH340 USB-TTL** 与 MCU 的 USART1 相连。

| STM32 引脚 | 连接对象 | 说明 |
|---|---|---|
| PA9 (USART1_TX) | CH340 RX | 数据上报 |
| PA10 (USART1_RX) | CH340 TX | 接收上位机查询字节 |
| PA0 (ADC1_IN0) | 光敏模块 AO | 模拟量，`GPIO_Mode_AIN`，ADC1 通道 0 |
| PB13 | 光敏模块 DO | 数字量，上拉输入（模块 DO 为开漏输出） |
| PB12 | 有源蜂鸣器 | 低电平触发 |
| PB8 / PB9 | OLED (I2C) | SCL / SDA |

| 光敏模块 | STM32 |
|---|---|
| VCC | 3.3V |
| GND | GND |
| AO | PA0 |
| DO | PB13 |

**串口参数：9600 / 8-N-1，无流控。**

> ⚠️ 江协科技原始工程默认就是 9600；若你自己改过固件波特率，记得让这里的下拉框与 MCU 侧 `USART_BaudRate` 保持一致，否则会出现「串口已打开但一帧都收不到」。

---

## 串口协议（旧版 ASCII 帧，现固件已改为 Modbus RTU）

> ⚠️ 现在仓库里的 STM32 固件（9-2 工程）是 **Modbus RTU 从站**，不主动发任何字节，也不再说 ASCII 了 ——
> 收发参数、寄存器表、主站轮询步骤见下面的 [数据采集（Modbus RTU）](#数据采集modbus-rtu)。
> 这一节保留的是 v1.0~v1.2 的 ASCII 文本帧格式与切帧思路，`FrameParser` 仍在做 legacy 兼容（旧固件/旧录像回放还能用）。

ASCII 文本帧，便于串口助手直接观察：

```
$DATA,<AO>#\r\n
```

| 字段 | 含义 |
|---|---|
| `$` | 帧头 |
| `DATA` | 固定标识 |
| `<AO>` | 十进制无符号整数，PA0 的 12 位 ADC 原始值，0~4095 |
| `#` | 帧尾 |
| `\r\n` | 换行（上位机解析时忽略） |

**上报节奏**

- MCU 每 **200 ms** 主动上报一帧；
- 上位机发来**任意字节**（本程序发 `?`），MCU **立即补发一帧**——「查询一次」按钮就靠这个约定实现。

示例：

```
$DATA,2048#
$DATA,512#
```

### 切帧为什么不能靠 `readAll()` 一次性解析

`QSerialPort::readyRead` 给的是**字节流不是消息流**：一次可能只收到半帧（`$DATA,20`），也可能一次收到三帧半。因此程序内部维护缓冲区：

1. 所有到达字节累积进 `m_rx`（上限 4096 字节，防止坏帧下无限膨胀）；
2. 找 `$` 定位帧头，丢掉之前的噪声；
3. 找 `#` 定位帧尾——**找不到就 `return` 保留缓冲，等下一批数据拼上**（新手最常写错的地方：这里清空缓冲会导致永远拼不出完整帧）；
4. 切出帧后按 `,` 取数值，`toLongLong(&ok)` 用 `ok` 判断解析成败，失败帧丢弃。

---

## TCP 数据源（配合 AOSimulator）

串口之外再开一路 **TCP 客户端**输入，报文体与串口完全一致（现在都是 Modbus RTU 帧），
收到的字节喂给**同一个 `ModbusRtuParser`** —— 波形、大数字、入库、CSV 导出全部复用，
新增的只有一个连接管理类 `TcpClient`。

```
[数据源: 串口│TCP] ──► QSerialPort ─┐
                                    ├─► ModbusRtuParser::feed() ─► frameParsed ─► UI/DB
[数据源: TCP]  ──► TcpClient ───────┘      （切帧逻辑零改动）
```

### 使用

1. 设备卡片左上角「数据源」选 **TCP**（串口控件组会被隐藏）
2. 地址 `127.0.0.1`、端口 `9000`，点「连接 TCP」
3. 状态胶囊变绿显示 `TCP 127.0.0.1:9000`，波形开始滚动

### 与 AOSimulator 联调

```bash
# 终端 1：模拟器监听 9000，默认恒值 2048，200ms 一帧
AOSimulator.exe --autostart

# 终端 2：上位机自动连接（免手点，便于脚本化验证）
set AO_AUTO_TCP=127.0.0.1:9000
AoMonitor.exe
```

模拟器的四种坏帧注入可以直接验证上位机的健壮性：

| 模拟器注入 | 上位机应表现 |
|---|---|
| 无（恒值/正弦） | 波形连续，帧计数稳定 |
| 半包（帧切两段） | 不丢帧（缓冲重组成功） |
| 粘包（3 帧一包） | 一次 `feed` 解析出 3 帧 |
| 垃圾前缀 / 空值帧 | 坏帧被丢弃，已有波形不中断 |

> 注意：AOSimulator 是**单向广播**，不响应「查询一次」的下行 `?` 字节；
> 点击后会在状态栏说明，下一帧自然到达时照常入库。

### 两组控件为什么互斥"显示"而不是只禁用

串口组 + TCP 组同时排在设备卡片一行时，最小宽度合计约 **1540px**，
而卡片只有 **1160px**。早期版本只是 `setEnabled(false)`，结果布局被压到重叠——
串口下拉框里 `COM5 — 蓝牙链接上的标准串行` 的长文本溢出，糊在「波特率」标签上，
看起来像「标准波特率」重影（这个坑值得记：**布局溢出时控件会互相覆盖，不是简单挤压**）。
现在切换时直接 `setVisible()`，一次只放一组，宽度立刻富余。

同一个病根在小窗口下还会复发：窗口缩到最小 1000×680 时，串口组自身也放不下
（下拉框最小 280 + 波特率 120 + 右侧「8 数据位」说明文字）。对应两处调整：

- `chuankouBox` 最小宽 280 → 170（文本过长时按控件宽度裁切，布局不再被顶爆）
- `botelvBox` 最小宽 120 → 88
- 装饰性的「8 数据位 · 无校验 · 1 停止位」从布局里移除，改成设备卡片的 **tooltip**，
  信息不丢，也不占用那一行宝贵的水平空间

验证方式：`MoveWindow` 把窗口强制设成 1000×680，两种数据源各截一张图确认无重叠。

---

## 数据存储

SQLite 数据库文件与 exe 同目录（`QCoreApplication::applicationDirPath() + "/ao_data.db"`），首次启动自动建表：

```sql
CREATE TABLE IF NOT EXISTS light_log (
    id    INTEGER PRIMARY KEY AUTOINCREMENT,
    ts    TEXT    NOT NULL,   -- ISO8601 带毫秒，如 2026-10-28T19:20:31.402
    value INTEGER NOT NULL    -- AO 原始值 0~4095
);
```

写入使用 `prepare` + `bindValue` 参数化，不做字符串拼接（防注入、免转义）。

导出 CSV 时写 UTF-8 **BOM**，否则 Excel 打开中文表头会乱码。

---

## IoT 上报（手写 MQTT 3.1.1 客户端）

网关在串口/TCP 解析出每一帧后，同时把数据发布到 MQTT broker（pub/sub + Topic + QoS）。
**MQTT 客户端没有引第三方库**——`mqttclient.h/.cpp` 手写了精简 MQTT 3.1.1 实现（约 500 行），
覆盖：报文编解码（CONNECT/PUBLISH/PUBACK/SUBSCRIBE/PINGREQ/DISCONNECT + 变字节剩余长度）、
**离线缓存**（未连接时 publish 进队列，上限 500，满丢最老并计数）、
**QoS1 补发**（在途表超时带 DUP=1 重发；重连后先补在途帧再补离线队列）、
**遗嘱 LWT**（非正常掉线由 broker 代发 offline）、心跳与自动重连。

### 界面与配置

设备卡片下方新增「IoT 上报 · MQTT」卡片：Broker 地址/端口 + 连接按钮，
状态胶囊显示连接状态与缓存水位。每帧发布 `ao/gateway/light`（JSON payload，QoS1）；
遗嘱 `ao/gateway/status=offline`（retain，掉线后来者也能看到）。
支持环境变量免手点：`AO_MQTT=host:port` 启动即自动连接。

### 联调（Ubuntu VM 里的 Mosquitto）

```bash
# VM 里起 broker（192.168.5.50）
mosquitto -c /etc/mosquitto/mosquitto.conf -d     # listener 1883 0.0.0.0 + allow_anonymous true
mosquitto_sub -t 'ao/#' -v                        # 订阅观察

# Windows 侧上位机自动连 broker
set AO_MQTT=192.168.5.50:1883
build\AoMonitor.exe
```

### 手写客户端的两个真实坑（联调实测发现）

1. **连接被拒不会触发 `disconnected()`**。QTcpSocket 从未连接成功过时，
   `Connection refused` 只发 `errorOccurred`；重连定时器若只在 `disconnected` 里启动，
   broker 停机期间首次连接失败的客户端会永久卡死 → 错误处理里补启动。
2. **不能用 `isOpen()` 判断能否重连**。连接失败后 openMode 仍是 ReadWrite，
   `isOpen()` 返回 true，重连分支被永久跳过 → 必须查 `state() == UnconnectedState`。

两个坑都在「broker 停机 → 恢复」实测中暴露：修前缓存涨到 191 条后客户端永远 `up 0/3`；
修后 broker 恢复 3 秒内 3 台设备全部重连、191 条缓存排空补发。

### 测试

`tests/test_mqttclient.cpp`（8 用例，FakeBroker 用 QTcpServer 真实环回）：
编解码边界（varint 127/128/16383/16384）、CONNECT+PUBLISH+PUBACK 全流程、
离线缓存补发有序性、QoS1 超时 DUP 重发（packetId 一致）、
遗嘱字段逐字节核对、优雅断开不发遗嘱、异常断开重连。

---

## 数据采集（Modbus RTU）

原来的 `$DATA,<AO>#` ASCII 帧已换成工业标准的 Modbus RTU 二进制帧，上位机做**主站主动轮询**：

```
请求  01 03 00 00 00 01 84 0A        # 从站1 读保持寄存器0，1个
响应  01 03 02 07 3C xx xx           # byteCount=2，值 0x073C=1852
异常  01 83 02 C0 F1                 # 异常码 02 = 非法数据地址
```

| 能力 | 说明 |
|---|---|
| CRC16 | 0xA001，低字节先发，整帧校验结果为 0 |
| 功能码 | 03/04 读、06 写单、10 写多、异常 0x80+func |
| 切帧 | 长度推断为主（凑够就验 CRC）+ 3.5 字符静默兜底 |
| 失步恢复 | 坏 CRC 只跳过起点不删缓冲，避免吞掉后面的真帧 |
| 主站轮询 | 从站地址 / 寄存器地址 / 周期可配，串口与 TCP 共用一条发送路径 |
| 超时重发 | 默认 100ms 超时 + 3 次重发（可配）；收到响应即取消在途重发；耗尽记一次失败 |
| Modbus TCP | 链路下拉选 `TCP·MBAP`：7B MBAP 头 + 长度字段分帧，帧体解析完全复用 RTU；事务 ID 校验丢弃迟到响应 |
| 静默时间 | RTU 串口按波特率算（9600→4ms），RTU over TCP 用固定 10ms；MBAP 走长度字段 |

界面新增「数据采集 · Modbus 主站」卡片。卡片里的「链路」下拉三选一：
`串口 RTU`（走设备卡的串口）/ `TCP·RTU`（RTU 帧套 TCP）/ `TCP·MBAP`（标准 Modbus TCP）。
选后两者时卡片第二行出现 **主机 / 端口 /【连接】**，端口**跟着链路联动**：
`TCP·RTU` → **9502**、`TCP·MBAP` → **9503**（与 AOSimulator 两个从站默认对齐，手填过端口则不覆盖）。
点【开始轮询】会自动先连再从站轮询，不必再回顶部设备卡找链路。
默认轮询周期 **200ms**（与固件 AO 刷新同周期）、超时 **100ms**（9600 下一帧往返约 25ms，留 4 倍余量）、重发 3 次。
状态行实时显示 `轮询中/已停止 · 链路 · 正常帧 N · 异常/坏帧 N · 重发 N 超时 M · 最近值`。

完整接入步骤、报文示例、STM32 从站固件骨架、排错表见 **[ModbusRTU接入步骤.md](ModbusRTU接入步骤.md)**。

![Modbus 主站轮询中](docs/modbus-live.png)

```bash
# 从站（AOSimulator）— RTU over TCP，缺省端口 9502
./build/AOSimulator.exe --modbus --slave-id 1

# 从站 — Modbus TCP（MBAP），缺省端口 9503
./build/AOSimulator.exe --modbus --slave-id 1 --mbap

# 主站无头联调：RTU over TCP（链路在 Modbus 卡片选 TCP·RTU，端口默认 9502）
AO_MODBUS_HOST=127.0.0.1 AO_MODBUS_PORT=9502 AO_MODBUS_POLL=1 ./build/AoMonitor.exe

# 主站无头联调：Modbus TCP（卡片链路自动切到 TCP·MBAP，端口自动变 9503 并自动连接）
AO_MODBUS_TCP=1 AO_MODBUS_HOST=127.0.0.1 AO_MODBUS_POLL=1 ./build/AoMonitor.exe
```

`tests/test_modbusrtu.cpp` 33 个用例：CRC 标准向量、组帧、03/04/06 解析、异常帧、
半包重组、多帧粘连、前导噪声、坏 CRC、静默失步恢复；MBAP 互转/半包/多 ADU/重同步、
MBAP 响应喂 RTU 解析器；超时首帧/收到响应取消/重发耗尽/abort。

---

## UDP 多通道光敏采集（8 通道并发）

推送式采集，与串口/TCP 的请求-应答链路**完全独立**——各自的启停、入库表、曲线和统计。

**并发管线**（对应设计图）：RX 线程解包/序号/时标/分流 → 每通道 SPSC 无锁环形缓冲 → N worker 线程池并行加工 → 主线程按 ts 时基对齐 + 入库 + 曲线。

| 环节 | 实现 |
|---|---|
| 接收 | `SeqReceiver`（RX 线程）：SEQ 23B 定长帧，magic 重同步 + CRC16 坏帧隔离 |
| 可靠性 | `SequenceChecker` 滑窗查丢包/乱序/重复；最新值优先（乱序旧值不覆盖） |
| 分流 | 按 ch push 到 8 个 `SPSCQueue`（原子 head/tail，满则丢不阻塞） |
| 加工 | 8 worker 各自私有 `MultiChannelProcessor`：范围 0~4095 + 死区 + 滑动均值/峰谷/差分/lux |
| 时基对齐 | `TimeAligner` 按 ts 把同刻多通道聚成快照，与到达顺序解耦 |
| 显示 | 8 条曲线（X 轴 = 相对窗口左端的 0~12 s，用报文统一时标对齐）+ 8 行统计表，1s 刷表；曲线同样走 30Hz 缓冲重绘 |

![UDP 8 通道并发采集](docs/udp-multichannel.png)
| 保存 | SQLite `multich_log(ts,ch,value,mean,peak,minv,diff,lux)`；攒 500 ms 后单事务 `execBatch()` 提交（不是每帧一次 `prepare/exec`），可导出 CSV |

界面「多通道光敏采集 · UDP」卡片：设端口（默认 9001）、死区、窗口、lux 满程，点【启动采集】即监听 `0.0.0.0:端口`。

报文为 **SEQ 二进制定长帧 23B**：`magic(A5 5A) + seq(u64) + ts(u64,ms) + ch(u8) + val(u16) + crc16(u16)`，小端序。同一拍所有通道共享 ts，seq 全局递增。

命令行端到端联调：

```bash
# 终端 1：AOSimulator 8 通道 UDP 推流（正弦波形，100ms 一拍）
./AOSimulator.exe --udp 127.0.0.1:9001 --udp-channels 8 --udp-interval 100

# 终端 2：AOMonitor 启动后在多通道卡片点【启动采集】，端口填 9001；
# 或设 AO_UDP_PORT=9001 自动绑定
```

`tests/test_seqpipeline.cpp` 16 个用例：编解码/坏CRC/坏magic/定长切帧/失步重同步/坏帧隔离/序号四类判定/时基对齐/SPSC 满与空。另 `tests/test_multichannel.cpp` 13 用例覆盖旧文本接收器与 processor（保留兼容）。详见 `UDP多通道采集测试手顺.md`。

---

## UDP 多端口采集（每端口 1 通道）

真实设备往往是"一个传感器一个端口"，而不是"一个端口打包八路"。所以另开一条与多通道**同构但分流键不同**的链路：

| 环节 | 多通道（一个 socket） | 多端口（N 个 socket） |
|---|---|---|
| 分流键 | 报文里的 `ch` | **端口号本身**（报文 `ch` 恒 0） |
| 接收 | 1 个 `SeqReceiver` | N 个 `SeqReceiver`，各一份切帧缓冲 |
| 序号流 | 全局一份 | **每端口一份**（各自从自己的起点算） |
| 队列 | 8 条 SPSC | N 条 SPSC（`kMaxPorts = 16`） |
| 加工 | 8 worker 私有 processor | N worker 私有 processor |
| 显示 | 8 曲线 + 统计表 | N 曲线（**只有波形，不摆表格**） |
| 入库 | `multich_log(ts,ch,...)` | `port_log(ts,port,...)`（端口号，不是 0~7） |

三个容易踩的点，都写进了实现和单测：

1. **序号必须按端口独立**。发送端若共用一个全局计数器，每端口看到的序号会以 N 为步长跳变，`SequenceChecker` 会把它当成"每帧丢 N-1 个包"——状态行全是丢包。所以 AOSimulator 多端口模式下 `m_seqPerPort[i]` 各发各的。
2. **一个端口的坏包不能污染另一个端口的字节流**。每个 `SeqReceiver` 自带 `QByteArray m_buffer`，失步重同步只在自己那条流里做。
3. **端口被占用不能整体失败**。`start()` 逐端口绑定，成功几个就起几个 worker，失败端口通过 `pipelineError` 报到状态栏；`status()` 里的 `portsBound/portCount` 就是 `10/10` 这种显示。

```bash
# 终端 1：AOSimulator 多端口推流（默认 9001~9010，每端口 1 通道，100ms 一拍）
./AOSimulator.exe --udp-multi 127.0.0.1:9001 --udp-port-count 10 --udp-interval 100

# 终端 2：AOMonitor 顶部「数据源」选 UDP多端口 → 卡片里点【启动采集】
#        或 AO_UDP_PORTS=9001:10 启动即自动绑（用于截图/脚本化）
```

`tests/test_udpportpipeline.cpp` 4 个用例（真实 UDP 环回）：10 端口全绑定并按端口分流到正确槽位、每端口序号流互不干扰（`lost/outOfOrder/duplicate` 均为 0）、端口被占用时其余照常收、`stop()` 后端口可立刻重新绑定。

---

## TCP 采集网关（Linux epoll 四层架构）

前六种数据源都是「上位机自己连设备」，一台设备一条链路，几十台就得上几十个 socket + 线程。Windows 没有 `epoll`，所以把「多设备长连接接入」拆成独立 Linux 服务 `ao-gateway`（源码在本仓库 `server/`，详见 `server/README.md`），AOMonitor 只消费它的 REST + SSE。

![网关联调](docs/gateway-live.png)

| 层 | 干什么 | 关键实现 |
|---|---|---|
| 1 连接管理 | 单线程 `epoll` ET 事件循环，几十~几百台设备长连接 | `accept4(SOCK_NONBLOCK)` + `recv()` 到 `EAGAIN`；每连接一个 `Framer` 切 27B 定长帧，magic 重同步 + CRC16 |
| 2 接收缓冲 | 按 `device_id` 分发到预分配槽位，接收线程只解包打时标 | `DeviceTable[512]`，每槽 `BoundedRing(4096)`，满则丢旧计数，绝不阻塞采集线程 |
| 3 处理 | 固定线程池按 `slot_index % workers` 分片 | 每设备只被一个 worker 碰，告警阈值判定零共享；私有 pending + 本地 spill 文件背压 |
| 4 对上 | 独立线程 HTTP：`/api/status` 走原子缓存，`/api/history` 按天分库查 | `/api/stream` SSE 推实时帧；`/api/alerts`、`/api/config`、内置 `/` Canvas 页 |

落库侧：SQLite WAL + `synchronous=NORMAL`，单写线程预编译 `INSERT`，`BEGIN IMMEDIATE … COMMIT` 每事务 800 条；表 `samples` 主键 `(device_id, ts, seq)` `WITHOUT ROWID`，按 UTC 天 `ATTACH` 成 `ao_YYYYMMDD.db`。

AOMonitor 这边（`gatewayclient.h/.cpp`）只有一个 `QNetworkAccessManager`：
- `/api/stream` 长连接，增量按行解析 `data: {d,t,v,s,a}` → `sample()` → 进 `QMap<int, SeriesBuffer>`（按 `device_id` 分线，`QMap` 保图例序）→ 绘图照旧交给 30Hz 定时器，SSE 抖动不影响刷新率；
- `/api/status` 1 s 一次，更新卡片底部状态行（在线设备数 / TCP 连接条数 / 帧 / 入库 / 批次 / 队列 / 背压落盘 / 回放 / 坏帧）；在线设备数按 `devices[]` 里 `online==1` 统计，`connections` 只是 TCP 连接条数，一条连接可承载多台设备；
- SSE 断了 2 s 自动重连；主动「断开网关」不重连。

```bash
# VM/服务器起网关（Ubuntu：sudo apt install libsqlite3-dev）
cd server && cmake -S . -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build -j
./build/ao-gateway --tcp-port 9100 --http-port 8080 --data-dir ./data --workers 4 --batch 800

# 压测：40 设备 × 100Hz；再叠 60 设备 × 500Hz（实测 ~30k 帧/秒，零丢数）
./build/ao-stress --devices 40 --rate 100 --duration 10 --port 9100 --base-id 1
./build/ao-stress --devices 60 --rate 500 --duration 20 --port 9100 --base-id 100

# 上位机：数据源选「TCP网关(epoll)」填地址端口；或脚本化直接连
AO_GW_URL=192.168.5.50:8080 ./AoMonitor.exe
```

两个真坑（都修了，截图验证过）：
1. **`QChart` 不会给后加的 `QLineSeries` 自动挂坐标轴**。`/api/stream` 按需创建曲线，`addSeries()` 之后必须 `attachAxis(x)` + `attachAxis(y)`，否则图例有名字、画面一条线都没有。
2. **SSE 是单消费者**（网关侧 `liveStream()` 共享环形队列，谁 pop 谁拿走）。GUI 和浏览器同时看实时流时只有一方能收到样本，`/api/status` 不受影响；要多路广播得在网关侧改成每连接一份缓冲。

`tests/test_gatewayclient.cpp` 2 个用例（`QTcpServer` 假 HTTP/SSE 服务环回）：分两包到达的 SSE 增量解析 3 条样本 + alert 标志 + `/api/status` JSON 触发 `statusUpdated`；主动断开不发重连。

---

## 依赖

| 项 | 版本 / 说明 |
|---|---|
| Qt | **6.5+**（开发使用 6.8.3 LTS） |
| Qt 模块 | `Core`、`Widgets`、**`SerialPort`**、**`Charts`**、**`Sql`** |
| 编译器 | Windows: MinGW 13.1 64-bit；Linux: GCC |
| 构建 | CMake ≥ 3.19 + Ninja（或 MinGW Makefiles / Make） |

> `SerialPort`、`Charts` 不在 qt6-base 里，必须单独安装：
>
> - 官方在线安装器：勾选 `Qt Serial Port` 与 `Qt Charts`
> - 命令行补装（aqtinstall）：
>   ```bash
>   python -m aqt install-qt windows desktop 6.8.3 win64_mingw -m qtserialport qtcharts -O D:/Qt --archives qtserialport qtcharts
>   python -m aqt install-qt linux desktop 6.8.3 linux_gcc_64 -m qtserialport qtcharts -O ~/Qt
>   ```
> - Ubuntu 包管理器：
>   ```bash
>   sudo apt install qt6-base-dev qt6-serialport-dev qt6-charts-dev libgl1-mesa-dev
>   ```

---

## 编译

### Windows（Qt Creator）

1. 打开 `CMakeLists.txt`，Configure Project 时选 `Desktop Qt 6.8.3 MinGW 64-bit`；
2. `Ctrl+B` 构建，`Ctrl+R` 运行。

### Windows（命令行）

```bash
# 把 MinGW、Qt、CMake、Ninja 加进 PATH
export PATH="/c/Program Files/CMake/bin:/d/Qt/Tools/mingw1310_64/bin:/d/Qt/6.8.3/mingw_64/bin:$PATH"

cmake -S . -B build-release -G Ninja \
      -DCMAKE_BUILD_TYPE=Release \
      -DCMAKE_PREFIX_PATH=D:/Qt/6.8.3/mingw_64
cmake --build build-release
```

配置期若打印 `Configuring with Qt 6.8.3 (major 6)`，说明找对了 Qt。

> 改配色：直接编辑 `theme.qss` 后重新构建即可 —— `theme.qrc` + `set(CMAKE_AUTORCC ON)` 会自动把它编进 `:/theme.qss`，不需要额外的部署步骤。

### Linux

```bash
sudo apt update
sudo apt install -y build-essential cmake ninja-build \
                    qt6-base-dev qt6-serialport-dev qt6-charts-dev \
                    libgl1-mesa-dev libxkbcommon-dev

cmake -S . -B build-linux -DCMAKE_BUILD_TYPE=Release
cmake --build build-linux -j$(nproc)
./build-linux/AoMonitor
```

Linux 上用串口需要 `dialout` 权限，**加完组必须重新登录**：

```bash
sudo usermod -aG dialout $USER
```

> ⚠️ Windows 与 Linux 的构建目录不可混用（`CMakeCache.txt` 存的是绝对路径），本工程约定 Windows 用 `build*`、Linux 用 `build-linux`。

---

## 使用步骤

1. 板子上电，跑固件（9600 波特率那版），CH340 插 USB；
2. 启动程序，串口下拉框选中 `COM4 — USB-SERIAL CH340`，波特率 `9600`；
3. 点 **打开串口** → 按钮变「关闭串口」，`AONumber` 每 200 ms 跳数，波形从左往右生长；
4. 遮挡/移开光源观察数值变化；
5. 点 **查询一次** → 发一个 `?`，STM32 立刻补发一帧，`AONumber_2` 更新且该值写入数据库；
6. **导出数据** → 选路径存 CSV；**清空数据** → 确认后清表。

数据库位置：exe 同目录 `ao_data.db`，可用 [DB Browser for SQLite](https://sqlitebrowser.org/) 打开查看。

### 常见问题

| 现象 | 原因 |
|---|---|
| 打开串口报「被其他程序占用」 | 串口被独占。关掉串口调试助手（UWP 版关窗不退出进程，需任务管理器结束）、另一份本程序实例、虚拟机 USB 直通 |
| 串口打开但一帧都收不到 | 波特率不匹配（本机固件应为 9600）；或 TX/RX 接反 |
| 数值恒为 0 或 4095 | AO 未接线 / 光敏模块供电异常；用万用表量 AO 对 GND 电压应在 0~3.3V 变化 |
| 波形不动 | ① 数据没进缓冲（数据源没连/没点轮询）；② 单通道横轴窗口必须 `setRange(min, min+299)` 整体平移，只改一头新数据就落在可视范围外；③ 看脚注「采样 N/s」，为 0 就是没数据 |
| Linux 打开串口 `Permission denied` | 未加 `dialout` 组或未重新登录 |
| TCP「连接被拒绝」 | AOSimulator 没启动或端口不对（默认 9000）；同机环回不受防火墙影响，跨机需放行入站 |
| 新构建目录里 exe 起不来：`无法定位程序输入点 _Z11qt_assert_xPKcS0_S0_i`，退出码 `0xc0000139` | exe 旁没有 Qt DLL，Windows 沿 PATH 命中了 `C:\Program Files\010 Editor` 自带的 Qt **6.4.3**（系统 PATH 恒在用户 PATH 前，调顺序无用）。`CMakeLists.txt` 已给每个可执行目标挂 POST_BUILD `windeployqt`，**构建一次即可**；只跑 ctest 不构建就会踩这个 |

---

## 目录结构

```
AOMonitor/
├── CMakeLists.txt          # Qt6 + SerialPort + Charts + Sql + Network + OpenGL，AUTORCC 打包主题
├── main.cpp                # QApplication + applyTheme()（Fusion + 深色 QPalette + theme.qss）
├── mainwindow.h/.cpp       # 业务主体：七种数据源、卡片联动、图表深色化、数据库、导出
├── mainwindow.ui           # 卡片式布局（QScrollArea 包住 mainLayout，防控件互相覆盖）
├── theme.qss / theme.qrc   # 界面主题（卡片、圆角、字号、按钮主次、状态胶囊），编译进 :/theme.qss
├── waveformglwidget.h/.cpp # QOpenGLWidget 波形：VAO + 环形 VBO + GLSL 330 + 网格 + 60Hz 重绘
├── frameparser.h/.cpp      # 旧版 ASCII 帧解析（legacy 兼容，28 用例）
├── modbusrtu.h/.cpp        # Modbus RTU/MBAP 编解码 + 长度推断切帧 + 主站重试控制器
├── mqttclient.h/.cpp       # 手写 MQTT 3.1.1：QoS1、离线缓存、遗嘱、自动重连
├── seqproto.h/.cpp         # UDP 二进制 SEQ 帧（23B：magic/seq/ts/ch/val/CRC16）
├── seqreceiver.h/.cpp      # RX 线程：bind、切帧、magic 重同步、CRC 校验
├── sequencechecker.h/.cpp  # 滑动窗口：丢包/乱序/重复统计 + 最新值优先
├── spscqueue.h             # SPSC 无锁环形缓冲（原子 head/tail + 缓存行对齐）
├── udppipeline.h/.cpp      # RX 线程 → 8 SPSC → 线程池加工 → 主线程时基对齐
├── udpportpipeline.h/.cpp  # 多端口版：N 个 socket（每端口一份序号流）→ N 条 SPSC → N worker
├── tcpclient.h/.cpp        # TCP 数据源：连接管理 + 吐字节，不碰 UI，可环回单测
├── gatewayclient.h/.cpp    # 采集网关客户端：SSE 增量解析 + /api/status 轮询 + 断线重连
├── server/                 # Linux 采集网关 ao-gateway（epoll ET/线程池/WAL/分库/REST/SSE）
├── tests/                  # 9 个测试目标：帧解析/TCP/MQTT/Modbus/UDP 多通道/多端口/缓冲/网关
├── AoMonitor_zh_CN.ts      # 中文翻译源
├── dist/                   # windeployqt 打包产物（免安装即用）
└── README.md
```

### 关键设计点

- **`chartArea` 控件提升**：`.ui` 里放普通 `QWidget` 占位，Promote 成 `QChartView`（头文件 `<QtCharts/QChartView>`），界面仍可用 Designer 拖布局。
- **对象树管理内存**：`m_serial = new QSerialPort(this)`，父对象析构自动回收，`~MainWindow` 只 `delete ui`。
- **`m_pendingLog` 标志法**：点「查询一次」置位，下一帧解析成功即入库并清标志——200 ms 自动帧照常显示但不落库。
- **平台无关**：串口名走 `QSerialPortInfo::availablePorts()` 枚举，不硬编码 `COM4`，同一份代码 Windows/Linux 都能跑。
- **样式与逻辑解耦**：QSS 只按 objectName 选择器改观感，改主题不碰业务代码；`theme.qss` 走 Qt 资源编译进 exe，不额外增加部署文件。

---

## Roadmap

- [x] 深色主题 / 卡片式布局
- [x] OpenGL + GLSL 波形渲染与帧率对比
- [x] TCP 数据源（与串口共用同一个解析器，配 AOSimulator 做无硬件回归）
- [x] Modbus RTU 主站（串口 / TCP·RTU / TCP·MBAP，超时重发）
- [x] MQTT 3.1.1 客户端（QoS1 + 离线缓存 + 遗嘱，兼做订阅数据源）
- [x] UDP 8 通道并发采集（SEQ 二进制帧 + SPSC 无锁队列 + 线程池 + 时基对齐）
- [x] UDP 多端口采集（每端口 1 通道，默认 9001-9010，端口独立序号流 + 多路波形）
- [x] Linux epoll 采集网关（四层架构 + REST/SSE + WAL 按天分库 + 背压回放）与上位机接入
- [x] 七种数据源切换与显示区联动
- [ ] 波形支持暂停 / 缩放 / 多曲线
- [ ] 按时间段查询历史数据并回放
- [ ] 采集参数可配置（上报周期、量程标定）
- [ ] 浅色 / 深色主题切换
- [ ] 打包安装程序（Inno Setup）

---

## License

个人学习项目，可自由参考。若引用江协科技教程代码，请遵循其原始授权。
