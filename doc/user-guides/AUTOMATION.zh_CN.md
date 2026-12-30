# 本机测试与中文指令日志

## 打开两个独立窗口

用本分支编译游戏，安装带 Tk 的 Python 3.9 或以上版本。在代码根目录执行以下命令。

~~~powershell
pythonw tools/cdda_start.pyw --game .\cataclysm-tiles.exe
~~~

如果在 Ubuntu 的 WSL 里编译了终端版，可以从 Windows 启动。

~~~powershell
pythonw tools/cdda_start.pyw --wsl-dir /你的/Linux/构建目录
~~~

启动器在游戏目录下使用单独的 automation-user 存放测试世界。端口已打开时只启动日志窗口。游戏与日志分别运行，可用标题栏拖动、缩放、最小化，也可将日志置顶。关闭日志不关闭游戏，也不会暂停控制。需要暂停外部操作时，点击“暂停指令”，本地键盘仍可用。需要重新打开日志时运行以下命令。

~~~powershell
pythonw tools/cdda_start.pyw --log-only
~~~

也可以手动启动游戏和日志。两个程序的 --port 需一致，默认值为 18888。

~~~powershell
.\cataclysm-tiles.exe --automation --port 18888 --userdir ./automation-user/
pythonw tools/cdda_start.pyw --log-only --port 18888
~~~

直接运行游戏时接口默认关闭。启用后只监听 127.0.0.1，同一台电脑上能访问这个端口的程序都可以控制游戏。仅在可信环境中用于测试，请勿转发端口。

## 用指令管理 Windows 游戏和日志

在编译好的游戏目录里执行以下命令。这里使用本机启动脚本的 18889 端口，工具默认端口是 18888。

| 操作 | 指令 |
| --- | --- |
| 启动游戏与日志 | `python tools/cdda_automation.py --port 18889 start` |
| 读取独立日志窗口显示的计划、跟踪对象和记录 | `python tools/cdda_automation.py --port 18889 read-log` |
| 查看日志窗口位置、尺寸、置顶和跟随状态 | `python tools/cdda_automation.py --port 18889 log status` |
| 移动日志窗口到 X、Y 坐标 | `python tools/cdda_automation.py --port 18889 log move 80 80` |
| 调整日志宽度和高度 | `python tools/cdda_automation.py --port 18889 log resize 520 720` |
| 置顶、取消置顶、最小化或恢复 | `python tools/cdda_automation.py --port 18889 log pin`，也可用 `unpin`、`minimize`、`restore` |
| 向上滚动三行、返回最新记录 | `python tools/cdda_automation.py --port 18889 log scroll -3`，正数向下，`log latest` 恢复跟随 |
| 只关日志，游戏继续运行 | `python tools/cdda_automation.py --port 18889 close-log` |
| 重新打开日志 | `python tools/cdda_automation.py --port 18889 open-log` |
| 快速保存 | `python tools/cdda_automation.py --port 18889 command quicksave` |
| 保存并返回主菜单，保留两个窗口 | `python tools/cdda_automation.py --port 18889 save-exit` |
| 保存并关闭两个窗口 | `python tools/cdda_automation.py --port 18889 stop` |
| 保存、关闭两个窗口、再启动 | `python tools/cdda_automation.py --port 18889 restart` |

`start` 与 `restart` 默认进入 `./automation-user/` 的主菜单。指定测试副本时，两条命令都要传入相同的 `--userdir ./目录名/ --world 世界名`。相对用户目录以游戏程序所在目录为准，也可用 `--game` 指定程序路径。

退出流程从玩家操作界面或主菜单开始。遇到报错、其他对话框、指令暂停或保存失败时会停止切换，保留窗口。游戏还在加载时请等待接口就绪。指令只通过本机游戏接口和日志窗口自己的退出信号运行，不需要桌面键盘或鼠标。日志文本通过当前 Windows 登录会话内的共享内存供本机工具读取，关闭日志后释放。

## 实时填写计划与说明

控制端在开始任务或更改目标时主动发送计划。需要解释观察结果时，可随时单独添加简短说明。这两种消息不消耗回合，也不会自动生成。窗口顶部保留当前计划，下面按时间顺序列出计划更新、说明、编号指令和回执。启动接口本身不会自动运行模型或让角色自行行动。

~~~powershell
python tools/cdda_automation.py plan "先在避难所内测试时间推进。"
python tools/cdda_automation.py state
python tools/cdda_automation.py observe
python tools/cdda_automation.py move north
python tools/cdda_automation.py note "接下来原地等待，核对时间变化。"
python tools/cdda_automation.py wait
~~~

## 十页签测试日志

日志窗口支持 Ctrl+1 至 Ctrl+9，Ctrl+0 打开第 10 页。也可用 `python tools/cdda_automation.py --port 18889 log tab 6` 切换。用 `read-log` 读取当前页，包含计划、状态、目标摘要和正文。

