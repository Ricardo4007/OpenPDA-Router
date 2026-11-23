---
name: KiCad 原理图绘制规范
description: KiCad 原理图绘制与验收规范。用于画、生成、评审或验收 .kicad_sch：符号语义、栅格、连线与 junction、标签层级、电源与地、版面信号流、文字避让、完成自查。不含电路设计、选型、供应链与验证流程。
---

# KiCad 原理图绘制规范

## 0. 使用说明

### 0.1 数值政策
**正文不含任何尺寸、间距、线宽、字号、图幅以外的工程数值。** 需要数值时按 §10 现查，并遵守：

1. 查**当前**工程设置、器件 datasheet 或板厂资料，不凭记忆。
2. 记录**来源 + 读取日期**，写进项目文档，不写回本规范。
3. 多个来源冲突时取**最严格**的一条。
4. 例外：标准编号（IPC-*、USB *）与工具名属于标识符，保留原样。

### 0.2 条目分级
- **【约定】** 通用制图约定，与工艺无关，直接执行。
- **【工艺】** 依赖板厂/工具能力，必须换成当前环境的实际值。
- **【经验】** 单一或少数来源的做法，可作默认，但不是标准。

### 0.3 来源代号
`KiSkill`=AvatarSD/KiSkill，`mash`=mash/kicad-skills，`l3wi`=l3wi/claude-eda，`jvb`=jvanderberg/kicad-skills，`saba`=sabas0ba/kicad_skills，`fl4p`=fl4p/kicad-design，`dav`=davlug3/pcb-design-skill，`happy`=aklofas/kicad-happy。

---

## 1. 图页、图框与层级

- 图页尺寸从标准图幅里选；多数设计用比最小可用图幅大一档。【约定】`l3wi`
- 标题栏必须填：项目名、页名、版本、日期、作者/公司。【约定】`l3wi` `saba`
- 页名用功能名（Power / MCU / Interfaces / IO），不用 Sheet1。【约定】`l3wi`
- 页数按元件量与重复度划分：少元件单页；中等量扁平多页；元件多、或同一子电路重复多次用层次页。【经验】`l3wi`
- 单页容量按"读者还能跟得上"设上限；超出按功能块拆 hierarchical sheet。【经验】`jvb` `saba`
- 多电源轨集中在 Power 页，不在每页重复画电源电路。【约定】`l3wi`
- 子图接口要小：少量 hierarchical label；**每个实例电源不同的轨必须走 hierarchical label，不能用 power symbol**（否则多个电源被短接）。【约定】`jvb`
- 重复子图的位号按实例成段分配，子图内位号序号要低于该段步长。【约定】`jvb`
- 页面画满时放大图纸，已有内容坐标保持不变。【约定】`KiSkill`
- 放置前先探测空白：标题栏所在的角必须留空；粗占用栅格看不到 label 文本外框和 sheet 框，必须渲染确认。【经验】`KiSkill`
- 每一页只放一个功能块；跨页信号在各页使用同一网络名。【约定】`l3wi` `jvb`

## 2. 栅格与坐标

- 所有引脚、wire 端点、junction、label 必须落在**同一套原理图栅格**上（工具的默认栅格）。【约定】`saba` `KiSkill`
- 不要用半格或自定义偏移：端点对不上时，画出来像连着，实际是断的。【约定】`KiSkill` `saba`
- 并行 wire 的 escape 距离与 jog lane 要各自错开，用固定的 lane 间距。【约定】`saba`
- 给每个引脚留出"接近走廊"：wire 可以横穿这条走廊，但不能沿引脚正对方向贴着走，否则该引脚永远接不上。【约定】`saba`
- 坐标写入前统一取整，避免浮点尾差被碰撞检查误报。【约定】`KiSkill`
- 符号坐标原点 ≠ 引脚坐标，必须从库定义推算引脚位置。【约定】`KiSkill`
- 符号库与图纸的 Y 轴方向相反：符号坐标要按图纸方向做符号翻转。【约定】`hermes`（原 `pantojinho/hermes-kicad-pcb`）

## 3. 符号与库

