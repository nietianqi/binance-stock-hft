# One-time account configuration change. Never places or cancels orders.
# Fails closed unless the entire futures account is flat and has no open orders.
$ErrorActionPreference = 'Stop'
function Fail([string]$reason) { throw "isolated switch: $reason" }

$risk = Get-Content -LiteralPath 'configs/production.risk.json' -Raw | ConvertFrom-Json
if ($risk.venue -ne 'binance_usdm_live' -or @($risk.symbol_allowlist).Count -ne 1 -or
    [string]$risk.symbol_allowlist[0] -ne 'NVDAUSDT' -or
    $risk.margin_mode_required -ne 'ISOLATED') { Fail 'unexpected risk configuration' }
$key = $env:BINANCE_API_KEY
$secret = $env:BINANCE_API_SECRET
if ([string]::IsNullOrWhiteSpace($key) -or [string]::IsNullOrWhiteSpace($secret)) {
    $s = Get-Content -LiteralPath 'configs/secrets.production.local.json' -Raw | ConvertFrom-Json
    $key = [string]$s.BINANCE_API_KEY
    $secret = [string]$s.BINANCE_API_SECRET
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
$positions = @((Signed 'GET' '/fapi/v3/positionRisk') | Where-Object { $null -ne $_ })
$orders = @((Signed 'GET' '/fapi/v1/openOrders') | Where-Object { $null -ne $_ })
$settings = @((Signed 'GET' '/fapi/v1/symbolConfig' 'symbol=NVDAUSDT') |
    Where-Object { $null -ne $_ -and $_.symbol -eq 'NVDAUSDT' })
if ($mode.dualSidePosition -or !$account.canTrade -or $account.multiAssetsMargin -or
    $positions.Count -ne 0 -or $orders.Count -ne 0 -or $settings.Count -ne 1 -or
    [int]$settings[0].leverage -gt [int]$risk.max_leverage) {
    Fail 'mode, position, open order or leverage precondition failed'
}
if ($settings[0].marginType -eq 'ISOLATED') {
    [pscustomobject]@{symbol='NVDAUSDT';margin_type='ISOLATED';changed=$false} | ConvertTo-Json
    exit 0
}
if ($settings[0].marginType -ne 'CROSSED') { Fail 'unexpected current margin type' }

$response = Signed 'POST' '/fapi/v1/marginType' 'symbol=NVDAUSDT&marginType=ISOLATED'
if ([int]$response.code -ne 200) { Fail 'exchange did not confirm change' }
$verified = @((Signed 'GET' '/fapi/v1/symbolConfig' 'symbol=NVDAUSDT') |
    Where-Object { $null -ne $_ -and $_.symbol -eq 'NVDAUSDT' })
if ($verified.Count -ne 1 -or $verified[0].marginType -ne 'ISOLATED' -or
    [int]$verified[0].leverage -gt [int]$risk.max_leverage) {
    Fail 'post-change verification failed'
}
[pscustomobject]@{symbol='NVDAUSDT';margin_type='ISOLATED';changed=$true;
    leverage=[int]$verified[0].leverage} | ConvertTo-Json
