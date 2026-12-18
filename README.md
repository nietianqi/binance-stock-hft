# Binance 股票类永续合约微观结构代码

本项目以 `binance_equity_microstructure_hft_v0_2.docx` 为设计依据，参考
`F:/kabu_maker_taker_c` 的订单状态与风险边界、`F:/USX-Binance` 的币安规则校验与故障处理模式。
行情和交易产品限定为 Binance USDⓈ-M `TRADIFI_PERPETUAL`；不使用 IBKR 行情。

**当前可运行范围：公开行情采集、确定性回放、纸面回测，以及 Binance USDⓈ-M 股票合约多标的实盘下单。**
`bem_live` 已接入私有账户/成交对账、开仓和平仓均使用 Maker GTX 下单、手续费后的至少 2 bps 净盈利限价减仓，以及持久亏损锁存。实盘策略的正净收益尚未经样本外证明。运行与风险记录见 [CODEX_CLAUDE.md](CODEX_CLAUDE.md)，策略规格见 [docs/STRATEGY.md](docs/STRATEGY.md)。

实盘同一时刻只保留一笔在途订单；有持仓时优先管理其减仓单，平仓后可再次开仓。每侧每分钟最多 6 笔开仓单按交易所确认的真实发单计数，未实际提交的策略意图不占用额度。
白名单为 NVDAUSDT、CRCLUSDT、RKLBUSDT、CRWVUSDT；每个标的独立采集行情、管理订单与持仓，因此 NVDA 有持仓时其他标的仍可开仓。每个标的最多尝试新开仓 2 次/分钟，额度互不占用。所有标的共用账户损益账本和总名义金额上限；每次新开仓前重新核对全账户挂单与持仓。GTX 卖单须高于买一价、买单须低于卖一价；当 2 bps 目标价会吃单时，挂在最接近目标的 Maker 合法价，实际限价利润可能高于 2 bps。

实盘启动：在本机已配置轮换后的密钥时，运行 `powershell.exe -NoProfile -ExecutionPolicy Bypass -File .\scripts\start_live.ps1 -Seconds 21600`。状态和错误在 `state/logs/`（Git 忽略），PID 在 `state/live.pid`；运行 `powershell.exe -NoProfile -ExecutionPolicy Bypass -File .\scripts\stop_live.ps1` 请求停止新开仓。若仍有持仓，程序保留盈利限价减仓单，不会为停止程序而市价卖出。`scripts/check_live_account.ps1` 是只读账户核对。不要手工清空 `state/production.live.json`。
若程序已停而账户仍有 NVDAUSDT 仓位，先用只读脚本核对仓位和减仓挂单；下次启动会核对并接管符合净盈利门槛的旧挂单，并将旧 GTC 平仓单换为 GTX。`bem_emergency_close.exe` 已禁用市价平仓，以符合只用 Maker 平仓的设置。

## 已实现