- **必须用类别专属符号**：电阻、电容、极性电容、保险丝、电感、磁珠、二极管、齐纳、TVS、三极管、电位器、连接器、电源符号、测试点。【约定】`fl4p` `KiSkill`
- 有已验证的器件符号时，不许用通用 IC 方框代替；不许用一条线或一个方框代表极性二极管、齐纳、TVS、电解电容。【约定】`fl4p`
- 不许用 reference 前缀、value、注释、footprint 代替正确图形；**ERC 干净不能证明符号语义正确**。【约定】`fl4p`
- 没有合适符号就自建：图形、pin 名、电气类型、pin 号、极性、单元结构都要对齐 datasheet，并记录符号来源与「封装-pin」映射。【约定】`fl4p`
- 占位符只允许出现在明确标注的 draft 里，且阻塞原理图完成。【约定】`fl4p`
- 优先使用真实库符号（提取库定义、处理 `extends` 继承）。【约定】`KiSkill`
- 引脚按封装顺序排列、pin type 为 unspecified、或引脚不在栅格上时，应重画符号。重画按功能分组：输入与电源在左、输出在右、supply 在上、ground 在下、相关引脚相邻。【约定】`jvb`
- 重画时重复引脚（多个 GND/SW）叠在一点：第一个编号可见，其余隐藏且设为 passive（隐藏的 power_in 会变成以引脚命名的全局网络）。【约定】`jvb`
- 符号引脚编号必须与封装焊盘号一致，逐脚核对"有脚无盘/有盘无脚"（例如把多个 source 合并成单个 EP 焊盘的封装）。【约定】`jvb`
- 选与封装引脚一一对应的符号（同一连接器有多种引脚数版本时，别用多脚版本套少脚封装）。【约定】`hermes`
- 生成符号时，`lib_symbols` 内部定义的 Value 默认值要与符号名一致，否则可能报 `lib_symbol_mismatch`。【约定，已核查】`KiSkill`

## 4. 位号、字段与多单元

- 位号在项目所有 sheet 间**全局唯一**；重复位号会静默合并多单元符号。【约定】`KiSkill` `l3wi`
- 位号唯一且已标注；每个装配件要有 footprint、value、datasheet 字段。【约定】`saba`
- 电源符号位号用独立的 `#PWR` 段，取未使用的高号段。【约定】`KiSkill`
- 多单元器件：一个 reference、多个 `(unit N)` 实例，所有 unit 属性一致。【约定】`KiSkill`
- 多单元器件的**每个 unit 都必须画在图上**；未使用的 spare 也要放置并端接（opamp：输入接固定电平、输出接反馈或负载；逻辑门：输入接固定电平）。【约定】`KiSkill`
- DNP 件也要有正常符号，不能省略。【约定】`fl4p`
- 额定值印在图上（电压、容差等），不能只放隐藏字段；值放第一行。【约定】`saba`
- 旋转器件会翻转其字段：符号角度加到字段角度上；接近倒置时工具靠交换 justification 保持正向，需要显式设 justify。【约定】`saba`
- 旋转过的两脚无源件：Value/Reference 锚在符号体的左/右边缘，**绝不居中**，否则竖排文字框会压到 stub 上。【约定】`mash`
- 文字与图形的净距统一取一个固定 ε（按图幅和字号定），各个方向用同一公式。【约定】`mash`

## 5. 连线、junction 与标签

### 连线
- **同一功能块内的同网络连接必须画线段**，不是每个 pin 贴一个同名 label。【约定】`fl4p` `saba`
- 每个信号网络画成由 wire 组成的树（直线、L 形、Z 形），每一段沿引脚自带的 stub 方向离开引脚。【约定】`saba`
- 禁止斜线 wire：所有 wire 必须轴平行（水平/垂直）。【约定】`KiSkill` `fl4p`
- 不同网络的线段不得相碰、交叉、T 型接触、共线重叠；**两网相碰会合成一个网**，生成时发现即拒绝写文件。【约定】`KiSkill` `saba`
- 同网络的共线重叠（重复画线）、无共享端点的同网络交叉同样算错。【约定】`KiSkill`
- 同一引脚同轴离开的两条分支要合并为一条再分叉。【约定】`saba`
- 任一网络的引脚不得落在别的网络的 wire 上；每个引脚必须且只能被一个网络认领。【约定】`KiSkill`
- wire 只在端点精确重合处连通；pin 可以 pin-on-pin，也可以压在另一根 wire 的内部而导通。【约定】`KiSkill`
- wire 的任意中间位置都可能带连接（junction、垂直 wire 端点、引脚端点、label 锚点）；删除或替换 wire 前必须枚举全部 tap 并逐一重连。【约定】`mash`

### junction
- **T 型/十字连接处必须显式放 junction dot，不要依赖工具的自动判定。**【约定】`KiSkill` `saba`
- 放 junction 时要在分支点把 wire 断开，而不是让一根 wire 直接横穿另一根。【约定】`saba`
- junction 只放真正的多端分支点；避免多路交叉，拆成多个 T 形分支。【约定】`saba` `KiSkill`