| 页签 | 内容 |
| --- | --- |
| 1 操作日志 | 游戏时钟、现实时间、指令、回执。行动和输入在下一个可处理输入的时点记录游戏推进量和实际耗时。进入对话框或活动时，后续等待时间单独算。 |
| 2 跟踪对象 | A、B、C 当前或最后确认的状态，以及位置、生命、死亡、工作、睡眠、逃跑、战斗、天气和火情变化。 |
| 3 后台模拟 | 按子地图区分登记、后台推进、重新加载补算、返回。恢复行的秒数是距上次调度的间隔，不再加到推进总数中。 |
| 4 后台负载 | 每次后台调度的区域数、积压、实际参与的 NPC 和怪物数、调度与峰值耗时、游戏实际呈现帧率、Windows 进程工作集。 |
| 5 异常记录 | 游戏报错、已派发行动超时、泡泡内目标持续失联、跟踪区域时间不连续。记录近期操作与目标状态，图形版尝试保存最近游戏画面。 |
| 6 测试报告 | 目标、条件、实测值、通过、失败、未判定和归档路径。 |
| 7 地区信息 | 地形与模组来源、识别方式、建筑原点、街区、区域、城镇、属性、保护原因和首访结果。发生撤离时显示城心、路线、抵达时间、折返耗时、分配和本格实取。菜单期间等待角色回到游戏。 |
| 8 生态统计 | 区域丰度、本地实体、能量收支、迁徙和代际变化。 |
| 9 性能监控 | 动作与模拟耗时、本地视野、光照、地图记忆、车辆移动和重绘、缓存局部更新、预读命中、跨界与慢样本。 |
| 10 尸群统计 | 地表样区的泡内和泡外丧尸、游荡尸群、生成预算、离场行动、成员身份和锁定后的收支核对。 |

使用 `log tab 9` 或 Ctrl+9 查看性能监控。模拟达到 16 毫秒或总耗时达到 100 毫秒会标出慢样本。测试目录的 `性能监控.csv` 记录逐次数据。地图和模拟分开计时，区域扫描量包含重复查询，远程暂缓地块在需要时补算。第 4 页仍可查看后台调度负载。

第 9 页按耗时排列整次动作的各分项，列出世界模拟、地图加载与偏移、子地图读取与解析、地图生成、地图缓存、大地图视野、实体加载、车辆移动、泡内 AI、绘制刷新及未分类时间。世界模拟下方的明细已计入该项。曲线区分动作总计、世界模拟与主导动作的其他分项，蓝点标出跨界。用同一测试存档分别运行两个版本后，按 CSV 里的编译版本、场景编号和地图偏移次数对照，单列没有推进时间的巡航调速按键。

“视野与绘制”先列出本次动作的三项耗时，再按所属环节展开。各明细已计入所属环节，计算动作总计时不要重复相加。

| 所属环节 | 汇总项 | 计时范围 |
| --- | --- | --- |
| 地图缓存 | 本地视野 | 玩家和摄像头的视线传播、逐格可见亮度判定。原有的大地图视野（`vision_ms`）仍独立计时。 |
| 地图缓存 | 光照 | 日照和其他光照计算。 |
| 地图缓存 | 其余缓存 | 扣除本地视野与光照后的缓存耗时。 |
| 绘制刷新 | 地图记忆 | 准备记忆区域、常规记忆扫描、驾驶合并重绘时仍需进行的记忆扫描。 |
| 绘制刷新 | 图块、提交、其余刷新 | 扣除地图记忆后的图块绘制、屏幕提交及其余刷新耗时。 |

“最大分项”和曲线沿用原有分类。“拆分后最大分项”将地图缓存和绘制刷新替换成上表的 11 个互斥明细，与其余动作分项一起比较。两种结果均写入逐动作 CSV。例如绘制刷新占时最多，但分散在多个步骤时，拆分后最大的单项可能是地图生成。

需要继续定位视线传播开销时，查看原始 `timing` 记录中的主视线投射（`fov_cast_ms`）和边缘处理（`fov_ledges_ms`）。两项均已包含在视线传播（`fov_ms`）中。

场景统计分列步行、驾驶和跨界情况。每组取最近 100 次动作，视野、光照和地图记忆只统计明细与计数齐全的样本。先逐动作合计，再计算平均值、P95 和峰值。次数及判定层数按同一批样本求和。全程累计覆盖本次测试中的全部完整样本。旧日志中未采集的字段在 CSV 留空。

“车辆与缓存”在页首显示本次动作的计数，在场景统计前显示全程累计。移动格次统计本次动作中所有车辆的移动。重绘请求与合并省略分别记录实际发出的请求和因合并而省去的请求，不能用两者之和推断车速或屏幕帧数。缓存更新分为局部、完整两种，检查格次按“实际检查 / 同批更新全部重建时的检查量”显示。同一格重复检查会重复计数。

