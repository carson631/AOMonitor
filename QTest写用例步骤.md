# 在 AOMonitor 里写一条 QTest 用例（含 QSignalSpy）

> 本文所有代码都在 `tests/test_ao_monitor.cpp` 里实跑过，全量 **28 用例全绿**。
> 演示用例：`testSpyWaitsForAsyncSignal()`（第 220 行），覆盖现有 27 条都没测的**异步信号**场景。

---

## 0. 先认清骨架：QTest 靠三样东西跑起来

打开 `tests/test_ao_monitor.cpp`，只要这三样齐了，不用写 `main`：

```cpp
class TestAoMonitor : public QObject {
    Q_OBJECT            // ① 必须：没有它 moc 不生成元对象，槽函数不会被自动发现
private slots:          // ② 必须：只有 private slots 会被自动当成测试用例
    void testSingleFrame();
};

QTEST_GUILESS_MAIN(TestAoMonitor)     // ③ 必须：提供 main + 事件循环（无 GUI 版）
#include "test_ao_monitor.moc"        // ④ 必须：单文件类的 moc 产物必须手动 include
```

点破两个新手最容易懵的点：

- **没有 `private slots:` 前缀的函数不会被跑**，哪怕名字叫 `testXxx`。QTest 靠 Qt 的元对象系统反射枚举槽，不靠命名约定（命名约定只决定顺序和过滤，不决定是否执行）。
- **`#include "xxx.moc"` 是编译器硬要求**，因为这个类定义在 .cpp 里，moc 生成的代码只能被这么塞回来。漏了它报 `undefined reference to vtable for TestAoMonitor`。

`QTEST_GUILESS_MAIN` vs `QTEST_MAIN`：前者只要 `QCoreApplication`（无 QWidget），后者要 `QApplication`。`FrameParser` 不碰界面，所以用 GUILESS，跑得更快、无需显示器。

---

## 1. 第一步：先定一个可观测的“契约”，再写代码

写测试前先回答一个问题：**这个用例断言什么？**

坏例子：“测试异步解析”——不是契约，是愿望。
好例子：**50ms 后喂入 `$DATA,777#`，`frameParsed` 必须发 1 次，且参数为 777**。

契约必须满足三条：

1. **可观测**：只通过公开接口观察（信号、返回值、公开方法）。不要 `#define private public`，不要去读私有成员。
2. **可失败**：存在让这条断言变红的真实 bug（比如信号被队列连接吞掉、参数写错类型）。
3. **不依赖时序巧合**：不用 `sleep(100)` 赌时间，用 `wait()` / `QTRY_*` 等条件成立。

我在这次新增的用例里选的契约，就是现有测试的**盲区**：现有 27 条全是「`feed()` 一调用、信号立刻发」的同步路径，而真实串口 `readyRead` 什么时候来是不确定的。信号一旦走队列连接（跨线程场景，见 `Qt面试学习计划` 第 3 周），同步断言就会全部失效。

---

## 2. 第二步：声明槽函数

在 `TestAoMonitor` 类里加一行（第 41 行）：

```cpp
private slots:
    void testSignalArgsViaSpy();
    void testSpyWaitsForAsyncSignal();      // QSignalSpy::wait() 等异步信号
```

只有声明、没有定义 → 链接报 `undefined reference to TestAoMonitor::testSpyWaitsForAsyncSignal()`。
只有定义、没有声明 → 编译报 `no declaration matches`。

---

## 3. 第三步：用例主体，固定四段式

**不需要改 CMakeLists**——测试目标已经把整个 `tests/test_ao_monitor.cpp` 编进去了（`qt_add_executable(aomonitor_tests tests/test_ao_monitor.cpp ...)`）。加用例只是加函数。

