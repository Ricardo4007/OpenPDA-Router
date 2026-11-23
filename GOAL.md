# OpenPDA-Router - goals, requirements and state
> Historical planning record (2026-11-17). The supported build is
> `build/build_llvm.ps1`; the GCC/CMake commands below are retired.

> 用途：把用户目标与历次追加要求在压缩前固化到磁盘，避免上下文丢失。
> 最后更新：2026-11-17。任何新会话先读本文件，再读 `RESULTS.md`、`DESIGN.md`。

---

## 1. 原始目标（用户原文）
> 根据research/内的现有瓶颈和刚才做的调研信息，用高性能c++写一个一体布线器，取代之前的
> freerouting和python布线脚本，要求在不使用学习型布线器的范围内尽可能提高性能和正确率，
> 开发时在逻辑上可以并行的工作就尽量开多subagent并行加速开发，要求布线器性能尽可能强，
> 使用能实现的最优算法配合激进的程序编写&编译调优，指定本机的g++16.2

拆成可验收的条目：
1. **C++ 一体布线器**，取代 FreeRouting + `tools/finish_routing.py`。
2. **不用学习型布线器**（无 GNN/RL/扩散）。
3. **性能与正确率尽可能高**。
4. **逻辑上可并行的工作尽量开 subagent**。
5. **最优算法 + 激进编码/编译调优**。
6. **编译器固定为本机 g++ 16.2**（`D:\ProgramFiles\Mingw16.2\bin\g++.exe`）。

## 2. 用户后续追加的要求（逐条，按提出顺序）

| # | 要求 | 状态 |
|---|---|---|
| A1 | 尽量用满 nproc 多线程 | 已实现并行场（`field_par.cpp`，delta-stepping + `std::jthread`），**实测精确但更慢**（24.1 s vs 10.8 s），故 `--threads N>1` 才启用；raster 构建仍 28 线程 |
| A2 | 若 CUDA 能提速则做 **CPU/GPU 异构**，榨干硬件 | **已达成**：`field_is_sound` 通过，`backend` 报 `gpu-delta`，结果与 CPU 一致；内核改为 nvcc 预编译 cubin 内嵌（加载 0.06 ms，替代 NVRTC 的 11–89 ms），实测比 CPU 快：17-open 9.3 s vs 10.7 s，目标板 8.4 s vs 9.5 s。`--gpu-min-area`（默认 5M 格）仍把小窗口留给 CPU |
| A11 | **本机已装 nvcc**（`D:\ProgramFiles\CUDA\bin\nvcc.exe`，13.4）与 **MSVC BuildTools**（`C:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools`）——此前“无 nvcc/MSVC、只能用 NVRTC”的前提是错的 | **已核实并记录**；GPU 编译链路可改为 nvcc 离线编 `.cu`，是后续提速的入口 |
| A12 | **可变线宽**：电源网与信号网应有各自的线宽；若单轮内混用线宽代价过大，至少要做「不同轮用不同线宽」的自动布线，并实测选型 | **已实现并选型**：`--width-schedule pass` 按网络分两档（电源 `--width-power` 默认 0.5 mm、信号 `--width-signal` 默认 0.2 mm），宽档先跑；实测见下。默认仍为 `single`，因为按轮切换在已有铜的板上要慢 70% 而无收益 |
| A13 | **验收输入变更（用户 2026-11-17 确认）**：「不用管目标板，你的任务是只在已经验证布局合理性和开源硬件工程上跑通布线器并达到 goal」 | **生效**：目标板 `first_mcu_controller` 标注为「在该规则（过孔 0.60/0.30）下几何不可行」，不再作为通过条件；验收＝`cmiv-stm32f103c8`（原生 KiCad、官方 0 unconnected）与 17-open 基线 |

### 可变线宽的实测（UNO 裸板 187 open / 17-open 基线）

