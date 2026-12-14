<#
.SYNOPSIS
    Diagnose PX-S1UD connection, driver status, HVCI state, and isdbt_rio.inp firmware presence.
#>
Write-Host "=== PX-S1UD / Siano RIO Device Diagnostics ===" -ForegroundColor Cyan

$devs = Get-PnpDevice -ErrorAction SilentlyContinue | Where-Object {
    $_.InstanceId -match 'VID_3275&PID_0080|VID_187F&PID_0600|VID_187F&PID_0302' -or
    $_.FriendlyName -match 'PX-S1UD|Siano'
}

if (-not $devs) {
    Write-Host "No PX-S1UD / Siano RIO USB devices detected." -ForegroundColor Yellow
} else {
    $devs | Format-List FriendlyName, InstanceId, Status, Class, Service, Present
    foreach ($d in $devs) {
        if ($d.Service -eq "WinUSB" -and $d.Status -eq "OK") {
            Write-Host "[OK] $($d.InstanceId) is bound to WinUSB and ready." -ForegroundColor Green
        } else {
            Write-Host "[ACTION NEEDED] $($d.InstanceId) is using Service='$($d.Service)' (Status=$($d.Status)). Run install-winusb.ps1 as Administrator." -ForegroundColor Yellow
        }
    }
}

Write-Host "`n=== Firmware (isdbt_rio.inp) Check ===" -ForegroundColor Cyan
$fwCandidates = @(
    (Join-Path (Split-Path -Parent $PSScriptRoot) "isdbt_rio.inp"),
    "C:\Windows\System32\drivers\isdbt_rio.inp"
)
$foundFw = $false
foreach ($p in $fwCandidates) {
    if (Test-Path $p) {
        $item = Get-Item $p
        $hash = (Get-FileHash $p -Algorithm SHA256).Hash.ToLowerInvariant()
        Write-Host "[OK] Found: $p ($($item.Length) bytes, SHA256=$hash)" -ForegroundColor Green
        $foundFw = $true
    }
}
if (-not $foundFw) {
    Write-Host "[MISSING] isdbt_rio.inp was not found in standard paths." -ForegroundColor Red
}

Write-Host "`n=== Memory Integrity (HVCI) Status ===" -ForegroundColor Cyan
$hvci = Get-ItemProperty -Path "HKLM:\SYSTEM\CurrentControlSet\Control\DeviceGuard\Scenarios\HypervisorEnforcedCodeIntegrity" -Name Enabled -ErrorAction SilentlyContinue
if ($hvci -and $hvci.Enabled -eq 1) {
    Write-Host "HVCI (Core Isolation / Memory Integrity): ENABLED (WinUSB driver is fully compatible)" -ForegroundColor Green
} else {
    Write-Host "HVCI (Core Isolation / Memory Integrity): Not enabled or not configured"
}
