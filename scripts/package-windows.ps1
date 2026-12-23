<#
.SYNOPSIS
    Packages PetrelMesh Windows binaries, installer, and user documentation into a distributable ZIP.
#>
[CmdletBinding()]
param(
    [string]$BuildDir = "build",
    [string]$OutDir = "dist",
    [string]$Version = "",
    [switch]$SkipInstaller = $false,
    [switch]$RequireInstaller = $false
)

$ErrorActionPreference = "Stop"

$repoRoot = Split-Path -Parent $PSScriptRoot
$resolvedBuild = if ([System.IO.Path]::IsPathRooted($BuildDir)) { $BuildDir } else { Join-Path $repoRoot $BuildDir }
$resolvedOut = if ([System.IO.Path]::IsPathRooted($OutDir)) { $OutDir } else { Join-Path $repoRoot $OutDir }

$exeCore = Join-Path $resolvedBuild "petrelmesh.exe"
$exeTray = Join-Path $resolvedBuild "petrelmesh-tray.exe"
if (-not (Test-Path $exeCore) -or -not (Test-Path $exeTray)) {
    Write-Error "No se encontraron petrelmesh.exe / petrelmesh-tray.exe en '$resolvedBuild'. Compila primero con CMake."
    exit 1
}

# The programs have to start in a computer without compilers: only with what Windows brings.
$foreign = 'libgcc|libstdc\+\+|libwinpthread|vcruntime|msvcp'
foreach ($exe in $exeCore, $exeTray) {
    if ([System.Text.Encoding]::ASCII.GetString([System.IO.File]::ReadAllBytes($exe)) -match "(?i)($foreign)[\w-]*\.dll") {
        throw "'$exe' necesita $($Matches[0]), que no viene con Windows. Compila con Visual Studio."
    }
}
$savedPath = $env:PATH
try {
    $env:PATH = "$env:SystemRoot\System32"
    $reported = & $exeCore --version
    if ($LASTEXITCODE -ne 0 -or $reported -notmatch '^petrelmesh \d') { throw "'$exeCore' no arranca (codigo $LASTEXITCODE)." }
} finally { $env:PATH = $savedPath }

$zipName = if ([string]::IsNullOrWhiteSpace($Version)) {
    "petrelmesh-windows-x64.zip"
} else {
    "petrelmesh-$Version-windows-x64.zip"
}

$stageDir = Join-Path $resolvedOut "stage-windows-x64"
if (Test-Path $stageDir) {
    Remove-Item -Path $stageDir -Recurse -Force
}
New-Item -ItemType Directory -Force -Path $stageDir | Out-Null

Copy-Item $exeCore $stageDir -Force
Copy-Item $exeTray $stageDir -Force
Copy-Item (Join-Path $repoRoot "contrib\install-windows.ps1") $stageDir -Force
Copy-Item (Join-Path $repoRoot "config\petrelmesh.default.toml") $stageDir -Force
Copy-Item (Join-Path $repoRoot "config\petrelmesh.example.toml") $stageDir -Force
Copy-Item (Join-Path $repoRoot "README.md") $stageDir -Force
Copy-Item (Join-Path $repoRoot "LICENSE") $stageDir -Force

$docsSrc = Join-Path $repoRoot "docs"
if (Test-Path $docsSrc) {
    $docsDst = Join-Path $stageDir "docs"
    New-Item -ItemType Directory -Force -Path $docsDst | Out-Null
    Get-ChildItem -Path $docsSrc -Recurse | ForEach-Object {
        $rel = $_.FullName.Substring($docsSrc.Length).TrimStart('\', '/')
        $dest = Join-Path $docsDst $rel
        if ($_.PSIsContainer) {
            New-Item -ItemType Directory -Force -Path $dest | Out-Null
        } else {
            New-Item -ItemType Directory -Force -Path (Split-Path -Parent $dest) | Out-Null
            Copy-Item $_.FullName $dest -Force
        }
    }
}

$zipPath = Join-Path $resolvedOut $zipName
if (Test-Path $zipPath) {
    Remove-Item $zipPath -Force
}
$ProgressPreference = "SilentlyContinue"
Add-Type -AssemblyName System.IO.Compression.FileSystem
[System.IO.Compression.ZipFile]::CreateFromDirectory($stageDir, $zipPath, [System.IO.Compression.CompressionLevel]::Optimal, $false)
Remove-Item -Path $stageDir -Recurse -Force

$hash = (Get-FileHash -Path $zipPath -Algorithm SHA256).Hash.ToLowerInvariant()
Write-Host "Paquete generado: $zipPath" -ForegroundColor Green
Write-Host "SHA256: $hash"

if (-not $SkipInstaller) {
    $isccCmd = Get-Command "ISCC.exe" -ErrorAction SilentlyContinue
    if (-not $isccCmd) { $isccCmd = Get-Command "iscc" -ErrorAction SilentlyContinue }
    $isccPath = if ($isccCmd) { $isccCmd.Source } else { "" }

    if ([string]::IsNullOrWhiteSpace($isccPath)) {
        $candidates = @(
            "C:\Program Files\Inno Setup 7\ISCC.exe",
            "C:\Program Files (x86)\Inno Setup 7\ISCC.exe",
            "C:\Program Files\Inno Setup 6\ISCC.exe",
            "C:\Program Files (x86)\Inno Setup 6\ISCC.exe"
        )
        foreach ($c in $candidates) {
            if (Test-Path $c) { $isccPath = $c; break }
        }
    }

    $issScript = Join-Path $repoRoot "installer\petrelmesh.iss"
    if (-not [string]::IsNullOrWhiteSpace($isccPath) -and (Test-Path $issScript)) {
        $verLabel = if ([string]::IsNullOrWhiteSpace($Version)) { "0.9.0-beta" } else { $Version }
        $exeBase = if ([string]::IsNullOrWhiteSpace($Version)) { "PetrelMesh-Setup-x64" } else { "PetrelMesh-$Version-Setup-x64" }

        Write-Host "Compilando instalador Inno Setup con '$isccPath'..." -ForegroundColor Cyan
        & $isccPath "/Q" "/DAppVersion=$verLabel" "/DBuildDir=$resolvedBuild" "/DOutputDir=$resolvedOut" "/DOutputBase=$exeBase" $issScript
        if ($LASTEXITCODE -ne 0) {
            Write-Error "Fallo ISCC.exe al compilar '$issScript' (codigo $LASTEXITCODE)."
            exit $LASTEXITCODE
        }

        $exePath = Join-Path $resolvedOut "$exeBase.exe"
        if (-not (Test-Path $exePath)) {
            Write-Error "ISCC.exe finalizo sin generar '$exePath'."
            exit 1
        }
        $exeHash = (Get-FileHash -Path $exePath -Algorithm SHA256).Hash.ToLowerInvariant()
        Write-Host "Instalador generado: $exePath" -ForegroundColor Green
        Write-Host "SHA256: $exeHash"
    } elseif ($RequireInstaller) {
        Write-Error "No se encontro Inno Setup (ISCC.exe) para generar el instalador .exe."
        exit 1
    } else {
        Write-Warning "Inno Setup (ISCC.exe) no encontrado; se omitio la compilacion del instalador .exe."
    }
}
