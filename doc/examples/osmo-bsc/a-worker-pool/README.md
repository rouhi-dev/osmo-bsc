# A-worker pool (branch `a-worker-pool-1.14`)

The SIGTRAN stack of the A interface runs in separate processes, the workers, one per `cs7` instance.

| File | Mode |
|---|---|
| `osmo-bsc.cfg` | **recommended**: `mode supervisor`, two workers for two MSCs. The SCTP associations survive a restart of osmo-bsc |
| `osmo-bsc-legacy.cfg`, `osmo-bsc-legacy-worker0.cfg` | `mode legacy`: osmo-bsc starts its worker itself, see the end of this file |
| `osmo-stp.cfg` | OsmoSTP for a trial |
| `bsc-aworker.service` | systemd unit of the Supervisor |

`mode legacy` is the default if the `mode` line is missing.

## Processes with a Supervisor

| Process | Started by | Configuration |
|---|---|---|
| `bsc-aworker`, the Supervisor | you or systemd | `osmo-bsc.cfg` |
| `bsc-aworker`, workers 0 and 1 | the Supervisor; never by hand | each receives its own `cs7` instance from the Supervisor |
| `osmo-bsc` | you or systemd | `osmo-bsc.cfg`, the same file |

There is no separate file for the Supervisor: it reads the `log`, `cs7` and `a-worker-pool` sections of `osmo-bsc.cfg`, and
osmo-bsc skips the `asp` nodes in it. Before use, adapt `remote-ip`, `local-ip` and the point codes, and the `network` section to your BTS.
For a single MSC remove `cs7 instance 1`, `worker 1` and `msc 1`, and set `workers 1`.

## Trial on one machine

`osmo-stp.cfg` is an OsmoSTP that accepts any ASP. The two MSCs need the point codes 0.23.1 and 0.23.2 and
the NRI values 1 and 2 (`nri add` in their `msc` section).

```
sudo mkdir -p /run/osmocom && sudo chown $USER /run/osmocom      # the systemd unit does this by itself
sudo cp osmo-bsc.cfg osmo-stp.cfg /etc/osmocom/

osmo-stp    -c /etc/osmocom/osmo-stp.cfg        # 1. then the MSCs and osmo-mgw
bsc-aworker -c /etc/osmocom/osmo-bsc.cfg        # 2. the Supervisor, which starts the workers
osmo-bsc    -c /etc/osmocom/osmo-bsc.cfg        # 3.
```

The order of 2 and 3 is only a recommendation: osmo-bsc waits for the Supervisor and tries again every 1 to 5 s.
The directory of the socket must belong to the user of the Supervisor and be writable by nobody else; osmo-bsc runs as the
same user or as root.

## Check

```
bsc-aworker --control /run/osmocom/bsc-aworker.sock status      # session: ACTIVE, worker 0 and worker 1: READY
telnet 127.0.0.1 4242                                           # show mscs: BSSMAP state: CONNECTED
```

`show a-worker-pool` in the VTY of osmo-bsc shows the workers. The SCTP association is not visible in osmo-bsc; see the
log of the Supervisor, which the workers also write to.

## Shutdown and recovery

| Event | What happens |
|---|---|
| osmo-bsc is stopped, crashes or is killed | the workers release its SCCP connections and keep the SCTP associations; the next osmo-bsc attaches |
| a worker crashes or hangs | the Supervisor starts it again after `restart-delay` (5 s); osmo-bsc keeps running, loses the calls of this worker and sends a BSSMAP RESET. The other workers are not affected |
| a worker is lost for the fifth time within 300 s | FAILED, until `bsc-aworker --control SOCKET reset-worker N` |
| osmo-bsc hangs | reported as UNRESPONSIVE; `bsc-aworker --control SOCKET fence-session` kills it, so that a new one can attach |
| the Supervisor ends or is killed | the workers end with it, and so do the SCTP associations; osmo-bsc keeps running and attaches to the next Supervisor |

To stop everything: first osmo-bsc (SIGTERM), then the Supervisor (SIGTERM or
`bsc-aworker --control SOCKET pool-shutdown`), which stops the workers.

After a change of the `cs7` or `a-worker-pool` section restart both programs: each reads the file at its start, and osmo-bsc
ends with an error if the two differ. `write file` is refused in osmo-bsc.

## As a service

`bsc-aworker.service` is an example unit for the Supervisor. It expects the programs in `/usr/bin`, the user `osmocom` and the
configuration in `/etc/osmocom/osmo-bsc.cfg`; adapt `ExecStart` to an installation in `/usr/local`. Use it together with
`contrib/systemd/osmo-bsc.service`. A service manager is needed in operation: nothing else restarts the Supervisor.

## Without a Supervisor (`mode legacy`)

```
sudo cp osmo-bsc-legacy.cfg osmo-bsc-legacy-worker0.cfg osmo-stp.cfg /etc/osmocom/
osmo-stp -c /etc/osmocom/osmo-stp.cfg
osmo-bsc -c /etc/osmocom/osmo-bsc-legacy.cfg        # starts the worker
```

The `asp` node must be in the file of the worker, and the point code must be the same in both files. A crashed worker is restarted
by osmo-bsc after 5 s. SIGTERM to osmo-bsc stops the worker too, and the SCTP association ends. `-D` cannot be used.

All options: chapter "A-worker pool" of the user manual, `doc/manuals/chapters/aworker-pool.adoc`.
