<#
  XpcBinding.ps1 - shared by install-xvc.ps1 / install-impact.ps1 and their uninstallers
  (dot-source it). Manages the WinUSB binding of the configured Platform Cable USB
  (USB 03FD:0008): driver\xpc_winusb.inf, signed with a self-signed certificate that is
  trusted on this PC only (its private key is deleted right after signing).
#>

$script:XpcInf         = 'xpc_winusb.inf'
$script:XpcCertSubject = 'CN=Local WinUSB binding for Xilinx Platform Cable USB (xpc_winusb)'
$script:XpcHwIds       = @('USB\VID_03FD&PID_0008&REV_0000', 'USB\VID_03FD&PID_0008')

function Find-SdkTool($name) {
    $hit = Get-ChildItem 'C:\Program Files (x86)\Windows Kits\10\bin' -Recurse -Filter $name -ErrorAction SilentlyContinue |
        Where-Object { $_.FullName -match '\\x64\\' } | Sort-Object FullName | Select-Object -Last 1
    if (-not $hit) { throw "$name not found (Windows 10/11 SDK required)." }
    $hit.FullName
}

function Get-DriverPackages($original) {
    $out = (pnputil /enum-drivers) -join "`n"
    foreach ($b in ($out -split "(?:\r?\n){2,}")) {
        if ($b -match "Original Name:\s+$([regex]::Escape($original))" -and $b -match 'Published Name:\s+(oem\d+\.inf)') { $Matches[1] }
    }
}

function Test-XpcBinding {
    [bool](Get-DriverPackages $script:XpcInf)
}

function Add-NewDevType {
    Add-Type -Namespace XpcNative -Name NewDev -MemberDefinition @'
[DllImport("newdev.dll", SetLastError = true, CharSet = CharSet.Unicode)]
public static extern bool UpdateDriverForPlugAndPlayDevices(IntPtr hwnd, string hardwareId, string fullInfPath, uint flags, out bool rebootRequired);
'@ -ErrorAction SilentlyContinue
}

# Make every plugged-in 03FD:0008 use the given published INF.
function Set-CableDriver($oem) {
    foreach ($c in Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue | Where-Object InstanceId -like 'USB\VID_03FD&PID_0008\*') {
        $inf = (Get-PnpDeviceProperty -InstanceId $c.InstanceId -KeyName DEVPKEY_Device_DriverInfPath).Data
        if ($inf -eq $oem) { continue }
        Write-Host "  $($c.InstanceId) uses $inf; switching it to $oem"
        Add-NewDevType
        $reboot = $false
        $ok = [XpcNative.NewDev]::UpdateDriverForPlugAndPlayDevices([IntPtr]::Zero, 'USB\VID_03FD&PID_0008', (Join-Path $env:WINDIR "INF\$oem"), 1, [ref]$reboot)
        if (-not $ok) { throw "UpdateDriverForPlugAndPlayDevices failed: $([ComponentModel.Win32Exception]::new([Runtime.InteropServices.Marshal]::GetLastWin32Error()).Message)" }
        Start-Sleep -Seconds 2
    }
}

# Installs the binding unless it is already in the driver store (then it only makes sure a
# plugged-in cable uses it). -Force rebuilds and reinstalls it.
function Install-XpcBinding([string]$Root, [string]$BuildDir, [switch]$Force) {
    $existing = @(Get-DriverPackages $script:XpcInf)
    if ($existing.Count -and -not $Force) {
        Write-Host "  already installed as $($existing[-1])"
        Set-CableDriver $existing[-1]
        return
    }
    $makecat  = Find-SdkTool 'makecat.exe'
    $signtool = Find-SdkTool 'signtool.exe'

    foreach ($oem in $existing) {
        Write-Host "  pnputil /delete-driver $oem /uninstall /force"
        pnputil /delete-driver $oem /uninstall /force | Out-Host
    }
    Remove-XpcCertificates

    $stage = Join-Path $BuildDir 'driver-xpc'
    if (Test-Path $stage) { Remove-Item $stage -Recurse -Force }
    New-Item -ItemType Directory -Force $stage | Out-Null
    Copy-Item (Join-Path $Root "driver\$($script:XpcInf)"), (Join-Path $Root 'driver\xpc_winusb.cdf') $stage
    Push-Location $stage
    try {
        & $makecat -v xpc_winusb.cdf | Out-Host
        if ($LASTEXITCODE -ne 0) { throw "makecat failed ($LASTEXITCODE)" }
    } finally { Pop-Location }

    $cert = New-SelfSignedCertificate -Type CodeSigningCert -Subject $script:XpcCertSubject `
        -CertStoreLocation 'Cert:\LocalMachine\My' -KeyAlgorithm RSA -KeyLength 3072 `
        -HashAlgorithm SHA256 -NotAfter (Get-Date).AddYears(30) -KeyExportPolicy NonExportable
    Write-Host "  signing certificate: $($cert.Thumbprint)"
    $cat = Join-Path $stage 'xpc_winusb.cat'
    & $signtool sign /fd SHA256 /sm /s My /sha1 $cert.Thumbprint $cat | Out-Host
    if ($LASTEXITCODE -ne 0) { throw "signtool sign failed ($LASTEXITCODE)" }
    $cer = Join-Path $stage 'xpc_winusb.cer'
    Export-Certificate -Cert $cert -FilePath $cer | Out-Null
    Import-Certificate -FilePath $cer -CertStoreLocation 'Cert:\LocalMachine\Root' | Out-Null
    Import-Certificate -FilePath $cer -CertStoreLocation 'Cert:\LocalMachine\TrustedPublisher' | Out-Null
    Remove-Item "Cert:\LocalMachine\My\$($cert.Thumbprint)" -DeleteKey
    Write-Host '  certificate trusted (Root, TrustedPublisher); private key deleted.'
    & $signtool verify /pa /v $cat | Select-String 'Issued to|Successfully verified|Error' | Out-Host
    if ($LASTEXITCODE -ne 0) { throw 'catalog signature does not verify' }

    pnputil /add-driver (Join-Path $stage $script:XpcInf) /install | Out-Host
    $oem = Get-DriverPackages $script:XpcInf | Select-Object -Last 1
    if (-not $oem) { throw 'driver package did not appear in the driver store' }
    Write-Host "  published as $oem"
    Start-Sleep -Seconds 2
    Set-CableDriver $oem
}

