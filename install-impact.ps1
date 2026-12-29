#Requires -RunAsAdministrator
<#
.SYNOPSIS
  Lets ISE 14.7's iMPACT use the Xilinx Platform Cable USB natively with Memory
  Integrity (HVCI) on, without any Xilinx or Jungo kernel driver.

.DESCRIPTION
  iMPACT talks to the cable through Jungo's WinDriver kernel driver (windrvr6.sys), which
  Memory Integrity refuses to load. xpcwd64.dll answers iMPACT's WinDriver calls in user
  mode instead, over Microsoft's WinUSB driver (see wdemu\wdemu.c).

  Needs install.ps1 first (it gives the cable its first firmware through WinUSB).

  1. Makes sure the configured cable (USB 03FD:0008) is bound to WinUSB
     (driver\xpc_winusb.inf; the same binding install-xvc.ps1 uses).
  2. Installs wdemu\bin\xpcwd64.dll, xpcwd-run.exe and xpcwd-runw.exe (built by
     wdemu\build.cmd) into C:\Program Files\XilinxFwLoader, plus a copy of ISE's
     data\xusb_xlp.hex for the XVC server.
  3. Registers the launchers as Image File Execution Options "Debugger" of ISE's 64-bit
     _impact.exe (batch) and _impact4.exe (GUI), limited to those exact files
     (UseFilter + FilterFullPath). Every way of starting 64-bit iMPACT (Start menu, your
     own shortcuts, Project Navigator, impact -batch) then gets the redirection. The
     32-bit iMPACT (bin\nt) is not affected. With -NoIfeo nothing is registered; a Start
     menu shortcut "iMPACT (WinUSB)" is created instead.
  4. Runs "impact -batch" (Identify) to check that the redirection is active and, if a
     cable is plugged in, that it finds the JTAG chain.

  Undo with uninstall-impact.ps1.
#>
[CmdletBinding()]
param(
    [string]$IsePath,
    [switch]$NoIfeo,
    [switch]$SkipTest
)

$ErrorActionPreference = 'Stop'
$root       = Split-Path -Parent $MyInvocation.MyCommand.Path
$installDir = Join-Path $env:ProgramFiles 'XilinxFwLoader'
$loaderTask = 'Xilinx Platform Cable USB firmware loader'
$ifeoRoot   = 'HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion\Image File Execution Options'
$ifeoSub    = 'XilinxPlatformCableWinUSB'
$shortcut   = Join-Path $env:ProgramData 'Microsoft\Windows\Start Menu\Programs\iMPACT (WinUSB).lnk'
. (Join-Path $root 'common\XpcBinding.ps1')

$logDir = Join-Path $root 'logs'
New-Item -ItemType Directory -Force $logDir | Out-Null
$logFile = Join-Path $logDir ('install-impact-{0:yyyyMMdd-HHmmss}.log' -f (Get-Date))
Start-Transcript -Path $logFile | Out-Null

function Step($text) { Write-Host ''; Write-Host "==> $text" -ForegroundColor Cyan }

