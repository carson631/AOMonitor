# AOMonitor QTest 单元测试执行手顺

> 适用环境：Windows + Qt 6.8.3 (MinGW) + Ninja + CMake ≥ 3.19
> 测试目标：`aomonitor_tests`（28 个用例，覆盖 FrameParser 切帧/坏帧/缓冲上限/格式化）
> `aomonitor_tcp_tests`（7 个用例，TCP 客户端环回/半包/下行/断连）

**本文每个命令都给出两套写法：**

- **CMD** —— Windows 原生 cmd.exe（你从开始菜单打开的「命令提示符」）
- **Git Bash** —— 随 Git for Windows 安装的 bash（WorkBuddy / VS Code 终端里那个）

两套混着用也能跑，但**同一个终端里不要混**：`export`/`set` 设的环境变量互不认识，
`./` 前缀也只有 bash 认。下面按哪个终端选哪段，别抄错。

---

## 1. 环境准备（每次新开终端都要做）

Qt 的 bin 和 MinGW 的 bin 必须在 PATH 里，否则报 `找不到 Qt6Core.dll`。

**CMD：**

```cmd
set PATH=D:\Qt\6.8.3\mingw_64\bin;D:\Qt\Tools\mingw1310_64\bin;%PATH%
set QT_QPA_PLATFORM=offscreen
```

**Git Bash：**

```bash
export PATH="/d/Qt/6.8.3/mingw_64/bin:/d/Qt/Tools/mingw1310_64/bin:$PATH"
export QT_QPA_PLATFORM=offscreen   # 不弹窗口，CI 也能跑
```