缓存检查减少比例按 1 减去实际检查格次与全量格次之比计算，累计比例使用格次总和。全量格次为零时显示“无数据”。CSV 的“缓存检查减少百分比”以百分数记录，例如 75 表示减少 75%。节省的格次不直接等同于节省的时间，还需比较“地图缓存”和“绘制刷新”的毫秒数。旧日志中缺失的列留空，累计只纳入计数齐全的样本。

子地图读取次数包含未找到存档的读取尝试，缓存命中只统计实际查找与存在性检查中直接命中的子地图。绘制刷新反映主线程用时。对历史记录，未采集的分项可能没有数据。

空闲预读区显示当前地图会话的累计入队、探测、就绪、命中、丢弃和耗时，以及当前待处理数量。一次探测只检查一个 2×2 子地图文件，命中表示正常加载实际取用了已解析的内容。丢弃统计已准备好但因转向、保存或来源变化而失效的结果。预读在等待输入时发生，耗时不计入动作总耗时。比较某段路时取起止计数的差值，清图后从零重新统计。

使用 `log tab 7` 切换，`read-log` 读取中文页面。测试客户端可用 `region` 查看当前位置，或用 `region-catalog --offset 0` 分页获取地形分类，每页至多 100 个类型。清单只描述已加载类型，实际地点还要检查特殊建筑、额外事件和现场状态。参见[模组规则与尺度](../design-balance-lore/WORLD_SIMULATION_P3_REGIONAL_HISTORY.zh_CN.md)。

### P5.7 尸群统计与离场核对

第 10 页默认跟随玩家所在的地表样区，每区为 4×4 个大地图格，即 96×96 个实际游戏格。执行 `horde start` 记下当前样区与基线。玩家离开后该页仍显示同一区域，执行 `horde stop` 恢复跟随。锁定仅用于调试，不会写入存档。未加载完整样区时显示不可用，不能据此判断丧尸已经消失。

以下命令只在独立测试副本中运行。`encounter zombies` 仅在用例内可用，在同一子地图放置三只普通丧尸，南北各相隔两格，目标都在各自起点向东 8 格处。第一只追踪声源，另两只追踪原目标。先布置再锁定，避免把新增的三只误判为交接差额。布置位置可能在相邻样区，示例从回执的 `monster` 坐标读取目标区。

~~~powershell
python tools/cdda_automation.py --port 18889 case-start "尸群交接" "检查短时离场与回访后的数量和身份" "horde_balance=0" "horde_budget_balance=0" "horde_duplicates=0" "errors=0"
$scene = python tools/cdda_automation.py --port 18889 encounter zombies | ConvertFrom-Json
if ($scene.status -ne "ok") { throw "没有找到可用场地" }
python tools/cdda_automation.py --port 18889 horde start $scene.monster[0] $scene.monster[1] 0
python tools/cdda_automation.py --port 18889 log tab 10
# 离开样区，在等待和返回的各个检查点分别采样
python tools/cdda_automation.py --port 18889 horde sample
python tools/cdda_automation.py --port 18889 read-log
python tools/cdda_automation.py --port 18889 case-end
python tools/cdda_automation.py --port 18889 horde stop
~~~

`horde` 默认执行 `sample`。`horde start X Y 0` 可锁定指定地表游戏格所属的区域。`horde sample X Y 0` 只采样一次，不改变锁定目标。两者都使用绝对游戏格坐标，尸群列表的位置和目标以绝对子地图为单位。独立个体坐标以绝对游戏格为单位。追踪、搜索和已过保护期按离场记录的时长分类，分界为 5 分钟和 30 分钟。达到时长不保证已经移动或归群。

