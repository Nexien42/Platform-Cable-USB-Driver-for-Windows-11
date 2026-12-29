#Requires -RunAsAdministrator
<#
.SYNOPSIS
  Removes what install-xvc.ps1 added: the XVC server task and program and its log.
  The WinUSB binding for 03FD:0008 (and its certificate) is removed too, unless the
  iMPACT redirection (install-impact.ps1) still uses it; the configured cable then goes
  back to Xilinx/Jungo windrvr6.sys, so iMPACT finds it natively again.
  The firmware loader from install.ps1 stays installed.
  Note: windrvr6.sys does not load while Memory Integrity is on.
#>
$ErrorActionPreference = 'Continue'
$root        = Split-Path -Parent $MyInvocation.MyCommand.Path
$taskName    = 'Xilinx Platform Cable USB XVC server'
$installDir  = Join-Path $env:ProgramFiles 'XilinxFwLoader'
$exePath     = Join-Path $installDir 'XilinxXvcServer.exe'
. (Join-Path $root 'common\XpcBinding.ps1')

Write-Host '==> Scheduled task'
if (Get-ScheduledTask -TaskName $taskName -ErrorAction SilentlyContinue) {
    Stop-ScheduledTask -TaskName $taskName -ErrorAction SilentlyContinue
    Unregister-ScheduledTask -TaskName $taskName -Confirm:$false
    Write-Host "  removed '$taskName'"
}
Get-Process -Name XilinxXvcServer -ErrorAction SilentlyContinue | Where-Object { $_.Path -eq $exePath } |
    Stop-Process -Force -ErrorAction SilentlyContinue

Write-Host '==> Files'
Start-Sleep -Milliseconds 500
$impactInstalled = Test-Path (Join-Path $installDir 'xpcwd64.dll')
$remove = @($exePath)
if (-not $impactInstalled) { $remove += Join-Path $installDir 'xusb_xlp_ise.hex' }
foreach ($f in $remove) { if (Test-Path $f) { Remove-Item $f -Force; Write-Host "  removed $f" } }
Get-ChildItem (Join-Path $env:ProgramData 'XilinxFwLoader') -Filter 'xvc.log*' -ErrorAction SilentlyContinue |
    ForEach-Object { Remove-Item $_.FullName -Force; Write-Host "  removed $($_.FullName)" }

Write-Host '==> WinUSB binding of 03FD:0008'
if ($impactInstalled) {
    Write-Host '  kept: the iMPACT redirection (install-impact.ps1) still uses it'
} else {
    Remove-XpcBinding
}
Show-CableState
Write-Host 'Done.'