> 注意：MinGW 工具链路径以 `D:\Qt\Tools\` 下实际目录为准（本机为 `mingw1310_64`）。
> CMD 里写 `%PATH%`，Git Bash 里写 `$PATH`；CMD 用反斜杠 `\`，bash 用 `/d/...` 形式。

## 2. 配置（CMake configure）

**CMD：**

```cmd
cd /d D:\project\QT\AOMonitor
cmake -S . -B build-test -G Ninja -DCMAKE_PREFIX_PATH=D:/Qt/6.8.3/mingw_64
```

**Git Bash：**

```bash
cd /d/project/QT/AOMonitor
cmake -S . -B build-test -G Ninja -DCMAKE_PREFIX_PATH=D:/Qt/6.8.3/mingw_64
```

- 只需执行一次；改了 CMakeLists.txt 或换编译器后重新执行。
- `build-test` 与日常开发用的 `build` 目录互不干扰。
- CMake 的 `-DCMAKE_PREFIX_PATH` 两套写法完全一样（CMake 自己认 `/`）。

## 3. 构建

**CMD：**

```cmd
cmake --build build-test
```

**Git Bash：**

```bash
cmake --build build-test
```

增量构建，只重编改动过的文件。两个测试目标（`aomonitor_tests`、
`aomonitor_tcp_tests`）会与主程序一起编译，**不用单独指定**。

## 4. 运行测试（三种方式，任选其一）

### 方式 A：ctest（推荐，CI 标准做法）

**CMD：**

```cmd
ctest --test-dir build-test -V
```

**Git Bash：**

```bash
ctest --test-dir build-test -V
```

`-V` 显示详细输出。本工程 ctest 注册了 **2 个测试目标**，正常输出形如：

```
1/2 Test #1: aomonitor_tests ..................   Passed    0.17 sec
2/2 Test #2: aomonitor_tcp_tests ..............   Passed    4.62 sec
100% tests passed out of 2
```

用例总数 28 + 7 = 35。只看某个目标：加 `-R aomonitor_tests` 或 `-R aomonitor_tcp_tests`。

### 方式 B：直接运行测试 exe + 结果输出到文件

**CMD：**

```cmd
build-test\aomonitor_tests.exe -o ut_result.txt,txt
```

**Git Bash：**

```bash
./build-test/aomonitor_tests.exe -o ut_result.txt,txt
```

> **两个高频坑：**
> - **CMD 不认 `./`**。写成 `./build-test/aomonitor_tests.exe` 会报
>   `'.' 不是内部或外部命令，也不是可运行的程序`。要么去掉 `./`（推荐），
>   要么用 `.\build-test\aomonitor_tests.exe`（cmd 的反斜杠路径）。
> - 本工程测试 exe 是 **GUI 子系统**，直接双击或在控制台直跑**看不到任何输出**，
>   必须用 `-o 文件,txt` 把结果落盘，或者走方式 A 的 ctest。

打开 `ut_result.txt`，末尾一行应为：

```
Totals: 28 passed, 0 failed, 0 skipped, 0 blacklisted
```

### 方式 C：只跑某一个用例（调试单个函数）

**CMD：**

```cmd
build-test\aomonitor_tests.exe testHalfPacketAcrossFeeds -o ut_one.txt,txt
```

**Git Bash：**

```bash
./build-test/aomonitor_tests.exe testHalfPacketAcrossFeeds -o ut_one.txt,txt
```

函数名 = test 文件里 `private slots` 下的名字，**带 `test` 前缀**（如
`testHalfPacketAcrossFeeds`、`testBadFramesDropped`、`testFormatValue`），
不是 `QTest::newRow("...")` 里的行名。拿不准就直接
`build-test\aomonitor_tests.exe -functions` 列一遍（见第 5 节）。
数据驱动用例后缀 `_data` 会被自动带上，不用自己写。

## 5. 常用辅助命令

| 目的 | CMD | Git Bash |
|---|---|---|
| 列出全部用例名 | `build-test\aomonitor_tests.exe -functions` | `./build-test/aomonitor_tests.exe -functions` |
| 输出 XML（CI 报表） | `... -o result.xml,xunitxml` | `... -o result.xml,xunitxml` |
| 详细逐行输出到 stdout | `... -o -,txt` | `... -o -,txt` |
| 列出构建产物 | `dir build-test` | `ls build-test` |
| 删除整个构建目录 | `rmdir /s /q build-test` | `rm -rf build-test` |
| 删除插桩数据 | `del /s /q build-cov\*.gcda` | `find build-cov -name "*.gcda" -delete` |

其余「全部重来」= 删掉 `build-test` 目录后回到第 2 步。

### 5.1 编译警告与终端乱码

**`_qba` 已弃用**（Qt 6.8 起）：

```
warning: 'QByteArray QtLiterals::operator""_qba(const char*, size_t)' is deprecated:
         Use _ba from Qt::StringLiterals namespace instead.
