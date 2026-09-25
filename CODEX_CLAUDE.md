# Codex ↔ Claude 协作审查记录

## 2026-09-25 实施复核：按评估修复（Claude，版本 0.6）

- 触发：用户要求“完善代码”。本轮由 Claude 按下方“全面评估”的问题清单直接实施，**请 Codex 复审**。工作区仍未提交：0.3/0.5/0.6 的改动都在 `HEAD 94a81b9` 之上（`git status`）。
- 验证：Release 与 Debug 下 `ctest` 3/3 通过：`bem_tests` 263 条断言、`bem_capture_tests` 27 条、新增 `bem_strategy_tests` 94 条；无编译警告（/W4）。回测吞吐约每事件 14µs（三个模型加信号研究，两段录制共 3953 个事件用时 0.055 秒）；纸面撮合只遍历在途订单，耗时不随订单历史增长。POSIX 网络分支用 MSVC 加声明桩重做语法检查，通过。只读采集 `NVDAUSDT` 90 秒并回放、回测；没有 API Key，没有下单。
- 策略规格、评估口径、当前证据与待确认决策见 [docs/STRATEGY.md](docs/STRATEGY.md)。

### A. 逐项状态

| 编号 | 状态 | 实施内容（位置） | 验证 |
| --- | --- | --- | --- |
| S1 | 完成 v0 | `docs/STRATEGY.md`；`Strategy` / `OrderIntent` / `StrategyContext` 接口与基线 `TouchQuoter`（`include/bem/strategy.hpp`、`src/strategy.cpp`） | `test_quoter`：排队、改价滞回、TTL、健康撤单、信号门进入与退出、防自成交、配置校验 |
| S2 | 完成 | `bem_backtest`（`src/backtest.cpp`、`apps/backtest.cpp`）：三模型 × 成交类型 × 美股时段（`src/market_hours.cpp`，含夏令时）的 100ms/500ms/1s/5s markout、费用、收益、撤单原因、被拒意图；信号研究（IC、正负组中间价变化）；逐单与逐笔 CSV（字段按 S2）；多份录制 | 合成录制上逐项手算核对 markout、收益、费用与时段；两次运行 CSV 逐字节一致 |
| S3 | 完成 | `TopOfBook`：bookTicker 与 L2 取更新 ID 较新者；L1 特征、post-only 判定、`best_price` 都使用它 | `test_top_of_book` |
| S4 | 完成 | `align_event_time` 把 E/T 映射到本地时钟，aggTrade 扣除 E − T；纸面按订单估计到达时间（提交 + ACK/2）判断先后；无时钟样本时退化为“收包时间 − (E − T)”。成交特征窗口保留收包时间语义（窗口内收到的成交），已在 `features.hpp` 注明 | `test_event_time` |
| S5 | 完成 | 删除 `STALE_BOOK`，改为 `/public` 存活（消息或心跳回复，3 秒）+ L2 落后 bookTicker（`DEPTH_LAGGING`，1 秒）；心跳改为 1 秒一次、2 秒超时，回复写入 `Heartbeat` 记录（BEM3 类型 10），回放同样使用 | 两段夜盘录制的回测中健康撤单为 0（修复前多数订单被 `STALE_BOOK` 撤掉）；`test_depth_lag`；`test_core`“安静但存活不算陈旧” |
| S6 | 完成 | 新增 `stress` 模型（保守队列 + 计入报价交叉），作为准入基线；成交记录 `FillType`（queue/through/cross）与交易所时间 | `test_fill_models` |
| S7 | 完成 | `RecordingPlayer`：序号、代际、失效区间、时钟、心跳、时间对齐只实现一处，回放、纸面、回测共用 | 既有回放与故障注入测试全部通过 |
| S8 | 部分 | 报价生命周期在策略里：落后或离开最优价的滞回改价、TTL、健康撤单、门的进入/退出阈值；每个决策带原因，输出到 CSV | **未完成**：实时纸面程序把决策意图写回 BEM3（设计 §12 决策副本） |
| C1 | 未做 | 采集主循环显式状态机 | — |
| C2 | 完成 | 退出码 0/3/2 统一到采集、回放、纸面、回测 | `bem_capture_tests`；README |
| C3 | 完成 | BBO 不一致按更新 ID 去重 | `test_bbo_check` |
| C4 | 未做 | 消息年龄区间估计 | — |
| C5 | 完成 | `RunInfo` 写入完整采集配置与 `EngineConfig`，附 FNV-1a 64 位哈希；回放/纸面/回测默认使用录制配置，命令行可覆盖，输出注明来源 | 真实录制回放输出 `source=recording hash=fnv1a64:8c4cfc7563c6fb6b` |
| C6 | 未做 | 故障注入测试的虚拟时钟 | — |
| C7 | 不改 | 维持评估结论：不是瓶颈 | — |

