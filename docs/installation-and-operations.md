# Installation & Operations Guide

## 1. Windows Ready-to-Use Installation & Upgrade

### Option A — Windows installer (recommended)

Download **`PetrelMesh-<version>-Setup-x64.exe`** from the [releases page](https://github.com/jabrugger/PetrelMesh/releases) and run it on the target Windows x64 server:

- **Fresh install:**
  - Installs self-contained native binaries (`petrelmesh.exe`, `petrelmesh-tray.exe`, static MSVC runtime `/MT` — zero C++ Redistributable required), documentation, and `petrelmesh.example.toml` into `C:\Program Files\PetrelMesh`.
  - Creates an initial `petrelmesh.toml` only if missing.
  - Lets you choose/customize the Windows Service name (default `petrelmesh`), registers the service with automatic startup, adds PetrelMesh to system `PATH`, creates Start Menu shortcuts, configures System Tray autostart on sign-in, and launches `petrelmesh-tray.exe`.
- **In-place upgrade (run the newer installer over an existing install):**
  - Cleanly closes `petrelmesh-tray.exe` and stops the existing Windows Service (waiting until stopped).
  - Replaces binaries and docs while **strictly preserving `petrelmesh.toml` and `logs\`**.
  - Updates the service registration (keeping custom credentials/recovery settings) and **automatically restarts the service** if it was running before the upgrade.
- **Unattended / scripted upgrade:**
  ```powershell
  .\PetrelMesh-<version>-Setup-x64.exe /VERYSILENT /SUPPRESSMSGBOXES /NORESTART
  ```
- **Uninstall:** Available from *Apps & Features* or Start Menu (`Desinstalar PetrelMesh`); stops and deletes the Windows Service and tray entry, and prompts interactively whether to preserve or remove `petrelmesh.toml` and `logs\`.

### Option B — ZIP and PowerShell script

Download and extract `petrelmesh-<version>-windows-x64.zip` (or build from source into `build/`), then open **PowerShell as Administrator**:

```powershell
Set-ExecutionPolicy -Scope Process Bypass
.\install-windows.ps1
```

What `install-windows.ps1` does automatically:
1. Copies `petrelmesh.exe`, `petrelmesh-tray.exe`, documentation, and `petrelmesh.example.toml` into `C:\Program Files\PetrelMesh` (customize with `-InstallDir`).
2. Creates `petrelmesh.toml` from the empty `petrelmesh.default.toml` if none exists (existing files are never overwritten).
3. Registers the Windows Service (`petrelmesh`, customize with `-ServiceName`).
4. Creates Start Menu shortcuts (`PetrelMesh Tray`, `PetrelMesh Configurator UI`) and registers the tray companion (`petrelmesh-tray.exe`) on user sign-in (`-EnableTrayAutostart:$false` to opt out).
5. Starts `petrelmesh-tray.exe` immediately (`-StartTray:$false` to skip).

### Useful Installer Flags

```powershell
# Custom path and custom service name
.\install-windows.ps1 -InstallDir "D:\Services\PetrelMesh" -ServiceName "petrelmesh-prod"

# Open Web Configurator immediately on a fresh installation
.\install-windows.ps1 -OpenConfigUI

# Uninstall Windows Service and shortcuts (preserves petrelmesh.toml and logs)
.\install-windows.ps1 -Uninstall

# Full removal including config and logs
.\install-windows.ps1 -Uninstall -RemoveFiles
```

### Managing via System Tray (`petrelmesh-tray.exe`)

Right-click the tray icon to:
- Open the Web Monitor or jump straight to **Nodos**, **Enlaces**, **Configuración General**, or **Logs**.
- Start / Stop / Restart the Windows Service.
- Open the local log directory or `petrelmesh.toml`.
- Launch the offline configurator (`petrelmesh ui`) before the service is started.

---

## 2. Linux (`systemd`) Installation

```bash
tar -xzf petrelmesh-*-linux-x64.tar.gz
cd petrelmesh-*-linux-x64
sudo install -m 0755 petrelmesh /usr/local/bin/petrelmesh
sudo useradd --system --home-dir /opt/petrelmesh --shell /usr/sbin/nologin petrelmesh || true
sudo mkdir -p /etc/petrelmesh /opt/petrelmesh/logs /var/log/petrelmesh
sudo cp petrelmesh.example.toml /etc/petrelmesh/petrelmesh.toml
sudo chown -R petrelmesh:petrelmesh /opt/petrelmesh /var/log/petrelmesh /etc/petrelmesh
sudo chmod 600 /etc/petrelmesh/petrelmesh.toml
sudo cp petrelmesh.service /etc/systemd/system/petrelmesh.service
sudo systemctl daemon-reload
sudo systemctl enable --now petrelmesh
```

Check logs and service health:

```bash
sudo systemctl status petrelmesh
journalctl -u petrelmesh -f
curl -s http://127.0.0.1:8090/api/health
```

The API answers in English; with the header `X-PetrelMesh-Language: es` its messages come in Spanish.

---

## 3. Preparing the databases

After editing `petrelmesh.toml`, or adding nodes and links in the web configurator:

1. **Prepare every node.** Creates the `REPL_*` tables, the replication user (if it does not exist and there is an administrator password) and one trigger per replicated table:
   ```bash
   petrelmesh init-db --config petrelmesh.toml
   ```
   Read its notices. For each node it lists:
   - the tables that will **not** replicate, and why ([what to do](configuration.md#tables-that-cannot-replicate));
   - the permissions that the replication user lacks, as `GRANT` statements ready to run. PetrelMesh does not run them. Firebird names some of them one at a
     time, so repeat the command until it lists none;
   - the triggers of the application that would alter the rows that arrive (step 2);
   - the programs that were connected while the triggers changed (step 4).

   It can be repeated at any time, and it has to be after changing tables, columns or links. If a node could not be prepared, the others continue and the exit code is 1.

2. **Check the business triggers.** Rows written by PetrelMesh fire the triggers of the target. A trigger that, for example, updates a stock was
   already run in the source, and would do it twice:
   ```bash
   petrelmesh audit-triggers --config petrelmesh.toml
   ```
   Lists the triggers without a guard, and exits with code `2` if there are any. With the guard, a trigger does nothing when it is PetrelMesh that writes:
   ```sql
   IF (RDB$GET_CONTEXT('USER_SESSION', 'PETRELMESH_ACTIVE') = '1') THEN EXIT;
   ```

   | The trigger... | Guard |
   | :--- | :--- |
   | sets a column of the row (`NEW.CHANGED = CURRENT_TIMESTAMP`), or updates its own table | **Necessary.** Without it, the row that arrives is altered and the nodes stay different. `init-db` lists these |
   | writes in other tables that are also replicated | Necessary: their changes arrive on their own |
   | fills something that each node keeps for itself, such as a local log | No, or the log will lack what comes from other nodes |

   `--patch` adds the guard to **all** the triggers listed, so review them first.

3. **Check the sequences.** Two nodes that generate the same key create one row instead of two:
   ```bash
   petrelmesh audit-sequences --config petrelmesh.toml
   ```
   Marks the sequences with `INCREMENT 1`. Give each node a different range or a step equal to the number of nodes with different starting values.

---

## 4. First start

4. **Restart the applications** that were connected during `init-db`, connection pools included. Firebird does not run a new trigger in statements that were already prepared, so what those
   programs write **is not replicated until they reconnect**. `init-db` names them.

5. **Start PetrelMesh:**
   ```bash
   petrelmesh run --config petrelmesh.toml      # or start the Windows service / systemd unit
   petrelmesh status --config petrelmesh.toml
   ```
   Tables that are empty in one node are copied whole. If the nodes had different rows and `initial_sync` is `ask`, the link shows that it is waiting for a decision. Look at the
   differences with `compare`, make a backup, and answer in the panel or with:
   ```bash
   petrelmesh sync --config petrelmesh.toml --link HQ-TO-BRANCH_A --mode merge     # keep the rows of both
   petrelmesh sync --config petrelmesh.toml --link HQ-TO-BRANCH_A --mode replica   # the source is right
   ```
   `replica` **deletes** the rows that exist only in the target, except those written after `init-db`.

Applications can keep writing during all this.

---

## 5. Permissions

- **Applications** need nothing new. The permissions to note changes belong to the triggers.
- **Replication user** (`REPLIC` by default): `init-db` gives it the control tables. On the business tables it needs `SELECT` where the node only sends, and `SELECT, INSERT, UPDATE, DELETE`
  where it receives. Firebird also asks for permissions on what the business triggers of those tables use. `init-db` and the panel check both.
- **Administrator** (`sysdba_user`): only for `init-db` and `audit-triggers --patch`. The service does not use it, so its password can be removed from the file afterwards.

---

## 6. Daily operation

### State of the links

`petrelmesh status` and the panel show, for each link, whether its nodes are reconciled, how many rows wait to be sent, how many could not be applied and how many conflicts wait for a review.
Pausing a link in the panel lasts until it is resumed or the service restarts.

### Rows that could not be applied

They do not stop the others, they are retried on their own, and they do not expire. Each attempt uses the row as it is at that moment.

```bash
petrelmesh owed --config petrelmesh.toml            # list them, with the error
petrelmesh owed --config petrelmesh.toml --retry    # try again now, after solving the cause
```

A row that was in use is written within a few seconds. The usual causes of the rest are a missing permission, two rows with the same unique value in different nodes, and a table
whose structure differs between nodes.

### Conflicts

```bash
petrelmesh conflicts --config petrelmesh.toml [--all]
petrelmesh conflicts --config petrelmesh.toml --node HQ --id 42 --resolve    # the result is right
petrelmesh conflicts --config petrelmesh.toml --node HQ --id 42 --restore    # write the edit that lost, as a new edit
```

Without `--all`, only the ones that wait for a review (`conflict = "manual"`) are listed. All of them are kept for `retention_days`, and the ones waiting for a review, until they get it.

### Checking that two nodes hold the same data

```bash
petrelmesh compare --config petrelmesh.toml --link HQ-TO-BRANCH_A [--table CUSTOMERS]
```

Reads both nodes and lists the rows that exist on one side only or differ, with the columns involved. It never writes, and it can run while replication is active: rows that differ are looked
at again after `--wait` seconds (up to three times), and those that became equal are counted as in transit.

| Option | Default | Meaning |
|---|---|---|
| `--limit` | `20` | Differing rows listed per table |
| `--max` | `1000` | Differences after which the search stops in a table (the report then says "at least") |
| `--wait` | `5` | Seconds before looking again at differing rows; `0` reports the first read |
| `--digest` | `auto` | Where digests are computed. `server` (Firebird 4+, equal charsets) keeps rows off the network but costs the servers about three times more CPU; `auto` uses it on slow networks and for tables with BLOBs |

Exit code: `0` no differences, `2` differences, `1` error. Notes:

- Tables without a key, or missing in the target, are listed as not compared, and so are the columns that the link does not replicate. They do not affect the exit code.
- Extra rows in the target count as differences.
- If the link has rows to send or to apply, the report says so: part of the differences may just be delay.

To correct what it finds, use `petrelmesh sync --link ... --mode ...`. It respects the versions: only the rows that no version settles follow the mode.

### Changing the structure of the tables

DDL is not replicated: run it in every node. For a new column, first in the nodes that receive. PetrelMesh releases the tables a few seconds after the last change; if Firebird still says that the
object is in use, pause the link. Run `init-db` afterwards, and restart the applications that it names.

---

## 7. Backups and restores

- Make backups with `gbak` as always. The control tables are part of the database and **must be restored with it**.
- **Restoring a node** needs no special step. PetrelMesh notices when it connects, and the other nodes give back what the restored one lost. What had been edited in that node after the backup and had not been sent is lost, as in any restore.
- **`retention_days` has to be longer than the age of the oldest backup that you would restore**, counting also the time that the node is disconnected.
- **To create a new node from a backup of another one,** restore it, add the node and its links to the configuration, and start. The copy is recognized by its name and gets an identity of its own.

---

## 8. Troubleshooting

| What you see | What it means |
| :--- | :--- |
| The node is not prepared to replicate | Run `init-db` for that node. |
| Changes made by one program do not arrive | It was connected before the triggers were created. Restart it. What it wrote meanwhile appears in `compare`. Correct it with `sync --mode merge` on the link that **leaves** from that node: where a row differs, the one of the source stays. |
| Changes take as long as `poll_interval_ms` | Firebird events do not arrive: set `RemoteAuxPort` in `firebird.conf` and open that port. |
| The clock of the server differs | Synchronize it (NTP). Beyond `clock_max_sec` the node does not send. |
| Another PetrelMesh attends these nodes | The same links are running in the computer that the message names. Only one works at a time; this one takes over if the other stops. After a crash it can take 40 seconds. |
| The link waits for a decision | See [First start](#4-first-start). |
| The control tables grow | A neighbour does not answer, and its confirmation is awaited until `max_offline_days`. Remove the links of nodes that will not return. |

---

## 9. Web panel security

The panel listens only on `127.0.0.1` by default. To open it to other computers, `[web].auth_token` is mandatory, and it is advisable to put it behind a proxy with HTTPS: the panel itself serves plain HTTP.

With the proxy in the same computer, leave `host` as it is and say which address the browsers use:

```toml
[web]
host = "127.0.0.1"
auth_token = "env:PETRELMESH_TOKEN"
public_url = "https://panel.example.com"
```

For example, with nginx:

```nginx
server {
    listen 443 ssl;
    server_name panel.example.com;
    ssl_certificate     /etc/ssl/panel.crt;
    ssl_certificate_key /etc/ssl/panel.key;

    location / {
        proxy_pass http://127.0.0.1:8090;
        proxy_set_header Host $host;
    }
}
```

Requests that change something are also rejected when they come from another site.
