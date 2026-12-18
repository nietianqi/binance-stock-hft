# Configure only flat watchlist symbols. Never places, changes or cancels orders.
$ErrorActionPreference = 'Stop'
function Fail([string]$reason) { throw "watchlist configuration: $reason" }

$risk = Get-Content -LiteralPath 'configs/production.risk.json' -Raw | ConvertFrom-Json
if ($risk.status -ne 'live_enabled' -or $risk.venue -ne 'binance_usdm_live' -or
    $risk.margin_mode_required -ne 'ISOLATED' -or [int]$risk.target_leverage -ne 5 -or
    @($risk.symbol_allowlist).Count -lt 2 -or [string]$risk.symbol_allowlist[0] -ne 'NVDAUSDT') {
    Fail 'unexpected live risk configuration'
}
$targets = @($risk.symbol_allowlist | Where-Object { $_ -ne 'NVDAUSDT' } | Select-Object -Unique)
if ($targets.Count -ne @($risk.symbol_allowlist).Count - 1 -or
    @($targets | Where-Object { $_ -notmatch '^[A-Z0-9]+$' }).Count -ne 0) {
    Fail 'invalid or duplicated watchlist symbol'
}

$key = $env:BINANCE_API_KEY
$secret = $env:BINANCE_API_SECRET
if ([string]::IsNullOrWhiteSpace($key) -or [string]::IsNullOrWhiteSpace($secret)) {
    $localSecrets = Get-Content -LiteralPath 'configs/secrets.production.local.json' -Raw | ConvertFrom-Json
    $key = [string]$localSecrets.BINANCE_API_KEY
    $secret = [string]$localSecrets.BINANCE_API_SECRET
}
if ([string]::IsNullOrWhiteSpace($key) -or [string]::IsNullOrWhiteSpace($secret)) {
    Fail 'credentials missing'
}
$base = 'https://fapi.binance.com'
$headers = @{ 'X-MBX-APIKEY' = $key }
try { $clock = Invoke-RestMethod -Method Get -Uri "$base/fapi/v1/time" -TimeoutSec 10 }
catch { Fail 'server time unavailable' }
$offset = [int64]$clock.serverTime - [DateTimeOffset]::UtcNow.ToUnixTimeMilliseconds()
if ([Math]::Abs($offset) -gt 30000) { Fail 'clock offset too large' }

function Signed([string]$method, [string]$path, [string]$parameters = '') {
    $now = [DateTimeOffset]::UtcNow.ToUnixTimeMilliseconds() + $offset
    $payload = if ($parameters) { "$parameters&recvWindow=5000&timestamp=$now" }
               else { "recvWindow=5000&timestamp=$now" }
    $hmac = [System.Security.Cryptography.HMACSHA256]::new(
        [System.Text.Encoding]::UTF8.GetBytes($secret))
    try {
        $digest = $hmac.ComputeHash([System.Text.Encoding]::UTF8.GetBytes($payload))
        $signature = [System.BitConverter]::ToString($digest).Replace('-', '').ToLowerInvariant()
    } finally { $hmac.Dispose() }
    try {
        if ($method -eq 'GET') {
            return Invoke-RestMethod -Method Get -Uri "$base$path`?$payload&signature=$signature" `
                -Headers $headers -TimeoutSec 10
        }
        if ($method -eq 'POST' -and $path -eq '/fapi/v1/marginType') {
            return Invoke-RestMethod -Method Post -Uri "$base$path" `
                -Body "$payload&signature=$signature" -ContentType 'application/x-www-form-urlencoded' `
                -Headers $headers -TimeoutSec 10
        }
        Fail 'request method or path not permitted'
    } catch {
        $status = if ($_.Exception.Response) { [int]$_.Exception.Response.StatusCode } else { 0 }
        Fail "$method $path failed (HTTP $status)"
    }
}

$mode = Signed 'GET' '/fapi/v1/positionSide/dual'
$account = Signed 'GET' '/fapi/v2/account'
if ($mode.dualSidePosition -or !$account.canTrade -or $account.multiAssetsMargin) {
    Fail 'account mode or trading permission mismatch'
}
$results = @()
foreach ($symbol in $targets) {
    $positions = @((Signed 'GET' '/fapi/v3/positionRisk') | Where-Object { $null -ne $_ })
    $orders = @((Signed 'GET' '/fapi/v1/openOrders') | Where-Object { $null -ne $_ })
    if (@($positions | Where-Object { $_.symbol -eq $symbol -and [decimal]$_.positionAmt -ne 0 }).Count -ne 0 -or
        @($orders | Where-Object { $_.symbol -eq $symbol }).Count -ne 0) {
        Fail "$symbol has a position or open order"
    }
    $settings = @((Signed 'GET' '/fapi/v1/symbolConfig' "symbol=$symbol") |
        Where-Object { $null -ne $_ -and $_.symbol -eq $symbol })
    if ($settings.Count -ne 1 -or [int]$settings[0].leverage -ne 5) {
        Fail "$symbol leverage is not 5x"
    }
    $changed = $false
    if ($settings[0].marginType -eq 'CROSSED') {
        $response = Signed 'POST' '/fapi/v1/marginType' "symbol=$symbol&marginType=ISOLATED"
        if ([int]$response.code -ne 200) { Fail "$symbol margin change not confirmed" }
        $changed = $true
    } elseif ($settings[0].marginType -ne 'ISOLATED') {
        Fail "$symbol has an unexpected margin mode"
    }
    $verified = @()
    for ($attempt = 0; $attempt -lt 6; $attempt++) {
        $verified = @((Signed 'GET' '/fapi/v1/symbolConfig' "symbol=$symbol") |
            Where-Object { $null -ne $_ -and $_.symbol -eq $symbol })
        if ($verified.Count -eq 1 -and $verified[0].marginType -eq 'ISOLATED' -and
            [int]$verified[0].leverage -eq 5) { break }
        if ($attempt -lt 5) { Start-Sleep -Milliseconds 300 }
    }
    if ($verified.Count -ne 1 -or $verified[0].marginType -ne 'ISOLATED' -or
        [int]$verified[0].leverage -ne 5) { Fail "$symbol post-change verification failed" }
    $results += [pscustomobject]@{symbol=$symbol;margin_type='ISOLATED';leverage=5;changed=$changed}
}
$results | ConvertTo-Json -Depth 3