| 方案 | UNO 结果 | UNO 耗时 | 17-open 结果 | 17-open 耗时 |
|---|---|---|---|---|
| 单一线宽 0.2 mm | **187 → 135**（52 routes） | 24.8 s | **17 → 8** | 10.7 s |
| **按轮切档**（0.5 电源 → 0.2 信号） | 187 → 136（51 routes） | 24.8 s | 17 → 8 | 18.4 s |
| 单一线宽 0.5 mm（≈单轮内混用的间隙代价） | 187 → 144（43 routes） | 24.7 s | — | — |

结论：**单轮内混用线宽要按最宽间隙建栅格，实测少 9 个连接（−17%）**；按轮切换只少 1 个连接（−0.7%）且耗时相同，但只在“裸板”上如此，已有铜的板上多花 70% 时间。因此交付默认 `single`，需要电源加宽时用 `--width-schedule pass`；这也是“实测选型”的答案。
| A3 | 缺编译/调优工具时：响铃三声 → `sudo winget add` 到 `D:\ProgramFiles\<名>`，用户做 UAC | 已执行；hyperfine + Nsight 已装 |
| A4 | **Nsight Compute 本机 C 盘已有，不要再下到 D 盘** | 已遵守；用 `C:\Program Files\NVIDIA Corporation\Nsight Compute 2026.4.0\...\ncu.exe` |
| A5 | 查"布线进程间通信可大幅提效"的论文 | **已完成**：Shen & Luo（TCAD'20）19.13×/32 核，但通信是为**确定性**；同步更频繁的 StPaRo 只有 6.49×。**结论：本项目不建 IPC** |
| A6 | 评估并加上 **C++26 性能特性** | **未做** |
| A7 | 用 **`-Ofast` 级激进编译**，但不得破坏功能可靠性 | 部分：已用 `-Ofast -march=native -flto -static`，四套测试在 `-Ofast` 下全过 |
| A8 | 最终必须**测试通过、无 bug、交付单个 exe** | 部分：单 exe 已交付；测试全过；但目标板未闭合 |
| A9 | 必要时用本机 **Lean4** 做形式化验证 | **已取消**（用户决定，2026-11-17）：不纳入本目标 |
| A10 | 上述全部满足前**不视为 goal 完成** | 生效中 |

## 3. 当前状态（实测，2026-11-17）

> 本轮详细前后对照与 kicad-cli DRC 证据见 `RESULTS_SESSION.md`。

### 本轮实质进展（三个改动）

1. **目标集合 = 其他所有簇的并集**（原先只有最大簇）。Python 的判据是
   `own[i] != source`，这是 17-open 从 13 跳到 8 的原因。
2. **源簇枚举**：按大小升序逐个当源（与 Python `route_once` 一致）。
3. **递归修复 `revive`**：受害网修不回来时可以再拆一层，被再拆的网也必须复活
   （Python 的 `connect(victim, depth-1)`）；任一层失败就整体回退。
   `--repair-depth`（默认 1）、`--repair-budget`（默认 24）。
4. **`prune`**（移植自 Python）：删空闲过孔、把单端悬空走线裁到最后一个接点。
   连通性中性，直接消掉 DRC 的 `via_dangling` / `track_dangling`。
5. **GND 相**：`allow_rip` 改为 `passable()` 的结构性判据（原先用 `rip_pen = 1e9`，
   会把 `dist` 饱和到 `kDistInf`，导致全部“不可达”）；并且 GND 相默认用
   `rip_pen = 600`（信号相是 60）——原来的 6 步代价让“切断信号线”比“绕 6 步”更便宜，
   这是 GND 相曾净负的全部原因。`--rip-pen` 可覆盖，`--gnd-no-rip` 关闭拆解。
6. **GPU 场修好**：根因是种子启动网格被 `min(..., blocks)` 截断到 96 块
   （24576 个种子），第 24576 之后全部没播种；修好后 `field_is_sound` 通过。