- 实体合计为泡内丧尸、泡外独立丧尸和尸群实体成员之和。生成预算单独核算。已有身份只统计具备持久标识的实体，重复数为零不能证明所有个体都未重复。
- 基线核对分别计算实体与预算的差额。实体变化需扣除锁定后的实体化、真实迁入、模拟迁入和成功复活，补回死亡和迁出。预算变化需补回消耗，扣除转入并补回转出。非零差额提示待查，原版静态生成点或模组额外生成仍可能产生差额。区域累计值从有记录时起计算，重新锁定不会清零。已知清除率按首次实点及后续已知来源估算死亡占比，迁出不会算作清除。没有可用分母时显示横线。
- **区域密度图**按上北下南、西到东显示 A～D 列、1～4 行，每格为 24×24 个游戏格。灰、蓝绿、绿、橙、红依次表示 0、1～2、3～5、6～11、12 只及以上。图中数值为最近一次实际位置，泡外尚未发生的回访重排不计入。游荡群的实体按群当前位置统计，原版预算与待放置名额不入图。锁定后显示数量有变化的格数，同格内换位不影响此数。
- `尸群统计.csv` 保存当前和锁定时的 16 个数，顺序为 A1、B1、C1、D1、A2 等。可检查 `horde_changed_cells`、`horde_indoors`（仅泡内独立实体，按游戏室内判定）、`horde_scattered`、`horde_clustered`、`horde_clusters`、`horde_crossed`、`horde_held`。后五项是区域累计事件，跨格是重排的一部分，不能加到实体总数。保留原位指重排未换位，短期移动和普通 AI 仍然生效。
- 模拟迁入一栏显示样区类型、恢复阈值、倍率、累计模拟迁入、待放置数、剩余缓冲、估计速度或暂停原因。泡外待放置量是预测值，进入样区时根据实际丧尸重新核算。重复读取不会刷怪。复活单独列在区域累计中。可检查 `horde_recovery_limit`、`horde_recovery_rate`、`horde_recovery_pending`、`horde_recovery_daily`、`horde_recovery_grace`、`horde_recovery_next`、`horde_recovered` 和 `horde_revivals`。时间单位为游戏秒，下次恢复为 -1 表示当前不计时，为 0 表示有待放置名额。
- 页签轮询不写入报告。显式执行 `horde` 指令后，按最后一次采样检查 `horde_total`、`horde_active`、`horde_stored`、`horde_members`、`horde_budget`、`horde_moves` 等数值。未锁定时差额未判定，故应在 `case-end` 后再解除锁定。不可用时不会复用旧结果。
- 归档包括 `尸群统计.csv`、`尸群明细.csv`、`丧尸个体.csv`。列表最多展示 8 群、每群 8 个成员身份。独立个体在实时页最多展示 8 只，显式采样最多记录 64 只。请用汇总列核对总量，不要用明细行数推算。

### 开始和结束测试

在测试副本的角色操作界面运行。示例假定已把 NPC 标记为 B。在两条指令之间执行离开、等待、返回等操作。每次只运行一项测试，条件用引号包围。

~~~powershell
python tools/cdda_automation.py --port 18889 case-start "离场验证" "确认离场期间后台按时调度，返回后没有漏算或重复。" "B.exited=1" "B.background>=1" "B.returned=1" "B.gap=0" "B.overlap=0" "errors=0"
python tools/cdda_automation.py --port 18889 case-end
python tools/cdda_automation.py --port 18889 log tab 6
python tools/cdda_automation.py --port 18889 read-log
~~~

条件支持数值比较 `=`、`==`、`!=`、`<`、`<=`、`>`、`>=`。布尔值 1 表示是，0 表示否。缺少数据时显示未判定。槽位应在用例内保持指向同一对象。

| 适用范围 | 字段 |
| --- | --- |
| 整个用例 | `turns` 游戏经过秒数，`attacks` 涉及标记对象的攻击次数，`shots` 射击次数，`spent` 耗弹数，`retreats` 撤退步数，`errors` 报错数，`timeouts` 超时数，`anomalies` 异常总数，`warnings` 游戏警告数，`safety_stops` 安全暂停次数，`safety_cleared` 自动解除次数 |
| 子地图，前缀如 B. | `exited returned inside background catch_up background_seconds catch_up_seconds resume gap overlap` |
| 对象，前缀如 A. | `hp dead work distance asleep fleeing combat`。NPC 可用 `active_npc`，持枪时可查 `ammo`。死亡时记录 `died` 游戏秒，`bodies` 统计本用例实际放置的对应遗体。曾经发生的状态用 `moved hurt slept fled fought escaped` |
| 火灾和环境，前缀如 C. | `burning intensity burning_peak spread furniture_lost terrain_changed perishable rotten max_rot` |

后台调度按游戏内每 30 秒检查一次。每个子地图独立核对覆盖区间。多个区域的累计秒数会大于角色经历的时间。只有看到了重新载入事件，才能对该标记的遗漏和重复作结论。小于调度门槛且未补算的尾差也列入未覆盖时间。区域处理次数不能证明其中某个 NPC 实际移动过，需另看对象变化。天气为玩家所在区域的实测值。火灾范围按标记所在的 12×12 子地图计算，家具消失与地形改变均与标记时比较。地面易腐品含容器内物品，观察过程不会强制加载地图或推进腐烂。

跨区交战时，跟踪对象页注明实际发生时间、后台或补算、轮次和处理时间。若攻击者与受击者分别标记为 B、C，同一次攻击按动作编号只展示和计数一次，原始 CSV 保留双方记录。双方各攻击一次时 attacks 等于 2。后台模拟 CSV 另记待处理秒数和关闭期间秒数。

### 跨区传送与落点核对

仅用于独立测试副本。先启动用例，回到正常角色操作界面，再用绝对大地图格坐标传送。每个大地图格为 24×24 个行走格。可在地区信息页读取坐标，负数按原值传入。

```powershell
python tools/cdda_automation.py --port 18889 teleport 205 475 0
```

游戏先载入目标地图和生物。若首选位置有生物、车辆、危险场、陷阱、深水、尖锐地形、悬空或不可通行，就按距离在同一目标地块、同层 6 格内重试。日志列出首选和实际位置。客户端必须检查回执，不能将指令已发送当成抵达。默认连接超时为 180 秒，超时后先通过 `events`、`observe` 和 `region` 核实现场。