### 标签
- 一段画成 wire 的网络**只保留一个 net label** 来命名；完全用 wire 画出的网络也必须有一个 label，否则网络无名。【约定】`saba`
- 本地连接画 wire，只有跨功能块的远距离连接（编程头、跨页复位线）才用 net label。【约定】`saba` `fl4p`
- net label 只用于电源/回流轨和真正的远端扇出；跨页连接用 **hierarchical label**，不许用重复的本地 label。【约定】`fl4p` `KiSkill`
- 网络名标在连接器引脚处（线束插的那个引脚），不要标在电路中间。【约定】`saba`
- 每个 label 锚点必须落在其所属网络的 segment 上。【约定】`KiSkill`
- net label 锚点不能动但可以转向：在锚点的各个方向里取第一个不压任何图形的，优先朝远离引脚方向读。【约定】`saba`
- 层级 label 只用于子 sheet；根 sheet 用 local 或 global label。【约定】`KiSkill`
- 层次页的 sheet pin 与子页 hierarchical label 必须逐字一致（大小写敏感）。【约定】`l3wi`
- 绑 MCU 引脚的方式：在引脚端点加短 stub wire + local label。【约定】`KiSkill`
- 拥挤页面注入内容时用「label 缝合岛」——驱动岛/电源岛/比较器岛各用短 local label 按名字并网。【经验】`KiSkill`

### 命名
- 网络名全大写、下划线分词；不用空格、连字符或 `D+` 之类特殊字符；低有效用 `n` 前缀或 `_N` 后缀。【约定】`l3wi`
- 电源命名带电压语义（`VCC_*`/`VBUS`/`VBAT`/`VIN`）；模拟电源单独前缀（`AVCC_*`/`AVDD`/`VREF`）；地按用途分（`GND`/`GNDA`/`PGND`/`CHASSIS_GND`）。【约定】`l3wi`
- 总线成组命名：`SPI1_*`、`I2C1_*`、`UART1_*`、`USB_DP/DM`、`CAN_H/L`、`ETH_TX*`；多实例加编号前缀。【约定】`l3wi`
- 网络名在项目内一致，同一信号跨页同名；避免 `TX`/`MOSI`/`D+` 这类无法判断归属的歧义名。【约定】`l3wi`
- 网络名用描述性大写字母。【约定】`KiSkill`
- 显式网络名要表达意图（`+VDD_IO`、`+VBUS`、`GND`、`USB_DP`）。【约定】`dav`

## 6. 电源与地

- 电源 V+ 朝上、GND 朝下、负电源在地之下。【约定】`KiSkill` `saba` `l3wi`
- **只能弯 wire，不能为了顺着 wire 去转电源/地符号。**【约定】`saba`
- 每个 GND/VCC 落点各放一个 power 符号，再用短 stub wire 接到引脚。【约定】`KiSkill`
- **裁决：电源轨的画法按"有没有拓扑内容"分。** 纯供电的轨用电源符号落点，不拉长 wire；作为电路本身一部分的轨（源→负载→去耦→反馈）画成 wire：源在左、负载在右、电容按板上顺序向下抽头，反馈线可见地绕回引脚。【约定】`KiSkill` `fl4p` `saba`
- PWR_FLAG 放在电源进入板子的位置（输入端子、稳压器输出、二极管阴极），紧挨源引脚符号，其名称保持隐藏。【约定】`saba` `l3wi`
- 由无源器件供电的独立电源轨需要 PWR_FLAG，否则 ERC 报 `power pin not driven`。【约定】`l3wi` `KiSkill`
- 电源符号头写 `(power global)`。【约定】`KiSkill`
- 两脚器件按电流方向摆：电源在上、地在下，箭头指向电流方向（LED 不能把地符号朝上）。【约定】`saba`
- 一行上多个地符号的 "GND" 要错开（下一行或 stem 两侧），否则会印成 `GNGNGND`。【经验】`saba`
- 去耦电容画在它所服务的 IC 引脚旁，按板上放置顺序：bypass 最近、bulk 更外。【约定】`saba` `fl4p`
- 每个电源脚画自己的去耦电容并画在符号旁（容值按器件 datasheet，不在本规范内）。【约定】`saba` `KiSkill`

## 7. 版面与信号流

- 信号流左→右：输入在左、输出在右；电源在上、地在下的纵向流向。【约定】`KiSkill` `l3wi` `jvb` `saba`
- 主 IC 置于功能块中央，支撑器件环绕；连接器放图页边缘。【约定】`l3wi`
- 按功能分区：电源、模拟、数字、通信接口各自成组，组间留视觉分隔。【约定】`l3wi`
- 同类器件方向一致（电阻全水平或全垂直），IC 的 Pin 1 统一朝同一角。【约定】`l3wi`
- 连接器引脚要朝向它连接的信号：镜像符号；旋转半圈会上下反转引脚顺序，通常不适合总线。【约定】`saba`
- 并联器件用梯形布局：轨沿顶部走，去耦与分压件向下挂在轨上并带地符号，信号线走在最低的地符号之下，不得穿过 shunt 器件的跨度。【约定】`jvb`
- 上拉/串阻画成整齐的直线阵列或网格。【约定】`l3wi` `Ix`（原 `IxTechCrypto/kicad-skills`）