function Set-Ifeo($image, $fullPath, $debugger, [switch]$Unfiltered) {
    $key = Join-Path $ifeoRoot $image
    if (-not (Test-Path $key)) { New-Item $key | Out-Null }
    if ($Unfiltered) {
        Remove-Item (Join-Path $key $ifeoSub) -Recurse -ErrorAction SilentlyContinue
        Remove-ItemProperty $key -Name UseFilter -ErrorAction SilentlyContinue
        Set-ItemProperty $key -Name Debugger -Value "`"$debugger`""
        Write-Host "  $image -> $debugger (all files named $image)"
        return
    }
    Set-ItemProperty $key -Name UseFilter -Value 1 -Type DWord
    $sub = Join-Path $key $ifeoSub
    if (-not (Test-Path $sub)) { New-Item $sub | Out-Null }
    Set-ItemProperty $sub -Name FilterFullPath -Value $fullPath
    Set-ItemProperty $sub -Name Debugger -Value "`"$debugger`""
    Write-Host "  $fullPath -> $debugger"
}

# Runs "impact -batch" with Identify the normal way (settings64.bat, impact.exe) and
# returns what happened, judged from iMPACT's output and the redirection's log.
function Test-Impact($ise) {
    $tmp = Join-Path $env:TEMP ('xpcwd-test-' + [Guid]::NewGuid().ToString('N').Substring(0, 8))
    New-Item -ItemType Directory $tmp | Out-Null
    try {
        "setMode -bscan`r`nsetCable -port auto`r`nIdentify -inferir`r`ncloseCable`r`nquit" |
            Set-Content -Encoding ascii (Join-Path $tmp 'identify.cmd')
        $settings = Join-Path (Split-Path $ise -Parent) 'settings64.bat'
        $log = Join-Path $tmp 'wdemu.log'
        $bat = Join-Path $tmp 'run.bat'
        @"
@echo off
call "$settings" >nul
set XPCWD_LOG=$log
cd /d "$tmp"
impact -batch identify.cmd
"@ | Set-Content -Encoding ascii $bat
        $p = Start-Process cmd.exe -ArgumentList '/d', '/c', "`"$bat`"" -RedirectStandardOutput (Join-Path $tmp 'out.txt') `
            -RedirectStandardError (Join-Path $tmp 'err.txt') -WindowStyle Hidden -PassThru
        if (-not $p.WaitForExit(180000)) { $p.Kill(); throw 'iMPACT did not finish within 3 minutes' }
        $out = Get-Content (Join-Path $tmp 'out.txt') -ErrorAction SilentlyContinue
        $emu = Get-Content $log -ErrorAction SilentlyContinue
        [pscustomobject]@{
            Redirected = [bool]($emu | Select-String -SimpleMatch '_impact.exe (WinUSB emulation mode')
            Connected  = [bool]($out | Select-String -SimpleMatch 'Cable connection established')
            Devices    = @($out | Select-String "Manufacturer's ID" | ForEach-Object { $_.Line.Trim() })
            Output     = $out
            Log        = $emu
        }
    } finally {
        Remove-Item $tmp -Recurse -Force -ErrorAction SilentlyContinue
    }
}

$exitCode = 0
try {
    # ------------------------------------------------------------------ prerequisites
    Step 'Checking prerequisites'
    if (-not (Test-Path (Join-Path $installDir 'XilinxFwLoader.exe')) -or
        -not (Get-ScheduledTask -TaskName $loaderTask -ErrorAction SilentlyContinue)) {
        throw 'the firmware loader is not installed: run install.ps1 first.'
    }
    $bin = Join-Path $root 'wdemu\bin'
    $files = 'xpcwd64.dll', 'xpcwd-run.exe', 'xpcwd-runw.exe'
    foreach ($f in $files) {
        if (-not (Test-Path (Join-Path $bin $f))) { throw "wdemu\bin\$f is missing: run wdemu\build.cmd first." }
    }
    $ise = Find-Ise $IsePath
    $nt64 = Join-Path $ise 'bin\nt64'
    Write-Host "ISE: $ise"
    $running = Get-Process -Name '_impact', '_impact4', 'impact', 'xpcwd-run', 'xpcwd-runw' -ErrorAction SilentlyContinue
    if ($running) { throw "iMPACT is running ($(($running | ForEach-Object { "$($_.Name) $($_.Id)" }) -join ', ')): close it first." }

    # ------------------------------------------------------------------ 1. WinUSB binding
    Step 'WinUSB binding for the configured cable (03FD:0008)'
    Install-XpcBinding -Root $root -BuildDir (Join-Path $root 'build')

    # ------------------------------------------------------------------ 2. files
    Step "Installing the redirection into $installDir"
    foreach ($f in $files) { Copy-Item (Join-Path $bin $f) $installDir -Force }
    $hex = Join-Path $ise 'data\xusb_xlp.hex'
    if (Test-Path $hex) { Copy-Item $hex (Join-Path $installDir 'xusb_xlp_ise.hex') -Force }
    Get-ChildItem $installDir | Format-Table Name, Length, LastWriteTime -AutoSize | Out-String | Write-Host

    # ------------------------------------------------------------------ 3. IFEO / shortcut
    $run  = Join-Path $installDir 'xpcwd-run.exe'
    $runw = Join-Path $installDir 'xpcwd-runw.exe'
    if ($NoIfeo) {
        Step 'Creating the Start menu shortcut "iMPACT (WinUSB)"'
        $sh = (New-Object -ComObject WScript.Shell).CreateShortcut($shortcut)
        $sh.TargetPath = $runw
        $sh.Arguments = "`"$(Join-Path $nt64 '_impact4.exe')`""
        $sh.WorkingDirectory = [Environment]::GetFolderPath('MyDocuments')
        $sh.IconLocation = "$(Join-Path $nt64 '_impact4.exe'),0"
        $sh.Description = 'iMPACT with the Platform Cable USB on WinUSB (no Jungo driver)'
        $sh.Save()
        Write-Host "  $shortcut"
    } else {
        Step 'Routing 64-bit iMPACT through the launcher (Image File Execution Options)'
        Set-Ifeo '_impact.exe'  (Join-Path $nt64 '_impact.exe')  $run
        Set-Ifeo '_impact4.exe' (Join-Path $nt64 '_impact4.exe') $runw
    }

    # ------------------------------------------------------------------ 4. test
    if ($SkipTest) {
        Write-Host 'Skipping the iMPACT test (-SkipTest).'
    } else {
        Step 'Testing: impact -batch (setCable -port auto, Identify)'
        $t = if ($NoIfeo) { $null } else { Test-Impact $ise }
        if ($t -and -not $t.Redirected) {
            Write-Host '  the path-filtered registration was not applied by Windows; registering by file name instead' -ForegroundColor Yellow
            Set-Ifeo '_impact.exe'  $null $run  -Unfiltered
            Set-Ifeo '_impact4.exe' $null $runw -Unfiltered
            $t = Test-Impact $ise
            if (-not $t.Redirected) {
                $t.Output | Select-Object -Last 30 | ForEach-Object { Write-Host "  | $_" }
                throw 'iMPACT did not start through the launcher'
            }
        }
        if ($t) {
            Write-Host '  redirection active in _impact.exe'
            $t.Log | Where-Object { $_ -match 'cable|firmware|looking for' } | ForEach-Object { Write-Host "  wdemu: $_" }
            if ($t.Connected) {
                Write-Host '  iMPACT: Cable connection established'
                $t.Devices | ForEach-Object { Write-Host "  iMPACT: $_" }
            } elseif (Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue | Where-Object InstanceId -match 'VID_03FD') {
                $t.Output | Select-Object -Last 25 | ForEach-Object { Write-Host "  | $_" }
                throw 'a cable is plugged in, but iMPACT did not connect to it (see above and the log)'
            } else {
                Write-Host '  (no cable plugged in, so no chain test)' -ForegroundColor Yellow
            }
        }
    }

    Step 'Cable state'
    Show-CableState

    Step 'Result'
    Write-Host 'SUCCESS: 64-bit iMPACT now uses the Platform Cable USB over WinUSB.' -ForegroundColor Green
    if ($NoIfeo) { Write-Host "  Start iMPACT with the 'iMPACT (WinUSB)' shortcut." }
    else { Write-Host '  Start iMPACT as usual (Start menu, Project Navigator, impact -batch).' }
    Write-Host '  Log of the redirection: %LOCALAPPDATA%\XilinxFwLoader\wdemu.log'
}
catch {
    Write-Host ''
    Write-Host "INSTALL FAILED: $($_.Exception.Message)" -ForegroundColor Red
    Write-Host $_.ScriptStackTrace
    $exitCode = 1
}
finally {
    Write-Host ''
    Write-Host "Log: $logFile"
    Stop-Transcript | Out-Null
}
exit $exitCode
