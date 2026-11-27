# PCB 布线算法调研（图论 / 优化 / 复杂度 / 拓扑）

来源：2026-11-18 两个子代理的文献与工具调研（未改动代码）。这里是可执行的浓缩版，
每条尽量给原始链接；标注 **[未核实]** 的条目只有二手来源或未能打开原文。

## 0. 结论先行

1. 我们的协商拥塞（history + rip）**就是拉格朗日对偶上升**。路由 LP 松弛即使平面图
   也有 Ω(√n) 整性间隙（Garg–Vazirani–Yannakakis 例子；Chuzhoy–Li 在 congestion 2
   下才有 polylog 近似）。~30 个残差是这一类算法的**已知病理**，不是实现 bug。
2. 结构性突破口只有一个：**给定同伦/拓扑类后，平面布线多项式可解**
   （Leiserson–Maley 1985；Kaufmann–Mehlhorn 1992）。几何容易，拓扑才是难的变量。
3. 因此合理架构是“**粗层做拓扑与层分配 + 小残差上精确决策 + 现有 0.05 mm 引擎做实现器**”，
   而不是继续调 rip_pen / 栅格 / 过孔代价。

## 1. 复杂度：到底什么 NP-hard

- Kramer & van Leeuwen, *Wire-Routing is NP-Complete*, TR RUU-CS-82-4 (1982)：
  一般直角布线（给定层数下能否布通）NP-complete，单层已 NP-complete。
  https://ics-archive.science.uu.nl/research/techreps/repo/CS-1982/1982-04.pdf
- Hartmann, Schäffter & Schulz, *TCS* 203(1):31–49 (1998)：switchbox 两终端多项式、
  三终端 NP-complete —— 难度来自“路径 vs Steiner 树”的跳跃。
  https://web.mit.edu/schulz/www/epapers/hss-tcs-1998.pdf
- Naclerio, Masuda & Nakajima, *The Via Minimization Problem is NP-Complete*, TR-87-42 (1987) / *IEEE Trans. Computers* 38(11):1604–1608 (1989)；
  Chang & Du, *Layer Assignment Problem for Three-Layer Routing*, *IEEE Trans. Computers* 37(5):625–632 (1988)：约束过孔最小化 2 层 NP-hard，
  3 层 CVM NP-hard；无四路分叉的 2 层 CVM 是多项式（平面 max-cut）。
  https://drum.lib.umd.edu/items/28992c46-bae6-47fa-8d53-602d4b5c75ca
- Saad, Vannelli, Zhang & Terlaky, *A Global Routing Algorithm in Multilayer IC*, Lehigh ISE TR 08T-004 (2008)：带层容量的全局布线包含 unsplittable
  multicommodity flow，因此 NP-hard —— 我们的“网格+容量+每网单路径”恰是这个核。
  https://engineering.lehigh.edu/sites/engineering.lehigh.edu/files/_DEPARTMENTS/ise/pdf/tech-papers/08/08t_004.pdf
- Lengauer, *Combinatorial Algorithms for IC Layout* (1990) ch.5–6；Sherwani (1999) ch.8：
  教科书级确认，没有“被忽略的多项式公式”。 **[未核实-书籍未打开]**

## 2. 精确 / 近似方法

- Dreyfus & Wagner, *Networks* 1(3):195 (1971)：图上 Steiner 精确 DP，
  O(3^k n + 2^k n^2)，k 为终端数（≤10 时免费）。
- Mehlhorn, *IPL* 27(3):125 (1988)：度量闭包 + MST，2 近似，O(E+V log V)。
  https://people.mpi-inf.mpg.de/~mehlhorn/ftp/SteinerTrees.pdf
- Raghavan & Thompson, *Combinatorica* 7:365 (1987)；Albrecht, *IEEE TCAD* 20(5):622
  (2001)：多commodity 流 LP + 随机取整，(1+ε) 分数解，整数化 O(log n) 损失。
  https://janders.eecg.utoronto.ca/1387/readings/global_routing.pdf
- Wu, Davoodi & Linderoth, DAC'09 / DAC'10（GRIP）：Steiner 变量列生成 + 分支定界，
  ISPD'07 上线长/过孔比最好结果好 3.9%/11.3%，并行版用到 725 核、75 分钟。
  https://jlinderoth.github.io/papers/Wu-Davoodi-Linderoth-09.pdf
- Bayless, Hoos & Hu, ICCAD'16（MonoSAT escape）：BGA escape 到 1755 pin、3–4 层、
  10 min–2 h，可**证明**不可行/最少层数。
  https://www.cs.ubc.ca/labs/isd/Projects/monosat/monosat_bga_iccad2016.pdf
