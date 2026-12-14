<#
.SYNOPSIS
    PX-S1UD / Siano RIO WinUSB driver installer & uninstaller for Windows 10/11/Server 2022-2026.
.DESCRIPTION
    Binds Microsoft inbox WinUSB.sys to PX-S1UD (VID_3275&PID_0080) without disabling HVCI (Core Isolation)
    or enabling Windows Test Signing Mode.
    Generates a locally-signed .cat for px_s1ud_winusb.inf (if WDK/SDK tools are available) and installs via pnputil.
.PARAMETER Uninstall
    Remove the installed px_s1ud_winusb driver package and local signing certificate.
.PARAMETER BuildCatalogOnly
    Only build and sign px_s1ud_winusb.cat + export px_s1ud_winusb.cer (for deploying to other PCs without WDK).
#>
[CmdletBinding()]
param(
    [switch]$Uninstall,
    [switch]$BuildCatalogOnly
)

Set-StrictMode -Version Latest
$ErrorActionPreference = "Stop"

$ScriptDir = Split-Path -Parent $MyInvocation.MyCommand.Path
$InfPath   = Join-Path $ScriptDir "px_s1ud_winusb.inf"
$CatPath   = Join-Path $ScriptDir "px_s1ud_winusb.cat"
$CerPath   = Join-Path $ScriptDir "px_s1ud_winusb.cer"
$CertSubject = "CN=PX-S1UD WinUSB Local Driver Signer"

function Test-IsAdmin {
    $id = [Security.Principal.WindowsIdentity]::GetCurrent()
    $principal = New-Object Security.Principal.WindowsPrincipal($id)
    return $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
}

function Find-KitTool([string]$FileName) {
    $kitRoots = @(
        "${env:ProgramFiles(x86)}\Windows Kits\10\bin",
        "${env:ProgramFiles}\Windows Kits\10\bin"
    )
    foreach ($root in $kitRoots) {
        if (-not (Test-Path $root)) { continue }
        $all = Get-ChildItem -Path $root -Filter $FileName -Recurse -ErrorAction SilentlyContinue |
            Where-Object { $_.FullName -notmatch '\\arm(64)?\\' }
        $x64 = $all | Where-Object { $_.FullName -match '\\x64\\' } | Sort-Object FullName -Descending | Select-Object -First 1
        if ($x64) { return $x64.FullName }
        $x86 = $all | Where-Object { $_.FullName -match '\\x86\\' } | Sort-Object FullName -Descending | Select-Object -First 1
        if ($x86) { return $x86.FullName }
    }
    return $null
}

if (-not (Test-IsAdmin)) {
    Write-Error "管理者権限の PowerShell で実行してください (Run PowerShell as Administrator)."
    exit 1
}

if ($Uninstall) {
    Write-Host "=== Uninstalling PX-S1UD WinUSB Driver ===" -ForegroundColor Cyan
    $oemLines = pnputil /enum-drivers | Select-String -Pattern "px_s1ud_winusb\.inf" -Context 2,0
    foreach ($m in $oemLines) {
        $prev = $m.Context.PreContext -join "`n"
        if ($prev -match "(oem\d+\.inf)") {
            $oem = $Matches[1]
            Write-Host "Removing driver package: $oem"
            pnputil /delete-driver $oem /uninstall /force
        }
    }
    foreach ($store in @("Cert:\LocalMachine\My", "Cert:\LocalMachine\Root", "Cert:\LocalMachine\TrustedPublisher")) {
        Get-ChildItem $store | Where-Object { $_.Subject -eq $CertSubject } | ForEach-Object {
            Write-Host "Removing cert $($_.Thumbprint) from $store"
            Remove-Item $_.PSPath -Force
        }
    }
    Write-Host "Uninstall complete." -ForegroundColor Green
    exit 0
}

if (-not (Test-Path $InfPath)) {
    Write-Error "INF not found: $InfPath"
    exit 1
}

Write-Host "=== PX-S1UD WinUSB Driver Setup ===" -ForegroundColor Cyan