function Remove-XpcCertificates {
    foreach ($store in 'Root', 'TrustedPublisher', 'My') {
        Get-ChildItem "Cert:\LocalMachine\$store" | Where-Object Subject -eq $script:XpcCertSubject | ForEach-Object {
            Write-Host "  removing certificate $($_.Thumbprint) from LocalMachine\$store"
            Remove-Item $_.PSPath -DeleteKey -ErrorAction SilentlyContinue
            if (Test-Path $_.PSPath) { Remove-Item $_.PSPath }
        }
    }
}

# Removes the binding and gives a plugged-in cable back to Xilinx's windrvr6 package
# (which only works with Memory Integrity off).
function Remove-XpcBinding {
    foreach ($oem in Get-DriverPackages $script:XpcInf) {
        pnputil /delete-driver $oem /uninstall /force | Out-Host
    }
    Remove-XpcCertificates
    pnputil /scan-devices | Out-Null
    Start-Sleep -Seconds 3
    $xilinx = Get-DriverPackages 'xusbdrvr.inf' | Select-Object -Last 1
    if (-not $xilinx) {
        Write-Host "  Xilinx's xusbdrvr.inf is not installed (it blocks Memory Integrity): a plugged-in cable" -ForegroundColor Yellow
        Write-Host '  is left without a driver. Reinstall it (pnputil /add-driver <backup>\xusbdrvr.inf /install, or from ISE) to use the cable natively.' -ForegroundColor Yellow
    }
    if ($xilinx) {
        foreach ($c in Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue | Where-Object InstanceId -like 'USB\VID_03FD&PID_0008\*') {
            $svc = (Get-PnpDeviceProperty -InstanceId $c.InstanceId -KeyName DEVPKEY_Device_Service).Data
            if ($svc -ne 'WinDriver6') {
                Write-Host "  $($c.InstanceId) uses '$svc'; reinstalling Xilinx's $xilinx"
                Add-NewDevType
                $reboot = $false
                [void][XpcNative.NewDev]::UpdateDriverForPlugAndPlayDevices([IntPtr]::Zero, 'USB\VID_03FD&PID_0008',
                    (Join-Path $env:WINDIR "INF\$xilinx"), 1, [ref]$reboot)
                Start-Sleep -Seconds 2
            }
        }
    }
}

function Show-CableState {
    Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue | Where-Object InstanceId -match 'VID_03FD' | ForEach-Object {
        $svc = (Get-PnpDeviceProperty -InstanceId $_.InstanceId -KeyName DEVPKEY_Device_Service).Data
        [pscustomobject]@{ Status = $_.Status; Service = $svc; FriendlyName = $_.FriendlyName; InstanceId = $_.InstanceId }
    } | Format-Table -AutoSize | Out-String | Write-Host
}

# Folder of ISE (…\ISE_DS\ISE): -IsePath, else %XILINX% (machine or user), else the default.
function Find-Ise([string]$IsePath) {
    $candidates = @($IsePath, [Environment]::GetEnvironmentVariable('XILINX', 'Machine'),
                    [Environment]::GetEnvironmentVariable('XILINX', 'User'), $env:XILINX,
                    'C:\Xilinx\14.7\ISE_DS\ISE') | Where-Object { $_ }
    foreach ($c in $candidates) {
        $c = $c.TrimEnd('\', '/')
        if (Test-Path (Join-Path $c 'bin\nt64\_impact.exe')) { return $c }
    }
    throw 'ISE not found: pass -IsePath <...\ISE_DS\ISE> (the folder that contains bin\nt64\_impact.exe).'
}
