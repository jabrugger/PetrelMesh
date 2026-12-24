<#
  Endurance test. A ring of four nodes with Firebird 3, 4, 5 and 5 (portable servers, own ports) while applications write
  the same rows in all of them, with long transactions and rollbacks. Meanwhile it kills, without warning, the replicator
  and a server at a time, and once it restores an old backup of a node.
  At the end every node must have the same rows, with nothing left to send or to apply, and no application may have
  received an error that comes from the control tables.
  Requires tests\get-firebird-portables.ps1. Installed Firebird is not used or changed. Stops only what it starts.
  Usage: pwsh -File tests\soak-mixed.ps1 [-Minutes 3] [-Keys 300] [-Seed <of a previous run>]
#>
param([double]$Minutes = 3, [int]$Keys = 300, [int]$Seed = (Get-Random -Maximum 100000), [string]$Root = 'D:\petrelmesh-tests', [string]$Exe = "$PSScriptRoot\..\build\petrelmesh.exe")

$ErrorActionPreference = 'Stop'
$pm   = "$Root\soak\petrelmesh.exe" # a copy, so that the project can be built meanwhile
$base = "$Root\soak"
$pass = 'masterkey'
Remove-Item Env:FIREBIRD, Env:FIREBIRD_LOCK -ErrorAction SilentlyContinue
New-Item -ItemType Directory -Force "$base\db", "$base\log" | Out-Null
Copy-Item $Exe $pm -Force

$nodes = foreach ($x in @(1, 3), @(2, 4), @(3, 5), @(4, 5)) {
    [pscustomobject]@{ id = "N$($x[0])"; major = $x[1]; dir = "$base\srv$($x[0])"; port = 3080 + $x[0]
                       file = "$base\db\n$($x[0]).fdb"; db = "localhost/$(3080 + $x[0]):$base\db\n$($x[0]).fdb"; server = $null }
}
$ring = @('N1', 'N2'), @('N2', 'N3'), @('N3', 'N4'), @('N4', 'N1')

foreach ($n in $nodes) {
    if (Test-Path "$($n.dir)\firebird.exe") { continue }
    Copy-Item "$Root\fb$($n.major)" $n.dir -Recurse
    $conf = (Get-Content "$($n.dir)\firebird.conf") -replace '^IpcName = .*', "IpcName = PETRELMESH-SOAK-$($n.id)"
    $conf + "RemoteServicePort = $($n.port)" | Set-Content "$($n.dir)\firebird.conf" -Encoding Ascii
    "CREATE OR ALTER USER SYSDBA PASSWORD '$pass';" | & "$($n.dir)\isql.exe" -q -user SYSDBA "$($n.dir)\security$($n.major).fdb"
    if ($LASTEXITCODE) { throw "cannot create SYSDBA in $($n.dir)" }
}

function Start-Server($n) {
    $n.server = Start-Process "$($n.dir)\firebird.exe" -ArgumentList '-a' -PassThru -WindowStyle Hidden
    foreach ($try in 1..60) {
        try { $c = [Net.Sockets.TcpClient]::new('127.0.0.1', $n.port); $c.Dispose(); return } catch { Start-Sleep -Milliseconds 250 }
    }
    throw "the server of $($n.id) does not answer"
}
function Stop-Server($n) { if ($n.server -and -not $n.server.HasExited) { Stop-Process -Id $n.server.Id -Force; $n.server.WaitForExit() } }
function Sql($n, [string]$text) {
    $f = New-TemporaryFile
    Set-Content $f $text -Encoding Ascii
    $out = & "$($n.dir)\isql.exe" -q -b -user SYSDBA -password $pass -i $f.FullName $n.db 2>&1
    $rc = $LASTEXITCODE
    Remove-Item $f
    if ($rc) { throw "$($n.id): $out" }
    ($out | Where-Object { $_ -match '\S' }) -join "`n"
}
function Scalar($n, [string]$query) { [long](Sql $n "SET HEADING OFF;`n$query;").Trim() }

