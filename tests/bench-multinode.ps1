<#
  Multi-node benchmark: N portable Firebird 5 servers (own port, IpcName and database; default lock dir) and one
  petrelmesh process with a full mesh of links. Installed Firebird is not used or changed.
  Requires tests\get-firebird-portables.ps1. Stops only the processes it starts.
  Usage: pwsh -File tests\bench-multinode.ps1 [-Nodes 2,3,4] [-Rows 20000] [-Data <folder for the databases>]
#>
param([string]$Nodes = "2,3,4", [int]$Rows = 20000, [string]$Root = 'D:\petrelmesh-tests', [string]$Data = "$Root\bench\db")

$ErrorActionPreference = 'Stop'
$repo  = Split-Path $PSScriptRoot
$pm    = "$repo\build\petrelmesh.exe"
$bench = "$Root\bench"
$pwd_  = 'masterkey'
# Default lock dir on purpose: Firebird instances of the same major version must share it.
Remove-Item Env:FIREBIRD, Env:FIREBIRD_LOCK -ErrorAction SilentlyContinue
# A string on purpose: with 'pwsh -File' an [int[]] turns "2,3,4" into the number 234.
[int[]]$NodeList = $Nodes -split '[, ]+' | Where-Object { $_ }
if ($NodeList | Where-Object { $_ -lt 2 -or $_ -gt 8 }) { throw "-Nodes: values from 2 to 8, got '$Nodes'" }
$max = ($NodeList | Measure-Object -Maximum).Maximum
New-Item -ItemType Directory -Force $Data, "$bench\log" | Out-Null

function Port($i) { 3060 + $i }
function Db($i)   { "localhost/$(Port $i):$Data\n$i.fdb" }

# --- portable copies with SYSDBA -------------------------------------------------------------
foreach ($i in 1..$max) {
    $dir = "$bench\fb$i"
    if (-not (Test-Path "$dir\firebird.exe")) {
        Copy-Item "$Root\fb5" $dir -Recurse
        $conf = (Get-Content "$dir\firebird.conf") -replace '^IpcName = .*', "IpcName = PETRELMESH-BENCH-$i"
        $conf + "RemoteServicePort = $(Port $i)" | Set-Content "$dir\firebird.conf" -Encoding Ascii
        "CREATE OR ALTER USER SYSDBA PASSWORD '$pwd_';" | & "$dir\isql.exe" -q -user SYSDBA "$dir\security5.fdb"
        if ($LASTEXITCODE) { throw "cannot create SYSDBA in $dir" }
    }
}

function Sql($i, [string]$script) {
    $f = New-TemporaryFile
    Set-Content $f $script -Encoding Ascii
    $out = & "$bench\fb$i\isql.exe" -q -b -user SYSDBA -password $pwd_ -i $f.FullName (Db $i) 2>&1
    Remove-Item $f
    if ($LASTEXITCODE) { throw "isql node $i failed: $out" }
    $out
}
function Scalar($i, [string]$query) {
    [long](((Sql $i "SET HEADING OFF;`n$query;") | Where-Object { $_ -match '\S' } | Select-Object -First 1).ToString().Trim())
}