## 8. 文字、注释与避让

- 文字一律水平；不得出现文字碰撞。【约定】`KiSkill` `saba`
- 文字不得压文字、不得压网络：位号、值、额定值、net label 各有自己的空地，**wire 也算邻居**。【约定】`saba`
- 文字避让按**符号实际画出的形状**测量，不是引脚跨度框（某些符号的图形会伸到引脚框之外）。【约定】`saba`
- 每个字段准备一组候选位置，按优先级取第一个不压东西的；全都压时优先避开网络（压邻居还能读，压网络不能读）。【约定】`saba`
- 属性文字角度是相对符号旋转的：符号转成竖向时要把 property angle 设成对应值，文字才水平显示。【约定】`KiSkill`
- 文字位置用逐位号 TEXT_POS override 调整：Value/Reference 紧贴符号体，label 收紧到 wire 端点。【约定】`KiSkill` `mash`
- 注释按主题拆开贴在对应电路旁（输入注释在输入旁、滤波计算在滤波器旁），行距按字号倍数取。【约定】`saba`
- 注释放最后，对所有已有内容让位（含标题栏）；注释、电源旗标、标题栏各占自己的空地。【约定】`saba`
- 极性标记必须可见；每个 IC 引脚都要有交代；非显然的选择加注释。【约定】`KiSkill` `saba`
- 混合电压域在原理图上标清。【约定】`happy`
- 修图优先级：rewire → 转/翻 label → 转/翻小元件 → 移 label → 移元件 → 改形状。【经验】`mash`
- 先定锚点件（MCU / 多脚连接器 / MOSFET 方向），再做拓扑问题（symbol_wire_conflicts、collisions），最后才做 cosmetic（wire 拐角数、斜线、线长）。【经验】`mash`

## 9. 原理图完成自查

- 每个装配件和 DNP 件都用类别符号或已验证的器件符号；剩余占位符要逐一列出。【约定】`fl4p`
- 极性、pin 名/号、电源脚、NC、exposed pad、多单元归属，与所选封装和 datasheet 一致。【约定】`fl4p`
- 真正未用的引脚放 `(no_connect …)`；已接线的引脚上放 NC 标记属于矛盾。【约定】`KiSkill` `l3wi`
- 位号唯一、已 annotate；每个器件有位号、Value、footprint。【约定】`l3wi` `saba`
- `collisions()` 必须为空、`find_merges` 无结果（引脚落在 wire 中段、wire 重叠、wire 穿体、体重叠）。【约定】`jvb`
- 渲染 SVG/PDF 后**逐页目检**：符号体是否重叠、Value/Reference 是否压字、label 是否压住已有文字、junction 是否都在、引脚是否朝向自己的 wire、可避免的交叉、电源与回流路径、连接器 pin 含义。【约定】`KiSkill` `fl4p` `jvb`
- ERC 干净不等于图能读；ERC 干净也不等于符号语义正确。【约定】`jvb` `fl4p`

## 10. 数值获取

| 参数 | 查哪里 | 记录 |
|---|---|---|
| 图幅、栅格、默认字号 | 工具的图纸设置 / 项目模板 | 模板版本 |
| 文字净距 ε | 按字号与图幅定，项目内统一 | 取值与理由 |
| stub 长度、lane 间距 | 项目内的绘图规范 | 取值 |
| 器件引脚/单元结构 | 器件 datasheet | 型号、页号 |
| 符号与封装 pin 映射 | datasheet + 封装焊盘号 | 型号、封装名 |
| 电气规则（ERC 严重度） | 项目规则文件 | 项目版本 |

**禁止**：抄别的项目、抄未标日期的博客、把"常见值"当规范。

## 11. 已裁决口径

| 主题 | 采用 | 说明 |
|---|---|---|
| 电源轨画法 | 按拓扑内容分 | 有去耦/分压/反馈就画 wire；纯供电用电源符号 |
| 未断开 T 接 | 不依赖工具自动行为 | 一律显式放 junction 并断开分支点 |
| 离线栅格 | 一律对齐统一栅格 | 不谈工具是否"仍能连"，按最安全做法 |

## 12. 来源

AvatarSD/KiSkill、mash/kicad-skills、l3wi/claude-eda、jvanderberg/kicad-skills、sabas0ba/kicad_skills、fl4p/kicad-design、davlug3/pcb-design-skill、aklofas/kicad-happy、pantojinho/hermes-kicad-pcb、IxTechCrypto/kicad-skills。

> 本 skill 由 29 个 GitHub KiCad skill 仓库的绘制条款合并、去重、清洗而来；只保留图级规范，不含电路设计与验证流程。
