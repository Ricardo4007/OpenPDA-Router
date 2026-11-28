# OpenPDA-Router - current state

当前交付（2026-11-28）的原生源码提交为 `bc39ae4`。`build/openpda-route.exe` 默认使用聚焦窗口进行 CPU 布线，`--no-focused-field` 可切回普通代价场。完整哈希、冻结 PGO 和复现命令见 [交付清单](ARTIFACTS.md#current-delivery)。下文保留 2026-11-20 及以前的工作记录。

## 交付态（2026-11-19 起）

- **仅 Clang 构建**：Clang 23.1.5 `clang-cl` `/O2 /arch:AVX2 /MT -flto` + PGO，
  脚本 `build/build_llvm.ps1`；交付 `build/openpda-route.exe`，
  当前 SHA-256 `DF5EC1D46B743D3E543915CA63BB56A8A186BB56FCB95178399C6CA6EE23C2E6`
  （E0 GPU parity + E1 统计 + A1 快速除法 + C1 cluster 索引 + B1 跳过剩场 +
  E4 重训 PGO + B2 密封窗口终止 + A7 单次 dist 填充 + A5 source bitset +
  B4 零 pass 停止 + C7 pad 标志缓存 + C8 score scratch + A6 heap 池 +
  A8 密封证书坐标 + C4 延迟 incumbent 评分 + C2 append-only 索引 +
  C3 per-item cell 缓存 + C6 pad guard 基础平面 + A3 packed cell）。
  冻结 profile：`profiles/openpda-clean.profdata`（本地文件，不入 git），
  SHA-256 `7BDFB575BFB8FF298748D37C962D0357BAD778DAB0474A2ED1AFD5277AC96EA1`；
  `/Brepro` + 冻结 profile 可字节复现。P0 交付备份在
  `build/openpda-route-p0.exe`，SHA-256 `2915456A...D90D3E`。
  GCC 构建、GCC PGO、GCC 二进制和 GCC-vs-Clang 对照全部退役，不再更新或测量。
  本文件下方 2026-11-18/19 的 GCC 段落只作历史记录。
- **性能基准只有两块板**：STM32 `cmiv-stm32f103c8`（prepared bare）和
  `tests/hades/HadesMicro/HadesMicro.kicad_pcb`（两者均为本地文件，不入 git）。
  s17 / bare 四层 / 17-open 只作正确性 smoke，不再作为性能决策依据。
- **GPU 窗口 parity 是 P0 正确性问题**：`field_gpu` 的窗口边界/层边/过孔边
  必须逐 cell 与 CPU 一致；修好前 `--gpu` 仍视为 experimental，见
  `PERF_BACKLOG.md` E0。
- **质量门**：exact 改动要求两块基准板 SHA-256 一致、open 数一致、DRC 类别一致；
  gated 改动要求 open 数不增、DRC error 不增、router 新铜违规不增，并在
  `PERF_TUNING_LOG.md` 留 A/B。
- 参数手册：`CLI.md`；`bench/check_cli_docs.py` 做一致性检查。

## 已达成

- 2026-11-20 exact campaign 完成：所有 exact 项已尝试并落日志。交付
  `93CA0539...`；四相位板 SHA 仍是 P0 的四个哈希。单次对比 P0（不同窗口，
  非受控 A/B）约 STM32 signals −18%、GND −38%，Hades signals −42%、GND −22%；
  受控证据是日志里逐包的成对两层 A/B。接受的项：E0/E1/A1/B1/E4/B2/A7/A5/
  B4/A6/A8/C4/C3/C6/A3/C2-append/C1/C7/C8；拒绝/回退：A2/A4/B5/B6/C2-dense/
  C5/E3/E4-outlining；E2 在基准板上不需要（RSS 28.5–164.6 MB vs 256 MB）；
  B3/D1–D4 因红线排除。
- `cmiv-stm32f103c8`（2 层）：65 → **0 未连接 / 31 违规**（官方 0/32）。
- 17-open：17 → 7。
- 四层 OLIMEX ESP32-PoE：265 → 44（GPU 首轮）/ 57（CPU 首轮），长链 29–33；
  违规 254 → 190–206。
- nproc：主循环按网批并行（`--threads`，默认全核），17-open 3.1×、四层 2.8×。
- 层限制：`--net-layers "GND=In1.Cu;+5V=B.Cu"`（无硬编码绑定）。
- GPU：窗口 parity 已修复（E0，2026-11-19）。根因是上传缓存按
  `(Grid 地址, Grid::version)` 命中，而新 Grid 可能复用栈地址且 version 从 0
  开始，导致窗口场读到上一块板的 occupancy；现在每次命中都逐字节比对
  `occ/fixed/via_ok/via_ok_fixed/hist`。`test_field_gpu` 在 Clang LTO 和
  no-LTO 诊断档都全绿；STM32 `--gpu --gpu-min-area 100000` 与 CPU P0 板 SHA
  完全一致（97 个 GPU 场，0 次 self-check 拒绝），Hades GPU==CPU。`--gpu`
  仍是 opt-in（默认 5M cell 门限，小板需显式降低），不支持
  `--net-layers`/`--permissive-via`/region/direction，会回退 CPU。
- 统计口径（E1，2026-11-19）：`field_seconds` 现在包含所有场计算（含被
  precompute 丢弃的场、嵌套 `--cycles` 子运行），是各 worker 的后端时间之和，
  可大于墙钟；新增 `precomputed_fields`、`wasted_fields`、
  `wasted_field_seconds`、`precompute_seconds` 和
  `stages{build,passes,precompute,stitch,plan,pack,window_repair,lns,prune,cycles,unaccounted}`。
  旧 `field_seconds` 数字不可比。`fields` 仍只计被消费的 escalation 层数。
- Benchmark：STM32 输入已钉在 `tests/stm32/`；一条命令出日志条目
  `bench/perf_bench.py`（`bench/README.md`）。
- 套件：router 全绿 · geom 81 · raster 120 · kicad 97 · select 17 · planner 21
  · region 23 · field_gpu 全矩阵在 LTO 与 no-LTO 诊断档都 PASS · pytest 全绿。

## 本轮已试且无效（勿重做）

history 衰减、每轮重排、N×N 分区排序、固定/扩张窗口拆解重排、定向相+修复相
（29→43 恶化）。原因：残差中 ~12 个是拥塞型（独占板面可布通），~15 个是焊盘/
几何型（独占也布不通）；局部重布无法补回被拆的网。

## FreeRouting 对比（同板）

- 带铺铜：FR 164 未连接（只用 F/B，穿不过 plane），我们 38。
- 去铺铜：FR **3** 未连接但 426 违规（199 线宽、45 孔距）；我们 29 未连接、9 条 error。
- FR 安装：`%TEMP%\freerouting\freerouting.jar` + `jdk-25.0.5+8-jre`；
  DSN/SES 用 `D:\ProgramFiles\KiCad10\bin\python.exe` 的 `pcbnew`。

## 调研结论（详见 RESEARCH_ALGORITHMS.md）

- 协商拥塞 = 拉格朗日对偶上升，LP 松弛 Ω(√n) 整性间隙 → 残差是算法类固有病理。
- 拓扑固定后平面布线多项式；方向是“拓扑/层规划 + 小残差精确决策 + 现有网格实现器”。
- fanout 与网级 LNS 已实现并实测（见下）：首轮有效、平台期无效；真正还需要的是
  候选路径集 + CP-SAT 的拓扑规划器。

## 立即可用的开关

`--grid --clearance --track-width --via-diameter --via-drill --hole-to-hole
--edge-clearance --rip-pen --repair-depth --repair-budget --passes --stagnant
--time-budget --threads --gnd-rip --gnd-no-rip --no-rip --no-stitch
--permissive-via --net-local-commit --net-layers --partition --hist-decay
--reorder-nets --window-repair --gpu --no-gpu --gpu-min-area
--self-check --field-extracted --via-anywhere --nets --quiet --verbose
--best-of --net-clearance --neckdown --fanout --fanout-via --fanout-width
--fanout-length --fanout-clearance --lns --pack --pack-nets --pack-rounds
--dru-out`（完整说明见 `CLI.md`）

## 测试板

`%TEMP%\opencode\ml4\`：`bare.kicad_pcb`（带铺铜）、
`bare_nz.kicad_pcb`（去铺铜）、`zf\s17.kicad_pcb`（38 的链）、
`ours_nz_final.kicad_pcb`（去铺铜 29）、`bare.dsn`/`bare_nz.dsn`。

## 已完成：best-of-N

`--best-of N`（2..8）：同一输入板跑 N 个变体（rip_pen / via_cost / hist_decay /
reorder / partition 的组合），按 (open, violations) 取整块最好的板。单调不劣于
单次。实测：17-open 四个变体都 7/39；四层板 34/34/34/35 -> 34（与基线持平）。
变体表在 main.cpp 的 `vars[]`，可扩展。

## 已完成：per-net clearance / neckdown / fanout / LNS

- `--net-clearance "NAME=MM;NAME=MM"`（`*` = 全部网）：成对间距取两边显式值的
  较大者，未配置的一边回落到板默认。显式值可以低于板默认（栅格按条目自身的
  clearance 膨胀，精确检查仍在提交时成对判断）。`Rules::clearance_reach` 把
  冲突查询半径放大到全板最大间距，避免宽间距网被漏查。
- `--neckdown "NAME=W/C/LEN"`：距该网焊盘 LEN 以内的铜用 W/C；`path_to_copper`
  按“到焊盘距离”把每段直线切开。`--dru-out FILE.kicad_dru` 生成与之匹配的
  KiCad 自定义规则（每个网一条，宽度 + 间距）。搜索仍按单一宽度规划，neckdown
  只改变**生成**的铜（对后续 pass 有减阻效果），不会在场里开出窄走廊。
- `--fanout [--fanout-via] [--fanout-width/-length/-clearance]`：每个还没有铜的
  SMD 焊盘加一条出口 stub，四个方向按间距余量选最优；`--fanout-via` 在焊盘外
  放一颗过孔（盘中孔被拒，过孔须离自身焊盘 `via_to_own_pad`），加铜前做精确
  间距与孔距检查。默认宽度 = 板线宽，因此不需要自定义规则就是 DRC 干净的。
- `--lns N`：全局重规划（网级 ruin & recreate）。取失败连接最近的一对簇，
  3 mm 窗口内选最近的 5 个网，删掉窗口内非焊盘铜，再对这批网整体重布（种子网
  优先），只在 Score 严格变好时保留。实测 6 轮 0 接受，默认关闭。

## 本轮实测（四层去铺铜，首轮，kicad-cli）

- 平铺：123 未连接 / 191 违规
- `--fanout --fanout-width 0.1524`：120 / 189
- `--fanout --fanout-via --fanout-width 0.1524`：**110 / 196**（多出的 5 条全是
  dangling warning，error 类与平铺相同 3 clearance + 1 short + 4 mask）
- 三轮链：fanout+via 91 / 201；plain 0.1524 99 / 192
- 平台板（ours_nz_final）：fanout 无效（28→28），plain 0.1524 28→27。

## 本轮：代码审计 + 候选路径打包（2026-11-18）

审计修掉的真 bug：

1. net-0 焊盘（安装孔）在场里是“自由”格：`occ_net` 把 net 0 画成 free，`passable`
   先判 `o == 0` 再判 `fixed`。场会穿安装孔，提交时被拒并全局封格。CPU 热循环与
   CUDA kernel 同修（cubin 已重编）。
2. `via_ok_fixed` 只用 0.1 mm 环挡所有焊盘，“过孔落在自身铜上”的豁免因此让过孔
   可以离**别的网**焊盘 0.1 mm。现改为严格平面 + 新增 `Grid::pad_near`（记录
   该处最近焊盘属于哪个网）：只放行自身焊盘，孔距仍然一律阻挡。
3. GPU 缓存键 `Grid::version` 没有被直接写 `occ`（拒斥封格）和 `hist`（拆过孔
   加价）的地方推进 → GPU 用旧平面、自检不过、静默回落 CPU。已补版本号。
4. neckdown 切分的最后一格沿用了上一状态（off-by-one）。
5. `emit_bridge` 用全局间距，可能生成最终门拒绝的桥；改为按网/焊盘的成对间距。
6. 删除死字段 `RouteOptions::max_rip_cost`。
7. 场热循环每邻边做一次 `/ N` 整除并重复读 `occ`；改为单次判定（层掩码 + 占用
   + 进场价），GPU 探针的打印改到 `OPENPDA_FIELD_DEBUG` 下。

修后实测：STM32 0/31；17-open 7（4.3 → 3.4 s）；四层首轮 CPU 57 / **GPU 44**
（21 s vs 40 s）；s17 CPU 34 / **GPU 32**。GPU 链 44→32→27，kicad-cli 93/190
（CPU 链 91/201）。

## 候选路径打包 `--pack N`（默认关闭）

对每个仍有未连接的网生成 N 条备选路径（按层计划分：只外层、只内层、高/低过孔
价），生成时把别网铜当墙；再贪心选一组互不冲突的路径（每网一条、铜足迹不相交），
整批原子提交并修复被拆的网，分数门控。

实测：s17 26 个失败网只生成 7 条路径，打包 5 条、拆 18 项，34→35 回滚；裸四层
12 条、打包 6 条、拆 25 项，44→46 回滚。两块板都闭合 0 个。

原因：把别网铜当墙后，26 个连接里有 25 个**根本没有合法路径**——它们必须拆铜；
少数有合法路径的又会被精确几何拒绝（栅格按格心采样、铜是胶囊，两个空格之间的
斜线可能削到焊盘角几微米），而整批拆掉的网无法重建（它们原来就靠那条走廊）。
和上一轮 LNS 的结论互为印证：残差是本架构的局部最优。

## 上一步：全局规划器（已完成，见下节）

方案、里程碑、验收门和止损条件在 `PLAN_GLOBAL.md`。2026-11-18 已实现
M0–M5 并测量：**M4 门槛未通过（+1 条，门槛 +5）**，按计划止损。实现细节、
逐连接残差证据和结论见下节与 `PLAN_GLOBAL.md` §9。

## 本轮：全局规划器实现与门槛（2026-11-18）

按 `PLAN_GLOBAL.md` 完成 M0–M5：

- 新模块 `planner.cpp`（1 mm 粗网格容量 + 协商 history + 层序列 + 走廊掩码）、
  `select.cpp`（0-1 精确选择：冲突图分量 + 分支定界，贪心/1-opt 兜底）。
- `router.cpp` 新增 `--plan` 阶段（stitch 之后、pack 之前）与 `--plan-probe`
  逐连接分类；`field_candidate` 成为候选核心，支持走廊掩码与“碰焊盘就封格重搜”
  的精确修复循环（3 次）。
- 11 个新开关全部进 `CLI.md`，`bench/check_cli_docs.py` 67 个开关全绿。
- 依赖：本机无 HiGHS/vcpkg → 自写求解器；与暴力枚举对拍一致（`test_select`）。
- 测试：`test_planner` 21 项、`test_select` 17 项；router 新增 3 个 plan 用例
  （掩码可达性、无 pass 时 plan 闭合、密封网不被打开）。

实测（4 层 OLIMEX，`--plan` 默认关闭）：

| 板 / 后端 | 基线 | +`--plan` | 差值 |
|---|---|---|---|
| s17 GPU | 32 | 31 | +1 |
| 裸板 GPU | 44 | 44 | 0 |
| 平台板 GPU | 28 | 27 | +1 |
| 裸板 CPU | 57 | 57 | 0 |
| 17-open | 7 | 7 | 0 |
| STM32 参照 | 0 | 0 | 0 |

M4 门槛是“至少少 5 条”，实际 +1 → **未通过，按计划止损**。

残差证据（`--plan-probe`）：s17 的 26 条残差里 1 条有合法路径、0 条可用拆铜、
24–25 条**即使允许拆铜也没有路径**。`--via-anywhere` 能让 22/26 变 legal，但那些
过孔违反焊盘 keepout，不可提交；过孔缩到 0.45/0.2 无变化；间距 0.1524→0.12 能让
blocked 从 25 降到 19。结论：残差是布局/制造规则约束，不是布线算法能补的。

顺带修掉一个真 bug：`via_legal_here` 的 permissive 分支只看过孔中心一格有没有焊盘，
没看过孔圆盘是否压到旁边的焊盘，导致 `--permissive-via` 的候选过孔全部被精确检查
拒绝；现已改为“可压软铜，但必须避开焊盘/孔（或只靠近本网焊盘）”。

常设测量入口：`python bench/plan_eval.py --board <b> --out-dir <d>
--chain 2 --repeat 2 --extra "<router args>"`。

## 本轮：把两条诚实事项做完（2026-11-18 深夜）

上一轮的调度优化（GPU 四层场、prune 按网、`--batch`/`--cycles`/`--pair-order`、
`--no-rip`）保留；本轮做的是当时明确没做的四件事。

### 1. 整数精确的间距判定

- `geom::clear_enough(a, b, need)`：所有接受/拒绝门改为整数 nm 运算。点-线段用
  `cross^2 >= need^2 * l2`（`__int128`），线段-线段先做精确的 proper-crossing
  判定再取四个端点的最小值，旋转焊盘先把 cos/sin 量化到 `1/2^24` 再取整到 nm。
  不再有 `clearance >= need - 1e-4`。
- `violations` 的签名从 `double` 改成 `nm`；router 里 20 处门全部走
  `clear_enough`，`clearance()` 只留给日志/报告。
- 新增 500 组随机对拍（与 double 版在 ±2 nm 外必须一致）、0.3 mm 边界 ±1 nm、
  旋转焊盘、矩形边距的精确测试。geom 71 → **81** 项。
- 构建间漂移的根因没有完全复现（LTO/PGO 布局不再改变结果，见下），但判定本身
  现在与编译器无关。

### 2. 异形板框

- `Edge.Cuts` 支持 `gr_line` / `gr_rect` / `gr_poly` / `gr_arc` / `gr_circle`；
  圆弧和弦误差 ≤ 10 µm 离散，KiCad 5 的 `(start=圆心, end, angle)` 与
  KiCad 7+ 的 `(start, mid, end)` 都支持；端点 10 µm 内吸附后串成闭环。
- 多个闭环按 even-odd 解释（外框 + 挖空）；开口、分叉、自交会明确报错。
- `Board::outlines` 进入栅格：外部单元全部 `occ=conflict/fixed`，边界按到每段
  轮廓的精确距离标记 track/via keepout；`build()` 每次重建都会重标，不会退回矩形。
- 板框不在 (0,0) 时自动平移，`Board::origin_*` 记住偏移；写入新铜时加回，旧文本
  一个字节不改。非矩形板不再被拒绝。
- 测试：L 形板框的凹口 blocked/内部 free/rebuild 仍正确；斜面四边形、L 形、
  平移到 (100,50) 的板都通过；kicad 67 → **76** 项。

### 3. 平面感知布线（zone 作为目标，不作为连通性假设）

- `parse_zones` 现在认 KiCad 5 的 `(net 3) (net_name GND)`、KiCad 10 的
  `(net "GND")`，以及 `(filled_polygon)`；KiCad 5 没有 filled_polygon 时明确警告
  并忽略（用 `tools/refill_zones.py` 或 KiCad 打开一次即可烘焙）。
- 目标：同网 zone 单元进入 field 的 target 集合（源簇 bbox 外扩 4 mm、隔 2 格、
  上限 30k），源簇已经接触的 island 被排除（否则会出现“2 格路径连到自己的平面”
  的死循环，实测 66 条 route 0 连接）。
- **不做** zone 直接合并：焊盘/过孔落在填充里不等于 KiCad 会连上（热焊盘可能
  starved）。Hades 上直接合并把 10 条内部 open 报成 0，DRC 却是 22；改为只把
  zone 当目标、由路由器放真实铜后，DRC 9。
- 结果：Hades GND 99→**1**，signals 含 +3V3 160→**10**；DRC 收尾后
  **9 未连接 / 254 违规**（上一轮 11/272，原板 0/316）。
- 平面目标让 GND 不再需要长距离绕线：GND phase 用时 27 s，且 `--no-rip` 即可。

### 4. 真 LTO

- `build_pgo.ps1` 的编译命令加 `-flto=auto -ffat-lto-objects`，链接加
  `-flto=auto`；`objdump -h build_lto/router.o` 里能看到 `.gnu.lto_*`，这次不是
  装饰性的链接开关。
- 非 PGO 对照（同一份源码）：s17 30/12.1 s → 30/**12.0 s**，裸板 50/56.3 s →
  50/**45.6 s**（**-19%**），17-open 7/1.49 s → 7/**1.35 s**，STM32 signals
  0/1.6 s → 0/**1.3 s**；质量逐位一致。
- PGO 训练集加入 refilled Hades（覆盖 zone 目标），最终交付二进制为
  PGO + LTO，见下面的“最终交付态”。

### 5. 顺便修掉的 bug（独立审计 + 自查）

- `rewrite` 只写 `!legacy`，而 rip/prune/relayer 生成的替换件是 `legacy=true,
  uid=0`：原 span 被删、替换件不写，整条走线消失。现在写 `uid==0` 的所有非 pad。
- KiCad ≤9 的 `(net 3)` 轨道：net code 被当成名字，pad 和 track 被拆成两个网。
  现在先读顶层 `(net <code> <name>)` 表再解析。
- 栅格 `make_pristine` 不重置 `via_ok_fixed`，`build` 的串行路径直接 return
  跳过 pad/hole 平面，`max_grow` 忽略 item 的显式间距，`mark` 不更新
  `via_ok_fixed/pad_near`。四处都修了。
- 集群缓存是 `board.items` 的下标；rip 后只有当前网/受害网 refresh，其他网的
  下标全部失效。现在 rip/回滚/恢复 best 都 `refresh_all`；纯 commit 只刷新本网
  （追加不移动下标）。
- 被拒绝的路径把 `occ` 写成 `kOccConflict` 且永不恢复；现在按网保存/恢复。
- A↔B 互 rip 的禁止键方向写反，导致 anti-ping-pong 永远不触发。
- `--cycles` 的“持平”也会保留；改成 `after >= before` 才回滚。
- 提交成功后 `source_try` 不归零；已修。
- 窗口升级的 guard 写反，小 box 会跳过整板窗口；已修。
- 同网 via 之间没有 hole-to-hole 检查；commit 现在对同网/异网和新铜内部都查。
- `cut_clear` 只按板默认间距切，`relayer` 的精确扫描只用默认 reach；都改成
  按 pair 的 `needed_clearance` / `query_reach`。
- `--no-rip` 现在也约束 pack/planner/window-repair；LNS/cycles 的嵌套预算不再
  每个子调用都重新给满。
- GPU：seed 不过滤不可达格、忽略 `allowed_layers`/`permissive_via`；现在主机端
  过滤 seed，后两种 case 直接回 CPU。`hist` decay 不 bump version 也修了。
- CLI：`--phase` 只认 `signals|gnd`，`--nets/--net-order` 的未知网名硬报错，
  数值参数校验（grid 0.005–2 mm、间距/线宽/过孔 > 0、drill < diameter），
  `--net-layers In1.Cu` 在 2 层板上报错，board 写入检查短写，report 在 board
  之后写，`--best-of` 在总预算内分片。

### 6. 运行时布线范围与 45° 方向（用户追加）

- `--region SPEC`：全局 keep-in，可重复，取并集。`SPEC` 支持
  `RECT:x0,y0,x1,y1`、`POLY:x,y;x,y;...`、`CIRCLE:cx,cy,r` 和
  `EXPR:<x/y 表达式>`（`x`/`y` 单位 mm，支持 `+ - * /`、比较、`&& || !`、
  括号）。坐标按板文件坐标解释，板框自动平移时区域也跟着平移。
- `--net-region NET=SPEC|SPEC`：按网覆盖全局区域；`POLY` 内部用 `;`，
  多个形状用 `|`。与 `--nets`/`--net-order` 组合即可做到“只让某几个网在
  某块区域内布线”。
- `--direction DIRS` / `--net-direction NET=DIRS`：8 个 45° 方向，位掩码
  作用于**移动**而不是整层：允许的方向之间可以拐弯，过孔/换层不受限制。
  支持 `F.Cu:0,90;B.Cu:90,180` 的按层写法。0=E、45=SE、90=S、135=SW、
  180=W、225=NW、270=N、315=NE（y 向下，顺时针）。`0,90` 是“只能向东/南
  走”的定向约束；要做水平/垂直轴用 `0,180` / `90,270`。
- 实现：`region.cpp` 解析/求值/建 L*N 掩码；`FieldSpec::allow` 已经是
  现成的栅格 keep-in，`FieldSpec::layer_dirs` 加在 CPU 场和 traceback；
  GPU 对这两种约束自动回退 CPU。`fanout` 检查 pad/stub/中点/via；commit
  检查新铜的每个栅格；bridge 也检查。默认（无 region、全方向）与旧行为
  逐位一致，s17/裸板/17-open/STM32 复测不变。
- 测试：`test_region` 23 项（矩形/多边形/圆/表达式、方向位、掩码、错误
  输入），geo 81、raster 120、kicad 76、router 全绿。
- 例：
  `--nets I2C1_SCL,I2C1_SDA --region RECT:10,10,30,25 --direction 0,180`
  `--net-region GND=RECT:0,0,50,20 --net-direction GND=0,90,180,270`

### 测试与实板

- geom **81**、raster **120**、kicad **76**、region **23**、router 全绿、select 17、
  planner 21、pytest 111 passed / 15 skipped；CLI 文档一致性通过。
- Hades 全流程（去线 → kicad-cli refill → 用途排序 → fanout → GND → DRC → 两轮收尾）：
  signals 160→6（13.4 s），GND 99→1（16.8 s），DRC 13→**11 未连接 / 263 违规**。
  60 条 short 主要是四个安装孔的既有 GND/no-net PTH 重叠（原板 56 条）；另有
  5 条 clearance、4 条 copper-edge、11 条 via-dangling。中间构建曾达到 9/254，但
  那是在同网 hole-to-hole 检查加入之前；当前交付值为 11/263。
- 复现：`python bench/hades_route.py --board tests/hades/HadesMicro/HadesMicro.kicad_pcb
  --out-dir <dir>`（脚本用 kicad-cli 做 refill；v5 板必须有这一步）。

## 最终交付态（2026-11-18 深夜）

- 二进制：`build/openpda-route.exe`，**PGO + 真 LTO**（`-flto=auto
  -ffat-lto-objects`），保留 `-mno-avx`；构建脚本 `build/build_pgo.ps1`。
- 测试：geom 81、raster 120、kicad 76、router 全绿、select 17、planner 21、
  pytest 111 passed / 15 skipped；CLI 文档一致性通过。
- 实板：Hades Micro 去走线/via、refill、按用途排序后 **11 未连接 / 263 违规**
  （原板 0/316）；signals 160→6（13.4 s）、GND 99→1（16.8 s）。
- 速度（交付 PGO+LTO）：s17 **6.45 s**、裸板 **24.9 s**、17-open **1.04 s**、
  STM32 signals 1.29 s / GND 1.84 s；质量与未开 LTO/PGO 的构建逐位一致
  （s17 30、裸板 50、17-open 7、STM32 0/1）。
- 运行时范围/方向：`--region`/`--net-region`（RECT/POLY/CIRCLE/EXPR）和
  `--direction`/`--net-direction`（8 个 45° 方向，可按层/按网）；默认关闭时
  与旧行为逐位一致。示例见 `CLI.md` 与 `BUG_AUDIT.md`。
- 异形板框：任意闭环 `Edge.Cuts`（含圆弧/圆/挖空），板框自动平移并在写回时还原。
- 平面感知：同网 `filled_polygon` 作为搜索目标；KiCad 5 无填充时会警告，先
  `tools/refill_zones.py` 或 KiCad 打开一次。
- 已知真缺陷清单：`BUG_AUDIT.md` 的 "Confirmed defects (2026-11-19)"
  （9 项：写入版本语法、4 位小数、fanout 区域、zone 引号扫描、cluster 签名、
  prune 中点连接、via_dangling、控制字符、planner 单格走廊；另有 4 条安装孔
  short 待逐条确认）。
- 未决：
  1. Hades 剩余 11 条：+3V3、I2C1_SDA、BOOT0/1、PWM1-Pad5/6/9、TIM2_CH4、SWDIO
     等，集中在 MCU/传感器出口，属于布局拥塞而非平面模型；
  2. `via_dangling` 11 条，prune 已尽量清，但部分是本轮新增的平面落点；
  3. 60 条安装孔 short 是原板既有 PTH 重叠（原板 56 条），需改封装/规则；
  4. `--region` 是 xy-only（所有层），`EXPR` 按格心求值；`--direction 0,90`
     是定向（东/南），水平/垂直轴用 `0,180`/`90,270`。

## 2026-11-19 最终修复与 LLVM 交付

- 交付二进制换成 **Clang 23.1.5 PGO+LTO**：`build/openpda-route.exe`
  （1,417,728 B，MSVC ABI，`/O2 /arch:AVX2 /MT -flto`）。同源 GCC 构建保留为
  `openpda-route-gcc.exe`（4,157,456 B），两者在参考板上开路线一致。
- 构建：`pwsh -File build/build_llvm.ps1 -Out build/openpda-route-llvm.exe`。
  自动使用 VS BuildTools 头/库、`lld-link`、`llvm-profdata`、`-fprofile-generate`
  和 `-fprofile-use`；`/arch:AVX2` 不再需要 GCC 的 `-mno-avx` 规避。
- 速度（默认线程）：s17 12.1→7.8 s（29 open），裸板 42.6→24.7 s（50 open），
  17-open 1.41→1.06 s（7 open），STM32 signals 2.35→1.29 s（0 open），
  GND 3.19→1.84 s（1 open）。质量与 GCC 完全相同。
- Hades（去线→refill→用途排序→GND→DRC→两轮收尾）：signals 160→6（15.4 s），
  GND 99→1（18.4 s），DRC **8 未连接**（旧交付 11）；违规 305–353 随
  kicad-cli refill 变化。72–104 条 short 全是四个安装孔的 GND/no-net 焊盘重叠，
  不是新增铜；33 via_dangling + 25 track_dangling 是静态铺铜快照的质量残差。
- 确定性：同一输入板两次运行字节一致（SHA-256 相同，15.1 s×2）。完整 Hades
  两次结果不同只是因为 strip/refill 生成了不同的输入板。
- 已修：写入版本语法（v5/v6/v7-9/v10）、6 位小数、控制字符、v5 zone 层继承、
  引号感知 zone/xy/keepout 扫描、NPTH 无铜孔、gr_poly 圆弧、fanout 逐格区域、
  cluster 签名、prune 中点/X 交叉连接、via 分层接触、planner 单格走廊与层过滤、
  方向场反向、traceback 回退过孔、批循环 deadline、三套 field 阶梯一致、
  rip_forbidden 键、同网孔间距、net id 255 截断、GND 受害者计数与铺铜落点、
  CLI 多项校验、region 逐层重复计算、原子写盘、GPU seed/own-via/self-check、
  planner 固定格容量、raster 网格溢出。
- 未决：footprint 内 Edge.Cuts 仍拒绝而非展平；`first_nets` 顺序、
  `score_board` 的默认间距统计、pack/LNS 修复预算覆盖、背面 footprint 测试、
  GPU shutdown 后上传缓存失效仍是已知项。详见 `BUG_AUDIT.md` 的
  “Fixed on 2026-11-19”、“Still open” 和 “Fix backlog (decided 2026-11-19)”。


## Final pass 2026-11-19 (see BUG_AUDIT.md for the full list)

- Delivered binary: build/openpda-route.exe, Clang 23.1.5 PGO+LTO,
  `/O2 /arch:AVX2 -flto`; GCC fallback build/openpda-route-gcc.exe,
  `-O2 -mno-avx -flto`, PGO.  Previous LLVM binary kept as
  build/openpda-route-previous.exe.
- `-O3` was measured and rejected: 30.4-30.9 s on s17 against 8.25 s for
  `/O2`; bare 4-layer 163 s against 44 s at identical open count.
- All P0/P1/P2 backlog items are implemented: `first_nets` order, pairwise
  `score_board`, repair depth/budget pass-through, GPU upload-cache reset,
  footprint Edge.Cuts flattening, footprint-local zone frame, back-side
  fixture, final per-net prune, GPU via_ok_fixed/allow_rip parity.
- The permanent poison bug is fixed differently: rejected paths still block
  cells for the current pass (that wall is what steers the other nets), but
  `build()` runs at the start of every pass, so the wall never survives into a
  later pass or another net's route.
- Hades final: 7 unconnected, 238 violations in the delivered run (refill-dependent), 1 track + 11 via dangling after the post-refill prune; the remaining shorts are inherited mounting-hole pads.
- Final speed: s17 9.33 s / 29 opens; bare 48.59 s / **34**; 17-open 2.86 s / **7**; STM32 signals 1.09 s / 0; GND 1.16 s / 0.
- The prune gate has two views: the conservative copper-only partition (the
  same `touches` edges as `open_of`) and the copper+pour partition.  A removal
  must preserve every pad's reachable pads in both, and its reachable islands in
  the copper+pour view.  A whole pad-less, plane-less component is removed by
  the final component pass, which is what safely removes a genuinely isolated
  single-layer via.  The one-track-layer plane drops are kept because the gate
  proves they are load-bearing.
- Tests: geom 81, raster 120, kicad 97, router all (including three prune/plane
  fixtures), select 17, planner 21, region 23, field_gpu PASS; pytest 111 passed
  / 15 skipped.

## 2026-11-19 P0：场提前退出（已交付）

- `FieldSpec::sources` 由每个生产 `compute_field` 调用点设置（inline、precompute、
  repair、field_candidate、diagnostic）。CPU Dijkstra 在堆顶距离大于已到达的
  最近源 cell 距离时停止；调用方仍按原 item/cell 顺序扫描源簇，traceback 不变，
  所以板子字节一致。GPU 仍然算全量场，不影响正确性。
- 交付二进制重建：`build/openpda-route.exe`（LLVM PGO+LTO），旧版备份
  `build/openpda-route-pre-p0.exe`；GCC 回退 `openpda-route-gcc.exe`
  同源重建，旧版 `openpda-route-gcc-pre-p0.exe`。
- 交付 PGO 实测（同规则、同板）：s17 39→29，8.38→**5.33 s**，SHA-256 不变；
  bare 四层 273→28，28.55→**17.31 s**，SHA-256 不变；17-open 14→7，
  2.86→**0.61 s**；STM32 signals 48→0，1.09→**0.55 s**，GND 26→1，
  1.16→**1.04 s**。Hades signals 160→6（20.2→**8.9 s**），GND 99→1
  （25.6→**6.4 s**），全 bench DRC **7 未连接 / 250 违规**（refill 波动，
  基线 7/238）。
- 场松弛数：s17 220.8M→120.5M；bare 775.0M→396.2M；Hades signals
  331.6M→113.2M；Hades GND 346.4M→78.8M。
- 精确性验证：s17 / bare / 17-open / STM32 signals+GND / Hades signals+GND
  在“提前退出”和“全量场”两种模式下 SHA-256 完全一致；新增
  `test_field_early_stop_matches_full`（同一源的最优 cell/距离、`<= best`
  的所有 cell、密封源不可达）。双模式对照用 `OPENPDA_FIELD_FULL=1` 做完后已移除。
- 套件：geom / kicad / raster / field_gpu / select / planner / router / region
  全绿；pytest 全绿。注意：no-LTO 的本地构建会让 `test_field_gpu` 的窗口用例
  出现 3134 个 mismatches，标准 LTO 构建通过；这是既有的 host 代码对优化/内联
  敏感，不是 P0 引入。
- GCC 回退同源重建后：17-open 7、STM32 0/1、Hades GND 99→1 与 LLVM 一致；
  bare 31 开（它自己的 pre-P0 也是 31；LLVM 的 28 是既有的跨构建调度差异，
  不是 P0 造成）。交付以 LLVM 为准。
- poison 结论：clearance rejection 的 pass 内硬墙是**有意的质量特性**。
  A/B（同源、同规则）：bare 去铺铜 keep 91 / restore 110 / off 117 未连接
  （kicad-cli，refill 后；违规 184/184/182）；Hades signals keep 6 /
  restore 5 / off 7；s17 三者都 29；STM32 都是 0/1。恢复会给 Hades 多 1 条，
  但在 bare 上少 19 条，所以保留硬墙；region rejection 仍然恢复。
  注释和 BUG_AUDIT #10 已按此改正，代码未改。
- 2026-11-20 清理与自查：删除 `build*` 临时对象/二进制、GCC/CMake 遗留工具链、
  Ansys Q3D/SI-PDN 可视化与日志；修复 `ItemIndex::append` 同尺寸换存储时缓存可能
  陈旧的问题（现在强制 full rebuild），并清理死参数/死变量与文档中的旧构建路径。
  清理后重训 PGO 交付 `FB6C22BD...`，profile `7BDFB575...`；四相位板 SHA 不变。
- 2026-11-20 拆分：路由源码/测试/基准/文档移到 `../OpenPDA-Router/`，OpenPDA
  只保留 Python 路由与可选集成入口。拆分后交付 `DF5EC1D4...`（同一 profile
  `7BDFB575...`）；四相位板 SHA 不变。
