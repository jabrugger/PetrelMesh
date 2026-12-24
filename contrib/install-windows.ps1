<#
.SYNOPSIS
    Ready-to-use Windows installer for PetrelMesh (Service + System Tray + Config).
.EXAMPLE
    .\install-windows.ps1
    .\install-windows.ps1 -InstallDir "D:\PetrelMesh" -ServiceName "petrelmesh" -StartService:$false
    .\install-windows.ps1 -Uninstall
#>
[CmdletBinding()]
param(
    [string]$InstallDir = "C:\Program Files\PetrelMesh",
    [string]$SourceDir = "",
    [string]$ServiceName = "petrelmesh",
    [string]$ConfigPath = "",
    [switch]$StartTray = $true,
    [switch]$StartService = $false,
    [switch]$EnableTrayAutostart = $true,
    [switch]$OpenConfigUI = $false,
    [switch]$Uninstall = $false,
    [switch]$RemoveFiles = $false
)

$ErrorActionPreference = "Stop"

function Test-IsAdmin {
    $identity = [Security.Principal.WindowsIdentity]::GetCurrent()
    $principal = New-Object Security.Principal.WindowsPrincipal($identity)
    return $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
}

if (-not (Test-IsAdmin)) {
    Write-Error "Run this script in PowerShell as Administrator: it registers the Windows service."
    exit 1
}

if ([string]::IsNullOrWhiteSpace($ConfigPath)) {
    $ConfigPath = Join-Path $InstallDir "petrelmesh.toml"
}

$trayRunKey = "HKCU:\Software\Microsoft\Windows\CurrentVersion\Run"
$startMenuDir = Join-Path $env:ProgramData "Microsoft\Windows\Start Menu\Programs\PetrelMesh"

if ($Uninstall) {
    Write-Host "Uninstalling service '$ServiceName'..." -ForegroundColor Yellow

    Get-Process -Name "petrelmesh-tray" -ErrorAction SilentlyContinue | Stop-Process -Force -ErrorAction SilentlyContinue

    $installedExe = Join-Path $InstallDir "petrelmesh.exe"
    $svc = Get-Service -Name $ServiceName -ErrorAction SilentlyContinue
    if ($svc) {
        if ($svc.Status -ne "Stopped") {
            Stop-Service -Name $ServiceName -Force -ErrorAction SilentlyContinue
            $svc.WaitForStatus("Stopped", [TimeSpan]::FromSeconds(15))
        }
        if (Test-Path $installedExe) {
            & $installedExe service uninstall --name $ServiceName
        } else {
            sc.exe delete $ServiceName | Out-Null
        }
    }

    if (Test-Path $trayRunKey) {
        Remove-ItemProperty -Path $trayRunKey -Name "PetrelMeshTray" -ErrorAction SilentlyContinue
    }
    if (Test-Path $startMenuDir) {
        Remove-Item -Path $startMenuDir -Recurse -Force -ErrorAction SilentlyContinue
    }

    if ($RemoveFiles -and (Test-Path $InstallDir)) {
        Write-Host "Deleting the files of $InstallDir..." -ForegroundColor Yellow
        Remove-Item -Path $InstallDir -Recurse -Force
    } else {
        Write-Host "The files and the configuration are kept in '$InstallDir'. Use -RemoveFiles to delete them." -ForegroundColor Cyan
    }

    Write-Host "Uninstalled." -ForegroundColor Green
    exit 0
}

# Resolve SourceDir automatically (works both from extracted release zip and from repo tree)
if ([string]::IsNullOrWhiteSpace($SourceDir)) {
    $scriptDir = $PSScriptRoot
    $repoRoot = Split-Path -Parent $scriptDir
    $candidates = @(
        $scriptDir,
        (Join-Path $repoRoot "build"),
        (Join-Path $repoRoot "dist")
    )
    foreach ($c in $candidates) {
        if ((Test-Path (Join-Path $c "petrelmesh.exe")) -and (Test-Path (Join-Path $c "petrelmesh-tray.exe"))) {
            $SourceDir = $c
            break
        }
    }
}

