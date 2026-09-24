# Binance 股票类永续合约微观结构代码

本项目以 `binance_equity_microstructure_hft_v0_2.docx` 为设计依据，参考
`F:/kabu_maker_taker_c` 的订单状态与风险边界、`F:/USX-Binance` 的币安规则校验与故障处理模式。
行情和交易产品限定为 Binance USDⓈ-M `TRADIFI_PERPETUAL`；不使用 IBKR 行情。

**当前可运行范围：公开行情采集、确定性回放、单笔报价的纸面成交诊断。**
代码没有 API Key、私有账户连接或真实发单方法，不能作为实盘交易程序使用。

## 已实现

- `exchangeInfo` 规则（设计 §5）：交易状态、合约类别、PRICE_FILTER（tick、min/maxPrice）、LOT_SIZE（step、min/maxQty）、MARKET_LOT_SIZE、MIN_NOTIONAL、PERCENT_PRICE、MAX_NUM_ORDERS、POSITION_RISK_CONTROL、订单类型与 timeInForce（须含 LIMIT 与 GTX）。出现未知 filter 时继续采集，但禁止新纸面单。名义金额与价格偏离均为整数精确比较。
- `/public` 的 diff depth、bookTicker；`/market` 的 aggTrade、markPrice。每条连接每 5 秒发送 `LIST_SUBSCRIPTIONS` 作为应用层心跳，5 秒无回复即判定断线；停止请求会立即中断阻塞的接收。
- L2 快照桥接遵循 USDⓈ-M 规则：快照比已缓存增量新时保留并等待覆盖它的事件；快照比缓存旧时丢弃并重新拉取，缓存事件保留。桥接后每条增量校验 `pu`；重复或乱序事件、交叉盘、零量删除后的空盘均使盘口失效，不静默丢弃。
- 快照深度（1000 档）之外的价位没有完整历史：容量满时只裁剪这部分档位；Top-N 指标只在已知范围内计算，缺档输出无效；最优价离开已知范围则盘口失效。
- 健康状态：BOOTSTRAP → 桥接完成后至少 500ms WARMUP → READY；快照较晚到达时从快照到达时重新计时。depth 超过 300ms 未更新、`/market` 超过 3 秒静默、PERCENT_PRICE 所需的标记价格缺失或超过 3 秒未更新时不进入 READY。
- 特征：microprice、价差与 microprice 偏移（ticks 与 bps）、Top 1/3/5/10/20 OBI 及其有效标志，100/250/500ms/1s 主动成交方向量与 L1 OFI，携带 depth ID、最近成交 ID 与接收时间。
- bookTicker 只作观测：与 L2 在同一 order book update ID 上核对 BBO；一旦不一致，当前连接代进入 `BBO_MISMATCH` 并切换重建盘口，重建完成前禁止新纸面单；录制文件最终以非零状态提示异常。
- 两个有界 SPSC 行情队列按接入序号合并；序号与收包时间在同一把锁内分配，合并后时间不倒流。连接断开、心跳超时、盘口序列失效、BBO 不一致或到达主动轮换时间时，先停止两条连接、排空旧队列，再写入切换记录、重置盘口并重新桥接；短暂连接故障采用 250ms 到 30s 的退避重试。盘口序列失效后的原始帧仍录制，但失效区间不进入特征；最终返回非零状态以提示数据缺口。队列溢出、无法解析的行情、磁盘写入错误和接入序号断档仍报错停止；Ctrl+C/Ctrl+Break 优雅退出并完成录制。
- `BEM3` 原始事件文件：每条记录带接入序号、单调时钟与 UTC 接收时间，CRC32 覆盖头部与负载；首条 `RunInfo` 记录 run_id、版本、订阅路径与轮换设置；连接切换以 `Control` 记录标明原因和代数；录制器空闲时每 200ms 刷写；所有快照尝试都按实际处理位置录制，回放可以逐条复现。读取兼容 `BEM2`；BEM3 接入序号断档、市场帧缺少接入序号、控制帧误用接入序号或切换代数错误都会报错；文件末尾残缺时只回放已完整部分，并以非零状态退出。录制文件若已存在，程序拒绝覆盖。
- 纸面 Maker 限价单（设计 §8）：同时给出较保守与较乐观两个成交估计。ACK 只做交易所侧检查（post-only 穿价、PERCENT_PRICE），不因本地行情陈旧而拒单；行情离开 READY 时按设计撤单，撤单在途仍可成交。成交价越过挂单价的主动成交视为整笔成交。保守模型的初始前方队列估为显示量的 2 倍，只用 `nq`（不含 RPI）消耗，不因盘口显示量减少而前移，也不凭反向报价穿过我方价位推断成交；乐观模型初始估为显示量的 1 倍，用 `q` 消耗，允许显示量减少推动队列，并把反向报价穿过我方价位作为假设成交。每侧最多一笔，重复 `aggTrade` ID 不重复计入。这两个模型是诊断用估计，不是严格的成交概率上下界。
- 固定容量延迟直方图（1µs 到 1ms、100µs 到 11ms、1ms 到约 1s），分别记录入队等待、录制入队、解析与盘口处理、快照桥接及心跳往返；进度由独立线程输出，不占用核心线程。