- Grötschel, Martin & Weismantel, *ZOR* 41:255 (1995)：割平面/分支定价解 switchbox，
  学术规模（几十网）。

## 3. 拓扑优先（最重要的理论开口）

- Leiserson & Maley, STOC'85：**固定每条线的同伦类后**，平面可布性可用割/奇偶条件
  多项式判定。https://doi.org/10.1145/22145.22153
- Kaufmann & Mehlhorn, *JCTB* 55(1) (1992)：给定拓扑后 cut condition + evenness 是
  充要条件，O(n²) 实现。https://people.mpi-inf.mpg.de/~mehlhorn/ftp/LocalRoutingTwoTerminalNets.pdf
- Gao et al., SoCG'88：连续同伦单层布线，O(ns log n)。
  https://people.mpi-inf.mpg.de/~mehlhorn/ftp/HomotopicOneLayerRouting.pdf
- Dai, Dayan & Staepelaere, DAC'91（SURF 橡皮筋）；Dayan 博士论文 (UCSC 1997)：
  Delaunay 约束下的弹性路径，增量、任意角，**无最优性/完备性保证**。
  https://tr.soe.ucsc.edu/sites/default/files/technical-reports/UCSC-CRL-93-04.pdf
- Yan & Wong, ICCAD'08:499–505（*BSG-Route: A Length-Matching Router for General Topology*）；Kong, Yan & Wong, DAC'09:326–331（*Automatic Bus Planner for Dense PCBs*）：
  先做平面拓扑分配再几何实现，可布性由拓扑构造保证，但拓扑选择本身是启发式。
  https://www.jstage.jst.go.jp/article/ipsjtsldm/5/0/5_0_14/_pdf

## 4. 结构可解性：哪些限制真能买到东西

- Okamura & Seymour, *JCTB* 31:75 (1981)：所有终端在同一面上时，割条件（+偶性）是
  整数可布的**充要**条件。
- Kumar, FOCS'22 / SICOMP'25：每个需求端点共享某个面时，割条件可路由 Ω(1) 比例，
  flow-cut gap 为常数。https://arxiv.org/pdf/2208.00795
- **负面**：Nishizeki, Vygen & Zhou (2001)：EDP 在 treewidth=2 上 NP-complete；
  Bateni et al. STOC'10：treewidth=3 上 Steiner forest NP-hard。→ 树宽/FPT 不是工程路线。
  https://arxiv.org/html/0911.5143v1
- Robertson–Seymour XIII (1995)；Kawarabayashi et al. (2012)：k 条不相交路径 FPT，
  但 f(k) 是塔级；k≈265 时无实用价值。
- Borradaile, Klein & Mathieu, *ACM TALG* 5(3) (2009)：平面 Steiner 树 PTAS，
  但只管长度、无容量约束。
- Chekuri, Khanna & Shepherd, FOCS'04；Chuzhoy & Li, *JACM* 63(5) (2016)：
  允许 2 倍拥塞才有 polylog 近似 —— 这就是“为什么 33 个残差可能其实是 LP 间隙”。

## 5. 工程分解（实践里复杂度被谁承担）

- Burstein & Pelavin, *IEEE TCAD* 2:223 (1983)；Xu & Chu, ICCAD'11（MGR）：
  层次化划分 + 2×2 switchbox，常数级加速，**无最坏界**。
- Cho, Lu, Yuan & Pan, ICCAD'07 / TODAES 14(2):32 (2009)（*BoxRouter 2.0: A Hybrid and Robust Global Router with Layer Assignment for Routability*）：box expansion + 局部 ILP + 自适应
  maze + **ILP 层分配**，并指出多数学术路由器“缺少层分配”。
  https://www.cerc.utexas.edu/utda/publications/a32-cho.pdf
- McMurchie & Ebeling, FPGA'95（PathFinder）；Roy & Markov, ICCAD'07 / TCAD 27(6)
  (2008)：协商拥塞 = 对偶上升；只保证分数最优。
- Zha & Li, FPGA'22:24–34（*Revisiting PathFinder Routing Algorithm*）；Shrivastava, Nikolić, Tanaka, Ravishankar, Gaitonde & Stojilović, FCCM'25:143–151（*Guaranteed Yet Hard to Find: Uncovering FPGA Routing Convergence Paradox*）：PathFinder 的拥塞系数
  更新 ill-defined，顺序敏感（质量差异可达 ~96%），且**存在可行解却收敛失败**的实例。
  http://www.shashwatshrivastava.com/documents/FCCM25_Guaranteed_Yet_Hard_to_Find.pdf
- Karp et al., *Algorithmica* 2:113 (1987)：规则 pin 阵列上 L/Z 单折布线在最坏情况下
  近最优；**不适用于任意器件摆放**，别过度推广。

## 6. 工具架构对照

