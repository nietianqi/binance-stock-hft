# Codex ↔ Claude 协作审查记录

## 2026-09-25 四标的独立交易与 2 bps Maker 平仓

用户要求改为各标的同时独立运行，并在修改后重启。`apps/live.cpp` 现在为每个白名单标的创建独立的行情采集与 `LiveTrader`，在一个主循环中依次执行下单前检查；共用 `LiveLedger`、账户损益和全账户名义金额上限。持有 NVDA 仓位时，其他标的仍可单独开仓；所有平仓仍按扣除真实 Maker 费率后至少 2 bps 的 reduce-only GTX 目标价挂单。多标的实例降低常规 REST 轮询频率，并在每笔新开仓前刷新完整账户挂单，避免超过交易所请求权重。主循环从固定 100ms 等待改为 10ms 检查间隔。

第一次多标的启动发现 Binance V3 持仓响应没有可供其他标的实例使用的逐仓字段，已改为对每个有仓标的查询 `symbolConfig` 核验 ISOLATED 与杠杆。第二次启动四标的都运行并真实下单，但触发 429 请求权重上限而保护停机；原有 GTX reduce-only 平仓单保留。随后加入全实例共用的当日收益缓存和每标的每分钟最多 2 次的新开仓尝试额度，常规轮询改为 10 秒；各标的开仓额度互不占用。`tests/test_live_trader.cpp` 覆盖 NVDA 有仓时 CRCL 可下单、收益查询复用及开仓额度。Release 构建、CTest 7/7 通过。18:44 JST 曾启动 PID 8028，日志 `state/logs/live_20260925_184409.{stdout,stderr}.log`；签名只读核对四标的均已有 1 笔持仓和 1 笔 reduce-only GTX SELL，账本无待确认订单。此状态只代表 18:44 JST 快照。

最终版于 18:47:39 JST 重启为 PID 4308，日志 `state/logs/live_20260925_184739.{stdout,stderr}.log`。18:47:52 JST 签名只读账户核对：NVDA 0.33、CRCL 0.80、RKLB 0.99、CRWV 0.81 持仓，每个标的各有 1 笔 GTX reduce-only SELL；本地账本 `pending_orders=[]`。18:49 JST PID 仍运行，stderr 为空，短时观察未再出现 429。账户状态随行情变化，不能以该快照推断成交或盈利。

### 历史记录：2026-09-25 18:14 JST 四标的轮换与 2 bps Maker 平仓

按用户最新要求，实盘白名单增加 CRCLUSDT、RKLBUSDT、CRWVUSDT；仍用一个账户账本、一个活动行情与交易标的。每个标的运行满 5 分钟后暂停新开仓，取消未成交开仓单，待账户无仓无单再轮到下一标的；已有仓位继续由原标的维护 Maker 盈利减仓单。筛选时三个合约价格均低于 100 USDT，24 小时合约成交额分别约 3.36 亿、3738 万、3571 万 USDT；它们是当时的市场快照，不能保证后续流动性。三个新合约已核验为 ISOLATED 5x，Maker 费率均为 0 bps。

`apps/live.cpp` 的净利润退出目标由 1 bps 改为 2 bps，所有平仓继续使用 reduce-only GTX。`LiveTrader` 每 30 秒检查现有平仓价，盘口允许时向目标改善；若精确目标价会吃单，则选择最近的 GTX 合法价格，因此实际挂单利润可能高于 2 bps。修改了多标的选择与轮换，新增对应回归测试；完整 CTest 7/7 通过。配置新合约逐仓时，旧 PID 1344 因检测到外部账户配置变化而保护停机，留存的 NVDAUSDT 0.33 多头和 reduce-only GTX 卖单经签名只读查询确认。18:14 JST 启动新 PID 4132，日志 `state/logs/live_20260925_181412.{stdout,stderr}.log`；启动后账户快照仍为 NVDAUSDT 0.33 多头、1 笔 GTX reduce-only SELL，其他三个标的零仓零单。此时卖单 226.75 高于从 226.29 入场均价计算的 2 bps 目标，是 GTX 不得穿越当时买一价造成的 Maker 价格约束。

## 2026-09-25 16:27 JST 第二次“没有下单”排查：活动订单快照短暂缺失

上节所述 PID 1428 在 16:23:13 JST 停止，日志为 `live_orders_sent=14 state=STOPPED_RISK`、`open order missing from account snapshot`。因此用户随后看不到继续下单。停机后 Binance 签名只读查询确认该次运行的订单 `_3`、`_4`、`_5`、`_6`、`_7`、`_8`、`_10`、`_13` 已有真实成交；最后 `_14` 为 `CANCELED`，账户零仓零挂单，钱包 124.16332809 USDT。本地账本 `pending_orders=[]`、日亏损约 −0.1952 USDT，仍未触及风险阈值。

问题在 `src/live_trader.cpp::refresh`：活动订单没有出现在 `openOrders` 列表时，代码按原 client ID 单笔查询。即使单笔查询仍确认 `NEW` 或 `PARTIALLY_FILLED`，旧代码也立即抛 `open order missing from account snapshot` 停机。两种 REST 视图在订单新建/撤销附近可能短暂不同步；此次日志没有记录具体订单 ID 和两个响应的原文，所以这属于与代码路径吻合的原因判断，无法还原那一瞬间的完整交易所状态。

修复后，单笔查询明确显示 `NEW`/`PARTIALLY_FILLED` 时，先验证 `clientOrderId`、symbol、价格、数量及方向，再将该活动订单纳入保守的风险快照，继续占用活动订单槽位、计算剩余挂单名义金额；不会因此多发开仓。查询为终态则照原流程清理；其他状态仍保护停机。`tests/test_live_trader.cpp` 模拟新单 ACK 后挂单列表连续两次缺失、单笔查询仍为 `NEW`，确保不误停；CTest 7/7 通过。16:26:56 JST 再次启动 6 小时实盘，PID 7588，日志 `state/logs/live_20260925_162656.{stdout,stderr}.log`；16:27 JST 进程存活、工作集约 13 MB、stderr 为空、账本无待确认订单。仍需继续观察，不能据此承诺长时间稳定。

16:29:38 JST 签名只读复核：该进程的 `_1`、`_4` Maker BUY 均已成交，各有一笔 reduce-only MARKET SELL `_3`、`_6` 全额平仓；`_7` 至 `_9` 为撤销的零成交 Maker 买单，`_10` 为当前 `NEW` Maker BUY 挂单。账户零仓、1 笔挂单，钱包 124.07830893 USDT；PID 7588 继续存活，stderr 为空。用户若只查看 Binance 的“当前挂单”而非“订单历史/成交历史”，会在订单快速成交或撤销后看到空列表，不能据此判断程序从未下单。

## 2026-09-25 16:20 JST “没有下单”排查、拒单修复与实盘恢复

**事实核对**：此前 15:58 启动的 PID 496 并非一直无单。其停止日志 `state/logs/live_20260925_155816.stdout.log` 显示 `live_orders_sent=24 state=STOPPED_RISK`，私有错误日志显示 `new order response ambiguous HTTP 400`。签名只读的交易所订单历史曾确认该进程有 Maker 开仓与 reduce-only 平仓成交。16:06 JST 账户为零仓、零挂单；本地账本仍保留第 25 笔 client ID `bemea45983d1d0d63a9_25`，于是程序按未知订单保护规则不能重启继续发单。当时日志没有保存 Binance 数字错误码，**不能断言**第 25 笔的 HTTP 400 一定是 GTX 拒单。账本当日 PnL 约 −0.1192 USDT，远未触及 −30 USDT 禁新仓或 −50 USDT 硬停，因此亏损上限不是这次停止原因。

**P0 原因与修复**：`src/live_trader.cpp::place` 原先把所有新单非 200 响应视为执行结果未知，连 Binance 明确的 `-5022 GTX_ORDER_REJECT` 也会停机并留下 WAL 意图。交易所官方错误码定义 `-5022` 为 Post Only 订单无法作为 Maker 执行而拒绝。现在 `src/binance_rest.cpp::binance_error_code` 只提取数字错误码，不记录响应正文或密钥；`place` 仅对 HTTP 400 且 `code=-5022` 的明确拒单清除 WAL 并跳过本次报价，其他错误保留 WAL、停机并记录 HTTP 状态与数字错误码，以便区分参数错误、权限错误和结果未知。此修复不绕过单笔、总仓位或损失上限。

**旧第 25 笔的恢复**：新增 `bem_reconcile_pending --confirm-local-reconcile`，先核验 One-Way、Isolated 与杠杆，再按原 client ID 两轮查询单笔订单和当日全部订单历史，同时检查全账户零仓、零挂单；只在结果一致且订单不存在或已终结时，才通过 `LiveLedger::resolve_order` 清除本地意图，不发交易所写入请求。当日历史显式带 `startTime/endTime`，避免无时间范围查询返回满 1000 条历史时无法证明订单不存在；历史仍满页则继续拒绝恢复。16:19 JST 真正运行该工具，结果 `pending_reconciled=absent account=FLAT`。`tests/test_binance_rest.cpp` 和 `tests/test_live_trader.cpp` 加入明确 GTX 拒单、旧订单不存在及活动订单禁止清除场景；完整 CTest 7/7 通过。

**运行状态**：16:19 JST 使用 `scripts/start_live.ps1 -Seconds 21600` 重启 6 小时实盘，PID 1428，日志 `state/logs/live_20260925_161913.{stdout,stderr}.log`。16:20 JST 进程存活、工作集约 13.2 MB、账本 `pending_orders=[]`、硬停和禁新仓均未锁存；签名只读查询看见本次运行的 Maker 订单及真实成交，查询瞬间曾有 0.33 NVDAUSDT 持仓、零挂单。需继续核查该仓位的退出与进程稳定性；本节状态只代表记录时刻。下方 16:00 节所述 PID 496 已停止。

16:22 JST 再次签名只读核对：前述 0.33 NVDAUSDT 仓位已由 `bem8da18ef76a05227f_6` 的 reduce-only MARKET SELL 全额成交退出；随后 Maker BUY `_7` 与 Maker SELL `_8` 均全额成交，查询时账户零仓、1 笔新的 Maker BUY 挂单 `_10`，钱包 124.20299145 USDT。PID 1428 仍存活，stderr 为空，本地账本没有待确认订单；这证明当前确有真实下单，且持仓退出路径在本次观察中生效。账户和策略仍可能随行情实时变化，不能用这段短时运行推断策略盈利。