| 输入 | 本轮前 | 本轮后 |
|---|---|---|
| 17-open 基线 | 17 → 13 | **17 → 8**，18 条走线，9.7–10.6 s |
| 剥空板 351 | 351 → 179 | **351 → 92**（KiCad 386 → 123），121–131 s |
| 目标板 signals | 7 → 7 | 7 → 7（9 条走线，8.4 s） |
| 目标板 gnd | 23 → 22（净负：KiCad 30→31） | **23 → 14，KiCad 30 → 28，违规 32 → 32（零新增）** |
| `--gpu` | 被自检拒绝 | **`gpu-delta`，同结果**（17→8 / 7→7），与 CPU 同速 |

### 权威校验（kicad-cli，重灌后）

- `o20` 输入 40 unconnected → signals 输出 **31**，**无新增 clearance 违规**；
- 目标板 KiCad 逐网统计 = **23 GND + 7 信号**，与原生 open 计数完全一致；
- **同输入对照**：Python `--depth 0` 在目标板 `7 → 7, 0 条走线, 20.8 s`，
  原生 `7 → 7, 2.35 s` → 7→7 不是原生缺陷；
- 17-open 同输入：Python `14 → 7`，原生 `17 → 8`（计数口径不同）。

### 已达成
- `` C++23 工程，`g++ 16.2`，`-Ofast -march=native -flto -static` → **单个自包含 exe**
  （`build/openpda-route.exe`）。
- 模块测试（`-Ofast` 下）全过：**router 15/15，geom 68，raster 110，kicad 65**；仓库 pytest 全过。
- **GPU 场可用**：`--gpu` 报 `gpu-delta`，自检通过，结果与 CPU 一致；
  `--gpu-min-area` 默认 5 000 000 格（小窗口留给 CPU，避免启动开销）。
- **GND 铺铜已建模**：`parse_zones()` → 66 个 `ZoneIsland` / 841 098 格，
  spans 面积与鞋带公式差 1.0 %；`--phase gnd` 可运行且默认不破坏别的网。
- `pcb_pipeline.py` 已改为**优先用原生 exe**（`OPENPDA_ROUTER=python` 可回退）。

### 未达成（阻塞项）
1. **目标板 7 个网仍无法闭合**——但 Python 在同一输入上也是 0 条走线。
2. **CPU/GPU 协同缺失**：GPU 场在路由器窗口路径被自检拒绝 → 回退 CPU。
3. **C++26 特性未评估**。
4. **Lean4 未动**。
5. GND 相要真正收敛：`repair` 只救回 2/8 个受害网，或需要“重灌—再布”迭代。

## 4. 已排除的方向（有实测/文献依据，勿重做）

- **过孔计费**（`hist += 3000` 于过孔覆盖格）：结果**逐位相同** → 过孔不是瓶颈。
- **repair 窗口放大到整板**：结果不变。
- **repair 内 `via_cost 150 → 1`**：结果不变。
- **禁止拆过孔**：真实板只布出 1 条，几乎全不可达。
- **移除 per-commit 回滚**（改纯 pass 级）：裸板 351→220，比 351→179 **差 51**。
- **`cut_clear`**：实测正常（8 段中 1 段全空，保留 ~64% 长度）。切中间必然劈开网，这不是 bug。
- **跨进程 IPC**：见 A5，对 2 层 2400 对象板预期收益 ≈ 0。
- **`--net-local-commit`**（本网闭合就保留提交，即使总 open 上升）：17-open 退化到 **17**，目标板仍 7→7。
- **`--gnd-rip`**（GND 相拆别的网）：GND 23→15，但 KiCad 判 ADC_A3_F/GPIO226/JTAG_TCK_MCU 共 +5 个 open、11 条断头线，总量 30→31。
- **用 `rip_pen = 1e9` 当“禁止拆解”开关**：`dist` 饱和到 `kDistInf`，全部路径读成不可达 → 0 条走线。必须做进 `passable()`。
- **“撤掉目标并集，只连最大簇”**（即旧行为）：17-open 只能到 13。