if ([string]::IsNullOrWhiteSpace($SourceDir) -or -not (Test-Path (Join-Path $SourceDir "petrelmesh.exe"))) {
    Write-Error "petrelmesh.exe was not found. Run this script from the extracted ZIP, or pass -SourceDir <build folder>."
    exit 1
}

Write-Host "Installing PetrelMesh from '$SourceDir' to '$InstallDir'..." -ForegroundColor Cyan

# Stop running processes if upgrading in place
Get-Process -Name "petrelmesh-tray" -ErrorAction SilentlyContinue | Stop-Process -Force -ErrorAction SilentlyContinue
$existingSvc = Get-Service -Name $ServiceName -ErrorAction SilentlyContinue
if ($existingSvc -and $existingSvc.Status -ne "Stopped") {
    Write-Host "Stopping service '$ServiceName' to update its files..."
    Stop-Service -Name $ServiceName -Force
    $existingSvc.WaitForStatus("Stopped", [TimeSpan]::FromSeconds(15))
}

New-Item -ItemType Directory -Force -Path $InstallDir | Out-Null
New-Item -ItemType Directory -Force -Path (Join-Path $InstallDir "logs") | Out-Null

Copy-Item (Join-Path $SourceDir "petrelmesh.exe") $InstallDir -Force
Copy-Item (Join-Path $SourceDir "petrelmesh-tray.exe") $InstallDir -Force

$repoRootFallback = Split-Path -Parent $PSScriptRoot
foreach ($optFile in @("petrelmesh.default.toml", "petrelmesh.example.toml", "README.md", "LICENSE")) {
    $p1 = Join-Path $SourceDir $optFile
    $p2 = Join-Path $repoRootFallback $optFile
    $p3 = Join-Path (Join-Path $repoRootFallback "config") $optFile
    if (Test-Path $p1) {
        Copy-Item $p1 $InstallDir -Force
    } elseif (Test-Path $p2) {
        Copy-Item $p2 $InstallDir -Force
    } elseif (Test-Path $p3) {
        Copy-Item $p3 $InstallDir -Force
    }
}

$docsSrc = Join-Path $SourceDir "docs"
if (-not (Test-Path $docsSrc)) {
    $docsSrc = Join-Path $repoRootFallback "docs"
}
if (Test-Path $docsSrc) {
    $docsDst = Join-Path $InstallDir "docs"
    New-Item -ItemType Directory -Force -Path $docsDst | Out-Null
    Copy-Item (Join-Path $docsSrc "*") $docsDst -Recurse -Force
}

$isFreshConfig = $false
$defaultToml = Join-Path $InstallDir "petrelmesh.default.toml"
if (-not (Test-Path $ConfigPath)) {
    if (Test-Path $defaultToml) {
        Copy-Item $defaultToml $ConfigPath
    } else {
        Set-Content -Path $ConfigPath -Encoding UTF8 -Value "[general]`ninstance_name = `"petrelmesh`"`n`n[web]`nenabled = true`nhost = `"127.0.0.1`"`nport = 8090`n`n[logging]`nlevel = `"INFO`"`ndir = `"logs`"`n"
    }
    $isFreshConfig = $true
    Write-Host "Initial configuration created: $ConfigPath" -ForegroundColor Green
} else {
    Write-Host "Existing configuration kept: $ConfigPath" -ForegroundColor Cyan
}

$targetExe = Join-Path $InstallDir "petrelmesh.exe"
$targetTray = Join-Path $InstallDir "petrelmesh-tray.exe"