```

把测试里的 `"..."_qba` 全部换成 `"..."_ba` 即可。`_ba` 就在 `Qt::StringLiterals` 里，
而文件顶部已有 `using namespace Qt::Literals::StringLiterals;`，**不用改任何 include 或 using**。
不要用 `-Wno-deprecated-declarations` 压掉——它提示的是真实的 API 迁移。

**诊断信息里中文变「姝ｅ父鍊」**：文件是 UTF-8，cmd 控制台是 GBK（代码页 936），
两者不一致导致显示乱码，**源文件没坏**。要看清就切代码页：

**CMD：**

```cmd
chcp 65001
```

**Git Bash：**

```bash
# 不用做任何事：Git Bash（MinTTY）本身就是 UTF-8，直接显示正常
```

只影响显示，不影响编译产物和测试结果。

**`libgcov profiling error: ... overwriting an existing profile data with a
different checksum`**：改过源码但没清旧的 `.gcda`。跑覆盖率前先清：

**CMD：**

```cmd
cd /d D:\project\QT\AOMonitor\build-cov
del /s /q *.gcda
```

**Git Bash：**

```bash
cd /d/project/QT/AOMonitor/build-cov
find . -name "*.gcda" -delete
```

### 5.2 `0xc0000139` / 无法定位程序输入点 `_Z11qt_assert_xPKcS0_S0_i`

ctest 里看到：

```
1/2 Test #1: aomonitor_tests ... Exit code 0xc0000139
```

或直接双击 exe 弹窗「无法定位程序输入点 ... 于动态链接库
`...\aomonitor_tests.exe` 上」。

**这不是你没写对的代码，是加载到了别人的 Qt。** 本机系统 PATH 里有
`C:\Program Files\010 Editor`，它自带 **Qt 6.4.3** 的 `Qt6Core.dll`。
exe 旁边没有 Qt DLL 时，Windows 按「exe 目录 → 系统 PATH → 用户 PATH」依次找，
命中 6.4.3；而 exe 是用 6.8.3 编的，缺 `qt_assert_x` 这个导出符号 → 进程起不来。
调整 PATH 顺序**无效**（系统段恒排在用户段前面），`PATH` 里加 Qt 6.8.3 也压不住它。

**工程已经自动处理**：`CMakeLists.txt` 里 `aomonitor_deploy_qt()` 给**每个可执行目标**
挂了 POST_BUILD `windeployqt`，构建后就把 Qt 运行库拷到 exe 旁，DLL 搜索第一站就命中正确的。
所以正常情况下你**不需要做任何事**，构建一次即可。

遇到这个错，按顺序查：

1. 这个目录**构建过没有**？`build-cov`、`build-test` 是新目录时里面没有 DLL，
   必须先 `cmake --build build-cov`（见 7.3）。只 `ctest` 不构建必然报错。
2. exe 旁有没有 `Qt6Core.dll`？**CMD**：`dir build-cov\Qt6Core.dll` / **Git Bash**：`ls -l build-cov/Qt6Core.dll`。
   没有就是没构建过（或构建被中断）。
3. 手工确认它确实是 6.8.3 而不是 6.4.3：

   **CMD 和 Git Bash 通用**（wmic 在新版 Windows 已被移除，统一用 PowerShell 查）：

   ```bash
   powershell -c "(Get-Item build-cov/Qt6Core.dll).VersionInfo.ProductVersion"
   ```
   应输出 `6.8.3.0`。
4. 实在没有就把部署补一遍（手动等价于 POST_BUILD）：

   **CMD：**
   ```cmd
   D:\Qt\6.8.3\mingw_64\bin\windeployqt.exe --no-translations build-cov\aomonitor_tests.exe
   ```
   **Git Bash：**
   ```bash
   /d/Qt/6.8.3/mingw_64/bin/windeployqt.exe --no-translations build-cov/aomonitor_tests.exe
   ```

> 另有一个不易察觉的变体：exe 旁有旧版本 DLL（比如早先手工拷进去的 6.4.3），
> 症状与上面一模一样。这时删掉 exe 旁那几个 `Qt6*.dll` 重新构建即可。

### 5.3 `'gcovr' 不是内部或外部命令`

```
D:\project\QT\AOMonitor>gcovr -r . ^
'gcovr' 不是内部或外部命令，也不是可运行的程序或批处理文件。
```

两种原因，先分清是哪个：

1. **根本没装**（最常见）。查一下（装了会打印 `gcovr 8.8`，没装报
   `No module named gcovr`）：

   ```bash
   python -m gcovr --version
   ```

   报 `No module named gcovr` 就是没装，装它（国内加镜像，否则可能卡在下载）：

   ```bash
   python -m pip install gcovr -i https://pypi.tuna.tsinghua.edu.cn/simple
   ```

2. **装了但 `Scripts\` 不在 PATH**。`pip` 把入口点生成在
   `C:\Users\<你>\AppData\Local\Programs\Python\Python3xx\Scripts\gcovr.exe`，
   cmd 只在 PATH 里找 exe。查这个目录：

   **CMD：**
   ```cmd
   where gcovr
   ```
   **Git Bash：**
   ```bash
   which gcovr
   ```

   没有输出就是没在 PATH 里。

**两种原因都可以用同一个办法绕过**——别敲 `gcovr`，改用模块方式：

```bash
python -m gcovr -r . ...        # 只要 python 能用就一定能跑
```

想恢复 `gcovr` 这个命令本身，把 Scripts 目录加进**用户 PATH**（**加完必须重开终端**才生效）。
最稳的是走 GUI：`Win+R` → `sysdm.cpl` → 高级 → 环境变量 → 用户变量里的 `Path` → 新建 → 粘贴
`C:\Users\cs198\AppData\Local\Programs\Python\Python312\Scripts`。

> **不要用 `setx PATH "%PATH%;..."`**：`%PATH%` 会把系统 PATH 那一大串一起快照进用户变量，
> 结果是系统段被复制一遍、还可能撞上 1024 字符上限被截断，改坏了很难查。要命令行改就只改用户段：
>
> ```powershell
> $p = [Environment]::GetEnvironmentVariable('Path','User')
> [Environment]::SetEnvironmentVariable('Path', "$p;C:\Users\cs198\AppData\Local\Programs\Python\Python312\Scripts", 'User')
> ```

> 本机的 `Scripts\` 其实**已经在用户 PATH 里**（2026-11-14 查过），所以这次报错属于原因 1：
> gcovr 压根没装。装完 `Scripts\gcovr.exe` 才出现，那条命令立刻就能用了。

## 6. 结果判读

- **passed**：用例通过。
- **failed**：会打印期望值 vs 实际值（QCOMPARE）或失败表达式（QVERIFY），
  以及所在文件：行号，对照 `tests/test_ao_monitor.cpp` 修复。
- **0 skipped, 0 blacklisted**：没有跳过/拉黑用例。

## 7. 生成覆盖率 HTML 报告（gcov + gcovr）

QTest 本身**不管覆盖率**，它只出测试结果。覆盖率靠 GCC 的 gcov 插桩 + gcovr 渲染。
CMakeLists 里已内置开关 `ENABLE_COVERAGE`（只给测试目标插桩，主程序不受影响）。

### 7.1 一次性准备

这两条 CMD 与 Git Bash **写法完全一样**，直接抄：

```bash
python -m pip install gcovr
python -m gcovr --version          # 能打印 "gcovr 8.8" 就算装好了
```

**为什么用 `python -m gcovr` 而不是直接 `gcovr`**：`pip install` 只在 Python 的
`Scripts\` 目录里生成 `gcovr.exe`，那个目录不一定在 PATH 里，直接敲 `gcovr` 会报
`'gcovr' 不是内部或外部命令`（详见 5.3）。`python -m gcovr` 绕过 PATH，
只要 `python` 本身能用就一定能跑，两套终端都通用。

MinGW 的 `gcov.exe` 在 `D:\Qt\Tools\mingw1310_64\bin\`，**该路径必须在 PATH 里**，否则 gcovr 找不到 gcov。

### 7.2 配置独立构建目录（不能复用 build-test）

`build-test` 没插桩，`.gcda` 永远不会有。必须新建一个目录：

**CMD**（`^` 是 cmd 的续行符，后面不能再跟任何字符，包括空格）：

```cmd
cd /d D:\project\QT\AOMonitor
cmake -S . -B build-cov -G Ninja ^
      -DCMAKE_PREFIX_PATH=D:/Qt/6.8.3/mingw_64 ^
      -DENABLE_COVERAGE=ON -DCMAKE_BUILD_TYPE=Debug