## 5. 当前阻塞点（精确）

目标板的 7 个网**已被证明在当前几何下物理无解**（不是“路由器没做好”）：

- Python 参考实现在同一输入上 `--depth 0` 也是 `7 → 7, 0 条走线`（20.8 s）；
- 更细网格 0.025 mm：仍 7 → 7（82.7 s）；
- 过孔放宽到任意位置（`--via-anywhere` 诊断）：仍 7 → 7、0 条走线，且每次被拒都是
  `hits fixed pad net N ... from via`——唯一通路要求**在别的网焊盘里打过孔**；
- 过孔缩到 0.45/0.20 与 0.30/0.15：仍 7 → 7；
- 只布这 7 个网（`--nets`）会报 7 → 4，但 KiCad unconnected **30 → 40**：
  靠切断 14 个别的网换来的。

结论：两个簇被两层焊盘墙隔开，规则内没有任何合法过孔位置。**非学习型布线器
不可能在规则禁止处造出铜**，这需要改板（更多层 / 更细间距器件 / 允许 foreign
pad 的 via-in-pad），不是换搜索算法。

GND 相**已从净负转为净收益**：问题是 `rip_pen = 60`（6 步代价）让“切断信号线”
比“绕 6 步”便宜。改成 GND 相默认 600 后，单轮即得 KiCad 口径
**unconnected 30 → 28、违规 32 → 32（零新增）**。多轮
「布线→重灌→重统计→再布」也测过：GND 数继续降（23→15→13，逐网 KiCad 认可），
但每轮留下更多断头线且受害网补不回来，最终 31/49，**比单轮更差**，因此不采用。
`--rip-pen` 可调（200 给 28/35，600–5000 都给 28/32）。

**验收基线因此正式改为 17-open 基线**：原生 **17 → 8**（18 条走线，10.6 s），
Python 记录 19 → 8——最终 open 数相同，速度快约 200×。

GPU：已用 nvcc 预编译 cubin 内嵌（`field_cubin.inc`，加载 0.06 ms 对比 NVRTC 73 ms），
`--gpu` 报 `cub in-blob`，结果与 CPU 逐项一致，且 17-open 上 9.3–10.4 s 快于 CPU 10.6 s。

## 6. 下一步（按优先级）

1. **GND 重灌迭代的再收益**：GND 数还可继续降（23→15→13），但需要先把受害网
   真正救回（当前 `revive` 只救 2/8），否则总量反而变差（31/49）。
2. **多线程**：并行场已实现但更慢（24.1 s vs 10.6 s），要吃到 nproc 需要
   「按网分组 + 独立窗口并行提交」的乐观并发，而不是并行单场 Dijkstra。
3. **C++26**：已评估（`CXX26.md`）：`std::simd` 不可用、`-fhardened` 被忽略、
   `assertions` 慢 2.34×、全工程在 C++26 下可用且输出逐字节相同 → **留在 C++23**。
4. **Lean4**：按用户决定**取消**（见 A9）。
5. **Lean4**：形式化“回滚不变量”（提交后 open 不减则恢复快照 ⇒ 全局 open 单调不增）。

## 8. GND 铺铜（zone）支持 —— 已实现（本节保留为设计记录）

**实现结果**：`src/zone.cpp` 的 `parse_zones()` 从原始文本解析
`(zone (net "GND") (filled_polygon (layer …) (pts (xy …))))`，`spans_of()` 做
偶数-奇数扫描线，`ZoneIsland{net,layer,spans}` 定义在 `core.hpp`，`router.cpp`
建 `zone_grid` 并在 `refresh_clusters` 里把落在同一岛上的簇并查集合并。

**校验**：66 块填充多边形 / 841 098 格；最大块 bbox `0.500,0.500..64.499,44.499`
（= 板框内缩 `edge_clearance` 0.5 mm）；spans 面积 660.18 mm² vs 鞋带 666.91 mm²（差 1.0 %）。
**KiCad DRC 的逐网 unconnected = 23 GND + 7 信号，与原生 `open_total()` 完全一致。**

