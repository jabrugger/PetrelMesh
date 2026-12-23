# PetrelMesh: multi-master replication for Firebird with row versions

**Version described:** 0.9.0-beta · **Platform:** C++20, Windows and Linux · Firebird 3.0, 4.0 and 5.0 · [En español](paper.es.md)

## Abstract

PetrelMesh keeps the same rows in several Firebird databases while applications write in all of them. It does not replay a history of
events: each row has a **version**, and what travels is the row as it is. The application only notes which row it touched; an external
process numbers those notes in a transaction of its own, so batches become visible in order and without gaps. Of two simultaneous
edits, the most recent one wins in every node and the other one is kept. A single procedure covers the initial load, new nodes and
restored backups. The algorithm was checked with a randomized model, and the program with databases of the three Firebird versions
under crashes and restores.

## 1. Introduction

The replication included in Firebird since version 4 goes from a primary database to its replicas. It does not cover two common cases:

- several sites that write, each one in its own database;
- different versions of the server living together during a migration.

PetrelMesh deals with both. It is a process outside the servers: it needs no Firebird plugin, and uses `fbclient` like any application.

The difficulty of replicating from outside is **knowing what changed and in which order**. A number taken from a generator inside the
transaction of the application is not an order: transactions commit in another one, and a `ROLLBACK` leaves a number that never
appears. Whoever reads the sequence cannot tell a change that was undone from one that has not been committed yet. The proposal of
this work is that the application numbers nothing.

## 2. Model

A **node** is a database. A **link** carries changes from one node to another; two nodes that replicate each other have two links.
The topology can be any connected one: pair, star, line, ring or mesh.

A **version** is a pair *(time, node)*. The time is the UTC milliseconds multiplied by 65,536, which leaves room for a counter. The
greater time wins and, if they are equal, the oldest node identity. It is a total order, and every node computes it in the same way.

The system rests on one invariant:

> If a row has no notes waiting for a number, its contents are exactly those that its version names.

So the same version means the same contents in any node, and comparing versions is enough to know what is missing.

## 3. Architecture

```mermaid
flowchart LR
  APP[Application] -->|writes| T[Business tables]
  T -->|trigger: only INSERT| C[REPL_CAPTURE]
  C -->|numbering| V[REPL_VERSION: version and batch of each row]
  V -->|one cursor per link| L[Link]
  T -->|contents, only when needed| L
  L -->|rows + cursor in one transaction| D[(Target)]
  D -->|what arrives is numbered too| D2[Other nodes]
```

One process attends the whole configuration, with a thread per node, which numbers and purges, and one per link. If there is another
process with the same links, it waits as a standby. Changes are noticed through Firebird events or, when these are not available, by polling.

The control tables are in every node. The application writes only in `REPL_CAPTURE`, and always new rows.

| Table                     | Purpose                                                   |
| ------------------------- | --------------------------------------------------------- |
| `REPL_CAPTURE`            | Notes of the application                                  |
| `REPL_VERSION`            | Version, batch and base version of each changed row       |
| `REPL_NODE`, `REPL_SEAL`  | Identity of the node, last batch, and stamp of each batch |
| `REPL_CURSOR`, `REPL_ACK` | How far each link got, in the target and in the source    |
| `REPL_SCOPE`              | Tables and columns that each link was reconciled with     |
| `REPL_OWED`               | Rows that could not be applied yet                        |
| `REPL_CONFLICT`           | Edits that lost, with their contents                      |
| `REPL_CLAIM`              | Process that attends the links between two nodes          |
| `REPL_TABLE`, `REPL_IN`   | Replicated tables; batch in progress (temporary)          |

## 4. Method

### 4.1 Capture

Each replicated table has a trigger that inserts the key of the touched row in `REPL_CAPTURE`. It updates no shared row, so it cannot
cause an update conflict between transactions of the application.

While a batch is being applied, the trigger ignores **only the exact change being applied**. A cascade, or a business trigger that
writes in another table, are changes of that node and are captured. This avoids the loop without losing side effects.

