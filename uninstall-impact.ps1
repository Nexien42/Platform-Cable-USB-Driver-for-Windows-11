#Requires -RunAsAdministrator
<#
.SYNOPSIS
  Removes what install-impact.ps1 added: the Image File Execution Options entries for
  _impact.exe / _impact4.exe (or the "iMPACT (WinUSB)" shortcut), the redirection files
  in C:\Program Files\XilinxFwLoader and the remembered firmware version of the current
  user. The WinUSB binding of the configured cable (03FD:0008) is removed too, unless the
  XVC server (install-xvc.ps1) still uses it; the cable then goes back to Jungo's
  windrvr6.sys, which only loads with Memory Integrity off.
#>
$ErrorActionPreference = 'Continue'
$root       = Split-Path -Parent $MyInvocation.MyCommand.Path
$installDir = Join-Path $env:ProgramFiles 'XilinxFwLoader'
$ifeoRoot   = 'HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion\Image File Execution Options'
$ifeoSub    = 'XilinxPlatformCableWinUSB'
$shortcut   = Join-Path $env:ProgramData 'Microsoft\Windows\Start Menu\Programs\iMPACT (WinUSB).lnk'
$xvcTask    = 'Xilinx Platform Cable USB XVC server'
. (Join-Path $root 'common\XpcBinding.ps1')

$running = Get-Process -Name '_impact', '_impact4', 'xpcwd-run', 'xpcwd-runw' -ErrorAction SilentlyContinue
if ($running) {
    Write-Host "iMPACT is running ($(($running | ForEach-Object { "$($_.Name) $($_.Id)" }) -join ', ')): close it first." -ForegroundColor Red
    exit 1
}

Write-Host '==> Image File Execution Options'
foreach ($image in '_impact.exe', '_impact4.exe') {
    $key = Join-Path $ifeoRoot $image
    if (-not (Test-Path $key)) { continue }
    if (Test-Path (Join-Path $key $ifeoSub)) {
        Remove-Item (Join-Path $key $ifeoSub) -Recurse
        Write-Host "  removed $image\$ifeoSub"
    }
    $props = Get-ItemProperty $key
    if ($props.Debugger -and $props.Debugger -match 'xpcwd-runw?\.exe') {
        Remove-ItemProperty $key -Name Debugger
        Write-Host "  removed $image Debugger"
    }
    if ($props.UseFilter -and -not (Get-ChildItem $key)) { Remove-ItemProperty $key -Name UseFilter }
    $left = Get-ItemProperty $key | Select-Object * -ExcludeProperty PS*
    if (-not (Get-ChildItem $key) -and -not ($left.PSObject.Properties | Measure-Object).Count) {
        Remove-Item $key
        Write-Host "  removed $image"
    }
}
if (Test-Path $shortcut) { Remove-Item $shortcut -Force; Write-Host "  removed $shortcut" }

Write-Host '==> Files'
foreach ($f in 'xpcwd64.dll', 'xpcwd-run.exe', 'xpcwd-runw.exe') {
    $p = Join-Path $installDir $f
    if (Test-Path $p) { Remove-Item $p -Force; Write-Host "  removed $p" }
}
$xvcInstalled = (Test-Path (Join-Path $installDir 'XilinxXvcServer.exe')) -or
                [bool](Get-ScheduledTask -TaskName $xvcTask -ErrorAction SilentlyContinue)
$hexCopy = Join-Path $installDir 'xusb_xlp_ise.hex'
if (-not $xvcInstalled -and (Test-Path $hexCopy)) { Remove-Item $hexCopy -Force; Write-Host "  removed $hexCopy" }
if (Test-Path 'HKCU:\Software\XilinxFwLoader\wdemu') {
    Remove-Item 'HKCU:\Software\XilinxFwLoader\wdemu' -Recurse
    Write-Host '  removed HKCU\Software\XilinxFwLoader\wdemu'
}

Write-Host '==> WinUSB binding of 03FD:0008'
if ($xvcInstalled) {
    Write-Host '  kept: the XVC server (install-xvc.ps1) still uses it'
} else {
    Remove-XpcBinding
}
Show-CableState
Write-Host 'Done.'
exit 0