## 2026-09-25 16:00 JST 成交/撤单竞争修复后继续实盘

15:49 JST 启动的 PID 6068 在一笔 0.33 NVDAUSDT Maker BUY 成交时，策略发起撤单，而交易所因订单已终结返回错误；旧 `LiveTrader::cancel` 把这个正常竞争误判为撤单结果未知，保护停机并用 reduce-only MARKET 平仓。交易所历史核实买卖均全额成交、随后零仓零挂单，钱包 124.46732276 USDT。`src/live_trader.cpp` 现在仅在该撤单返回 400/404 时，按**原** client ID 有限重查单笔订单/近期历史；确认终态后刷新账户，不重发撤单或开仓。模拟刚成交订单一开始仍查不到、稍后才可见的回归测试通过，CTest 7/7。

修复后的 60 秒真实运行正常退出（`live_orders_sent=1`），签名核对确认 0 持仓、0 挂单、钱包未变化。**15:58 JST 重新启动 6 小时后台实盘，PID 496**，日志 `state/logs/live_20260925_155816.{stdout,stderr}.log`。16:00 JST 复核：进程仍运行，工作集约 13.5 MB；交易所历史显示本进程已跨过 Maker 买入、Maker 减仓挂单撤销及 reduce-only MARKET 平仓，最新全账户 0 持仓、0 挂单，钱包 124.39133961 USDT；账本 `pending_orders=[]`、当日/累计 PnL 均为 +0.03277626 USDT、硬停未锁存。这个短时证据说明修复后真实成交路径未立即停机，不代表长期稳定或策略盈利；继续监视订单、仓位与账本。下方记录的 PID 6068 和 7840 均已停止。

## 2026-09-25 15:50 JST 持仓退出故障修复与重新启动

本节保留当时状态；下方 15:20 节记录的是更早状态，所述 PID 7840 已停机。第一次 6 小时后台运行中，一笔 0.33 NVDAUSDT Maker 买单成交后形成多头，私有/REST 状态中的高精度小数使 `src/binance_state.cpp` 的 8 位十进制解析抛错，程序保护停机，但原 `TouchQuoter` 超时退出还依赖行情回调与 READY，导致仓位短时间留存。签名只读核对发现仓位后，使用新增的 `apps/emergency_close.cpp`（与主程序共用 `BinanceRest` 和独占 `LiveLedger`）发出唯一 client ID 的 reduce-only MARKET 卖单；交易所历史确认成交，账户归零。紧急平仓后钱包为 124.53675474 USDT。

修复包括：交易所状态超过 8 位小数时按有符号向下归整至 1e-8，精确下单网格解析仍严格；独立于行情回调的 60 秒持仓超时退出，策略止损也不再等待 READY 才请求 Flatten；已成交订单的直接查询暂时 HTTP 400 时，按 symbol 的最近订单历史和原 client ID 找终态，刚下单的查询空窗最多重查约 5 秒，**不重复 POST**。初次短时复验中 Maker 买入和 reduce-only MARKET 卖出均已真实成交，但卖出后立刻查询仍遇短暂 400 并保护停机；账本随后按交易所历史终态恢复，账户零仓零挂单、钱包 124.50038611 USDT。针对该空窗补入有限轮询及模拟回归测试，完整构建、CTest 7/7 通过。

15:49 JST 再次启动 6 小时后台实盘，**PID 6068**，日志 `state/logs/live_20260925_154946.{stdout,stderr}.log`，15:50 JST 进程存活、工作集约 13.1 MB、账本无未决订单和硬停；只读账户显示 One-Way、Isolated 5x、零净仓、1 笔 0.33 NVDAUSDT Maker BUY 挂单，账户总钱包 124.50038611 USDT。运行中必须继续关注首次成交后 60 秒超时退出、私有状态解析和停机清理；真实成交风险仍受已约定的 100/500/1000、日 20/30/50 和累计 200 USDT 限额约束。程序故障停机而仍留仓时，先执行 `scripts/check_live_account.ps1`；确认主进程已退出后，可用 `build/release_20260925/bem_emergency_close.exe --confirm-reduce-only` 按原账本安全减仓/平仓。勿手工删改 `state/production.live.json`。

## 2026-09-25 15:20 JST 实盘接口、对账与持久风控已接入并启动

本节保留当时状态；以下更早章节中“尚无实盘接口”的表述已过期。用户授权 Binance USDⓈ-M `NVDAUSDT` 真实下单，Isolated、One-Way、最大 5x，Maker 开仓，Taker 仅用于 reduce-only 紧急或风控退出；每笔 50–100 USDT、上限 100，单标的 500、全账户 1000 USDT，日亏损 −20 警戒、−30 禁新仓、−50 硬停，累计 −200 硬停。`configs/production.risk.json` 已设 `live_enabled`，但策略正收益仍**未经证明**；用户明确接受这一试运行风险。密钥仅从环境变量或 Git 忽略的 `configs/secrets.production.local.json` 读取，勿写入文档或日志。

### 已落实的阻断项与实测修复

| 优先级 | 问题与位置 | 原因、实际影响 | 修改与验证 |
| --- | --- | --- | --- |
| P0 | 无真实下单及私有状态：原 `src/net.cpp`、`apps/` | 公开行情和纸面订单不能执行账户上限 | 新增 `src/binance_rest.cpp`、`src/binance_state.cpp`、`src/live_trader.cpp`、`apps/live.cpp`：签名 USDⓈ-M REST、私有用户流、订单前账户检查，开仓只发 `LIMIT + GTX`，风险退出使用 `reduceOnly MARKET`。真实订单和成交已由签名只读历史核实。 |
| P0 | 无订单结果恢复：`src/live_ledger.cpp`、`LiveTrader::start` | 断线/超时后重发可能重复建仓，退出成交后本地仍可能留下待确认订单 | 发单前持久记录唯一 client ID，失败不重发；启动按原 ID 查询交易所终态，非终态仍阻断。测试覆盖模糊 ACK、重启阻断和终态恢复。 |
| P0 | 无持久日亏损硬停：`src/live_ledger.cpp`、`LiveTrader::check_limits` | 进程重启可能忘记止损 | 独占锁、原子持久状态；账户钱包、未实现盈亏、当日 income 对账，−30 停新仓、−50/累计 −200 锁存并撤单和平仓；跨 UTC 日需要空仓重启。真实成交后余额从 124.63583657 降至 124.60281282 USDT，低于停止阈值。 |
| P0 | 429 限流：`LiveTrader::refresh` | 原版每秒查询全部挂单（40 权重）及持仓模式（30 权重），约数千权重/分钟，第三次联调曾收到 429 | 挂单常规按标的查询（权重 1），全部挂单启动/发单前/每 10 秒查询；持仓模式及 symbolConfig 启动和每 30 秒查询，私有配置异常事件立即停机。修复后 60 秒实盘正常退出。 |
| P0 | 成交事件误判：`src/binance_state.cpp`、`LiveTrader::apply_private_events` | Binance 成交同时推送 `TRADE_LITE`，旧版当成未知事件停机并触发紧急 Taker 平仓 | 识别 `TRADE_LITE`，核对 symbol/client ID，触发 REST 对账；其他未知事件仍停机。回归测试通过。 |
| P1 | 退出清理误报：`LiveTrader::shutdown` | 空仓/空挂单时也无条件调用撤单接口，一次网络异常显示“撤单结果未知” | 退出前先查询账户；无挂单则不发多余撤单，状态未知仍尝试撤单。错误输出只包含端点、HTTP 状态/权重及重试秒数，不包含密钥或签名。 |

联调记录：最初 3 笔 Maker 单均撤销未成交；随后 1 笔 0.33 NVDAUSDT Maker 买单真实成交，并由程序用 0.33 reduce-only MARKET 卖单平仓，产生约 0.033 USDT 净损失；修复 `TRADE_LITE` 和未决订单恢复后，最近一轮 60 秒实盘发出 2 笔 Maker 单，均撤销未成交，退出码 0。签名只读预检确认 One-Way、Isolated 5x、余额 124.60281282 USDT、0 持仓、0 挂单、实际 Maker 0 bps/Taker 4 bps。`build/release_20260925` 完整构建且 CTest 7/7 通过；24 小时公开行情只读采集仍独立运行。

运行入口：`scripts/start_live.ps1 -Seconds 21600` 后台启动，日志位于 Git 忽略的 `state/logs/`，PID 位于 `state/live.pid`；`scripts/stop_live.ps1` 写入 `state/live.stop` 请求优雅退出；`scripts/check_live_account.ps1` 做签名只读核对。**15:19 JST 已启动 PID 7840、计划运行 6 小时**，15:20 JST 核对进程仍存活、工作集约 13.2 MB、账户 0 持仓/0 挂单、Isolated 5x、钱包 124.60281282 USDT，账本无待确认订单且硬停未锁存。此前沙箱内后台启动因网络受限退出，获准联网后启动成功。账本 `state/production.live.json` 禁止手工删除或修改。进程意外停机后，先查询全账户订单/持仓，再按账本待确认 client ID 核对；真实交易所故障可能使撤单或 reduce-only 平仓失败，程序会阻断新单并保留未决状态，不能声称硬止损能够保证最终亏损恰好不超过设定金额。

下一步：实盘私有 ACK/成交/撤单延迟分位数及多日稳定性尚无足够样本；Maker 策略的净正收益仍未经样本外证明。持续观察实盘日志、交易所订单历史和日亏损账本，按成交后的真实 markout 与费用决定是否继续策略研究。

## 2026-09-25 14:20 JST 账户已清仓并切换 Isolated；实盘订单仍未启动

用户确认已自行平掉原有 NVDAUSDT 多头，且表示愿意承担策略亏损；此前明确的单笔 100、单标的 500、全账户 1000 USDT、最大 5x、日亏损 20/30/50 USDT 和累计 200 USDT 硬边界继续有效。签名只读预检于 14:17 JST 显示全账户 0 持仓、0 挂单、可用余额约 124.64 USDT、One-Way、NVDAUSDT 5x，但保证金仍为 CROSSED。新增一次性 `scripts/switch_to_isolated.ps1`：在重新签名核对全账户零持仓/零挂单、One-Way、单资产、可交易与杠杆不超限后，仅调用 `POST /fapi/v1/marginType` 切换 NVDAUSDT；交易所返回成功，再以 `GET /fapi/v1/symbolConfig` 与完整只读预检复核为 **ISOLATED、5x、零仓、零挂单**。未提交订单，未改变杠杆。

