# Configuration Reference (`petrelmesh.toml`)

PetrelMesh uses one TOML file. Any password or token can be `env:NAME` (for example `password = "env:FB_REPL_PASS"`): it is read from
that environment variable, and the file does not contain it.

The [example file](../config/petrelmesh.example.toml) shows every option in place. The web configurator writes the same file.

---

## `[general]`

| Key | Default | Description |
| :--- | :--- | :--- |
| `instance_name` | `"petrelmesh"` | Name shown in the logs and in the panel. |
| `gc_interval_sec` | `300` | How often (seconds) the control tables are cleaned of what every node already has. |
| `retention_days` | `30` | How long (days, at least 1) deletions and reviewed conflicts are remembered. **It has to be longer than the age of the oldest backup that you would restore.** |
| `max_offline_days` | `30` | A neighbour that has not been heard from for this long, or was never there, stops holding back the cleanup. When it returns, it is reconciled in full. |
| `clock_warn_sec` | `2` | Warns when the clock of a server is this far from the one of the computer that runs PetrelMesh. The difference is corrected anyway. |
| `clock_max_sec` | `300` | Beyond this difference the changes of that node are not numbered, and so not sent, because the clock decides which edit is the most recent. They wait in the database. |
| `use_events` | `true` | Learns about changes through Firebird events, without waiting for `poll_interval_ms`. Events use a second port, random by default: behind a firewall or in a container, set `RemoteAuxPort` in `firebird.conf` and open it. If they are not available, a warning is logged and changes are looked for every `poll_interval_ms`. |
| `fbclient_path` | `""` | Path to `fbclient.dll` / `libfbclient.so`, if it is not found by itself. |

---

## `[web]`

| Key | Default | Description |
| :--- | :--- | :--- |
| `enabled` | `true` | Serves the panel and the REST API. |
| `host` | `"127.0.0.1"` | Address to listen on. Any address that is not local requires `auth_token`. |
| `port` | `8090` | TCP port (`0` takes a free one). |
| `auth_token` | `""` | Bearer token for `/api/*`. Accepts `env:NAME`. |
| `public_url` | `""` | Address that browsers use when there is a proxy in front, for example `"https://panel.example.com"`. Without it the panel rejects those requests. Requires `auth_token`. |
| `language` | `"auto"` | Language of the commands and their errors, the panel and the Windows tray icon: `"en"`, `"es"` or `"auto"`, which follows the one of the system (of the browser, in the panel). The log is always in English, and the errors of Firebird stay as the server sends them. |

---

## `[logging]`

| Key | Default | Description |
| :--- | :--- | :--- |
| `level` | `"INFO"` | `TRACE`, `DEBUG`, `INFO`, `WARN` or `ERROR`. |
| `dir` | `"logs"` | Directory of the log files. |
| `max_file_mb` | `20` | Size at which a new file is started. |
| `max_files` | `10` | How many files are kept. |

---

## `[[nodes]]`

One block per database.

| Key | Default | Description |
| :--- | :--- | :--- |
| `id` | *(required)* | Name of the node, up to 32 characters. The database remembers it: with another name it counts as a new node, and is reconciled. |
| `database` | *(required)* | Firebird connection string (`host:path`, `host/port:path`, or an alias). |
| `user` | `"REPLIC"` | User that replicates. It needs permissions on the replicated tables; `init-db` checks them. |
| `password` | `""` | Its password. |
| `sysdba_user` | `"SYSDBA"` | Administrator, used only by `init-db` and `audit-triggers --patch`. |
| `sysdba_password` | `""` | Its password. If it is empty, those commands use `user`, which then has to be able to create tables and triggers. |
| `charset` | `"ISO8859_1"` | Charset of the connection. If the nodes of a link declare different ones, both connect with `UTF8` and Firebird converts the texts. In a database without a default charset (`NONE`), declare here the one in which its texts really are. |
| `wire_crypt` | `"Enabled"` | `Enabled`, `Legacy` or `Required`. |
| `auth_client` | `"Srp256,Srp,Legacy_Auth,Win_Sspi"` | Authentication plugins offered to the server. |
| `fbclient_path` | `""` | Client library to load, when `[general]` does not name one. A process loads only one. |

---

## `[[links]]`

One block per direction. Two nodes that both receive edits need two links, `A -> B` and `B -> A`.

