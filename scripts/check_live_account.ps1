# Read-only USD-M account preflight. Never prints credentials, signatures or raw responses.
param([string]$RiskFile = 'configs/production.risk.json',
      [string]$SecretsFile = 'configs/secrets.production.local.json',
      [string[]]$Symbols = @(),
      [switch]$InspectPrecision,
      [ValidateRange(1,1000)][int]$OrderHistoryLimit = 20)
$ErrorActionPreference = 'Stop'

function Fail([string]$message) { throw "preflight: $message" }
$risk = Get-Content -LiteralPath $RiskFile -Raw | ConvertFrom-Json
if ($risk.venue -ne 'binance_usdm_live' -or !$risk.symbol_allowlist -or
    $risk.status -notin @('specification_only_no_live_adapter', 'live_enabled')) {
    Fail 'unexpected production risk configuration'
}
$key = $env:BINANCE_API_KEY
$secret = $env:BINANCE_API_SECRET
if ([string]::IsNullOrWhiteSpace($key) -or [string]::IsNullOrWhiteSpace($secret)) {
    $localSecrets = Get-Content -LiteralPath $SecretsFile -Raw | ConvertFrom-Json
    $key = [string]$localSecrets.BINANCE_API_KEY
    $secret = [string]$localSecrets.BINANCE_API_SECRET
}
if ([string]::IsNullOrWhiteSpace($key) -or [string]::IsNullOrWhiteSpace($secret)) {
    Fail 'credentials missing'
}
$base = 'https://fapi.binance.com'
$headers = @{ 'X-MBX-APIKEY' = $key }
try {
    $clock = Invoke-RestMethod -Method Get -Uri "$base/fapi/v1/time" -TimeoutSec 10
} catch { Fail 'server time request failed' }
$offset = [int64]$clock.serverTime - [DateTimeOffset]::UtcNow.ToUnixTimeMilliseconds()
if ([Math]::Abs($offset) -gt 30000) { Fail 'local clock differs from server by more than 30 seconds' }