$script:engine = $null
function Start-Engine { $script:engine = Start-Process $pm -ArgumentList 'run', '--config', "$base\soak.toml" -PassThru -WindowStyle Hidden }
function Stop-Engine { if ($script:engine -and -not $script:engine.HasExited) { Stop-Process -Id $script:engine.Id -Force; $script:engine.WaitForExit() } }

# What an application does: short and long transactions, some of them undone, over few keys so that they collide.
$work = {
    param($n, $keys, $base, $stop, $seed)
    $rnd = [Random]::new($seed)
    $errors = @{}; $done = 0; $i = 0
    while (-not (Test-Path $stop)) {
        $i++
        $t = [Collections.Generic.List[string]]::new()
        foreach ($k in 1..40) {
            if ($rnd.Next(3) -eq 0) { $t.Add('SET TRANSACTION READ COMMITTED;') }
            foreach ($s in 1..$rnd.Next(1, 7)) {
                $c = $rnd.Next(1, $keys); $o = $rnd.Next(1, $keys)
                $t.Add($(switch ($rnd.Next(10)) {
                    { $_ -le 2 } { "UPDATE CLIENT SET NAME = '$($n.id)-$seed-$i-$k', BALANCE = BALANCE + 1 WHERE ID = $c;" }
                    3 { "UPDATE OR INSERT INTO CLIENT (ID, NAME, BALANCE, NOTES) VALUES ($c, '$($n.id)-$i', 0, 'note $i');" }
                    4 { "INSERT INTO ORDERS (ID, CLIENT_ID, TOTAL) VALUES ($o, $c, $($rnd.Next(1000)));" }
                    5 { "UPDATE ORDERS SET TOTAL = TOTAL + 1, CLIENT_ID = $c WHERE ID = $o;" }
                    6 { "DELETE FROM ORDERS WHERE ID = $o;" }
                    7 { "DELETE FROM CLIENT WHERE ID = $c;" }
                    8 { "UPDATE OR INSERT INTO LINE (ORDER_ID, CODE, QTY) VALUES ($o, 'c$($rnd.Next(4))|x', $($rnd.Next(99)));" }
                    9 { "UPDATE CLIENT SET ID = $($rnd.Next(1, $keys)) WHERE ID = $c;" }
                }))
            }
            if ($rnd.Next(60) -eq 0) { $t.Add("SELECT COUNT(*) FROM RDB`$FIELDS A CROSS JOIN RDB`$FIELDS B CROSS JOIN RDB`$TYPES;") } # takes a while
            $t.Add($(if ($rnd.Next(7) -eq 0) { 'ROLLBACK;' } else { 'COMMIT;' }))
        }
        $f = "$base\log\work-$($n.id)-$seed.sql"
        Set-Content $f $t -Encoding Ascii
        $out = & "$($n.dir)\isql.exe" -q -user APPUSER -password app -i $f $n.db 2>&1
        $done += 40
        foreach ($m in [regex]::Matches(($out -join "`n"), 'SQLSTATE = (\w+)')) { $errors[$m.Groups[1].Value]++ }
        if (($out -join "`n") -match 'REPL_') { $out | Add-Content "$base\log\control-errors.txt"; $errors['CONTROL']++ }
        if (($out -join "`n") -match 'SQLSTATE = 08') { Start-Sleep -Milliseconds 500 }
    }
    [pscustomobject]@{ node = $n.id; transactions = $done; errors = ($errors.GetEnumerator() | Sort-Object Name | ForEach-Object { "$($_.Name)=$($_.Value)" }) -join ' '
                       control = [int]$errors['CONTROL'] }
}

