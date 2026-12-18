# Launch the compiled live strategy in the background. Credentials stay in the
# ignored local configuration or process environment; logs contain no API values.
param([ValidateRange(60,86400)][int]$Seconds = 21600)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$exe = Join-Path $root 'build/release_20260925/bem_live.exe'
$state = Join-Path $root 'state'
$logs = Join-Path $state 'logs'
$pidFile = Join-Path $state 'live.pid'
$stopFile = Join-Path $state 'live.stop'
if (!(Test-Path -LiteralPath $exe)) { throw 'Live executable unavailable; build the release first.' }
New-Item -ItemType Directory -Force -Path $logs | Out-Null
if (Test-Path -LiteralPath $pidFile) {
    $oldPid = [int](Get-Content -LiteralPath $pidFile -Raw)
    $old = Get-Process -Id $oldPid -ErrorAction SilentlyContinue
    if ($old -and $old.ProcessName -eq 'bem_live') { throw "Live strategy already running: PID $oldPid" }
}
if (Test-Path -LiteralPath $stopFile) { Remove-Item -LiteralPath $stopFile }
$stamp = Get-Date -Format 'yyyyMMdd_HHmmss'
$stdout = Join-Path $logs "live_$stamp.stdout.log"
$stderr = Join-Path $logs "live_$stamp.stderr.log"
# Some Windows launchers inject both Path and PATH. PowerShell Start-Process
# rejects that duplicated name; normalize it without changing the path value.
$processEnvironment = [System.Environment]::GetEnvironmentVariables()
$pathNames = @($processEnvironment.Keys | Where-Object { $_ -ieq 'PATH' })
if ($pathNames.Count -gt 1) {
    $pathValue = [string]$processEnvironment['Path']
    [System.Environment]::SetEnvironmentVariable('PATH', $null, 'Process')
    [System.Environment]::SetEnvironmentVariable('Path', $pathValue, 'Process')
}
$process = Start-Process -FilePath $exe -ArgumentList @('--confirm-orders', "$Seconds") `
    -WorkingDirectory $root -RedirectStandardOutput $stdout -RedirectStandardError $stderr `
    -WindowStyle Hidden -PassThru
Set-Content -LiteralPath $pidFile -Value $process.Id -Encoding Ascii
Start-Sleep -Seconds 3
$process.Refresh()
if ($process.HasExited) {
    $message = if (Test-Path -LiteralPath $stderr) { (Get-Content -LiteralPath $stderr -Tail 5) -join ' | ' } else { '' }
    throw "Live strategy exited during startup (code $($process.ExitCode)): $message"
}
[pscustomobject]@{ pid=$process.Id; duration_seconds=$Seconds; stdout=$stdout; stderr=$stderr; status='RUNNING' }
