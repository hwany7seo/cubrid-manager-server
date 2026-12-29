<p align="right"><b>English</b> | <a href="metrics_kr.md">한국어</a></p>

# Prometheus metrics (`GET /metrics`)

cub_manager can expose CUBRID host, database, volume and broker metrics in the
[Prometheus text format](https://prometheus.io/docs/instrumenting/exposition_formats/)
on its own port, next to `/cm_api`. The existing API and client protocol are unchanged,
and nothing runs unless `cms_metrics=YES`.

## How it works

```
             cub_manager (cm_port, TLS)
 ┌──────────────────────────────────────────────────────────────┐
 │  request threads            collector thread (cm_metrics)     │
 │  GET /metrics ──copy──▶ [snapshot] ◀──render── every         │
 │  (no utility runs)                             cms_metrics_   │
 │                                                interval s     │
 │                 host:     /proc, statvfs                      │
 │                 database: startinfo, getdbprocstat tasks      │
 │                 statdump: start_statdump, statdump tasks      │
 │                 transaction: gettransactioninfo task          │
 │                 space:    dbspaceinfo task, every cms_metrics_│
 │                           space_interval s                    │
 │                 plandump: plandump task, every cms_metrics_   │
 │                           plandump_interval s                 │
 │                 broker:   getbrokersinfo, getbrokerstatus     │
 │                 ha:       heartbeatlist, gethaapplyinfo tasks │
 │                 lockevent: <db>_latest.event                  │
 └──────────────────────────────────────────────────────────────┘
```

* **Same port, same TLS.** `/metrics` is one more route of the existing listener
  (`cm_httpd.cpp`), so it uses the key pair of cub_manager (self-signed by default).
* **Asynchronous collection.** A background thread collects and renders a snapshot; a scrape
  only copies it, so it never blocks `/cm_api` and never runs a CUBRID utility.
* **Through the CMS tasks.** Everything about CUBRID is read through the tasks that
  `/cm_api` serves (the ones CUBRID Manager uses), called in process by name
  (`cm_metrics_source.cpp`): `startinfo`, `getdbprocstat`, `dbspaceinfo`, `getbrokersinfo`,
  `getbrokerstatus`, `heartbeatlist`, `gethaapplyinfo`, `start_statdump`, `statdump`,
  `gettransactioninfo`, `plandump`, `getenv`. There
  is one implementation per CUBRID source, shared with `/cm_api`, and `/metrics` has no
  engine dependency of its own: `cm_metrics.cpp` is compiled without the `cm_common`
  include directory, so a direct engine call there does not build. Only the host metrics,
  the CPU of the broker and CAS processes (`/proc/<pid>/stat`, pids from the broker tasks)
  and the event log are read directly.
* **Tasks as they are.** `/metrics` uses only what the tasks answer today: no task got a new
  field or option for it, so `/cm_api` answers exactly as before.
* **Statistics kept on.** The server counts its execution statistics only while a client
  watches them (`perfmon` watchers), so a one-shot `cubrid statdump` reads zeros. For every
  active database the `start_statdump` task makes sure a `cubrid statdump -i` runs (the same
  one CUBRID Manager starts and stops: one per database, shared); it is called again only
  when that statdump is gone (`/proc`). The `statdump` task reads its items every cycle. Counters therefore count from when the
  watch started (`cubrid_statdump_watch_start_time_seconds`); use `rate()`/`increase()`.
* **Deadlocks from the event log.** The server writes one `DEADLOCK` entry per deadlock
  victim and one `LOCK_TIMEOUT` entry per lock timeout to
  `$CUBRID/log/server/<db>_<boot time>.event` (`<db>_latest.event` links to it). The
  `lockevent` collector follows that file, reading only what was appended since the last
  cycle, and counts the entries; see [Deadlocks and lock timeouts](#deadlocks-and-lock-timeouts).
* **Failures are visible.** Every collector reports its duration and success, so a broken
  source shows up as `cubrid_cms_metrics_collector_success{collector="..."} 0` instead of
  a missing scrape. A failed `cubrid server status` makes `startinfo` answer no active
  database; when databases are registered and `getdbprocstat` failed too (or saw servers),
  the database collector keeps the active list of its last good run and reports failure,
  instead of showing every database down.

## Configuration (`conf/cm.conf`)

| Parameter | Values | Default | Meaning |
|---|---|---|---|
| `cms_metrics` | YES / NO | NO | Register `/metrics` and start the collector thread. |
| `cms_metrics_interval` | 5 - 3600 | 15 | Seconds between collections. |
| `cms_metrics_space_interval` | 5 - 86400 | 60 | Seconds between volume (`spacedb`) collections; a multiple of `cms_metrics_interval` (see below). |
| `cms_metrics_auth` | BASIC / NONE | BASIC | HTTP basic authentication with a user of `cm.pass`. |
| `cms_metrics_lock_events` | YES / NO | YES | Count the `DEADLOCK` / `LOCK_TIMEOUT` entries of the event log. |
| `cms_metrics_lock_event_labels` | NONE / TABLE / PROGRAM / ALL | PROGRAM | Also count deadlock victims by table and/or by client program. |
| `cms_metrics_host` | YES / NO | YES | Host metrics (`cubrid_host_*`). |
| `cms_metrics_space` | YES / NO | YES | Volume metrics (`cubrid_dbspace_*`, `dbspaceinfo` task). |
| `cms_metrics_statdump` | YES / NO | YES | Statdump metrics (`cubrid_statdump_*`, `statdump` task). |
| `cms_metrics_statdump_watch` | YES / NO | YES | Keep one `cubrid statdump -i` per active database running so that the server counts its statistics (see [Known limitations](#known-limitations)). |
| `cms_metrics_statdump_raw` | YES / NO | NO | Also export the `statdump` task items that have no metric of their own as `cubrid_statdump{db, stat}` (22 series per database). |
| `cms_metrics_transactions` | YES / NO | YES | Collect the transactions of each database (`gettransactioninfo`, `cubrid tranlist`). |
| `cms_metrics_long_transaction_time` | 1 - 86400 | 3 | Seconds of query or transaction time counted as long. |
| `cms_metrics_ha` | YES / NO | YES | HA metrics (`cubrid_ha_*`). |
| `cms_metrics_broker` | YES / NO | YES | Broker metrics (`cubrid_broker_*`); NO also drops the CAS metrics. |
| `cms_metrics_cas` | YES / NO | YES | Export the `cubrid_cas_*` series (eight per CAS). NO for brokers with many CAS: the broker totals, `cubrid_broker_cas_by_status` included, stay. |
| `cms_metrics_plandump` | YES / NO | YES | Collect the plan cache hit ratios of `cubrid plandump`. |
| `cms_metrics_plandump_interval` | 60 - 86400 | 600 | Seconds between plandump runs; a multiple of `cms_metrics_interval` (see below). |

A value out of range is reported on stderr and replaced by the default; an unknown
`cms_metrics_auth` keeps authentication on, and an unknown `cms_metrics_lock_event_labels`
means PROGRAM.

Every group of the [metric reference](#metric-reference) can be turned off; a group that is
off runs no utility and exports nothing, its collector included:

| Group | Option | Needs |
|---|---|---|
| CMS / collector | always on | - |
| Host | `cms_metrics_host` | - |
| Database: state and server process | always on: the other database groups run on its list of active databases | - |
| Database: space and volumes | `cms_metrics_space` | - |
| Database: statdump | `cms_metrics_statdump` (`cms_metrics_statdump_watch`, `cms_metrics_statdump_raw` refine it) | - |
| Database: transactions | `cms_metrics_transactions` | - |
| Database: lock events | `cms_metrics_lock_events` | - |
| Database: plandump | `cms_metrics_plandump` | - |
| HA | `cms_metrics_ha` | - |
| Broker | `cms_metrics_broker` | - |
| CAS | `cms_metrics_cas` | `cms_metrics_broker` |

The versions (`cubrid_server_version_info`) are collected at the interval of the volumes,
also with `cms_metrics_space=NO`. The groups that are off are listed in the start log of
cub_manager.

`cms_metrics_interval` is the beat of every collection. The volumes and plandump run every so
many of its cycles, so their intervals are multiples of it: with an interval of 10 s, a
`cms_metrics_space_interval` of 20 runs the volumes every second collection. An interval
shorter than `cms_metrics_interval`, or not a multiple of it, is rounded up to one (5 → 10,
25 → 30 with an interval of 10) and logged; the start log of cub_manager shows the intervals
in use. The versions are collected with the volumes.

## Prometheus

```yaml
scrape_configs:
  - job_name: cubrid_cms
    scheme: https
    metrics_path: /metrics
    scrape_interval: 15s
    tls_config:
      insecure_skip_verify: true        # or ca_file: <cm_ssl_cert.crt>
    basic_auth:
      username: admin
      password_file: /path/to/cms_metrics.pass
    static_configs:
      - targets: ["db-host:8001"]
```

A scrape always returns every family. To store fewer series, turn families off in
`cm.conf` (`cms_metrics_cas`, `cms_metrics_statdump_raw`, `cms_metrics_transactions`, ...),
which also saves the collection, or drop them in Prometheus with `metric_relabel_configs`
in the scrape job above, which only saves the storage:

```yaml
    metric_relabel_configs:
      - source_labels: [__name__]
        regex: "cubrid_cas_(cpu_percent|memory_bytes)"
        action: drop
```

A collection that is stuck (see [Known limitations](#known-limitations)) is not served as
current values. Alert on it, and on a target that cannot be scraped:

```yaml
groups:
  - name: cubrid_cms
    rules:
      - alert: CubridMetricsStale
        expr: cubrid_cms_metrics_snapshot_stale == 1
        for: 1m
        annotations:
          summary: "cub_manager /metrics collection is stuck in {{ $labels.collector }}"
      - alert: CubridCmsDown
        expr: up{job="cubrid_cms"} == 0
        for: 1m
```

## Example queries

| What | PromQL |
|---|---|
| TPS | `sum by (db) (rate(cubrid_statdump_transactions_total{result="commit"}[1m]))` |
| QPS by type | `sum by (db, type) (rate(cubrid_statdump_queries_total[1m]))` |
| Buffer hit ratio | `cubrid_statdump_page_buffer_hit_ratio` |
| Lock waits / s | `sum by (db) (rate(cubrid_statdump_lock_waits_total[1m]))` |
| Transactions waiting for a lock | `cubrid_tranlist_transactions_lock_waiting` |
| Long-running queries | `cubrid_tranlist_transactions_long{kind="query"}` |
| Application transactions | `sum by (db) (cubrid_tranlist_transactions_by_program{program!~"statdump\|applylogdb\|copylogdb"})` |
| Plan cache hit ratio (5 min) | `rate(cubrid_statdump_plan_cache_total{event="hit"}[5m]) / rate(cubrid_statdump_plan_cache_total{event="lookup"}[5m])` |
| Deadlock victims (5 min) | `increase(cubrid_event_deadlocks_total[5m])` |
| Tables in deadlocks (1 h) | `topk(10, increase(cubrid_event_deadlocks_by_table_total[1h]))` |
| Volume usage | `cubrid_dbspace_volume_used_bytes / cubrid_dbspace_volume_total_bytes` |
| Busy CAS | `sum by (broker) (cubrid_broker_cas_by_status{status!="IDLE"})` |
| CAS that are BUSY | `cubrid_cas_status == 2` |
| Broker errors / s | `rate(cubrid_broker_error_queries_total[1m])` |
| Any statdump item (`cms_metrics_statdump_raw=YES`) | `rate(cubrid_statdump{stat="num_file_creates"}[1m])` |

## Transactions

The `transaction` collector runs the `gettransactioninfo` task (`cubrid tranlist <db>`) for
every active database. It counts the transactions (all clients: CAS, csql, and the
`statdump`, `applylogdb` and `copylogdb` processes; see `cubrid_tranlist_transactions_by_program`),
those waiting for a lock holder, and those whose current query or transaction has run longer
than `cms_metrics_long_transaction_time`, with the longest of each. The SQL text, user, host
and pid of each transaction are not exported (a series per value is no metric); the
`gettransactioninfo` task of `/cm_api` gives the list. Before CUBRID 11 `tranlist` needs a
DBA user: the collector asks for `dba` with no password.

## Plan cache hit ratio

`Num_plan_cache_lookup`, `_hit` and `_miss` of statdump are counted at the same place as the
XASL cache `Lookups`, `Hits` and `Miss` that `cubrid plandump` prints (`xcache_find_sha1 ()`),
so their increases are equal; only the totals differ, since statdump counts while watched.
`cubrid_statdump_plan_cache_hit_ratio` is the hit ratio between two collections.

The filter predicate cache has no statdump counter: its counters exist only in the output of
`cubrid plandump`. The `plandump` collector runs the `plandump` task (never with `plandrop`)
every `cms_metrics_plandump_interval` (default 600 s; plandump dumps every cached plan, so
the interval is long) and exports, as plandump prints them, the hit ratios since the server
started: `cubrid_plandump_xasl_cache_hit_ratio` (`Hits` / `Lookups`) and
`cubrid_plandump_filter_cache_hit_ratio` (`Entry Hits` / `Lookups`). A ratio is absent while
its cache has had no lookup (e.g. no filtered index used) or is disabled. Between runs the
last values are served again, as for the volumes (`cms_metrics_space_interval`); both are
collected again at once when a database in them is no longer active.

Each run costs more than the four numbers it keeps: the server walks every cached plan to
print it (with its SQL text), and cub_manager holds the whole output in memory while it
reads it. With the default plan cache (`max_plan_cache_entries` 1000) that is about a
megabyte at most; with a much larger plan cache, raise `cms_metrics_plandump_interval` or
set `cms_metrics_plandump=NO`. The XASL ratio over each interval is also
`cubrid_statdump_plan_cache_hit_ratio`, which costs nothing more.

## HA

When CUBRID heartbeat runs on the host (`ha_mode=on`), the `ha` collector adds:

* nodes, from the `heartbeatlist` task (`cubrid heartbeat list`): state of every node as
  seen from this host and its priority (`cubrid_ha_node_*`, `cubrid_ha_is_master`);
* processes, from the same task: the local server, copylogdb and applylogdb with their
  registration state (`cubrid_ha_process_*`, `cubrid_ha_server_state`);
* replication progress, from the `gethaapplyinfo` task (`cubrid applyinfo -L <copied log>
  -r <peer> -a <db>`) for every copylogdb: end of the copied and the source log, copy and
  apply delay in log pages and estimated seconds (`cubrid_ha_log_eof_pageid`,
  `cubrid_ha_*_delay_*`).

Without heartbeat only `cubrid_ha_enabled 0` is exported. After `cubrid heartbeat stop`,
cub_master still answers with the node state `unknown`: `cubrid_ha_enabled` is 0 and
`cubrid_ha_local_node{state="unknown"}` is exported. Scrape every node and give each
target a `node` label; the role of a node is the `state` of `cubrid_ha_local_node`
(`cubrid_ha_is_master` tells only master or not).

When `cubrid applyinfo` fails, for instance while the peer server is down,
`cubrid_ha_applyinfo_success` is 0 and the delay metrics of that copied log are not
exported; the `ha` collector itself still succeeds.

## Deadlocks and lock timeouts

CUBRID 11.x `statdump` has no deadlock counter, and the error log is no good source either:
it writes `-72` (unilaterally aborted) twice per victim and also for aborts that are not
deadlocks. The event log is exact: the deadlock detector writes one entry per victim
(`lock_manager.c`, `event_log_start (thread_p, "DEADLOCK")`), lock timeouts one
`LOCK_TIMEOUT` entry each:

```
12/01/26 16:13:30.145 - DEADLOCK
hold:
  client: DBA@host|broker1_cub_cas_1(194672)
  lock: X_LOCK (transaction self-lock, mvccid=12108, oid=0|6977|1, table=dba.dl_test)
  ...
wait:
  client: DBA@host|broker1_cub_cas_2(194673) (Deadlock Victim)
  lock: S_LOCK (transaction self-lock, ..., table=dba.dl_test, wanted=X_LOCK)
```

The `lockevent` collector follows, for every database, `<db>_latest.event` in the server log
directory (`$CUBRID/log/server`), the link to the event log of the current server boot. It:

* exports `cubrid_event_deadlocks_total` (victims), `cubrid_event_lock_timeouts_total` and the time of
  the last of each;
* with `cms_metrics_lock_event_labels`, attributes each victim to the table of the lock it
  waited for (`cubrid_event_deadlocks_by_table_total`) and to its program, the broker name for a
  CAS (`broker1_cub_cas_2` → `broker1`), else the program name such as `csql`
  (`cubrid_event_deadlocks_by_program_total`); 50 values per database at most, then `other`;
* counts **since the server started**: the event file is per server boot, so a new file
  (server restart) starts the counters from 0, which Prometheus handles as a counter
  reset, and a cub_manager restart reads the file (its `.bak` first) from the start and gives
  the same values. It reads at most 64 MB per database per cycle; until it has reached the
  end of the file once, the `cubrid_event_*` series of the database are not exported (they
  would be lower than before and then rise: a false increase), and
  `cubrid_cms_metrics_lockevent_caught_up` is 0;
* follows rotation: past `error_log_size` the server renames the file to `<file>.bak`; the
  rest of the old file is read through the open descriptor before the new file, and a
  `.bak` not read yet (two rotations in one cycle) is read as well;
* uses nothing but the file (no CUBRID API), so it works for any server version that writes
  this format, and only for databases on the same host.

A victim with a finite lock timeout gets `-966` (the statement fails) instead of `-72`
(the transaction is aborted); both are one `DEADLOCK` entry.

## Known limitations

* **Deadlocks after a rotation.** After the event log rotated, a cub_manager restart can
  only count what is still on disk (the file and its `.bak`), so the counters go down (a
  counter reset for Prometheus). Three rotations within one collection cycle lose a file;
  this needs `error_log_size` near its minimum (8000 bytes; the default is 512 MB). Events
  of a server that does not write the event log (no permission, disk full) are not counted.
* **Counting while watched.** Execution statistics only count while a `cubrid statdump -i`
  (or another watcher, or `stats_on=yes`) is attached. If a CUBRID Manager client stops the
  one `start_statdump` runs (`stop_statdump`), the next cycle starts it again
  (`cubrid_statdump_watcher_restarts_total`); activity in between is not counted, and the
  counters do not reset, so `rate()` just sees a lower increase for that gap.
  The statdump keeps running when cub_manager restarts, and the next cub_manager takes it
  over (`start_statdump` answers `"launch":"existing"`), so a restart is not counted.
  `cubrid_statdump_watch_start_time_seconds` is the start of the statdump that runs:
  when this cub_manager started it, or else the start of its process (`/proc/<pid>/stat`),
  also when someone else or an earlier cub_manager started it.
* **The statdump that is kept running** (`cms_metrics_statdump_watch=YES`):
  * a CUBRID Manager client cannot stop it for long: `stop_statdump` stops it, and the next
    cycle starts it again;
  * it holds one of the 16 statdump slots of cub_manager (`MAX_STATDUMP_PROC`): with more
    than 16 active databases the statistics of the others cannot be kept on, and a CUBRID
    Manager client gets "too many concurrent statdump processes" sooner;
  * the server keeps its statistics on (perfmon watch) all the time, and the statdump is a
    client of the database, listed by `cubrid tranlist` (program `statdump`).

  With `cms_metrics_statdump_watch=NO` none of this happens, and the `cubrid_statdump_*` counters
  stay 0 unless something else watches the statistics (another `cubrid statdump -i`, or
  `stats_on=yes`); the watcher metrics are not exported.
* **One connection per database.** That statdump is a client of its database (like any
  `cubrid statdump -i`), and each cycle runs one more short `cubrid statdump` per database.
* **No timeout on the utilities.** The tasks run the CUBRID utilities and wait for them, as
  they do for `/cm_api`; a utility that hangs (a server that hangs) stops the collection.
  Once the snapshot is older than 3 × `cms_metrics_interval` (60 s at least), `/metrics`
  serves only the `cubrid_cms_*` metrics, with `cubrid_cms_metrics_snapshot_stale 1` and
  `cubrid_cms_metrics_collector_running_seconds{collector}` naming the collector that is stuck,
  so that old values do not look current.
* **Log volumes** are reported with their size only (`cubrid_dbspace_log_volume_bytes`):
  `spacedb` gives no used/free for them.
* **Platform.** The host, database-process and statdump collectors are Linux-only; on
  other platforms only the database list, volumes and brokers are collected.

## Metric reference

With `cms_metrics_statdump_raw=YES`, the items of the `statdump` task that have no metric
of their own below (22 of its 76, named as the task names them, e.g. `num_file_creates`)
are also exported as `cubrid_statdump{db, stat}` (untyped; `num_*` items are cumulative
counters). Items the engine does not print read 0.

The **CUBRID value** column names what a metric reads: after a task name, the field of its
response; in parentheses, the CUBRID utility or engine value behind it. `cubrid statdump`
items are named as `cubrid statdump` prints them.

### CMS / collector

| Metric | Type | Labels | Description | CUBRID value |
|---|---|---|---|---|
| `cubrid_cms_up` | gauge | - | Whether the CUBRID Manager Server answers (always 1). | cub_manager itself (always 1) |
| `cubrid_cms_info` | gauge | version, engine_version, engine_build | CUBRID Manager Server and engine versions (always 1). | CMS build number; engine version from `cubrid --version` read at start |
| `cubrid_server_version_info` | gauge | version, build, release | CUBRID server version from the getenv task (`CUBRIDVER`, cubrid_rel), always 1. | `getenv` task: `CUBRIDVER` (output of `cubrid_rel`) |
| `cubrid_cms_start_time_seconds` | gauge | - | When the metrics module of cub_manager started, in unix time. | cub_manager itself (start of the metrics module) |
| `cubrid_cms_metrics_scrapes_total` | counter | - | Requests served by /metrics. | cub_manager itself (requests to /metrics) |
| `cubrid_cms_metrics_auth_failures_total` | counter | - | Requests to /metrics refused for authentication. | cub_manager itself (refused requests) |
| `cubrid_cms_metrics_interval_seconds` | gauge | - | cms_metrics_interval. | `cm.conf`: `cms_metrics_interval` |
| `cubrid_cms_metrics_snapshot_ready` | gauge | - | Whether a collection has completed since the start. | cub_manager itself (collector thread) |
| `cubrid_cms_metrics_snapshot_age_seconds` | gauge | - | Age of the served snapshot. | cub_manager itself (collector thread) |
| `cubrid_cms_metrics_snapshot_stale` | gauge | - | Whether the snapshot is too old to serve (collection stuck); then only cubrid_cms_* metrics are served. | cub_manager itself (collector thread) |
| `cubrid_cms_metrics_collector_running_seconds` | gauge | collector | How long the collector the collection thread is in has been running (only while one runs). | cub_manager itself (collector thread) |
| `cubrid_cms_metrics_last_collect_timestamp_seconds` | gauge | - | When the snapshot was made, in unix time. | cub_manager itself (collector thread) |
| `cubrid_cms_metrics_collector_duration_seconds` | gauge | collector | Time taken by the last run of the collector. | cub_manager itself (collector thread) |
| `cubrid_cms_metrics_collector_success` | gauge | collector | Whether the last run of the collector succeeded. | cub_manager itself (collector thread) |
| `cubrid_cms_metrics_collector_errors_total` | counter | collector | Failed runs of the collector. | cub_manager itself (collector thread) |
| `cubrid_cms_metrics_lockevent_bytes_read_total` | counter | db | Bytes of the event log read by the lock event collector. | bytes read from `$CUBRID/log/server/<db>_latest.event` |
| `cubrid_cms_metrics_lockevent_rotations_total` | counter | db | Rotations of the event log (to .bak) the lock event collector followed. | rotations of the event log to `.bak` seen by the collector |
| `cubrid_cms_metrics_lockevent_caught_up` | gauge | db | Whether the lock event collector has read the event log to its end once (until then no cubrid_event_* for the database). | whether the event log was read to its end |
| `cubrid_cms_metrics_collect_duration_seconds` | gauge | - | Time taken by the last collection cycle. | cub_manager itself (collector thread) |
| `cubrid_cms_metrics_collect_cycles_total` | counter | - | Collection cycles run. | cub_manager itself (collector thread) |
| `cubrid_cms_metrics_space_last_collect_timestamp_seconds` | gauge | - | When the volume (space) metrics were last collected, in unix time. | cub_manager itself (collector thread) |
| `cubrid_cms_metrics_plandump_last_collect_timestamp_seconds` | gauge | - | When the plandump metrics were last collected, in unix time. | cub_manager itself (collector thread) |

### Host

| Metric | Type | Labels | Description | CUBRID value |
|---|---|---|---|---|
| `cubrid_host_cpu_seconds_total` | counter | mode | CPU time of the host spent in each mode. | `/proc/stat` `cpu` line: user, nice, system, idle, iowait, irq, softirq, steal (ticks / `CLK_TCK`) |
| `cubrid_host_boot_time_seconds` | gauge | - | Boot time of the host, in unix time. | `/proc/stat` `btime` |
| `cubrid_host_procs_running` | gauge | - | Number of runnable processes on the host. | `/proc/stat` `procs_running` |
| `cubrid_host_cpus` | gauge | - | Number of logical CPUs of the host. | `/proc/stat`: number of `cpuN` lines |
| `cubrid_host_load1` | gauge | - | 1-minute load average of the host. | `/proc/loadavg` (1st field) |
| `cubrid_host_load5` | gauge | - | 5-minute load average of the host. | `/proc/loadavg` (2nd field) |
| `cubrid_host_load15` | gauge | - | 15-minute load average of the host. | `/proc/loadavg` (3rd field) |
| `cubrid_host_memory_total_bytes` | gauge | - | Total physical memory of the host. | `/proc/meminfo` `MemTotal` (kB × 1024) |
| `cubrid_host_memory_free_bytes` | gauge | - | Free physical memory of the host. | `/proc/meminfo` `MemFree` (kB × 1024) |
| `cubrid_host_memory_available_bytes` | gauge | - | Physical memory available for new work (MemAvailable). | `/proc/meminfo` `MemAvailable` (kB × 1024) |
| `cubrid_host_memory_buffers_bytes` | gauge | - | Memory used for block device buffers. | `/proc/meminfo` `Buffers` (kB × 1024) |
| `cubrid_host_memory_cached_bytes` | gauge | - | Memory used for the page cache. | `/proc/meminfo` `Cached` (kB × 1024) |
| `cubrid_host_swap_total_bytes` | gauge | - | Total swap space of the host. | `/proc/meminfo` `SwapTotal` (kB × 1024) |
| `cubrid_host_swap_free_bytes` | gauge | - | Free swap space of the host. | `/proc/meminfo` `SwapFree` (kB × 1024) |
| `cubrid_host_uptime_seconds` | gauge | - | Uptime of the host. | `/proc/uptime` (1st field) |
| `cubrid_host_filesystem_size_bytes` | gauge | mountpoint, device, fstype | Size of the file system. | `statvfs ()` of the mount points of `/proc/mounts`: `f_blocks × f_frsize` |
| `cubrid_host_filesystem_free_bytes` | gauge | mountpoint, device, fstype | Free space of the file system (including reserved blocks). | `statvfs ()` of the mount points of `/proc/mounts`: `f_bfree × f_frsize` |
| `cubrid_host_filesystem_avail_bytes` | gauge | mountpoint, device, fstype | Space of the file system available to non-root users. | `statvfs ()` of the mount points of `/proc/mounts`: `f_bavail × f_frsize` |
| `cubrid_host_filesystem_files` | gauge | mountpoint, device, fstype | Number of inodes of the file system. | `statvfs ()` of the mount points of `/proc/mounts`: `f_files` |
| `cubrid_host_filesystem_files_free` | gauge | mountpoint, device, fstype | Number of free inodes of the file system. | `statvfs ()` of the mount points of `/proc/mounts`: `f_ffree` |

### Database: state and server process

| Metric | Type | Labels | Description | CUBRID value |
|---|---|---|---|---|
| `cubrid_db_up` | gauge | db | Whether the database server is running (1) or not (0). | `startinfo` task: the database of `databases.txt` (`dblist`) is in `activelist` (`cubrid server status`) |
| `cubrid_db_ha_mode` | gauge | db | Whether the database runs in HA mode (1) or not (0): heartbeat runs its server (heartbeatlist). | `heartbeatlist` task: the database has a server in `cubrid heartbeat list` |
| `cubrid_databases` | gauge | state | Number of databases by state. | `startinfo` task: `dblist` (registered, `databases.txt`) and `activelist` (active) |
| `cubrid_db_server_cpu_seconds_total` | counter | db, mode | CPU time used by the database server process (getdbprocstat). | `getdbprocstat` task: `cpu_user`, `cpu_kernel` = `utime`, `stime` of `/proc/<cub_server pid>/stat` (ticks / `CLK_TCK`) |
| `cubrid_db_server_resident_memory_bytes` | gauge | db | Resident memory size of the database server process. | `getdbprocstat` task: `mem_physical` = resident of `/proc/<cub_server pid>/statm` × page size |
| `cubrid_db_server_virtual_memory_bytes` | gauge | db | Virtual memory size of the database server process. | `getdbprocstat` task: `mem_virtual` = size of `/proc/<cub_server pid>/statm` × page size |

### Database: space and volumes

| Metric | Type | Labels | Description | CUBRID value |
|---|---|---|---|---|
| `cubrid_dbspace_page_size_bytes` | gauge | db | Data page size of the database. | `dbspaceinfo` task (`cubrid spacedb`): `pagesize` |
| `cubrid_dbspace_log_page_size_bytes` | gauge | db | Log page size of the database. | `dbspaceinfo` task (`cubrid spacedb`): `logpagesize` |
| `cubrid_dbspace_total_bytes` | gauge | db, type, purpose | Total space of the database, by volume type and purpose. | `dbspaceinfo` task (`cubrid spacedb`): `dbinfo` `total_size` (pages) × `pagesize` |
| `cubrid_dbspace_used_bytes` | gauge | db, type, purpose | Used space of the database, by volume type and purpose. | `dbspaceinfo` task (`cubrid spacedb`): `dbinfo` `used_size` (pages) × `pagesize` |
| `cubrid_dbspace_free_bytes` | gauge | db, type, purpose | Free space of the database, by volume type and purpose. | `dbspaceinfo` task (`cubrid spacedb`): `dbinfo` `free_size` (pages) × `pagesize` |
| `cubrid_dbspace_volumes` | gauge | db, type, purpose | Number of volumes, by volume type and purpose. | `dbspaceinfo` task (`cubrid spacedb`): `dbinfo` `volume_count` |
| `cubrid_dbspace_volume_total_bytes` | gauge | db, volume, volid, type, purpose | Total size of the volume. | `dbspaceinfo` task (`cubrid spacedb`): `spaceinfo` `totalpage` × `pagesize` |
| `cubrid_dbspace_volume_used_bytes` | gauge | db, volume, volid, type, purpose | Used size of the volume. | `dbspaceinfo` task (`cubrid spacedb`): `spaceinfo` `usedpage` × `pagesize` |
| `cubrid_dbspace_volume_free_bytes` | gauge | db, volume, volid, type, purpose | Free size of the volume. | `dbspaceinfo` task (`cubrid spacedb`): `spaceinfo` `freepage` × `pagesize` |
| `cubrid_dbspace_log_volume_bytes` | gauge | db, volume, type | Size of the log volume (active or archive). | `dbspaceinfo` task (`cubrid spacedb`): `spaceinfo` `totalpage` × `logpagesize` (types `Active_log`, `Archive_log`) |
| `cubrid_dbspace_archive_logs` | gauge | db | Number of archive log volumes (including the temporary one). | `dbspaceinfo` task (`cubrid spacedb`): number of `Archive_log` volumes in `spaceinfo` |
| `cubrid_dbspace_files` | gauge | db, data_type | Number of files, by data type. | `dbspaceinfo` task (`cubrid spacedb`): `fileinfo` `file_count` |
| `cubrid_dbspace_file_space_bytes` | gauge | db, data_type, kind | Space of the files, by data type and kind. | `dbspaceinfo` task (`cubrid spacedb`): `fileinfo` `used_size`, `file_table_size`, `reserved_size`, `total_size` (pages) × `pagesize` |

### Database: statdump

| Metric | Type | Labels | Description | CUBRID value |
|---|---|---|---|---|
| `cubrid_statdump_watcher_up` | gauge | db | Whether the cubrid statdump that keeps the statistics on runs. | `start_statdump` task: pid of the `cubrid statdump -i` alive (`/proc/<pid>/cmdline`) |
| `cubrid_statdump_watcher_restarts_total` | counter | db | Times the cubrid statdump that keeps the statistics on was started again. | `start_statdump` task: times a new pid was seen |
| `cubrid_statdump_success` | gauge | db | Whether the statdump of the database succeeded. | `statdump` task (`cubrid statdump`) answered |
| `cubrid_statdump_watch_start_time_seconds` | gauge | db | When the statistics watch of the database started (counters only count while watched). | `start_statdump` task: when this cub_manager started the statdump, or the start of the process of the pid it answers (`/proc/<pid>/stat`) |
| `cubrid_statdump_transactions_total` | counter | db, result | Transactions ended, by result. | `cubrid statdump`: `Num_tran_commits` (commit), `Num_tran_rollbacks` (rollback) |
| `cubrid_statdump_savepoints_total` | counter | db | Savepoints taken. | `cubrid statdump`: `Num_tran_savepoints` |
| `cubrid_statdump_transaction_interrupts_total` | counter | db | Interrupted transactions. | `cubrid statdump`: `Num_tran_interrupts` |
| `cubrid_statdump_queries_total` | counter | db, type | Queries executed, by type. | `cubrid statdump`: `Num_query_selects` (select), `Num_query_inserts` (insert), `Num_query_updates` (update), `Num_query_deletes` (delete) |
| `cubrid_statdump_query_scans_total` | counter | db, scan | Scans started, by kind. | `cubrid statdump`: `Num_query_sscans` (sequential), `Num_query_iscans` (index), `Num_query_lscans` (list) |
| `cubrid_statdump_query_joins_total` | counter | db, join | Joins executed, by kind. | `cubrid statdump`: `Num_query_nljoins` (nested_loop), `Num_query_mjoins` (merge) |
| `cubrid_statdump_holdable_cursors` | gauge | db | Holdable cursors. | `cubrid statdump`: `Num_query_holdable_cursors` |
| `cubrid_statdump_page_fetches_total` | counter | db | Data page fetches (logical reads). | `cubrid statdump`: `Num_data_page_fetches` |
| `cubrid_statdump_page_dirties_total` | counter | db | Data pages dirtied. | `cubrid statdump`: `Num_data_page_dirties` |
| `cubrid_statdump_page_io_total` | counter | db, op | Data page physical I/O, by operation. | `cubrid statdump`: `Num_data_page_ioreads` (read), `Num_data_page_iowrites` (write) |
| `cubrid_statdump_page_buffer_hit_ratio` | gauge | db | Data page buffer hit ratio since the previous collection (0..1): (fetches - ioreads) / fetches of the interval; absent for an interval without fetches. | `cubrid statdump`: `Num_data_page_fetches`, `Num_data_page_ioreads` (increase between two collections) |
| `cubrid_statdump_file_io_total` | counter | db, op | File I/O, by operation. | `cubrid statdump`: `Num_file_ioreads` (read), `Num_file_iowrites` (write), `Num_file_iosynches` (sync) |
| `cubrid_statdump_file_pages_total` | counter | db, op | File pages allocated or deallocated. | `cubrid statdump`: `Num_file_page_allocs` (alloc), `Num_file_page_deallocs` (dealloc) |
| `cubrid_statdump_log_page_io_total` | counter | db, op | Log page physical I/O, by operation. | `cubrid statdump`: `Num_log_page_ioreads` (read), `Num_log_page_iowrites` (write) |
| `cubrid_statdump_log_append_records_total` | counter | db | Log records appended. | `cubrid statdump`: `Num_log_append_records` |
| `cubrid_statdump_log_archives_total` | counter | db | Log archives created. | `cubrid statdump`: `Num_log_archives` |
| `cubrid_statdump_log_wals_total` | counter | db | Log flushes forced by write-ahead logging. | `cubrid statdump`: `Num_log_wals` |
| `cubrid_statdump_locks_acquired_total` | counter | db, target | Locks acquired, by target. | `cubrid statdump`: `Num_page_locks_acquired` (page), `Num_object_locks_acquired` (object) |
| `cubrid_statdump_locks_converted_total` | counter | db, target | Locks converted, by target. | `cubrid statdump`: `Num_page_locks_converted` (page), `Num_object_locks_converted` (object) |
| `cubrid_statdump_locks_rerequested_total` | counter | db, target | Locks re-requested, by target. | `cubrid statdump`: `Num_page_locks_re-requested` (page), `Num_object_locks_re-requested` (object) |
| `cubrid_statdump_lock_waits_total` | counter | db, target | Lock requests that had to wait, by target. | `cubrid statdump`: `Num_page_locks_waits` (page), `Num_object_locks_waits` (object) |
| `cubrid_statdump_btree_ops_total` | counter | db, op | B-tree operations, by kind. | `cubrid statdump`: `Num_btree_inserts` (insert), `Num_btree_deletes` (delete), `Num_btree_updates` (update), `Num_btree_splits` (split), `Num_btree_merges` (merge), `Num_btree_covered` (covered), `Num_btree_noncovered` (noncovered) |
| `cubrid_statdump_sort_pages_total` | counter | db, kind | Sort pages, by kind. | `cubrid statdump`: `Num_sort_io_pages` (io), `Num_sort_data_pages` (data) |
| `cubrid_statdump_network_requests_total` | counter | db | Client requests received by the server. | `cubrid statdump`: `Num_network_requests` |
| `cubrid_statdump_plan_cache_total` | counter | db, event | Query plan cache events. | `cubrid statdump`: `Num_plan_cache_lookup` (lookup), `Num_plan_cache_hit` (hit), `Num_plan_cache_miss` (miss), `Num_plan_cache_add` (add), `Num_plan_cache_full` (full), `Num_plan_cache_delete` (delete) |
| `cubrid_statdump_plan_cache_hit_ratio` | gauge | db | XASL plan cache hits per lookup since the previous collection (0..1); absent for an interval without lookups. | `cubrid statdump`: `Num_plan_cache_hit` / `Num_plan_cache_lookup` (increase between two collections) |
| `cubrid_statdump_ha_replication_delay_seconds` | gauge | db | HA replication delay. | `cubrid statdump`: `Time_ha_replication_delay` |
| `cubrid_statdump_prior_lsa_list_size` | gauge | db | Size of the prior LSA list. | `cubrid statdump`: `Num_prior_lsa_list_size` |
| `cubrid_statdump` | untyped | db, stat | Items of the statdump task without a metric of their own (counters are cumulative while watched). Only with `cms_metrics_statdump_raw=YES`. | `cubrid statdump`: the item named by `stat` (e.g. `num_file_creates` = `Num_file_creates`) |

### Database: transactions

| Metric | Type | Labels | Description | CUBRID value |
|---|---|---|---|---|
| `cubrid_tranlist_long_transaction_threshold_seconds` | gauge | - | cms_metrics_long_transaction_time: query or transaction time counted as long. | `cm.conf`: `cms_metrics_long_transaction_time` |
| `cubrid_tranlist_success` | gauge | db | Whether the tranlist of the database succeeded. | `gettransactioninfo` task (`cubrid tranlist`) answered |
| `cubrid_tranlist_transactions_active` | gauge | db | Transactions of the database (cubrid tranlist), including those of the utilities and HA processes. | `gettransactioninfo` task (`cubrid tranlist`): number of rows |
| `cubrid_tranlist_transactions_by_program` | gauge | db, program | Transactions by client program, broker name for CAS (50 programs at most, then "other"). | `gettransactioninfo` task (`cubrid tranlist`): rows by `Program name` (`<broker>_cub_cas_<n>` → `<broker>`) |
| `cubrid_tranlist_transactions_lock_waiting` | gauge | db | Transactions waiting for a lock holder. | `gettransactioninfo` task (`cubrid tranlist`): rows whose `Wait for lock holder` is not -1 |
| `cubrid_tranlist_transactions_long` | gauge | db, kind | Transactions whose current query (query) or transaction (transaction) runs longer than the threshold. | `gettransactioninfo` task (`cubrid tranlist`): rows whose `Query time` (query) / `Tran time` (transaction) exceeds the threshold |
| `cubrid_tranlist_transaction_longest_seconds` | gauge | db, kind | Longest query time (query) and transaction time (transaction) among the transactions. | `gettransactioninfo` task (`cubrid tranlist`): largest `Query time` (query) / `Tran time` (transaction) |

### Database: lock events

| Metric | Type | Labels | Description | CUBRID value |
|---|---|---|---|---|
| `cubrid_event_deadlocks_total` | counter | db | Deadlock victims since the server started, from the DEADLOCK entries of the event log. | `$CUBRID/log/server/<db>_latest.event`: `DEADLOCK` entries |
| `cubrid_event_lock_timeouts_total` | counter | db | Lock timeouts since the server started, from the LOCK_TIMEOUT entries of the event log. | `$CUBRID/log/server/<db>_latest.event`: `LOCK_TIMEOUT` entries |
| `cubrid_event_deadlock_last_timestamp_seconds` | gauge | db | When the last deadlock victim was chosen, in unix time. | `$CUBRID/log/server/<db>_latest.event`: time of the last `DEADLOCK` entry |
| `cubrid_event_lock_timeout_last_timestamp_seconds` | gauge | db | When the last lock timeout happened, in unix time. | `$CUBRID/log/server/<db>_latest.event`: time of the last `LOCK_TIMEOUT` entry |
| `cubrid_event_deadlocks_by_table_total` | counter | db, table | Deadlock victims by the table of the lock the victim waited for (cms_metrics_lock_event_labels TABLE or ALL). | `$CUBRID/log/server/<db>_latest.event`: `table=` of the `lock:` line of the victim (`(Deadlock Victim)`) |
| `cubrid_event_deadlocks_by_program_total` | counter | db, program | Deadlock victims by client program, broker name for CAS (PROGRAM or ALL). | `$CUBRID/log/server/<db>_latest.event`: program of the `client:` line of the victim |

### Database: plandump

| Metric | Type | Labels | Description | CUBRID value |
|---|---|---|---|---|
| `cubrid_plandump_success` | gauge | db | Whether the plandump of the database succeeded. | `plandump` task (`cubrid plandump`) answered |
| `cubrid_plandump_xasl_cache_hit_ratio` | gauge | db | XASL cache hits per lookup since the server started, from cubrid plandump (0..1). | `cubrid plandump`, `XASL cache` section: `Hits` / `Lookups` |
| `cubrid_plandump_filter_cache_hit_ratio` | gauge | db | Filter predicate cache entry hits per lookup since the server started, from cubrid plandump (0..1). | `cubrid plandump`, `Filter predicate cache` section: `Entry Hits` / `Lookups` |

### HA

| Metric | Type | Labels | Description | CUBRID value |
|---|---|---|---|---|
| `cubrid_ha_enabled` | gauge | - | Whether CUBRID HA (heartbeat) runs on this host. | `heartbeatlist` task (`cubrid heartbeat list`) answers a current node whose `currentnodestate` is not `unknown` |
| `cubrid_ha_local_node` | gauge | node, state | This host in the HA group, with its state (1 for it). | `heartbeatlist` task (`cubrid heartbeat list`): `currentnode`, `currentnodestate` |
| `cubrid_ha_is_master` | gauge | - | Whether this host is the HA master node. | `heartbeatlist` task (`cubrid heartbeat list`): `currentnodestate` is `master` |
| `cubrid_ha_node_state` | gauge | node, state | State of each HA node as seen from this host (1 for it). | `heartbeatlist` task (`cubrid heartbeat list`): node list `hostname`, `state` |
| `cubrid_ha_node_priority` | gauge | node | Priority of the HA node (1 is the highest). | `heartbeatlist` task (`cubrid heartbeat list`): node list `priority` |
| `cubrid_ha_process_pid` | gauge | type, db, source | Pid of the HA process (server, copylogdb, applylogdb). | `heartbeatlist` task (`cubrid heartbeat list`): `pid` of the server, copylogdb and applylogdb processes |
| `cubrid_ha_process_state` | gauge | type, db, source, state | State of the HA process as registered in cub_master (1 for it). | `heartbeatlist` task (`cubrid heartbeat list`): `state` of the processes (as registered in cub_master) |
| `cubrid_ha_server_state` | gauge | db, state | HA state of the local database server (1 for it). | `heartbeatlist` task (`cubrid heartbeat list`): server `state` after `_and_` (`registered_and_active` → `active`) |
| `cubrid_ha_applyinfo_success` | gauge | db, source | Whether the last applyinfo of the copied log succeeded. | `gethaapplyinfo` task (`cubrid applyinfo -L <copied log> -r <peer> -a <db>`) answered |
| `cubrid_ha_log_eof_pageid` | gauge | db, source, log | Page id of the end of log: in the copied log (copied) and in the source server (active). | `gethaapplyinfo` task (`cubrid applyinfo -L <copied log> -r <peer> -a <db>`): `EOF LSA` page id of `Copied Active Info.` (copied) and `Active Info.` (active) |
| `cubrid_ha_copy_delay_pages` | gauge | db, source | Log pages of the source server not yet copied. | `gethaapplyinfo` task (`cubrid applyinfo -L <copied log> -r <peer> -a <db>`): `Delay in Copying Active Log`, `Delayed log page count` |
| `cubrid_ha_copy_delay_seconds` | gauge | db, source | Estimated delay of copying the log (0 when none). | `gethaapplyinfo` task (`cubrid applyinfo -L <copied log> -r <peer> -a <db>`): `Delay in Copying Active Log`, `Estimated Delay` |
| `cubrid_ha_apply_delay_pages` | gauge | db, source | Copied log pages not yet applied. | `gethaapplyinfo` task (`cubrid applyinfo -L <copied log> -r <peer> -a <db>`): `Delay in Applying Copied Log`, `Delayed log page count` |
| `cubrid_ha_apply_delay_seconds` | gauge | db, source | Estimated delay of applying the copied log (0 when none). | `gethaapplyinfo` task (`cubrid applyinfo -L <copied log> -r <peer> -a <db>`): `Delay in Applying Copied Log`, `Estimated Delay` |

### Broker

| Metric | Type | Labels | Description | CUBRID value |
|---|---|---|---|---|
| `cubrid_broker_service_up` | gauge | - | Whether the CUBRID broker service is running. | `getbrokersinfo` task (broker shared memory): `brokerstatus` is `ON` |
| `cubrid_brokers` | gauge | - | Number of configured brokers. | `getbrokersinfo` task (broker shared memory): number of `broker` entries |
| `cubrid_broker_info` | gauge | broker, type, access_mode | Broker information (always 1). The state is `cubrid_broker_up`; access_mode is the last one known while the broker is off. | `getbrokersinfo` task (broker shared memory): `name`, `type`, `access_mode` (`ACCESS_MODE` of `cubrid_broker.conf`) |
| `cubrid_broker_up` | gauge | broker | Whether the broker is running (1) or not (0). | `getbrokersinfo` task (broker shared memory): `state` is not `OFF` |
| `cubrid_broker_port` | gauge | broker | Listening port of the broker. | `getbrokersinfo` task (broker shared memory): `port` (`BROKER_PORT`) |
| `cubrid_broker_cas` | gauge | broker | Number of CAS processes of the broker. | `getbrokersinfo` task (broker shared memory): `as` (running CAS, `appl_server_num`) |
| `cubrid_broker_job_queue` | gauge | broker | Requests waiting in the job queue of the broker. | `getbrokersinfo` task (broker shared memory): `jq` (job queue length) |
| `cubrid_broker_threads` | gauge | broker | Threads of the broker process (`/proc/<pid>/stat`). | `/proc/<broker pid>/stat`: `num_threads` (pid from `getbrokersinfo`) |
| `cubrid_broker_cpu_percent` | gauge | broker | CPU usage of the broker process since the previous collection, in percent of one CPU (from the second collection on). | `/proc/<broker pid>/stat`: `utime` + `stime`, increase between two collections |
| `cubrid_broker_transactions_total` | counter | broker | Transactions processed by the CAS of the broker. | `getbrokersinfo` task (broker shared memory): `tran` = sum over the CAS of the broker of `num_transactions_processed` |
| `cubrid_broker_queries_total` | counter | broker | Queries processed by the CAS of the broker. | `getbrokersinfo` task (broker shared memory): `query` = sum over the CAS of the broker of `num_queries_processed` |
| `cubrid_broker_long_transactions_total` | counter | broker | Transactions longer than LONG_TRANSACTION_TIME. | `getbrokersinfo` task (broker shared memory): `long_tran` = sum over the CAS of the broker of `num_long_transactions` |
| `cubrid_broker_long_queries_total` | counter | broker | Queries longer than LONG_QUERY_TIME. | `getbrokersinfo` task (broker shared memory): `long_query` = sum over the CAS of the broker of `num_long_queries` |
| `cubrid_broker_error_queries_total` | counter | broker | Queries that failed. | `getbrokersinfo` task (broker shared memory): `error_query` = sum over the CAS of the broker of `num_error_queries` |
| `cubrid_broker_long_query_threshold_seconds` | gauge | broker | LONG_QUERY_TIME of the broker. | `getbrokersinfo` task (broker shared memory): `long_query_time` (`LONG_QUERY_TIME`) |
| `cubrid_broker_long_transaction_threshold_seconds` | gauge | broker | LONG_TRANSACTION_TIME of the broker. | `getbrokersinfo` task (broker shared memory): `long_tran_time` (`LONG_TRANSACTION_TIME`) |
| `cubrid_broker_cas_by_status` | gauge | broker, status | Number of CAS of the broker, by status. | `getbrokerstatus` task: CAS counted by `as_status` |

### CAS

Not exported with `cms_metrics_cas=NO`.

| Metric | Type | Labels | Description | CUBRID value |
|---|---|---|---|---|
| `cubrid_cas_status` | gauge | broker, cas | Status of the CAS: 1 IDLE, 2 BUSY, 3 CLIENT_WAIT, 4 CLOSE_WAIT, 5 RESTART, 0 other. | `getbrokerstatus` task (CAS in broker shared memory): `as_status` (`IDLE`, `BUSY`, `CLIENT WAIT`, `CLOSE WAIT`, `RESTART`) |
| `cubrid_cas_transactions_total` | counter | broker, cas | Transactions processed by the CAS. | `getbrokerstatus` task (CAS in broker shared memory): `as_num_tran` (`num_transactions_processed`) |
| `cubrid_cas_queries_total` | counter | broker, cas | Queries processed by the CAS. | `getbrokerstatus` task (CAS in broker shared memory): `as_num_query` (`num_queries_processed`) |
| `cubrid_cas_error_queries_total` | counter | broker, cas | Queries of the CAS that failed. | `getbrokerstatus` task (CAS in broker shared memory): `as_error_query` (`num_error_queries`) |
| `cubrid_cas_long_queries_total` | counter | broker, cas | Long queries of the CAS. | `getbrokerstatus` task (CAS in broker shared memory): `as_long_query` (`num_long_queries`) |
| `cubrid_cas_long_transactions_total` | counter | broker, cas | Long transactions of the CAS. | `getbrokerstatus` task (CAS in broker shared memory): `as_long_tran` (`num_long_transactions`) |
| `cubrid_cas_cpu_percent` | gauge | broker, cas | CPU usage of the CAS process since the previous collection, in percent of one CPU (from the second collection on). | `/proc/<CAS pid>/stat`: `utime` + `stime`, increase between two collections (pid `as_pid`) |
| `cubrid_cas_memory_bytes` | gauge | broker, cas | Process size of the CAS. | `getbrokerstatus` task (CAS in broker shared memory): `as_psize` (kB × 1024) |