- `status=ok` 时，`target` 和 `omt` 是相同的目标大地图格，`inside` 为真。`before`、`preferred` 和 `actual` 使用绝对行走格坐标，`origin` 是载入区域左上角的子地图坐标。`alternate` 表示更换落点。
- `blocked` 表示没有合适的落点，角色和地图原点已回到出发处。加载中发生的世界更新保留。`location_mismatch` 表示位置核对失败。两种情况都会自动结束当前用例并停止接收下一条测试传送，直到开始新用例。
- 报告可检查 `teleports`、`redirects`、`teleport_blocked` 和 `mismatches`。意外退回会导致检查失败。测试无落点时可明确指定 `teleport_blocked=1`，并另查 `restored` 及原始坐标。原有 `blocked` 仍表示火场避险受阻。

### P4 关联事件测试

**只在可丢弃的存档副本操作。** 先在地面空地用 `case-start` 开始测试，再从正常游戏界面发出下表中的指令。CLI 自动带上当前会话。场景会真实创建角色、物品或建筑并修改存档，结束用例不会撤销。若返回 `unavailable`，先检查附近是否有足够的空地和视野。

| 命令 | 场景和返回的绝对坐标 |
|---|---|
| `python tools/cdda_automation.py --port 18889 encounter gunfire` | `npc` 为持两发子弹的守卫，`near` 为距守卫一格的残血丧尸，`far` 为九格外的普通丧尸 |
| `python tools/cdda_automation.py --port 18889 encounter fire` | `npc` 为居民，`near` 为邻近火源，`far` 为东侧小屋内部。小屋在 3×3 空地上放置墙、普通木门与地板 |

用 `watch` 标记可见的角色和火源。新墙挡住视线时先移动到能看到居民的方向。离开泡泡，分别在 29 秒、开枪后和次日回来核对。可同时观察“跟踪对象”和“后台模拟”，后者的事件按实际发生秒显示，另列处理时间。命令窗口关闭时游戏规则相同。

`关联事件.csv` 保存参与者或声源编号、发生时间、位置与目标。用例可以检查 `listeners`（循声出发次数）、`investigating`（循声步数）、`contacts`（发现敌人）、`stopped`（停止循声）、`hordes`（尸潮转向）、`escape`（开始避险）、`blocked`（避险受阻）、`evacuating`（移动步数）、`doors`（开门）、`sheltered`（入室避险）。这些是整个用例的事件数，不按标记重复计数。射击与耗弹仍按已标记的战斗统计。

P4 第二批在同一测试入口增加三个场景。先用 `case-start` 开启用例，使用空地上的测试副本。场景会真实修改存档。

| 模式 | 布置与核验 |
|---|---|
| `encounter duel` | 商队守卫与劫掠者各持两发弹药，相隔三格，返回 `npc` 和 `far`。检查 29 秒和 30 秒的余弹、生命及射击记录 |
| `encounter monsters` | 放置丧尸和三尖树，返回 `monster` 和 `far`。追踪跨子地图接近和抵达以后的第一次攻击 |
| `encounter resupply` | 受伤居民、小屋内三枚可取苹果、一枚收藏苹果、一瓶净水和远处 12 份净水的饮水机。返回 `npc`、`far` 和 `source` 等坐标。用开启 NPC 进食的测试世界检查 `collected`、`water_carried`、`supply_trips`、`resettling`、`supply_arrivals`、`supply_blocked` 和 `water_used`。关联事件表保留每次饮用份数和余量 |
| `encounter survival` | 同样的小屋，居民躯干受伤 10 点，背包里有两份净水。标记居民后可读 `hunger`、`thirst`、`sleepiness`、`kcal` 和 `needs_food`。分别核对无需进食和开启饥渴的独立世界 |
| `encounter home` | 为居民提供背包。小屋里放一枚模拟原始库存的苹果和一枚收藏苹果。返回 `npc` 和 `far`。核对离场半小时、迁途中、搜寻完毕及次日的身份、坐标、原地库存和背包 |

后台模拟页和 `关联事件.csv` 分别统计 `npc_conflicts`、`monster_conflicts`（各攻击方的接敌记录，非战斗场数）、`departures`、`migrating`、`home_doors`、`arrivals`、`migration_blocked`、`collected` 和 `empty_search`。食品转移记录还包含物品类型、交接编号和接收者。

### 地区历史测试

P3.2 支持 `evac_waves`、`evac_buildings` 和 `evac_removed`，分别统计本用例已落地的撤离波次、每波实际搜索的建筑数合计、撤离带走的堆数。同一城心和日期计一波，同一波内按建筑原点去重。撤离带走量包含在 `history_removed` 内。第七页的“计划”只表示已预留机会，实际物资以地块回执为准。