$stop = "$base\stop"
$jobs = @(); $failed = $false
try {
    foreach ($f in $stop, "$base\log\control-errors.txt") { if (Test-Path $f) { Remove-Item $f } }
    foreach ($n in $nodes) {
        Start-Server $n
        if (Test-Path $n.file) { Remove-Item $n.file }
        "CREATE DATABASE '$($n.db)' USER 'SYSDBA' PASSWORD '$pass' PAGE_SIZE 8192 DEFAULT CHARACTER SET $(if ($n.major -eq 3) { 'WIN1252' } else { 'UTF8' });" |
            & "$($n.dir)\isql.exe" -q -b | Out-Null
        if ($LASTEXITCODE) { throw "cannot create the database of $($n.id)" }
        Sql $n ("CREATE TABLE CLIENT (ID INTEGER NOT NULL PRIMARY KEY, NAME VARCHAR(60), BALANCE NUMERIC(15,2), NOTES BLOB SUB_TYPE TEXT);`n" +
                "CREATE TABLE ORDERS (ID INTEGER NOT NULL PRIMARY KEY, CLIENT_ID INTEGER REFERENCES CLIENT (ID) ON UPDATE CASCADE, TOTAL NUMERIC(15,2));`n" +
                "CREATE TABLE LINE (ORDER_ID INTEGER NOT NULL REFERENCES ORDERS (ID) ON DELETE CASCADE, CODE VARCHAR(12) NOT NULL, QTY INTEGER, PRIMARY KEY (ORDER_ID, CODE));`n" +
                "CREATE OR ALTER USER APPUSER PASSWORD 'app'; CREATE OR ALTER USER REPLIC PASSWORD 'bench_repl'; COMMIT;`n" +
                "GRANT ALL ON CLIENT TO APPUSER; GRANT ALL ON ORDERS TO APPUSER; GRANT ALL ON LINE TO APPUSER;`n" +
                "GRANT ALL ON CLIENT TO REPLIC; GRANT ALL ON ORDERS TO REPLIC; GRANT ALL ON LINE TO REPLIC; COMMIT;") | Out-Null
    }
    $cfg = "[general]", "gc_interval_sec = 5", "fbclient_path = '$Root\fb5\fbclient.dll'", "[web]", "enabled = false", 'language = "en"', "[logging]", 'level = "INFO"', "dir = '$base\log'"
    foreach ($n in $nodes) {
        $cfg += '[[nodes]]', "id = `"$($n.id)`"", "database = '$($n.db)'", 'user = "REPLIC"', 'password = "bench_repl"', "sysdba_password = `"$pass`"",
                "charset = `"$(if ($n.major -eq 3) { 'WIN1252' } else { 'UTF8' })`""
    }
    foreach ($p in $ring) { foreach ($l in @($p[0], $p[1]), @($p[1], $p[0])) {
        $cfg += '[[links]]', "id = `"$($l[0])-$($l[1])`"", "source = `"$($l[0])`"", "target = `"$($l[1])`"", 'poll_interval_ms = 500'
    } }
    Set-Content "$base\soak.toml" $cfg -Encoding utf8
    $out = & $pm init-db --config "$base\soak.toml"; if ($LASTEXITCODE -or "$out" -match 'do NOT replicate|lacks permissions|could not be checked') { throw "init-db: $out" }

    Start-Engine
    foreach ($n in $nodes) { foreach ($w in 1, 2) {
        $jobs += Start-ThreadJob -ThrottleLimit 20 -ScriptBlock $work -ArgumentList $n, $Keys, $base, $stop, ($Seed * 10000 + $w * 100 + $n.port)
    } }

    $begin = Get-Date; $end = $begin.AddMinutes($Minutes); $rnd = [Random]::new($Seed)
    $total = ($end - $begin).TotalSeconds
    $old = $nodes[$Seed % $nodes.Count]; $backup = "$base\db\old.fbk"; $saved = $false; $restored = $false; $kills = 0; $crashes = 0
    while ((Get-Date) -lt $end) {
        Start-Sleep -Seconds ([math]::Max(3, [math]::Min(60, $total / 15)))
        $at = ((Get-Date) - $begin).TotalSeconds / $total
        if (-not $saved -and $at -gt 0.25) {
            if (Test-Path $backup) { Remove-Item $backup }
            & "$($old.dir)\gbak.exe" -b -g -user SYSDBA -password $pass $old.db $backup; if ($LASTEXITCODE) { throw 'gbak -b' }
            $saved = $true
        } elseif ($saved -and -not $restored -and $at -gt 0.55) {
            & "$($old.dir)\gbak.exe" -rep -user SYSDBA -password $pass $backup "$($old.db).new"; if ($LASTEXITCODE) { throw 'gbak -rep' }
            Stop-Server $old; Move-Item "$($old.file).new" $old.file -Force; Start-Server $old
            $restored = $true
            Write-Host "$(Get-Date -Format T) restored an old backup of $($old.id)"
        } elseif ($rnd.Next(3) -eq 0) {
            $victim = $nodes[$rnd.Next($nodes.Count)]
            Stop-Server $victim; Start-Sleep 1; Start-Server $victim; $crashes++
        } else {
            Stop-Engine; Start-Sleep -Milliseconds $rnd.Next(1500)
            # The next one would wait 40 s in case the previous one is still alive, and most of the test would be waiting.
            foreach ($n in $nodes) { Sql $n 'DELETE FROM REPL_CLAIM; COMMIT;' | Out-Null }
            Start-Engine; $kills++
        }
        if ($script:engine.HasExited) { throw "petrelmesh ended by itself with code $($script:engine.ExitCode)" }
    }
    New-Item $stop | Out-Null
    $report = $jobs | Wait-Job | Receive-Job
    $report | Format-Table node, transactions, errors | Out-String | Write-Host
    Write-Host "seed ${Seed}: replicator killed $kills times, servers $crashes times, restored: $restored"

    # Same contents everywhere, nothing on its way.
    $tables = @{ CLIENT = 'SELECT ID, NAME, BALANCE, CAST(NOTES AS VARCHAR(200)) FROM CLIENT ORDER BY ID'
                 ORDERS = 'SELECT * FROM ORDERS ORDER BY ID'; LINE = 'SELECT * FROM LINE ORDER BY ORDER_ID, CODE' }
    $clock = [Diagnostics.Stopwatch]::StartNew()
    do {
        Start-Sleep 1
        $different = @(foreach ($t in $tables.Keys) { if (@($nodes | ForEach-Object { Sql $_ "SET LIST ON;`n$($tables[$t]);" } | Select-Object -Unique).Count -ne 1) { $t } })
        $waiting = ($nodes | ForEach-Object { (Scalar $_ 'SELECT COUNT(*) FROM REPL_CAPTURE') + (Scalar $_ 'SELECT COUNT(*) FROM REPL_OWED') } | Measure-Object -Sum).Sum
    } while (($different -or $waiting) -and $clock.Elapsed.TotalSeconds -lt 180)
    Write-Host "after the last write: $([int]$clock.Elapsed.TotalSeconds) s; different tables: $($different -join ', '); rows waiting: $waiting"
    foreach ($n in $nodes) {
        Write-Host ("{0} FB{1}: {2} clients, {3} orders, {4} versions, {5} conflicts" -f $n.id, $n.major, (Scalar $n 'SELECT COUNT(*) FROM CLIENT'),
            (Scalar $n 'SELECT COUNT(*) FROM ORDERS'), (Scalar $n 'SELECT COUNT(*) FROM REPL_VERSION'), (Scalar $n 'SELECT COUNT(*) FROM REPL_CONFLICT'))
    }
    $control = ($report | Measure-Object control -Sum).Sum
    if ($different -or $waiting -or $control) { $failed = $true; Write-Host "FAILED (errors from control tables: $control)" } else { Write-Host 'PASSED' }
}
finally {
    if (-not (Test-Path $stop)) { New-Item $stop | Out-Null }
    $jobs | Wait-Job -Timeout 30 | Out-Null; $jobs | Remove-Job -Force
    Stop-Engine
    foreach ($n in $nodes) { Stop-Server $n }
}
if ($failed) { exit 1 }