function New-Config($n) {
    $t = @("[general]", "instance_name = `"bench`"", "use_events = true",
           "fbclient_path = '$Root\fb5\fbclient.dll'", "[web]", "enabled = false",
           "[logging]", "level = `"WARN`"", "dir = '$bench\log'")
    foreach ($i in 1..$n) {
        $t += "[[nodes]]", "id = `"N$i`"", "database = '$(Db $i)'", "user = `"REPLIC`"", "password = `"bench_repl`"",
              "sysdba_user = `"SYSDBA`"", "sysdba_password = `"$pwd_`"", "charset = `"UTF8`""
    }
    foreach ($a in 1..$n) { foreach ($b in 1..$n) { if ($a -ne $b) {
        $t += "[[links]]", "id = `"N$a-N$b`"", "source = `"N$a`"", "target = `"N$b`"", "exclude_tables = [`"LAT`"]"
    } } }
    $path = "$bench\bench$n.toml"; Set-Content $path $t -Encoding utf8
    $path
}

$script:engine = $null
$script:peakWs = 0; $script:peakPrivate = 0
function Sample {
    $script:engine.Refresh()
    if ($script:engine.HasExited) { throw "petrelmesh exited: see $bench\log" }
    $script:peakWs = [math]::Max($script:peakWs, $script:engine.WorkingSet64)
    $script:peakPrivate = [math]::Max($script:peakPrivate, $script:engine.PrivateMemorySize64)
}
function Start-Engine($cfg) {
    $script:engine = Start-Process $pm -ArgumentList 'run', '--config', $cfg -PassThru -NoNewWindow `
        -RedirectStandardOutput "$bench\log\engine.out" -RedirectStandardError "$bench\log\engine.err"
}
function Wait-All($n, [string]$query, [long]$expected, [int]$timeoutSec = 600) {
    $sw = [Diagnostics.Stopwatch]::StartNew()
    $pending = @(1..$n)
    while ($pending) {
        Sample
        $pending = @($pending | Where-Object { (Scalar $_ $query) -ne $expected })
        if ($sw.Elapsed.TotalSeconds -gt $timeoutSec) {
            throw "timeout: nodes $($pending -join ',') have not reached $expected ($query)"
        }
        if ($pending) { Start-Sleep -Milliseconds 250 }
    }
    $sw.Elapsed.TotalSeconds
}
function Insert-Block($from, $count) {
    "SET TERM ^;`nEXECUTE BLOCK AS DECLARE I INT = $from; BEGIN WHILE (I < $($from + $count)) DO BEGIN " +
    "INSERT INTO BENCH (ID, QTY, NAME) VALUES (:I, 1, 'row ' || :I); I = I + 1; END END^`nSET TERM ;^`nCOMMIT;"
}

$servers = @(); $results = @()
try {
    foreach ($i in 1..$max) {
        $servers += Start-Process "$bench\fb$i\firebird.exe" -ArgumentList '-a' -PassThru -WindowStyle Hidden
    }
    Start-Sleep 4

    foreach ($n in $NodeList) {
        Write-Host "=== $n nodos, $($n * ($n - 1)) enlaces ==="
        # The servers take a moment to close the files after the engine stops.
        foreach ($try in 1..40) {
            Remove-Item "$Data\*.fdb" -ErrorAction SilentlyContinue
            if (-not (Test-Path "$Data\*.fdb")) { break }
            Start-Sleep -Milliseconds 500
        }
        foreach ($i in 1..$n) {
            "CREATE DATABASE '$(Db $i)' USER 'SYSDBA' PASSWORD '$pwd_' PAGE_SIZE 8192 DEFAULT CHARACTER SET UTF8;" |
                & "$bench\fb$i\isql.exe" -q -b
            if ($LASTEXITCODE) { throw "create database n$i failed" }
            Sql $i ("CREATE TABLE BENCH (ID INTEGER NOT NULL PRIMARY KEY, QTY INTEGER, NAME VARCHAR(100));`n" +
                    "CREATE TABLE LAT (ID INTEGER NOT NULL PRIMARY KEY, AT_TS TIMESTAMP);`n" +
                    "SET TERM ^;`nCREATE TRIGGER BENCH_LAT FOR BENCH AFTER INSERT AS BEGIN " +
                    "IF (NEW.ID >= 90000000) THEN INSERT INTO LAT VALUES (NEW.ID, CAST('NOW' AS TIMESTAMP)); END^`nSET TERM ;^`n" +
                    "GRANT INSERT ON LAT TO TRIGGER BENCH_LAT;`nCOMMIT;") | Out-Null
        }
        $cfg = New-Config $n
        & $pm init-db --config $cfg | Out-Null;       if ($LASTEXITCODE) { throw 'init-db failed' }
        # Firebird also asks for what the trigger of the application uses.
        foreach ($i in 1..$n) { Sql $i "GRANT SELECT, INSERT, UPDATE, DELETE ON BENCH TO REPLIC; GRANT INSERT ON LAT TO REPLIC; COMMIT;" | Out-Null }
        $script:peakWs = 0; $script:peakPrivate = 0
        $r = [ordered]@{ nodos = $n; enlaces = $n * ($n - 1); filas = $Rows }

        # 1. initial copy: only the first node has rows
        Sql 1 (Insert-Block 1 $Rows) | Out-Null
        Start-Engine $cfg
        $s = Wait-All $n 'SELECT COUNT(*) FROM BENCH' $Rows
        $r.copia_s = [math]::Round($s, 1); $r.copia_filas_por_s = [int]($Rows * ($n - 1) / $s)

        # 2. updates with the engine running
        Sql 1 "UPDATE BENCH SET QTY = 2; COMMIT;" | Out-Null
        $s = Wait-All $n 'SELECT COALESCE(SUM(QTY), 0) FROM BENCH' (2 * $Rows)
        $r.modif_s = [math]::Round($s, 1); $r.modif_aplic_por_s = [int]($Rows * ($n - 1) / $s)

        # 3. every node writes its own key range at the same time
        $each = [int]($Rows / 4)
        $jobs = foreach ($i in 1..$n) {
            $f = "$bench\load$i.sql"; Set-Content $f (Insert-Block ($i * 1000000) $each) -Encoding Ascii
            Start-Process "$bench\fb$i\isql.exe" -PassThru -WindowStyle Hidden `
                -ArgumentList '-q', '-b', '-user', 'SYSDBA', '-password', $pwd_, '-i', $f, (Db $i)
        }
        $s = Wait-All $n 'SELECT COUNT(*) FROM BENCH' ($Rows + $n * $each)
        $jobs | ForEach-Object { $_.WaitForExit() }
        $r.cruzado_s = [math]::Round($s, 1); $r.cruzado_aplic_por_s = [int]($n * $each * ($n - 1) / $s)

        # 4. latency of single-row commits: origin N1 to the last node, measured by database timestamps
        foreach ($k in 1..30) {
            Sql 1 "INSERT INTO BENCH (ID, QTY, NAME) VALUES ($(90000000 + $k), 1, 'lat'); COMMIT;" | Out-Null
            Start-Sleep -Milliseconds 700
        }
        Wait-All $n 'SELECT COUNT(*) FROM LAT' 30 60 | Out-Null
        $read = { param($i) (Sql $i "SET HEADING OFF;`nSELECT ID || '|' || DATEDIFF(MILLISECOND FROM TIMESTAMP '2000-01-01' TO AT_TS) FROM LAT ORDER BY ID;") |
                  Where-Object { $_ -match '\|' } | ForEach-Object { [double]($_.ToString().Trim() -split '\|')[1] } }
        $src = @(& $read 1); $dst = @(& $read $n)
        $lat = @(0..29 | ForEach-Object { $dst[$_] - $src[$_] } | Sort-Object)
        $r.lat_p50_ms = [int]$lat[14]; $r.lat_max_ms = [int]$lat[29]

        # 5. idle
        Sample; $cpu0 = $script:engine.TotalProcessorTime.TotalSeconds; Start-Sleep 20; Sample
        $r.reposo_cpu_pct = [math]::Round(($script:engine.TotalProcessorTime.TotalSeconds - $cpu0) / 20 * 100, 2)
        $r.cpu_total_s = [math]::Round($script:engine.TotalProcessorTime.TotalSeconds, 1)
        $r.ws_pico_mb = [math]::Round($script:peakWs / 1MB, 1)
        $r.privada_pico_mb = [math]::Round($script:peakPrivate / 1MB, 1)
        $r.hilos = $script:engine.Threads.Count
        $r.fb_ws_mb_c_u = [math]::Round((($servers[0..($n - 1)] | ForEach-Object { $_.Refresh(); $_.WorkingSet64 }) |
                          Measure-Object -Average).Average / 1MB, 1)

        # convergence check: same count and checksum everywhere, no row left to apply
        $sig = @(1..$n | ForEach-Object { "$(Scalar $_ 'SELECT COUNT(*) FROM BENCH')/$(Scalar $_ 'SELECT SUM(CAST(ID AS BIGINT) * QTY) FROM BENCH')" })
        $r.convergen = (@($sig | Select-Object -Unique).Count -eq 1)
        $r.sin_aplicar = (@(1..$n | ForEach-Object { Scalar $_ 'SELECT COUNT(*) FROM REPL_OWED' }) | Measure-Object -Sum).Sum

        Stop-Process -Id $script:engine.Id; $script:engine.WaitForExit()
        $results += [pscustomobject]$r
        $results[-1] | Format-List | Out-String | Write-Host
    }
    $results | Export-Csv "$bench\results.csv" -NoTypeInformation
    "resultados: $bench\results.csv"
}
finally {
    if ($script:engine -and -not $script:engine.HasExited) { Stop-Process -Id $script:engine.Id }
    foreach ($s in $servers) { if (-not $s.HasExited) { Stop-Process -Id $s.Id } }
}