- **FreeRouting 2.x**（C++/Qt）：门/房间/钻孔 + A* + 先推挤后拆线 + 每轮快照；
  复杂度在“每次连接的特征空间波前”，合法性交给 commit/shove。
  https://freerouting.org/freerouting/autorouter-algorithm
- **CUGR**（DAC'20）：只做 3D 全局布线，概率资源模型 + 最优 3D 图样布线 + 层分配，
  输出 route guide；68–658 s。https://github.com/cuhk-eda/cu-gr
- **Dr.CU**：稀疏网格 detailed routing，14 s–4.4 h。https://github.com/cuhk-eda/dr-cu
- **NTHU-Route 2.0**：3D 全局 + history + 拥塞区识别与重排，ISPD'08 12/16 零 overflow。
  https://www.cs.nthu.edu.tw/~tcwang/nthuroute/
- **NCTU-GR 2.0**：有界长度 maze + 并行。https://doi.org/10.1109/TCAD.2012.2235124
- **TraceMaker**：lattice A*（CUDA/Metal），`--no-tracks-on` 把电源层做成策略；
  其 README 坦承剩下的是 lattice 限制。https://github.com/DingoOz/TraceMaker
- **KiCadRoutingTools**：阶段流水线（plane→fanout→去耦→差分→全局→plane 收尾），
  自述“There is no plan, only costs”。https://github.com/drandyhaas/KiCadRoutingTools
- **TopoR/Situs**：橡皮筋拓扑 + push-and-shove 实现，工业存在性证明，无公开界。

## 7. 2020–2026 的不同全局公式

- Haas, arXiv:2610.35601 (2026)（*Whole-Route Planning of a Memory Bus Between Two BGAs: An Exact Model of Crossings and Layer Changes, Negotiated to DRC-Clean Copper*）：CP-SAT 同时决定每条 lane 的交叉位置/顺序/换层，
  LP 放几何，网格路由器吸附成 DRC-clean 铜；51 网总线、313 crossings 30 s 证最优，
  18–290 s/实例；Freerouting 在该基准 0/10。
  https://arxiv.org/pdf/2610.35601
- InstantGR (ICCAD'24 / TCAD'26)、FastGR (TCAD'23)、HeLEM-GR (ICCAD'24)：同一公式的
  GPU/并行化，2–2.5× 运行时间，不改变可布性。
- Lin et al., ASPDAC'21：带约束（差分对、等长）的统一 PCB 布线；MegaRoute (DATE'25)
  号称 98% 可布率（经验值，无保证）。

## 8. 实测负面（不要再花时间）

- 更细栅格：0.67× pitch 少布 11/2262 条（+34% CPU），0.5× 少 10 条（+117%）。
- 密集脚位 escape/fanout 预规划：TraceMaker 实测 66%→60%（`--escape-plan/flow`）。
- relax-then-legalise：没有离格合法化器时净掉连接（241–483 条）。
- 拓扑重写（任意角自由空间）：会换掉整个引擎，且我们的量化税只有 3%。

## 9. 对我们的行动建议（按收益/工作量）

1. **失败分类**（0.5–1 天）：用 `allow_rip=false` + 固定铜做洪泛，把每个 open 标成
   `WALLED` / `CUT_OVERFULL` / `CONGESTION`，再用割条件判“必要容量”。先确认 33 个
   残差里有多少是布线器能解决的。
2. **history 衰减 + 失败学习 + 每轮重排**（~1 天）：现在 hist 单调到 4000 从不衰减；
   固定焊盘拒绝的路径下一轮会被 `build()` 清掉，导致同一个死路反复尝试。
3. **局部拆解重排（window rip-up）**（4–6 天）：NTHU 靠“反转拆解顺序 + 拥塞区扩张”
   把三个基准打到 0 overflow；我们只有 `revive` 修补，没有窗口级重排。
4. **best-of-N 组合**（~2 天）：不同 rip_pen / via_cost / hist 衰减 / 顺序种子的组合，
   取分数最好的合法板；单调不劣于单次。
5. **补 fanout/escape 阶段**（2–3 周）：所有成熟工具都有，我们没有；对 pad-bound 的
   open 可能是决定性的一步。
6. 若残差被证明是全局拥塞：考虑“粗层拓扑 + CP-SAT 小残差 + 现有网格实现器”的
   架构（Haas 路线），而不是继续改现有循环。

2026-11-26 实验回填。第 1 项落为只读诊断和可核查的栅格割证据。第 6 项使用粗层
走廊图、细栅格实现器，以及全局规划中已选定的仓库内二元分支定界器。N32 同板对照、
D1 拒绝提交和模型边界见 [Stage 5 图论实验](PLAN_STAGE5.md#原路线的图论实验)。