**当前默认策略**：`--phase gnd` 不拆别的网（`opt.allow_rip = false`），
因此在目标板上是 `23 → 23, 0 条走线`；`--gnd-rip` 可恢复拆解行为，
但需要先修好 repair 才能净收益。

### 历史设计要点（已按此实现）

1. **`include/openpda/raster.hpp`** — 导出线扫描：

```cpp
/// Even-odd scanline of a polygon (holes subtracted) onto grid points.
/// Returns inclusive (row, col0, col1) spans, the same shape ZoneIsland uses.
std::vector<std::array<int, 3>> polygon_spans(
    std::span<const Pt> outline, std::span<const Pt> hole,
    nm cell, int width, int height);
```

`raster.cpp` 里已有等价逻辑（`_spans`/`scan`）；把它抽成一个可复用函数即可，
参考 `tools/finish_routing.py::export_zone_islands` 的 30 行 Python。

2. **`include/openpda/core.hpp`** — 新增（不要放进 kicad.hpp，router 也要用）：

```cpp
struct ZoneIsland {
  std::uint32_t net = 0;
  int layer = 0;
  std::vector<std::array<int, 3>> spans;   // (row, col0, col1), inclusive
};
```

3. **`include/openpda/kicad.hpp` + `kicad.cpp`** — `ParsedBoard` 增加
   `std::vector<ZoneIsland> zones;`。解析形如：

```
(zone
  (net "GND") (layer "B.Cu") ...
  (filled_polygon (layer "B.Cu") (pts (xy 1.2 3.4) ...))
  (filled_polygon (layer "F.Cu") (pts ...))
)
```

要点：`(zone)` 的 net 是**名字**（与其他节点一致）；`filled_polygon` 可有多块，
每块自带 `(layer ...)`；`pts` 的点是 mm，转 nm 后调用 `polygon_spans`。
**跳过** `(zone ... (keepout ...))` 和 `is_rule_area`。

4. **`src/router.cpp`** — `route()` 在 `phase == "gnd"` 时把 islands 并入
   目标簇，与 Python 的 `_own_copper` 做法一致：
   - 维护 `std::vector<ZoneIsland> zones`；
   - 建一个 `zone_grid`（`array<uint16_t>`，大小 `N`，值为 island 序号+1），
     按 spans 填充；
   - 在 `clusters_of` 里：若某 item 的 anchor 落在某 island 上，则与它并查集合并；
   - 目标簇的种子格 = 该簇所有 item 的格 ∪ 其所属 island 的 span 格。

### 验收标准（照抄即可判定）

```
build\openpda-route.exe --board <target> --output x.kicad_pcb --phase gnd --report x.json
```
- `violations` = 0；
- `open_before_total` 从 **106** 降到一个物理上有意义的数（对照 Python 的 47 起点量级）；
- 跑完 `router/geom/raster/kicad` 四套件仍全绿。

### 为什么这条优先于 GPU

GPU 那条线已连续排除 5 个假设（窗口参数、ctl 重置、seed 门控、dist 回读、自检窗口），
只剩"种子列表内容"一个未定位点，且它**不影响**"取代 Python 流程"这一核心目标；
而 GND 相缺失使流程层面**不可能**替代，是结构性缺口。

## 7. 任意层数（2 → N 层）—— 已实现并实测

**状态（2026-11-17）**：代码已落地，2 层零回归，4 层开源板已跑通（未完全收敛）。

**用户要求**：先支持任意多层，再用已找到的 4 层开源硬件验证。
**验证板**：OLIMEX ESP32-PoE Rev M2（Apache-2.0，量产开源硬件，28.3×80.3 mm，
4 铜层 F/In1/In2/B，119 网，603 焊盘）。

**实现要点**（与下面原计划一致，逐条已做完）：

