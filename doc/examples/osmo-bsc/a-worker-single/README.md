# One A-worker (branch `a-worker-single-1.14`)

The SIGTRAN stack of the A interface runs in one separate process, the worker, so that the SCTP association survives a restart
of osmo-bsc.

| Process | Started by | Configuration |
|---|---|---|
| `bsc-aworker`, the Supervisor | you or systemd | `osmo-bsc.cfg` |
| `bsc-aworker`, the worker | the Supervisor; never by hand | receives it from the Supervisor |
| `osmo-bsc` | you or systemd | `osmo-bsc.cfg`, the same file |

There is no separate file for the Supervisor: it reads the `log`, `cs7` and `a-worker` sections of `osmo-bsc.cfg`, and osmo-bsc
skips the `asp` node in it. Before use, adapt `remote-ip`, `local-ip` and the point codes, and the `network` section to your BTS.

## Trial on one machine

`osmo-stp.cfg` is an OsmoSTP that accepts any ASP. The MSC needs point code 0.23.1.

```
sudo mkdir -p /run/osmocom && sudo chown $USER /run/osmocom      # the systemd unit does this by itself
sudo cp osmo-bsc.cfg osmo-stp.cfg /etc/osmocom/

osmo-stp    -c /etc/osmocom/osmo-stp.cfg        # 1. then the MSC and osmo-mgw
bsc-aworker -c /etc/osmocom/osmo-bsc.cfg        # 2. the Supervisor, which starts the worker
osmo-bsc    -c /etc/osmocom/osmo-bsc.cfg        # 3.
```

The order of 2 and 3 is only a recommendation: osmo-bsc waits for the Supervisor and tries again every 1 to 5 s.
The directory of the socket must belong to the user of the Supervisor and be writable by nobody else; osmo-bsc runs as the
same user or as root.

## Check

```
bsc-aworker --control /run/osmocom/bsc-aworker.sock status      # session: ACTIVE, worker: READY
telnet 127.0.0.1 4242                                           # show mscs: BSSMAP state: CONNECTED
```

`show a-worker` in the VTY of osmo-bsc shows the worker. The SCTP association is not visible in osmo-bsc; see the
log of the Supervisor, which the worker also writes to.

## Shutdown and recovery

| Event | What happens |
|---|---|
| osmo-bsc is stopped, crashes or is killed | the worker releases its SCCP connections and keeps the SCTP association; the next osmo-bsc attaches |
| the worker crashes or hangs | the Supervisor starts it again after `restart-delay` (5 s); osmo-bsc keeps running, loses the calls of this worker and sends a BSSMAP RESET |
| the worker is lost for the fifth time within 300 s | FAILED, until `bsc-aworker --control SOCKET reset-worker` |
| osmo-bsc hangs | reported as UNRESPONSIVE; `bsc-aworker --control SOCKET fence-session` kills it, so that a new one can attach |
| the Supervisor ends or is killed | the worker ends with it, and so does the SCTP association; osmo-bsc keeps running and attaches to the next Supervisor |

To stop everything: first osmo-bsc (SIGTERM), then the Supervisor (SIGTERM or
`bsc-aworker --control SOCKET shutdown`), which stops the worker.

After a change of the `cs7` or `a-worker` section restart both programs: each reads the file at its start, and osmo-bsc
ends with an error if the two differ. `write file` is refused in osmo-bsc.

## As a service

`bsc-aworker.service` is an example unit for the Supervisor. It expects the programs in `/usr/bin`, the user `osmocom` and the
configuration in `/etc/osmocom/osmo-bsc.cfg`; adapt `ExecStart` to an installation in `/usr/local`. Use it together with
`contrib/systemd/osmo-bsc.service`. A service manager is needed in operation: nothing else restarts the Supervisor.

All options: chapter "A-worker" of the user manual, `doc/manuals/chapters/aworker.adoc`.