| Key | Default | Description |
| :--- | :--- | :--- |
| `id` | *(required)* | Name of the link, up to 64 characters. The databases remember the link by it: if it is renamed, it starts as a new link. |
| `description` | `""` | Text shown in the panel. |
| `source`, `target` | *(required)* | Ids of the nodes. |
| `enabled` | `true` | `false` stops the link. The changes are still noted and numbered in its nodes. The cleanup does not wait for it, so it is reconciled when it is enabled again. |
| `poll_interval_ms` | `2000` | How often changes are looked for when no event announces them. |
| `batch_size` | `500` | Rows of each batch. |
| `conflict` | `"newest"` | What to do when both nodes edited the same row without knowing about each other. See below. |
| `initial_sync` | `"ask"` | What to do when the nodes already differ and nothing says which rows are right. See below. |
| `fk_max_depth` | `5` | Levels of missing parent rows that are fetched along with a row. |
| `use_batch_api` | `true` | Sends rows in groups (Firebird 4 and 5). Firebird 3 always works row by row. |
| `exclude_tables` | `[]` | Tables that this link does not replicate. |

**Rules.** There can be only one enabled link from one node to another. Both directions between two nodes have to be in the same configuration file. If several
processes have the same links, [only one attends them](architecture.md#11-the-process). The links do not need to form a full mesh: a node passes on what it receives, so a line `A - B - C` also converges.

### `conflict`

| Value | What stays |
| :--- | :--- |
| `newest` | The most recent edit. |
| `one_way` | What the source has. What is edited in the target is undone. |
| `manual` | The most recent edit, and the conflict stays open until somebody reviews it. |

In all of them the row that loses is stored complete, and can be written again with `petrelmesh conflicts --restore` or from the panel.
A deletion can lose too: if a parent row is deleted in one node while another one gives it children, the parent stays and comes back everywhere, whatever `conflict` says.
An ordinary change, made by somebody who had already received the previous one, is not a conflict.

`one_way` can be set in one direction only. A link without the opposite one should be `one_way`: with the others, an edit made in the target may win there and never reach the source.
PetrelMesh warns about it at startup. If the target passes the table on to other nodes, those links should be `one_way` too.

### `initial_sync`

A new link compares both nodes first. Tables that are empty in one side are copied whole. If other rows differ and no version says which one is right:

| Value | What happens |
| :--- | :--- |
| `ask` | The link stops, says how many rows there are, and waits for `petrelmesh sync --mode ...` or for the answer in the panel. Nothing is modified. |
| `replica` | In those rows the source is right. **The ones that exist only in the target are deleted.** What was edited in the target after the installation has a version, and stays if it is newer. |
| `merge` | The rows of both are kept. Where the same row differs, the one of the source stays. |

With links in both directions, set it in one of them and leave `ask` in the other. If both have `merge`, the link that comes first in the file decides which one is the source.

---

## `[[links.tables]]` (optional)

Without this list, every table with a primary key is replicated, except the ones in `exclude_tables`. With it, only the listed ones.

| Key | Default | Description |
| :--- | :--- | :--- |
| `source_table` | *(required)* | Table in the source. |
| `target_table` | same name | Table in the target. |
| `pk_columns` | primary key | Columns that identify a row, for tables without a primary key. They have to be `NOT NULL` and covered by a unique index or constraint. |
| `columns` | all | Columns to replicate. `["*"]` means all of them, except the computed ones. If the target passes the table on to other nodes, declare the same ones in those links; PetrelMesh warns about it at startup. |
| `column_map` | `{}` | Columns that have another name in the target. |
| `conflict` | that of the link | Policy for this table. |

```toml
[[links.tables]]
source_table = "PRODUCTS"
target_table = "ARTICLES"
columns = ["CODE", "NAME", "PRICE"]
column_map = { NAME = "TITLE" }
conflict = "one_way"
```

### Tables that cannot replicate

A row needs a key, or it cannot be found in the other node. `init-db` and the panel list the tables that will not replicate and the reason. For each one:

- add a primary key, or
- declare its unique columns in `pk_columns` (this needs a `[[links.tables]]` list), or
- add it to `exclude_tables`, and the notice disappears.

Look closely at history tables without a key that are filled by a trigger. Each node fills its own; and if that trigger has the
[replication guard](installation-and-operations.md#3-preparing-the-databases), the changes that arrive from other nodes are not written in it.

Key columns cannot be `FLOAT`, `DOUBLE PRECISION`, `DECFLOAT` or `BLOB`, or have a time zone. If the collation of one ignores case or accents, it has to do so in both nodes. The key also has a maximum length, which
depends on the page size of the database ([details](architecture.md#keys)).

After changing tables, columns or links, run `petrelmesh init-db` again: it updates the triggers. Then applications have to
[reconnect](installation-and-operations.md#4-first-start).