# Step 1: Ensure local code signing cert exists
$cert = Get-ChildItem Cert:\LocalMachine\My | Where-Object { $_.Subject -eq $CertSubject } | Select-Object -First 1
if (-not $cert) {
    Write-Host "[1/4] Creating local driver catalog signing certificate..."
    $cert = New-SelfSignedCertificate `
        -Type CodeSigningCert `
        -Subject $CertSubject `
        -CertStoreLocation "Cert:\LocalMachine\My" `
        -KeyAlgorithm RSA `
        -KeyLength 2048 `
        -HashAlgorithm SHA256 `
        -NotAfter (Get-Date).AddYears(10)
} else {
    Write-Host "[1/4] Reusing existing local certificate: $($cert.Thumbprint)"
}

Export-Certificate -Cert $cert -FilePath $CerPath -Force | Out-Null

# Trust cert locally for INF catalog verification (kernel binary is Microsoft-signed WinUSB.sys)
Write-Host "[2/4] Registering local certificate in Root & TrustedPublisher stores..."
Import-Certificate -FilePath $CerPath -CertStoreLocation "Cert:\LocalMachine\Root" | Out-Null
Import-Certificate -FilePath $CerPath -CertStoreLocation "Cert:\LocalMachine\TrustedPublisher" | Out-Null

# Step 2: Build and sign .cat if missing or rebuild requested
$needBuildCat = $BuildCatalogOnly -or (-not (Test-Path $CatPath)) -or ((Get-Item $InfPath).LastWriteTime -gt (Get-Item $CatPath).LastWriteTime)
if ($needBuildCat) {
    $inf2cat = Find-KitTool "inf2cat.exe"
    $signtool = Find-KitTool "signtool.exe"
    if (-not $inf2cat -or -not $signtool) {
        Write-Warning "WDK/SDK の inf2cat.exe または signtool.exe が見つかりませんでした。"
        Write-Warning "代わりに Zadig (https://zadig.akeo.ie/) で 'PX-S1UD Digital TV Tuner' (3275:0080) に WinUSB を割り当ててください。"
        exit 1
    }

    Write-Host "[3/4] Generating px_s1ud_winusb.cat via inf2cat..."
    # Use a clean temp staging directory containing only the INF so inf2cat does not scan unrelated files
    $stage = Join-Path $env:TEMP ("px_s1ud_cat_" + [guid]::NewGuid().ToString("N"))
    New-Item -ItemType Directory -Path $stage -Force | Out-Null
    try {
        Copy-Item $InfPath -Destination $stage
        & $inf2cat "/driver:$stage" "/os:10_X64,10_X86,Server10_X64" /uselocaltime
        if ($LASTEXITCODE -ne 0) {
            throw "inf2cat failed with exit code $LASTEXITCODE"
        }
        $builtCat = Join-Path $stage "px_s1ud_winusb.cat"
        Write-Host "Signing px_s1ud_winusb.cat via signtool..."
        & $signtool sign /v /fd SHA256 /s My /sm /sha1 $cert.Thumbprint $builtCat
        if ($LASTEXITCODE -ne 0) {
            throw "signtool failed with exit code $LASTEXITCODE"
        }
        Copy-Item $builtCat -Destination $CatPath -Force
    } finally {
        Remove-Item $stage -Recurse -Force -ErrorAction SilentlyContinue
    }
} else {
    Write-Host "[3/4] Using existing signed catalog: $CatPath"
}

if ($BuildCatalogOnly) {
    Write-Host "Catalog built and signed: $CatPath" -ForegroundColor Green
    Write-Host "Certificate exported:     $CerPath" -ForegroundColor Green
    exit 0
}

# Step 3: Install driver package into Windows Driver Store and bind to present PX-S1UD devices
Write-Host "[4/4] Installing driver via pnputil..."
pnputil /add-driver $InfPath /install
if ($LASTEXITCODE -ne 0 -and $LASTEXITCODE -ne 259) {
    Write-Warning "pnputil exited with code $LASTEXITCODE. Checking device status..."
}

# If device is still bound to old blocked smsbda driver, explicitly remove old device node and rescan
$devs = Get-PnpDevice -ErrorAction SilentlyContinue | Where-Object { $_.InstanceId -match 'VID_3275&PID_0080|VID_187F&PID_0600|VID_187F&PID_0302' }
foreach ($d in $devs) {
    if ($d.Service -ne "WinUSB") {
        Write-Host "Re-binding $($d.InstanceId) (was Service='$($d.Service)', Status='$($d.Status)') to WinUSB..." -ForegroundColor Yellow
        pnputil /remove-device $d.InstanceId | Out-Null
        Start-Sleep -Milliseconds 500
    }
}
pnputil /scan-devices | Out-Null
Start-Sleep -Seconds 1

Write-Host "`n=== Current PX-S1UD Device Status ===" -ForegroundColor Cyan
Get-PnpDevice -ErrorAction SilentlyContinue |
    Where-Object { $_.InstanceId -match 'VID_3275&PID_0080|VID_187F&PID_0600|VID_187F&PID_0302' } |
    Format-Table FriendlyName, InstanceId, Status, Class, Service -AutoSize

Write-Host "Done! HVCI (Core Isolation) and Secure Boot remain fully enabled." -ForegroundColor Green