## 构建

Windows：Visual Studio 2022 Build Tools、CMake。

```powershell
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Release --parallel
ctest --test-dir build -C Release --output-on-failure
```

Linux：C++20 编译器、OpenSSL 与 libcurl 开发包。当前环境没有 Linux 工具链：POSIX 网络分支只用 MSVC 加声明桩做过语法检查，尚未在 Linux 上编译和运行。

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
```

## 使用

以下程序均不发送真实订单。以交易所 `exchangeInfo` 当前存在且账户可交易的标的为准；示例 `NVDAUSDT` 不保证长期可用。

```powershell
.\build\Release\bem_capture.exe NVDAUSDT capture.bem 60
.\build\Release\bem_replay.exe NVDAUSDT capture.bem
.\build\Release\bem_paper.exe NVDAUSDT capture.bem buy best 1.00
```

`bem_capture` 的采集时长上限为 7 天，默认每 23 小时主动轮换两条连接；可附加 `--rotate-seconds=N` 调整，N 为 1 至 82800。结束时输出重连次数、快照尝试与桥接结果、BBO 核对次数与不一致数、各流最长推送间隔、两条连接的心跳往返及本地阶段延迟。轮换期间盘口处于 BOOTSTRAP/WARMUP，不产生 READY 信号。

`bem_paper` 的 `best` 指首次 READY 时的同侧最优价，也可以填具体网格价格。它只提交一笔纸面报价，默认 ACK/撤单各 20ms，按两种模型分别输出订单状态、成交数量、剩余队列、仓位，以及成交是否来自穿价（`trade_through`）或乐观模型的假设报价交叉（`book_cross`）、撤单原因与拒单原因。连接切换发生在提交前时会等待新的 READY；提交后发生切换时会报错，因为公开行情无法对账挂单状态。不计算收益，也没有自动信号或交易策略。可选参数 `--stale-ms=N`、`--ack-ms=N`、`--cancel-ms=N`；冷门时段 depth 间隔常超过 300ms，默认阈值下挂单会因 `STALE_BOOK` 被撤，阈值需按实测数据确定（设计 §14 `stale_budget: MEASURED`）。

`bem_replay` 的 `book=SYNCED` 表示最后一代的原始 diff depth 序列完整，`reconnects` 显示切换次数；`depth_resyncs` 与 `skipped_invalid_frames` 标出曾失效的区间，出现时最终返回非零状态。`bem_replay` 也接受 `--stale-ms=N`。`signal_at_last_frame` 为 `STALE_BOOK` 时，表示最后一条消息时 depth 已超过健康阈值，该时刻不能产生新报价，但录制的订单簿序列仍可完整。录制文件是小端格式，当前面向同平台架构回放。

## 短时实测与限制

2026-09-24 在本机 Windows 上，以 `NVDAUSDT` 公开行情采集 30 秒，得到 1466 条 WS 消息：快照一次桥接成功；BBO 在相同更新 ID 上核对 48 次，没有不一致；两条连接各 5 次心跳全部回复；回放通过。该次测得：

| 本机阶段 | p50 | p99 | p99.9 |
|---|---:|---:|---:|
| 接收时间戳到核心消费 | 20µs | 58µs | 96µs |
| 原始消息入异步录制队列 | 6µs | 28µs | 45µs |
| 解析与盘口处理 | 6µs | 34µs | 73µs |

快照解析与桥接一次耗时约 271µs。直方图的分位数是桶上界。这是低流量、短时间的 Windows 样本，心跳往返（本机约 90–150ms）也不代表东京主机；不能代表东京 Linux 主机的 p99.9、网络消息年龄、真实订单 ACK 或成交时延，需要按文档在目标环境长时间压测。

2026-09-25 再做 12 秒只读采集：693 条 WS 消息，BEM3 文件共 696 条记录；盘口最终 `SYNCED`，BBO 同 ID 核对 8 次且零不一致，两条连接均为 2 次心跳发送、2 次回复；Release 回放和纸面程序均以 0 退出。修正快照入核心时间戳后又采集 8 秒：401 条 WS 消息，快照桥接成功，BBO 同 ID 核对 11 次且零不一致，回放和纸面程序仍以 0 退出。另将 BEM3 文件分别删去一条接入记录、截断尾部，以及制造一条校验和有效的 BBO 不一致记录；回放均以状态码 2 报错，BBO 不一致还会使纸面订单撤单。这仍是短时功能验证，不代表长时间稳定性。

同日使用 `--rotate-seconds=4` 采集 14 秒，发生 3 次主动轮换，共 1304 条 WS 消息、5 次快照尝试，最后一代盘口 `SYNCED`；同 ID 的 BBO 核对 47 次且零不一致。BEM3 回放复现了 3 次切换并以 0 退出。版本 0.4 构建再以 `--rotate-seconds=3` 采集 11 秒，3 次切换后仍为 `SYNCED`，回放通过；把一条校验和有效的切换代数改错后，回放以状态码 2 报错。构造一份在纸面单提交前发生切换的录制，纸面诊断可在新盘口 READY 后正常运行。此测试覆盖了连接切换的成功路径，不覆盖实际网络故障时的退避与恢复。

另在这份录制中将一条已桥接深度消息的 `pu` 改错并重算合法 CRC；回放标出 1 次盘口失效、跳过 17 条旧代记录，随后在 `Control` 之后恢复到 `SYNCED`，最终以状态码 2 提示数据缺口。真实采集线程触发这一路径的网络故障注入仍未完成。

纸面模型按本机收包时间排列成交与 ACK；ACK 到期时使用前一帧盘口，成交保留实际收包时间。它无法得知成交在交易所的发生时刻与订单到达时刻的先后；穿价成交仍可能被错误归因，乐观模型的报价交叉只是假设，排队成交估计也可能偏离真实结果。

## 生产前仍需实现

1. 私有用户流、账户快照与仓位/费用对账；订单状态机、持久化订单意图 WAL、UNKNOWN 结果按同一 client ID 查询恢复。
2. 真实账户费率、保证金与名义敞口风控、撤单/减仓政策、共享限频、时钟与磁盘余量门禁。
3. 策略参数的样本外训练和验证、成交概率/逆向选择校准、费用与 funding 后收益归因。
4. 在目标环境完成 7 天连续采集与故障注入；当前只验证了短时主动轮换，未验证真实网络中断、持续 REST 快照故障和目标机上的长期重连表现。
5. Linux 目标机上的编译与长时间采集、断线与磁盘故障注入、连接轮换、全链路 p50/p99/p99.9 测量。

只有完成这些步骤，才应单独设计带明确写入开关的实盘执行适配器。当前公开行情适配器不含任何交易写入接口。