```

**Git Bash**（`\` 是 bash 的续行符）：

```bash
cd /d/project/QT/AOMonitor
cmake -S . -B build-cov -G Ninja \
      -DCMAKE_PREFIX_PATH=D:/Qt/6.8.3/mingw_64 \
      -DENABLE_COVERAGE=ON -DCMAKE_BUILD_TYPE=Debug
```

实在嫌续行麻烦，把整条写成一行的写法两边都通用。

### 7.3 编译并运行测试

**CMD：**

```cmd
cmake --build build-cov
ctest --test-dir build-cov
```

**Git Bash：**

```bash
cmake --build build-cov
ctest --test-dir build-cov
```

> **不要只编 `--target aomonitor_tests`。** `ctest` 会跑注册的**两个**测试目标，
> 只编一个的话另一个 exe 根本不存在，ctest 报
> `Could not find executable ...aomonitor_tcp_tests.exe` / `***Not Run`，
> 最后汇总成 `0% tests passed, 2 tests failed out of 2`——其中一个“失败”其实是没编译。
> 想省时间就显式写两个目标：
> `cmake --build build-cov --target aomonitor_tests aomonitor_tcp_tests`

跑完确认插桩数据已生成：

**CMD：**

```cmd
dir /s /b build-cov\CMakeFiles\aomonitor_tests.dir\*.gcda
```

**Git Bash：**

```bash
ls build-cov/CMakeFiles/aomonitor_tests.dir/*.gcda
```

应看到 `frameparser.cpp.gcda` 与 `tests/test_ao_monitor.cpp.gcda`
（测试目标插桩只给 `aomonitor_tests`，TCP 那个目标不在覆盖率统计内）。

### 7.4 生成 HTML

> 下面用 `python -m gcovr`（不依赖 PATH，见 7.1）。如果你已经把 Python 的
> `Scripts\` 加进 PATH 并且 `gcovr --version` 能跑，把 `python -m gcovr` 换成 `gcovr` 完全等价。

**CMD：**

```cmd
python -m gcovr -r . ^
      --object-directory build-cov\CMakeFiles\aomonitor_tests.dir ^
      --filter frameparser ^
      --exclude-throw-branches --exclude-unreachable-branches ^
      --html-details docs\coverage\index.html ^
      --html-title "AOMonitor FrameParser Coverage"
```

**Git Bash：**

```bash
python -m gcovr -r . \
      --object-directory build-cov/CMakeFiles/aomonitor_tests.dir \
      --filter frameparser \
      --exclude-throw-branches --exclude-unreachable-branches \
      --html-details docs/coverage/index.html \
      --html-title "AOMonitor FrameParser Coverage"
```

只在 Git Bash 下，跑完会顺手打印一张文字汇总（**CMD 里可能什么都不打印，属正常**，
报告照样生成）：

```
File                                         Lines     Exec  Cover   Missing
frameparser.cpp                                 31       31   100%
frameparser.h                                    1        1   100%
TOTAL                                           32       32   100%
```

只看文字报告不要 HTML，去掉 `--html-details` 那两行即可。

打开报告：

**CMD：**

```cmd
start docs\coverage\index.html
```

**Git Bash：**

```bash
explorer.exe docs/coverage            # Git Bash 没有 start 内建命令，用 explorer 或下面这条
cmd //c start docs\\coverage\\index.html
```

产物（**必须整目录一起拷**，明细页靠相对路径引 index.css / index.js）：

| 文件 | 内容 |
|---|---|
| `index.html` | 汇总页：行/分支/函数三项覆盖率 + 文件列表 |
| `index.frameparser.cpp.<hash>.html` | 逐行明细，左侧是执行次数，绿=覆盖 红=未覆盖 |
| `index.functions.html` | 按函数统计 |
| `index.css` / `index.js` | 样式与交互，**不能单独漏掉** |

### 7.5 参数为什么这么写（踩过的坑）

| 参数 | 不加会怎样 |
|---|---|
| `--filter frameparser` | 把 `tests/test_ao_monitor.cpp` 也算进总数，用测试代码给自己刷分，数字好看但没意义 |
| `--exclude-throw-branches` | **最关键**。C++ 每个可能抛异常的调用（`indexOf`/`remove`/`mid`/`QString` 构造）GCC 都会生成异常展开分支，这些分支永远走不到。不加时本工程分支覆盖率显示 71%，加了才是真实的 100% |
| `--exclude-unreachable-branches` | 滤掉编译器生成的死分支（配合上一条用） |
| `--object-directory` | 指定 `.gcda` 所在目录。不指定时 gcovr 会去源码目录找，找不到就报 0% |
| `-r .`（root） | 决定报告里的相对路径基准，写错会导致源码文件匹配不上而被静默排除 |

### 7.6 数据陈旧问题（最容易误判）

`.gcda` 是**累加**的，不是覆盖。改代码重编后如果没清，新旧数据会混在一起算：

**CMD**（二选一，不是先 del 再 rmdir）：

```cmd
del /s /q build-cov\*.gcda          REM 只清插桩数据，保留构建产物
rmdir /s /q build-cov                REM 或者整个目录删掉，重新配置
```

**Git Bash**（二选一）：

```bash
# 重跑前清掉插桩数据
find build-cov -name "*.gcda" -delete
# 或者最省事：整个目录重来
rm -rf build-cov
```

判断数据是否对得上：核对报告里的"总行数"和你当前源文件的可执行行数是否一致。

### 7.7 本工程实测结果（2026-11-10）

```
frameparser.cpp    31 行 / 31 执行 = 100%    分支 21/21 = 100%    函数 5/5
frameparser.h       1 行 /  1 执行 = 100%
总计               32/32 行，21/21 分支，6/6 函数，全部 100%
```

`frameparser.cpp` 只有 51 行源码（31 行可执行），28 个用例做到行+分支双百是合理的。
**别把 100% 当成绩**——它只说明这个类被测试喂满了，不代表 mainwindow/waveformglwidget 有测试。
覆盖率的价值在于暴露"哪块没测"，不是刷一个好看的数。

---

## 8. 测试覆盖内容（28 用例一览）

单个 `testXxx()` 若带 `_data`，每个 `newRow` 算一条独立用例，所以总条数 > 函数个数。

| 测试函数 | 条数 | 覆盖点 |
|---|---|---|
| `testSingleFrame`（数据驱动） | 5 | 正常值/零值/满量程 4095/带空格 trim/负数 |
| `testMultipleFramesOneFeed` | 1 | 一次喂入多帧，信号按序发出且不粘连 |
| `testHalfPacketAcrossFeeds` | 1 | 半包跨批次重组（粘包的核心场景） |
| `testGarbageBeforeFrame` | 1 | 帧头前的垃圾被丢弃 |
| `testNoiseOnly` | 1 | 纯噪声：缓冲清空，不影响后续解析 |
| `testBufferOverflowRecovery` | 1 | 超 4096 字节后仍能恢复解析 |
| `testResetClearsPendingData` | 1 | reset() 后半包不残留 |
| `testBufferedCount` | 1 | buffered() 反映半包等待状态 |
| `testBadFramesDropped`（数据驱动） | 5 | 无逗号/空数值/非数字/裸井号/坏帧后接好帧 |
| `testSignalArgsViaSpy` | 1 | QSignalSpy 验证多帧信号序列与参数（同步路径） |
| `testSpyWaitsForAsyncSignal` | 1 | QSignalSpy::wait() 等异步信号（定时器 50ms 后喂帧） |
| `testFormatValue`（数据驱动） | 7 | formatValue：0/9/42/125/1250/4095/12345 超宽不截断 |
| `initTestCase` + `cleanupTestCase` | 2 | Qt Test 自动注册的初始化/收尾，也算进总数 |
| **合计** | **28** | |

---

## 9. 两套终端差异速查

| 场景 | CMD | Git Bash |
|---|---|---|
| 执行当前目录下的程序 | `build-test\x.exe` 或 `.\build-test\x.exe` | `./build-test/x.exe` |
| 路径分隔符 | `\`（CMake 参数用 `/` 也行） | `/` |
| 环境变量 | `set NAME=value`，引用 `%NAME%` | `export NAME=value`，引用 `$NAME` |
| 续行符 | `^` | `\` |
| 看代码页 | `chcp` | 固定 UTF-8 |
| 递归删目录 | `rmdir /s /q dir` | `rm -rf dir` |
| 通配符删除文件 | `del /s /q dir\*.gcda` | `find dir -name "*.gcda" -delete` |
| 查找文件 | `dir /s /b pattern` | `ls pattern` / `find` |
| 打开文件 | `start file` | `explorer.exe file` 或 `cmd //c start file` |