### B. 本轮数据说明了什么

两段夜盘录制（约 210 秒）的回测与信号研究（详表见 `docs/STRATEGY.md` §6）：

1. 不加门时，stress 模型 31 笔成交全是报价交叉，1 秒 markout −0.22 tick：在最优价排队，成交平均是逆向的。conservative 模型 210 秒只有 1 笔穿价成交。
2. microprice 偏移、L1 OFI（1 秒窗口）、成交方向量（1 秒窗口）在两段录制中各自都是正 IC（1 秒 horizon 为 0.17–0.52）；加门后 stress 模型 markout 转正，但只有 8–18 笔成交，门撤单每分钟 20–80 次。退出滞回（`--gate-exit`）减少撤单、增加成交，markout 随之下降。
3. 1 tick ≈ 0.445 bps，信号能预测的幅度只有零点几个 tick；单边 maker 费率只要高于约 0.2 bps，优势就全部被费用吃掉。**费率是这个策略能否成立的首要条件，需要用户确认。**
4. 样本极小、只有一个时段，结论只是方向性的，不能用来选参数。

### C. 未解决与下一步

1. **用户决策**（`docs/STRATEGY.md` §8）：主 horizon、账户在 `TRADIFI_PERPETUAL` 上的费率、库存与名义本金上限、是否只做 maker、交易哪些时段。
2. **数据**：至少 7 天、覆盖各时段的采集，再按 `docs/STRATEGY.md` §7 的门槛做 walk-forward 验证。
3. **Codex**：复审并提交 0.5 + 0.6 改动；C1 状态机、C6 虚拟时钟、S8 决策写回 BEM3、C4 年龄区间。
4. **Linux**：仍只做过语法检查；实际编译需要用户同意启动 Docker Desktop，或提供 Linux 主机。
5. 私有流、OMS、WAL（设计 §9–§10）尚未开始。

## 2026-09-25 全面评估：策略结构与核心逻辑（Claude）

