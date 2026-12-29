#Requires -RunAsAdministrator
<#
.SYNOPSIS
  Removes everything install.ps1, install-xvc.ps1 and install-impact.ps1 added: the
  iMPACT redirection (Image File Execution Options entries), the scheduled tasks,
  the WinUSB driver packages for 03FD:000F and 03FD:0008, the self-signed
  certificates, and the installed programs. Xilinx's own drivers are not
  touched (the cable then returns to its previous code 52/39 state on this
  Windows build). If Xilinx's xusbdrvr.inf was removed to allow Memory Integrity,
  the cable is left without a driver until it is reinstalled (pnputil /add-driver).
#>
$ErrorActionPreference = 'Continue'

# iMPACT redirection first (it checks whether the XVC server still needs the binding),
# then the XVC server, which then also removes the 03FD:0008 binding.
$impactUninstall = Join-Path $PSScriptRoot 'uninstall-impact.ps1'
if (Test-Path $impactUninstall) {
    & $impactUninstall
    if ($LASTEXITCODE -eq 1) { Write-Host 'Stopped: close iMPACT and run uninstall.ps1 again.' -ForegroundColor Red; exit 1 }
}
$xvcUninstall = Join-Path $PSScriptRoot 'uninstall-xvc.ps1'
if (Test-Path $xvcUninstall) { & $xvcUninstall }

$taskName    = 'Xilinx Platform Cable USB firmware loader'
$certSubject = 'CN=Local WinUSB binding for Xilinx Platform Cable USB (xlp_winusb)'
$installDir  = Join-Path $env:ProgramFiles 'XilinxFwLoader'

Write-Host '==> Scheduled task'
if (Get-ScheduledTask -TaskName $taskName -ErrorAction SilentlyContinue) {
    Stop-ScheduledTask -TaskName $taskName -ErrorAction SilentlyContinue
    Unregister-ScheduledTask -TaskName $taskName -Confirm:$false
    Write-Host "  removed '$taskName'"
}
$loaderExe = Join-Path $installDir 'XilinxFwLoader.exe'
Get-Process -Name XilinxFwLoader -ErrorAction SilentlyContinue | Where-Object { $_.Path -eq $loaderExe } |
    Stop-Process -Force -ErrorAction SilentlyContinue
Start-Sleep -Milliseconds 500

Write-Host '==> Driver package'
$out = (pnputil /enum-drivers) -join "`n"
foreach ($b in ($out -split "(?:\r?\n){2,}")) {
    if ($b -match 'Original Name:\s+xlp_winusb\.inf' -and $b -match 'Published Name:\s+(oem\d+\.inf)') {
        pnputil /delete-driver $Matches[1] /uninstall /force | Out-Host
    }
}

Write-Host '==> Certificates'
foreach ($store in 'Root', 'TrustedPublisher', 'My') {
    Get-ChildItem "Cert:\LocalMachine\$store" | Where-Object Subject -eq $certSubject | ForEach-Object {
        Remove-Item $_.PSPath
        Write-Host "  removed $($_.Thumbprint) from LocalMachine\$store"
    }
}

Write-Host '==> Files'
if (Test-Path $installDir) { Remove-Item $installDir -Recurse -Force; Write-Host "  removed $installDir" }
$data = Join-Path $env:ProgramData 'XilinxFwLoader'
if (Test-Path $data) { Remove-Item $data -Recurse -Force; Write-Host "  removed $data" }

Write-Host '==> Rescanning devices'
pnputil /scan-devices | Out-Host
Write-Host 'Done.'