if ($existingSvc) {
    # Upgrade in place: the service already exists ('service install' would fail with ERROR_SERVICE_EXISTS).
    # Only repoint its binary path, so the service account and recovery settings are preserved.
    Write-Host "Updating Windows service '$ServiceName'..." -ForegroundColor Cyan
    $absConfig = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($ConfigPath)
    $binPath = "`"$targetExe`" service run --name `"$ServiceName`" --config `"$absConfig`""
    $wmiSvc = Get-CimInstance -ClassName Win32_Service -Filter "Name='$($ServiceName.Replace("'", "\'"))'"
    $change = Invoke-CimMethod -InputObject $wmiSvc -MethodName Change -Arguments @{ PathName = $binPath }
    if ($change.ReturnValue -ne 0) {
        Write-Error "Service '$ServiceName' could not be updated (Win32_Service.Change returned $($change.ReturnValue))."
        exit 1
    }
} else {
    Write-Host "Registering Windows service '$ServiceName'..." -ForegroundColor Cyan
    & $targetExe service install --config $ConfigPath --name $ServiceName
    if ($LASTEXITCODE -ne 0) {
        Write-Error "'petrelmesh.exe service install' failed (code $LASTEXITCODE)."
        exit $LASTEXITCODE
    }
}

# Start Menu shortcuts for Tray and Web UI
try {
    New-Item -ItemType Directory -Force -Path $startMenuDir | Out-Null
    $wsh = New-Object -ComObject WScript.Shell

    $scTray = $wsh.CreateShortcut((Join-Path $startMenuDir "PetrelMesh Tray.lnk"))
    $scTray.TargetPath = $targetTray
    $scTray.Arguments = "--config `"$ConfigPath`" --name `"$ServiceName`""
    $scTray.WorkingDirectory = $InstallDir
    $scTray.Description = "PetrelMesh System Tray Companion"
    $scTray.Save()

    $scUi = $wsh.CreateShortcut((Join-Path $startMenuDir "PetrelMesh Configurator UI.lnk"))
    $scUi.TargetPath = $targetExe
    $scUi.Arguments = "ui --config `"$ConfigPath`""
    $scUi.WorkingDirectory = $InstallDir
    $scUi.Description = "PetrelMesh Configurator Web UI"
    $scUi.Save()
} catch {
    Write-Warning "The Start menu shortcuts could not be created: $_"
}

if ($EnableTrayAutostart) {
    if (-not (Test-Path $trayRunKey)) {
        New-Item -Path $trayRunKey -Force | Out-Null
    }
    $trayCmd = "`"$targetTray`" --config `"$ConfigPath`" --name `"$ServiceName`""
    Set-ItemProperty -Path $trayRunKey -Name "PetrelMeshTray" -Value $trayCmd
}

if ($StartService -and -not $isFreshConfig) {
    Write-Host "Starting service '$ServiceName'..." -ForegroundColor Cyan
    Start-Service -Name $ServiceName
} elseif ($StartService -and $isFreshConfig) {
    Write-Warning "The service was not started because '$ConfigPath' is still the initial template. Edit it first, or use the web configurator."
}

if ($StartTray) {
    Start-Process -FilePath $targetTray -ArgumentList "--config `"$ConfigPath`" --name `"$ServiceName`"" -WorkingDirectory $InstallDir
}

if ($OpenConfigUI) {
    Start-Process -FilePath $targetExe -ArgumentList "ui --config `"$ConfigPath`"" -WorkingDirectory $InstallDir
}

Write-Host ""
Write-Host "PetrelMesh is installed." -ForegroundColor Green
Write-Host "  Program       : $InstallDir"
Write-Host "  Configuration : $ConfigPath"
Write-Host "  Service       : $ServiceName"
Write-Host ""
Write-Host "Next steps:" -ForegroundColor Yellow
Write-Host "  1. Configure the nodes and links, in the file or in the web configurator (right click on the tray icon)."
Write-Host "  2. Prepare the nodes: `"$targetExe`" init-db --config `"$ConfigPath`""
Write-Host "  3. Restart the applications that init-db lists: until they connect again, their changes may not replicate."
Write-Host "  4. Start the service: Start-Service $ServiceName (or from the tray icon)."
