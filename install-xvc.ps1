#Requires -RunAsAdministrator
<#
.SYNOPSIS
  Lets the Xilinx Platform Cable USB work with Memory Integrity (HVCI) turned on:
  binds the configured cable (USB 03FD:0008) to Microsoft's WinUSB driver and
  installs a Xilinx Virtual Cable server for iMPACT / ChipScope / Vivado.

.DESCRIPTION
  Needs install.ps1 first (it uploads the cable firmware through WinUSB).

  1. Compiles XilinxXvcServer.exe and installs it next to XilinxFwLoader.exe, with a
     copy of ISE's data\xusb_xlp.hex (the server loads it into the cable when needed).
  2. Builds driver\xpc_winusb.inf into a driver package signed with a fresh
     self-signed certificate (trusted on this PC; its private key is deleted
     after signing), installs it and makes sure the cable uses it instead of
     Xilinx/Jungo windrvr6.sys, which Memory Integrity refuses to load. (Shared with
     install-impact.ps1: if it is already installed it is kept; -Rebind redoes it.)
  3. Registers a scheduled task (SYSTEM, at boot, restarted if it stops) that
     runs the server on 127.0.0.1:2542. The server opens the cable only while
     a client is connected.
  4. Starts the server, checks it answers, and scans the JTAG chain.

  Then in iMPACT: Output > Cable Setup > Open Cable Plug-in:
      xilinx_xvc host=localhost:2542 disableversioncheck=true
  Vivado: open_hw_target -xvc_url localhost:2542

  Undo with uninstall-xvc.ps1.
#>
[CmdletBinding()]
param(
    [string]$IsePath,
    [switch]$Rebind
)

$ErrorActionPreference = 'Stop'
$root        = Split-Path -Parent $MyInvocation.MyCommand.Path
$installDir  = Join-Path $env:ProgramFiles 'XilinxFwLoader'
$taskName    = 'Xilinx Platform Cable USB XVC server'
$loaderTask  = 'Xilinx Platform Cable USB firmware loader'
$port        = 2542
. (Join-Path $root 'common\XpcBinding.ps1')

$logDir = Join-Path $root 'logs'
New-Item -ItemType Directory -Force $logDir | Out-Null
$logFile = Join-Path $logDir ('install-xvc-{0:yyyyMMdd-HHmmss}.log' -f (Get-Date))
Start-Transcript -Path $logFile | Out-Null

function Step($text) { Write-Host ''; Write-Host "==> $text" -ForegroundColor Cyan }

function Stop-XvcServer {
    if (Get-ScheduledTask -TaskName $taskName -ErrorAction SilentlyContinue) {
        Stop-ScheduledTask -TaskName $taskName -ErrorAction SilentlyContinue
    }
    $exePath = Join-Path $installDir 'XilinxXvcServer.exe'
    Get-Process -Name XilinxXvcServer -ErrorAction SilentlyContinue |
        Where-Object { $_.Path -eq $exePath } | Stop-Process -Force -ErrorAction SilentlyContinue
    Start-Sleep -Milliseconds 500
}

function Test-Xvc {
    # getinfo: plus a 5-bit Test-Logic-Reset shift through the running server.
    $client = New-Object Net.Sockets.TcpClient
    try {
        $client.ReceiveTimeout = 10000
        $client.Connect('127.0.0.1', $port)
        $s = $client.GetStream()
        $q = [Text.Encoding]::ASCII.GetBytes('getinfo:')
        $s.Write($q, 0, $q.Length)
        $buf = New-Object byte[] 64
        $info = ''
        while (-not $info.EndsWith("`n")) {
            $n = $s.Read($buf, 0, $buf.Length)
            if ($n -le 0) { throw 'server closed the connection (see xvc.log)' }
            $info += [Text.Encoding]::ASCII.GetString($buf, 0, $n)
        }
        [byte[]]$shift = [Text.Encoding]::ASCII.GetBytes('shift:') + [BitConverter]::GetBytes([int]5) + [byte[]](0x1F, 0x00)
        $s.Write($shift, 0, $shift.Length)
        $n = $s.Read($buf, 0, 1)
        if ($n -ne 1) { throw 'no reply to shift: (see xvc.log)' }
        return $info.Trim()
    } finally { $client.Close() }
}

