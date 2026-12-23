# How PetrelMesh works

PetrelMesh keeps the same rows in several Firebird databases while applications write in all of them. It is one process,
outside the servers: it needs no Firebird plugin, and Firebird 3, 4 and 5 can take part in the same network.

## 1. The idea

A change is not an event to replay in order. It is a **row that has a new version**, and what travels is the row as it is
now. The work is split in two moments:

1. **The application only notes** which row it touched, with an `INSERT` that nobody else writes, so it cannot collide.
2. **PetrelMesh numbers** those notes in a transaction of its own: each row gets a version, and each group of rows a batch
   number. Only one transaction at a time can number, so batch numbers become visible in order and without gaps, no matter how
   long or in which order the transactions of the application commit.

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

## 2. What is guaranteed, and what is not

As long as the nodes are connected by some path and no row is stuck because of an error:

- **Convergence.** Every node ends up with the same rows.
- **No steps back.** A node does not return to a value that it had already replaced.
- **The control tables do not add update conflicts to the application.** Capture only inserts rows with new keys. An insert can still fail for the usual reasons:
  no space left, or a user without permission.
- **Restoring a backup** of any node is detected, and the node recovers by itself what it lost.

Not guaranteed:

- **Keeping both edits** when two nodes change the same row at the same time. One wins; the other is stored
  ([conflicts](#6-conflicts)).
- **The transaction boundaries of the source.** Changes arrive in groups. A link that is behind, or a row that has to wait, can
  make rows of the same transaction arrive at different moments.
- **Never making the application wait.** PetrelMesh is one more writer: while it writes a business row, an application that
  wants that same row waits or gets an update conflict, as with any other user. Its transactions are short, and it never waits
  for the application: it gives up and tries later.
- **Structure and sequences.** DDL is not replicated, and two nodes that generate the same key create one row, not two. See
  `petrelmesh audit-sequences`.

## 3. Control tables

`petrelmesh init-db` creates them in every node. The application writes only to `REPL_CAPTURE`, through the trigger.

| Table           | One row per                   | Contents                                                        |
| --------------- | ----------------------------- | --------------------------------------------------------------- |
| `REPL_NODE`     | node (a single row)           | Identity, last batch, floor of the purge                        |
| `REPL_TABLE`    | table                         | Number used for it in the other tables, format of its key       |
| `REPL_CAPTURE`  | noted change                  | Table, key, operation, time, transaction                        |
| `REPL_VERSION`  | row changed lately            | Version, node that made it, batch, version it was based on      |
| `REPL_SEAL`     | batch                         | Random stamp, to recognize the batch after a restore            |
| `REPL_CURSOR`   | link that arrives here        | Last batch applied, last batch seen, state of the link          |
| `REPL_OWED`     | row that could not be applied | Attempts, next attempt, error                                   |
| `REPL_SCOPE`    | link that arrives and table   | Table and columns that the link was reconciled with             |
| `REPL_ACK`      | link that leaves from here    | What the target has confirmed                                   |
| `REPL_CONFLICT` | conflict                      | Both versions, and the contents that lost                       |
| `REPL_CLAIM`    | pair of nodes                 | The process that attends the links between them                 |
| `REPL_IN`       | row being applied             | Temporary, visible only to the transaction that applies         |

### Keys

The key of a row is stored as **bytes**: its columns converted to text and separated by `|`. Inside a column, `\` is written `\s`
and `|` is written `\p`, so `('a|b')` and `('a', 'b')` are different keys, and a key can be split again: once a row is deleted, its
key is all that is left.

- Bytes and not UTF-8, because a column with charset `NONE` may hold anything, and converting it inside the trigger would
  give an error to the application.
- Each node computes its own keys. A key that arrives is split, converted to the types and charsets of the local table, and
  joined again.
- Values that Firebird considers equal give one key: trailing spaces are removed, case-insensitive columns are stored
  in upper case, and accents are removed if the collation ignores them. Which letters are the same depends on the collation (N and Ñ
  are in some of them), so the database is asked. A column that ignores case or accents has to ignore them in both nodes.

A table is rejected by `init-db`, with the reason, when it has no key, when a key column is `FLOAT`, `DOUBLE PRECISION`, `DECFLOAT`, a
BLOB or has a time zone, or when the key could be too long for an index. The limit depends on the page size of the
database: 780, 1,600 or 3,200 bytes with pages of 4, 8 or 16 KB, counting texts twice because of the escapes.

### Versions

A version is a time (UTC milliseconds × 65,536) and the identity of a node. The greater time wins; between equals, the older
identity. The comparison is the same in every node, so all of them choose the same winner.

## 4. Capture

Each replicated table has one trigger, `REPL_CAP_<number>`, which runs last and inserts the key into `REPL_CAPTURE`. If the key of
a row changes, it notes the old one as deleted and the new one as written. When the link replicates only some columns, updates that leave them unchanged are
not noted.

- **No feedback loop.** While PetrelMesh applies a batch, the trigger ignores **only the exact change being applied**, which it
  finds in `REPL_IN`. Anything else caused by it, such as a `CASCADE` or a business trigger that writes in another table, is a change of
  this node and is captured.
- **One exception.** A trigger of the application that alters the very row being applied goes unnoticed, and the nodes would differ under
  the same version. `init-db` looks for those triggers and says how to exclude them.
- **The user does not matter.** The mark belongs to the transaction, so nothing depends on who is connected.
- **Portable SQL.** The triggers do not call functions that a database may have replaced with external ones of `ib_udf` or `fbudf`,
  as is common in databases that come from Firebird 1.x and 2.x.

Firebird keeps the triggers that a statement had when it was prepared. **An application that was already connected when a trigger
is created does not run it** for the statements that it had prepared: after `init-db`, applications have to reconnect.

## 5. Life of a change

**Numbering** (one thread per node, `snapshot`, no wait). Takes the next batch number; for each noted row, sets
`version = max(time of the note, previous version + 1)`; deletes the notes it saw; and also numbers what came from other nodes, **without
changing its version**, so that it can go on to the next ones. A row that is busy is left for the next round.

- `+ 1` makes an edit win over the value it replaced, even if the clock is slow.
- The time is that of the note. If PetrelMesh was stopped for two hours, what was edited then counts as edited then.

> **Central rule:** if a row has no notes waiting to be numbered, its contents are exactly what its version names.

So the same version means the same contents in every node, and comparing versions is enough to know what is missing.

**Sending** (`snapshot` in the source). Reads the rows with a batch greater than the cursor, in whole batches. First only keys and
versions travel; contents are read just for the rows that the target needs. A row with a note waiting is not sent, since its contents are newer than its
version: it is recorded as owed.

**Applying** (`read committed`, no wait, in the target):

1. Loads the batch in `REPL_IN` and locks the versions of those rows.
2. For each row decides: **apply**, **skip** (the same version or an older one) or **leave for later** (edited here and not numbered yet).
3. Writes the winners: inserts and updates from parents to children, then deletes from children to parents.
4. **Looks again after writing.** If somebody committed an edit of one of those rows in the meantime, undoes everything and repeats without it.
   The rows are now locked, so the answer is final.
5. Saves owed rows and cursor, and commits. **Rows and cursor are one transaction:** a crash cannot separate them.

Firebird 4 and 5 receive the rows in groups (`IBatch`); Firebird 3, one by one. Firebird details only the first errors of a group, so the other
rejected rows are repeated one by one: what to do with each depends on its error.

**Owed rows.** What could not be written is stored by key, not as an old event, and does not stop the rest. Every attempt uses the row as it
is at that moment. If the row was in use, it is tried again within a few seconds; if the target rejected it, the wait grows up to 10 minutes. They do
not expire.

**Permissions.** If the replication user lacks one in some table, only the rows of that table are owed. The link reconnects before trying them again, because Firebird tells
about a new permission only to new connections.

**Foreign keys.** If the parent of a row is missing, it is fetched from the same source, up to `fk_max_depth` levels. If a parent is deleted
in one node while another one gives it children, the parent stays and comes back everywhere: it is preferred not to lose data. If it had also been edited there, that edit stays too and is not a conflict.

**Swapped unique values** (row 1 takes the value of row 2 and the other way round) are resolved inside the batch. Two different rows that end up with
the same unique value in two nodes cannot be: the row stays owed, with the error, until somebody changes one of them.

**Forwarding.** What arrives is numbered and goes on to the other links of the node. A full mesh is not necessary: a line or a ring also converges.

## 6. Conflicts

Each version remembers the one it was **based on**. There is a conflict only when the target had an edit that the incoming one
did not know about; an ordinary later change is not one.

| `conflict` | What happens                                                                                       |
| ---------- | -------------------------------------------------------------------------------------------------- |
| `newest`   | The most recent edit stays (default)                                                               |
| `one_way`  | The source is always right. What is edited in the target is undone and stored                      |
| `manual`   | As `newest`, and the conflict stays open until somebody reviews it                                 |

The row that loses is stored complete in `REPL_CONFLICT`, in the node where it was edited. It can be written again, as a new edit, from
the panel or with `petrelmesh conflicts --restore`.

When `one_way` undoes an edit, the row gets a version above that edit, in the name of the source. The nodes further on may have received the edit
already, and otherwise they would keep it. What arrives in the target from a *third* node is not undone, so all the links that carry a table away from its source should be
`one_way` too; PetrelMesh warns about it at startup.

A "most important node" policy does not exist on purpose. If a node could win over a newer version, another one could go back to a value it had
already replaced, and the nodes would not converge.

## 7. Reconciling

One procedure covers a new link, a table that is added, a node that was restored and a node that comes back after a long
absence. Applications keep working meanwhile.

1. **Tables that are empty in one side** are copied whole, with their versions. Rows that refer to others of the
   same table are written once those are there, whatever the order in which they are read.
2. **In the others,** both sides are compared by digests, and row by row only where the digests differ.
3. **Each differing row** is decided:

| Situation                                      | Which one stays                                                                    |
| ---------------------------------------------- | ---------------------------------------------------------------------------------- |
| Both have a version                            | The greater one                                                                    |
| Only one has it                                | That one, if it is newer than all that the other has forgotten; if not, as below   |
| Neither has, or equal versions                 | `replica`: the source. `merge`: the rows of both, and the source where they differ |

4. The links start again from the first batch, so that both nodes learn every version that the other knows.

A row decided this way gets the **lowest version that settles it**, never the current time: with the current time, old contents would win over a legitimate edit
made in a third node.

`initial_sync = "ask"` stops at step 3 if some row depends on the last line of the table, and says how many there are. Nothing is modified before the answer.
In `one_way` tables the source is always right, but rows that were already different before the installation are asked about as well.

When a link starts to carry another table or another column, only those tables are reconciled. A row that travelled without the new column is taken from the node
where it was edited.

`petrelmesh compare` does the first half of this and only reports.

## 8. Restoring a backup

A restored node lost changes that others have, and is going to use again batch numbers that it had already used. It is detected each time a link connects:

- the target remembers the stamp of the newest batch it **saw** in the source; if that batch now has another stamp, or does not exist, the source went back;
- the source remembers what the target confirmed; if the cursor of the target is behind it, the target went back.

The node gets a **new identity** and the link is reconciled. The other nodes give back what was lost. What had been edited in the restored node
after the backup and never left it is gone, as in any restore. Edits that came back with the backup and lose against the others are stored as conflicts.

## 9. Forgetting

Versions are not kept forever, neither those of deleted rows nor those of living ones. A version is removed when it is older than `retention_days`,
no node owes it, and nobody can send something older any more. That is checked only with the direct neighbours, in two steps:

1. every neighbour confirmed up to batch *B*;
2. after that, this node consumed everything that each neighbour had already numbered.

A node remembers the greatest version it has forgotten (its **floor**), which is what allows to decide correctly when it is reconciled.

What a neighbour confirmed does not count if it was restored since then, or while both are being reconciled.

A neighbour that does not answer, or that was never there, holds this back for `max_offline_days`. Then it stops being waited for, and will be reconciled in full when it returns.

**`retention_days` has to be longer than the age of the oldest backup that would be restored**, plus the time that the node is
disconnected. Beyond that the nodes also converge, but rows deleted long ago may be decided by `initial_sync`, or an edit that never
arrived may be taken for one that was already deleted. It is kept as a conflict.

## 10. Clocks

The clock decides only between edits made **without knowing each other**; the others are ordered by `+ 1`. Even so, PetrelMesh measures the
difference between each server and its own computer, and corrects it when numbering. It warns from `clock_warn_sec`, and from `clock_max_sec` it stops numbering in that node:
the application keeps working and its notes wait.

Firebird 3 has no time zones, so there the correction also removes the local zone, which has to be a multiple of 15 minutes from UTC.
For that reason a clock that is wrong by exactly 15, 30 or 60 minutes cannot be told from another time zone there: keep those servers synchronized.
Edits noted before a daylight saving change and numbered after it count one hour off.

## 11. The process

One process attends every link of the configuration: one thread per node, which numbers and purges, and one per link. A change is noticed at once through Firebird
events, or at most after `poll_interval_ms`. Tables and columns are read again every 5 minutes, and at once if a statement fails.

**Only one process attends the links between two nodes**, because two of them reconciling at once is not safe. The one that does it says so in `REPL_CLAIM`, in the
node whose name goes first, every 5 seconds. Another process that has the same links does nothing with them, and says which computer has them. It takes them at
once when the first one is stopped, or after 40 seconds without news if it died. A process that could not renew its claim for 25 seconds stops by itself before
another one can start. Each process measures these times with its own watch, so the clocks do not matter. This makes a second PetrelMesh a **standby**: start the same
configuration in another computer and it takes over when the first one fails.

It recognizes the nodes by their names, so all the configurations must give each database the same `id`. For the same reason both directions between
two nodes go in the same configuration.

Links between nodes with different charsets use a UTF-8 connection, and Firebird converts the texts.

## 12. How it is tested

- **Model** (`tests/model.cpp`): the algorithm alone, with 2 to 5 nodes, random topologies, wrong clocks, lost and late messages, failures, purges
  and restored backups. It also runs with each rule removed, to check that the rule is needed and that the model would notice. Some rules fail once in tens of thousands of
  runs, which is why they have to be tested this way.
- **Replication** (`tests/test_replication_fb.cpp`) and **tools** (`tests/test_tools_fb.cpp`): the real engine on real databases, with Firebird
  3, 4 and 5.
- **Endurance** (`tests/soak-mixed.ps1`): a ring of four nodes with Firebird 3, 4, 5 and 5 under a random load that collides on purpose, with
  rollbacks and long transactions. Meanwhile it kills the replicator and the servers over and over, and restores an old backup of one node. At the end all of
  them must have the same rows, with nothing left to apply. It lasts as long as it is told.
- **Speed** (`tests/bench-multinode.ps1`): from 2 to 8 nodes, all linked with all. `tests/bench-trigger.ps1` measures what the trigger costs to the application
  ([results](paper.md#65-what-the-trigger-costs-to-the-application)).
- **Without Firebird** (`tests/test_main.cpp`): configuration, keys, log files.
