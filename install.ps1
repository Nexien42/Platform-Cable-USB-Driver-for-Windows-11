#Requires -RunAsAdministrator
<#
.SYNOPSIS
  Makes the Xilinx Platform Cable USB (DLC9LP, USB 03FD:000F) work on Windows 11
  builds that no longer load Xilinx's legacy, cross-signed firmware-loader driver
  xusb_xlp.sys (Device Manager code 52 / 39, CodeIntegrity event 3004).

.DESCRIPTION
  1. Compiles XilinxFwLoader.exe (user-mode firmware loader, C#, .NET Framework 4)
     and extracts the cable firmware embedded in Xilinx's xusb_xlp.sys (the
     xusb_xlp.hex in ISE's data folder is a different build that does not work).
  2. Installs both into "C:\Program Files\XilinxFwLoader".
  3. Builds a driver package (driver\xlp_winusb.inf) that binds 03FD:000F to
     Microsoft's in-box WinUSB driver, signs its catalog with a freshly made
     self-signed certificate, trusts that certificate on this PC (Root +
     TrustedPublisher), then deletes the certificate's private key so it can
     never sign anything else.
  4. Installs the driver package (pnputil) and makes sure the cable uses it.
  5. Registers a scheduled task (SYSTEM, from boot, restarted if it stops) that
     runs the loader in --watch mode: Windows notifies it whenever an
     unconfigured cable appears, and it uploads the firmware.
  6. Starts the task (which also configures a cable that is already plugged
     in) and checks that the cable shows up as 03FD:0008, status OK.

  Xilinx's own driver package (xusbdrvr.inf) and windrvr6 are left installed:
  the configured cable (03FD:0008) still uses windrvr6.sys, as ISE/iMPACT expect.
  windrvr6.sys does not load with Memory Integrity on; for that, run
  install-xvc.ps1 afterwards (WinUSB + Xilinx Virtual Cable server).

  Undo everything with uninstall.ps1.
#>
[CmdletBinding()]
param(
    # Optional: firmware to use instead of the image extracted from xusb_xlp.sys.
    [string]$HexFile,
    # Optional: where to extract the firmware from.
    [string]$DriverSys
)

$ErrorActionPreference = 'Stop'
$root       = Split-Path -Parent $MyInvocation.MyCommand.Path
$installDir = Join-Path $env:ProgramFiles 'XilinxFwLoader'
$taskName   = 'Xilinx Platform Cable USB firmware loader'
$certSubject = 'CN=Local WinUSB binding for Xilinx Platform Cable USB (xlp_winusb)'
$infName    = 'xlp_winusb.inf'
$hwIds      = @('USB\VID_03FD&PID_000F&REV_0000', 'USB\VID_03FD&PID_000F')

$logDir = Join-Path $root 'logs'
New-Item -ItemType Directory -Force $logDir | Out-Null
$logFile = Join-Path $logDir ('install-{0:yyyyMMdd-HHmmss}.log' -f (Get-Date))
Start-Transcript -Path $logFile | Out-Null

function Step($text) { Write-Host ''; Write-Host "==> $text" -ForegroundColor Cyan }

function Find-SdkTool($name) {
    $hit = Get-ChildItem 'C:\Program Files (x86)\Windows Kits\10\bin' -Recurse -Filter $name -ErrorAction SilentlyContinue |
        Where-Object { $_.FullName -match '\\x64\\' } | Sort-Object FullName | Select-Object -Last 1
    if (-not $hit) { throw "$name not found (Windows 10/11 SDK required)." }
    $hit.FullName
}

function Get-XlpPackages {
    # Published names (oemNN.inf) of every installed copy of our driver package.
    $out = (pnputil /enum-drivers) -join "`n"
    $blocks = $out -split "(?:\r?\n){2,}"
    foreach ($b in $blocks) {
        if ($b -match "Original Name:\s+$([regex]::Escape($infName))" -and $b -match 'Published Name:\s+(oem\d+\.inf)') { $Matches[1] }
    }
}

$exitCode = 0
try {
    # ------------------------------------------------------------------ prerequisites
    Step 'Checking prerequisites'
    $makecat  = Find-SdkTool 'makecat.exe'
    $signtool = Find-SdkTool 'signtool.exe'
    $csc = Join-Path $env:WINDIR 'Microsoft.NET\Framework64\v4.0.30319\csc.exe'
    if (-not (Test-Path $csc)) { throw "C# compiler not found at $csc" }

    if ($HexFile) {
        if (-not (Test-Path $HexFile)) { throw "firmware file not found: $HexFile" }
    } elseif (-not $DriverSys) {
        # Xilinx's driver files are only needed as the source of the firmware image; they
        # may have been removed for Memory Integrity, so ISE's own copy is searched too.
        $iseRoots = @([Environment]::GetEnvironmentVariable('XILINX', 'Machine'), [Environment]::GetEnvironmentVariable('XILINX', 'User'),
                      $env:XILINX, 'C:\Xilinx\14.7\ISE_DS\ISE') | Where-Object { $_ }
        $DriverSys = @(
            (Join-Path $env:SystemRoot 'System32\drivers\xusb_xlp.sys')
            (Get-ChildItem (Join-Path $env:SystemRoot 'System32\DriverStore\FileRepository') -Directory -Filter 'xusbdrvr.inf_*' -ErrorAction SilentlyContinue |
                ForEach-Object { Join-Path $_.FullName 'xusb_xlp.sys' })
            ($iseRoots | ForEach-Object { Join-Path $_.TrimEnd('\') 'bin\nt64\xusb_xlp.sys' })
        ) | Where-Object { Test-Path $_ } | Select-Object -First 1
        if (-not $DriverSys) {
            $installedHex = Join-Path $installDir 'xusb_xlp_win.hex'
            if (Test-Path $installedHex) { $HexFile = Join-Path $env:TEMP 'xusb_xlp_win.hex'; Copy-Item $installedHex $HexFile -Force }
            else { throw 'xusb_xlp.sys (Xilinx cable driver) not found; install the ISE/Vivado cable drivers first, or pass -DriverSys / -HexFile.' }
        }
    }
    Write-Host "makecat : $makecat"
    Write-Host "signtool: $signtool"
    if ($HexFile) { Write-Host "firmware: $HexFile" } else { Write-Host "firmware: extracted from $DriverSys" }

    # ------------------------------------------------------------------ 1. build loader
    Step 'Compiling XilinxFwLoader.exe'
    $build = Join-Path $root 'build'
    New-Item -ItemType Directory -Force $build | Out-Null
    $exe = Join-Path $build 'XilinxFwLoader.exe'
    & $csc /nologo /target:exe /platform:anycpu /optimize+ "/out:$exe" `
        (Join-Path $root 'loader\XilinxFwLoader.cs') (Join-Path $root 'common\WinUsbNative.cs')
    if ($LASTEXITCODE -ne 0) { throw "csc failed ($LASTEXITCODE)" }

    $fw = Join-Path $build 'xusb_xlp_win.hex'
    if ($HexFile) {
        Copy-Item $HexFile $fw -Force
    } else {
        & $exe --extract $DriverSys $fw | Out-Host
        if ($LASTEXITCODE -ne 0) { throw "firmware extraction failed ($LASTEXITCODE)" }
    }

    # ------------------------------------------------------------------ 2. install files
    Step "Installing loader into $installDir"
    New-Item -ItemType Directory -Force $installDir | Out-Null
    if (Get-ScheduledTask -TaskName $taskName -ErrorAction SilentlyContinue) {
        Stop-ScheduledTask -TaskName $taskName -ErrorAction SilentlyContinue
    }
    $exeTarget = Join-Path $installDir 'XilinxFwLoader.exe'
    Get-Process -Name XilinxFwLoader -ErrorAction SilentlyContinue | Where-Object { $_.Path -eq $exeTarget } |
        Stop-Process -Force -ErrorAction SilentlyContinue
    Start-Sleep -Milliseconds 500
    Copy-Item $exe $installDir -Force
    Copy-Item $fw (Join-Path $installDir 'xusb_xlp_win.hex') -Force
    Remove-Item (Join-Path $installDir 'xusb_xlp.hex') -ErrorAction SilentlyContinue   # from an earlier install
    Get-ChildItem $installDir | Format-Table Name, Length -AutoSize | Out-String | Write-Host

    # ------------------------------------------------------------------ 3. driver package
    Step 'Removing any previous copy of the WinUSB binding'
    foreach ($oem in Get-XlpPackages) {
        Write-Host "  pnputil /delete-driver $oem /uninstall /force"
        pnputil /delete-driver $oem /uninstall /force | Out-Host
    }
    foreach ($store in 'Root', 'TrustedPublisher', 'My') {
        Get-ChildItem "Cert:\LocalMachine\$store" | Where-Object Subject -eq $certSubject | ForEach-Object {
            Write-Host "  removing old certificate $($_.Thumbprint) from LocalMachine\$store"
            Remove-Item $_.PSPath -DeleteKey -ErrorAction SilentlyContinue
            if (Test-Path $_.PSPath) { Remove-Item $_.PSPath }
        }
    }

    Step 'Building and signing the WinUSB driver package'
    $stage = Join-Path $build 'driver'
    if (Test-Path $stage) { Remove-Item $stage -Recurse -Force }
    New-Item -ItemType Directory -Force $stage | Out-Null
    Copy-Item (Join-Path $root "driver\$infName"), (Join-Path $root 'driver\xlp_winusb.cdf') $stage
    Push-Location $stage
    try {
        & $makecat -v xlp_winusb.cdf | Out-Host
        if ($LASTEXITCODE -ne 0) { throw "makecat failed ($LASTEXITCODE)" }
    } finally { Pop-Location }

    $cert = New-SelfSignedCertificate -Type CodeSigningCert -Subject $certSubject `
        -CertStoreLocation 'Cert:\LocalMachine\My' -KeyAlgorithm RSA -KeyLength 3072 `
        -HashAlgorithm SHA256 -NotAfter (Get-Date).AddYears(30) -KeyExportPolicy NonExportable
    Write-Host "  signing certificate: $($cert.Thumbprint)"
    $cat = Join-Path $stage 'xlp_winusb.cat'
    & $signtool sign /fd SHA256 /sm /s My /sha1 $cert.Thumbprint $cat | Out-Host
    if ($LASTEXITCODE -ne 0) { throw "signtool sign failed ($LASTEXITCODE)" }

    $cer = Join-Path $stage 'xlp_winusb.cer'
    Export-Certificate -Cert $cert -FilePath $cer | Out-Null
    Import-Certificate -FilePath $cer -CertStoreLocation 'Cert:\LocalMachine\Root' | Out-Null
    Import-Certificate -FilePath $cer -CertStoreLocation 'Cert:\LocalMachine\TrustedPublisher' | Out-Null
    # Delete the private key: the catalog is signed, nothing else ever can be.
    Remove-Item "Cert:\LocalMachine\My\$($cert.Thumbprint)" -DeleteKey
    Write-Host '  certificate trusted (Root, TrustedPublisher); private key deleted.'

    & $signtool verify /pa /v $cat | Select-String 'Issued to|Successfully verified|Error' | Out-Host
    if ($LASTEXITCODE -ne 0) { throw 'catalog signature does not verify' }

    # ------------------------------------------------------------------ 4. install driver
    Step 'Installing the driver package (pnputil)'
    pnputil /add-driver (Join-Path $stage $infName) /install | Out-Host
    $oem = Get-XlpPackages | Select-Object -Last 1
    if (-not $oem) { throw 'driver package did not appear in the driver store' }
    Write-Host "  published as $oem"

    Start-Sleep -Seconds 2
    $cables = Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue | Where-Object InstanceId -like 'USB\VID_03FD&PID_000F\*'
    foreach ($c in $cables) {
        $inf = (Get-PnpDeviceProperty -InstanceId $c.InstanceId -KeyName DEVPKEY_Device_DriverInfPath).Data
        if ($inf -ne $oem) {
            Write-Host "  $($c.InstanceId) still uses $inf; forcing $oem"
            Add-Type -Namespace XlpNative -Name NewDev -MemberDefinition @'
[DllImport("newdev.dll", SetLastError = true, CharSet = CharSet.Unicode)]
public static extern bool UpdateDriverForPlugAndPlayDevices(IntPtr hwnd, string hardwareId, string fullInfPath, uint flags, out bool rebootRequired);
'@ -ErrorAction SilentlyContinue
            $reboot = $false
            $ok = [XlpNative.NewDev]::UpdateDriverForPlugAndPlayDevices([IntPtr]::Zero, $hwIds[0], (Join-Path $env:WINDIR "INF\$oem"), 1, [ref]$reboot)
            if (-not $ok) { throw "UpdateDriverForPlugAndPlayDevices failed: $([ComponentModel.Win32Exception]::new([Runtime.InteropServices.Marshal]::GetLastWin32Error()).Message)" }
        }
    }

    # ------------------------------------------------------------------ 5. scheduled task
    Step "Registering scheduled task '$taskName'"
    $exeInstalled = Join-Path $installDir 'XilinxFwLoader.exe'
    $taskXml = @"
<?xml version="1.0" encoding="UTF-16"?>
<Task version="1.4" xmlns="http://schemas.microsoft.com/windows/2004/02/mit/task">
  <RegistrationInfo>
    <Description>Uploads the firmware into a Xilinx Platform Cable USB (03FD:000F, bound to WinUSB) whenever one is plugged in. Runs XilinxFwLoader.exe --watch from boot. Installed by install.ps1 in $([Security.SecurityElement]::Escape($root)).</Description>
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
      <Arguments>--watch</Arguments>
    </Exec>
  </Actions>
</Task>
"@
    Register-ScheduledTask -TaskName $taskName -Xml $taskXml -Force | Out-Null
    Write-Host '  trigger: boot; runs as SYSTEM; stays running (XilinxFwLoader.exe --watch)'

    # ------------------------------------------------------------------ 6. start the watcher
    Step 'Starting the loader (as SYSTEM)'
    $logLines = 0
    $loaderLog = Join-Path $env:ProgramData 'XilinxFwLoader\loader.log'
    if (Test-Path $loaderLog) { $logLines = (Get-Content $loaderLog).Count }
    $hadUnconfigured = [bool](Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue | Where-Object InstanceId -like 'USB\VID_03FD&PID_000F\*')
    Start-ScheduledTask -TaskName $taskName
    $deadline = (Get-Date).AddSeconds(30)
    do {
        Start-Sleep -Milliseconds 500
        $new = @(if (Test-Path $loaderLog) { Get-Content $loaderLog | Select-Object -Skip $logLines })
        $watching = $new -match 'Watching for unconfigured cables'
        $finished = $new -match 'Done\.|WARNING|FAILED|ERROR'
    } while ((Get-Date) -lt $deadline -and -not ($watching -and (-not $hadUnconfigured -or $finished)))
    Write-Host "  task state: $((Get-ScheduledTask -TaskName $taskName).State)"
    $new | ForEach-Object { Write-Host "  log: $_" }
    $loaderExit = if ($watching) { 0 } else { 1 }
    Start-Sleep -Seconds 3

    Step 'Result'
    Get-PnpDevice -PresentOnly | Where-Object InstanceId -match 'VID_03FD' |
        Format-Table Status, Class, FriendlyName, InstanceId -AutoSize | Out-String | Write-Host
    $configured = Get-PnpDevice -PresentOnly | Where-Object { $_.InstanceId -like 'USB\VID_03FD&PID_0008\*' }
    if ($configured -and ($configured | Where-Object Status -eq 'OK')) {
        Write-Host 'SUCCESS: the cable is configured (03FD:0008) and its driver is running.' -ForegroundColor Green
    } elseif ($loaderExit -eq 0 -and -not (Get-PnpDevice -PresentOnly | Where-Object InstanceId -like 'USB\VID_03FD*')) {
        Write-Host 'Installed. No cable is plugged in right now: plug it in and it will be configured automatically.' -ForegroundColor Yellow
    } else {
        Write-Host 'Installed, but the cable did not come up as 03FD:0008 with status OK. See the log above.' -ForegroundColor Yellow
        $exitCode = 3
    }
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
