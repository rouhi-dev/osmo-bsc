# A-worker pool: architecture

Several supervised processes run the SIGTRAN stack of the A interface, one per `cs7` instance. The variant with exactly
one worker is maintained on the branch `a-worker-single-1.14`. The `PHASE2_*.md` files record the design and its decisions;
this file describes what is implemented, and is right where they differ.

## Processes and links (`mode supervisor`)

```
  osmo-bsc                          bsc-aworker (Supervisor)
  BSSAP, conn FSMs, RESET,          pool life cycle, session, operator
  paging, Abis, MGW,                no SIGTRAN, no network socket
  link selection                         |          |          |
     |  |  |                             |          | control  | control (socketpairs)
     |  |  +------ session --------------+          |          |
     |  |          (SEQPACKET, supervisor-socket)   |          |
     |  +--------- data 0 --------------------- worker 0       |      cs7 instance 0 ---- STP / MSC
     +------------ data 1 -------------------------------- worker 1   cs7 instance 1 ---- STP / MSC
                   (socketpairs, one end by SCM_RIGHTS in WORKER_UP)
```

In `mode legacy` (the default) osmo-bsc is the parent of the workers itself, and control and data share one link.

## Modules

| File | Task |
|---|---|
| `aworker_pool.c` | configuration, start, READY, loss, backoff, limit, FAILED, ECHO, shutdown of every worker |
| `aworker_session.c`, `aworker_main.c` | Supervisor: session socket, detach, fencing, operator requests; the program |
| `aworker.c` | the worker role: SCCP users, connections, detach with releases |
| `aworker_client.c`, `aworker_users.c` | osmo-bsc's end in supervisor mode; its SCCP users over the data links |
| `aworker_cfg_scan.c`, `aworker_cfg_view.c`, `aworker_canon.c`, `aworker_vty.c` | configuration: ownership, each process' view, comparison, VTY |
| `aworker_ipc.c`, `aworker_ipc_link.c`, `aworker_snapshot.c` | shared with `a-worker-single-1.14` |
| `gsm_08_08.c`: `bsc_find_msc()` | selection of the link for a new connection |

## Selection of a link

1. The MSC selection of osmo-bsc applies as without a pool: NRI, NULL-NRI, round robin over connected MSCs.
2. An MSC whose worker is SUSPECT is passed over if another one can serve the subscriber.
3. If the NRI matches several `msc` nodes, these are links to one MSC: the one with the fewest connections is used.

A connection stays with its worker. A lost worker takes only its own connections with it.

## Detach

A worker that loses its BSC releases every SCCP connection of the session and waits for the confirmations, at most
`detach-release-timeout-ms`; it unbinds as soon as the last one is there. SS7 and SCTP are not touched.

## Configuration snapshots

A worker gets its part of the configuration in a sealed memfd (Linux 3.17). Three layers of the `PHASE2_*.md` design are
gone, because the seals, the parser and the check of the reported cs7 instances (CS7_INFO) cover them: the unlinked-file
fallback (D-4; a session needs a memfd anyway), the worker's own check of the text (D-13), and the second read of the
configuration file (U-2, SR).

## Shared with `a-worker-single-1.14`

Identical files: `aworker_ipc.[ch]`, `aworker_ipc_link.[ch]`, `aworker_snapshot.[ch]`, and the tests `aworker_ipc`,
`aworker_snapshot` and `aworker_logfile`. A fix in these files belongs on both branches
(`git diff a-worker-pool-1.14 a-worker-single-1.14 -- <file>` must stay empty).