```cpp
// QSignalSpy 进阶：信号是异步来的，用 wait() 等
void TestAoMonitor::testSpyWaitsForAsyncSignal()
{
    // 【第 1 段】Arrange：造被测对象 + 挂监听
    FrameParser p;
    QSignalSpy spy(&p, &FrameParser::frameParsed);

    // 【第 2 段】Act：驱动，且刻意做成异步
    QTimer::singleShot(50, &p, [&p]() { p.feed("$DATA,777#"_qba); });

    // 【第 3 段】Assert（前置状态）：此刻信号还没发生
    QCOMPARE(spy.count(), 0);

    // 【第 4 段】Assert（结果）：等到信号，再验参数
    QVERIFY(spy.wait(1000));                                // 最多等 1s
    QCOMPARE(spy.count(), 1);
    QCOMPARE(spy.at(0).at(0).value<qint64>(), qint64(777));
}
```

需要补一个头文件（第 13 行）：

```cpp
#include <QSignalSpy>
#include <QTimer>
```

### 每行在干什么

| 行 | 作用 | 写错的后果 |
|---|---|---|
| `FrameParser p;` | 栈上对象，函数结束自动析构 | 用 `new` 又忘记 `delete`，泄漏；QTest 不会替你回收 |
| `QSignalSpy spy(&p, &FrameParser::frameParsed);` | 内部 `connect` 到该信号，每发一次往列表里追加一条参数列表 | 传错对象指针（比如传 `this`）→ 永远 0 条，测试假绿 |
| `QTimer::singleShot(50, &p, lambda)` | 50ms 后在 `p` 所属线程投递一次调用，**必须指定 context 对象**（`&p`） | 省略 context 重载在跨线程时会在错误线程执行 |
| `[&p]() { p.feed(...); }` | 按引用捕获（`p` 活到 `wait()` 返回，安全） | 若对象可能先死，必须按值捕获或用 `QPointer` |
| `spy.count() == 0` | 证明“信号不是同步来的”，防止用例退化成同步测试 | 少了这句，异步没测到也看不出来 |
| `spy.wait(1000)` | **进入局部事件循环**，直到信号到达或 1s 超时，返回 bool | 用 `QTest::qWait(1000)` 只是干等，信号没来也照样往下跑，断言失败信息更差 |
| `spy.at(0).at(0).value<qint64>()` | 第 0 次发射的第 0 个参数，转成 qint64 | 类型写错 → 返回默认值 0，**不报错**（见第 5 节的坑） |

---

## 4. 第四步：QSignalSpy 的完整 API，够用的一张表

| 写法 | 含义 | 备注 |
|---|---|---|
| `QSignalSpy spy(obj, &Cls::sig);` | 构造即开始记录 | `spy.isValid()` 为 false 说明签名不匹配，**先断言它** |
| `spy.count()` / `spy.size()` | 累计发射次数 | 不会自动清零，`spy.clear()` 可手动清 |
| `spy.at(i).at(j)` | 第 i 次发射的第 j 个参数（`QVariant`） | `j` 从 0 开始，`at(i).size()` 是参数个数 |
| `spy.at(i).at(j).value<T>()` | 转成业务类型 | 类型不匹配静默返回 `T{}` |
| `spy.first()` / `spy.last()` | 第一次 / 最后一次的参数列表 | 等价 `at(0)` / `at(count()-1)` |
| `spy.wait(ms)` | 阻塞等下一次信号，跑事件循环，返回 bool | **异步场景唯一正确姿势** |
| `spy.isValid()` | 信号签名是否被成功解析 | 重载信号必须用 `QOverload<int>::of(&Cls::sig)` 消歧 |
| `QSignalSpy spy2(&p, &FrameParser::frameParsed);` | 允许同一信号挂多个 spy | 断言“不同消费者各收到一次”时有用 |

### 断言“信号没发”的正确姿势

`QCOMPARE(spy.count(), 0)` 只证明**到此刻为止**没发。如果被测代码是靠定时器 30ms 后误发，这条断言会误判通过。要证明“确实不发”，必须给它时间但不等信号：

```cpp
QTest::qWait(100);              // 干等 100ms，让事件循环转起来
QCOMPARE(spy.count(), 0);        // 这 100ms 内也没发
```