The key is stored as bytes, with its columns converted to text and separated without ambiguity. Values that Firebird considers equal
must give the same key, so trailing spaces are removed, and case and accents are normalized when the collation ignores them; which
letters are equivalent is asked to each database.

### 4.2 Numbering

In a `snapshot` transaction, the thread of the node takes the next batch number from a locked row and gives each noted row

*version = max(time of the note, previous version + 1)*.

- As only one transaction at a time can number, **batches become visible in order and without gaps**, no matter how long the
  transactions of the application last or in which order they commit.
- The `+ 1` makes an edit win over the value it replaced even if the clock is late.
- What arrives from other nodes also gets a batch, **without changing its version**, and so goes on to the others.

### 4.3 Sending and applying

Keys and versions travel first, and the contents only of the rows that the target needs. A row with pending notes is not sent,
because its contents are newer than its version.

In the target, a transaction that never waits:

1. locks the versions of the rows of the batch;
2. decides for each one: apply, discard as old, or postpone because it has a local edit without a number;
3. writes inserts and updates from parents to children, and deletes from children to parents;
4. **looks again after writing**. If somebody committed an edit of those rows in the meantime, it undoes everything and repeats without
   them. The rows are already locked, so the second answer is final;
5. saves the cursor and commits.

Rows and cursor belong to the same transaction: a crash cannot separate them, and there are no lost or repeated batches.

What could not be written is stored by key in `REPL_OWED`, does not stop the rest, and is retried with the contents of that moment. If
the parent of a foreign key is missing, it is fetched from the same source.

### 4.4 Conflicts

Each version remembers the one it was based on. There is a conflict only if the target had an edit that the incoming one did not
know; an ordinary later change is not one.

| Policy    | Result                                                                  |
| --------- | ----------------------------------------------------------------------- |
| `newest`  | The most recent edit stays (default)                                    |
| `one_way` | The source is always right                                              |
| `manual`  | As `newest`, and the conflict stays open until somebody reviews it      |

The edit that loses is stored complete and can be restored as a new one. There is no policy of priority between nodes: if a node could
win over a later version, another one could go back to a value already replaced, and there would be no convergence.

### 4.5 Reconciling

A single procedure covers a new link, an added table, a restored node and one that returns after a long absence. Tables that are empty
in one side are copied whole, with their versions. In the others, digests of groups of keys are compared and, only where they differ,
row by row. Applications can keep writing.

The greater version decides each difference. If only one side has one, it wins when it is newer than everything that the other side has
already forgotten. When no version is enough to decide, the operator answers: `replica` (the source is right) or `merge` (the rows are
joined). Until then, nothing is modified. Neither answer overwrites an edit that has a newer version.

The decided row gets the **lowest version that settles the difference**, not the current time. With the current time, old contents
could win over a legitimate edit made in a third node.

### 4.6 Restoring a backup

A restored node lost changes and is going to reuse batch numbers. Each batch has a random stamp, and the target remembers that of the
newest one it **saw**. If on connecting that stamp is missing or is another one, the source went back in time; if the cursor of the
target is behind what the source had confirmed, the target did. The node then takes a new identity and is reconciled, and the others
give back what it lost.

### 4.7 Purge

A version can be forgotten when it is older than the retention, nobody owes it and no node can send anything older. This is checked
only with the direct neighbours: all of them confirmed up to batch *B* and, after that, this node consumed what each one had already
numbered. The confirmation of a neighbour that was restored is not valid. Each node remembers the greatest version it forgot, which
reconciling uses.

### 4.8 Clocks

The clock decides only between edits made without knowing each other. The difference of each server is measured, and corrected when
numbering. If it is excessive, that node stops numbering: the application goes on working and its notes wait.

## 5. Guarantees and limits

If the nodes are connected by some path and no row is stuck because of an error:

| Guaranteed                                                    | Not guaranteed                                                              |
| ------------------------------------------------------------- | --------------------------------------------------------------------------- |
| Convergence: all of them end up with the same rows            | Keeping two simultaneous edits in the row: one wins and the other is stored |
| No return to a value that the node had already replaced       | The limits of the source transaction: changes arrive in groups              |
| Capture adds no update conflicts to the application           | That the application never waits: the replicator is one more writer         |
| Recovery after restoring a backup within the retention        | Replicating DDL, or preventing two nodes from generating the same key       |

After a restore the final result is guaranteed, not each intermediate step; what was edited after the backup and never left the node is
lost, as in any restore. Also:

- each table needs a primary key, or declared unique columns, of an exact type;
- a business trigger that alters the same row being applied is not noticed and can leave nodes different; `init-db` looks for them;
- only one process attends the links between two nodes, and recognizes them by their names in the configuration;
- if a node deletes a parent and another one gives it children, the parent comes back: it is preferred not to lose data;
- a link that carries only some columns breaks «same version, same contents» if the target forwards that table with others.

## 6. Evaluation

Results of 23 December 2026, with Firebird 3.0.14, 4.0.7 and 5.0.4, all in one computer with Windows 11.

### 6.1 Model of the algorithm

`tests/model.cpp` simulates from 2 to 5 nodes with random topologies, wrong clocks, late messages, failures, purges and restores. At the
end it demands the same rows in every node, no causality lost and no version with two contents. It also runs with each rule removed,
to check that the rule is needed and that the model would notice.

With all the rules, **0 failures in 450,000 runs**: 150,000 without restores, 150,000 with recent backups and 150,000 with backups older
than the retention. The 16 variants that lack a rule are detected:

| Rule removed                                       | Failures in 150,000 |
| -------------------------------------------------- | ------------------- |
| Do not send rows with edits without a number       | 125,287             |
| Look for edits without a number before applying    | 106,493             |
| The version rules over the priority of a node      | 96,568              |
| Purge only with the confirmation of the neighbours | 76,823              |
| Read all the versions again after reconciling      | 14,924              |
| `previous version + 1`                             | 4,154               |
| Purge only after consuming what was incoming       | 2,045               |
| Reconcile with the lowest possible version         | 957                 |
| Detect restores                                    | 888                 |
| Copy the rows with their versions                  | 93                  |
| Respect what was forgotten when reconciling        | 28                  |
| Do not assume that the author keeps its own        | 24                  |
| Note the skipped rows                              | 10                  |
| Tell the other neighbours after a copy             | 8                   |
| Remember the batch seen, not the one applied       | 4                   |
| Number what was restored before reconciling        | 1                   |

The last ones are the most important: in production they would appear rarely and without an explanation.

### 6.2 Endurance

`tests/soak-mixed.ps1` sets up a ring with Firebird 3, 4, 5 and 5 under a load that collides on purpose, with rollbacks and long
transactions. Meanwhile it kills the replicator and the servers without warning, and restores an old backup of a node.

| Runs | Total time | Transactions | Forced terminations of the replicator | Forced terminations of Firebird | Backups restored  | Result                       |
| ---- | ---------- | ------------ | ------------------------------------- | ------------------------------- | ----------------- | ---------------------------- |
| 4    | 26 min     | 62,560       | 35                                    | 13                              | 4 (FB 3, 4 and 5) | All four nodes equal, always |

The forced terminations are caused by the test; they are not failures of the programs.

### 6.3 Real data

With copies of a production database of 40 tables, FB3 ↔ FB5 and FB5 ↔ an empty database were replicated. The 34 tables with a primary
key ended up equal in the three nodes after the initial copy, edits that collided in all of them, 1,281 deletions, and killing the
process in the middle of the changes. The other 6 were reported when configuring.

A production database of 116 tables and 28 million rows was also tried, with Firebird 5. One of the tables has no primary key and was left out.