- `exchangeInfo` 规则（设计 §5）：交易状态、合约类别、PRICE_FILTER（tick、min/maxPrice）、LOT_SIZE（step、min/maxQty）、MARKET_LOT_SIZE、MIN_NOTIONAL、PERCENT_PRICE、MAX_NUM_ORDERS、POSITION_RISK_CONTROL、订单类型与 timeInForce（须含 LIMIT 与 GTX）。出现未知 filter 时继续采集，但禁止新纸面单。名义金额与价格偏离均为整数精确比较。
- `/public` 的 diff depth、bookTicker；`/market` 的 aggTrade、markPrice。每条连接每 1 秒发送 `LIST_SUBSCRIPTIONS` 作为应用层心跳，2 秒无回复即判定断线；每次心跳回复写入 `Heartbeat` 记录，作为该连接存活的证据（盘口不变时 depth 不推送）；停止请求会立即中断阻塞的接收。
- L2 快照桥接遵循 USDⓈ-M 规则：快照比已缓存增量新时保留并等待覆盖它的事件；快照比缓存旧时丢弃并重新拉取，缓存事件保留。桥接后每条增量校验 `pu`；重复或乱序事件、交叉盘、零量删除后的空盘均使盘口失效，不静默丢弃。
- 快照深度（1000 档）之外的价位没有完整历史：容量满时只裁剪这部分档位；Top-N 指标只在已知范围内计算，缺档输出无效；最优价离开已知范围则盘口失效。
- 健康状态：BOOTSTRAP → 桥接完成后至少 500ms WARMUP → READY；快照较晚到达时从快照到达时重新计时。盘口没有变化不算陈旧；以下情况不进入 READY：`/public` 连接 3 秒内既没有消息也没有心跳回复（`STALE_PUBLIC_STREAM`）、L2 落后 bookTicker 已报告的更新超过 1 秒（`DEPTH_LAGGING`）、`/market` 超过 3 秒静默、PERCENT_PRICE 所需的标记价格缺失或超过 3 秒未更新、BBO 不一致、任何时间戳晚于当前时刻。阈值（`EngineConfig`）随录制写入 `RunInfo`，回放默认沿用。
- 最优价视图 `TopOfBook`：bookTicker 与 L2 中更新 ID 较新的一方，带来源、更新 ID 与时间。L1 特征、post-only 判定和挂单价都使用它；L2 仍是深度真相，bookTicker 从不写入 L2。
- 特征：microprice、价差与 microprice 偏移（ticks 与 bps）、Top 1（取自 `TopOfBook`）/3/5/10/20（取自 L2）OBI 及其有效标志，100/250/500ms/1s 主动成交方向量（按收包时间开窗）与 L1 OFI（按最优价变化累计），携带更新 ID、最近成交 ID 与接收时间。
- bookTicker 与 L2 在同一 order book update ID 上核对 BBO（每个 ID 只计一次）；一旦不一致，当前连接代进入 `BBO_MISMATCH` 并切换重建盘口，重建完成前禁止新纸面单；录制文件最终以非零状态提示异常。
- 交易所时间对齐：depth、bookTicker 的事件时间 E 与 aggTrade 的成交时间 T 按时钟偏差映射到本地单调时钟；aggTrade 比成交时间晚约 150ms 推送，纸面撮合按成交时间判断它是否发生在订单到达之后。
- 两个有界 SPSC 行情队列按接入序号合并；序号与收包时间在同一把锁内分配，合并后时间不倒流。连接断开、心跳超时、盘口序列失效、快照桥接失败、BBO 不一致、桥接超时（首个 depth 后 30 秒仍未同步）或到达主动轮换时间时，先停止两条连接、排空旧队列，再写入切换记录、重置盘口并重新桥接；短暂连接故障采用 250ms 到 30s 的退避重试。REST 快照失败从 500ms 起退避重试（上限 30s），不再终止采集。盘口序列失效后的原始帧仍录制，但失效区间不进入特征；最终返回非零状态以提示数据缺口。队列溢出、无法解析的行情、磁盘写入错误和接入序号断档仍报错停止；Ctrl+C/Ctrl+Break 优雅退出并完成录制。
- 采集逻辑位于 `bem_core` 的 `run_capture`（[capture.hpp](include/bem/capture.hpp)），网络与磁盘查询通过 `CaptureTransport` 注入。`bem_capture_tests` 用脚本化的假交易所在无网络环境下覆盖断线重连、`pu` 断档重建、BBO 不一致、快照失败与持续 REST 故障、主动轮换、中断、磁盘低水位、时钟接口失败和无法解析的消息，并把每份录制交给回放逐条复核。
- 时钟与消息年龄（设计 §4、§5、§11）：启动时及每 60 秒用 `/fapi/v1/time` 取 3 次样本、保留往返最短者，估计服务器时钟偏差（不确定度为往返时间的一半），写入 `ClockSync` 记录。每条 depth、bookTicker、aggTrade、markPrice 以“本机 UTC 收包时间 + 偏差 − 交易所事件时间 E”统计消息年龄分布，采集与回放输出相同结果，可离线按时段比较接入节点。REST 请求复用连接（WinHTTP 共享会话、curl 句柄池），时钟样本和快照不必重新握手。
- 磁盘余量门禁（设计 §12）：启动前与运行中每秒检查录制所在卷的可用空间，低于水位（默认 1024MB）拒绝启动或优雅停止，录制文件保持完整，并以非零状态提示。
- `BEM3` 原始事件文件：每条记录带接入序号、单调时钟与 UTC 接收时间，CRC32 覆盖头部与负载；记录类型 1–10 依次为 ExchangeInfo、DepthSnapshot、DepthDelta、BookTicker、AggTrade、MarkPrice、Control、RunInfo、ClockSync、Heartbeat（后者带接入序号）；首条 `RunInfo` 记录 run_id、版本、完整采集配置与引擎阈值，以及配置的 FNV-1a 64 位哈希；连接切换以 `Control` 记录标明原因和代数；录制器空闲时每 200ms 刷写；所有快照尝试都按实际处理位置录制，回放可以逐条复现。读取兼容 `BEM2`；BEM3 接入序号断档、市场帧缺少接入序号、控制帧误用接入序号或切换代数错误都会报错；文件末尾残缺时只回放已完整部分，并以非零状态退出。录制文件若已存在，程序拒绝覆盖。
- 纸面 Maker 限价单（设计 §8）：同时给出 conservative、optimistic、stress 三个成交估计，成交分为排队（`queue`）、穿价（`through`）、报价交叉（`cross`）三类。订单在 ACK 延迟的一半时到达交易所；ACK 只做交易所侧检查（post-only 穿价、PERCENT_PRICE），不因本地行情陈旧而拒单；行情离开 READY 时由策略撤单，撤单在途仍可成交。成交价越过挂单价的主动成交视为整笔成交。conservative 的初始前方队列估为显示量的 2 倍，只用 `nq`（不含 RPI）消耗，不因显示量减少而前移，也不凭反向报价穿过我方价位推断成交；optimistic 估为 1 倍，用 `q` 消耗，允许前移，并把反向报价穿过我方价位作为假设成交；stress 使用 conservative 的队列，同时计入报价交叉成交，即良性成交最少、逆向成交全部计入，作为准入基线。每侧最多一笔，重复 `aggTrade` ID 不重复计入。三者是估计区间，不是真实成交。
- 回放、纸面诊断与回测共用 `RecordingPlayer`：统一校验接入序号、连接代际与失效区间，处理时钟样本、心跳存活与交易所时间对齐。
- 策略与回测：`Strategy` 接口输出带原因的 `OrderIntent`；基线 `TouchQuoter` 在最优价排队，含库存 reduce-only 退出、纸面超时/止损、发单限频、改价滞回、TTL、健康撤单和 microprice/OFI 信号门。`bem_backtest` 在四格成交模型上运行它，按成交类型和美股时段输出 100ms/500ms/1s/5s markout、费用与收益、撤单原因，并做固定网格信号研究，可输出逐单与逐笔成交 CSV。详见 [docs/STRATEGY.md](docs/STRATEGY.md)。
- `LiveRiskLimits` 解析 `configs/production.risk.json`，并由 `bem_live` 在每次下单前核对账户模式、白名单、实际费率、私有账户状态、精确名义金额和持久亏损阈值。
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

