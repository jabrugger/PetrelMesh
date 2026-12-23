<#
  Downloads portable Firebird 3, 4 and 5 (official GitHub releases, x64), checks SHA-256 and
  extracts them. Each one gets its own IpcName so an installed server is not reached over XNET.
  Nothing is installed and no service is touched.
  Usage: pwsh -File tests\get-firebird-portables.ps1 [-Root D:\petrelmesh-tests]
#>
param([string]$Root = 'D:\petrelmesh-tests')

$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'

$packages = @(
    @{ Name = 'fb3'; Tag = 'v3.0.14'; File = 'Firebird-3.0.14.33856-0-x64.zip'
       Sha = 'a070bc5633f9fb5ad261d87d19276324679e8ec77afb03a2bec056ba7e2d2dad' }
    @{ Name = 'fb4'; Tag = 'v4.0.7'; File = 'Firebird-4.0.7.3271-0-x64.zip'
       Sha = 'd1ccbff156750ea712635dc49b3a1405fd1c9f23a952b018c885e7ba6af59d06' }
    @{ Name = 'fb5'; Tag = 'v5.0.4'; File = 'Firebird-5.0.4.1812-0-windows-x64.zip'
       Sha = '01e844fce4d5f53272a76205dbc3a1ba4b782ab8e8eadcd808cdbccd9ce13b72' }
)

New-Item -ItemType Directory -Force -Path "$Root\zip" | Out-Null
foreach ($p in $packages) {
    $zip = "$Root\zip\$($p.File)"
    $dir = "$Root\$($p.Name)"
    if (Test-Path "$dir\fbclient.dll") { "$($p.Name): already in $dir"; continue }
    if (-not (Test-Path $zip)) {
        Invoke-WebRequest "https://github.com/FirebirdSQL/firebird/releases/download/$($p.Tag)/$($p.File)" -OutFile $zip
    }
    $hash = (Get-FileHash $zip -Algorithm SHA256).Hash.ToLower()
    $mb = [math]::Round((Get-Item $zip).Length / 1MB, 1)
    "$($p.File): $mb MB sha256=$hash"
    if ($hash -ne $p.Sha) { throw "SHA-256 mismatch for $($p.File); expected $($p.Sha)" }
    Expand-Archive -Path $zip -DestinationPath $dir -Force
    $conf = "$dir\firebird.conf"
    (Get-Content $conf) -replace '^#IpcName = FIREBIRD.*', "IpcName = PETRELMESH-$($p.Name)" |
        Set-Content $conf -Encoding Ascii
    "$($p.Name): extracted to $dir"
}