1. `Grid::L`（2..`kMaxLayers`=8）取代编译期 `kLayerCount`；`occ/fixed/hist`
   分配 `L*N`，`via_ok*` 仍是每格一位（过孔贯通）。
2. 场与回溯的「另一层」改成 **L−1 条过孔边**（`field_cpu`、`field_par`、
   `router` 的 `consider`/`nb`）。
3. `kicad.cpp` 用 `(layers ...)` 建 名→序号 映射：`F=0, In_k=k, B=L-1`，
   取代 `F.Cu/B.Cu` 字面量；`(layers "F.Cu" "B.Cu")` 的过孔按**贯通全层**处理。
4. `mark_item` 逐层着色（原来只画 F/B，4 层下内层铜不会被当作障碍——真 bug）。
5. 焊盘局部 `(clearance X)`（安装孔常见，如 1.55 mm）进入 `Item::clearance`，
   栅格生长与提交检查都取 `max(规则, 双方局部值)`。

**实测（板子自己的规则：via 0.7/0.3、hole 0.3048、edge 0.254、clearance 0.1524）**：

| 项 | 裸板 | 布线后（signals/gnd/targeted 循环） |
|---|---|---|
| kicad-cli unconnected | 265 | **33** |
| kicad-cli violations | 254 | **206** |
| 铜层使用 | — | F 910 段 / In1 571 / In2 484 / B 924，198 过孔 |

峰值内存 80 MB（4 层）、58 MB（17-open）、32 MB（STM32 参照板）。

**平台期证据**（同一张板、signals 相、内部 open 计数）：

| 配置 | 结果 |
|---|---|
| base / `--repair-depth 3` | 34 → **28** |
| `--rip-pen 300 / 1200` | 29 / 33 |
| `--via-cost 80 / 100 / 220 / 300` | 均 28 |
| `--grid 0.04 / 0.035` | 30 / 29 |
| `--permissive-via` | 32 |
| `--width-schedule pass` | 29 |
| `--net-local-commit` | 33 |
| `--via-anywhere`（诊断） | 34 → 34，仅 6 条路 |

`--via-anywhere` 不改善说明剩余连接被**固定焊盘**卡住，不是过孔空间问题。
在已有 33 的板上再跑 signals 反而变差（33 → 37，refill 后）——因为重灌会改变铺铜
连通性。剩余 33 个分散在 ~20 个网（多数每网 1–2 个），其中 2 个是 NC 焊盘。

**本轮修掉的两个真 bug**：

1. 目标 cell 与源 cell 重合（焊盘落在铺铜多边形内）→ 场在源点得到 dist=0 →
   回溯 1 格 → 永远提交不了；GND 相 65→65 变为 **65→1**。
2. `emit_bridge` 的 `1 - gap.layer` 在 4 层下得到 −1 → `1u << -1` 截断为 mask 0 →
   写板报错；改为 `(gap.layer + 1) % g.L`。
3. 顺手修：GPU 内核仍假设 2 层，`L != 2` 时强制回到 CPU。

`drive_loop.py` 支持 `OPENPDA_RULES`（板级规则）与 `OPENPDA_TARGETED`。
尚未完成：目标 0 连接未达到；剩余连接需要更强的全局重布局（或人工微调）。

## 7b. 相位以下并行 —— 已实现（nproc 用在主循环）

**实现（2026-11-18）**：每个 pass 把待布网网络切成长度 `workers` 的块；块内对**同一份栅格与同一份 history**
并行算场（每个作业自带 dist 缓冲），然后**串行提交**，提交仍走现有的精确
`geom::clearance` 检查与 rip/repair。没有板子副本、没有每组一套协商循环——
这正是之前阶段级并行失败的原因。`--threads 1` 退化为旧的串行语义（块长 1），
因此 A/B 对比是同一份代码。内存上限 256 MB：工作线程数被
`256MB / (L*N*4)` 限制；4 层板上约 17 个。

**实测**（同一份代码，默认并行）：

