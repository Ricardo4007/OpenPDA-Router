# OpenPDA-Router

面向 KiCad PCB 的高性能 C++ / CUDA 间距感知自动布线引擎，支持直接读写 `.kicad_pcb` 物理版图文件；既可作为独立命令行自动布线工具使用，也作为 [OpenPDA](https://github.com/Ricardo4007/OpenPDA) 快慢脑协同架构中“快脑（Fast Brain）”的底层物理执行引擎。

![C++23](https://img.shields.io/badge/C%2B%2B-23-00599C)
![Clang](<https://img.shields.io/badge/Compiler-Clang%20%28clang--cl%29-262D3A>)
![CUDA](<https://img.shields.io/badge/CUDA-Offline%20Cubin%20%7C%20NVRTC-76B900>)
![KiCad](<https://img.shields.io/badge/KiCad-5--10%20.kicad__pcb-1f7ad4>)
[![License: MIT](https://img.shields.io/badge/license-MIT-green)](LICENSE)

---

> **写在前面：**
>
> **1. 为什么需要快慢脑？**
>
> PCB layout 并非简单的规则工作（画过的都明白，tradeoffs everywhere），它强烈依赖于庞大参数量所包含的世界知识（AI for hardware 全链路更是）；虽然 Astra / Fable 在这方面的优势部分源于其公司主动进行的训练，但参数量带来的优势是毋庸置疑的。理论上我们可以随机乱连一顿然后用数值仿真结果指导 layout 优化，但迭代速度会变成灾难（不过确实是个方向，以后本人有可能搞台双路 EPYC 试试）。因此需要强大的世界知识与推理能力在搜索空间内进行预剪枝，否则只能硬算复杂度随节点数增长而爆炸的 NP-hard 问题（跟 Agent 一起调研时才知道 layout 优化原来是 NP-hard 问题，再次感叹于人脑的能效比）。另外一个现实的问题就是 SOTA 模型的推理成本实在很高，全部工作丢给 10T 级模型的话成本会爆炸，至少在目前快慢脑仍是工程上更优的架构。
>
> **2. 为什么再写一个 C++ 布线器并在开发时执着性能优化？**
>
> OpenPDA 一开始开发时我没指定快脑实现方案，然后 Agent 用了 FreeRouting 结合 Python 脚本的方法，慢得一批（不过主要是 Python 的锅），跑一次花半个小时实在受不了，于是开始这个 side project。性能优化是基于这样的想法：快脑越快，慢脑在设计中推理的占空比就越高，layout 效率也就越高；Agent 设计对比人类的优势大部分就在于超高推理速度，如果在“推理—执行—反馈”的闭环中插入一个龟速的执行层，整个 agentic hardware design 的优势就荡然无存。本布线器通过灵活配置参数实现的细粒度控制为 Agent 打开了一种新的设计模式可能性（也更贴近人类 layout 流程）：推理后先布局器件，然后分区域选用不同策略（如模拟 & 数字、信号 & 电源、低压 & 高压），进行分块逐步布线，同时观察布局是否合理，大致合理后继续分模块细粒度完成布线并选择局部 tradeoff，最后特殊走线改用慢脑直接操控 KiCad 布线并做全局检查；在此过程中一个足够快速的布线器可以使优化具体设计的速度大幅提升，以便探索更广的状态空间。至于 C++ 只是个人喜好，本项目在使用更先进、单次搜索计算量更大的算法情况下经过多轮调优，性能实现了数量级的提升并超过当前同类项目数倍。
>
> **3. 为什么 README 里还没做与现有布线器的性能对比章节？**
>
> 如文末开发演进方向所写，本项目算法仍有诸多探索方向，布线效果与性能仍未到达平台期，故暂不写定论。
>
> 之后的文档内容不再是本人手敲内容，但保证经过人工审阅。
>
> **PS**：Release 里的二进制是在开发机（14700HX & 4060 Laptop）上训练的 PGO 版本，不保证不同硬件上可以达到相同性能。

---

## 项目概述

传统开源 PCB 自动布线工作流通常把整块板导出为 Specctra DSN、丢给黑盒布线器跑完再导回 SES——不仅在铺铜多边形、复杂圆弧板框与 DRC 规则对齐上容易失真，更致命的是**缺乏细粒度的过程控制**：既无法让上层 Agent（或工程师）按功能分区、按网络类别分步试探布局合理性，也容易在密集通道上陷入“拆线—回滚—重复搜索”的耗时死循环。

`OpenPDA-Router` 是从 `OpenPDA` 独立拆出的原生 C++ 自动布线引擎。针对早期 Python 迷宫布线器在实测中暴露的核心瓶颈——**79% 的墙钟时间耗费在回滚丢弃结果后的重复搜索上，且 CPython 单 A\* 节点扩展开销高达 13–17 µs**——本引擎采用**纳米级精确连续几何守门 + 离散栅格精确代价场（Exact Cost-to-Go Field）**架构进行了彻底重写（同板同输入下较早期 Python 流程提速约 **200–290×**），直接读写 KiCad 原生 `.kicad_pcb`，并将整个布线过程暴露为可由高层 Agent 细粒度编排的确定性算子：

- **面向 Agent 渐进式布线的细粒度控制**：打破“全板一键到底”的黑盒模式，支持按指定网络子集与顺序（`--nets` / `--net-order`）、分块几何限布区（`--region` / `--net-region`）、逐层/逐网 45° 走线方向（`--direction`）、可用铜层限制（`--net-layers`）、差异化间距/线宽（`--net-clearance` / `--width-schedule`）、细间距焊盘近端缩颈（`--neckdown`）以及阻止为当前连接拆除异网铜皮（`--no-rip`）进行分步受控布线，支撑“先布局 → 分区试布验证布局 → 分模块局部 tradeoff → 慢脑收尾特殊走线”的闭环。
- **分级窗口精确代价场与三态完备判定**：以分级搜索窗口（局部包络 → 扩展窗口 → 全板）的精确代价场替代单连接 A\* 启发式盲搜，显式区分 `found`（找到合法路径）、`exhausted`（当前占据态下不可达的形式化证明，本轮不再重试）与 `capped`（达到搜索上限），并支持基于密封窗口证书（Sealed-Window Certificate）的精确提前终止。
- **无递归、防乒乓的协商拥塞拆线重布（Pass-based Rip-up & Reroute）**：借鉴 FreeRouting 2.x 的非递归轮次调度与防乒乓关系 [17] 以及 PathFinder 协商拥塞框架 [5]，废除递归 `connect()`，被拆网络统一移交下一轮 Pass；仅在阻塞前沿单调累加历史拥塞代价 $h(n)$，配合防乒乓拆线记忆（`RipupMemory`：A 拆 B 两次后禁止 B 反拆 A）与带评分的全局最优版图快照（Scored Incumbent Snapshot），从结构上保证迭代收敛且最优解单调不退化。
- **原生 KiCad 手术式读写与确定性 CPU / GPU 加速**：直接解析 KiCad 5–10 `.kicad_pcb` 并对变更走线/过孔做字节级手术式增删（未触动元素零破坏）；主循环遵循批处理确定性并行范式 [14] 多线程预计算代价场、串行确定性提交，CPU 默认使用经过代价下界验证的聚焦窗口。可选 `--gpu` 在满足约束的窗口内使用 CUDA $\Delta$-Stepping [13]，其完整数值场通过独立 CPU Dijkstra 逐格核验。

---

## 核心设计原则

1. **可分步编排的细粒度控制，而非全板黑盒**：每次调用只对输入的 `.kicad_pcb` 执行一次受控变换。上层 Agent 可以先划定区域（`--region`）、指定网络子集（`--nets`）快速试布以检验布局；确认合理后，再针对模拟/数字、高压/低压、电源/信号分别下发不同的层约束、线宽、间距与缩颈策略，并用 KiCad 锁定或 `--protect-copper` 保护已确认的走线。
2. **栅格只管找路，精确几何负责守门**：内部坐标全用 `int64_t` 整数纳米。0.05 mm 栅格只做保守的快速寻路过滤；每一根走线和过孔在落板前都必须通过连续空间的精确几何距离核验（线间距、板边距、同网与异网孔距）。终检一旦发现新生成的铜皮存在任何几何违规，以退出码 `3` 拒绝写板，指定 `--report` 时还会写出违规报告。
3. **原生 `.kicad_pcb` 手术式读写**：不走 Specctra DSN / SES 导出导回的折腾链路，避免圆弧板框、铺铜岛与自定义焊盘在格式转换中失真。写出器采用字节级手术式修改——只增删本次实际变动的那几根走线和过孔，原板其余封装、慢脑手画的特殊走线以及原始文件排版一字不动。
4. **确定性与可选 GPU 后端**：在相同输入、配置和充足时间预算下，基准板的布线输出可按 SHA-256 复核。链接器 `/Brepro` 配合冻结的 PGO profile 用于复现可执行文件。普通 C++ 构建直接使用仓库内嵌的 `sm_89` cubin。

---

## 系统架构与布线流水线

```text
                  输入 .kicad_pcb + 设计规则 / 工程约束参数
                                   │
                                   ▼
         ┌─────────► [1. KiCad 解析与几何规范化 (kicad / zone / raster)]
         │             ├─ 解析板框闭合多边形（圆弧 10 µm 弦高离散）、层叠、网表与焊盘
         │             ├─ 识别既有走线/过孔、已填充铺铜岛 (filled_polygon) 与禁布区 (keepout)
         │             ├─ 内部平移至 (0,0) 纳米坐标系，合并同网初始连通簇 (Clusters)
         │             └─ 构建保守占据栅格平面 (occ / fixed / via_ok / pad_near)
         │                         │
         │                         ▼
         │           [2. 预布线逃逸扇出（可选）]
         │             └─ --fanout [--fanout-via]：评估 SMD 焊盘四向间距余量，生成逃逸短线与扇出过孔
         │                         │
         │                         ▼
         │     ┌───► [3. 多轮协商拥塞主循环 (Pass-based Field Search & Rip-up)]
         │     │       ├─ 按网批多线程并行预计算精确代价场 (CPU Radix Heap / GPU Delta-Stepping)
         │     │       ├─ CPU 聚焦窗口与密封证书，必要时升级至原搜索窗口或全板
         │     │       ├─ 回溯提取候选路径 (Traceback) + 近焊盘缩颈分段切分 (--neckdown)
         │     │       ├─ 连续空间精确几何校验 (geom::clearance / holes_clear / inside_outline)
         │     │       ├─ 受阻时尝试将阻挡走线换层（relayer）
         │     │       ├─ 冲突消解：若直连受阻，在允许拆线且未触发 RipupMemory 时拆除非固定阻塞铜皮，
         │     │       │            仅在阻塞前沿累加单调历史代价 h(n)，被拆网络移交下一轮 Pass
         │     │       └─ 更新全局最优版图快照 (Scored Incumbent Snapshot)，无进展达 --stagnant 轮则停止
         │     └───────────────────┘
         │                         │
         │                         ▼
         │           [4. 后处理与局部精化阶段]
         │             ├─ stitch：对所选网络的残余断线尝试免拆线修复
         │             ├─ --plan / --plan-topology：为残余连接生成并验证走廊和布线候选
         │             ├─ --pack：枚举候选路径并通过冲突图精确选择器 (select) 原子提交最大兼容子集
         │             ├─ --window-repair / --lns：围绕残余未连接簇执行局部窗口拆线重排或大邻域搜索
         │             └─ prune：按焊盘与铺铜岛连通性修剪悬空铜皮
         │                         │
         │                         ▼
         │           [5. 终局精确几何守门与手术式写出]
         │             ├─ 全板新生成铜皮精确线间距、板边距离与孔距核验
         │             ├─ PASS (Exit 0)：平移回原板坐标原点，手术式写出 OUT.kicad_pcb，按 --report 写出 JSON
         └─────────────┴─ FAIL (Exit 3)：拒绝写板，按 --report 输出违规明细
```

### 面向 Agent 与渐进式 Layout 的细粒度控制体系

传统自动布线器之所以难以融入人类工程师或 Agent 的真实设计流，是因为它们默认以“整板一锅炖”的方式运行——一旦局部通道拥塞或模拟/数字互相串扰，只能推倒重来。`OpenPDA-Router` 的核心设计理念是**把自动布线拆解为可带约束、可分步叠加、可随时观察反馈的细粒度原子操作**：

1. **按网络子集与优先级分块试布（布局合理性快速探针）**
   - 布局后可用 `--nets "NET1,NET2,..."` 与 `--net-order` 先试布关键网络。要在改板前区分铜皮拥塞与固定障碍，可用 `--topology-probe residual.json` 单独输出残余连接诊断。[拓扑探查](CLI.md#read-only-residual-topology-diagnosis)
2. **分区域、分信号域的物理空间与方向隔离**
   - **空间限布区（`--region` / `--net-region`）**：支持矩形 `RECT`、多边形 `POLY`、圆形 `CIRCLE` 乃至 `x`/`y` 代数不等式 `EXPR`（如 `--net-region "ADC_IN1=RECT:0,0,25,45"`），将模拟前端、数字高速区或接口保护区的走线严格关在各自的物理包络内，杜绝数字线横穿敏感模拟区。
   - **层分配与 45° 方向纪律（`--net-layers` / `--direction` / `--net-direction`）**：可强制特定电源或敏感网只走指定内层/底层（如 `--net-layers "GND=In1.Cu;+5V=B.Cu"`），或规定正面走水平、背面走垂直（`--direction "F.Cu:0,180;B.Cu:90,270"`），为多层板维持清晰的正交走线秩序。
3. **差异化电气约束与局部高密度几何妥协（Local Tradeoff）**
   - **逐网间距与按轮线宽（`--net-clearance` / `--width-schedule pass`）**：支持在同一块板上为高压/强电网络设定大安全间距（成对检查自动取双方较大值），按轮次先布粗电源线再布细信号线。
   - **近焊盘受控缩颈（`--neckdown "NET=W/C/LEN"` + `--dru-out`）**：主干通道维持常规宽线宽与大间距，仅在进入细间距 QFP / SOP 焊盘 `LEN` mm 范围内自动缩减为窄线宽 `W` 与小间距 `C`，并自动导出配套的 KiCad `.kicad_dru` 规则文件——让 Agent 能在局部引脚瓶颈处做出可控的工艺妥协，而不必全板降级设计规则。
4. **增量锁定与慢脑/人工无缝接力**
   - `--no-rip` 禁止为当前连接拆除其他网络的铜皮。需要保留特定走线和过孔时，可在 KiCad 中锁定对象，或用 `--protect-copper UUID,UUID` 明确指定。

---

## 基准测试与阶段成果

`OpenPDA-Router` 在不同层数与密度的真实 KiCad 板卡上进行了系统验证（遵循“信号相 `--phase signals` → 地网相 `--phase gnd`”标准分相流程，所有新生成铜皮均通过精确几何终检与 `kicad-cli pcb drc` 核验）。

当前交付默认启用聚焦 CPU 代价场。下表来自同一台开发机上四轮交错运行的中位数。两版使用相同输入和线宽、间距、层代价配置，每块板的地网相都读取同一份信号相输出。时间只计路由器，铺铜重填和 KiCad DRC 另计。

| 基准板与阶段 | 路由器未连接数（前 → 后） | 路由器新增几何违规 | KiCad 未连接项 | 原正式版 `cd95218` | 默认聚焦版 `bc39ae4` |
| --- | ---: | ---: | ---: | ---: | ---: |
| STM32F103C8T6（两层）· Signals | 48 → 0 | 0 | 21 | 0.423 s | 0.087 s |
| STM32F103C8T6 · GND | 26 → 1 | 0 | 4 | 0.634 s | 0.168 s |
| HadesMicro（四层）· Signals | 160 → 6 | 0 | 49 | 5.599 s | 1.088 s |
| HadesMicro · GND | 98 → 4 | 0 | 11 | 5.104 s | 0.986 s |

四相位合计中位数为 **11.731 s → 2.330 s**，逐轮配对加速 **5.005×**。四份板文件的 SHA-256 均与基准一致。路由器的未连接数按本相位所选网络统计，KiCad 的未连接项按整板 DRC 统计。Hades 在独立重铺铜时，同一份板上的既有 PTH 焊盘短接报告数也会波动。该组数据对应开发机与上述两块板。[计时、工作计数与 DRC](PERF_TUNING_LOG.md#focused-cpu-default-and-remaining-headroom) · [基准哈希与构建配置](ARTIFACTS.md#current-delivery)

另有一组历史 OLIMEX ESP32-PoE 对照。保留铺铜时，OpenPDA-Router 与 FreeRouting 2.5.0 的 KiCad 未连接项分别为 38 和 164。去除铺铜时分别为 29 和 3，对应的 DRC 错误数为 9 和 265。[原始实验条件与完整 DRC 表](RESULTS_SESSION.md#freerouting-comparison-on-the-four-layer-board-2026-11-18-round-3)

---

## 测试与质量验证体系

仓库内置 9 个原生 C++ 测试套件和 CLI 文档契约检查器。全新克隆可以直接运行合成用例。`test_kicad` 在找到本地板文件时额外检查真实板，GPU 后端不可用时测试运行器把 `test_field_gpu` 的退出码 2 记为跳过。

| 测试套件 / 工具                 | 核验内容与职责                                                                                                         | 状态                                  |
| ------------------------------- | ---------------------------------------------------------------------------------------------------------------------- | ------------------------------------- |
| **`test_geom`**         | 线段、圆弧、圆角矩形、旋转焊盘的精确纳米距离计算、锚点求解与间距/板边违规判定                             | 已实现 (`tests/test_geom.cpp`)      |
| **`test_kicad`**        | KiCad 5–10 S-expression 解析、复杂圆弧板框闭合、背面镜像封装、铺铜岛识别与未改动元素字节级无损重写       | 已实现 (`tests/test_kicad.cpp`)     |
| **`test_raster`**       | 保守占据栅格膨胀、自身焊盘过孔保护环、过孔可行域与独立连续几何距离 Oracle 对照                           | 已实现 (`tests/test_raster.cpp`)    |
| **`test_field_gpu`**    | CUDA Delta-Stepping 内核（离线 `cubin` 与在线 NVRTC 双路径）与独立 CPU `std::priority_queue` Dijkstra 逐 cell 比对 | 已实现 (`tests/test_field_gpu.cpp`) |
| **`test_select`**       | 候选路径冲突图精确最大权重独立集选择器与暴力枚举 Oracle 对照                                              | 已实现 (`tests/test_select.cpp`)    |
| **`test_planner`**      | 粗栅格走廊容量规划、起终点焊盘覆盖性与走廊连通性校验                                                      | 已实现 (`tests/test_planner.cpp`)   |
| **`test_router`**       | 内存合成板上的端到端布线、拆线重布、防乒乓收敛、铺铜岛裁剪保护与密封窗口提前终止回归测试                               | 已实现 (`tests/test_router.cpp`)    |
| **`test_region`**       | `RECT` / `POLY` / `CIRCLE` / `EXPR` 几何限布区语法解析与 8 向 45° 走线方向位掩码校验             | 已实现 (`tests/test_region.cpp`)    |
| **`test_quality`** | 粗细网格接缝、等代价回溯、回流走廊和相邻焊盘最后出口保护 | 已实现 (`tests/test_quality.cpp`) |
| **`check_cli_docs.py`** | 对照 `src/main.cpp` 中的解析分支与 `CLI.md`，检查缺失或过期的选项                                           | 已实现 (`bench/check_cli_docs.py`)  |

---

## 快速开始

### 1. 环境要求

本项目采用 **Clang（`clang-cl` + `lld-link`）** 编译 MSVC ABI 兼容的高性能原生二进制：

- **操作系统与终端**：Windows 10 / 11 x64 与 PowerShell 7（`pwsh`）
- **LLVM / Clang**：建议 Clang 23（需包含 `clang-cl.exe`、`lld-link.exe`、`llvm-profdata.exe` 及 `clang_rt.builtins-x86_64.lib`）
- **Visual Studio BuildTools & Windows SDK**：安装 C++ 桌面开发工作负载（提供标准库头文件与导入库）
- **Python 3**：用于运行 `bench/` 辅助脚本与 `build/sync_cubin.py`
- **可选组件**：
  - **CUDA 运行环境**：`--gpu` 使用 NVIDIA 显卡、驱动和可加载的 NVRTC DLL。与内嵌架构匹配时直接加载 cubin，其他支持的架构由 NVRTC 编译。CPU 构建和运行均可独立进行。
  - **CUDA Toolkit (`nvcc`)**：仅在需要为特定显卡架构重新编译内嵌离线 `cubin` 时使用；
  - **KiCad 10.x (`kicad-cli`)**：用于运行外部 DRC 评估与铺铜重填脚本。

### 2. 克隆、编译与运行测试

```powershell
git clone https://github.com/Ricardo4007/OpenPDA-Router.git
cd OpenPDA-Router

# 1. 编译自动布线器（O2 + AVX2 + LTO，全新克隆可直接构建，输出 build/openpda-route.exe）
pwsh -File build/build_llvm.ps1 -SkipPgo -Out build/openpda-route.exe

# 2. 编译并运行全套原生单元测试（LTO 常规档与 -SkipLto 诊断档）
pwsh -File build/build_tests_llvm.ps1
pwsh -File build/build_tests_llvm.ps1 -SkipLto

# 3. 校验 CLI 文档和内嵌 GPU 内核元数据
python bench/check_cli_docs.py
python build/sync_cubin.py --check
```

> **可选：PGO（Profile-Guided Optimization）反馈优化构建**
> 若需压榨极致性能，可按 [`tests/stm32/README.md`](tests/stm32/README.md) 与 [`bench/README.md`](bench/README.md) 放置本地基准板后运行不带 `-SkipPgo` 的 `build_llvm.ps1` 自动完成插桩训练与编译，或通过 `-Profile <path>.profdata` 指定已冻结的 Profile 文件。

> 参考交付使用 `-TrainMixed -TrainFocused`，合并 N32、STM32 和 Hades 工作负载，覆盖聚焦、普通和逐层加权搜索。基准板、N32 Rev F 工程、冻结 profile 及本地交付程序由开发者另行保存。具备这些输入时可按 [ARTIFACTS.md](ARTIFACTS.md#rebuild-and-check) 复现。

### 3. 对 KiCad PCB 执行自动布线

标准工作流分为**信号相（`signals`）**与**地网相（`gnd`）**两步：

```powershell
# 第一步：布设除 GND 以外的所有信号与电源网络
build\openpda-route.exe `
    --board input.kicad_pcb `
    --output routed_signals.kicad_pcb `
    --phase signals `
    --clearance 0.2 --track-width 0.2 `
    --via-diameter 0.6 --via-drill 0.3 `
    --report report_signals.json

# 第二步：在信号布线结果上连接 GND 网络并自动打缝合过孔
build\openpda-route.exe `
    --board routed_signals.kicad_pcb `
    --output routed_final.kicad_pcb `
    --phase gnd `
    --report report_gnd.json
```

CPU 布线默认启用 `--focused-field`。回归对照时可用 `--no-focused-field` 关闭。各铜层的默认走线代价均为 1。需要给顶层留出空间时，加 `--layer-cost F.Cu=2` 即可让顶层直走和斜走的代价翻倍，过孔仍按 `--via-cost` 计价。可重复使用 `--layer-cost` 设置其他层。

**进阶示例（Agent 分区、分策略渐进式细粒度布线流）**：

```powershell
# Step A：仅对左侧模拟前端子网在限定区域 (0,0)-(25,45) 内走线，验证模拟区布局
build\openpda-route.exe `
    --board placed.kicad_pcb `
    --output step1_analog.kicad_pcb `
    --phase signals `
    --nets "ADC_IN1,ADC_IN2,ADC_IN3,VREF_3V3" `
    --region "RECT:0,0,25,45" `
    --net-clearance "VREF_3V3=0.30" `
    --report step1_analog.json

# Step B：禁止为当前连接拆除异网铜皮，开启逃逸扇出与焊盘近端缩颈
build\openpda-route.exe `
    --board step1_analog.kicad_pcb `
    --output step2_digital.kicad_pcb `
    --phase signals `
    --no-rip `
    --fanout --fanout-via `
    --neckdown "*=0.15/0.15/1.5" `
    --dru-out routed_rules.kicad_dru `
    --direction "F.Cu:0,180,45,225;B.Cu:90,270,135,315" `
    --report step2_digital.json

# Step C：最后完成全板 GND 就近入地与缝合过孔
build\openpda-route.exe `
    --board step2_digital.kicad_pcb `
    --output routed_final.kicad_pcb `
    --phase gnd `
    --report step3_gnd.json
```

**进程退出码（Exit Status）说明**：

| 退出码 | 含义                       | 说明                                                                                                                           |
| ------ | -------------------------- | ------------------------------------------------------------------------------------------------------------------------------ |
| `0` | 成功 | 布线模式写出板文件，诊断模式写出所请求的结果。指定 `--report` 时写出 JSON 报告。仍有未连接项时也可能成功退出。 |
| `1` | 运行错误 | 文件读取、解析或执行失败。 |
| `2` | 参数错误 | 未知选项、缺少模式所需参数或互斥参数组合。 |
| `3` | 拒绝写板 | 几何、连通性或成组修复约束未通过。可从请求的报告中查看原因。 |

### 4. 工具链路径、CPU 指令集与 GPU 架构适配

构建脚本会按 **“脚本参数 > 环境变量 > 系统 `PATH` 自动探测 > 默认安装路径”** 的顺序查找工具链（逻辑见 `build/toolchain.ps1`）。在自定义环境或不同微架构硬件上编译时，可使用以下参数：

| 配置项                 | 构建脚本参数                  | 环境变量                                        | 用途说明                                                             |
| ---------------------- | ----------------------------- | ----------------------------------------------- | -------------------------------------------------------------------- |
| **LLVM 目录**    | `-ClangRoot`                | `OPENPDA_LLVM_ROOT`                           | 指定包含 `bin/clang-cl.exe` 与 `bin/lld-link.exe` 的 LLVM 根目录 |
| **Builtins 库**  | `-BuiltinsLib`              | `OPENPDA_BUILTINS_LIB`                        | 指定 `clang_rt.builtins-x86_64.lib` 完整路径                       |
| **MSVC 目录**    | `-MsvcRoot`                 | `OPENPDA_MSVC_ROOT`                           | 指定 `.../VC/Tools/MSVC/<version>` 目录                            |
| **Windows SDK**  | `-SdkRoot`, `-SdkVersion` | `OPENPDA_WINSDK_ROOT`, `OPENPDA_WINSDK_VER` | 指定 Windows Kits 根目录与 SDK 版本号                                |
| **CPU 指令集**   | `-Cpu`                      | `OPENPDA_CPU`                                 | 选择目标 x86-64 指令集基线（默认 `avx2`，见下表）                  |
| **附加编译选项** | `-ExtraCflags`              | —                                              | 向 `clang-cl` 传递额外编译标志                                     |
| **CUDA 目录**    | `-CudaRoot`                 | `OPENPDA_CUDA_ROOT` / `CUDA_PATH`           | 仅在运行 `build/build_cubin.ps1` 离线重编 `cubin` 时使用         |
| **GPU 目标架构** | `-CudaArch`                 | `OPENPDA_CUDA_ARCH`                           | 离线 `cubin` 的目标计算能力（如 `sm_89`、`sm_86`）             |

`-Cpu` 参数支持以下配置（也可直接传入 `/arch:...` 或 `-march=...`）：

| `-Cpu` 取值            | 编译标志                             | 适用范围与注意事项                                                                                                                                |
| ------------------------ | ------------------------------------ | ------------------------------------------------------------------------------------------------------------------------------------------------- |
| `avx2`（默认）         | `/arch:AVX2`                       | Intel Haswell / AMD Excavator 及更新处理器；**标准参考配置**                                                                                |
| `baseline`             | 无（x64 基础 SSE2）                  | 兼容所有 64 位 x86 处理器；当编译产物需分发到不支持 AVX2 的旧机器时使用                                                                           |
| `avx`                  | `/arch:AVX`                        | Intel Sandy Bridge 及更新处理器                                                                                                                   |
| `avx512` / `avx512f` | `/arch:AVX512` / `/arch:AVX512F` | **实验性 / 未经基准验证**：源码未包含手写 AVX-512 intrinsic，仅影响编译器自动矢量化；请先在目标硬件上跑通 `build_tests_llvm.ps1` 后再使用 |
| `native`               | `-march=native`                    | 针对当前编译机 CPU 微架构生成指令，产物不可跨机器移植                                                                                             |

#### 针对特定 NVIDIA 显卡架构重编内嵌 Cubin

仓库内嵌的 `src/field_cubin.inc` 默认针对 `sm_89`（Ada Lovelace，计算能力 8.9）预编译。其他架构的 NVIDIA 显卡在运行时会自动调用 NVRTC 在线编译同一份 CUDA 内核（仅首次调用有 10–90 ms 编译开销）；若希望为本机 GPU 架构生成零启动开销的内嵌离线 `cubin`，可在装有 CUDA Toolkit 的环境下执行：

```powershell
python build/sync_cubin.py --arch sm_86
python build/sync_cubin.py --check --arch sm_86
pwsh -File build/build_llvm.ps1 -SkipPgo -Out build/openpda-route.exe
```

### 5. 与 OpenPDA 主框架协同使用

本仓库可完全独立编译和使用。若与主项目 [`OpenPDA`](https://github.com/Ricardo4007/OpenPDA) 配合，只需将两个仓库并列放置于同一父目录（或设置环境变量 `OPENPDA_ROUTER_PROJECT` 指向本仓库根目录）；当 `build/openpda-route.exe` 存在时，`OpenPDA` 的 PCB 设计流水线（`pcb_pipeline.py`）会自动调用该原生引擎执行自动布线。

### 6. 配套 KiCad 原理图与 PCB 绘制规范 Skill（Agent 慢脑知识库）

仓库 `skills/` 目录下附带了两份专为 Coding / EDA Agent 整理的配套规范 Skill（参考了 GitHub 上十余个开源 KiCad / PCB 设计 Skill，并结合实际硬件工程与 Layout 经验系统梳理而成，采用“零硬编码魔法数值、强制现查 Datasheet 与板厂工艺页、明确区分【约定】/【工艺】/【经验】三级语义”的编写策略）：

- **[`skills/kicad-sch/SKILL.md`](skills/kicad-sch/SKILL.md)（KiCad 原理图绘制规范）**：涵盖图幅与层次化图页划分、统一栅格对齐与引脚接近走廊、类别专属符号语义、4 向连接点（Junction）禁令、三级网络标签作用域、电源流向与去耦就近放置、信号流版面左入右出及 ERC 前自查清单。
- **[`skills/kicad-pcb/SKILL.md`](skills/kicad-pcb/SKILL.md)（KiCad PCB 绘制规范）**：涵盖层叠研判决策流、板框与安装孔、五阶段器件布局顺序、间距与真实 Courtyard、走线几何与拐角、IPC-2152 载流查表、差分与等长匹配、参考平面与回流路径、过孔与缝合孔、铺铜与散热连接（Thermal Relief）、丝印/测试点/DFM 边距以及 DRC 与后布线审计。

在 OpenCode / Claude Code 等支持 `SKILL.md` 的 Agent 环境中，可将其直接复制到全局或项目级 Skill 目录供“慢脑”在生成原理图、规划布局及下发细粒度布线指令时调用：

```powershell
$skillDir = Join-Path $HOME ".config/opencode/skills"
New-Item -ItemType Directory -Path $skillDir -Force | Out-Null
Copy-Item -Recurse -Path skills/kicad-sch, skills/kicad-pcb -Destination $skillDir -Force
```

---

## CLI 常用命令选项一览

下表列出常用参数。完整选项、默认值和 JSON 报告字段见 [CLI.md](CLI.md)。

| 功能分类                     | 命令行选项                                                                                                                                                                                    | 说明                                                                                                                                                 |
| ---------------------------- | --------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- | ---------------------------------------------------------------------------------------------------------------------------------------------------- |
| **输入输出与阶段**     | `--board <IN.kicad_pcb>` · `--output <OUT.kicad_pcb>` · `--phase signals\|gnd` · `--report <FILE.json>`                                                                             | 输入与输出 KiCad PCB 文件路径、布线阶段（常规信号或地网连接/缝合）以及结构化 JSON 评估报告路径                                                       |
| **子集选择与增量锁定** | `--nets "N1,N2,..."` · `--net-order "N1,N2,..."` · `--no-rip` · `--gnd-no-rip` · `--plan-probe <FILE.json>`                                                                     | 仅布设指定网络子集、指定先后布线顺序、禁止为当前连接拆动异网铜皮，以及探测未连接受阻原因                                               |
| **空间区域与方向约束** | `--region <SPEC>` · `--net-region "NET=SPEC"` · `--direction <SPEC>` · `--net-direction "NET=SPEC"` · `--net-layers "NET=L1,L2;..."`                                            | 定义全局或逐网的几何限布区（`RECT` / `POLY` / `CIRCLE` / `EXPR` 表达式）、逐层/逐网 8 向 45° 走线方向掩码及可用铜层限制                     |
| **逐网精细约束与缩颈** | `--net-clearance "NET=MM;..."` · `--neckdown "NET=W/C/LEN"` · `--dru-out <FILE.kicad_dru>` · `--width-schedule pass` · `--width-power <MM>` · `--width-signal <MM>`          | 为特定网络（或 `*` 全部网络）指定独立间距、在距焊盘 `LEN` mm 内启用缩窄线宽 `W`/间距 `C` 并生成配套 `.kicad_dru`、按轮次区分电源与信号线宽 |
| **基础几何与工艺规则** | `--grid <MM>`（默认 `0.05`） · `--clearance <MM>` · `--track-width <MM>` · `--via-diameter <MM>` · `--via-drill <MM>` · `--hole-to-hole <MM>` · `--edge-clearance <MM>` | 设定搜索栅格步长、默认线间距、走线线宽、过孔外径与钻孔直径、孔到孔最小间距及板框安全边距                                                             |
| **搜索预算与并行控制** | `--passes <N>` · `--stagnant <N>` · `--time-budget <SEC>` · `--threads <N>` · `--rip-pen <COST>` · `--repair-depth <N>` · `--hist-decay <NUM>`                            | 控制最大迭代轮数、无进展提前停止轮数、总墙钟时间预算、并行工作线程数（默认全核）、拆线代价惩罚与冲突修复深度                                         |
| **扇出、规划与后处理** | `--fanout` · `--fanout-via` · `--plan` · `--pack` · `--window-repair` · `--lns <N>` · `--best-of <2..8>` · `--no-stitch`                                               | 启用 SMD 焊盘逃逸扇出、粗栅格容量走廊规划、候选路径冲突图精确打包、局部窗口拆线修复、网级大邻域搜索与多参数变体择优                                  |
| **GPU 加速与诊断**     | `--gpu` · `--no-gpu` · `--gpu-min-area <CELLS>` · `--self-check` · `--quiet` · `--verbose`                                                                                   | 开启 CUDA Delta-Stepping 代价场加速、设置启用 GPU 的最小窗口面积门限（默认 `5000000` cells）及开启运行期健全性自检                                 |

---

## 仓库结构

```text
OpenPDA-Router/
├── include/openpda/                 # 核心公共头文件与模块契约
│   ├── core.hpp                     #   纳米坐标、几何原语 Item、Board、Rules 与报告数据结构
│   ├── geom.hpp                     #   连续空间精确几何距离、多边形板框包含性与违规核验
│   ├── kicad.hpp                    #   KiCad 5–10 .kicad_pcb 解析器与字节级手术式重写器接口
│   ├── raster.hpp                   #   保守占据栅格、自身焊盘保护平面与过孔可行域生成
│   ├── field.hpp / field_gpu.hpp    #   CPU 基数堆与 CUDA GPU Delta-Stepping 精确代价场接口
│   ├── planner.hpp                  #   粗栅格容量走廊规划器
│   ├── select.hpp                   #   候选路径冲突图精确最大权重独立集选择器
│   ├── region.hpp                   #   几何限布区（RECT/POLY/CIRCLE/EXPR）与 45° 方向掩码解析
│   ├── stage5.hpp                   #   局部修复与走线质量评估接口
│   └── router.hpp                   #   协商拥塞主循环、逃逸扇出、拆线重布与后处理管线
├── src/                             # 核心 C++ 实现源码
│   ├── main.cpp                     #   CLI 参数解析、多变体调度 (--best-of)、DRU 导出与 JSON 报告输出
│   ├── kicad.cpp / zone.cpp         #   S-expression 解析、手术式重写、铺铜岛与禁布区多边形提取
│   ├── geom.cpp / raster.cpp        #   精确几何内核与多线程分带栅格化实现
│   ├── field_cpu.cpp                #   CPU 精确代价场搜索、聚焦窗口与密封证书判定
│   ├── field_gpu.cpp / field_cubin.inc # NVRTC / 驱动 API 动态加载、GPU 代价场调度与内嵌离线 Cubin
│   ├── planner.cpp / select.cpp / region.cpp # 粗规划、精确子集选择器与区域/方向约束实现
│   ├── stage5.cpp / local.cpp / repair.cpp / quality.cpp # 局部网格细化、约束修复与质量评估
│   └── router.cpp                   #   多轮 Pass 调度、防乒乓拆线、扇出、换层、打包、裁剪与缝合
├── cuda_probe/                      # 离线 CUDA 内核源码 (field_kernels.cu) 与重编说明 (README.md)
├── build/                           # 构建与工具链脚本
│   ├── toolchain.ps1                #   Clang / MSVC / Windows SDK / CUDA 自动探测与参数覆盖
│   ├── build_llvm.ps1               #   Clang LTO / PGO 主构建脚本
│   ├── build_tests_llvm.ps1         #   原生 C++ 测试套件编译与执行脚本
│   ├── build_cubin.ps1 / build_cubin.bat       #   调用 nvcc 编译指定 sm_XX 架构的离线 cubin
│   └── sync_cubin.py / embed_cubin.py # 同步内核源码哈希、计算能力常量并更新 src/field_cubin.inc
├── bench/                           # 基准评测、板卡预处理与文档契约检查工具（详见 bench/README.md）
├── tests/                           # 零框架原生 C++ 测试套件（详见 tests/README.md）
│   ├── test_*.cpp                   #   9 个模块级与端到端回归测试程序
│   ├── stm32/README.md              #   STM32 参考基准板制备流程与校验哈希说明
│   └── fixtures/README.md           #   KiCad 手术式重写测试板说明
├── skills/                          # 配套 Agent 慢脑绘制规范 Skill（参考开源 Skill 结合实战经验整理）
│   ├── kicad-sch/SKILL.md           #   KiCad 原理图 (.kicad_sch) 绘制与验收规范
│   └── kicad-pcb/SKILL.md           #   KiCad PCB (.kicad_pcb) 布局布线绘制与验收规范
├── CLI.md                           # 命令行参数、退出码与 JSON 报告完整参考手册
├── DESIGN.md                        # 核心架构设计决策与数值表示说明
└── LICENSE                          # MIT 开源许可证
```

---

## 开发阶段、演进路线与当前局限

### 开发阶段与演进路线（参照 [`RESULTS_SESSION.md`](RESULTS_SESSION.md)、[`RESEARCH_ALGORITHMS.md`](RESEARCH_ALGORITHMS.md) 与 [`PLAN_GLOBAL.md`](PLAN_GLOBAL.md)）

本项目完全以实测数据与成对 A/B 实验驱动演进，保留了所有关键的正向突破与经实测证伪的负向结论：

- **Stage 1 — 瓶颈剖析与原生 C++23 精确代价场内核（已完成）**
  针对早期 Python 布线器 79% 时间耗费于回滚重算与 13–17 µs/节点的解释器开销，结合 VLSI 迷宫布线与开源自动布线器架构调研 [5, 17, 18]，建立 `int64_t` 纳米级连续几何内核、手术式 `.kicad_pcb` 重写器、分级窗口精确代价场、三态搜索（`found` / `exhausted` / `capped`）、防乒乓拆线记忆（`RipupMemory` [17]）与全局最优快照回滚，在相同板卡上实现 **200–290×** 提速，并将两层 STM32F103C8T6 参考板的信号相收敛至 **0 个路由器未连接项**。
- **Stage 2 — 任意多层（2..8 层）、铺铜岛连通性与 CPU / GPU 异构加速（已完成）**
  将引擎从固定两层推广至任意 $L$ 层（全层贯通过孔边与逐层局部间距膨胀 [3, 4]）；实现 `ZoneIsland` 奇偶扫描线铺铜多边形建模与 `--phase gnd` 就近入地/自动缝合；对照并行全局布线文献 [14]，发现单场细粒度多线程 CPU $\Delta$-Stepping 因同步开销反慢于单线程基数堆（24.1 s vs 10.6 s）后将其果断退役，改为**主循环按网批多线程并行预计算代价场 + 确定性串行提交**（实测 2.8–3.1× 提速）；同时基于 $\Delta$-Stepping 与 GPU 迷宫布线思想 [13] 落地内嵌离线 SASS `cubin`（加载仅 0.06 ms，对比 NVRTC 冷启动 11–89 ms）的 CUDA 后端。
- **Stage 3 — 精细 PCB 工程约束与组合优化探索（已完成，含实测证伪记录）**
  落地逐网自定义间距（`--net-clearance`）、近焊盘缩颈与 `.kicad_dru` 导出（`--neckdown` / `--dru-out`）、SMD 四向余量逃逸扇出（`--fanout [--fanout-via]` [16, 18]，首轮减少四层板 13 处未连接）以及运行时几何限布区与 45° 方向掩码（`--region` / `--direction`）。同时对照学术界全局布线与局部重排文献 [15, 16]，系统实测并记录了在平台期**被证伪的尝试**：
  - *更细栅格（0.67× / 0.5× 步长）*：CPU 耗时增加 34%–117%，连接数反而减少 10–11 条；
  - *局部窗口拆线重排（`--window-repair` [15]）、网级大邻域毁坏重建（`--lns`）与无全局拓扑切换的候选路径 0-1 规划打包（`--pack` / 1 mm 粗网格 CEGAR `--plan` [16]）*：实测在四层高密度板平台期仅多闭合 0–1 条连接（未达 +5 条的止损门槛），证实局部拆铜后被拆网络因仍挤在同一瓶颈走廊而无法无损重建。
- **Stage 4 — 四轮代码审计与 19 项 Exact 字节级性能优化战役（已完成）**
  完成覆盖 KiCad I/O、栅格/代价场、布线核心与 CLI 的四轮独立审计（修复 net-0 安装孔穿透、自身焊盘过孔豁免越界、圆弧凹板框、GPU 上传缓存栈地址复用碰撞等 23 项缺陷），并将构建工具链统一收敛至 Clang `clang-cl` LTO + PGO。在严格要求**两块基准板四相位输出 `.kicad_pcb` SHA-256 逐字节不变**的红线下，逐项完成成对 A/B 验证：录用 19 项 Exact 优化（紧凑 32 位栅格单元、密封窗口证书提前终止、源点位图、废弃预计算跳过、单次距离填充、基数堆池化、追加式空间索引等），果断回退 8 项实测无收益或退化的候选（如窗口局部紧凑存储因 2×`imul` 地址映射反慢 2.8%–5.8%、线程持久池仅省 0.28% 等），累计将双板四相位耗时再削减 **18%–42%**。
- **Stage 5 — 局部重布保护、代价场探查与成组修复**
  选网清理保留授权范围外的铜，提交前按实际钻孔几何检查非金属化孔净距。只读场图可定位受困出口，成组修复可按端点路径和长度上限验收。N32 上也验证了 SWCLK 的粗细网格拼接、D1 授权联合重布、交叉换层、重填地铜回流走廊和等成本回溯。[Stage 5 开发规划](PLAN_STAGE5.md)
- **Stage 5 — 残余断线分类、割容量与全局拓扑规划**
  `--topology-probe` 对比当前与获准拆线后的固定障碍栅格，输出可达性和瓶颈割面。`--plan-topology` 从实际可用的跨格边和过孔点生成粗走廊，经细布与精确组合选择后原子提交。N32 Rev F 对照覆盖同网多簇和多网冲突，Rev D 保留了 D1 单阶段拒绝提交的对照。[接口与模型范围](CLI.md#read-only-residual-topology-diagnosis) · [N32 结果](PLAN_STAGE5.md#原路线的图论实验)
  收尾版增加物理支路联合定价与 `--plan-connected`，把格内互通区域分开建图。N32 回归覆盖自动细化、模板引出段复用、D1 两阶段修复及遗传候选搜索。[开发备忘收尾](PLAN_STAGE5.md#开发备忘收尾)
  Stage 5 收尾验收覆盖替代走廊定价、最后出口排序、重复阻点回传 OpenPDA、关键路径遗传门和 N32 单对象重填回流对照。[本轮收尾范围](PLAN_STAGE5.md#本轮收尾范围)

### 当前已知局限（详见 [`BUG_AUDIT.md`](BUG_AUDIT.md)）

- **高密度板的残余未连接**：固定焊盘、孔位和已布铜会限制可用出口。已有实验中，增加调度变体和局部拆线带来的收益有限。Stage 5 的场图会报告指定受困端点附近的阻挡铜和相关支路，供调用端选择局部修复范围。[残差实测](PLAN_GLOBAL.md#93-残差证据这是本轮最重要的产出)
- **KiCad 5 早期格式板文件的铺铜与写出语法**：若输入的 KiCad 5 `.kicad_pcb` 文件中铺铜区未保存已计算的 `filled_polygon`，布线器会发出告警并忽略该未填充铺铜（建议在布线前先用 `kicad-cli` 或 KiCad GUI 执行一次铺铜重填）。此外，重写器对**新增**的走线与过孔统一输出 KiCad 10 S-expression 语法（未触动的原板内容保留原语法），建议使用 KiCad 10 打开输出板。
- **GPU 可用范围**：逐网层限制、非单位层代价、区域或方向掩码、放宽过孔策略等条件会让相关场交给 CPU。GPU 模块按当前栅格和窗口计算完整距离场，支持自身铜皮的过孔许可检查。[GPU 模式与验证矩阵](CLI.md#gpu-field)
- **AVX-512 指令集选项尚未经过全面基准验证**：`-Cpu avx512` 仅启用编译器自动矢量化，尚未在各类 AVX-512 处理器上完成性能与回归基准核验，日常使用建议保持默认的 `avx2` 或兼容性最广的 `baseline`。

---

## 参考文献（References）

本项目在架构设计、复杂度边界分析与算法选型过程中参考了以下文献与开源工具（完整调研笔记见 [`RESEARCH_ALGORITHMS.md`](RESEARCH_ALGORITHMS.md) 与 [`DESIGN.md`](DESIGN.md)）：

### 1. 布线计算复杂度与理论下界

1. **Kramer, M. R., & van Leeuwen, J.** (1982). *Wire-Routing is NP-Complete*. Technical Report RUU-CS-82-4, Department of Computer Science, Utrecht University. ([PDF](https://ics-archive.science.uu.nl/research/techreps/repo/CS-1982/1982-04.pdf))
2. **Hartmann, T., Schäffter, M., & Schulz, A. S.** (1998). *Switchbox Routing in Very Large Scale Integration*. Theoretical Computer Science, 203(1), 31–49. ([PDF](https://web.mit.edu/schulz/www/epapers/hss-tcs-1998.pdf))
3. **Naclerio, N. J., Masuda, S., & Nakajima, K.** (1989). *The Via Minimization Problem is NP-Complete*. IEEE Transactions on Computers, 38(11), 1604–1608 (Tech. Report TR-87-42, Univ. of Maryland, 1987, [Link](https://drum.lib.umd.edu/items/28992c46-bae6-47fa-8d53-602d4b5c75ca)); **Chang, K. C., & Du, H. C.** (1988). *Layer Assignment Problem for Three-Layer Routing*. IEEE Transactions on Computers, 37(5), 625–632. ([DOI](https://doi.org/10.1109/12.4616))
4. **Saad, M., Vannelli, A., Zhang, H., & Terlaky, T.** (2008). *A Global Routing Algorithm in Multilayer IC*. COR@L / ISE Technical Report 08T-004, Lehigh University. ([PDF](https://engineering.lehigh.edu/sites/engineering.lehigh.edu/files/_DEPARTMENTS/ise/pdf/tech-papers/08/08t_004.pdf))

### 2. 协商拥塞、拉格朗日对偶与 LP 整性间隙

5. **McMurchie, L., & Ebeling, C.** (1995). *PathFinder: A Negotiation-Based Performance-Driven Router for FPGAs*. In Proceedings of the 3rd ACM International Symposium on Field-Programmable Gate Arrays (FPGA '95), pp. 111–117. ([DOI](https://doi.org/10.1145/201310.201328))
6. **Roy, J. A., & Markov, I. L.** (2008). *High-Performance Routing at the Nanometer Scale*. IEEE Transactions on Computer-Aided Design of Integrated Circuits and Systems (TCAD), 27(6), 1066–1077 (ICCAD '07, pp. 496–502). ([PDF](https://web.eecs.umich.edu/~imarkov/pubs/jour/tcad08-fgr.pdf))
7. **Zha, Y., & Li, J.** (2022). *Revisiting PathFinder Routing Algorithm*. In Proceedings of the 2022 ACM/SIGDA International Symposium on Field-Programmable Gate Arrays (FPGA '22), pp. 24–34 ([DOI](https://doi.org/10.1145/3490422.3502361)); **Shrivastava, S., Nikolić, S., Tanaka, S., Ravishankar, C., Gaitonde, D., & Stojilović, M.** (2025). *Guaranteed Yet Hard to Find: Uncovering FPGA Routing Convergence Paradox*. In 2025 IEEE 33rd Annual International Symposium on Field-Programmable Custom Computing Machines (FCCM '25), pp. 143–151. ([PDF](http://www.shashwatshrivastava.com/documents/FCCM25_Guaranteed_Yet_Hard_to_Find.pdf))
8. **Garg, N., Vazirani, V. V., & Yannakakis, M.** (1997). *Approximate Max-Flow Min-(Multi)Cut Theorems and Their Applications*. SIAM Journal on Computing, 25(2), 235–251; **Chuzhoy, J., & Li, S.** (2016). *A Polylogarithmic Approximation Algorithm for Edge-Disjoint Paths with Congestion 2*. Journal of the ACM, 63(5), Article 45, 1–51. ([DOI](https://doi.org/10.1145/2893472))

### 3. 平面割条件与同伦/拓扑优先布线

9. **Okamura, H., & Seymour, P. D.** (1981). *Multicommodity Flows in Planar Graphs*. Journal of Combinatorial Theory, Series B, 31(1), 75–81; **Kumar, N.** (2022 / 2025). *An Approximate Generalization of the Okamura-Seymour Theorem*. In IEEE Symposium on Foundations of Computer Science (FOCS '22). ([arXiv:2208.00795](https://arxiv.org/abs/2208.00795))
10. **Leiserson, C. E., & Maley, F. M.** (1985). *Algorithms for Routing and Testing Routability of Planar VLSI Layouts*. In Proceedings of the 17th Annual ACM Symposium on Theory of Computing (STOC '85), pp. 69–78. ([DOI](https://doi.org/10.1145/22145.22153))
11. **Kaufmann, M., & Mehlhorn, K.** (1992). *On Local Routing of Two-Terminal Nets*. Journal of Combinatorial Theory, Series B, 55(1), 33–58 ([PDF](https://people.mpi-inf.mpg.de/~mehlhorn/ftp/LocalRoutingTwoTerminalNets.pdf)); **Gao, S., Jerrum, M., Kaufmann, M., Mehlhorn, K., Rülling, W., & Storb, C.** (1988). *Homotopic One-Layer Routing*. In Proceedings of the 4th Annual Symposium on Computational Geometry (SoCG '88), pp. 142–150 ([PDF](https://people.mpi-inf.mpg.de/~mehlhorn/ftp/HomotopicOneLayerRouting.pdf)).
12. **Yan, T., & Wong, M. D. F.** (2008). *BSG-Route: A Length-Matching Router for General Topology*. In 2008 IEEE/ACM International Conference on Computer-Aided Design (ICCAD '08), pp. 499–505; **Kong, H., Yan, T., & Wong, M. D. F.** (2009). *Automatic Bus Planner for Dense PCBs*. In Proceedings of the 46th ACM/IEEE Design Automation Conference (DAC '09), pp. 326–331. ([Review PDF](https://www.jstage.jst.go.jp/article/ipsjtsldm/5/0/5_0_14/_pdf))

### 4. GPU / 多核并行布线、层分配与精确组合求解

13. **Meyer, U., & Sanders, P.** (2003). *$\Delta$-Stepping: A Parallelizable Shortest Path Algorithm*. Journal of Algorithms, 49(1), 114–152; **Lin, S., Liu, J., Young, E. F. Y., & Wong, M. D. F.** (2023). *GAMER: GPU-Accelerated Maze Routing*. IEEE Transactions on Computer-Aided Design of Integrated Circuits and Systems (TCAD), 42(2), 583–593 (ICCAD '21, pp. 1–8). ([DOI](https://doi.org/10.1109/TCAD.2022.3184323))
14. **Shen, M., Zhang, W., Luo, G., & Xiao, N.** (2020). *Serial-Equivalent Static and Dynamic Parallel Routing for FPGAs*. IEEE Transactions on Computer-Aided Design of Integrated Circuits and Systems (TCAD), 39(2), 411–423. ([DOI](https://doi.org/10.1109/TCAD.2018.2889773))
15. **Cho, M., Lu, K., Yuan, K., & Pan, D. Z.** (2007 / 2009). *BoxRouter 2.0: A Hybrid and Robust Global Router with Layer Assignment for Routability*. ACM Transactions on Design Automation of Electronic Systems (TODAES), 14(2), Article 32 (ICCAD '07, pp. 338–343, [PDF](https://www.cerc.utexas.edu/utda/publications/a32-cho.pdf)); **Chang, Y.-J., Lee, Y.-T., & Wang, T.-C.** (2008). *NTHU-Route 2.0: A Fast and Stable Global Router*. In IEEE/ACM ICCAD '08, pp. 338–343 ([Link](https://www.cs.nthu.edu.tw/~tcwang/nthuroute/)).
16. **Wu, T.-H., Davoodi, A., & Linderoth, J. T.** (2009). *GRIP: Scalable 3D Global Routing Using Integer Programming*. In Proceedings of the 46th ACM/IEEE Design Automation Conference (DAC '09), pp. 320–325 ([PDF](https://jlinderoth.github.io/papers/Wu-Davoodi-Linderoth-09.pdf)); **Bayless, S., Hoos, H. H., & Hu, A. J.** (2016). *Scalable, High-Quality, SAT-Based BGA Escape Routing* (MonoSAT). In IEEE/ACM ICCAD '16, Article 19 ([PDF](https://www.cs.ubc.ca/labs/isd/Projects/monosat/monosat_bga_iccad2016.pdf)); **Haas, A.** (2026). *Whole-Route Planning of a Memory Bus Between Two BGAs: An Exact Model of Crossings and Layer Changes, Negotiated to DRC-Clean Copper*. ([arXiv:2610.35601](https://arxiv.org/abs/2610.35601))

### 5. 开源自动布线器架构对照

17. **Wirtz, A., & FreeRouting Contributors**. *FreeRouting 2.x Autorouter Algorithm & Architecture*（非递归 Pass 调度、`RipupMemory` 防乒乓关系与多版本带评分版图快照）. ([Documentation](https://freerouting.org/freerouting/autorouter-algorithm))
18. **CUHK EDA** *CUGR / Dr.CU* ([GitHub](https://github.com/cuhk-eda/cu-gr)) · **TraceMaker** ([GitHub](https://github.com/DingoOz/TraceMaker)) · **KiCadRoutingTools** ([GitHub](https://github.com/drandyhaas/KiCadRoutingTools)).

---

## 文档导航

- **使用手册、架构设计与配套 Skill**
  - [命令行参数与 JSON 报告完整参考 (`CLI.md`)](CLI.md)
  - [系统架构决策与数值表示 (`DESIGN.md`)](DESIGN.md)
  - [PCB 布线算法理论与主流工具调研 (`RESEARCH_ALGORITHMS.md`)](RESEARCH_ALGORITHMS.md)
  - [离线 CUDA Cubin 内嵌与 NVRTC 动态加载机制 (`CUDA_OFFLINE.md`)](CUDA_OFFLINE.md)
  - [KiCad 原理图绘制与验收规范 Skill (`skills/kicad-sch/SKILL.md`)](skills/kicad-sch/SKILL.md) · [KiCad PCB 布局布线绘制与验收规范 Skill (`skills/kicad-pcb/SKILL.md`)](skills/kicad-pcb/SKILL.md)
  - [设计目标 (`GOAL.md`)](GOAL.md) · [Stage 5 开发规划 (`PLAN_STAGE5.md`)](PLAN_STAGE5.md) · [早期全局规划实验 (`PLAN_GLOBAL.md`)](PLAN_GLOBAL.md)
- **测试、基准与工程记录**
  - [原生测试套件说明 (`tests/README.md`)](tests/README.md) · [STM32 基准板制备说明 (`tests/stm32/README.md`)](tests/stm32/README.md) · [解析测试 Fixture 说明 (`tests/fixtures/README.md`)](tests/fixtures/README.md)
  - [基准测试套件与评测规范 (`bench/README.md`)](bench/README.md)
  - [离线 CUDA 内核源码与重编指南 (`cuda_probe/README.md`)](cuda_probe/README.md)
  - [代码审计修复清单与已知边界 (`BUG_AUDIT.md`)](BUG_AUDIT.md)
  - [当前状态速览 (`STATE.md`)](STATE.md) · [性能优化 Backlog (`PERF_BACKLOG.md`)](PERF_BACKLOG.md) · [性能调优 A/B 日志 (`PERF_TUNING_LOG.md`)](PERF_TUNING_LOG.md) · [构建产物哈希档案 (`ARTIFACTS.md`)](ARTIFACTS.md)
  - [实验结果汇总 (`RESULTS.md`)](RESULTS.md) · [历史测试会话记录 (`RESULTS_SESSION.md`)](RESULTS_SESSION.md)

---

## 贡献与许可

欢迎提交算法改进、Bug 修复、新测试覆盖以及新的基准测试切片。参与贡献前请阅读 [`AGENTS.md`](AGENTS.md) 与 [`PERF_BACKLOG.md`](PERF_BACKLOG.md)：

- 提交前请确保 `pwsh -File build/build_tests_llvm.ps1`、`pwsh -File build/build_tests_llvm.ps1 -SkipLto` 与 `python bench/check_cli_docs.py` 全部通过；
- 遵循**“绝不以布线质量换取速度”**的原则：任何改动不得增加未连接网络数、KiCad DRC 错误数或布线器新生成铜皮的几何违规；涉及性能的改动须在同构建层级下提供成对 A/B 实测对比，并在 PR 中明确列出“已验证项”与“未验证/残余风险项”。

本项目基于 [MIT License](LICENSE) 开源。
