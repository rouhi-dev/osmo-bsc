# Configuration examples

| File or directory | Use |
|---|---|
| `osmo-bsc/osmo-bsc.cfg` | default configuration, installed to `/etc/osmocom`: one osmo-bts, SIGTRAN inside osmo-bsc |
| `osmo-bsc/osmo-bsc-minimal.cfg` | the smallest file osmo-bsc starts with; used by the VTY tests |
| `osmo-bsc/osmo-bsc-4trx.cfg` | BTS with four TRX |
| `osmo-bsc/osmo-bsc-4trx-fh.confmerge` | frequency hopping for it, to be merged with `osmo-config-merge` |
| `osmo-bsc/osmo-bsc_custom-sccp.cfg` | own point code and MSC address |
| `osmo-bsc/a-worker-pool/` | **pool of A-workers, with or without a Supervisor**: branch `a-worker-pool-1.14` only, see its README |
| `osmo-bsc/ericsson/`, `nokia/`, `siemens/` | BTSs connected by E1 |

The variant with exactly one worker is on the branch `a-worker-single-1.14`. The two branches use different
configuration nodes (`a-worker-pool` here, `a-worker` there); a file for one is refused by the other.

The E1 examples need an E1 card with a DAHDI driver and libosmo-abis built with DAHDI support. Without it osmo-bsc ends
with "Error enabling E1 input driver"; with the Nokia examples it crashes instead, as osmo-bsc 1.14.0 does.