- 更新时间：2026-09-25 10:50 JST
- 审查范围：当前工作区 = `HEAD 94a81b9` + 尚未提交的 0.5 改动（`src/capture_session.cpp`、`src/clock.cpp`、`src/replay.cpp`、`tests/test_capture.cpp` 等，见 `git status`）；设计文档 `binance_equity_microstructure_hft_v0_2.docx`；README 中 2026-09-24/25 的历次实测记录；本轮新生成的运行日志。
- 本轮动作：只新增本文件，没有修改代码。只读采集 `NVDAUSDT` 公共行情 120 秒（夜盘时段）；没有 API Key、没有下单、没有账户连接。
- 运行日志（本机临时目录，非仓库文件）：`C:\Users\NIETIA~1\AppData\Local\Temp\claude\F--binance-stock-hft\c432db5a-daf4-42f2-b837-52c4a8713e5b\scratchpad\eval_logs\`
  - `01_ctest.log`、`02_capture_120s.log`、`03_replay.log`、`04_paper.log`、`05_analysis.log`、录制 `eval_120s.bem`
  - 定量分析程序 `..\scratchpad\probe\analyze.cpp`：直接链接 `bem_core`，用项目自己的引擎与纸面撮合重放录制；未进入仓库，建议按 S2 转成正式工具。

### 0. 结论先行

1. **结构是否清晰合理：数据与执行基础设施是清晰的，策略层不存在。** 采集 → 录制 → 回放 → 纸面诊断的分层明确，单写者、接入序号、BEM3 校验、确定性回放和故障注入测试都已到位。但设计文档 §3 的链条“L2 → 特征 → 信号 → 报价 → 风控 → Order Intent”在代码里止步于“特征”：没有信号、没有期望收益（EV）、没有报价管理、没有策略级风控。仓库中搜索 signal / strategy / quote / markout / inventory / hysteresis 相关标识，结果为零。
2. **核心逻辑是否明确、流程是否连贯：数据流程明确且连贯，策略核心逻辑不明确。** 当前唯一的“交易行为”是 `apps/paper.cpp:130-136`：第一次 READY 时在最优价挂一笔单，行情离开 READY 就撤单。这是诊断规则，不是策略。它还受三处数据时序问题影响（S3–S5）：用 100ms 批量 L2 代替更及时的 bookTicker；按收包时间排序晚到 150ms 的成交；把“盘口没变化”判成“数据过期”。
3. **本轮证据对“直接在最优价挂被动单”的做法不利。** 三份录制上每 5 秒尝试一笔纸面单：成交几乎全部是穿价或报价交叉的逆向成交，1 秒 markout 多为 −0.5 到 −3.5 tick；排队成交基本没有发生。样本只有每条通道 1–5 笔，不构成统计结论，但方向与微观结构常识一致：没有信号来决定何时撤单、何时偏移报价，被动单只会在对自己不利的时候成交。

**判定：可以继续作为采集、回放和测量平台演进；策略处于未定义状态，不满足设计 P2（研究与回放：“样本外按时段为正的净 EV”）的完成条件。下一步应先定义策略规格、修正数据时序、建立批量评估，再谈参数与上线。**

### 1. 本轮运行证据

| 日志 | 关键结果 |
| --- | --- |
| `01_ctest.log` | 2/2 通过：`bem_core_tests` 262 条断言，`bem_capture_tests` 27 条断言（10 个故障场景），共 6.95 秒 |
| `02_capture_120s.log` | 2400 帧，其中 depth 685、bookTicker 1557、aggTrade 38、markPrice 120；快照走“先到、挂起等待桥接”路径（`awaiting_events=1`）；BBO 同 ID 核对 102 次，0 次不一致；时钟偏差 −130.5ms ±8.2ms；核心处理 p99 29µs、p99.9 48µs |
| `02_capture_120s.log` 消息年龄 | 中位数 depth 8.8ms、bookTicker 9.5ms、aggTrade 9.0ms、markPrice 381ms；负年龄 depth 64/685、bookTicker 60/1557 |
| `03_replay.log` | 与采集逐项一致（同样的时钟偏差和年龄分布），`clean` 退出 0 |
| `04_paper.log` | 默认 300ms：买卖两笔都因 `STALE_BOOK` 被撤。1000ms：买单全程 `OPEN`，保守模型前方排队 191 张、乐观模型 36 张；卖单成交，保守模型为穿价、乐观模型为报价交叉 |
| `05_analysis.log`（三份录制） | 见下表 |

| 指标 | 夜盘 120 秒 | 盘前 30 秒 | 20 秒 |
| --- | ---: | ---: | ---: |
| 300ms 阈值下 READY 时间占比 / STALE_BOOK 占比 | 94.3% / 5.2% | 96.9% / 0.9% | 95.7% / 1.6% |
| 500ms 阈值下 STALE_BOOK 占比 | 0.7% | 0 | 0 |
| depth 间隔 p50 / p90 / p99（ms） | 140 / 288 / 504 | 116 / 178 / 307 | 140 / 263 / 411 |
| depth 间隔 > 300ms 的比例 | 8.9% | 1.8% | 6.8% |
| aggTrade 推送延迟 E − T（中位数 / 最大，ms） | 150 / 151 | 150 / 151 | 150 / 151 |
| bookTicker 更新 ID 领先 L2 的比例 | 100% | 100% | 100% |
| 领先时最优价格也不同的比例 | 36.9% | 33.7% | 22.6% |
| bookTicker 领先最近一次 depth 的时间（p50 / p90，ms） | 68 / 208 | 62 / 125 | 80 / 204 |
| 批量纸面（300ms）订单结果 | 多数 `CANCELED:STALE_BOOK`；成交均为穿价/报价交叉 | 同左 | 同左 |

### 2. 问题 1：结构是否清晰、合理

**2.1 已有分层清晰，职责单一。**

| 层 | 文件 | 职责 | 评价 |
| --- | --- | --- | --- |
| 规则与解析 | `rules.*`、`json.*`、`decimal.*` | exchangeInfo 规则、整数定点、零拷贝解析 | 清晰 |
| 传输 | `net.*` | 只读 REST/WS、心跳、中断 | 清晰；Linux 未实编译 |
| 盘口 | `book.*` | USDⓈ-M 桥接、`pu` 链、已知深度范围 | 清晰，测试充分 |
| 健康与特征 | `engine.*`、`features.*` | 健康门、L1/L2 特征 | 清晰，但数据源与时间轴有问题（S3–S5） |
| 录制与回放 | `record.*`、`async_recorder.*`、`replay.*`、`clock.*` | BEM3、ClockSync、确定性回放 | 清晰 |
| 采集编排 | `capture_session.cpp` | 连接、快照、重连、门禁 | 功能完整，但主循环状态隐式（C1） |
| 纸面诊断 | `paper.*`、`apps/paper.cpp` | 单笔订单撮合模拟 | 只是诊断；与回放重复实现记录分发（S7） |

**2.2 与设计文档对照，缺的是“策略”本身。**

| 设计章节 | 要求 | 现状 |
| --- | --- | --- |
| §3 Symbol Core | 特征 → 信号 → 报价 → 风控 → Order Intent | 只到特征，而且特征只在 `health()` 调用时临时计算，不逐事件记录 |
| §7 预测与 EV | 按 horizon 输出方向分布；`buy_maker_EV` 公式；撤旧换新的 hysteresis | 不存在 |
| §8 Maker/Taker | 报价由 fair、库存、盘口、费用决定；队列校准；taker 门槛 | 只有固定的“挂最优价” |
| §10 风控 | 名义敞口、日损失、撤单速率、CANCEL_ONLY/HALT 锁存 | 只有纸面持仓上限；健康门不是风控 |
| §12 评估 | 预测 IC/markout、成交条件净 markout、按 event_id 联结 | 没有 markout，也不记录决策 |

### 3. 问题 2：核心逻辑是否明确、流程是否连贯

**3.1 数据与执行流程：明确且连贯。**

采集主循环 `src/capture_session.cpp:446-489` 每轮按固定顺序处理：
1. 按接入序号取帧（`pop_next`，每批最多 256 帧）；
2. 解析并更新盘口/特征，然后录制；
3. 处理快照和时钟结果；
4. 判断是否需要切换连接（断流、失效、BBO、桥接超时、轮换）；
5. 请求快照；
6. 发布状态。

回放 `src/replay.cpp:18-90` 使用同一套引擎，结果与采集逐项一致（`03_replay.log`）。故障路径由 `bem_capture_tests` 的 10 个场景确定性覆盖。

**3.2 策略逻辑：不明确。** 见 S1；现有的纸面规则还会被 S3–S5 的时序问题扭曲，得出的结论不可靠。

### 4. 问题清单

#### S1（P0，策略）策略核心逻辑在代码中不存在

- **位置**：`include/bem/`、`src/` 中没有信号、EV、报价或策略风控模块；唯一的决策在 `apps/paper.cpp:130-136`（首次 READY 挂最优价，一次运行一笔）。
- **影响**：无法回答“策略是否有效”；设计 §7/§8/§10 均未落地；所有纸面结果都取决于提交时刻（`04_paper.log` 中同一份录制换个阈值，结果从撤单变成成交）。
- **修改方法**：
  1. 新建 `docs/STRATEGY.md`，写明策略规格 v0：目标 horizon（例如 1–5 秒 mid 变动）、信号定义与单位、入场/撤改/退出规则、仓位与库存上限、费用假设、参数表、样本外验收门槛（按时段的净 markout 与置信区间）。
  2. 定义接口 `class Strategy { std::vector<OrderIntent> on_event(const MarketView&, const Position&); }`，其中 `OrderIntent{side, price_ticks, qty_steps, action=Place|Replace|Cancel, reason}`。纸面诊断、批量回测与未来的实盘适配器都消费同一接口。
  3. v0 只做一个可解释的信号（例如 bookTicker 的 L1 OFI + microprice 偏移），参数写死在配置中，先证明方向预测力（IC、分组 markout），再加报价逻辑。

#### S2（P1，评估）只有单笔诊断，缺少批量回测与 markout

- **位置**：`apps/paper.cpp:62-137`（每次运行只提交一笔）；全仓库没有 markout 计算。
- **证据**：`05_analysis.log` 中每 5 秒尝试一笔、120 秒也只产生 1–5 笔订单（上一笔未结束就不会发新单）；markout 只能靠临时分析程序得到。
- **影响**：无法估计成交概率、逆向选择和费用后 EV，设计 §8/§12 的校准与准入无从执行。
- **修改方法**：新增 `bem_backtest`：用 S7 的 `RecordingPlayer` 驱动 `Strategy`，逐单输出 CSV，字段包括 `order_id, side, price, submit_ns, ack_ns, first_fill_ns, fill_type(queue|through|cross), filled, cancel_reason, queue_at_ack, markout_100ms/500ms/1s/5s（tick 与 bps）, fee`。汇总时按保守/乐观模型、时段（美股常规/盘前盘后/夜盘/周末）分组，支持多份录制和按日期 walk-forward。临时分析程序 `scratchpad\probe\analyze.cpp` 可以作为起点。

#### S3（P1，数据时序）L1 决策用的是 100ms 批量 L2，而不是更及时的 bookTicker

- **位置**：`src/features.cpp:52-73`（spread/microprice/OBI 全部来自 `OrderBook`）；`src/paper.cpp:49-53`（post-only 判定用 L2 最优价）；`apps/paper.cpp:131-133`（`best` 取 L2 最优价）；`src/engine.cpp:54`（bookTicker 只用于 BBO 核对）。
- **证据**：bookTicker 到达时 100% 领先 L2 的更新 ID；22.6–36.9% 的情况下最优价格与 L2 不同；领先中位数 62–80ms，p90 125–208ms。
- **影响**：L1 特征平均滞后约 70ms；约三分之一的时间，纸面模型拿过时的最优价判断 post-only 是否穿价、决定挂单价格，结论可能与交易所实际行为相反。设计 §6 要求把 bookTicker 当作及时的 BBO 观测。
- **修改方法**：
  1. 在引擎中增加 `TopOfBook` 视图：比较 bookTicker 的 `u` 与 L2 的 `last_update_id`，取更新者，同时携带来源、更新 ID、E 与接收时间。
  2. L1 特征（spread、microprice、L1 OFI）改用 `TopOfBook`；L2 只用于第 3 档以上的深度特征。两者分别携带时间，不拼成同一时点盘口（设计 §6）。
  3. `PaperBroker::crosses()` 与 `best` 价改用 `TopOfBook`。
  4. 测试：bookTicker 领先 L2 且价格不同时，post-only 判定以 bookTicker 为准；L2 追上后两者一致；BBO 核对不受影响。

#### S4（P1，数据时序）成交流特征与纸面成交按收包时间排序，但 aggTrade 固定晚 150ms 推送

- **位置**：`src/features.cpp:35`（成交样本以 `receive_mono_ns` 为键）；`src/paper.cpp:170`（以 `trade.receive_mono_ns < ack_due_ns` 判断成交是否晚于订单到达）。
- **证据**：三份录制共 76 笔 aggTrade，E − T 中位数 150ms、最大 151ms；再加上网络年龄（中位数约 9ms），收到时成交已发生约 160ms。
- **影响**：
  1. “100ms 成交窗口”实际覆盖的是约 150–250ms 前的成交，与 depth/bookTicker 的时间轴错位约 150ms。
  2. 纸面模型会把订单到达前约 150ms 内发生的成交，算作订单到达后的队列消耗或成交，排队成交结果偏乐观。
- **修改方法**：
  1. 成交事件时间用交易所时间 T，经 `ClockEstimate` 映射到本地轴：`t_local = T×10⁶ − offset_ns`。特征窗口和纸面“成交晚于订单到达”的判断都使用这个时间。
  2. 订单到达时间 = 提交时间 + 单程延迟估计。
  3. 没有时钟样本时，退化为“收包时间 − 150ms”，并在报告中标记。
  4. 测试：构造 T 早于订单到达、但收包晚于 ACK 的成交，断言不计入队列消耗。

#### S5（P1，健康门）“陈旧”把“盘口没变化”当成“数据过期”，挂单被频繁撤掉

- **位置**：`src/engine.cpp:80-82`（`book_age = now − 最后一次 depth 收包`，超过 300ms 即 `STALE_BOOK`）；`apps/paper.cpp:126-129`（离开 READY 就 `cancel_all`）。
- **证据**：depth 只在盘口变化时推送，间隔 p99 为 307–504ms，夜盘 8.9% 的间隔超过 300ms。300ms 阈值下 STALE_BOOK 只占 0.9–5.2% 的时间，但批量纸面中多数订单因此被撤（例如夜盘 5 笔买单里 4 笔）；阈值改为 500ms 后，STALE_BOOK 时间占比降到 0–0.7%。
- **影响**：订单能活多久由“盘口有没有变化”决定，而不是由策略决定；冷门时段几乎不可能持有被动单，排队成交无从发生；冷清被误判为故障。
- **修改方法**：
  1. 拆成两个概念。连接存活（liveness）：心跳按时回复，且连接上有消息（含 bookTicker；`/market` 由 markPrice@1s 保证）。盘口年龄：最后一次有效 top-of-book 观测（bookTicker 或 depth）距今多久。
  2. 撤单只由连接故障、或 top-of-book 真正过期触发；过期阈值取实测分布（例如按时段 depth 与 bookTicker 合并间隔的 p99.9）并写入配置（设计 §14 `stale_budget: MEASURED`）。
  3. 新增一个从录制统计各时段间隔分布的工具（可并入 S2），用来生成这个阈值。

#### S6（P2，评估口径）两个纸面模型的名称不代表收益上下界

- **位置**：`include/bem/paper.hpp:11-21`。乐观模型：1 倍队列、用 `q`、显示量缩小时队列前移，并计入报价交叉成交；保守模型：2 倍队列、用 `nq`，不计报价交叉。
- **证据**：批量纸面里报价交叉成交与穿价成交都是逆向成交（1 秒 markout 典型为 −1.5 tick）。保守模型不计报价交叉，因此在逆向选择这个维度上反而更乐观。
- **影响**：设计 §8“生产准入以保守情景为基线”无法执行：“保守”只在成交概率上保守，在逆向选择上不保守。
- **修改方法**：按维度输出，不再用一个“保守/乐观”标签。
  - 成交概率：下界 = 只计排队成交（2 倍队列、`nq`）；上界 = 1 倍队列、`q`、允许前移。
  - 逆向选择：最坏情形 = 穿价成交与报价交叉成交全部计入。
  - 准入门槛使用组合“成交概率下界 + 逆向成交全部计入”；报告中按 `queue/through/cross` 分类列出笔数和 markout。

#### S7（P2，结构）纸面诊断与回放各自实现一套记录分发

- **位置**：`apps/paper.cpp:62-121` 与 `src/replay.cpp:18-90`。
- **影响**：接入序号、Control 代际、失效区间、ClockSync 的处理必须在两处同步修改，本轮已经发生过一次，漂移风险会随 S2 的回测工具继续增加。
- **修改方法**：抽出 `RecordingPlayer`，负责校验序号、代际和失效区间，维护回放时钟，再把事件分发给回调（`on_market(engine, record)`、`on_boundary(generation)`）。回放、纸面、回测三者共用；把回放的现有测试迁移到 player 上。

#### S8（P2，策略执行）没有报价管理，挂单会停留在失效价位

- **位置**：`apps/paper.cpp`（没有改价、没有 TTL）。
- **证据**：`04_paper.log` 与 `05_analysis.log` 在 1000ms 阈值下，买单以初始价格挂满整个 120 秒，一直是 `OPEN`。
- **影响**：设计 §7 的“撤旧换新 hysteresis”缺失，纸面结果高度依赖初始价格。
- **修改方法**：报价生命周期由 `Strategy` 负责。目标价格由信号和库存决定；满足“|目标价 − 当前价| ≥ hysteresis 且订单年龄 ≥ 最短持有时间”才改价；订单有 TTL；信号反向时撤单。每次决策都带 `reason` 并录制（设计 §12“决策副本”）。

#### C1（P2，代码结构）采集主循环分支多、状态隐式

- **位置**：`src/capture_session.cpp:446-489`。状态分散在 `rebuild_requested_`、`bootstrap_deadline_`、`epoch_started_`、`reconnect_delay_`、`consecutive_snapshot_failures_` 等字段中。
- **影响**：新增一个重连原因（上一轮加入 `bootstrap_timeout`）需要同时改动约 4 处（原因表、判定条件、Control 校验、测试），容易漏掉。
- **修改方法**：改为显式状态机 `Connecting → Bootstrapping → Synced → Rotating(reason)`，每个状态一个处理函数，转移集中记录原因；测试按状态转移表断言。

#### C2（P2，运维）退出码把“已恢复的质量事件”和“失败”混为一谈

- **位置**：`apps/capture.cpp:104-107`。
- **影响**：录制完整、只是中途重建过一次，也会返回 2 并打印 `capture failed`，自动化脚本无法区分“数据不可用”与“需要复核”。
- **修改方法**：0 = 干净；3 = 完成但有注意事项（重建、BBO 不一致、磁盘水位停止）；2 = 失败。README 与脚本同步修改。

#### C3（P3，代码）BBO 不一致会被重复计数

- **位置**：`src/engine.cpp:63-70`：核对次数按更新 ID 去重，不一致次数却每次调用都加一。
- **修改方法**：不一致也按更新 ID 去重，与 `bbo_checks_` 保持一致，并补一个重复 ticker 的测试。

#### C4（P2，测量）消息年龄的精度受 REST 往返是否对称的限制

- **证据**：本机四次时钟偏差测量依次为 −101.9、−102.4、−97.8、−130.5ms，不确定度 ±4–8ms；本轮 depth 负年龄占 9%。
- **影响**：在本机条件下，只能分辨相差 10ms 以上的接入节点；负年龄说明偏差估计存在系统误差。
- **修改方法**：
  1. 用物理下界约束偏差：年龄 ≥ 0，因此 `offset ≥ max(E×10⁶ − utc_recv)`。与 REST 估计取交集，报告“年龄区间”而不是点值（设计 §11）。
  2. 在东京主机上复测（REST 往返约 1–2ms）。

#### C5（P2，可复现性）RunInfo 缺少完整配置与哈希

- **位置**：`src/capture_session.cpp:414-425`。只记录版本、路径和少数时长参数，`EngineConfig` 的阈值没有写入。
- **影响**：回放和纸面诊断使用程序默认值，可能与采集时的健康判断不同；设计 §12/§14 要求配置哈希。
- **修改方法**：RunInfo 写入完整 `CaptureConfig` 与 `EngineConfig`，以及规范化 JSON 的哈希。回放和纸面诊断默认使用录制中的配置；命令行覆盖时打印差异。

#### C6（P3，测试）故障注入测试依赖真实时钟

- **位置**：`tests/test_capture.cpp`（每个场景 600–900ms；Windows 的 `sleep_for` 精度约 15.6ms）。
- **影响**：慢机器或 CI 上可能偶发失败；整套约 7 秒。
- **修改方法**：给 `Session` 注入时钟接口（`steady_now`、`utc_now`、`wait_until`），测试用虚拟时钟推进。

#### C7（P3，性能）订单簿按“最优在前”的 vector 存储，更新最优档要整体搬移

- **位置**：`src/book.cpp` 的 `apply_levels` 插入与删除。
- **证据**：核心处理 p99 为 29–41µs、p99.9 为 48–73µs，目前不是瓶颈。
- **修改方法**：暂不改。等策略热路径确定后，如有需要，改为最优档在尾部（均摊 O(1)），并用基准测试验证收益。

### 5. 修复顺序与验收标准

| 顺序 | 事项 | 建议负责 | 验收标准 |
| --- | --- | --- | --- |
| 1 | S1 策略规格 v0（`docs/STRATEGY.md`）与 `Strategy` 接口 | Claude 起草规格，Codex 实现接口 | 规格评审通过；接口有空实现和单元测试 |
| 2 | S3 `TopOfBook` + S4 成交事件时间对齐 | Codex | 新测试覆盖“ticker 领先 L2”和“T 早于订单到达”；在 `eval_120s.bem` 上，特征与纸面判定改用新视图 |
| 3 | S5 连接存活/盘口年龄拆分，阈值从录制校准 | Codex | 在同一录制上，由盘口不变引起的撤单降到接近 0；真实断流仍在阈值内撤单（故障注入测试） |
| 4 | S7 `RecordingPlayer` + S2 `bem_backtest` | Codex | 回放、纸面、回测共用 player；输出逐单 CSV 与分组 markout |
| 5 | S6 口径重定义，并按新口径复评 | Claude | 报告分列排队/穿价/交叉成交；准入门槛写入 `STRATEGY.md` |
| 6 | S8 报价管理与决策录制 | Codex | 改价、TTL、撤单都有测试；决策写入录制并可回放 |
| 7 | C1、C2、C3、C5 | Codex | 状态转移表测试；新退出码；RunInfo 带配置哈希 |
| 8 | 7 天多时段采集 → 回测 → 双方复核 | 双方 | 各时段样本外净 markout（含费用）及置信区间；未达门槛不进入 P3 |

### 6. 给 Codex / Claude 的协作执行清单

1. **Codex：先审阅并提交工作区中未提交的 0.5 改动**（采集会话库、故障注入测试、时钟与消息年龄、磁盘门禁、REST 连接复用）。本评估以这些改动为基线，后续修复都应建立在其上。
2. **Claude：起草 `docs/STRATEGY.md`（S1）**。需要用户确认的决策：目标 horizon、允许的最大库存与名义本金、是否只做 maker、费用档位、各时段是否交易。
3. **Codex：按第 5 节顺序 2 → 3 → 4 实施**。每项先写失败的测试，再实现，并在本文件追加“已完成 / 证据 / 未解决”。
4. **Claude：每项完成后复核**，重跑 `05_analysis` 的对应统计，对比修复前后的数据（READY 占比、撤单原因分布、成交类型与 markout）。
5. **双方约定**：没有原始录制和可复现的统计，不宣称“策略有效”或“性能达标”；每轮在本文件更新“证据等级 / 当前配置 / 未解决红线”。

### 7. 局限

- 样本短：夜盘 120 秒、盘前 30 秒、另一段 20 秒；批量纸面每条通道只有 1–5 笔，markout 只能作为方向性示意，不构成统计结论。
- 本机位于日本、但不在东京机房；时钟不确定度 ±4–8ms，消息年龄与节点比较应在目标主机上复测。
- Linux 分支只用 MSVC 加声明桩做过语法检查。本机装有 Docker Desktop，但后台未运行；启动它需要用户同意。
- 本轮没有评估设计 §9–§10 中涉及私有流、订单管理（OMS）和持久化订单意图（WAL）的部分，这些代码尚不存在。
