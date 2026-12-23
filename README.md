<p align="center">
  <img src="docs/assets/petrelmesh-banner-dark.jpg" alt="PetrelMesh — Resilient Multi-Master Replication Engine for Firebird" width="100%" />
</p>

# PetrelMesh — multi-master replication for Firebird 3, 4 and 5

PetrelMesh keeps the same rows in several Firebird databases while applications write in all of them. It is one native C++20 program that runs outside the servers,
with nothing to install in them besides its tables and triggers. Firebird **3.0, 4.0 and 5.0** can take part in the same network, so servers can be upgraded one at a time.

> **This is a beta (0.9.0).** The method is tested with a simulator and with real Firebird 3, 4 and 5 databases, under crashes and restored backups
> ([results](docs/paper.md#6-evaluation)), but it has not yet run for months in production. Try it with copies of your databases, keep your backups, and
> [tell us what you find](#feedback).

> **Why not Firebird's built-in replication?** The one in Firebird 4 and 5 goes from a primary to a replica, and both need compatible versions. PetrelMesh is for
> nodes that all receive edits, that have different versions of Firebird, or that share only some tables or columns.

---

## What it does

- **Every node ends up with the same rows**, in any connected topology: two nodes, a star, a line, a ring or a full mesh. What a node receives goes on to its neighbours.
- **It does not disturb the application.** Its trigger only inserts a note of which row changed; PetrelMesh numbers and sends it in its own transactions. When it finds a row in use, it is PetrelMesh that gives way.
- **It knows a conflict from an ordinary change.** Each version remembers the one it was based on. The most recent edit stays, or the one of the source in tables marked `one_way`. The edit that loses is stored complete, and can be written back.
- **It recovers from a restored backup by itself.** It notices that a node went back in time, and the others give back what was lost.
- **It starts with what there is.** Empty tables are copied whole; between nodes that already have data, it finds the rows that differ. If nothing says which ones are right, it asks before touching anything.
- **One bad row does not stop the rest.** It waits aside with its error, and is retried with its current contents until it can be written.
- **It fetches missing parents** when a foreign key needs them, and resolves unique values that two rows exchange.
- **It tells what will not work, when configuring:** tables without a primary key, permissions that are missing (with the `GRANT` statements), triggers that would make the nodes differ, and programs that have to reconnect.
- **It checks itself.** `petrelmesh compare` reads both nodes and lists the rows that differ, and in which columns, while replication is running.
- **Its tables do not grow without limit.** Old versions are removed when no neighbour can need them.
- **It allows a standby.** With the same configuration in two computers, one works and the other takes over if it fails.

It includes a web panel with configurator, in English and Spanish, a REST API, a Windows service with a tray icon, and a `systemd` unit.

### What it does not do

- The languages are mixed for now: the commands answer in Spanish, and the configuration errors and the log are in English. The web panel is
  complete in both.
- When two nodes edit the same row at the same time, one edit stays; it does not merge columns.
- It does not replicate `CREATE`, `ALTER` or `DROP`: changes of structure are made in each node.
- It does not prevent two nodes from generating the same key: use a different range or step in each one (`petrelmesh audit-sequences` checks it).

[How PetrelMesh works](docs/architecture.md) explains the guarantees and their limits.

---

## Quick start

Download it from the [releases page](https://github.com/jabrugger/PetrelMesh/releases): an installer and a ZIP for Windows, and a `tar.gz` for Linux.

1. **Configure.** Copy [petrelmesh.default.toml](config/petrelmesh.default.toml) (empty) or [petrelmesh.example.toml](config/petrelmesh.example.toml) (three nodes) to `petrelmesh.toml`, or do it all in the browser:
   ```cmd
   petrelmesh ui --config petrelmesh.toml
   ```
2. **Prepare the databases.** Creates the control tables, the replication user and the triggers, and tells what is missing:
   ```cmd
   petrelmesh init-db --config petrelmesh.toml
   ```
3. **Check the triggers and sequences of the application:**
   ```cmd
   petrelmesh audit-triggers --config petrelmesh.toml
   petrelmesh audit-sequences --config petrelmesh.toml
   ```
4. **Restart the applications that `init-db` names.** Firebird does not run a new trigger in statements that were already prepared, so until they reconnect their changes are not replicated.
5. **Start:**
   ```cmd
   petrelmesh run --config petrelmesh.toml
   ```
   or as a Windows service:
   ```cmd
   petrelmesh service install --config petrelmesh.toml --name petrelmesh
   petrelmesh service start --name petrelmesh
   ```
6. **Watch it** at `http://127.0.0.1:8090`, or with `petrelmesh status`. If the nodes had different rows, the link waits for an answer there or in `petrelmesh sync`.

The [installation and operations guide](docs/installation-and-operations.md) has every step in detail, including the Windows installer and Linux.

---

## Commands

| Command | What it does |
| :--- | :--- |
| `run` | Replicates, and serves the web panel |
| `ui` | Only the web panel, to configure |
| `init-db [--node ID]` | Prepares the databases. Repeat it after changing tables or links |
| `status` | State of each link |
| `sync --link ID [--mode replica\|merge]` | Reconciles both nodes of a link, answering which rows are right |
| `compare --link ID [--table T]` | Lists the rows that differ. Changes nothing |
| `owed [--retry]` | Rows that could not be applied yet |
| `conflicts [--all] [--node ID --id N --resolve\|--restore]` | Edits that lost against another one |
| `audit-triggers [--patch]`, `audit-sequences` | Checks of the schema of the application |
| `service install\|uninstall\|start\|stop` | Windows service |

---

## Firebird versions

| | 3.0 | 4.0 | 5.0 |
| :--- | :---: | :---: | :---: |
| Send and receive, in the same network | ✅ | ✅ | ✅ |
| Notice changes at once (events) | ✅ | ✅ | ✅ |
| Write in groups (`IBatch`) | row by row | ✅ | ✅ |
| `INT128`, `DECFLOAT` and time zones | not in the engine | ✅ | ✅ |

---

## Build

**Windows** (Visual Studio with C++20, CMake and Ninja; headers of Firebird 4 or later):

```cmd
call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat"
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

**Linux:**

```bash
sudo apt-get install -y cmake ninja-build g++ firebird-dev
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DFIREBIRD_INCLUDE_DIR=/usr/include
cmake --build build
```

In `build/`: `petrelmesh`, `petrelmesh-tray` (Windows) and the tests. The client library of Firebird is loaded at run time.

### Tests

```cmd
build\petrelmesh_unit_tests.exe
build\petrelmesh_replication_tests.exe
build\petrelmesh_tools_tests.exe
```

The first one needs nothing. The other two need a Firebird, embedded or on a server, given by the environment variables listed in [fb_test_env.hpp](tests/fb_test_env.hpp).

On Windows, `tests\get-firebird-portables.ps1` downloads the three versions without installing them, and `tests\soak-mixed.ps1` uses them for an
[endurance test](docs/architecture.md#12-how-it-is-tested).

---

## Documentation

- [How PetrelMesh works](docs/architecture.md)
- [Installation and operations](docs/installation-and-operations.md)
- [Configuration reference](docs/configuration.md)
- [Paper: the method, its guarantees and its measurements](docs/paper.md) ([en español](docs/paper.es.md))

## Feedback

[Open an issue](https://github.com/jabrugger/PetrelMesh/issues) with what you saw and what you expected. These help a lot:

- versions of Firebird, number of nodes and how they are linked;
- the output of `petrelmesh status`, and of `petrelmesh compare` if the nodes differ;
- the log around that moment, and the structure of the tables involved.

**Remove passwords, server names and private data first:** issues are public. Knowing that it worked, and with how many tables and rows, helps too.

## License

[MIT](LICENSE)