$exitCode = 0
try {
    # ------------------------------------------------------------------ prerequisites
    Step 'Checking prerequisites'
    $csc = Join-Path $env:WINDIR 'Microsoft.NET\Framework64\v4.0.30319\csc.exe'
    if (-not (Test-Path $csc)) { throw "C# compiler not found at $csc" }
    if (-not (Test-Path (Join-Path $installDir 'XilinxFwLoader.exe')) -or
        -not (Get-ScheduledTask -TaskName $loaderTask -ErrorAction SilentlyContinue)) {
        throw 'the firmware loader is not installed: run install.ps1 first.'
    }
    $iseHex = $null
    try { $iseHex = Join-Path (Find-Ise $IsePath) 'data\xusb_xlp.hex' } catch { }
    if ($iseHex -and -not (Test-Path $iseHex)) { $iseHex = $null }
    if (-not $iseHex) {
        Write-Host "ISE's data\xusb_xlp.hex not found (-IsePath): the server can then only use a cable that" -ForegroundColor Yellow
        Write-Host 'already runs the operational firmware (e.g. after iMPACT used it).' -ForegroundColor Yellow
    }

    # ------------------------------------------------------------------ 1. build + install server
    Step 'Compiling XilinxXvcServer.exe'
    $build = Join-Path $root 'build'
    New-Item -ItemType Directory -Force $build | Out-Null
    $exe = Join-Path $build 'XilinxXvcServer.exe'
    & $csc /nologo /target:exe /platform:anycpu /optimize+ "/out:$exe" `
        (Join-Path $root 'xvc\XilinxXvcServer.cs') (Join-Path $root 'common\WinUsbNative.cs') (Join-Path $root 'common\Fx2Firmware.cs')
    if ($LASTEXITCODE -ne 0) { throw "csc failed ($LASTEXITCODE)" }

    Step "Installing the server into $installDir"
    Stop-XvcServer
    Copy-Item $exe $installDir -Force
    if ($iseHex) { Copy-Item $iseHex (Join-Path $installDir 'xusb_xlp_ise.hex') -Force }
    Get-ChildItem $installDir | Format-Table Name, Length -AutoSize | Out-String | Write-Host

    # ------------------------------------------------------------------ 2.-3. driver package
    Step 'WinUSB binding for the configured cable (03FD:0008)'
    Install-XpcBinding -Root $root -BuildDir $build -Force:$Rebind

    # ------------------------------------------------------------------ 4. scheduled task
    Step "Registering scheduled task '$taskName'"
    $exeInstalled = Join-Path $installDir 'XilinxXvcServer.exe'
    $taskXml = @"
<?xml version="1.0" encoding="UTF-16"?>
<Task version="1.4" xmlns="http://schemas.microsoft.com/windows/2004/02/mit/task">
  <RegistrationInfo>
    <Description>Xilinx Virtual Cable server on 127.0.0.1:$port for the Xilinx Platform Cable USB (03FD:0008 on WinUSB). Installed by install-xvc.ps1 in $([Security.SecurityElement]::Escape($root)).</Description>
  </RegistrationInfo>
  <Triggers>
    <BootTrigger><Enabled>true</Enabled></BootTrigger>
  </Triggers>
  <Principals>
    <Principal id="Author"><UserId>S-1-5-18</UserId><RunLevel>HighestAvailable</RunLevel></Principal>
  </Principals>
  <Settings>
    <MultipleInstancesPolicy>IgnoreNew</MultipleInstancesPolicy>
    <DisallowStartIfOnBatteries>false</DisallowStartIfOnBatteries>
    <StopIfGoingOnBatteries>false</StopIfGoingOnBatteries>
    <AllowHardTerminate>true</AllowHardTerminate>
    <StartWhenAvailable>true</StartWhenAvailable>
    <RunOnlyIfNetworkAvailable>false</RunOnlyIfNetworkAvailable>
    <IdleSettings><StopOnIdleEnd>false</StopOnIdleEnd><RestartOnIdle>false</RestartOnIdle></IdleSettings>
    <AllowStartOnDemand>true</AllowStartOnDemand>
    <Enabled>true</Enabled>
    <Hidden>false</Hidden>
    <RunOnlyIfIdle>false</RunOnlyIfIdle>
    <ExecutionTimeLimit>PT0S</ExecutionTimeLimit>
    <Priority>5</Priority>
    <RestartOnFailure><Interval>PT1M</Interval><Count>999</Count></RestartOnFailure>
  </Settings>
  <Actions Context="Author">
    <Exec>
      <Command>"$exeInstalled"</Command>
      <Arguments>--quiet --port $port</Arguments>
    </Exec>
  </Actions>
</Task>
"@
    Register-ScheduledTask -TaskName $taskName -Xml $taskXml -Force | Out-Null
    Write-Host "  trigger: boot; runs as SYSTEM; listens on 127.0.0.1:$port"

    # ------------------------------------------------------------------ 5. start + test
    Step 'Starting the server'
    $xvcLog = Join-Path $env:ProgramData 'XilinxFwLoader\xvc.log'
    $logLines = 0
    if (Test-Path $xvcLog) { $logLines = (Get-Content $xvcLog).Count }
    Start-ScheduledTask -TaskName $taskName
    $deadline = (Get-Date).AddSeconds(15)
    while (-not (Get-NetTCPConnection -LocalPort $port -State Listen -ErrorAction SilentlyContinue) -and (Get-Date) -lt $deadline) {
        Start-Sleep -Milliseconds 300
    }
    $listening = Get-NetTCPConnection -LocalPort $port -State Listen -ErrorAction SilentlyContinue
    if (-not $listening) { throw "the server is not listening on port $port (task state: $((Get-ScheduledTask -TaskName $taskName).State))" }
    Write-Host "  listening on $($listening.LocalAddress -join ', '):$port"

    Start-Sleep -Seconds 1
    Step 'Cable state'
    Show-CableState

    $configured = Get-PnpDevice -PresentOnly | Where-Object InstanceId -like 'USB\VID_03FD&PID_0008\*'
    if ($configured) {
        Step 'Testing the server (getinfo: and a 5-bit reset shift)'
        Write-Host "  server says: $(Test-Xvc)"
        Step 'Scanning the JTAG chain (XilinxXvcServer.exe --probe)'
        & $exeInstalled --probe | Out-Host
        if ($LASTEXITCODE -ne 0) { throw "probe failed ($LASTEXITCODE)" }
    } else {
        Write-Host 'No configured cable is plugged in right now; skipping the cable tests.' -ForegroundColor Yellow
    }
    if (Test-Path $xvcLog) { Get-Content $xvcLog | Select-Object -Skip $logLines | ForEach-Object { Write-Host "  xvc.log: $_" } }

    Step 'Result'
    Write-Host 'SUCCESS: the XVC server is installed and running.' -ForegroundColor Green
    Write-Host '  iMPACT: Output > Cable Setup > Open Cable Plug-in:'
    Write-Host "          xilinx_xvc host=localhost:$port disableversioncheck=true"
    Write-Host "  Vivado: open_hw_target -xvc_url localhost:$port"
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