| Step                                               | Time       | Memory | Result                                    |
| -------------------------------------------------- | ---------- | ------ | ----------------------------------------- |
| Reconciling two equal copies                       | 5 min 44 s | 22 MB  | No differences                            |
| Edits in both nodes, 44 tables (63,138 versions)   | 23 s       | 37 MB  | 20,921 conflicts stored; 115 tables equal |
| Copying everything to an empty database            | 47 min     | 41 MB  | 114 tables equal and one different        |

The different table has a trigger of the application that rewrites the date and the user of each row that arrives. `init-db` had warned about it.

### 6.4 Speed

Full mesh, one Firebird 5 server per node, 20,000 rows of a narrow table (`tests/bench-multinode.ps1`). Each row counts once per target.

| Nodes / links | Copy (rows/s) | Changes (rows/s) | Writing at the same time (rows/s) | Median / maximum latency | Memory |
| ------------- | ------------- | ---------------- | --------------------------------- | ------------------------ | ------ |
| 2 / 2         | 12,359        | 8,354            | 5,832                             | 8–11 / 17–190 ms         | 45 MB  |
| 3 / 6         | 22,244        | 11,157           | 11,402                            | 7 / 16 ms                | 98 MB  |
| 4 / 12        | 26,363        | 18,189           | 10,369                            | 7 / 33 ms                | 157 MB |

At rest it used between 0.1 and 0.6 % of CPU. These are few runs in a single computer and without a network in between: read them as
orders of magnitude.

### 6.5 What the trigger costs to the application

`tests/bench-trigger.ps1` runs the same statements with the trigger inactive and active, inside the server, on a table of 10 columns with a
primary key and two indexes. Microseconds per row, median of 5 rounds:

| Work                           | FB 5: without → with | FB 4: without → with | FB 3: without → with |
| ------------------------------ | -------------------- | -------------------- | -------------------- |
| Insert, one transaction        | 11 → 24              | 12 → 25              | 12 → 24              |
| Update, one transaction        | 7 → 20               | 7 → 21               | 7 → 21               |
| Delete, one transaction        | 4 → 18               | 4 → 17               | 4 → 17               |
| Update, a transaction per row  | 413 → 723            | 352 → 806            | 313 → 653            |

Each written row costs **about 13 µs more**. In massive work inside the server, which does little else, that multiplies the time by 2 to 4.5. In very
short transactions what weighs is the commit, which has more pages to write to disk: **0.3 to 0.5 ms more**. An application that sends its
statements one by one over the network also pays the round trips, so it notices proportionally less.

### 6.6 What remains to be checked

- A whole week of load, and the purge with data that is really older than 30 days.
- A power cut: killing processes does not test the disk or its cache.
- The speed between different computers.
- The model does not include foreign keys or unique values; those cases are only tested on Firebird.

## 7. Alternatives considered

| Alternative                                 | Why not                                                                             |
| ------------------------------------------- | ----------------------------------------------------------------------------------- |
| The trigger writes the version              | It adds a shared row, and with it new errors in the application                     |
| Numbering in an `ON TRANSACTION COMMIT` trigger | It forces transactions to commit one at a time                                  |
| Commit number of Firebird                   | It does not exist in FB3                                                            |
| Replication plugin of the server            | It runs inside the server, which an error would stop, and does not exist in FB3     |
| An outbox per link                          | It multiplies the writes by the number of links; one batch and a cursor are enough  |
| A vector of versions per node               | It grows with the nodes; the base version is enough to detect conflicts             |

## 8. Conclusion

Separating the note, made by the application, from the numbering, made by the replicator, removes the problem of the commit order
instead of managing it. With versioned rows, sending again, retrying, adding a node and recovering from a backup are no longer special
cases: all of them consist of comparing versions. The price is explicit: only one of two simultaneous edits stays, and the source
transaction is not preserved. Versioning by column, for the tables that need it, remains as future work.

How it works in detail is in [How PetrelMesh works](architecture.md), and how to set it up in
[Installation and operations](installation-and-operations.md).