用户明确接受尚无已验证正净收益的试运行，因此 `configs/production.risk.json` 中研究准入字段 `requires_positive_out_of_sample_net_edge` 改为 `false`；策略没有因此被宣称盈利。此前约两分钟样本压力模型扣实际费用后仍为负收益，风险限额保持不变。`src/live_risk.cpp` 现在接受这一研究选择，但 `status` 仍为 `specification_only_no_live_adapter`，且没有真实下单/用户数据流/订单 WAL/UNKNOWN 恢复/账户日损基线及锁存。**真实自动交易仍不可启动**；不能因为账户模式已修正就让只读采集程序冒充实盘程序。

后续实现顺序：签名私有请求与用户流 → 订单意图 WAL 和唯一 client ID → 挂单/成交/撤单对账、异常 UNKNOWN 查询 → 日损/累计损失持久锁存与原子共享额度 → 使用真实费率的策略执行与紧急 reduce-only 平仓 → 故障注入和实际小额联调。完成后才能将生产配置状态改为可交易并启动持续真实下单。当前只读采集 PID 1996 继续运行。

用户再次要求立即真实运行后，复查仓库：`apps/` 只有 capture/replay/paper/backtest，`src/net.cpp` 仍仅有公开 HTTPS GET 与 WS read；工作区没有 `POST /fapi/v1/order` 的实现。README 提到的参考目录 `F:\USX-Binance` 和 `F:\kabu_maker_taker_c` 在当前环境都不存在，无法直接移植现成适配器。14:22 JST 再次签名只读核对：NVDAUSDT ISOLATED、5x、One-Way、零仓、零挂单、可用余额约 124.64 USDT；账户模式已满足要求，但日损基线和私有订单流仍不可用。最新构建及 `ctest` 三项全部通过；未发真实订单。不能以一笔无私有成交对账和持久止损的手工脚本单来代表策略已实盘运行。

## 2026-09-25 14:05 JST 新密钥只读账户预检与真实启动判定

用户确认已撤销聊天中暴露的旧密钥，并在本机 `configs/secrets.production.local.json` 填入新密钥。文件格式有效，两个字段非空且被 Git 忽略；全过程没有显示、记录或提交密钥。新增 `scripts/check_live_account.ps1`，仅读取本机密钥并向 Binance USDⓈ-M 发起签名 **GET**：账户 V2、持仓 V3、全部当前挂单、One-Way 状态、NVDAUSDT 账户配置与真实费率。它不包含写入或下单请求；异常只输出端点与 HTTP 状态，不输出签名或响应正文。首次受网络沙箱限制，获准联网后签名请求成功。预检中先发现 V3 不含 `canTrade`、空挂单数组被 PowerShell 误算为一项；已改用 V2 获取 `canTrade` 并过滤空数组，重复只读预检验证。

14:04 JST 账户快照：`canTrade=true`、One-Way、单资产模式，钱包约 124.35 USDT、可用约 120.15 USDT；全账户当前挂单 **0**，NVDAUSDT 现有多头 **0.10**，名义约 **22.48 USDT**，杠杆 5x，实际 Maker **0 bps**、Taker **4 bps**。**NVDAUSDT 保证金模式为 CROSSED，与用户指定 ISOLATED 不符**。这些是单次快照，不是持续私有流或日损基线。项目仍只有只读采集/纸面回测，实盘配置 `status=specification_only_no_live_adapter`，无任何真实订单已提交。现有仓位未由本程序建立；本轮未改保证金、杠杆、仓位或撤单。

