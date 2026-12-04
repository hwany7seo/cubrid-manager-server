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
 │                 database: startinfo, getdbprocstat tasks;     │
 │                           /proc/<cub_server pid>              │
 │                 statdump: start_statdump, statdump tasks      │
 │                 space:    dbspaceinfo task, every cms_metrics_│
 │                           space_interval s                    │
 │                 broker:   getbrokersinfo, getbrokerstatus     │
 │                 ha:       heartbeatlist, gethaapplyinfo tasks │
 │                 lockevent: .event file the server has open    │
 └──────────────────────────────────────────────────────────────┘
```

* **Same port, same TLS.** `/metrics` is one more route of the existing listener
  (`cm_httpd.cpp`), so it uses the key pair of cub_manager (self-signed by default).
* **Asynchronous collection.** A background thread collects and renders a snapshot; a scrape
  only copies it, so it never blocks `/cm_api` and never runs a CUBRID utility.
* **Through the CMS tasks.** Everything about CUBRID is read through the tasks that
  `/cm_api` serves (the ones CUBRID Manager uses), called in process by name
  (`cm_metrics_source.cpp`): `startinfo`, `getdbprocstat`, `dbspaceinfo`, `getbrokersinfo`,
  `getbrokerstatus`, `heartbeatlist`, `gethaapplyinfo`, `start_statdump`, `statdump`. There
  is one implementation per CUBRID source, shared with `/cm_api`, and `/metrics` has no
  engine dependency of its own: `cm_metrics.cpp` is compiled without the `cm_common`
  include directory, so a direct engine call there does not build. Only the host metrics,
  the per-process details (`/proc/<pid>`) and the event log are read directly.
* **Statistics kept on.** The server counts its execution statistics only while a client
  watches them (`perfmon` watchers), so a one-shot `cubrid statdump` reads zeros. Every
  cycle, for every active database, the `start_statdump` task makes sure a
  `cubrid statdump -i` runs (the same one CUBRID Manager starts and stops: one per database,
  shared), and the `statdump` task reads every item. Counters therefore count from when the
  watch started (`cubrid_db_statdump_watch_start_time_seconds`); use `rate()`/`increase()`.
* **Deadlocks from the event log.** The server writes one `DEADLOCK` entry per deadlock
  victim and one `LOCK_TIMEOUT` entry per lock timeout to
  `$CUBRID/log/server/<db>_<boot time>.event` (`<db>_latest.event` links to it). The
  `lockevent` collector follows that file, reading only what was appended since the last
  cycle, and counts the entries; see [Deadlocks and lock timeouts](#deadlocks-and-lock-timeouts).
* **Failures are visible.** Every collector reports its duration and success, so a broken
  source shows up as `cubrid_cms_metrics_collector_success{collector="..."} 0` instead of
  a missing scrape.

## Configuration (`conf/cm.conf`)

| Parameter | Values | Default | Meaning |
|---|---|---|---|
| `cms_metrics` | YES / NO | NO | Register `/metrics` and start the collector thread. |
| `cms_metrics_interval` | 5 - 3600 | 15 | Seconds between collections. |
| `cms_metrics_space_interval` | 5 - 86400 | 60 | Seconds between volume (`spacedb`) collections. |
| `cms_metrics_auth` | BASIC / NONE | BASIC | HTTP basic authentication with a user of `cm.pass`. |
| `cms_metrics_lock_events` | YES / NO | YES | Count the `DEADLOCK` / `LOCK_TIMEOUT` entries of the event log. |
| `cms_metrics_lock_event_labels` | NONE / TABLE / PROGRAM / ALL | PROGRAM | Also count deadlock victims by table and/or by client program. |

A value out of range is reported on stderr and replaced by the default; an unknown
`cms_metrics_auth` keeps authentication on, and an unknown `cms_metrics_lock_event_labels`
means PROGRAM.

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

## Example queries

| What | PromQL |
|---|---|
| TPS | `sum by (db) (rate(cubrid_db_transactions_total{result="commit"}[1m]))` |
| QPS by type | `sum by (db, type) (rate(cubrid_db_queries_total[1m]))` |
| Buffer hit ratio | `cubrid_db_page_buffer_hit_ratio` |
| Lock waits / s | `sum by (db) (rate(cubrid_db_lock_waits_total[1m]))` |
| Deadlock victims (5 min) | `increase(cubrid_db_deadlocks_total[5m])` |
| Tables in deadlocks (1 h) | `topk(10, increase(cubrid_db_deadlocks_by_table_total[1h]))` |
| Volume usage | `cubrid_db_volume_used_bytes / cubrid_db_volume_total_bytes` |
| Busy CAS | `sum by (broker) (cubrid_broker_cas_by_status{status!="IDLE"})` |
| Broker errors / s | `rate(cubrid_broker_error_queries_total[1m])` |
| Any statdump item | `rate(cubrid_db_statdump{stat="Num_heap_inserts"}[1m])` |

## HA

When CUBRID heartbeat runs on the host (`ha_mode=on`), the `ha` collector adds:

* nodes, from the `heartbeatlist` task with `verbose:y` (`cubrid heartbeat list -v`): state
  of every node as seen from this host, priority, score and missed heartbeats
  (`cubrid_ha_node_*`, `cubrid_ha_is_master`);
* processes, from the same task: the local server, copylogdb and applylogdb with their
  registration state (`cubrid_ha_process_*`, `cubrid_ha_server_state`);
* replication progress, from the `gethaapplyinfo` task (`cubrid applyinfo -L <copied log>
  -r <peer> -a <db>`) for every copylogdb: records applied by kind, end of the copied and the
  source log, copy and apply delay in log pages and estimated seconds
  (`cubrid_ha_applied_total`, `cubrid_ha_*_delay_*`).

Without heartbeat only `cubrid_ha_enabled 0` is exported. Scrape every node and give each
target a `node` label; the role of a node is `cubrid_ha_is_master`.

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

The `lockevent` collector follows, for every database, the event log the server process has
open (`/proc/<pid>/fd`), so it reads the file the server really writes whatever the install
layout; for a database that is not running it follows `<db>_latest.event` in the server log
directory (`$CUBRID/log/server`, and the directories running servers write to). It:


* exports `cubrid_db_deadlocks_total` (victims), `cubrid_db_lock_timeouts_total` and the time of
  the last of each;
* with `cms_metrics_lock_event_labels`, attributes each victim to the table of the lock it
  waited for (`cubrid_db_deadlocks_by_table_total`) and to its program, the broker name for a
  CAS (`broker1_cub_cas_2` → `broker1`), else the program name such as `csql`
  (`cubrid_db_deadlocks_by_program_total`); 50 values per database at most, then `other`;
* counts **since the server started**: the event file is per server boot, so a new file
  (server restart) starts the counters from 0, which Prometheus handles as a counter
  reset, and a cub_manager restart reads the file from the start and gives the same values;
* follows rotation: past `error_log_size` the server renames the file to `<file>.bak`; the
  rest of the old file is read through the open descriptor before the new file, and a
  `.bak` not read yet (two rotations in one cycle) is read as well;
* uses nothing but the file (no CUBRID API), so it works for any server version that writes
  this format, and only for databases on the same host.

A victim with a finite lock timeout gets `-966` (the statement fails) instead of `-72`
(the transaction is aborted); both are one `DEADLOCK` entry. When a server version prints
`Num_lock_deadlocks` in statdump, that engine counter is exported as
`cubrid_db_deadlocks_total` and the event log count as `cubrid_db_deadlock_events_total`.

## Task fields added for /metrics

`/metrics` reads the same tasks as `/cm_api`, so what it needs beyond their earlier answers
was added to the tasks. Every addition is a new field or an opt-in request option; existing
fields and the default answers are unchanged.

| Task | Added |
|---|---|
| `getbrokersinfo` | `min_as`, `max_as` per running broker |
| `getbrokerstatus` | per CAS `as_num_requests_received`, `as_num_interrupts`, `as_last_access_epoch` (unix s); per job `job_recv_epoch` (unix s) |
| `getdbprocstat` | `pid` per server |
| `heartbeatlist` | request `verbose:y` runs `heartbeat list -v` and adds `score`, `missed_heartbeat` per node |
| `gethaapplyinfo` | `applied` {insert, update, delete, schema, commit, fail}; `copied_active_info` / `active_info` {`ha_server_state`, `ha_promotion_time` (unix s)} |
| `statdump` | request `allitems:y` adds a `statitems` block with every item printed, including those the fixed fields have no place for (e.g. `Num_lock_deadlocks`, `Num_plan_cache_entries`) |
| `start_statdump` | `started` (unix s); when one already runs, `pid` and `started` of it. Takes over a statdump left by an earlier cub_manager instead of starting another |

## Known limitations

* **Deadlocks after a rotation.** After the event log rotated, a cub_manager restart can
  only count what is still on disk (the file and its `.bak`), so the counters go down (a
  counter reset for Prometheus). Three rotations within one collection cycle lose a file;
  this needs `error_log_size` near its minimum (8000 bytes; the default is 512 MB). Events
  of a server that does not write the event log (no permission, disk full) are not counted.
* **Counting while watched.** Execution statistics only count while a `cubrid statdump -i`
  (or another watcher, or `stats_on=yes`) is attached. The one `start_statdump` runs keeps
  running when cub_manager stops, and the next cub_manager takes it over instead of starting
  another (`start_statdump` looks for one left by an earlier cub_manager). If a CUBRID
  Manager client stops it (`stop_statdump`), the next cycle starts it again
  (`cubrid_db_statdump_watcher_restarts_total`); activity in between is not counted, and the
  counters do not reset, so `rate()` just sees a lower increase for that gap.
* **One connection per database.** That statdump is a client of its database (like any
  `cubrid statdump -i`), and each cycle runs one more short `cubrid statdump` per database.
* **No timeout on the utilities.** The tasks run the CUBRID utilities and wait for them, as
  they do for `/cm_api`; a utility that hangs stops the collection (the snapshot then ages,
  `cubrid_cms_metrics_snapshot_age_seconds`).
* **Log volumes** are reported with their size only (`cubrid_db_log_volume_bytes`):
  `spacedb` gives no used/free for them.
* **Platform.** The host, database-process and statdump collectors are Linux-only; on
  other platforms only the database list, volumes and brokers are collected.

## Metric reference

Besides the families below, every `Name = value` item of `cubrid statdump` (536 on
11.5) is exported as `cubrid_db_statdump{db, stat}` (untyped; `Num_*` items are
cumulative counters, the others gauges or ratios as printed).

### CMS / collector

| Metric | Type | Labels | Description |
|---|---|---|---|
| `cubrid_cms_up` | gauge | - | Whether the CUBRID Manager Server answers (always 1). |
| `cubrid_cms_info` | gauge | version, engine_version, engine_build | CUBRID Manager Server and engine versions (always 1). |
| `cubrid_cms_start_time_seconds` | gauge | - | When the metrics module of cub_manager started, in unix time. |
| `cubrid_cms_metrics_scrapes_total` | counter | - | Requests served by /metrics. |
| `cubrid_cms_metrics_auth_failures_total` | counter | - | Requests to /metrics refused for authentication. |
| `cubrid_cms_metrics_interval_seconds` | gauge | - | cms_metrics_interval. |
| `cubrid_cms_metrics_snapshot_ready` | gauge | - | Whether a collection has completed since the start. |
| `cubrid_cms_metrics_snapshot_age_seconds` | gauge | - | Age of the served snapshot. |
| `cubrid_cms_metrics_last_collect_timestamp_seconds` | gauge | - | When the snapshot was made, in unix time. |
| `cubrid_cms_metrics_collector_duration_seconds` | gauge | collector | Time taken by the last run of the collector. |
| `cubrid_cms_metrics_collector_success` | gauge | collector | Whether the last run of the collector succeeded. |
| `cubrid_cms_metrics_collector_errors_total` | counter | collector | Failed runs of the collector. |
| `cubrid_cms_metrics_lockevent_bytes_read_total` | counter | db | Bytes of the event log read by the lock event collector. |
| `cubrid_cms_metrics_lockevent_rotations_total` | counter | db | Rotations of the event log (to .bak) the lock event collector followed. |
| `cubrid_cms_metrics_collect_duration_seconds` | gauge | - | Time taken by the last collection cycle. |
| `cubrid_cms_metrics_collect_cycles_total` | counter | - | Collection cycles run. |
| `cubrid_cms_metrics_space_last_collect_timestamp_seconds` | gauge | - | When the volume (space) metrics were last collected, in unix time. |

### Host

| Metric | Type | Labels | Description |
|---|---|---|---|
| `cubrid_host_cpu_seconds_total` | counter | mode | CPU time of the host spent in each mode. |
| `cubrid_host_boot_time_seconds` | gauge | - | Boot time of the host, in unix time. |
| `cubrid_host_procs_running` | gauge | - | Number of runnable processes on the host. |
| `cubrid_host_cpus` | gauge | - | Number of logical CPUs of the host. |
| `cubrid_host_load1` | gauge | - | 1-minute load average of the host. |
| `cubrid_host_load5` | gauge | - | 5-minute load average of the host. |
| `cubrid_host_load15` | gauge | - | 15-minute load average of the host. |
| `cubrid_host_memory_total_bytes` | gauge | - | Total physical memory of the host. |
| `cubrid_host_memory_free_bytes` | gauge | - | Free physical memory of the host. |
| `cubrid_host_memory_available_bytes` | gauge | - | Physical memory available for new work (MemAvailable). |
| `cubrid_host_memory_buffers_bytes` | gauge | - | Memory used for block device buffers. |
| `cubrid_host_memory_cached_bytes` | gauge | - | Memory used for the page cache. |
| `cubrid_host_swap_total_bytes` | gauge | - | Total swap space of the host. |
| `cubrid_host_swap_free_bytes` | gauge | - | Free swap space of the host. |
| `cubrid_host_uptime_seconds` | gauge | - | Uptime of the host. |
| `cubrid_host_filesystem_size_bytes` | gauge | mountpoint, device, fstype | Size of the file system. |
| `cubrid_host_filesystem_free_bytes` | gauge | mountpoint, device, fstype | Free space of the file system (including reserved blocks). |
| `cubrid_host_filesystem_avail_bytes` | gauge | mountpoint, device, fstype | Space of the file system available to non-root users. |
| `cubrid_host_filesystem_files` | gauge | mountpoint, device, fstype | Number of inodes of the file system. |
| `cubrid_host_filesystem_files_free` | gauge | mountpoint, device, fstype | Number of free inodes of the file system. |

### Database: state and server process

| Metric | Type | Labels | Description |
|---|---|---|---|
| `cubrid_db_up` | gauge | db | Whether the database server is running (1) or not (0). |
| `cubrid_db_ha_mode` | gauge | db | Whether the database runs in HA mode (1) or not (0). |
| `cubrid_databases` | gauge | state | Number of databases by state. |
| `cubrid_db_server_pid` | gauge | db | Process id of the database server. |
| `cubrid_db_server_cpu_seconds_total` | counter | db, mode | CPU time used by the database server process. |
| `cubrid_db_server_threads` | gauge | db | Number of threads of the database server process. |
| `cubrid_db_server_start_time_seconds` | gauge | db | Start time of the database server process, in unix time. |
| `cubrid_db_server_resident_memory_bytes` | gauge | db | Resident memory size of the database server process. |
| `cubrid_db_server_virtual_memory_bytes` | gauge | db | Virtual memory size of the database server process. |
| `cubrid_db_server_open_fds` | gauge | db | Number of open file descriptors of the database server process. |

### Database: space and volumes

| Metric | Type | Labels | Description |
|---|---|---|---|
| `cubrid_db_page_size_bytes` | gauge | db | Data page size of the database. |
| `cubrid_db_log_page_size_bytes` | gauge | db | Log page size of the database. |
| `cubrid_db_space_total_bytes` | gauge | db, type, purpose | Total space of the database, by volume type and purpose. |
| `cubrid_db_space_used_bytes` | gauge | db, type, purpose | Used space of the database, by volume type and purpose. |
| `cubrid_db_space_free_bytes` | gauge | db, type, purpose | Free space of the database, by volume type and purpose. |
| `cubrid_db_volumes` | gauge | db, type, purpose | Number of volumes, by volume type and purpose. |
| `cubrid_db_volume_total_bytes` | gauge | db, volume, volid, type, purpose | Total size of the volume. |
| `cubrid_db_volume_used_bytes` | gauge | db, volume, volid, type, purpose | Used size of the volume. |
| `cubrid_db_volume_free_bytes` | gauge | db, volume, volid, type, purpose | Free size of the volume. |
| `cubrid_db_log_volume_bytes` | gauge | db, volume, type | Size of the log volume (active or archive). |
| `cubrid_db_archive_logs` | gauge | db | Number of archive log volumes (including the temporary one). |
| `cubrid_db_files` | gauge | db, data_type | Number of files, by data type. |
| `cubrid_db_file_space_bytes` | gauge | db, data_type, kind | Space of the files, by data type and kind. |

### Database: statdump

| Metric | Type | Labels | Description |
|---|---|---|---|
| `cubrid_db_statdump_watcher_up` | gauge | db | Whether the cubrid statdump that keeps the statistics on runs. |
| `cubrid_db_statdump_watcher_restarts_total` | counter | db | Times the cubrid statdump that keeps the statistics on was started again. |
| `cubrid_db_statdump_success` | gauge | db | Whether the statdump of the database succeeded. |
| `cubrid_db_statdump_watch_start_time_seconds` | gauge | db | When the statistics watch of the database started (counters only count while watched). |
| `cubrid_db_transactions_total` | counter | db, result | Transactions ended, by result. |
| `cubrid_db_savepoints_total` | counter | db | Savepoints taken. |
| `cubrid_db_transaction_interrupts_total` | counter | db | Interrupted transactions. |
| `cubrid_db_queries_total` | counter | db, type | Queries executed, by type. |
| `cubrid_db_query_scans_total` | counter | db, scan | Scans started, by kind. |
| `cubrid_db_query_joins_total` | counter | db, join | Joins executed, by kind. |
| `cubrid_db_holdable_cursors` | gauge | db | Holdable cursors. |
| `cubrid_db_page_fetches_total` | counter | db | Data page fetches (logical reads). |
| `cubrid_db_page_dirties_total` | counter | db | Data pages dirtied. |
| `cubrid_db_page_io_total` | counter | db, op | Data page physical I/O, by operation. |
| `cubrid_db_page_buffer_hit_ratio` | gauge | db | Data page buffer hit ratio (0..1). |
| `cubrid_db_file_io_total` | counter | db, op | File I/O, by operation. |
| `cubrid_db_file_pages_total` | counter | db, op | File pages allocated or deallocated. |
| `cubrid_db_log_page_fetches_total` | counter | db | Log page fetches. |
| `cubrid_db_log_page_io_total` | counter | db, op | Log page physical I/O, by operation. |
| `cubrid_db_log_append_records_total` | counter | db | Log records appended. |
| `cubrid_db_log_archives_total` | counter | db | Log archives created. |
| `cubrid_db_checkpoints_total` | counter | db | Checkpoints started. |
| `cubrid_db_log_wals_total` | counter | db | Log flushes forced by write-ahead logging. |
| `cubrid_db_locks_acquired_total` | counter | db, target | Locks acquired, by target. |
| `cubrid_db_locks_converted_total` | counter | db, target | Locks converted, by target. |
| `cubrid_db_locks_rerequested_total` | counter | db, target | Locks re-requested, by target. |
| `cubrid_db_lock_waits_total` | counter | db, target | Lock requests that had to wait, by target. |
| `cubrid_db_lock_wait_seconds_total` | counter | db | Time spent waiting for object locks. |
| `cubrid_db_btree_ops_total` | counter | db, op | B-tree operations, by kind. |
| `cubrid_db_sort_pages_total` | counter | db, kind | Sort pages, by kind. |
| `cubrid_db_network_requests_total` | counter | db | Client requests received by the server. |
| `cubrid_db_plan_cache_total` | counter | db, event | Query plan cache events. |
| `cubrid_db_plan_cache_entries` | gauge | db | Entries in the query plan cache. |
| `cubrid_db_ha_replication_delay_seconds` | gauge | db | HA replication delay. |
| `cubrid_db_prior_lsa_list_size` | gauge | db | Size of the prior LSA list. |
| `cubrid_db_page_buffer_pages` | gauge | db, state | Pages in the page buffer, by state. |
| `cubrid_db_page_flushed_total` | counter | db | Data pages flushed. |
| `cubrid_db_page_read_ahead_total` | counter | db | Data pages read ahead. |
| `cubrid_db_vacuum_log_pages_total` | counter | db | Log pages processed by vacuum. |
| `cubrid_db_vacuum_log_pages_pending` | gauge | db | Log pages waiting for vacuum. |
| `cubrid_db_statdump` | untyped | db, stat | Every item of cubrid statdump, as printed (counters are cumulative while watched). |

### Database: lock events

| Metric | Type | Labels | Description |
|---|---|---|---|
| `cubrid_db_deadlocks_total` | counter | db | Deadlock victims since the server started, from the DEADLOCK entries of the event log. |
| `cubrid_db_deadlock_events_total` | counter | db | The same, when the engine has its own deadlock counter (statdump `Num_lock_deadlocks`). |
| `cubrid_db_lock_timeouts_total` | counter | db | Lock timeouts since the server started, from the LOCK_TIMEOUT entries of the event log. |
| `cubrid_db_deadlock_last_timestamp_seconds` | gauge | db | When the last deadlock victim was chosen, in unix time. |
| `cubrid_db_lock_timeout_last_timestamp_seconds` | gauge | db | When the last lock timeout happened, in unix time. |
| `cubrid_db_deadlocks_by_table_total` | counter | db, table | Deadlock victims by the table of the lock the victim waited for (cms_metrics_lock_event_labels TABLE or ALL). |
| `cubrid_db_deadlocks_by_program_total` | counter | db, program | Deadlock victims by client program, broker name for CAS (PROGRAM or ALL). |

### HA

| Metric | Type | Labels | Description |
|---|---|---|---|
| `cubrid_ha_enabled` | gauge | - | Whether CUBRID HA (heartbeat) runs on this host. |
| `cubrid_ha_local_node` | gauge | node, state | This host in the HA group, with its state (1 for it). |
| `cubrid_ha_is_master` | gauge | - | Whether this host is the HA master node. |
| `cubrid_ha_node_state` | gauge | node, state | State of each HA node as seen from this host (1 for it). |
| `cubrid_ha_node_priority` | gauge | node | Priority of the HA node (1 is the highest). |
| `cubrid_ha_node_score` | gauge | node | Heartbeat score of the HA node (lowest is the master candidate). |
| `cubrid_ha_node_missed_heartbeats` | gauge | node | Consecutive heartbeats missed from the HA node. |
| `cubrid_ha_process_pid` | gauge | type, db, source | Pid of the HA process (server, copylogdb, applylogdb). |
| `cubrid_ha_process_state` | gauge | type, db, source, state | State of the HA process as registered in cub_master (1 for it). |
| `cubrid_ha_server_state` | gauge | db, state | HA state of the local database server (1 for it). |
| `cubrid_ha_applyinfo_success` | gauge | db, source | Whether the last applyinfo of the copied log succeeded. |
| `cubrid_ha_applied_total` | counter | db, source, op | Log records applied by applylogdb, by kind (fail: records that failed to apply). |
| `cubrid_ha_log_eof_pageid` | gauge | db, source, log | Page id of the end of log: in the copied log (copied) and in the source server (active). |
| `cubrid_ha_log_server_state` | gauge | db, source, log, state | HA state of the server, as recorded in the log header (1 for it). |
| `cubrid_ha_promotion_time_seconds` | gauge | db, source | When the source server last became active, in unix time. |
| `cubrid_ha_copy_delay_pages` | gauge | db, source | Log pages of the source server not yet copied. |
| `cubrid_ha_copy_delay_seconds` | gauge | db, source | Estimated delay of copying the log (0 when none). |
| `cubrid_ha_apply_delay_pages` | gauge | db, source | Copied log pages not yet applied. |
| `cubrid_ha_apply_delay_seconds` | gauge | db, source | Estimated delay of applying the copied log (0 when none). |

### Broker

| Metric | Type | Labels | Description |
|---|---|---|---|
| `cubrid_broker_service_up` | gauge | - | Whether the CUBRID broker service is running. |
| `cubrid_brokers` | gauge | - | Number of configured brokers. |
| `cubrid_broker_info` | gauge | broker, type, status, access_mode | Broker information (always 1). |
| `cubrid_broker_up` | gauge | broker | Whether the broker is running (1) or not (0). |
| `cubrid_broker_port` | gauge | broker | Listening port of the broker. |
| `cubrid_broker_cas` | gauge | broker | Number of CAS processes of the broker. |
| `cubrid_broker_cas_min` | gauge | broker | MIN_NUM_APPL_SERVER of the broker. |
| `cubrid_broker_cas_max` | gauge | broker | MAX_NUM_APPL_SERVER of the broker. |
| `cubrid_broker_job_queue` | gauge | broker | Requests waiting in the job queue of the broker. |
| `cubrid_broker_threads` | gauge | broker | Threads of the broker process (`/proc/<pid>/stat`). |
| `cubrid_broker_cpu_percent` | gauge | broker | CPU usage of the broker process since the previous collection, in percent of one CPU (from the second collection on). |
| `cubrid_broker_requests_total` | counter | broker | Requests handled by the CAS of the broker. |
| `cubrid_broker_transactions_total` | counter | broker | Transactions processed by the CAS of the broker. |
| `cubrid_broker_queries_total` | counter | broker | Queries processed by the CAS of the broker. |
| `cubrid_broker_long_transactions_total` | counter | broker | Transactions longer than LONG_TRANSACTION_TIME. |
| `cubrid_broker_long_queries_total` | counter | broker | Queries longer than LONG_QUERY_TIME. |
| `cubrid_broker_error_queries_total` | counter | broker | Queries that failed. |
| `cubrid_broker_long_query_threshold_seconds` | gauge | broker | LONG_QUERY_TIME of the broker. |
| `cubrid_broker_long_transaction_threshold_seconds` | gauge | broker | LONG_TRANSACTION_TIME of the broker. |
| `cubrid_broker_cas_by_status` | gauge | broker, status | Number of CAS of the broker, by status. |
| `cubrid_broker_interrupts_total` | counter | broker | Interrupts of the CAS of the broker. |
| `cubrid_broker_job_queue_oldest_wait_seconds` | gauge | broker | Seconds the oldest request in the job queue has been waiting (0 when empty). |

### CAS

| Metric | Type | Labels | Description |
|---|---|---|---|
| `cubrid_cas_status` | gauge | broker, cas, status | Status of the CAS (1 for its current status). |
| `cubrid_cas_requests_total` | counter | broker, cas | Requests received by the CAS. |
| `cubrid_cas_transactions_total` | counter | broker, cas | Transactions processed by the CAS. |
| `cubrid_cas_queries_total` | counter | broker, cas | Queries processed by the CAS. |
| `cubrid_cas_error_queries_total` | counter | broker, cas | Queries of the CAS that failed. |
| `cubrid_cas_long_queries_total` | counter | broker, cas | Long queries of the CAS. |
| `cubrid_cas_long_transactions_total` | counter | broker, cas | Long transactions of the CAS. |
| `cubrid_cas_cpu_percent` | gauge | broker, cas | CPU usage of the CAS process since the previous collection, in percent of one CPU (from the second collection on). |
| `cubrid_cas_memory_bytes` | gauge | broker, cas | Process size of the CAS. |
| `cubrid_cas_last_access_age_seconds` | gauge | broker, cas | Seconds since the CAS was last accessed. |