本机密钥位置是 `configs/secrets.production.local.json`，其字段为 `BINANCE_API_KEY` 和 `BINANCE_API_SECRET`。文件由用户在本机填写轮换后的新密钥，已由 `.gitignore` 排除；不要把值放进命令行或日志。`bem_live` 会读取该文件，但只有显式运行实盘启动命令才会发送真实订单。若密钥曾出现在聊天或其他共享渠道，请先在 Binance 撤销并新建。

Windows 可运行 `powershell.exe -NoProfile -ExecutionPolicy Bypass -File .\scripts\check_live_account.ps1` 做一次只读账户预检。该脚本会读取上述本地文件或两个环境变量，向 Binance USDⓈ-M 发送签名 GET，输出账户模式、现有仓位、挂单和实际费率；不会下单、改杠杆、改保证金或打印密钥。此预检不是实盘交易启动命令。

以下程序均不发送真实订单。以交易所 `exchangeInfo` 当前存在且账户可交易的标的为准；示例 `NVDAUSDT` 不保证长期可用。

```powershell
.\build\Release\bem_capture.exe NVDAUSDT capture.bem 60
.\build\Release\bem_replay.exe NVDAUSDT capture.bem
.\build\Release\bem_paper.exe NVDAUSDT capture.bem buy best 1.00
.\build\Release\bem_backtest.exe NVDAUSDT capture.bem --gate=microprice --csv=out\run1
```

四个程序的退出码一致：0 表示干净；3 表示完成但有注意事项（盘口曾失效并重建、BBO 不一致、文件尾部残缺；采集还包括磁盘低水位停止）；2 表示失败、参数值无效或没有任何一代盘口完成同步；缺少必需参数时打印用法并返回 64。

`bem_capture` 的采集时长上限为 7 天，默认每 23 小时主动轮换两条连接；可附加 `--rotate-seconds=N`（1 至 82800）、`--min-free-mb=N`（磁盘水位，0 关闭）、`--clock-sync-seconds=N`（1 至 3600）。运行中每 5 秒输出帧数、状态、重连次数与可用空间。结束时输出重连次数及原因分布、快照尝试与桥接结果、BBO 核对次数与不一致数、时钟偏差与不确定度、各流最长推送间隔与消息年龄、两条连接的心跳往返及本地阶段延迟。轮换期间盘口处于 BOOTSTRAP/WARMUP，不产生 READY 信号。