`qWait` 和 `spy.wait` 的区别：**qWait 等时间，spy.wait 等事件**。断言“不该发生”用前者，断言“该发生”用后者。

---

## 5. 五个会让你假绿的坑（都踩过）

| # | 坑 | 症状 | 修法 |
|---|---|---|---|
| 1 | **`value<T>()` 类型不匹配** | 期望 777，实际拿到 0，但断言写的是 `0` 时还会通过 | 参数类型一律跟信号声明一致（这里是 `qint64`，别写 `int`） |
| 2 | **spy 构造晚于信号发射** | `count()` 恒为 0 | spy 必须在触发动作**之前**构造 |
| 3 | **信号参数是自定义类型未注册** | `spy.count()` 有值但 `at(0).at(0)` 是无效 `QVariant` | `Q_DECLARE_METATYPE(MyType)` + `qRegisterMetaType<MyType>()`（构造函数里做一次） |
| 4 | **重载信号没消歧** | 编译报 `no matching function` 或 `isValid()` 为 false | `QSignalSpy(obj, QOverload<int>::of(&Cls::sig))` |
| 5 | **跨线程队列连接下直接 `count()`** | 恒为 0（信号还在对端线程的事件队列里） | `spy.wait(...)` 或 `QTRY_COMPARE(spy.count(), 1)`（后者会自动重试 5s） |
| 6 | **被测对象是栈对象但信号里有 `deleteLater`** | 偶发崩溃 | 用 `QPointer` 或把对象放堆上并用 `QScopedPointer` |

`QTRY_COMPARE(spy.count(), 1)` 是 `wait` 的加强版：默认 5s 内反复重试，直到成立或超时。**不确定耗时的异步场景优先用它**，比手写 `wait(ms)` 抗抖动。

---

## 6. 第五步：编译与运行（你的 cmd 窗口）

```cmd
:: 1. 编译（只编测试目标，快）
cmake --build build --target aomonitor_tests

:: 2. 看新用例有没有被注册（应能在列表里看到 testSpyWaitsForAsyncSignal）
build\aomonitor_tests.exe -functions

:: 3. 只跑这一条
build\aomonitor_tests.exe testSpyWaitsForAsyncSignal

:: 4. 全量
build\aomonitor_tests.exe -o ut_result.txt,txt
```

**cmd 里不要写 `./`**，那是 bash 语法。要写相对路径的点，用 `.\build\aomonitor_tests.exe`。

### 实测输出

```
********* Start testing of TestAoMonitor *********
Config: Using QtTest library 6.8.3, Qt 6.8.3 (x86_64-little_endian-llp64 shared (dynamic) release build; by GCC 13.1.0), windows 11
PASS   : TestAoMonitor::initTestCase()
PASS   : TestAoMonitor::testSpyWaitsForAsyncSignal()
PASS   : TestAoMonitor::cleanupTestCase()
Totals: 3 passed, 0 failed, 0 skipped, 0 blacklisted, 52ms
```

全量：`Totals: 28 passed, 0 failed`（原 27 + 新 1）。`initTestCase` / `cleanupTestCase` 也是 PASS 项，所以单跑一条会显示 3 passed——**别被这个数字误导成"跑了 3 条业务用例"**。

---

## 7. 第六步：故意让它红一次，学会读失败输出

这一步不能跳过。**只见过绿的测试工程师，遇到红会瞎改。**

把断言的期望值从 `777` 改成 `778`，重编再跑：

```diff
-    QCOMPARE(spy.at(0).at(0).value<qint64>(), qint64(777));
+    QCOMPARE(spy.at(0).at(0).value<qint64>(), qint64(778));
```

真实输出（我跑出来的，不是我编的）：

```
FAIL!  : TestAoMonitor::testSpyWaitsForAsyncSignal() Compared values are not the same
   Actual   (spy.at(0).at(0).value<qint64>()): 777
   Expected (qint64(778))                    : 778
D:/project/QT/AOMonitor/tests/test_ao_monitor.cpp(231) : failure location
Totals: 2 passed, 1 failed, 0 skipped, 0 blacklisted, 54ms
```