P3.5 在 `region` 中增加外围通行结果 `access`、磨损序号 `wear` 和最近来访日 `last_visit`。地块内序号按每行 24 格展开。报告可检查 `perimeter_sites` 和 `perimeter_wear`，明细见地点历史 CSV。运行 `python tools/cdda_region_audit.py --port 18889 地形核查.csv` 可导出当前世界的地形注册表和建筑首访分类。候选仍需通过现场保护检查。只读一栏仅针对建筑首访，不代表没有荒野或异常规则。

P3.4 的 `region` 回执提供 `hazards` 和有处理记录时的 `hazard_edge`。报告的 `异常影响.csv` 记录地点、来源、有效分钟、结果和实际改变格数。`hazard_events` 统计本用例内的异常记录条数，`fungal_tiles` 只统计地表新增格数。

仅在测试副本运行 `case-start` 后使用 `python tools/cdda_automation.py --port 18889 hazard portal` 或 `hazard fungal`。指令在当前普通林地、密林或原野选择无人空草格，真实放置传送门陷阱或真菌地表。返回同一地点可用 `hazard clear` 清除本进程当前会话放置的源头，不能用它删除自然生成的源头。试验地表需要在访问前开启世界选项 **Allow fungal edge changes**。从确认开始计时，离开后分别在满 30 天前后返回相邻大地图格查看第七页。早于试验的旧存档不会凭空追加早年异常。

P3.3 可用 `region` 查看当前地块的 `wild` 记录，或读指令日志第七页。报告新增 `荒野变化.csv`。检查项 `wild_tracks`、`wild_burned`、`wild_original`、`wild_recovered`、`wild_cancelled`、`wild_animal` 分别累计本次用例的踩踏、新烧损、原版烧迹、恢复、取消和动物生成点避让。地区页则保留该地块跨用例的历史。

仅在测试存档中使用 `wildfire`。先用 `case-start` 开始用例，在地表原野的正常操作界面运行 `python tools/cdda_automation.py --port 18889 wildfire inspect`。它返回本大地图格内距玩家至少 5 格的空草灌坐标。将返回的三个绝对坐标依次代入 `wildfire ignite X Y Z`。核对 `burning` 后可用 `wildfire extinguish X Y Z` 扑灭这一格。命令会真实改变测试存档，不会清除其他火源。刚灭火的格子若仍有残留场，等一回合再检查。CLI 自动附带当前会话，离开用例或位置无效时拒绝修改。

P3 的地点历史显示在“后台模拟”页。开始测试后靠近未访问地点，查看“地点历史.csv”中的生成时间、结算时间、建筑原点、逐次来访和迁出清单。多格建筑按地块统计，来访次数不能作为独立人数。可断言 `history_sites`、`history_skipped`、`history_days`（最大有效天数）、`history_visits`、`history_eligible`、`history_removed`、`history_broken`、`history_opened`、`history_moved`。不带标记前缀的 `gap`、`overlap` 统计整个用例中记录的区域时间，至少需要一次重新载入。重访同一片完整覆盖的区域，应检查 `history_sites=0` 并比对首次保存的历史记录。

P2 的射击记录含起止坐标、耗弹和射后余弹。未命中仍计一次射击。跟踪页单独显示撤退、追击、脱离接触及遗体放置。遗体内物品数包括嵌套物品。物品去向和重复加载仍应用存档交叉核对。未观察到遗体或脱离时，不推断死亡或逃脱。

检查 NPC 再次离场时，在每次返回后验证 `B.active_npc=1`。仅凭坐标在加载范围内或能查到大地图记录，无法确认 NPC 已重新加入活动列表。下一次离场再检查 `B.resume=1`、`B.gap=0` 和 `B.overlap=0`，确认新一轮的时间结算完整。

### 归档和恢复

游戏在用户目录写入 `automation-会话号.jsonl`。独立日志窗口增量生成 `测试记录/日期时间_测试名称_标识/`，其中有测试报告、指令日志、对象变化、后台模拟、性能记录、错误记录和游戏截图。正常结束后保留本次报告，开始新测试会开新目录。请保留原始记录和同目录下的异常截图。日志窗口关闭时游戏仍记录事件。重开窗口会重建导出文件。也可以在游戏结束后用 `python tools/cdda_report.py 原始记录路径` 回放。不要同时用两个程序写同一份报告。

游戏只有恢复到可处理输入的时点，才能确认已派发行动是否超过请求时限。进程崩溃、永久死锁、连接尚未建立时无法保证取得最后的画面或回执。截图来自游戏渲染缓冲区，不读取桌面。

### 游戏消息与安全暂停

操作日志同时显示游戏消息栏新增的文字，原文和重复次数保存在 `游戏消息.txt`。程序可从 `events` 读取 `message`、`safety` 事件。角色输入阶段另有 `safe_mode`（on、stop、off）、`threats`、`safety_ignored`、`last_message` 和 `last_warning`。最后一条警告保留供复核，是否仍暂停以实时状态为准。