`bem_paper` 的 `best` 指首次 READY 时同侧的 `TopOfBook` 最优价，也可以填具体网格价格。它只提交一笔纸面报价，默认 ACK/撤单各 20ms，按三种模型分别输出订单状态、成交数量、提交时的队列估计与剩余队列、仓位，以及成交是否来自穿价（`trade_through`）或报价交叉（`book_cross`）、撤单原因与拒单原因。连接切换发生在提交前时会等待新的 READY；提交后发生切换时会报错，因为公开行情无法对账挂单状态。可选参数 `--ack-ms=N`、`--cancel-ms=N`。批量订单、改价与 markout 用 `bem_backtest`。

`bem_replay`、`bem_paper`、`bem_backtest` 默认使用录制 `RunInfo` 中的引擎阈值（旧录制没有时用程序默认值，并在输出的 `engine_config source=` 中注明），可用 `--liveness-ms=N`、`--depth-lag-ms=N`、`--stabilize-ms=N` 覆盖。

`bem_backtest` 接受多份录制（订单与持仓不跨文件），主要选项：`--side=both|buy|sell`、`--qty=0.25`、`--max-position=`、`--gate=none|microprice|ofi`、`--gate-entry=`、`--gate-exit=`、`--ofi-window=0-3`、`--requote-ticks=1`、`--min-age-ms=200`、`--ttl-ms=60000`、`--max-new-orders-per-minute=6`、`--hold-ms=60000`、`--stop-ticks=2`、`--ack-ms=20`、`--cancel-ms=20`、`--fee-bps=`、`--taker-fee-bps=`、`--study-ms=100`（0 关闭信号研究）、`--csv=前缀`。默认费用为零，只适合情景演示；完整口径见 [docs/STRATEGY.md](docs/STRATEGY.md) §5。

当前回测按 1×/2× 队列和是否计入报价交叉形成四个模型，并隔离因晚到成交而产生的不可比较路径。任何 `net_quote` 都是基于所给费用及纸面成交假设的研究结果。[实盘风险规格](configs/production.risk.json)已接入 `bem_live`，但纸面收益不能代表实盘收益。

`bem_replay` 的 `book=SYNCED` 表示最后一代的原始 diff depth 序列完整，`reconnects` 显示切换次数；`depth_resyncs` 与 `skipped_invalid_frames` 标出曾失效的区间，出现时返回 3。录制含 `ClockSync` 时，回放同样输出时钟偏差与各流消息年龄；`heartbeat_records` 为心跳回复记录数，`top_from_ticker` 表示最后时刻的最优价是否来自 bookTicker。`signal_at_last_frame` 是最后一条记录时的健康状态；录制的订单簿序列完整与否以 `book=` 和退出码为准。录制文件是小端格式，当前面向同平台架构回放。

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

2026-09-25 以 0.5 版本采集 20 秒（本机位于日本时区）：时钟偏差 −102.4ms，REST 连接复用后不确定度由 ±8.3ms 降至 ±4.2ms；按偏差校正的消息年龄中位数 depth 6.4ms、bookTicker 7.1ms、aggTrade 6.5ms，markPrice 约 379ms（其事件时间明显早于推送）。回放复现了相同的偏差与年龄分布，旧的 BEM2 与 0.3 版 BEM3 文件仍可回放。

2026-09-25 以 0.6 版本只读采集 90 秒（美东 22:29 起，夜盘）：1551 条 WS 消息，两条连接各 81 次心跳全部回复、写入 162 条 `Heartbeat` 记录；快照一次桥接成功，BBO 同 ID 核对 71 次且零不一致，退出码 0。回放读出录制中的引擎配置与哈希（`fnv1a64:8c4cfc7563c6fb6b`），与采集结果一致。这份录制和前一段 120 秒夜盘录制的回测结果见 [docs/STRATEGY.md](docs/STRATEGY.md) §6。

纸面模型的 ACK 按本机时钟到期，到期时使用前一帧盘口；成交与报价交叉按交易所时间与订单估计到达时间比较（没有时钟样本时用“收包时间 − 推送延迟”近似）。到达时间只是“提交 + ACK 延迟的一半”的估计；穿价成交仍可能被错误归因，报价交叉只是假设，排队成交估计也可能偏离真实结果。

## 已知限制与下一步

1. 已有签名下单、私有用户流、账户/费用对账、持久订单意图及同一 client ID 的终态恢复；交易所故障、断网或滑点仍可能使最终亏损越过配置的检测阈值，不能把软件硬停解释为保本保证。
2. 按 [docs/STRATEGY.md](docs/STRATEGY.md) §7 在多日、分时段录制上做样本外验证，校准真实成交概率、逆向选择、funding 后收益；当前用户授权在正净收益尚未证明时小额试运行。
3. 持续记录真实私有 ACK、成交、撤单的延迟与 429/418 情况；验证更长时间的网络重连、磁盘故障、目标 Linux 主机资源占用及 7 天连续采集。