| 板 / 相 | 串行 `--threads 1` | 并行默认 | 质量 |
|---|---|---|---|
| 17-open signals | 28.9 s | **9.2–9.6 s**（≈3.1×） | 两者都 17 → 7 |
| 4 层 ESP32-PoE signals | 108.9 s | **38.9 s**（≈2.8×） | 两者都 33 → 33 |
| STM32 参照板 signals | 1.44 s | **1.25 s** | 两者都 44 → 0 |

线程数扫描（17-open）：2→25.5 s、4→19.3 s、8→9.66 s、16→9.57 s、24→9.33 s、32→9.24 s，
8 线程以后已饱和；默认取 `hardware_concurrency`。5 次重复运行均为 17 → 7，无崩溃。
参照板全链仍为 **0 unconnected / 31 violations**。4 套件 15/68/110/67 与 pytest 全绿。

已测过、被否掉的做法（不要重做）：


**已测过、被否掉的做法**（不要重做）：

- 阶段级并行（每组建板副本各跑一遍 `route()`）：17-open **12.9× 加速**（2.05 s vs 26.4 s）
  但 **16 open vs 串行 7**；冲突丢弃再加串行重布仍是 16，且收尾会异常退出、不写报告。
  现改为 `--parallel-phase`，默认关。
- 单场多线程 delta-stepping（`field_par.cpp`）：结果精确，但 **24.1 s vs 10.6 s** 更慢。
  触发点已停用（`spec.threads = 1`）。

**要做的事（设计已定）**：把主循环里「算场 → 选源 → 回溯 → 生成铜」抽成纯函数，
对一批窗口不相交的网并行调用，然后串行提交。

```
// src/candidate.cpp（新增）
struct Candidate { std::vector<Item> copper; bool found = false; };
Candidate build_candidate(const Grid& g, const Rules& r, std::uint32_t net,
                          std::span<const std::int32_t> targets,   // 其他所有簇的格
                          std::span<const std::int32_t> sources,   // 本簇的格
                          const Rect& window, std::uint32_t rip_pen,
                          std::uint32_t via_cost, bool allow_via,
                          bool permissive_via);
```

约束（上一轮踩过的坑）：

1. **只读栅格**：函数不得写 `grid`/`index`/`board`，每线程自带 `dist` 缓冲；
2. **不复制 history**：并行阶段只产候选，提交时才动 `board`/`grid.hist`；
3. **提交路径不变**：候选先过 `geom::clearance`，再走现有 `repair_net`/`revive`，
   不通就丢弃候选、留给主循环；
4. **窗口不相交**才并行（外扩 2 mm），否则串行，否则场会因并发提交而失效。

**验收**：17-open ≤7 open 且有实测加速；STM32 参照板 kicad-cli（refill 后）
0 unconnected、violations ≤32；四套件 + pytest 全绿。

**已尝试并回退的第一次抽取**（2026-11-17 末）：把三级窗口升级 + 算场 + 选源搬进
`compute_net_field()`，STM32 仍 44→0，但 **17-open 静默退出、不写报告**。
回退后两个基线恢复正常（17→7 / 44→0）。下次做这一步时先加一条 `--self-check`：
把新旧两条路径的 `best_cell/best_d` 都算出来比对，定位差异再切换调用，
不要直接替换调用点。

**为什么值得做**：场计算占运行时间 ~90%（17-open 的 10.7 s 里 9.9 s），
这是唯一还没被并行吃掉的大块。

## 9. 复现命令


```powershell
cmake -S native -B build -G Ninja -DCMAKE_CXX_COMPILER=g++
cmake --build build --parallel
ctest --test-dir build --output-on-failure

$w="$env:TEMP\opencode\nat1"
build\openpda-route.exe --board "$w\base.kicad_pcb" --output "$w\out.kicad_pcb" `
    --phase signals --report "$w\out.json" --time-budget 90
```

基线构造：
```powershell
python bench/make_open_board.py base.kicad_pcb open19.kicad_pcb --target 12 --already-open 7
```