测试进行中或刚执行远程操作时，如果游戏处于发现敌人后的安全暂停，控制器自动执行一次游戏原生的“忽略当前敌人”。它在下一次角色输入时确认是否恢复，仍然会响应新威胁。不会关闭安全模式、设置白名单或忽略激光锁定。暂停外部指令时不执行自动操作。遇到 `safety_stop`、`same_turn` 或其他不推进时间的结果，应停止连续等待并检查游戏日志。

## 控制接口

### 标记测试对象

本机带标记的 Windows 演示版启动脚本使用 18889 端口。手动启动的其他版本按实际端口填写。先用 observe 确认眼前的生物及绝对坐标，再指定标记 A、B 或 C。以下坐标是演示存档中的示例。

~~~powershell
python tools/cdda_automation.py --port 18889 observe
python tools/cdda_automation.py --port 18889 watch A npc "妮可·刘易斯" 4547 11338 0
python tools/cdda_automation.py --port 18889 watch B player "玩家"
python tools/cdda_automation.py --port 18889 watch C fire "避难所火情" 4548 11337 0
python tools/cdda_automation.py --port 18889 unwatch C
~~~

watch 接受 slot、type、label，除 player 外还要提供三项整数数组 position。monster 和 npc 只能从同层当前可见的生物中选取。已经标记的对象可以在泡泡外继续查询。给同一字母指定另一个有效对象会替换旧标记。unwatch 只要 slot。标记和取消不消耗回合。图形版在当前楼层可见的位置绘制字母。结束本局会清空标记，重开日志可以继续查看同一局的标记。

events 每次都返回 targets 快照，即使没有新日志。current 为假表示菜单中或找不到对象，此时保留上次记录。NPC 和玩家显示躯干生命，怪物显示生命。火情统计标记所在的整个 12×12 子地图，计数为明火格数和最高强度，标记本身不会点火。距离按水平两轴差值的较大值计算。后台和补算次数从设置标记起累计，统计对象所在区域调用模拟的次数，不能据此推断对象每次都移动或受伤。确认时间取游戏时钟，游戏等待操作时不会自行增加。

### 处理游戏报错

开启本机控制后，游戏的黑底调试报错会同步到独立日志。日志显示编号、源文件、行号、函数和原始报错。很长的内容只显示前约 1200 字节，完整内容可查游戏的 `debug.log`。没有指令时，游戏仍等待本地按键。

- **仅本次继续** 相当于按空格。下一次遇到同一处报错仍会停下。
- **忽略同一处** 相当于按 I。本次进程中同一源文件、同一行触发的普通报错都会被忽略，即使具体坐标或文字不同。日志仍会记录它们。游戏强制显示的重复报错提示仍可能出现。

命令行也能处理。例如日志显示「游戏报错 #42」，可在下面两条指令里选一条。示例使用本机 Windows 启动脚本指定的 18889 端口，直接启动时请按实际端口填写。

~~~powershell
python tools/cdda_automation.py --port 18889 debug continue 42
python tools/cdda_automation.py --port 18889 debug ignore 42
~~~

程序调用时先读 `events`，确认 `context` 为 `DEBUG_MSG`，将返回的 `session` 和 `debug_id` 原样带入 `action=debug` 的请求，`mode` 选 `continue` 或 `ignore`。指令暂停、编号过期或会话不符时不会执行。日志中的“已发送”表示指令已接收，随后按报错编号记录实际处理结果。手动在游戏窗口按空格或 I 也会留下记录。

该功能只处理游戏自身的可继续调试提示。程序崩溃、死锁和系统弹窗无法通过这两条指令恢复。

### 在游戏内查询和操作当前界面

先执行 `actions`。返回的 `context` 是当前界面名，`playing` 表示是否正在等待玩家行动。每个 `bindings` 条目包含动作名、游戏当前语言下的名称、绑定按键和 `direct`。`gamepad` 列出手柄绑定，即使没有连接手柄也可查询。`direct` 为真时可以直发动作名，即使没有绑定快捷键也能用。其余条目是通用输入、坐标或鼠标事件，需通过按键或带坐标的鼠标指令触发。角色装备、体力和地形仍会影响实际结果。

