<#
  What the capture trigger costs to the application: the same work with the trigger inactive and active, alternating them.
  Uses a portable Firebird (tests\get-firebird-portables.ps1) with its own port. Installed Firebird is not used or changed.
  Usage: pwsh -File tests\bench-trigger.ps1 [-Version 5] [-Rows 50000] [-Transactions 3000] [-Repeat 5]
#>
param([int]$Version = 5, [int]$Rows = 50000, [int]$Transactions = 3000, [int]$Repeat = 5, [int]$Port = 3095,
      [string]$Root = 'D:\petrelmesh-tests', [string]$Exe = "$PSScriptRoot\..\build\petrelmesh.exe", [string]$Work = "$env:TEMP\petrelmesh-bench-trigger")

$ErrorActionPreference = 'Stop'
Remove-Item Env:FIREBIRD, Env:FIREBIRD_LOCK -ErrorAction SilentlyContinue
New-Item -ItemType Directory -Force $Work | Out-Null
$fb = "$Root\trigger\fb$Version"
if (-not (Test-Path "$fb\firebird.exe")) {
    New-Item -ItemType Directory -Force "$Root\trigger" | Out-Null
    Copy-Item "$Root\fb$Version" $fb -Recurse
    $conf = (Get-Content "$fb\firebird.conf") -replace '^IpcName = .*', "IpcName = PETRELMESH-TRIGGER-$Version"
    $conf + "RemoteServicePort = $Port" | Set-Content "$fb\firebird.conf" -Encoding Ascii
    "CREATE OR ALTER USER SYSDBA PASSWORD 'masterkey';" | & "$fb\isql.exe" -q -user SYSDBA "$fb\security$Version.fdb"
    if ($LASTEXITCODE) { throw 'cannot create SYSDBA' }
}
$file = "$Work\bench$Version.fdb"; $db = "localhost/${Port}:$file"
function Sql([string]$text) {
    $f = New-TemporaryFile
    Set-Content $f $text -Encoding Ascii
    $out = & "$fb\isql.exe" -q -b -user SYSDBA -password masterkey -i $f.FullName $db 2>&1
    $rc = $LASTEXITCODE
    Remove-Item $f
    if ($rc) { throw "$out" }
    $out
}
$server = Start-Process "$fb\firebird.exe" "-a" -PassThru -WindowStyle Hidden -WorkingDirectory $fb
try {
    Start-Sleep 3
    if (Test-Path $file) { Remove-Item $file }
    "CREATE DATABASE '$db' USER 'SYSDBA' PASSWORD 'masterkey' PAGE_SIZE 8192 DEFAULT CHARACTER SET UTF8;" | & "$fb\isql.exe" -q -b | Out-Null
    Sql ("CREATE TABLE SALE (ID INTEGER NOT NULL PRIMARY KEY, CUSTOMER INTEGER, SELLER INTEGER, SOLD TIMESTAMP, TOTAL NUMERIC(15,2), TAX NUMERIC(15,2)," +
         " STATUS CHAR(1), NOTE VARCHAR(80), ZONE SMALLINT, DOC VARCHAR(20)); CREATE INDEX SALE_C ON SALE (CUSTOMER); CREATE INDEX SALE_S ON SALE (SOLD);" +
         " CREATE OR ALTER USER REPLIC PASSWORD 'bench_repl'; COMMIT; GRANT ALL ON SALE TO REPLIC;") | Out-Null
    $cfg = "[general]", "fbclient_path = '$fb\fbclient.dll'"
    foreach ($n in 'A', 'B') { $cfg += '[[nodes]]', "id = '$n'", "database = '$db'", 'user = "REPLIC"', 'password = "bench_repl"', 'sysdba_password = "masterkey"', 'charset = "UTF8"' }
    $cfg += '[[links]]', 'id = "A-B"', 'source = "A"', 'target = "B"', 'conflict = "one_way"'
    Set-Content "$Work\bench.toml" $cfg
    & $Exe init-db --config "$Work\bench.toml" --node A | Out-Null; if ($LASTEXITCODE) { throw 'init-db' }
    $trigger = (Sql "SET HEADING OFF; SELECT TRIM(RDB`$TRIGGER_NAME) FROM RDB`$TRIGGERS WHERE RDB`$RELATION_NAME = 'SALE' AND RDB`$SYSTEM_FLAG = 0;" | Where-Object { $_.Trim() }).Trim()

    $loop = { param($count, $body) "EXECUTE BLOCK AS DECLARE I INTEGER = 1; BEGIN WHILE (I <= $count) DO BEGIN $body I = I + 1; END END" }
    $row = "INSERT INTO SALE VALUES (:I, MOD(:I, 500), MOD(:I, 20), DATEADD(:I SECOND TO TIMESTAMP '2026-01-01 00:00:00'), :I, 1, 'N', 'note ' || :I, 1, 'DOC' || :I);"
    $cases = [ordered]@{
        'insert, one transaction' = & $loop $Rows $row
        'update, one transaction' = & $loop $Rows "UPDATE SALE SET STATUS = 'P', TOTAL = TOTAL + 1 WHERE ID = :I;"
        'update, a transaction per row' = & $loop $Transactions "IN AUTONOMOUS TRANSACTION DO UPDATE SALE SET TOTAL = TOTAL + 1 WHERE ID = :I;"
        'delete, one transaction' = & $loop $Rows 'DELETE FROM SALE WHERE ID = :I;'
    }
    $times = @{}
    for ($r = 0; $r -le $Repeat; $r++) { # the first round only warms up
        foreach ($state in 'INACTIVE', 'ACTIVE') {
            Sql "ALTER TRIGGER `"$trigger`" $state; DELETE FROM REPL_CAPTURE; DELETE FROM SALE; COMMIT; SELECT COUNT(*) FROM SALE; SELECT COUNT(*) FROM REPL_CAPTURE;" | Out-Null
            $script = "SET TERM ^;`n" + (($cases.Values | ForEach-Object { "SELECT 'T', DATEDIFF(MILLISECOND FROM TIMESTAMP '2026-01-01 00:00:00' TO CAST('NOW' AS TIMESTAMP)) FROM RDB`$DATABASE^`n$_^`nCOMMIT^`n" }) -join '') +
                      "SELECT 'T', DATEDIFF(MILLISECOND FROM TIMESTAMP '2026-01-01 00:00:00' TO CAST('NOW' AS TIMESTAMP)) FROM RDB`$DATABASE^`n"
            $marks = @(Sql "SET HEADING OFF;`n$script" | Where-Object { $_ -match '^T\s+(\d+)' } | ForEach-Object { [long]($_ -split '\s+')[1] })
            if ($marks.Count -ne $cases.Count + 1) { throw "unexpected output: $($marks.Count)" }
            if ($r) { $i = 0; foreach ($w in $cases.Keys) { $times["$w|$state"] += , ($marks[$i + 1] - $marks[$i]); $i++ } }
        }
    }
    function Median($list) { ($list | Sort-Object)[[math]::Floor($list.Count / 2)] }
    foreach ($w in $cases.Keys) {
        $n = if ($w -match 'per row') { $Transactions } else { $Rows }
        $without = (Median $times["$w|INACTIVE"]) * 1000 / $n; $with = (Median $times["$w|ACTIVE"]) * 1000 / $n
        [pscustomobject]@{ FB = $Version; work = $w; 'without (us/row)' = [math]::Round($without, 1); 'with (us/row)' = [math]::Round($with, 1)
                           'added (us/row)' = [math]::Round($with - $without, 1); percent = [math]::Round(100 * ($with / $without - 1)) }
    }
} finally { Stop-Process -Id $server.Id -Force }