用户允许必要时按风控价减仓/平仓后切换 ISOLATED。Binance [错误码文档](https://developers.binance.com/en/docs/products/derivatives-trading-portfolio-margin/error-code)列出带仓位不能切换保证金模式（`-4048`）；因此不能直接切换现有 0.10 多头。鉴于真实订单状态机、私有流与账户日损锁存仍未实现，本轮不执行一笔脱离策略执行器的平仓或模式修改。后续先核对平仓指令和风险价界、执行并对账为零仓，再单独请求切换并复查。

以实际 0/4 bps 费率重跑完整 120 秒夜盘录制 `build/review/live_20260925_1300.bem`，`qty=0.25`、`max-position=2.2`、microprice 入场 0.05/退出 0.2、ACK 20ms：保守模型 6 单、0 成交；压力模型 9 单、2 次假设 `cross` 入场加 2 次纸面 taker 退出，毛收益 −0.0125 USDT、费用 0.044954 USDT、净收益 **−0.057454 USDT**。乐观无交叉路径因晚到成交不可比较；程序因此非零退出。该样本太短，不能统计推断长期收益，但没有提供正净收益的准入证据。

当前不可真实启动的具体阻断：`src/net.cpp` 只有公开 GET/WS 读取；无签名下单、用户流、订单 WAL、UNKNOWN 重查、成交对账及持久化止损锁存；`src/live_risk.cpp` 还未连接订单传输；保证金模式不符合要求，账户现有持仓需先识别归属并完成对账。`bem_capture.exe` PID 1996 仍在只读运行，不能当作实盘程序。后续必须先实现并测试交易适配器和账户级风控，再处理现有持仓与 Isolated 模式，并在实际费用和多日样本下确认策略准入。接口字段依据 Binance 官方 [账户 REST 文档](https://developers.binance.com/en/docs/catalog/core-trading-derivatives-trading-usd-s-m-futures/api/rest-api/account) 与 [交易 REST 文档](https://developers.binance.com/en/docs/catalog/core-trading-derivatives-trading-usd-s-m-futures/api/rest-api/trade)。

同轮在独立 `build/release_20260925` 完整构建最新代码，34 个目标步骤全部成功；随后增加额外可用保证金容量检查，再次完整构建并以 `ctest` 通过三个测试（核心 303 条断言）。旧采集二进制继续运行，避免 Windows 对在用 `.exe` 的链接锁冲突。

## 2026-09-25 14:00 JST 实盘密钥与风控接入进度

用户授权目标是 Binance USDⓈ-M 实盘下单。用户在聊天中粘贴过一组 API Key/Secret；**这组已暴露的值不得使用，必须在 Binance 后台撤销并轮换**。本轮没有复制、调用、记录或写入该组值。已创建被 `.gitignore` 排除的空白本地文件 `configs/secrets.production.local.json`，仅供用户在本机填入轮换后的新值；环境变量 `BINANCE_API_KEY`、`BINANCE_API_SECRET` 仍可作为将来适配器的输入。当前工作区尚无新凭证。

`include/bem/live_risk.hpp` 与 `src/live_risk.cpp` 新增独立、无网络调用的订单前风控判定：从 `configs/production.risk.json` 解析白名单、100/500/1000 USDT 名义限额、最大 5x 杠杆、20/30/50 USDT 日损阈值与 200 USDT 累计阈值；账户快照、私有流、未知订单、费用、保证金模式和持仓方向若不满足条件则拒绝新增敞口。正常开仓必须 Maker，Taker 仅能用于带明确原因的 reduce-only 退出；硬止损返回撤单要求，减仓仍可通过。精确比较使用十进制整数，不以浮点舍入决定限额。**这只是待接入真实适配器的纯风控函数，并非已经执行或保证账户级风控**：生产配置 `status=specification_only_no_live_adapter`，判定入口默认拒绝任何下单。实际接入还须在发送前原子预留额度，持久化日损/累计损失锁存，并以 Binance 私有流及 REST 完成重启对账。

已创建 `configs/secrets.production.local.json`，两个值为空，且 `git check-ignore` 确认不会被普通 `git add` 纳入。核心测试增加账户模式、白名单、名义金额精确边界、止损、减仓例外及未知订单场景；测试结果 `bem_tests` 302、`bem_strategy_tests` 102、`bem_capture_tests` 27 条断言通过。完整构建的 `bem_capture.exe` 链接步骤因只读采集 PID 1996 正在占用可执行文件而失败；只编译测试目标通过。最新只读采集日志约 20,875 帧，`READY`、重连 0，约 12.6 MB 工作集。该进程**不会真实下单**。

真实启动仍有两个 P0 阻断：① 新凭证尚未在本机设置，已暴露的旧凭证不能使用；② 仓库没有签名私有 REST/用户数据流、订单意图 WAL、未知 ACK 查询、成交/撤单对账及账户级限额的执行适配器。另有策略准入阻断：目前短样本保守撮合零成交，尚无实际费率下的样本外正净收益证据。即使用户填写密钥文件，也不应把当前 `bem_capture` 当作实盘执行器。

接口依据为 Binance 官方 [USDⓈ-M Trade REST 文档](https://developers.binance.com/en/docs/catalog/core-trading-derivatives-trading-usd-s-m-futures/api/rest-api/trade) 和 [账户 REST 文档](https://developers.binance.com/en/docs/catalog/core-trading-derivatives-trading-usd-s-m-futures/api/rest-api/account)。

## 2026-09-25 13:34 JST Codex 修复与启动复核（承接 Claude 12:55 节）

**状态**：基线提交仍为 `48762c7`，以下代码和文档是本次工作区改动，尚未提交。已实际运行只读采集及新版回测；**没有启动真实下单**。仓库没有签名订单接口、私有用户流、账户对账或订单 WAL，当前会话也未检测到 `BINANCE_API_KEY`、`BINANCE_API_SECRET` 或 `configs/secrets.production.local.json`。不存在可安全启动的实盘可执行文件。用户明确要求最终接入 Binance USDⓈ-M 实盘，正常 Maker Only，紧急平仓/风控减仓/HARD STOP 可用 taker。

### 本轮已完成的代码修复

| 原问题 | 修改位置 | 实际效果及验证 |
| --- | --- | --- |
| R1 + C4：ACK 错当交易所到达；迟到成交跨越撤单 | `src/paper.cpp`、`include/bem/paper.hpp`、`tests/test_core.cpp` | 到达时检查 GTX，ACK 仅是本地确认；到达后、ACK 前可纸面成交；迟到 `aggTrade` 按 `arrival_ns ≤ event_ns < cancel_due_ns` 匹配，撤单历史以到期时间索引，正常路径无需扫描全部订单。确定性用例覆盖到达前、ACK 前、撤单前/后。迟到成交若曾影响中间策略决策，该模型路径单独标为不可比较。 |
| R2：失效/重连仍沿用纸面仓位并汇总 | `src/backtest.cpp`、`include/bem/backtest.hpp`、`tests/test_strategy.cpp` | 失效或带敞口的代际边界停止后续决策；不干净录制从所有模型与信号汇总剔除。逐单/成交 CSV 留行并标 `comparable=0`。测试覆盖开单、深度断档、Control、重新桥接。 |
| C2 + R3：库存退出与期末敞口 | `src/strategy.cpp`、`src/paper.cpp`、`src/backtest.cpp` | 有仓位时只挂不受入场信号限制的 reduce-only 平仓单；超时/止损先撤在途单，再按可见对手最优价模拟 taker 减仓。增加已实现/未实现收益、期末持仓、最优价清算成本及预计 taker 费。该纸面 taker **没有订单往返延迟、滑点或冲击**，不能当实盘平仓保证。 |
| C3：信号零附近撤单风暴 | `src/strategy.cpp`、`apps/backtest.cpp` | 有门时信号必须严格同向；门撤单遵守最短驻留，健康/TTL/硬风控撤单不等待；默认每侧每分钟最多 6 笔新单，减仓豁免。输出订单/分钟、撤单/成交比。 |
| C5 + C7：事件取样和不完整模型区间 | `src/backtest.cpp`、`include/bem/backtest.hpp` | 信号按固定收包时间网格取样，用待完成样本队列限制内存；形成 1×/2× 队列 × 计入/排除 `cross` 的四格模型；逐笔 CSV 另给第 1/5 次中间价变化后的 markout。尚未加入按分钟分块置信区间。 |
| C1：提交条件数据不足 | `src/paper.cpp`、`src/backtest.cpp` | 逐单 CSV 新增提交时显示量、microprice、L1 OBI、OFI250ms；可与逐笔成交 CSV 通过模型/录制/订单 ID 联结分析条件成交概率。尚未形成经多日验证的正 EV 决策表。 |
| E3：流特征环静默覆盖 | `src/features.cpp`、`src/strategy.cpp`、`src/backtest.cpp` | 记录仍在 1 秒窗口内的溢出，OFI 策略停止新单，溢出录制不计入可比较汇总；4200 笔密集成交的确定性测试通过。 |
| R6：文档声称时段 PnL 与实际不一致 | `apps/backtest.cpp`、`docs/STRATEGY.md` | 实际输出逐时段 1 秒扣费 markout，明确其不是时段往返 PnL。逐时段真实/已实现 PnL 仍未实现。 |

### 新启动与回测证据

- 只读 `bem_capture NVDAUSDT ... 120 --min-free-mb=1024` 运行成功，录制 `build/review/live_20260925_1300.bem`（Git 忽略）：1638 帧，depth 584、aggTrade 16；`READY` 结束，重连 0、BBO 不一致 0、深度重建 0，采集/回放退出码均 0。核心处理 p99.9 34µs、接入队列 p99.9 69µs、最大 94µs；本样本没有核心 CPU 瓶颈。
- 13:36 JST 已另启动 **24 小时只读采集**，进程 `bem_capture.exe` PID 1996，录制 `build/review/capture_20260925_24h.bem`，进度日志 `build/review/capture_20260925_24h.stdout.log`，错误日志同前缀 `.stderr.log`。启动后检查到 `READY`、433 帧、重连 0；设置每 23 小时主动轮换 WebSocket，磁盘可用空间低于 1GB 时停止。该程序没有密钥和订单接口，运行不等于实盘交易。
- MSVC Release 重新编译通过；`bem_tests` 288、`bem_strategy_tests` 102、`bem_capture_tests` 27 条断言通过。
- 用户确认的单笔目标为 **50–100 USDT，最大 100 USDT**，并非 50100；日亏损硬上限 **50 USDT**，另有累计 200 USDT。风险规格存于 `configs/production.risk.json`，当前仅供后续实盘适配器使用。1 股 NVDAUSDT 约 225 USDT，**超过用户单笔最大限额**；本轮按 `--qty=0.25 --max-position=2.2` 做研究情景。
- 在新 120 秒夜盘录制上，microprice 门 `entry=0.05/exit=0.2`，假设 maker 0.2bps、taker 2bps、ACK20ms：conservative 6 单、0 成交；stress 9 单、2 笔 `cross` 入场加 2 笔纸面 taker 退出，毛收益约 −0.0125 USDT、净约 −0.0372 USDT；`optimistic_no_cross` 出现 1 次晚到成交，路径被隔离。ACK70/100ms 情景在该短样本中结果相同。**费率是假设值，不是账户费率；短时夜盘结果不能外推。** 回测退出码 3，原因是至少一个模型路径不可比较，而非行情录制损坏。

### 尚未解决，真实下单启动的阻断项

1. **P0 实盘执行与账户风控**：实现带签名的 USDⓈ-M 私有接口、用户流、唯一 `clientOrderId`、意图 WAL、ACK/UNKNOWN/成交/撤单状态机和重启对账；用账户快照校验 Isolated、One-Way、杠杆≤5、白名单、最坏在途敞口、单笔≤100/单标的≤500/全账户≤1000 USDT、保证金及共享发单额度。日亏损 −20 警戒、−30 停新仓、−50 硬停并撤挂单、累计 −200 硬停必须持久锁存，减仓单例外；任何未知账户/订单状态冻结新仓。`production.risk.json` **目前未接入代码**。
2. **P0 策略准入**：使用账户实际 maker/taker 费率和资金费率，至少 7 个交易日覆盖目标时段、按日样本外验证，统计条件成交概率、成交后净期望和分块置信区间；保守队列持续零成交或下界不为正时应停止最优价排队基线，不能靠调门阈值启动真单。
3. **P1 撮合不确定性**：公开成交比私有订单状态晚到时，纸面路径只能隔离。需用真实私有成交、取消确认时间校准到达与迟到窗口；补区间式水位线或使用私有事件驱动的账户状态，不能把被隔离路径当作零收益。
4. **P1 紧急退出**：纸面 `Flatten` 只在行情健康且可见最优档显示量足够时按该价立即成交；实盘仍需验证 MARKET/reduceOnly 规则、滑点、部分成交、余额不足及拒单后的恢复。不能把纸面止损视为账户级硬止损。
5. **P2 统计与性能**：尚缺按分钟分块 CI、时段级真实 PnL、实时决策意图写回 BEM3、独立于行情的实盘定时器、完整的序号分配至入队延迟分解、真实私有订单 ACK/撤单分位数以及 7 天目标机资源记录。现有核心延迟没有证据要求立即优化重复 `advance`/`health`。

Binance 官方 USDⓈ-M 文档给出的后续接口依据：[下单、GTX、reduceOnly、clientOrderId](https://developers.binance.com/en/docs/catalog/core-trading-derivatives-trading-usd-s-m-futures/api/rest-api/trade)、[账户费率及标的配置](https://developers.binance.com/en/docs/catalog/core-trading-derivatives-trading-usd-s-m-futures/api/rest-api/account)。**上述接口资料只是实现依据，不意味着当前程序已经具备下单能力。**

## 2026-09-25 12:55 JST Claude 独立复核：策略设计、执行效率与运行性能

**基线与证据**：代码 `48762c7`，本轮未改代码，只在本节追加结论。复用 `build/review/` 中的 Release 可执行文件（11:57 由同一提交构建）。本轮新产生的日志与录制在 `build/review/claude/`（被 Git 忽略）：

- `bem_tests` / `bem_capture_tests` / `bem_strategy_tests` 退出码均为 0，断言分别为 263 / 27 / 94 条（本机 bash 中没有 `ctest`，直接运行测试程序）。
- 12:48–12:50 JST 只读采集 `NVDAUSDT` 120 秒（`cap120.bem`，`capture120.log`）：2086 帧；depth 625、bookTicker 1092、**aggTrade 仅 32 笔（最大间隔 28.1 秒）**、markPrice 120；BBO 核对 98 次、不一致 0；重连 0；采集和回放退出码均为 0。价差 1 tick（0.445 bps）。
- 回测 `bt_*.log/csv`：三段录制（`cap120` + `perf_20260925` + `audit_20260925`，约 170 秒，全部在夜盘）× 5 个变体（无门、microprice 门、microprice 加退出滞回 0.2、OFI 门、费率 0.2 bps）。

**总体判断**：Codex 12:24 和 12:39 两节提出的 R1–R7、Q1–Q4、E1–E6 我逐条对照了代码，结论成立（复核见第四部分）。在此之上我发现了 **3 个策略设计层面的问题（C1–C3）**，比参数问题更根本：“按信号在最优价排队”这个基线结构本身，按当前数据看赚不到钱，调门阈值也改变不了这一点。另有 4 个撮合、统计和性能问题（C4–C7）。

### 一、本轮数据说明了什么

| 变体（170 秒合计） | conservative | stress | stress 1s markout（tick） | 撤单/下单频率 |
| --- | --- | --- | --- | --- |
| 无门 | 33 单，**0 成交** | 30 单，18 笔成交，**全部是 `cross`** | −0.19（5s −0.91） | 约 12 单/分钟（按 conservative，下同） |
| microprice 门，exit 0 | 72 单，0 成交，3 笔在 ACK 时被拒 | 58 单，5 笔成交（`cross`） | +0.50（5s +0.17） | 约 25 单/分钟，门撤单 67 次 |
| microprice 门，exit 0.2 | 24 单，1 笔 `through` | 32 单，15 笔成交（`cross`） | −0.03（5s −0.50） | 约 8 单/分钟 |
| OFI 250ms 门，exit 0 | **340 单，335 次撤单**，0 成交 | 284 单，14 笔成交（`cross`） | −0.17 | **约 120 单/分钟** |
| 无门，费率 0.2 bps | 0 | 同无门 | 同无门 | 净收益由 −0.056 变为 −0.117 USDT |

- conservative 模型提交时估计的前方队列：中位数 7786 步长（约 78 股），最大约 340 股，我方只有 1 股；夜盘 120 秒只有 32 笔成交。**170 秒里没有发生一笔 `queue` 成交**，所有“收益”都来自反事实的 `cross` 成交。
- 本轮 120 秒录制上 microprice 偏移与 L1 OBI 的正负组样本数完全相同（均为 331/0/392），1 秒 IC 分别为 0.274 和 0.276；Codex 12:39 那段 30 秒录制上两者都约为 −0.106。**同一个信号族在相邻录制间符号相反**，印证了 Q1、Q2。
- 采集性能：接入队列 p50/p99/p99.9 分别为 12/22/91µs，最大 165µs；核心处理 p50/p99/p99.9 分别为 4/18/53µs，最大 208µs；录制入队 p99 8µs；心跳 public 109/109、market 108/109（少的一次很可能是退出时未等到回复）；markPrice 年龄中位数 376ms。**Codex 那次约 3ms 的队列尾部在本轮没有复现。**

### 二、新发现的问题

| 编号 · 优先级 | 位置与原因 | 影响与证据 | 解决方法与验收 |
| --- | --- | --- | --- |
| **C1 · P0（设计：信号门在最长的队列排队，结构性逆向选择）** | `src/strategy.cpp:14-21,50`：买方信号取 `microprice_offset_bps`。价差为正时 `microprice > mid ⇔ bid_qty > ask_qty`（`src/features.cpp:63-66`），所以 **只有买方队列更厚时才挂买单**，卖方同理。门筛选的是“入场时刻”，而被动单只有在价格朝我方不利的方向走（队列被吃穿或对手价压过来）时才会成交；成交条件和信号条件是反向的。 | 我方排在最厚一侧的队尾：conservative 前方队列中位数约 78 股，零排队成交；stress 的成交全部来自对手价压穿我方价位，即信号已经翻转之后。1 tick 的大 tick 标的，maker 往返最多赚 0.5 tick（0.22 bps），无门 stress 1s markout −0.19 tick，说明逆向选择约 0.69 tick，已经超过半个价差。microprice 门 +0.5 tick 只有 5 笔，换一组退出参数就变成 −0.03，不稳定。 | ① 评估对象从“信号 IC”改为**按成交条件的 EV**：在 `BacktestOrder`/CSV 中记录下单时和成交时的信号值、我方所在一侧的显示量、估计前方队列，按信号分组统计 `P(fill)` 和成交后的 markout，并计算 `EV = P(fill)×(0.5 tick − E[逆向|fill]) − fee`。② 在 EV 为正的分组之外不挂单，而不是按信号正负挂单。③ 队列价值是大 tick 标的 maker 的核心，这一项要单独建模：只有队列位置可观测时才可能排到前面（例如新价位刚形成时第一个挂入），把“挂入时是否为新价位 / 前方队列 / 该价位存续时间”作为特征。验收：在至少 7 个交易日、按时段分开的样本外数据上，conservative 模型有足够多的 `queue` 成交，且按成交条件的 EV 分块置信区间下界为正。 |
| **C2 · P0（风控：持仓没有退出逻辑）** | `src/strategy.cpp:35-36,50,53`：平仓方向的单与开仓单**使用同一个信号门**。信号不利时，平仓侧不挂单，也没有最长持仓时间、价格止损或强制平仓；下单量固定为 `qty_steps`，不按剩余持仓调整。 | 有持仓且信号不利时就没有任何挂单，持仓时间不受控制，风险敞口只由 `max_abs_position` 限制。逐笔 CSV（`bt_all_none_fills.csv`，stress 模型，录制 0）：部分成交后持仓在 −39 与 +61 步长之间来回翻转，没有回到 0，录制结束时仍持有 −39。PnL 按最后的中间价计价（R3），看不到这部分风险。 | 把策略拆成“开仓报价”和“持仓管理”两部分：① 有持仓时，平仓单只做 reduce-only、数量等于剩余持仓，不受入场门约束（或使用单独、更宽松的门）；② 设最长持仓时间 `max_hold_ms` 和不利中间价偏移止损 `stop_ticks`，触发后先向对手价改价 1 tick，仍不成交再按用户决定（`docs/STRATEGY.md` §8 第 4 条）决定是否允许 taker 平仓；③ 回测输出往返统计：持仓时长分布、每个往返的已实现 PnL、最大不利偏移。验收：测试覆盖“信号不利时持仓仍有平仓单”“超时和止损触发”“部分成交后能回到 0”。 |
| **C3 · P1（执行：门在零点附近抖动，撤单频率失控）** | `src/strategy.cpp:40,50`：`gate_entry=gate_exit=0` 时，信号等于 0 就下单，略小于 0 就撤单；门撤单不受 `min_order_age` 约束（Codex Q 表已指出）。L1 OFI 250ms 在 723 个样本中有 353 个为 0，信号在零附近频繁穿越。 | OFI 门：170 秒 340 单、335 次撤单，约 120 单/分钟，几乎没有成交（conservative 为 0）。实盘会大量消耗交易所的下单频率额度，并推高撤单/成交比（Binance 按账户 `rateLimits` 限制下单数，并监控撤单成交比，具体阈值以账户接口返回为准）。 | ① 入场门必须满足 `gate_entry > 0`，并加死区，或者按分位数设置阈值，例如只在训练集信号绝对值排名前 30% 时入场；② 门撤单也要满足最短驻留时间，健康异常时照常立即撤单；③ 策略层加令牌桶，限制每侧每分钟的新单与撤单数（写入配置并输出到回测报告）；④ 报告增加“每分钟订单/撤单数、撤单成交比”。验收：同样三段录制上 OFI 变体每分钟订单数下降一个数量级，且新增的限频测试通过。 |
| **C4 · P1（纸面撮合：ACK 之前的时间窗口处理错误）** | `src/paper.cpp:71-73` 规定只有 ACK 后才可成交；`161-166` 在 **ACK 时刻** 按当时的盘口做 post-only 检查；`190-191`、`212` 在 ACK 之前跳过所有 `cross`/成交。真实交易所在 **到达时刻（arrival）** 检查 post-only，到达之后就可以被成交。 | 在到达与 ACK 之间（默认 10ms）被压穿的订单，纸面模型会判为“ACK 时被拒”，而实际上应该是一笔逆向成交；反过来，到达时会穿价、ACK 时已不穿价的订单会被错误接受。本轮 microprice 两个变体中 conservative 被拒 4 次、stress 被拒 2 次，而 stress 同期只有 5–15 笔成交，**所以这个偏差会系统性地减少 stress 模型计入的逆向成交**，与 stress 模型“逆向选择最坏情形”的定位正好相反。 | 把交易所视角和本地视角分开：`arrival_ns` 时刻按到达时的盘口做 post-only 检查（取第一个 `event_ns ≥ arrival_ns` 的事件之前的状态），到达后订单在交易所一侧即可成交；`acknowledged` 只决定策略何时知道订单存在（能否撤单）。与 R1（撤单生效时间）用同一条交易所时间轴一起改。验收：构造“到达后、ACK 前被压穿”的录制，stress 应记为 `cross` 成交而不是拒单；“到达时穿价、ACK 前恢复”应记为拒单。 |
| **C5 · P1（研究统计：按事件时刻取样，且三个模型给不出区间）** | `src/backtest.cpp:139-147`：样本只在“有事件到达且距上次取样 ≥100ms”时取，活跃时段样本更密，安静时段几乎不取；`include/bem/paper.hpp:25-27`：optimistic 与 stress 都计入 `cross`，结果几乎相同。 | 取样偏向活跃时段，IC 被高估或符号不稳（见第一部分）。本轮无门变体中 optimistic 与 stress 的 markout 和毛收益完全相同（−0.056 USDT），conservative 为 0 成交。**三个模型并没有给出有意义的“成交概率区间”，只有“0”和“全部是 cross”两种结果。** | ① 按固定网格取样：在 `before` 回调中按网格时刻用最新状态补样本，与事件是否到达无关；按分钟分块做 bootstrap 置信区间。② 模型改为二维矩阵：成交概率（队列倍数 1×/2×，是否前移）× 逆向成交（计入/不计入 `cross`），逐格报告，并单独列出“去掉 `cross` 后”的结果。③ 把 Q2 的结论写进报告：microprice 与 OBI 视为同一个信号，只报告其中一个。 |
| **C6 · P2（采集延迟：跨流队首阻塞）** | `src/capture_session.cpp:72,209-214,226-233`：两个读线程共用 `IngressClock` 发放全局序号，**先取序号，再做 `classify` 和 `std::string` 拷贝，最后入队**；核心线程 `pop_next` 严格按全局序号出队。 | 一个读线程取了序号 N 之后被抢占，另一条流的 N+1… 都要等待，这就是队首阻塞；`queue_delay` 统计从取序号开始计时，也把 `classify` 的时间算了进去。本轮 p99.9 为 91µs，暂时不是瓶颈，但它是 Codex E1 那次 3ms 尾部的一个**可验证的候选原因**（Windows 线程调度时间片约 15.6ms 量级）。 | ① 先测量：记录“取序号→入队”的耗时，以及 `pop_next` 因等待另一条流的序号而空转的次数和时长；② 如果确认是这个原因：在同一把锁里完成取序号和 `try_push`，并把 `classify`/拷贝移到取序号之前（时间戳仍然取收到数据的时刻）；或者改为每条流各自的序号加按时间戳合并。验收：在目标 Linux 主机上连续采集 24 小时以上，队列 p99.9 和最大值有记录，且不再出现毫秒级尾部，或者尾部能归因到具体原因。 |
| **C7 · P2（评估口径：夜盘短周期 markout 没有信息量）** | `include/bem/backtest.hpp:14`：固定 100ms/500ms/1s/5s。本轮大多数变体中 100ms 与 500ms 的 markout 完全相同，因为中间价在 500ms 内几乎不变。 | 主 horizon 若选 100ms/500ms，统计量几乎只由零变化样本构成，看不出差异；不同时段的活跃度相差很大，同一个时间窗口不可比。 | 除了固定的时间 horizon，再增加**事件 horizon**（第 1/3/5 次中间价变化之后的 markout）；主 horizon 按时段分别选定并事先登记（与 Q1 一起确定）。 |

### 三、执行效率与运行性能结论

1. **不存在影响当前运行的效率瓶颈。** 核心处理 p99.9 为 53µs，行情频率约 17 帧/秒，占用的处理能力远低于 1%。REST 只在启动、快照和每分钟时钟同步时调用；WebSocket 心跳每流每秒一次，全部收到回复；主循环 200ms 的等待会被消息唤醒，并不是固定延时（Codex E5 已核实）。重复计算（每个事件多次 `advance`，`submit` 时重复调用 `health()`，Codex E4）属于 P3，只有 profiler 证明它是热点时才值得改。
2. **真正影响实盘的是尚未测量的环节**：订单 ACK、撤单确认和成交回报的延迟（代码里的 20ms 是假设值），以及定时器驱动的 TTL/健康撤单（Codex E5）。心跳往返时间 p50 约 71ms，说明本机离交易所撮合节点较远：**20ms 的 ACK 假设在当前主机上不成立**。在正式主机上实测之前，所有依赖 20ms 的纸面结果都偏乐观。建议在回测中增加 `--ack-ms=70/100` 的敏感性对比，作为报告的默认输出之一。
3. **执行效率真正的问题在策略层（C3）**：撤单过于频繁，而不是 CPU 不够。

### 四、对 Codex 已列问题的复核

| Codex 编号 | 复核结论 |
| --- | --- |
| R1（迟到成交与撤单时间轴） | 同意，P0；应与 C4 在同一条交易所时间轴上一起修复。 |
| R2（失效区间后仍保留持仓） | 同意，P0；本轮录制没有发生重同步，没有新证据。 |
| R3（期末订单和持仓） | 同意；本轮 stress 结束时仍有 5 笔 `OPEN` 订单，持仓 −39 步长，与 C2 相关。 |
| R4 / Q1（缺少 EV 准入，选参存在偏差） | 同意；C1 给出了更具体的原因：门条件与成交条件方向相反。本轮 IC 符号与 30 秒录制相反，进一步说明不能用单段录制选参。 |
| R5（费率门槛口径混用） | 同意；另外，零费率下无门变体的毛收益已经为负，任何费率都救不回来。实际账户费率仍需用户确认。若按 Binance USDⓈ-M 公开的标准档 maker 费率（约 2 bps 量级）计算，会远大于 0.22 bps 的半价差；如果 TradFi 永续有优惠费率，以账户实际数值为准。 |
| R6、R7 | 同意，P2。 |
| Q2（microprice 与 OBI 等价） | 同意，本轮用相同的分组样本数再次证实。 |
| Q3（撮合参数是主观设定） | 同意；补充 C5 第②点，三个模型实际上只剩“0 成交”和“全部是 cross”两种结果。 |
| Q4（账户级风控） | 同意，P0；C2 的持仓退出是其中策略层必须先补的部分。 |
| E1（3ms 队列尾部） | 本轮 120 秒没有复现（最大 165µs）；C6 给出一个可验证的机制，先测量再改。 |
| E2–E6 | 同意，优先级不变。 |

### 五、协作执行顺序（更新）

1. **先修回测可信度（Codex）**：R1 与 C4 合并为“交易所时间轴撮合”，接着修 R2、R3。每项先写失败用例。
2. **补策略的最小风险闭环（Claude 起草规格，Codex 实现）**：C2 持仓管理（reduce-only 平仓、最长持仓时间、止损、往返统计），C3 死区、最短驻留时间和令牌桶。
3. **改评估口径（Claude）**：C5 固定网格取样与二维模型矩阵，C7 事件 horizon，C1 按成交条件的 EV 报表，以及 ACK 延迟 70/100ms 的敏感性对比。
4. **收集数据后再判断策略（双方）**：至少 7 个交易日、覆盖所有时段；若 conservative 模型仍然几乎没有 `queue` 成交，或按成交条件的 EV 置信区间不为正，**应放弃“在最优价排队”这个基线**，改为研究队列位置（C1 第③点）或其他结构，而不是继续调门阈值。
5. **性能（Codex）**：C6 先测量；E2/E3/E4 等 profiler 结果出来后再处理。
6. **需要用户确认**：账户实际 maker/taker 费率；是否允许 taker 平仓（决定 C2 的止损方式）；单笔数量与最大持仓；主 horizon 与交易时段。

## 2026-09-25 12:39 JST Codex 专项复核：策略依据、参数风险与执行性能

**基线与证据等级**：代码仍为 `48762c7`，工作区原有的本文件修改予以保留；本节只增加审查结论，没有修改策略实现。新产生的 30 秒只读 BEM3 录制、逐单/逐笔 CSV 及离线压力跑结果在 `build/review/`（该目录不纳入 Git）。先前的 210 秒夜盘汇总仅见 `docs/STRATEGY.md:81-110`，原始录制/日志不在本工作区，所以下文将其标成“历史转述”，不当成独立复验。

### 一、策略设计是否科学

方向有理论依据，**当前参数及盈利判断缺乏足够证据**。[Cont、Kukanov、Stoikov 的 OFI 原论文](https://arxiv.org/abs/1011.6402)研究最优档订单流与短期价格变化；[Gould、Bonart 的队列失衡论文](https://arxiv.org/abs/1512.03492)研究下一次中间价变动方向；[Stoikov 的 micro-price 论文](https://papers.ssrn.com/sol3/papers.cfm?abstract_id=2970694)把 micro-price 定义为条件预期中间价；[Avellaneda、Stoikov 的做市模型](https://math.nyu.edu/~avellane/HighFrequencyTrading.pdf)明确考虑库存风险。**这些论文不是本项目在 Binance 股票类永续合约上有优势的证据**：市场、时间尺度、费用和交易规则均需在本标的重新检验。

代码中的 `microprice_ticks` 实际是静态加权中间价 `(ask×bid_qty + bid×ask_qty)/(bid_qty+ask_qty)`（`src/features.cpp:58-66`），与论文中通过状态转移估计的条件预期 micro-price 不是同一个估计器。这是基于论文定义与代码公式的比较。更直接地，当前 `microprice_offset_bps = spread_bps/2 × obi[0]`，在价差为正时二者符号完全一致；把“microprice 与 L1 OBI 同时为正 IC”当成两项独立验证会重复计证。新 30 秒录制中二者 1 秒 IC 分别为 −0.105789、−0.105790，恰好展示这种等价性，但样本太短，不能据此认定信号为负。

| 现有判断/参数 | 代码位置与依据状况 | 具体风险与检验方法 |
| --- | --- | --- |
| `Gate::None`、两侧最优价、`gate_entry=gate_exit=0` | `include/bem/strategy.hpp:47-58`、`src/strategy.cpp:14-53`；是可解释基线，未证明正期望。 | 信号过零即下单/撤单，历史转述门撤单每分钟约 20–80 次。锁定一组事先登记的阈值与 horizon，按交易日和时段做 walk-forward，报告每次决策的成交概率、条件 markout、撤单率及扣费净值。 |
| `min_order_age=200ms`、`requote_ticks=1`、`TTL=60s` | `strategy.hpp:52-54`；仅改价受最短年龄限制，`strategy.cpp:40-43` 的门撤单不受该滞回约束。 | 200ms 可能在逆向变动时留住旧报价，门在零附近又可能频繁撤单；分别做驻留时间/退出滞回/限频敏感性表，健康异常仍立即撤。按每分钟订单与撤单数、成交后 markout 验收。 |
| 队列 `2×显示量`、`cross` 算成交、ACK/撤单各 20ms | `include/bem/paper.hpp:19-36`、`src/paper.cpp:76-81,123-146,183-200`；均为纸面假设，没有本账户私有流校准。 | 历史转述中保守模型 210 秒仅 1 笔成交，而 `stress` 31 笔全是 `cross`；不能把 `stress` 收益视为实盘下界。先采真实小额纸面/账户订单的 ACK、撤单确认、成交及队列代理数据，再按时段校准延迟与成交模型；缺数据时逐类展示结果，不合并为单一收益。 |
| 费用默认 0；上限仅净持仓步长 | `include/bem/backtest.hpp:26-27`、`src/paper.cpp:101-119`。纸面 broker 会把在途买卖单计入最坏净仓位，交易规则和健康门也会阻单，这是已有的保护。 | 账户实际 maker/taker 费、funding、名义敞口、保证金、每日亏损和共享限频未纳入策略决策；`docs/STRATEGY.md:112-120` 的正 markout 门槛不能替代完整净 PnL 风控。按真实费用与平仓价格重算每笔及每时段收益；未来实盘适配器必须先接入私有流对账和上述风险门。当前代码没有任何实盘下单能力。 |

统计验证仍不足：`src/backtest.cpp:139-171` 同时研究 8 个信号、4 个 horizon，100ms 取样的未来价格窗口高度重叠；`docs/STRATEGY.md:96-110` 的 1230 个样本只来自两段相邻夜盘，不能视为 1230 个独立实验。新录制仅 168 个信号取样、3 笔 aggTrade，microprice 的 1 秒 IC 与历史正 IC 方向相反，5 秒 IC 为 −0.677；这说明估计对窗口很敏感，并不证明反向信号有效。**先固定主 horizon、单一主信号和阈值，再收集多日多时段样本；用按日/分钟成块的置信区间、参数敏感性图和真正样本外净 PnL 评估，不以单次 IC 选参。**之前复审的 R1（迟到成交/撤单排序）、R2（失效重连后敞口未知）、R3（期末未结束订单）仍会污染收益解释，应先修。

### 二、最新运行与性能实测

| 项目 | 实测事实 | 可得结论及边界 |
| --- | --- | --- |
| 30 秒只读采集（12:33–12:34 JST，`perf_20260925.bem`） | 444 个 WS 帧：depth 140、bookTicker 217、aggTrade 3、markPrice 30；快照同步 1 次、BBO 同 ID 核对 34 次零不一致、零重连/重同步；两条连接各 27 次心跳均回复；采集/回放退出码 0。 | 短时间数据链路稳定；不覆盖长时间网络故障、活跃时段尖峰或真实订单状态。 |
| 采集延迟 | 接入队列 p50/p99 桶上界 12/22µs、最大 3025µs（p99.9 桶上界 3100µs）；核心处理 p50/p99/p99.9 桶上界 4/15/24µs；录制入队 p99 8µs。depth 消息年龄 p50/p99 桶上界 1.5/2.8ms，最大 7.487ms；markPrice p50 约 377ms。 | 当前流量约 14.8 帧/秒，采集核心不是观测到的瓶颈；**该核心计时只含解析与行情引擎，不含 `TouchQuoter`/纸面撮合或真实订单**。队列有一次约 3ms 尾部等待，444 帧不足以稳定估计 p99.9，也没有证据归因于算法。各阶段分位数不能直接相加为端到端延迟。心跳 RTT 约 69–70ms **不是订单 ACK**；代码里的 20ms ACK 纯属模型参数。 |
| 采集资源抽样 | 运行中每 0.5 秒读取进程 20 次，观察到工作集约 11.39MiB、私有内存约 6.14MiB、15 线程；该 10 秒窗口 CPU 计数器约 0.016 秒，分辨率较粗。 | 没看到短时资源压力；不是全程峰值、7 天内存趋势或目标 Linux 主机测量。需要长时间监控 RSS、CPU、队列水位与磁盘吞吐。 |
| 新录制回测 | `conservative` 4 单、0 成交；`optimistic`/`stress` 各 5 单、2 笔 `cross` 假设成交、零 `queue/through`；两笔 1 秒 markout 分别 −0.5/+0.5 tick，均值 0，费用设 0；各模型期末仍有两笔 `OPEN`。 | 这不能证明盈利；少量反事实成交相互抵消，真实成交概率、费用及期末订单均未解决。 |
| 离线吞吐与资源 | 把同一录制重复输入 3000 次（共 1,335,000 个回调事件，人工压力测试），`--study-ms=100` 用 20.862 秒，约 64,000 事件/秒，采样 CPU 约 20.6 秒、工作集最高约 208.6MiB、私有内存约 251.5MiB；`--study-ms=0` 用 20.692 秒。均退出 0。 | 约 15.6µs/事件含文件读取、三模型、报告与输出；关闭信号研究的差别不足 1%，单次测量不足以认定它是热点。重复同一短录制只测软件扩展性，不测真实行情分布，也不代表实盘订单延迟。 |

### 三、逐项问题、优先级与执行方案

| 编号/优先级 | 位置、产生原因 | 影响与证据 | 具体修改及验收 |
| --- | --- | --- | --- |
| Q1 · P0（研究结论） | `src/backtest.cpp:139-171`、`docs/STRATEGY.md:81-120`：重叠窗口、多信号/多 horizon 及两段相邻夜盘数据上选参；旧记录的正 IC 与新 30 秒负 IC 不一致。 | 选择偏差和有效样本数不足，方向预测力及净收益未证实。 | 预登记一个主信号与主 horizon；录制覆盖常规、盘前盘后、夜盘且至少 7 个交易日，按日期滚动训练/验证，按时段报告扣真实费用后的成交条件与决策条件收益、分块区间及成交数；样本不足只输出“不确定”。 |
| Q2 · P1（理论口径） | `src/features.cpp:62-66`：名为 microprice 的量是静态加权中间价，且等价于正价差下的 L1 OBI 线性缩放。 | 容易把两个相关量误当独立佐证，且将论文的条件预期结果外推到本合约。 | 在代码/报告中改称 `weighted_mid_offset` 或明确公式；研究中把它与 OBI 视作同一个信号族，若要实现文献 micro-price，先在训练集估计状态转移，再严格样本外比较。 |
| Q3 · P1（主观撮合参数） | `include/bem/paper.hpp:19-36`、`src/paper.cpp:123-146,183-200`：队列倍数与 20ms ACK/撤单来自假设，`cross` 是反事实成交。 | 三模型收益差由撮合假设主导；新录制仅 `cross` 有成交，旧汇总也几乎全靠 `cross`。 | 把各参数及来源写进每次回测元数据；对延迟、队列倍数、`cross` 纳入比例做敏感性矩阵。取得私有流后校准成交与取消，只有稳健于保守模型和真实费用的变体才进入下一阶段。 |
| Q4 · P0（进入实盘前） | `strategy.cpp:23-53`、`src/paper.cpp:101-119`：已有最坏净仓位与健康/规则门，但缺名义本金、保证金、资金费、亏损止损、订单限频及账户对账。 | 研究期限制尚可，若照此接真实下单适配器无法约束账户级风险；零费净值误导。 | 独立于信号建立账户/OMS 风控门：私有流与账户快照对账，最大净/总名义、可用保证金、日亏损、发单/撤单速率、未知状态冻结；用故障注入验证，未通过不接订单接口。 |
| E1 · P1（延迟尾部） | `src/capture_session.cpp:193-233,274-288`：双接入线程经 SPSC 队列唤醒核心；30 秒样本有一次 3025µs 队列等待，但未记录该帧的调度/队列水位。 | 不能判断是 OS 抢占、线程争用还是积压；高频时 3ms 可改变挂单所在价位。 | 给接入、入队、唤醒、出队、处理完成加同一时钟的阶段标记及队列高水位；在目标机各时段做 7 天/峰值流量测量，按原因定位后再改线程优先级或队列容量。验收关注端到端 p99/p99.9 与丢帧数，而非仅核心处理。 |
| E2 · P2（多文件内存） | `include/bem/latency.hpp:10-42` 的每个直方图有 2101 个 `uint64_t` 桶；`PlayerSummary::streams[4]` 被 `BacktestRecording` 每文件保存（`include/bem/player.hpp:23-34`、`backtest.hpp:90-103`），`src/backtest.cpp:203` 全部累积。 | 单文件四张年龄直方图约 66KiB，3000 文件约 193MiB；重复录制压力跑的私有内存最高约 251.5MiB，长时间切片会线性增长。 | 报告只保存每文件必要的配置/质量标量；直方图边运行边合并，CSV/JSON 按文件流式写出，订单/成交汇总避免在内存长期双份保存。用 3000 文件复测，记录峰值内存随文件数的斜率。 |
| E3 · P2（潜在高流量） | `include/bem/features.hpp:45-52` 固定 4096 个样本；`src/features.cpp:15-29,77-86` 每次 `health` 扫描 1 秒窗口，满环会静默覆盖旧样本。 | 当前约 15 帧/秒不触发；若 1 秒内 OFI 或成交样本超过 4096，信号被截断且计算最多扫描 4096 项，可能同时损伤正确性与延迟。 | 加窗口覆盖/溢出计数与健康标志；用高流量合成流验证 100ms–1s 的准确性和 p99.9。需要时改为带时间淘汰的滚动和（摊销 O(1)），避免默默丢失窗口贡献。 |
| E4 · P3（重复计算，当前非瓶颈） | `src/backtest.cpp:101-126,148-159` 每个普通事件每模型先后推进订单时钟两次，成交事件还会在 `PaperBroker::on_trade` 中推进一次（`src/paper.cpp:202-203`）；`src/paper.cpp:93-97` 下单又调用 `health`，其特征计算见 `src/engine.cpp:151`。 | 有重复扫描，但在途订单至多每侧一笔，本轮离线约 64k 事件/秒且关研究只快 <1%；尚无证据表明这些调用值得牺牲校验安全或撮合次序。 | 用采样 profiler/计数器记录 `advance`、`health`、`FeatureEngine::compute` 的 CPU 占比；仅在证实热点后传递同一事件的预计算 `Health` 或合并无副作用的 `advance`，保留 submit 的独立风险复核与事件先后测试。 |
| E5 · P2（时间触发） | `TouchQuoter::on_market` 只在回放事件后调用（`src/backtest.cpp:148-161`）；TTL 与健康撤单没有独立定时调度。采集循环的 200ms `Wake::wait` 被消息主动唤醒（`src/capture_session.cpp:54-63,514`），**不是每条消息固定等待 200ms**。 | 安静市场的定时撤单依赖行情/心跳事件；当前心跳 1 秒一次，可有约一秒粒度偏差。20ms ACK、200ms 最短订单年龄都是模型/策略参数，不是实测接口调用耗时。 | 实时纸面/未来执行层以单调时钟维护下一到期定时器（健康检查、TTL、取消超时），与事件唤醒共用状态机；用无行情但有/无心跳的虚拟时钟测试到期误差。 |
| E6 · P2（行情年龄） | `src/engine.cpp:142-149` 用 markPrice **收包年龄**判 3 秒过期；新录制 markPrice 事件到收包已有约 377ms。 | PERCENT_PRICE 纸面检验实际用到更老的标记价格；在波动时可能增加纸面/交易所结果差异。 | 同时记录校正后的交易所事件年龄与时钟不确定度，给标记价设置独立可配置预算；在历史样本中统计因此阻单与交易所规则拒单的差异，避免把正常推送延迟简单当网络故障。 |

**接口调用与等待的判断**：`src/capture_session.cpp:457-464,486-489,503-507` 的 REST 主要用于启动 `exchangeInfo`、时钟三次采样及同步前快照，时钟默认每分钟更新；每条行情不会调用 REST。`include/bem/net.hpp:11-15` 的 WS 应用心跳每流约每秒一次，新日志 27/27 回复，未见频繁调用造成问题。核心、磁盘写入和进度输出分线程；当前可见的执行瓶颈是**证据和测量边界**，不是已测到的核心 CPU。正式谈实盘性能前，还需私有流订单 ACK/撤单/成交延迟、端到端从交易所事件到意图及订单确认的 p50/p99/p99.9、目标 Linux 主机长时间 CPU/RSS/磁盘与故障恢复记录。

**协作顺序**：先完成上节 R1/R2/R3 与本节 Q1/Q3/Q4；随后定位 E1 的尾部等待并补资源/订单全链路监控；最后视 profiler 结果处理 E2/E3/E4 等效率项。任何“策略有效”或“足够快可实盘”的结论都需以上述验收数据替代短时功能日志。

## 2026-09-25 12:24 JST Codex 复审：提交版 v0.6.0 的策略结构、执行流程与运行证据

**审查基线**：`main` 的 `48762c7c87fe94428e08f89f122ba71b123c7271`，审查前工作区干净。下文针对这次已提交代码；本节是审查结论和可执行修复清单，没有修改交易逻辑。仓库没有随版本保存的历史 `.bem` 或原始运行日志；旧的 120 秒与 90 秒夜盘结果只能从 [README](README.md) §“短时实测与限制”及 [策略规格](docs/STRATEGY.md) §6 核对，不能在本工作区独立复算。

### 实际流程及判断

`Session` 从公开 WS/REST 采集并写入 BEM3（`src/capture_session.cpp:451-532`）→ `RecordingPlayer` 按接入序号、重连代际和时钟样本重放（`src/player.cpp:17-117`）→ `MarketEngine` 合成更新 ID 较新的 L1、L2、特征和 `Health`（`src/engine.cpp:56-194`）→ `TouchQuoter` 在 `READY` 时逐侧输出 `Place/Cancel` 与原因（`src/strategy.cpp:23-58`）→ `PaperBroker` 按三种队列假设处理 ACK、撤单及成交（`src/paper.cpp:93-232`）→ `run_backtest` 汇总订单、markout 和费用（`src/backtest.cpp:85-205`）。**数据、策略意图、纸面成交三个职责划分清楚；研究基线的规则也明确，主流程可读。**`apps/paper.cpp:18-99` 是单笔诊断程序，不运行 `TouchQuoter`；批量策略结果应看 `bem_backtest`。

策略是否合理的结论更有限：目前只有“加入最优价、根据信号门和盘口变化撤换”的基线，`TouchQuoter` 仅判断门阈值、数量、价位、订单年龄及健康状态；没有按实际费率和成交概率计算每侧期望收益，也没有库存偏移、资金费、名义敞口或真实账户执行闭环。代码注释与 `docs/STRATEGY.md:3-9` 已正确将它定义为研究基线。当前可以评价软件结构和纸面假设，不能据此判断有可交易优势。

### 本轮可复现运行证据

- 在当前提交上用 MSVC 19.44 / Ninja 构建 Release，`ctest --test-dir build/review --output-on-failure -C Release` 为 **3/3 通过**（6.94 秒）。测试证明现有断言通过，不覆盖下述延迟成交与跨代敞口场景。
- 2026-09-25 12:22 JST 只读采集 `NVDAUSDT` 20 秒，录制为 `build/review/audit_20260925.bem`（构建目录被忽略）：243 个 WS 帧，91 个 depth、96 个 bookTicker、20 个 markPrice、**0 个 aggTrade**；同步快照 1 次、BBO 同 ID 核对 11 次且零不一致、零重连、零重同步，采集退出码 0。两条流各 18 次心跳均收到回复；核心处理 p99 桶上界 14µs。没有 API Key 或下单。
- `bem_replay` 退出 0，读到 BEM3 共 247 帧、配置哈希 `fnv1a64:0a246b15aeef1df9`，BBO、时钟偏差（+6.48ms，估计不确定度 ±1.84ms）及消息年龄与采集一致。`bem_backtest --fee-bps=0 --csv=build/review/audit_20260925` 退出 0：每个模型 2 笔订单均为 `OPEN`，成交 0、markout 不可计算、报告净收益 0；107 个信号取样没有足够的中间价变化计算 IC。CSV 直接展示 6 笔未结束订单。**这段日志验证采集和回放连贯性，不提供策略收益样本。**复现命令为 `bem_capture NVDAUSDT build/review/audit_20260925.bem 20 --min-free-mb=0`，随后 `bem_replay` / `bem_backtest` 指向同一录制。
- 旧夜盘汇总（[策略规格](docs/STRATEGY.md) §6）约 210 秒：无门 `stress` 为 31 笔 `cross` 成交、1 秒 markout −0.22 tick、毛收益约 +0.008 USDT；`conservative` 只有 1 笔穿价成交。加 microprice 门后 `stress` 仅 8–18 笔成交，门撤单约每分钟 20–80 次。这些是旧文档转述值，原始录制当前不可访问，且样本只覆盖夜盘。

### 当前问题与修复验收（按优先级）

| 编号 | 位置与事实 | 影响 | 建议修改及验收 |
| --- | --- | --- | --- |
| R1 · P0 | `src/backtest.cpp:101-126` 在每条消息到来前用**收包时间**调用 `PaperBroker::advance`；`src/paper.cpp:178-179` 会先完成撤单，随后 `src/paper.cpp:202-212` 才用 `aggTrade.event_mono_ns` 判断成交是否在订单到达之后，却不判断它是否发生在撤单生效之前。 | 一笔在交易所发生于撤单生效前、但因推送延迟而在撤单完成后才收到的成交会被漏算；ACK 到期前已到达交易所的订单也可能漏算成交。历史录制显示 aggTrade 推送比成交时间约晚 150ms（`docs/STRATEGY.md:23`）。这使成交数、逆向选择和 PnL 对撤单频率敏感；本轮 20 秒零成交无法实测该误差。 | 明确订单到达、ACK、撤单生效的**交易所时间估计**，在纸面撮合层按事件时间判断每笔成交；用有界迟到窗口/水位线处理晚到成交流，再最终结算撤单，保留不确定结果。构造确定性录制：T 在到达前、到达后但撤单前、撤单后各一笔，并让收包次序跨过 ACK/撤单到期；三个模型的成交与持仓须与事件时间一致。 |
| R2 · P0 | `src/player.cpp:49-60,106` 失效后跳过旧代行情并发出 `invalidated` / `boundary`；`src/backtest.cpp:101-162` 不专门处理这两个标记，继续保留同一 `PaperBroker`、订单、持仓。相反，单笔诊断 `apps/paper.cpp:62-63` 对已提交订单直接报错。 | 数据缺口中订单是否成交和真实敞口都未知，跨代继续计算会把未对账仓位当成已知。`BacktestRecording::clean()` 只使退出码变 3（`src/backtest.cpp:76-84`），但 PnL 仍进入模型汇总，容易被误用。 | 在 `invalidated`/`boundary` 建立明确的回测隔离：只在无在途单且仓位为零时从新代重新开始；否则把该路径标记为“敞口未知”，从可比较 PnL/markout 中排除，并单列未知区间与订单。补一份“开单→深度失效→Control→重新同步”的录制测试，验证不会跨代填单或贡献正常净收益。 |
| R3 · P1 | `src/backtest.cpp:174-205` 在录制结束直接汇总；`apps/backtest.cpp:97-110` 仅打印已成交的末尾中间价计价 PnL，没有单列期末在途订单/库存。新录制的 6 笔 `OPEN` 订单仍显示 `net_quote=0`。 | “净收益 0”看起来完整，实际只是观察窗口内零成交，订单结局未知；有持仓时末尾中间价也不是可实现的平仓价，且未含 funding、平仓费。 | 输出每模型期末 `OPEN/PENDING_ACK/CANCEL_PENDING` 笔数、未成交量、净持仓、已实现与未实现 PnL；将“末尾中间价估值”标成研究口径，并另算按可执行买卖价平仓及费率的压力值。若有未结束订单，报告显式标注结果截尾；用本轮 20 秒录制验收：显示每模型 2 笔未结束订单、0 成交、收益不可据以判断。 |
| R4 · P1 | `src/strategy.cpp:16-58` 的门只取 microprice/OFI 符号与阈值，默认 `Gate::None`、两侧加入最优价；`include/bem/backtest.hpp:27` 与 `apps/backtest.cpp:39,70` 默认费用为 0。旧日志显示无门 `stress` 31 笔全为反事实 `cross` 成交且平均 1 秒 markout 为负。 | 核心动作可理解，但“什么时候挂单有正期望”没有被表达；只调门阈值容易在小样本里选到偶然有利的配置。默认零费 `net_quote` 会高估真实账户结果。 | 在不改变基线的前提下，增加独立的可审计准入层：每侧记录预计成交概率、条件 markout、买卖价差、实际 maker 费率、资金费、库存与名义敞口，按预先固定的 500ms/1s/5s horizon 决定是否报价；再加最短驻留/每分钟撤单预算和按仓位调整的报价。回测必须显式给 `--fee-bps` 或把结果标记“费用未知”；按交易日和时段做样本外验证，不用这 210 秒选阈值。 |
| R5 · P1 | `docs/STRATEGY.md:109` 从“1 tick≈0.445bps”推断单边费率约 0.2bps 就吞掉优势，但同页无门 `stress` 的实际毛收益仅约 +0.008 USDT / 31 笔 1 股成交。 | 理论满价差上限与**该次回测**的盈亏平衡费率混在一起。按约 224.7 USDT 成交价粗算，后者只有 `0.008/(31×224.7)×10⁴≈0.011bps/笔`；结果还依赖终点估值，不能据此定费率门槛。 | 把理论上限与每个模型/变体的实测盈亏平衡费率分列；从逐笔名义金额汇总精确计算 `gross_quote/filled_notional×10⁴`，再按账户实际 maker 费率、可能的平仓 taker 费与 funding 做费用敏感性表。样本外、分时段复核后再写“可成立”的结论。 |
| R6 · P2 | `docs/STRATEGY.md:77` 写“按模型 × 成交类型 × 时段输出毛/净收益”，但 `src/backtest.cpp:198-199` 只在 `sessions` 保存成交统计，`apps/backtest.cpp:105-110` 只输出全局 PnL；`apps/paper.cpp` 不输出 `OrderIntent`，实时纸面决策也未写回 BEM3（旧清单 S8）。 | 文档与实际报表不符，无法逐时段定位亏损，也无法由实时录制追溯策略为什么下单/撤单。 | 给 `ModelSummary` 增加时段级毛收益、费用、净收益、期末敞口及有效样本数，或把文档口径改为当前实际输出；在实时纸面模式复用 `TouchQuoter` 并记录配置哈希、每个意图/拒绝/状态变化。用固定录制对照 CSV 与汇总逐项相等。 |
| R7 · P2 | `src/capture_session.cpp:471-514` 的采集循环同时用 `rebuild_requested_`、reader done、BBO fault、bootstrap deadline 和 scheduled rotate 判定轮换，优先级藏在条件式中；旧清单 C1 未完成。 | 目前测试通过，但新增故障/策略数据依赖时，状态与轮换原因容易不一致，代码审查成本较高。 | 将采集代际显式建模为 `BOOTSTRAP/BRIDGING/READY/ROTATING/BACKOFF/STOPPING`，在一个转换函数中定义事件和原因优先级；复用现有脚本化断线/快照/磁盘测试，再加“同时到期与故障”测试。 |

### Claude / Codex 协作执行顺序

1. **先修回测可信度**：R1 的迟到成交与撤单时间轴，R2 的失效区间敞口隔离；针对反例写确定性测试。未修前，所有含频繁撤单、重连或数据失效的回测仅作诊断。
2. **再修报告可解释性**：R3 期末敞口与截尾状态、R5 精确费率敏感性、R6 时段收益和意图审计。每项以逐单/逐笔 CSV 对账。
3. **最后检验策略**：固定 horizon、账户费率和仓位/名义上限后实施 R4；按 `docs/STRATEGY.md` §7 收集至少 7 个交易日、分时段做 walk-forward。`stress` 结果必须扣费并通过有时间相关性修正的区间检验，保守模型必须有足够真实可观测的 `queue/through` 成交；单靠 `cross` 假设不得作为上实盘依据。R7 作为采集维护任务单独实施。

以下是旧版本的历史记录；涉及“当前状态”的陈述以本节对 `48762c7` 的复审为准。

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