function SignedGet([string]$path, [string]$parameters = '') {
    $timestamp = [DateTimeOffset]::UtcNow.ToUnixTimeMilliseconds() + $offset
    $query = if ($parameters) { "$parameters&recvWindow=5000&timestamp=$timestamp" }
             else { "recvWindow=5000&timestamp=$timestamp" }
    $hmac = [System.Security.Cryptography.HMACSHA256]::new(
        [System.Text.Encoding]::UTF8.GetBytes($secret))
    try {
        $digest = $hmac.ComputeHash([System.Text.Encoding]::UTF8.GetBytes($query))
        $signature = [System.BitConverter]::ToString($digest).Replace('-', '').ToLowerInvariant()
    } finally { $hmac.Dispose() }
    try {
        return Invoke-RestMethod -Method Get -Uri "$base$path`?$query&signature=$signature" `
            -Headers $headers -TimeoutSec 10
    } catch {
        $status = if ($_.Exception.Response) { [int]$_.Exception.Response.StatusCode } else { 0 }
        Fail "signed GET $path failed (HTTP $status)"
    }
}

$mode = SignedGet '/fapi/v1/positionSide/dual'
$account = SignedGet '/fapi/v2/account' # V2 exposes canTrade; V3 does not.
$positions = @((SignedGet '/fapi/v3/positionRisk') | Where-Object { $null -ne $_ })
$orders = @((SignedGet '/fapi/v1/openOrders') | Where-Object { $null -ne $_ })
$incomeScale = @()
if ($InspectPrecision) {
    $endMs = [DateTimeOffset]::UtcNow.ToUnixTimeMilliseconds()
    $startMs = [int64]([Math]::Floor($endMs / 86400000) * 86400000)
    $incomeRows = @((SignedGet '/fapi/v1/income' "startTime=$startMs&endTime=$endMs&page=1&limit=1000") |
        Where-Object { $null -ne $_ })
    foreach ($row in $incomeRows) {
        $amount = [string]$row.income
        $incomeScale += [pscustomobject]@{
            income_type = [string]$row.incomeType
            asset = [string]$row.asset
            decimal_places = if ($amount.Contains('.')) { ($amount.Split('.')[1]).Length } else { 0 }
        }
    }
}
$symbolReports = @()
$botOrders = @()
$checkedSymbols = if ($Symbols.Count -gt 0) { @($Symbols | Select-Object -Unique) }
                  else { @($risk.symbol_allowlist) }
foreach ($symbol in $checkedSymbols) {
    if ($symbol -notmatch '^[A-Z0-9]+$') { Fail 'invalid symbol in allowlist' }
    $encoded = [uri]::EscapeDataString($symbol)
    $symbolConfig = @((SignedGet '/fapi/v1/symbolConfig' "symbol=$encoded") |
        Where-Object { $null -ne $_ })
    $fees = SignedGet '/fapi/v1/commissionRate' "symbol=$encoded"
    $history = @((SignedGet '/fapi/v1/allOrders' "symbol=$encoded&limit=$OrderHistoryLimit") |
        Where-Object { $null -ne $_ -and [string]$_.clientOrderId -match '^bem(?:[a-f0-9]+|close[0-9]+)_[0-9]+$' })
    foreach ($item in $history) {
        $botOrders += [pscustomobject]@{
            client_order_id = [string]$item.clientOrderId
            symbol = [string]$item.symbol
            status = [string]$item.status
            side = [string]$item.side
            type = [string]$item.type
            time_in_force = [string]$item.timeInForce
            price = [string]$item.price
            avg_price = [string]$item.avgPrice
            quantity = [string]$item.origQty
            executed_quantity = [string]$item.executedQty
            reduce_only = [bool]$item.reduceOnly
            update_time = [string]$item.updateTime
        }
    }
    $position = @($positions | Where-Object { $_.symbol -eq $symbol })
    $open = @($orders | Where-Object { $_.symbol -eq $symbol })
    $settings = @($symbolConfig | Where-Object { $_.symbol -eq $symbol })
    if ($settings.Count -ne 1) { Fail "missing symbol configuration for $symbol" }
    $symbolReports += [pscustomobject]@{
        symbol = $symbol
        margin_type = [string]$settings[0].marginType
        leverage = [int]$settings[0].leverage
        position_quantity = if ($position.Count -eq 0) { '0' }
                            elseif ($position.Count -eq 1) { [string]$position[0].positionAmt }
                            else { 'unknown' }
        position_notional_usdt = if ($position.Count -eq 0) { '0' }
                                 elseif ($position.Count -eq 1) { [string]$position[0].notional }
                                 else { 'unknown' }
        open_orders = $open.Count
        maker_fee_bps = [decimal]$fees.makerCommissionRate * 10000
        taker_fee_bps = [decimal]$fees.takerCommissionRate * 10000
        mode_ok = ([string]$settings[0].marginType -eq 'ISOLATED' -and
                   [int]$settings[0].leverage -le [int]$risk.max_leverage)
    }
}
[pscustomobject]@{
    checked_utc = [DateTimeOffset]::UtcNow.ToString('o')
    credential_check = 'signed_read_only_success'
    risk_config_live_enabled = ($risk.status -eq 'live_enabled')
    script_places_orders = $false
    one_way = !$mode.dualSidePosition
    can_trade = [bool]$account.canTrade
    multi_assets_margin = [bool]$account.multiAssetsMargin
    total_wallet_balance_usdt = [string]$account.totalWalletBalance
    available_balance_usdt = [string]$account.availableBalance
    total_unrealized_pnl_usdt = [string]$account.totalUnrealizedProfit
    account_open_orders = $orders.Count
    current_open_orders = @($orders | ForEach-Object {
        [pscustomobject]@{
            symbol = [string]$_.symbol
            client_order_id = [string]$_.clientOrderId
            side = [string]$_.side
            price = [string]$_.price
            remaining_quantity = [decimal]$_.origQty - [decimal]$_.executedQty
            reduce_only = [bool]$_.reduceOnly
            time_in_force = [string]$_.timeInForce
        }
    })
    other_open_order_symbols = @($orders | Where-Object { $_.symbol -notin $checkedSymbols } |
        ForEach-Object { $_.symbol } | Sort-Object -Unique)
    positions_returned = $positions.Count
    symbols = $symbolReports
    recent_bot_orders = $botOrders
    income_precision = $incomeScale
} | ConvertTo-Json -Depth 5