| 指令 | 用法 |
| --- | --- |
| `actions` | 查询此刻注册的动作、按键、输入框状态和窗口尺寸。通用列表另有标题、当前行和最多 80 个条目，可用 `actions --offset 80` 翻页。 |
| `command 动作名` | 执行当前角色界面的动作，如 `toggle_run`、`wear`、`control_vehicle`、`construct`、`debug`。 |
| `menu 界面名 动作名` | 执行当前非角色界面的具名动作，如 `UILIST.DOWN`、`TEXT.QUIT`。用实际返回的名称。 |
| `choose 界面名 行号 "条目原文"` | 在通用列表里选择并确认。行号从 0 开始，按过滤后的列表计算。文字不符或条目禁用时拒绝操作。 |
| `key 界面名 键名` | 送出游戏内按键。支持单个字符、ESC、RETURN、TAB、BACKSPACE、方向键、HOME、END、PAGE_UP、PAGE_DOWN、功能键和游戏支持的组合键。 |
| `text 界面名 "文字"` | 在当前输入框中插入单行 UTF-8 文字，最多 3000 字节。中文可用。输入内容不写入指令日志。 |
| `gamepad 界面名 JOY_0` | 发送游戏定义的手柄输入，是否执行取决于当前绑定。 |
| `mouse 界面名 事件 X Y` | 图形版可发送窗口内坐标事件，原点为游戏内容左上角。支持 MOUSE_MOVE、MOUSE_LEFT_PRESSED、MOUSE_LEFT、MOUSE_RIGHT_PRESSED、MOUSE_RIGHT、SCROLL_UP、SCROLL_DOWN、鼠标前进和后退键。按下和释放为独立事件。 |
| `screen` | 由图形版读取游戏自身的渲染内容。PNG 存在用户目录，回执中给出路径。每个进程复用自己的文件，保留多张时请及时复制。 |

示例命令在游戏目录执行。每条指令执行后先核对界面，只有仍在相应界面时才发送下一条。

~~~powershell
python tools/cdda_automation.py --port 18889 actions
python tools/cdda_automation.py --port 18889 command action_menu
python tools/cdda_automation.py --port 18889 actions
python tools/cdda_automation.py --port 18889 screen
python tools/cdda_automation.py --port 18889 menu UILIST UILIST.FILTER
python tools/cdda_automation.py --port 18889 text STRING_INPUT "物品"
python tools/cdda_automation.py --port 18889 menu STRING_INPUT TEXT.CONFIRM
python tools/cdda_automation.py --port 18889 actions
python tools/cdda_automation.py --port 18889 choose UILIST 0 "物品栏…"
~~~

`command debug` 在未绑定快捷键时也能打开完整调试菜单。多人共享限制和成就规则仍然生效，执行作弊操作可能停用成就。处理报错使用另一条指令 `debug continue` 或 `debug ignore`，并带上当前报错编号。

直接调用 JSON 接口时，可将上一步收到的 `session` 和 `context` 随操作一起发送。列表选择使用 `index` 和 `text`，键盘和鼠标使用 `name`，鼠标另带整数 `x` 和 `y`。操作仅进入游戏内部的输入处理，不会给桌面上的其他程序发送按键。暂停期间仍可查询界面和截图，调试提示只接受专用的报错处理指令。若游戏正在加载或暂时没有等待输入，先等接口恢复再核对结果。

### 请求与回执

每个 TCP 连接发送一行 UTF-8 JSON，首字符为左花括号，总长含换行不超过 4096 字节。等待一行 JSON 回执后关闭连接。控制端可直接导入 tools/cdda_automation.py 中的 request 函数。日志界面只展示中文。游戏在等待输入时处理请求，载入地图、长活动或部分对话期间可能暂时没有响应。超时后先查看 events 和 state，避免重复操作。

| 操作 | 用法与反馈 |
| --- | --- |
| plan / note | text 为单行短文，最多 900 字节。 |
| state / observe | 读取当前输入界面。在角色操作阶段返回绝对坐标、回合、躯干生命、体力、饥渴值。observe 还返回 60 格内可见生物。 |
| move | direction 可用 north、south、east、west 及 northeast 等斜向组合。每次限一步。moved 表示位置发生了变化，unchanged 表示未变。撞门或近战也可能使位置不变。 |
| wait | 用游戏原有的原地暂停动作。waited 表示游戏时间已推进，same_turn 表示回合未变。 |
| command | name 取自当前角色界面的动作清单。dispatched 表示已交给游戏，needs_input 表示进入另一个等待输入的界面。 |
| menu / choose / key / text / mouse / gamepad | context 必须与当前界面名相符。sent 只表示已发送，请用 actions、state 或 screen 核对结果。 |
| pause / resume | 暂停或恢复控制端对角色和菜单的操作。 |
| events | 使用上次返回的 session 和 cursor 作为 session 和 since，增量读取记录。首次读取可省略。游戏进程保留最近 512 个事件，窗口最多展示 256 行记录。 |

例如，发送一行 `{"action":"move","direction":"north","steps":1}`，游戏走一次普通行动流程，在下一次等待输入时回报结果。遇到 needs_input，先读界面状态，再根据实际情况处理弹窗。主菜单向下选择可用以下命令。

~~~powershell
python tools/cdda_automation.py menu MAIN_MENU DOWN
~~~

在专用测试游戏的主菜单或静止的角色操作界面，可用 `python tools/test_cdda_automation.py 18889` 检查错误输入、暂停、实时计划和增量日志。在角色界面还能验证筛选、列表选择保护和标记。测试会写入计划并短暂暂停指令。
