# Request a graceful shutdown. The live executable stops opening positions and
# leaves a fee-aware reduce-only profit exit resting for any remaining position.
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$state = Join-Path $root 'state'
$pidFile = Join-Path $state 'live.pid'
if (!(Test-Path -LiteralPath $pidFile)) { throw 'No recorded live process.' }
$livePid = [int](Get-Content -LiteralPath $pidFile -Raw)
$process = Get-Process -Id $livePid -ErrorAction SilentlyContinue
if (!$process -or $process.ProcessName -ne 'bem_live') { throw 'Recorded live process is not running.' }
Set-Content -LiteralPath (Join-Path $state 'live.stop') -Value 'graceful' -Encoding Ascii
$process.WaitForExit(30000) | Out-Null
$process.Refresh()
[pscustomobject]@{ pid=$livePid; stopped=$process.HasExited; status=if ($process.HasExited) { 'STOPPED' } else { 'SHUTDOWN_PENDING' } }
