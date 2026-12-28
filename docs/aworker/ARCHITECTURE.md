# A-worker (single): architecture

One supervised process runs the SIGTRAN stack of the A interface. There is no pool: no worker list, no index, no
selection between workers. The variant with several workers is maintained on the branch `a-worker-pool-1.14`; both share the
IPC protocol and the worker role (last section).

## Processes and links

```
  osmo-bsc                          bsc-aworker (Supervisor)
  BSSAP, conn FSMs, RESET,          life cycle, session, operator
  paging, Abis, MGW                 no SIGTRAN, no network socket
     |   |                               |            |
     |   +---- session (SEQPACKET) ------+            | fork + exec, PDEATHSIG
     |         supervisor-socket                      | control (socketpair)
     |                                                |
     +------- data (socketpair, one end by       bsc-aworker (worker)
              SCM_RIGHTS in WORKER_UP) ----------  cs7 instance: SCCP, M3UA, SCTP ---- STP / MSC
```

| Link | Between | Carries | Lost when |
|---|---|---|---|
| control | Supervisor, worker | HELLO, CS7_INFO, ATTACH/DETACH/STATE, ECHO, GOODBYE | either ends: the worker exits |
| session | osmo-bsc, Supervisor | SESSION_*, WORKER_UP/DOWN/STATE, RESET, ECHO | either ends: the session is closed |
| data | osmo-bsc, worker | USER_BIND, TX_*, SCU_UP, TX_FAILED | detach, or either ends |
| operator | `bsc-aworker --control`, Supervisor | OP_REQUEST/OP_RESULT | after one request |

Every record has a type, a length and a sequence number; HELLO asserts protocol version, the Supervisor's boot nonce, the
worker's incarnation and the session. A record that does not fit closes the link.

## Modules

| File | Task |
|---|---|
| `aworker_main.c` | the program: Supervisor, worker role, operator client |
| `aworker_sup.c` | life cycle of the worker: start, READY, loss, backoff, limit, FAILED, ECHO, shutdown |
| `aworker_session.c` | session socket: admission, one BSC at a time, detach, fencing, operator requests |
| `aworker.c` | the worker role: SCCP users, connections, detach with releases |
| `aworker_client.c` | osmo-bsc's end: session, data link, reconnecting |
| `aworker_users.c` (osmo-bsc) | SCCP users of osmo-bsc over the data link |
| `aworker_cfg.c`, `aworker_cfg_view.c`, `aworker_canon.c`, `aworker_vty.c` | configuration: reading, each process' view, comparison, VTY |
| `aworker_ipc.c`, `aworker_ipc_link.c`, `aworker_snapshot.c`, `aworker_log.c` | shared with `a-worker-pool-1.14` |

## Life cycle of the worker

```
 STOPPED -> STARTING -> READY ------------------------------+
               |          | exit, crash, control link closed, | SIGTERM, shutdown:
               |          | echo-misses                       | GOODBYE, wait, SIGTERM, SIGKILL
               +--------> TERMINATING                         v
   startup-timeout            | collected                  STOPPED
                              +--> RESTARTING -> STARTING    (backoff; restart-delay .. -max)
                              +--> FAILED -- reset-worker --> STARTING
                                   config, ownership, restart-limit
```

SUSPECT is a flag of READY: an ECHO is unanswered. A process is replaced only after it was collected, so two workers never
hold the same SCTP association. The configuration snapshot (a sealed memfd) is taken once at the Supervisor's start and
given to every start; the program image is held by descriptor, so a restart after an upgrade on disk runs the same
version as the Supervisor.

## Session

NONE -> ACTIVE (<-> UNRESPONSIVE) -> CLOSING -> CLOSED. CLOSING lasts until the worker reports that it detached: it
releases every SCCP connection of the session and waits for the confirmations, at most `detach-release-timeout-ms`, then
unbinds the users. SS7 and SCTP are not touched. Only then is another BSC admitted, so it never sees traffic of the last.

## Ownership

* A link owns its descriptor. A descriptor passed in a message belongs to the message until `aworker_ipc_link_take_fd()`.
* The worker is owned by `aworker_sup.c`; others see it through `aworker_sup_worker()` and the hooks.
* `aworker_client.c` owns session and data link; users may hold `aworker_client_link()` from `worker_ready` to
  `worker_lost`.
* Messages sent through a link are consumed, also on error.

## Shared with `a-worker-pool-1.14`

Identical files: `aworker_ipc.[ch]`, `aworker_ipc_link.[ch]`, `aworker_snapshot.[ch]`, and the
tests `aworker_ipc`, `aworker_snapshot` and `aworker_logfile`. The wire protocol keeps its worker index; here it is always 0. A fix in these files belongs on both
branches (`git diff a-worker-pool-1.14 a-worker-single-1.14 -- <file>` must stay empty).