读法：

- `Actual : 777` ——**被测代码没问题，信号确实发了 777**，是我期望值写错。这一条信息就决定了排查方向。
- `failure location` 给的是**断言行**，不是 bug 行。测试显示第 231 行，说明要看的是「为什么期望 778」，不是「为什么这里比较失败」。
- 进程**退出码非 0**（这里是 1），所以 ctest / CI 能感知失败。

反例——如果是信号没发出来，输出长这样（`QVERIFY(spy.wait(...))` 失败）：

```
FAIL!  : ... QVERIFY(spy.wait(1000)) returned FALSE
```

这时候才该去查被测代码：是不是连接没建、是不是对象先析构了、是不是信号在别的线程。

---

## 8. 第七步：确认这条用例真的覆盖到了代码

写完跑绿不等于有效。**跑覆盖率看新用例有没有真的进入目标函数**：

```cmd
:: 需要先按《QTest执行手顺.md》第 7 节配置 build-cov 并开启 ENABLE_COVERAGE
cd build-cov
cmake --build . --target aomonitor_tests
aomonitor_tests.exe
python -m gcovr -r .. --object-directory CMakeFiles/aomonitor_tests.dir ^
       --filter frameparser --exclude-throw-branches ^
       --exclude-unreachable-branches --txt-metric branch --txt
```

当前 `frameparser.cpp` 是 **31/31 行、21/21 分支**全覆盖。你新增用例后如果某些行从绿变红（不可能，只会更绿），说明环境有问题；如果分支数涨了但没被覆盖，说明还有没测到的分支——这就是写用例的价值所在：**覆盖率不涨，说明你在重复测已经测过的东西**。

---

## 9. 三条判断标准：什么时候该用 QSignalSpy，什么时候不该

1. **该用**：被测类的主要输出是信号（`FrameParser`、`TcpClient` 都是这种设计）。不用 spy 就只能断言私有成员，等于白箱耦合。
2. **该用**：要验证**没发**信号（坏帧被丢弃）或**发了几次**（一包三帧）。lambda 计数也能做，但 spy 自带参数历史和 `wait()`。
3. **不该用**：返回值就能完整表达契约的（`FrameParser::formatValue` 是纯函数，直接 `QCOMPARE` 返回值即可，挂 spy 是脱裤子放屁）。

---

## 10. 练习：照这个套路自己加三条

不要我写，你自己写，写完跑 `-functions` 确认被注册、跑 `ctest` 确认全绿、跑 gcovr 确认覆盖：

1. **`testSpyTwoConsumers`**：同一信号挂两个 spy，验证两边各收到同样的 2 条参数（面试讲“信号槽是一对多”时的实证）。
2. **`testNoSignalOnIncompleteFrame`**：喂 `$DATA,12` 后 `QTest::qWait(100)`，断言 `spy.count() == 0` 且 `p.buffered() == 8`（练“断言不发生”）。
3. **`testSpyOverloadDisambiguation`**：给 `FrameParser` 临时加一个重载信号 `frameParsed(int)`（或用 `TcpClient::connected`），用 `QOverload<qint64>::of(...)` 消歧构造 spy（练第 5 节的坑 4）。

第 3 条做完你就彻底掌握 `QSignalSpy` 了——**重载信号消歧是初学者最常卡的地方**，也是面试里能具体描述的技术细节。

---

## 附：这次改动的文件

| 文件 | 改动 |
|---|---|
| `tests/test_ao_monitor.cpp` | +`#include <QTimer>`；+ 声明 `testSpyWaitsForAsyncSignal`（第 41 行）；+ 用例实现（第 220 行） |
| `CMakeLists.txt` | **无需改动**（测试目标是整文件编译） |

用例数：27 → 28，`ctest` 2/2 目标全绿。
