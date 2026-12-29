<p align="right"><a href="metrics.md">English</a> | <b>한국어</b></p>

# Prometheus 메트릭 (`GET /metrics`)

cub_manager는 CUBRID 호스트, 데이터베이스, 볼륨, 브로커 메트릭을
[Prometheus 텍스트 형식](https://prometheus.io/docs/instrumenting/exposition_formats/)으로
`/cm_api`와 같은 자체 포트에서 내보낼 수 있습니다. 기존 API와 클라이언트 프로토콜은 바뀌지 않으며,
`cms_metrics=YES`가 아니면 아무것도 동작하지 않습니다.

## 동작 방식

```
             cub_manager (cm_port, TLS)
 ┌──────────────────────────────────────────────────────────────┐
 │  요청 스레드                 수집 스레드 (cm_metrics)          │
 │  GET /metrics ──복사──▶ [스냅샷] ◀──생성── 매                 │
 │  (유틸리티 실행 없음)                          cms_metrics_   │
 │                                                interval 초    │
 │                 host:     /proc, statvfs                      │
 │                 database: startinfo, getdbprocstat task       │
 │                 statdump: start_statdump, statdump task       │
 │                 transaction: gettransactioninfo task          │
 │                 space:    dbspaceinfo task, 매 cms_metrics_   │
 │                           space_interval 초                   │
 │                 plandump: plandump task, 매 cms_metrics_      │
 │                           plandump_interval 초                │
 │                 broker:   getbrokersinfo, getbrokerstatus     │
 │                 ha:       heartbeatlist, gethaapplyinfo task  │
 │                 lockevent: <db>_latest.event                  │
 └──────────────────────────────────────────────────────────────┘
```

* **같은 포트, 같은 TLS.** `/metrics`는 기존 리스너(`cm_httpd.cpp`)의 경로 하나일 뿐이므로
  cub_manager의 키 쌍(기본은 자체 서명)을 그대로 씁니다.
* **비동기 수집.** 백그라운드 스레드가 수집해 스냅샷을 만들고, 스크랩은 그 스냅샷을 복사만 합니다.
  따라서 `/cm_api`를 막지 않고 CUBRID 유틸리티도 실행하지 않습니다.
* **CMS task를 통해 읽음.** CUBRID에 관한 모든 정보는 `/cm_api`가 제공하는 task(CUBRID Manager가 쓰는 것)를
  프로세스 안에서 이름으로 호출해 읽습니다(`cm_metrics_source.cpp`): `startinfo`, `getdbprocstat`, `dbspaceinfo`,
  `getbrokersinfo`, `getbrokerstatus`, `heartbeatlist`, `gethaapplyinfo`, `start_statdump`, `statdump`, `gettransactioninfo`, `plandump`, `getenv`.
  CUBRID에서 읽는 방법은 출처마다 하나씩만 있고 `/cm_api`와 공유하며, `/metrics`에는 자체 엔진 의존성이 없습니다.
  `cm_metrics.cpp`는 `cm_common` include 디렉터리 없이 컴파일되므로, 그 안에서 엔진을 직접 호출하면 빌드되지 않습니다.
  호스트 메트릭, 브로커·CAS 프로세스의 CPU(`/proc/<pid>/stat`, pid는 브로커 task에서 받음), 이벤트 로그만 직접 읽습니다.
* **task는 지금 그대로.** `/metrics`는 task가 현재 응답하는 내용만 씁니다. 이를 위해 task에 필드나 옵션을 추가하지 않았으므로
  `/cm_api` 응답은 이전과 같습니다.
* **통계를 켜 둔 상태로 유지.** 서버는 클라이언트가 실행 통계를 지켜보는 동안(`perfmon` watcher)에만 통계를 세므로,
  한 번만 실행하는 `cubrid statdump`는 0을 읽습니다. 그래서 동작 중인 모든 데이터베이스에 대해 `start_statdump` task로
  `cubrid statdump -i`를 하나 띄워 둡니다(CUBRID Manager가 시작·정지하는 것과 같은 것으로, 데이터베이스마다 하나이며 공유함).
  그 statdump가 없어졌을 때(`/proc`)만 task를 다시 부릅니다. `statdump` task는 매 주기 그 항목을 읽습니다. 따라서 카운터는 감시를 시작한 시점
  (`cubrid_statdump_watch_start_time_seconds`)부터 셉니다. `rate()`/`increase()`로 보십시오.
* **데드락은 이벤트 로그에서.** 서버는 데드락 희생자마다 `DEADLOCK` 항목 하나, 잠금 타임아웃마다 `LOCK_TIMEOUT`
  항목 하나를 `$CUBRID/log/server/<db>_<부팅 시각>.event`에 씁니다(`<db>_latest.event`가 이를 가리킴).
  `lockevent` 수집기는 이 파일을 따라가며 지난 주기 이후 추가된 부분만 읽어 항목 수를 셉니다.
  [데드락과 잠금 타임아웃](#데드락과-잠금-타임아웃)을 참고하십시오.
* **실패가 드러남.** 모든 수집기는 소요 시간과 성공 여부를 보고합니다. 그래서 출처가 고장 나면 스크랩이 빠지는 대신
  `cubrid_cms_metrics_collector_success{collector="..."} 0`으로 나타납니다. `cubrid server status`가 실패하면 `startinfo`는
  활성 데이터베이스가 없다고 응답합니다. 등록된 데이터베이스가 있는데 `getdbprocstat`도 실패했거나 서버를 보았다면, database
  수집기는 모든 데이터베이스를 down으로 내보내는 대신 마지막으로 성공한 활성 목록을 유지하고 실패로 보고합니다.

## 설정 (`conf/cm.conf`)

| 파라미터 | 값 | 기본값 | 의미 |
|---|---|---|---|
| `cms_metrics` | YES / NO | NO | `/metrics`를 등록하고 수집 스레드를 시작합니다. |
| `cms_metrics_interval` | 5 - 3600 | 15 | 수집 간격(초). |
| `cms_metrics_space_interval` | 5 - 86400 | 60 | 볼륨(`spacedb`) 수집 간격(초). `cms_metrics_interval`의 배수(아래 참고). |
| `cms_metrics_auth` | BASIC / NONE | BASIC | `cm.pass` 사용자로 HTTP 기본 인증을 합니다. |
| `cms_metrics_lock_events` | YES / NO | YES | 이벤트 로그의 `DEADLOCK` / `LOCK_TIMEOUT` 항목을 셉니다. |
| `cms_metrics_lock_event_labels` | NONE / TABLE / PROGRAM / ALL | PROGRAM | 데드락 희생자를 테이블별, 클라이언트 프로그램별로도 셉니다. |
| `cms_metrics_host` | YES / NO | YES | 호스트 메트릭(`cubrid_host_*`). |
| `cms_metrics_space` | YES / NO | YES | 볼륨 메트릭(`cubrid_dbspace_*`, `dbspaceinfo` task). |
| `cms_metrics_statdump` | YES / NO | YES | statdump 메트릭(`cubrid_statdump_*`, `statdump` task). |
| `cms_metrics_statdump_watch` | YES / NO | YES | 서버가 통계를 세도록 동작 중인 데이터베이스마다 `cubrid statdump -i`를 하나 띄워 둡니다([알려진 제약](#알려진-제약) 참고). |
| `cms_metrics_statdump_raw` | YES / NO | NO | `statdump` task 항목 중 따로 이름 붙은 메트릭이 없는 항목을 `cubrid_statdump{db, stat}`로도 내보냅니다(데이터베이스마다 22개). |
| `cms_metrics_transactions` | YES / NO | YES | 데이터베이스별 트랜잭션을 수집합니다(`gettransactioninfo`, `cubrid tranlist`). |
| `cms_metrics_long_transaction_time` | 1 - 86400 | 3 | 오래 걸린다고 볼 쿼리·트랜잭션 시간(초). |
| `cms_metrics_ha` | YES / NO | YES | HA 메트릭(`cubrid_ha_*`). |
| `cms_metrics_broker` | YES / NO | YES | 브로커 메트릭(`cubrid_broker_*`). NO이면 CAS 메트릭도 내보내지 않습니다. |
| `cms_metrics_cas` | YES / NO | YES | `cubrid_cas_*` 시계열(CAS마다 8개)을 내보냅니다. CAS가 많은 브로커라면 NO로 둡니다. `cubrid_broker_cas_by_status`를 포함한 브로커 합계는 그대로 나옵니다. |
| `cms_metrics_plandump` | YES / NO | YES | `cubrid plandump`의 plan cache 적중률을 수집합니다. |
| `cms_metrics_plandump_interval` | 60 - 86400 | 600 | plandump 실행 간격(초). `cms_metrics_interval`의 배수(아래 참고). |

범위를 벗어난 값은 stderr에 보고하고 기본값으로 바꿉니다. 알 수 없는 `cms_metrics_auth` 값이면 인증을 켠 상태로 두고,
알 수 없는 `cms_metrics_lock_event_labels` 값은 PROGRAM으로 봅니다.

[메트릭 목록](#메트릭-목록)의 분류는 모두 끌 수 있습니다. 끈 분류는 유틸리티를 실행하지 않고, 수집기 메트릭을 포함해 아무것도
내보내지 않습니다.

| 분류 | 옵션 | 필요한 옵션 |
|---|---|---|
| CMS / 수집기 | 항상 켜짐 | - |
| 호스트 | `cms_metrics_host` | - |
| 데이터베이스: 상태와 서버 프로세스 | 항상 켜짐: 다른 데이터베이스 분류가 여기서 얻은 동작 중인 DB 목록으로 수집함 | - |
| 데이터베이스: 공간과 볼륨 | `cms_metrics_space` | - |
| 데이터베이스: statdump | `cms_metrics_statdump` (`cms_metrics_statdump_watch`, `cms_metrics_statdump_raw`로 세부 조정) | - |
| 데이터베이스: 트랜잭션 | `cms_metrics_transactions` | - |
| 데이터베이스: 잠금 이벤트 | `cms_metrics_lock_events` | - |
| 데이터베이스: plandump | `cms_metrics_plandump` | - |
| HA | `cms_metrics_ha` | - |
| 브로커 | `cms_metrics_broker` | - |
| CAS | `cms_metrics_cas` | `cms_metrics_broker` |

버전(`cubrid_server_version_info`)은 `cms_metrics_space=NO`여도 볼륨 수집 간격마다 수집합니다. 꺼 둔 분류는 cub_manager
시작 로그에 나옵니다.

`cms_metrics_interval`이 모든 수집의 기본 박자입니다. 볼륨과 plandump는 이 주기의 몇 번째마다 실행하므로, 두 간격은
`cms_metrics_interval`의 배수입니다. 예를 들어 interval이 10초이고 `cms_metrics_space_interval`이 20이면 볼륨은 두 번째
수집마다 실행합니다. `cms_metrics_interval`보다 짧거나 배수가 아닌 값은 배수로 올려 쓰고(interval 10초일 때 5 → 10,
25 → 30) 로그에 남깁니다. 실제로 쓰는 간격은 cub_manager 시작 로그에 나옵니다. 버전은 볼륨과 함께 수집합니다.

## Prometheus

```yaml
scrape_configs:
  - job_name: cubrid_cms
    scheme: https
    metrics_path: /metrics
    scrape_interval: 15s
    tls_config:
      insecure_skip_verify: true        # 또는 ca_file: <cm_ssl_cert.crt>
    basic_auth:
      username: admin
      password_file: /path/to/cms_metrics.pass
    static_configs:
      - targets: ["db-host:8001"]
```

스크랩은 항상 모든 메트릭을 돌려줍니다. 저장하는 시계열을 줄이려면 `cm.conf`에서 메트릭을 끄거나
(`cms_metrics_cas`, `cms_metrics_statdump_raw`, `cms_metrics_transactions` 등. 수집 비용도 줄어듭니다),
위 스크랩 작업에 `metric_relabel_configs`를 넣어 Prometheus에서 버립니다(저장 비용만 줄어듭니다).

```yaml
    metric_relabel_configs:
      - source_labels: [__name__]
        regex: "cubrid_cas_(cpu_percent|memory_bytes)"
        action: drop
```

멈춘 수집([알려진 제약](#알려진-제약) 참고)의 스냅샷은 현재 값으로 내보내지 않습니다. 이 상황과 스크랩 실패에 경보를 겁니다.

```yaml
groups:
  - name: cubrid_cms
    rules:
      - alert: CubridMetricsStale
        expr: cubrid_cms_metrics_snapshot_stale == 1
        for: 1m
        annotations:
          summary: "cub_manager /metrics collection is stuck"
      - alert: CubridCmsDown
        expr: up{job="cubrid_cms"} == 0
        for: 1m
```

## 쿼리 예

| 내용 | PromQL |
|---|---|
| TPS | `sum by (db) (rate(cubrid_statdump_transactions_total{result="commit"}[1m]))` |
| 종류별 QPS | `sum by (db, type) (rate(cubrid_statdump_queries_total[1m]))` |
| 버퍼 적중률 | `cubrid_statdump_page_buffer_hit_ratio` |
| 초당 잠금 대기 | `sum by (db) (rate(cubrid_statdump_lock_waits_total[1m]))` |
| 잠금을 기다리는 트랜잭션 | `cubrid_tranlist_transactions_lock_waiting` |
| 오래 실행 중인 쿼리 | `cubrid_tranlist_transactions_long{kind="query"}` |
| 애플리케이션 트랜잭션 | `sum by (db) (cubrid_tranlist_transactions_by_program{program!~"statdump\|applylogdb\|copylogdb"})` |
| plan cache 적중률 (5분) | `rate(cubrid_statdump_plan_cache_total{event="hit"}[5m]) / rate(cubrid_statdump_plan_cache_total{event="lookup"}[5m])` |
| 데드락 희생자 (5분) | `increase(cubrid_event_deadlocks_total[5m])` |
| 데드락이 난 테이블 (1시간) | `topk(10, increase(cubrid_event_deadlocks_by_table_total[1h]))` |
| 볼륨 사용률 | `cubrid_dbspace_volume_used_bytes / cubrid_dbspace_volume_total_bytes` |
| 사용 중인 CAS | `sum by (broker) (cubrid_broker_cas_by_status{status!="IDLE"})` |
| BUSY인 CAS | `cubrid_cas_status == 2` |
| 초당 브로커 오류 | `rate(cubrid_broker_error_queries_total[1m])` |
| statdump 임의 항목 (`cms_metrics_statdump_raw=YES`) | `rate(cubrid_statdump{stat="num_file_creates"}[1m])` |

## 트랜잭션

`transaction` 수집기는 동작 중인 데이터베이스마다 `gettransactioninfo` task(`cubrid tranlist <db>`)를 실행합니다.
트랜잭션 수(CAS, csql과 `statdump`, `applylogdb`, `copylogdb` 프로세스를 모두 포함하며 `cubrid_tranlist_transactions_by_program`으로
나눠 볼 수 있음), 잠금 보유자를 기다리는 트랜잭션 수, 현재 쿼리나 트랜잭션이 `cms_metrics_long_transaction_time`보다 오래
실행 중인 트랜잭션 수와 그중 가장 긴 시간을 냅니다. 트랜잭션별 SQL 문, 사용자, 호스트, pid는 값마다 시계열이 생기므로 내보내지
않습니다. 목록은 `/cm_api`의 `gettransactioninfo` task로 조회합니다. CUBRID 11 이전의 `tranlist`는 DBA 사용자가 필요하므로
암호 없는 `dba`로 요청합니다.

## plan cache 적중률

statdump의 `Num_plan_cache_lookup`, `_hit`, `_miss`는 `cubrid plandump`가 출력하는 XASL cache의 `Lookups`, `Hits`, `Miss`와
같은 곳(`xcache_find_sha1 ()`)에서 셉니다. 그래서 증가분이 같고, statdump는 감시하는 동안만 세므로 누적값만 다릅니다.
`cubrid_statdump_plan_cache_hit_ratio`는 두 수집 사이의 적중률입니다.

filter predicate cache는 statdump 카운터가 없고 `cubrid plandump` 출력에만 값이 있습니다. `plandump` 수집기는
`cms_metrics_plandump_interval`(기본 600초)마다 `plandump` task를 실행합니다(`plandrop`은 쓰지 않음). plandump는 캐시된
plan을 모두 출력하므로 간격을 길게 둡니다. plandump가 출력하는 그대로 서버 시작 이후의 적중률을 냅니다:
`cubrid_plandump_xasl_cache_hit_ratio`(`Hits` / `Lookups`), `cubrid_plandump_filter_cache_hit_ratio`(`Entry Hits` / `Lookups`).
해당 캐시에 조회가 없었거나(예: 필터 인덱스를 쓰지 않음) 캐시가 꺼져 있으면 그 비율은 나오지 않습니다. 실행 사이에는 볼륨
(`cms_metrics_space_interval`)과 마찬가지로 마지막 값을 그대로 냅니다. 둘 다 거기 들어 있는 데이터베이스가 내려가면 바로 다시 수집합니다.

한 번 실행하는 비용은 남기는 숫자 네 개보다 큽니다. 서버는 캐시된 plan을 모두 돌며 SQL 문과 함께 출력하고, cub_manager는 그 출력
전체를 메모리에 올려 읽습니다. 기본 plan cache(`max_plan_cache_entries` 1000)에서는 많아야 1MB 정도입니다. plan cache를 훨씬 크게
잡았다면 `cms_metrics_plandump_interval`을 늘리거나 `cms_metrics_plandump=NO`로 끕니다. 구간별 XASL 적중률은 추가 비용이 없는
`cubrid_statdump_plan_cache_hit_ratio`로도 볼 수 있습니다.

## HA

호스트에서 CUBRID heartbeat가 실행 중이면(`ha_mode=on`) `ha` 수집기가 다음을 추가합니다.

* 노드: `heartbeatlist` task(`cubrid heartbeat list`)에서 읽습니다. 이 호스트에서 본 각 노드의 상태와
  우선순위입니다(`cubrid_ha_node_*`, `cubrid_ha_is_master`).
* 프로세스: 같은 task에서 읽습니다. 로컬 서버, copylogdb, applylogdb와 그 등록 상태입니다
  (`cubrid_ha_process_*`, `cubrid_ha_server_state`).
* 복제 진행 상황: copylogdb마다 `gethaapplyinfo` task(`cubrid applyinfo -L <복사된 로그> -r <상대 노드> -a <db>`)에서
  읽습니다. 복사된 로그와 원본 로그의 끝, 로그 페이지 수와 추정 초로 나타낸 복사·반영 지연입니다
  (`cubrid_ha_log_eof_pageid`, `cubrid_ha_*_delay_*`).

heartbeat가 없으면 `cubrid_ha_enabled 0`만 내보냅니다. `cubrid heartbeat stop` 뒤에는 cub_master가 노드 상태를 `unknown`으로
응답하므로 `cubrid_ha_enabled`는 0이고 `cubrid_ha_local_node{state="unknown"}`이 나옵니다. 모든 노드를 스크랩하고
대상마다 `node` 라벨을 붙이십시오. 노드의 역할은 `cubrid_ha_local_node`의 `state`로 알 수 있습니다
(`cubrid_ha_is_master`는 마스터인지만 알려 줌).

상대 노드의 서버가 내려가는 등으로 `cubrid applyinfo`가 실패하면 `cubrid_ha_applyinfo_success`가 0이 되고 그 복사된 로그의
지연 메트릭은 나오지 않습니다. 이때도 `ha` 수집기 자체는 성공으로 봅니다.

## 데드락과 잠금 타임아웃

CUBRID 11.x의 `statdump`에는 데드락 카운터가 없고, 에러 로그도 좋은 출처가 아닙니다.
에러 로그는 희생자마다 `-72`(unilaterally aborted)를 두 번 쓰고, 데드락이 아닌 중단에도 씁니다.
이벤트 로그는 정확합니다. 데드락 탐지기가 희생자마다 항목을 하나 쓰고
(`lock_manager.c`, `event_log_start (thread_p, "DEADLOCK")`), 잠금 타임아웃은 각각 `LOCK_TIMEOUT` 항목을 하나 씁니다.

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

`lockevent` 수집기는 데이터베이스마다 서버 로그 디렉터리(`$CUBRID/log/server`)의 `<db>_latest.event`를 따라갑니다.
이 링크는 현재 서버 부팅의 이벤트 로그를 가리킵니다. 이 수집기는 다음과 같이 동작합니다.

* `cubrid_event_deadlocks_total`(희생자 수), `cubrid_event_lock_timeouts_total`과 각각의 마지막 발생 시각을 내보냅니다.
* `cms_metrics_lock_event_labels`를 설정하면 각 희생자를 기다리던 잠금의 테이블(`cubrid_event_deadlocks_by_table_total`)과
  프로그램(`cubrid_event_deadlocks_by_program_total`)별로도 셉니다. 프로그램은 CAS면 브로커 이름(`broker1_cub_cas_2` → `broker1`),
  아니면 `csql` 같은 프로그램 이름입니다. 데이터베이스당 최대 50개 값까지이며 나머지는 `other`로 셉니다.
* **서버 시작 이후**로 셉니다. 이벤트 파일은 서버 부팅마다 새로 생기므로, 새 파일(서버 재시작)이 생기면 카운터가 0부터
  시작합니다. Prometheus는 이를 카운터 리셋으로 처리합니다. cub_manager를 재시작하면 파일을(`.bak`부터) 처음부터 다시 읽어 같은 값을
  냅니다. 데이터베이스마다 한 주기에 최대 64MB를 읽으며, 파일 끝까지 한 번 읽기 전에는 그 데이터베이스의 `cubrid_event_*`를 내보내지
  않습니다(값이 이전보다 작았다가 다시 올라가 없던 증가로 보이기 때문). 그동안 `cubrid_cms_metrics_lockevent_caught_up`은 0입니다.
* 로테이션을 따라갑니다. 파일이 `error_log_size`를 넘으면 서버가 `<파일>.bak`으로 이름을 바꿉니다. 옛 파일의 나머지는
  열린 디스크립터로 새 파일보다 먼저 읽고, 아직 읽지 않은 `.bak`(한 주기에 로테이션이 두 번 일어난 경우)도 읽습니다.
* 파일만 사용하고 CUBRID API는 쓰지 않습니다. 그래서 이 형식을 쓰는 서버 버전이면 어느 버전에서나 동작하며,
  같은 호스트의 데이터베이스만 셀 수 있습니다.

잠금 타임아웃이 유한한 희생자는 `-72`(트랜잭션 중단) 대신 `-966`(문장 실패)을 받지만, 둘 다 `DEADLOCK` 항목 하나입니다.

## 알려진 제약

* **로테이션 후의 데드락.** 이벤트 로그가 로테이션된 뒤 cub_manager를 재시작하면 디스크에 남은 것(파일과 그 `.bak`)만
  셀 수 있으므로 카운터가 줄어듭니다(Prometheus에서는 카운터 리셋). 한 수집 주기 안에 로테이션이 세 번 일어나면 파일
  하나를 잃습니다. 이는 `error_log_size`가 최솟값(8000바이트, 기본값은 512MB)에 가까울 때나 일어납니다.
  이벤트 로그를 쓰지 못하는 서버(권한 없음, 디스크 부족)의 이벤트는 세지 못합니다.
* **감시하는 동안만 셈.** 실행 통계는 `cubrid statdump -i`(또는 다른 watcher, 또는 `stats_on=yes`)가 붙어 있는 동안에만
  셉니다. `start_statdump`가 띄운 statdump를 CUBRID Manager 클라이언트가 정지하면
  (`stop_statdump`) 다음 주기에 다시 시작합니다(`cubrid_statdump_watcher_restarts_total`). 그 사이의 활동은 세지 않으며,
  카운터는 리셋되지 않으므로 `rate()`에는 그 구간의 증가량이 적게 보일 뿐입니다.
  statdump는 cub_manager를 재시작해도 계속 실행되고, 다음 cub_manager가 이를 넘겨받습니다(`start_statdump`가
  `"launch":"existing"`으로 응답). 그래서 재시작으로 세지 않습니다. `cubrid_statdump_watch_start_time_seconds`는
  실행 중인 statdump의 시작 시각입니다. 이 cub_manager가 띄웠으면 띄운 시각이고, 다른 곳이나 이전 cub_manager가 띄운
  것이면 그 프로세스의 시작 시각(`/proc/<pid>/stat`)입니다.
* **띄워 두는 statdump** (`cms_metrics_statdump_watch=YES`):
  * CUBRID Manager 클라이언트가 오래 멈출 수 없습니다. `stop_statdump`로 멈춰도 다음 주기에 다시 띄웁니다.
  * cub_manager의 statdump 자리 16개(`MAX_STATDUMP_PROC`) 중 하나씩 차지합니다. 동작 중인 데이터베이스가 16개를 넘으면 나머지의
    통계는 켜 둘 수 없고, CUBRID Manager 클라이언트도 "too many concurrent statdump processes"를 더 빨리 받습니다.
  * 서버는 통계(perfmon watch)를 늘 켜 두며, statdump는 데이터베이스의 클라이언트로 `cubrid tranlist`에 보입니다(프로그램 `statdump`).

  `cms_metrics_statdump_watch=NO`이면 이런 일이 없는 대신, 다른 곳에서 통계를 지켜보지 않는 한(다른 `cubrid statdump -i` 또는
  `stats_on=yes`) `cubrid_statdump_*` 카운터는 0으로 남고 watcher 메트릭은 내보내지 않습니다.
* **데이터베이스당 연결 하나.** 그 statdump는 해당 데이터베이스의 클라이언트입니다(다른 `cubrid statdump -i`와 같음).
  또 매 주기 데이터베이스마다 짧은 `cubrid statdump`를 한 번 더 실행합니다.
* **유틸리티에 타임아웃 없음.** task는 `/cm_api`에서와 마찬가지로 CUBRID 유틸리티를 실행하고 끝날 때까지 기다립니다.
  유틸리티가(서버가 멈추면 유틸리티도) 멈추면 수집도 멈춥니다. 스냅샷이 3 × `cms_metrics_interval`(최소 60초)보다 오래되면
  `/metrics`는 `cubrid_cms_*` 메트릭만 내보내고, `cubrid_cms_metrics_snapshot_stale 1`과 멈춘 수집기를 알려 주는
  `cubrid_cms_metrics_collector_running_seconds{collector}`를 냅니다. 오래된 값이 현재 값처럼 보이지 않게 하기 위해서입니다.
* **로그 볼륨**은 크기만 보고합니다(`cubrid_dbspace_log_volume_bytes`). `spacedb`가 로그 볼륨의 사용량·여유 공간을 주지 않습니다.
* **플랫폼.** 호스트, 데이터베이스 프로세스, statdump 수집기는 Linux 전용입니다. 다른 플랫폼에서는 데이터베이스 목록,
  볼륨, 브로커만 수집합니다.

## 메트릭 목록

`cms_metrics_statdump_raw=YES`이면 `statdump` task 항목 중 아래에 따로 이름 붙은 메트릭이 없는 항목(76개 중 22개,
`num_file_creates`처럼 task가 붙인 이름)을 `cubrid_statdump{db, stat}`(untyped)로도 내보냅니다. `num_*` 항목은 누적 카운터입니다. 엔진이 출력하지 않는 항목은 0입니다.

**CUBRID 값** 열은 메트릭이 읽는 CUBRID 값입니다. task 이름 뒤는 그 task 응답의 필드이고, 괄호 안은 그 값을 만드는
CUBRID 유틸리티나 엔진의 값입니다. `cubrid statdump` 항목은 `cubrid statdump` 출력에 나오는 이름입니다.

### CMS / 수집기

| 메트릭 | 타입 | 라벨 | 설명 | CUBRID 값 |
|---|---|---|---|---|
| `cubrid_cms_up` | gauge | - | CUBRID Manager Server가 응답하는지 (항상 1). | cub_manager 내부 (항상 1) |
| `cubrid_cms_info` | gauge | version, engine_version, engine_build | CUBRID Manager Server와 엔진 버전 (항상 1). | CMS 빌드 번호, 엔진 버전은 시작할 때 읽은 `cubrid --version` |
| `cubrid_server_version_info` | gauge | version, build, release | getenv task의 CUBRID 서버 버전 (`CUBRIDVER`, cubrid_rel), 항상 1. | `getenv` task: `CUBRIDVER` (`cubrid_rel` 출력) |
| `cubrid_cms_start_time_seconds` | gauge | - | cub_manager의 메트릭 모듈이 시작한 시각 (unix 시간). | cub_manager 내부 (metrics 모듈 시작 시각) |
| `cubrid_cms_metrics_scrapes_total` | counter | - | /metrics가 처리한 요청 수. | cub_manager 내부 (/metrics 요청 수) |
| `cubrid_cms_metrics_auth_failures_total` | counter | - | 인증 실패로 거절한 /metrics 요청 수. | cub_manager 내부 (거절한 요청 수) |
| `cubrid_cms_metrics_interval_seconds` | gauge | - | cms_metrics_interval 값. | `cm.conf`: `cms_metrics_interval` |
| `cubrid_cms_metrics_snapshot_ready` | gauge | - | 시작 후 수집을 한 번이라도 마쳤는지. | cub_manager 내부 (수집 스레드) |
| `cubrid_cms_metrics_snapshot_age_seconds` | gauge | - | 제공 중인 스냅샷의 나이. | cub_manager 내부 (수집 스레드) |
| `cubrid_cms_metrics_snapshot_stale` | gauge | - | 스냅샷이 너무 오래되어(수집이 멈춤) 내보내지 않는지. 이때는 cubrid_cms_* 메트릭만 나감. | cub_manager 내부 (수집 스레드) |
| `cubrid_cms_metrics_collector_running_seconds` | gauge | collector | 수집 스레드가 실행 중인 수집기가 돌고 있는 시간 (실행 중일 때만). | cub_manager 내부 (수집 스레드) |
| `cubrid_cms_metrics_last_collect_timestamp_seconds` | gauge | - | 스냅샷을 만든 시각 (unix 시간). | cub_manager 내부 (수집 스레드) |
| `cubrid_cms_metrics_collector_duration_seconds` | gauge | collector | 수집기의 마지막 실행에 걸린 시간. | cub_manager 내부 (수집 스레드) |
| `cubrid_cms_metrics_collector_success` | gauge | collector | 수집기의 마지막 실행이 성공했는지. | cub_manager 내부 (수집 스레드) |
| `cubrid_cms_metrics_collector_errors_total` | counter | collector | 수집기가 실패한 횟수. | cub_manager 내부 (수집 스레드) |
| `cubrid_cms_metrics_lockevent_bytes_read_total` | counter | db | 잠금 이벤트 수집기가 읽은 이벤트 로그 바이트 수. | `$CUBRID/log/server/<db>_latest.event`에서 읽은 바이트 |
| `cubrid_cms_metrics_lockevent_rotations_total` | counter | db | 잠금 이벤트 수집기가 따라간 이벤트 로그 로테이션(.bak으로) 횟수. | 수집기가 본 이벤트 로그의 `.bak` 로테이션 |
| `cubrid_cms_metrics_lockevent_caught_up` | gauge | db | 잠금 이벤트 수집기가 이벤트 로그를 끝까지 한 번 읽었는지 (그 전에는 그 데이터베이스의 cubrid_event_*가 없음). | 이벤트 로그를 끝까지 읽었는지 |
| `cubrid_cms_metrics_collect_duration_seconds` | gauge | - | 마지막 수집 주기에 걸린 시간. | cub_manager 내부 (수집 스레드) |
| `cubrid_cms_metrics_collect_cycles_total` | counter | - | 실행한 수집 주기 수. | cub_manager 내부 (수집 스레드) |
| `cubrid_cms_metrics_space_last_collect_timestamp_seconds` | gauge | - | 볼륨(space) 메트릭을 마지막으로 수집한 시각 (unix 시간). | cub_manager 내부 (수집 스레드) |
| `cubrid_cms_metrics_plandump_last_collect_timestamp_seconds` | gauge | - | plandump 메트릭을 마지막으로 수집한 시각 (unix 시간). | cub_manager 내부 (수집 스레드) |

### 호스트

| 메트릭 | 타입 | 라벨 | 설명 | CUBRID 값 |
|---|---|---|---|---|
| `cubrid_host_cpu_seconds_total` | counter | mode | 호스트가 모드별로 쓴 CPU 시간. | `/proc/stat`의 `cpu` 줄: user, nice, system, idle, iowait, irq, softirq, steal (tick ÷ `CLK_TCK`) |
| `cubrid_host_boot_time_seconds` | gauge | - | 호스트 부팅 시각 (unix 시간). | `/proc/stat` `btime` |
| `cubrid_host_procs_running` | gauge | - | 호스트에서 실행 가능한 프로세스 수. | `/proc/stat` `procs_running` |
| `cubrid_host_cpus` | gauge | - | 호스트의 논리 CPU 수. | `/proc/stat`의 `cpuN` 줄 수 |
| `cubrid_host_load1` | gauge | - | 호스트의 1분 load average. | `/proc/loadavg` 첫째 값 |
| `cubrid_host_load5` | gauge | - | 호스트의 5분 load average. | `/proc/loadavg` 둘째 값 |
| `cubrid_host_load15` | gauge | - | 호스트의 15분 load average. | `/proc/loadavg` 셋째 값 |
| `cubrid_host_memory_total_bytes` | gauge | - | 호스트의 전체 물리 메모리. | `/proc/meminfo` `MemTotal` (kB × 1024) |
| `cubrid_host_memory_free_bytes` | gauge | - | 호스트의 여유 물리 메모리. | `/proc/meminfo` `MemFree` (kB × 1024) |
| `cubrid_host_memory_available_bytes` | gauge | - | 새 작업에 쓸 수 있는 물리 메모리 (MemAvailable). | `/proc/meminfo` `MemAvailable` (kB × 1024) |
| `cubrid_host_memory_buffers_bytes` | gauge | - | 블록 장치 버퍼에 쓰인 메모리. | `/proc/meminfo` `Buffers` (kB × 1024) |
| `cubrid_host_memory_cached_bytes` | gauge | - | 페이지 캐시에 쓰인 메모리. | `/proc/meminfo` `Cached` (kB × 1024) |
| `cubrid_host_swap_total_bytes` | gauge | - | 호스트의 전체 스왑 공간. | `/proc/meminfo` `SwapTotal` (kB × 1024) |
| `cubrid_host_swap_free_bytes` | gauge | - | 호스트의 여유 스왑 공간. | `/proc/meminfo` `SwapFree` (kB × 1024) |
| `cubrid_host_uptime_seconds` | gauge | - | 호스트 가동 시간. | `/proc/uptime` 첫째 값 |
| `cubrid_host_filesystem_size_bytes` | gauge | mountpoint, device, fstype | 파일 시스템 크기. | `/proc/mounts`의 마운트 지점에 `statvfs ()`: `f_blocks × f_frsize` |
| `cubrid_host_filesystem_free_bytes` | gauge | mountpoint, device, fstype | 파일 시스템 여유 공간 (예약 블록 포함). | `/proc/mounts`의 마운트 지점에 `statvfs ()`: `f_bfree × f_frsize` |
| `cubrid_host_filesystem_avail_bytes` | gauge | mountpoint, device, fstype | root가 아닌 사용자가 쓸 수 있는 파일 시스템 공간. | `/proc/mounts`의 마운트 지점에 `statvfs ()`: `f_bavail × f_frsize` |
| `cubrid_host_filesystem_files` | gauge | mountpoint, device, fstype | 파일 시스템의 inode 수. | `/proc/mounts`의 마운트 지점에 `statvfs ()`: `f_files` |
| `cubrid_host_filesystem_files_free` | gauge | mountpoint, device, fstype | 파일 시스템의 여유 inode 수. | `/proc/mounts`의 마운트 지점에 `statvfs ()`: `f_ffree` |

### 데이터베이스: 상태와 서버 프로세스

| 메트릭 | 타입 | 라벨 | 설명 | CUBRID 값 |
|---|---|---|---|---|
| `cubrid_db_up` | gauge | db | 데이터베이스 서버가 실행 중인지 (1) 아닌지 (0). | `startinfo` task: `databases.txt`의 DB(`dblist`)가 `activelist`(`cubrid server status`)에 있는지 |
| `cubrid_db_ha_mode` | gauge | db | 데이터베이스가 HA 모드로 실행되는지 (1) 아닌지 (0): heartbeat가 그 서버를 실행 중인지 (heartbeatlist). | `heartbeatlist` task: `cubrid heartbeat list`에 그 DB의 서버가 있는지 |
| `cubrid_databases` | gauge | state | 상태별 데이터베이스 수. | `startinfo` task: `dblist`(registered, `databases.txt`)와 `activelist`(active)의 개수 |
| `cubrid_db_server_cpu_seconds_total` | counter | db, mode | 데이터베이스 서버 프로세스가 쓴 CPU 시간. | `getdbprocstat` task: `cpu_user`, `cpu_kernel` = `/proc/<cub_server pid>/stat`의 `utime`, `stime` (tick ÷ `CLK_TCK`) |
| `cubrid_db_server_resident_memory_bytes` | gauge | db | 데이터베이스 서버 프로세스의 상주 메모리 크기. | `getdbprocstat` task: `mem_physical` = `/proc/<cub_server pid>/statm`의 resident × 페이지 크기 |
| `cubrid_db_server_virtual_memory_bytes` | gauge | db | 데이터베이스 서버 프로세스의 가상 메모리 크기. | `getdbprocstat` task: `mem_virtual` = `/proc/<cub_server pid>/statm`의 size × 페이지 크기 |

### 데이터베이스: 공간과 볼륨

| 메트릭 | 타입 | 라벨 | 설명 | CUBRID 값 |
|---|---|---|---|---|
| `cubrid_dbspace_page_size_bytes` | gauge | db | 데이터베이스의 데이터 페이지 크기. | `dbspaceinfo` task (`cubrid spacedb`): `pagesize` |
| `cubrid_dbspace_log_page_size_bytes` | gauge | db | 데이터베이스의 로그 페이지 크기. | `dbspaceinfo` task (`cubrid spacedb`): `logpagesize` |
| `cubrid_dbspace_total_bytes` | gauge | db, type, purpose | 볼륨 종류·용도별 데이터베이스 전체 공간. | `dbspaceinfo` task (`cubrid spacedb`): `dbinfo`의 `total_size`(페이지) × `pagesize` |
| `cubrid_dbspace_used_bytes` | gauge | db, type, purpose | 볼륨 종류·용도별 데이터베이스 사용 공간. | `dbspaceinfo` task (`cubrid spacedb`): `dbinfo`의 `used_size`(페이지) × `pagesize` |
| `cubrid_dbspace_free_bytes` | gauge | db, type, purpose | 볼륨 종류·용도별 데이터베이스 여유 공간. | `dbspaceinfo` task (`cubrid spacedb`): `dbinfo`의 `free_size`(페이지) × `pagesize` |
| `cubrid_dbspace_volumes` | gauge | db, type, purpose | 볼륨 종류·용도별 볼륨 수. | `dbspaceinfo` task (`cubrid spacedb`): `dbinfo`의 `volume_count` |
| `cubrid_dbspace_volume_total_bytes` | gauge | db, volume, volid, type, purpose | 볼륨의 전체 크기. | `dbspaceinfo` task (`cubrid spacedb`): `spaceinfo`의 `totalpage` × `pagesize` |
| `cubrid_dbspace_volume_used_bytes` | gauge | db, volume, volid, type, purpose | 볼륨의 사용 크기. | `dbspaceinfo` task (`cubrid spacedb`): `spaceinfo`의 `usedpage` × `pagesize` |
| `cubrid_dbspace_volume_free_bytes` | gauge | db, volume, volid, type, purpose | 볼륨의 여유 크기. | `dbspaceinfo` task (`cubrid spacedb`): `spaceinfo`의 `freepage` × `pagesize` |
| `cubrid_dbspace_log_volume_bytes` | gauge | db, volume, type | 로그 볼륨(active 또는 archive)의 크기. | `dbspaceinfo` task (`cubrid spacedb`): `spaceinfo`의 `totalpage` × `logpagesize` (`Active_log`, `Archive_log` 타입) |
| `cubrid_dbspace_archive_logs` | gauge | db | 보관 로그 볼륨 수 (임시 보관 로그 포함). | `dbspaceinfo` task (`cubrid spacedb`): `spaceinfo`의 `Archive_log` 볼륨 수 |
| `cubrid_dbspace_files` | gauge | db, data_type | 데이터 종류별 파일 수. | `dbspaceinfo` task (`cubrid spacedb`): `fileinfo`의 `file_count` |
| `cubrid_dbspace_file_space_bytes` | gauge | db, data_type, kind | 데이터 종류·구분별 파일 공간. | `dbspaceinfo` task (`cubrid spacedb`): `fileinfo`의 `used_size`, `file_table_size`, `reserved_size`, `total_size`(페이지) × `pagesize` |

### 데이터베이스: statdump

| 메트릭 | 타입 | 라벨 | 설명 | CUBRID 값 |
|---|---|---|---|---|
| `cubrid_statdump_watcher_up` | gauge | db | 통계를 켜 두는 cubrid statdump가 실행 중인지. | `start_statdump` task: `cubrid statdump -i`의 pid가 살아 있는지 (`/proc/<pid>/cmdline`) |
| `cubrid_statdump_watcher_restarts_total` | counter | db | 통계를 켜 두는 cubrid statdump를 다시 시작한 횟수. | `start_statdump` task: 새 pid를 본 횟수 |
| `cubrid_statdump_success` | gauge | db | 데이터베이스의 statdump가 성공했는지. | `statdump` task(`cubrid statdump`) 응답 여부 |
| `cubrid_statdump_watch_start_time_seconds` | gauge | db | 데이터베이스의 통계 감시를 시작한 시각 (카운터는 감시하는 동안만 셈). | `start_statdump` task: 이 cub_manager가 statdump를 띄운 시각, 또는 task가 돌려준 pid 프로세스의 시작 시각(`/proc/<pid>/stat`) |
| `cubrid_statdump_transactions_total` | counter | db, result | 결과별 종료된 트랜잭션 수. | `cubrid statdump`: `Num_tran_commits` (commit), `Num_tran_rollbacks` (rollback) |
| `cubrid_statdump_savepoints_total` | counter | db | 저장점 수. | `cubrid statdump`: `Num_tran_savepoints` |
| `cubrid_statdump_transaction_interrupts_total` | counter | db | 중단된 트랜잭션 수. | `cubrid statdump`: `Num_tran_interrupts` |
| `cubrid_statdump_queries_total` | counter | db, type | 종류별 실행한 쿼리 수. | `cubrid statdump`: `Num_query_selects` (select), `Num_query_inserts` (insert), `Num_query_updates` (update), `Num_query_deletes` (delete) |
| `cubrid_statdump_query_scans_total` | counter | db, scan | 종류별 시작한 스캔 수. | `cubrid statdump`: `Num_query_sscans` (sequential), `Num_query_iscans` (index), `Num_query_lscans` (list) |
| `cubrid_statdump_query_joins_total` | counter | db, join | 종류별 실행한 조인 수. | `cubrid statdump`: `Num_query_nljoins` (nested_loop), `Num_query_mjoins` (merge) |
| `cubrid_statdump_holdable_cursors` | gauge | db | holdable 커서 수. | `cubrid statdump`: `Num_query_holdable_cursors` |
| `cubrid_statdump_page_fetches_total` | counter | db | 데이터 페이지 fetch 수 (논리 읽기). | `cubrid statdump`: `Num_data_page_fetches` |
| `cubrid_statdump_page_dirties_total` | counter | db | dirty가 된 데이터 페이지 수. | `cubrid statdump`: `Num_data_page_dirties` |
| `cubrid_statdump_page_io_total` | counter | db, op | 연산별 데이터 페이지 물리 I/O 수. | `cubrid statdump`: `Num_data_page_ioreads` (read), `Num_data_page_iowrites` (write) |
| `cubrid_statdump_page_buffer_hit_ratio` | gauge | db | 직전 수집 이후 데이터 페이지 버퍼 적중률 (0..1): 그 구간의 (fetches - ioreads) / fetches. fetch가 없던 구간은 내보내지 않음. | `cubrid statdump`: `Num_data_page_fetches`, `Num_data_page_ioreads` (두 수집 사이 증가분) |
| `cubrid_statdump_file_io_total` | counter | db, op | 연산별 파일 I/O 수. | `cubrid statdump`: `Num_file_ioreads` (read), `Num_file_iowrites` (write), `Num_file_iosynches` (sync) |
| `cubrid_statdump_file_pages_total` | counter | db, op | 할당·해제된 파일 페이지 수. | `cubrid statdump`: `Num_file_page_allocs` (alloc), `Num_file_page_deallocs` (dealloc) |
| `cubrid_statdump_log_page_io_total` | counter | db, op | 연산별 로그 페이지 물리 I/O 수. | `cubrid statdump`: `Num_log_page_ioreads` (read), `Num_log_page_iowrites` (write) |
| `cubrid_statdump_log_append_records_total` | counter | db | 추가된 로그 레코드 수. | `cubrid statdump`: `Num_log_append_records` |
| `cubrid_statdump_log_archives_total` | counter | db | 만들어진 보관 로그 수. | `cubrid statdump`: `Num_log_archives` |
| `cubrid_statdump_log_wals_total` | counter | db | WAL(write-ahead logging) 때문에 강제된 로그 flush 수. | `cubrid statdump`: `Num_log_wals` |
| `cubrid_statdump_locks_acquired_total` | counter | db, target | 대상별 획득한 잠금 수. | `cubrid statdump`: `Num_page_locks_acquired` (page), `Num_object_locks_acquired` (object) |
| `cubrid_statdump_locks_converted_total` | counter | db, target | 대상별 변환된 잠금 수. | `cubrid statdump`: `Num_page_locks_converted` (page), `Num_object_locks_converted` (object) |
| `cubrid_statdump_locks_rerequested_total` | counter | db, target | 대상별 재요청된 잠금 수. | `cubrid statdump`: `Num_page_locks_re-requested` (page), `Num_object_locks_re-requested` (object) |
| `cubrid_statdump_lock_waits_total` | counter | db, target | 대상별 기다려야 했던 잠금 요청 수. | `cubrid statdump`: `Num_page_locks_waits` (page), `Num_object_locks_waits` (object) |
| `cubrid_statdump_btree_ops_total` | counter | db, op | 종류별 B-tree 연산 수. | `cubrid statdump`: `Num_btree_inserts` (insert), `Num_btree_deletes` (delete), `Num_btree_updates` (update), `Num_btree_splits` (split), `Num_btree_merges` (merge), `Num_btree_covered` (covered), `Num_btree_noncovered` (noncovered) |
| `cubrid_statdump_sort_pages_total` | counter | db, kind | 종류별 정렬 페이지 수. | `cubrid statdump`: `Num_sort_io_pages` (io), `Num_sort_data_pages` (data) |
| `cubrid_statdump_network_requests_total` | counter | db | 서버가 받은 클라이언트 요청 수. | `cubrid statdump`: `Num_network_requests` |
| `cubrid_statdump_plan_cache_hit_ratio` | gauge | db | 직전 수집 이후 XASL plan cache의 lookup 대비 hit 비율 (0..1). lookup이 없던 구간은 내보내지 않음. | `cubrid statdump`: `Num_plan_cache_hit` ÷ `Num_plan_cache_lookup` (두 수집 사이 증가분) |
| `cubrid_statdump_plan_cache_total` | counter | db, event | 쿼리 계획 캐시 이벤트 수. | `cubrid statdump`: `Num_plan_cache_lookup` (lookup), `Num_plan_cache_hit` (hit), `Num_plan_cache_miss` (miss), `Num_plan_cache_add` (add), `Num_plan_cache_full` (full), `Num_plan_cache_delete` (delete) |
| `cubrid_statdump_ha_replication_delay_seconds` | gauge | db | HA 복제 지연. | `cubrid statdump`: `Time_ha_replication_delay` |
| `cubrid_statdump_prior_lsa_list_size` | gauge | db | prior LSA 리스트의 크기. | `cubrid statdump`: `Num_prior_lsa_list_size` |
| `cubrid_statdump` | untyped | db, stat | 따로 이름 붙은 메트릭이 없는 statdump task 항목 (카운터는 감시하는 동안 누적). `cms_metrics_statdump_raw=YES`일 때만. | `cubrid statdump`: `stat` 라벨의 항목 (예: `num_file_creates` = `Num_file_creates`) |

### 데이터베이스: 트랜잭션

| 메트릭 | 타입 | 라벨 | 설명 | CUBRID 값 |
|---|---|---|---|---|
| `cubrid_tranlist_long_transaction_threshold_seconds` | gauge | - | cms_metrics_long_transaction_time: 오래 걸린다고 볼 쿼리·트랜잭션 시간. | `cm.conf`: `cms_metrics_long_transaction_time` |
| `cubrid_tranlist_success` | gauge | db | 데이터베이스의 tranlist가 성공했는지. | `gettransactioninfo` task (`cubrid tranlist`) 응답 여부 |
| `cubrid_tranlist_transactions_active` | gauge | db | 데이터베이스의 트랜잭션 수(cubrid tranlist). 유틸리티와 HA 프로세스 포함. | `gettransactioninfo` task (`cubrid tranlist`): 행 수 |
| `cubrid_tranlist_transactions_by_program` | gauge | db, program | 클라이언트 프로그램별 트랜잭션 수. CAS는 브로커 이름 (최대 50개, 나머지는 "other"). | `gettransactioninfo` task (`cubrid tranlist`): `Program name`별 행 수 (`<broker>_cub_cas_<n>` → `<broker>`) |
| `cubrid_tranlist_transactions_lock_waiting` | gauge | db | 잠금 보유자를 기다리는 트랜잭션 수. | `gettransactioninfo` task (`cubrid tranlist`): `Wait for lock holder`가 -1이 아닌 행 수 |
| `cubrid_tranlist_transactions_long` | gauge | db, kind | 현재 쿼리(query) 또는 트랜잭션(transaction)이 기준보다 오래 실행 중인 트랜잭션 수. | `gettransactioninfo` task (`cubrid tranlist`): `Query time`(query) / `Tran time`(transaction)이 기준을 넘는 행 수 |
| `cubrid_tranlist_transaction_longest_seconds` | gauge | db, kind | 트랜잭션 중 가장 긴 쿼리 시간(query)과 트랜잭션 시간(transaction). | `gettransactioninfo` task (`cubrid tranlist`): 가장 큰 `Query time`(query) / `Tran time`(transaction) |

### 데이터베이스: 잠금 이벤트

| 메트릭 | 타입 | 라벨 | 설명 | CUBRID 값 |
|---|---|---|---|---|
| `cubrid_event_deadlocks_total` | counter | db | 서버 시작 이후 데드락 희생자 수. 이벤트 로그의 DEADLOCK 항목에서 셈. | `$CUBRID/log/server/<db>_latest.event`: `DEADLOCK` 항목 수 |
| `cubrid_event_lock_timeouts_total` | counter | db | 서버 시작 이후 잠금 타임아웃 수. 이벤트 로그의 LOCK_TIMEOUT 항목에서 셈. | `$CUBRID/log/server/<db>_latest.event`: `LOCK_TIMEOUT` 항목 수 |
| `cubrid_event_deadlock_last_timestamp_seconds` | gauge | db | 마지막 데드락 희생자가 선택된 시각 (unix 시간). | `$CUBRID/log/server/<db>_latest.event`: 마지막 `DEADLOCK` 항목의 시각 |
| `cubrid_event_lock_timeout_last_timestamp_seconds` | gauge | db | 마지막 잠금 타임아웃이 일어난 시각 (unix 시간). | `$CUBRID/log/server/<db>_latest.event`: 마지막 `LOCK_TIMEOUT` 항목의 시각 |
| `cubrid_event_deadlocks_by_table_total` | counter | db, table | 희생자가 기다리던 잠금의 테이블별 데드락 희생자 수 (cms_metrics_lock_event_labels가 TABLE 또는 ALL). | `$CUBRID/log/server/<db>_latest.event`: 희생자(`(Deadlock Victim)`)의 `lock:` 줄의 `table=` |
| `cubrid_event_deadlocks_by_program_total` | counter | db, program | 클라이언트 프로그램별 데드락 희생자 수. CAS는 브로커 이름 (PROGRAM 또는 ALL). | `$CUBRID/log/server/<db>_latest.event`: 희생자의 `client:` 줄의 프로그램 |

### 데이터베이스: plandump

| 메트릭 | 타입 | 라벨 | 설명 | CUBRID 값 |
|---|---|---|---|---|
| `cubrid_plandump_success` | gauge | db | 데이터베이스의 plandump가 성공했는지. | `plandump` task(`cubrid plandump`) 응답 여부 |
| `cubrid_plandump_xasl_cache_hit_ratio` | gauge | db | 서버 시작 이후 XASL cache의 lookup 대비 hit 비율, cubrid plandump 기준 (0..1). | `cubrid plandump`의 `XASL cache` 절: `Hits` ÷ `Lookups` |
| `cubrid_plandump_filter_cache_hit_ratio` | gauge | db | 서버 시작 이후 filter predicate cache의 lookup 대비 entry hit 비율, cubrid plandump 기준 (0..1). | `cubrid plandump`의 `Filter predicate cache` 절: `Entry Hits` ÷ `Lookups` |

### HA

| 메트릭 | 타입 | 라벨 | 설명 | CUBRID 값 |
|---|---|---|---|---|
| `cubrid_ha_enabled` | gauge | - | 이 호스트에서 CUBRID HA(heartbeat)가 실행 중인지. | `heartbeatlist` task (`cubrid heartbeat list`)가 현재 노드를 돌려주고 그 `currentnodestate`가 `unknown`이 아닌지 |
| `cubrid_ha_local_node` | gauge | node, state | HA 그룹에서 이 호스트와 그 상태 (해당 값에 1). | `heartbeatlist` task (`cubrid heartbeat list`): `currentnode`, `currentnodestate` |
| `cubrid_ha_is_master` | gauge | - | 이 호스트가 HA 마스터 노드인지. | `heartbeatlist` task (`cubrid heartbeat list`): `currentnodestate`가 `master`인지 |
| `cubrid_ha_node_state` | gauge | node, state | 이 호스트에서 본 각 HA 노드의 상태 (해당 값에 1). | `heartbeatlist` task (`cubrid heartbeat list`): 노드 목록의 `hostname`, `state` |
| `cubrid_ha_node_priority` | gauge | node | HA 노드의 우선순위 (1이 가장 높음). | `heartbeatlist` task (`cubrid heartbeat list`): 노드 목록의 `priority` |
| `cubrid_ha_process_pid` | gauge | type, db, source | HA 프로세스(server, copylogdb, applylogdb)의 pid. | `heartbeatlist` task (`cubrid heartbeat list`): server, copylogdb, applylogdb 프로세스의 `pid` |
| `cubrid_ha_process_state` | gauge | type, db, source, state | cub_master에 등록된 HA 프로세스의 상태 (해당 값에 1). | `heartbeatlist` task (`cubrid heartbeat list`): 프로세스의 `state` (cub_master에 등록된 상태) |
| `cubrid_ha_server_state` | gauge | db, state | 로컬 데이터베이스 서버의 HA 상태 (해당 값에 1). | `heartbeatlist` task (`cubrid heartbeat list`): server `state`의 `_and_` 뒷부분 (`registered_and_active` → `active`) |
| `cubrid_ha_applyinfo_success` | gauge | db, source | 복사된 로그에 대한 마지막 applyinfo가 성공했는지. | `gethaapplyinfo` task (`cubrid applyinfo -L <copied log> -r <peer> -a <db>`) 응답 여부 |
| `cubrid_ha_log_eof_pageid` | gauge | db, source, log | 로그 끝의 페이지 ID: 복사된 로그(copied)와 원본 서버(active). | `gethaapplyinfo` task (`cubrid applyinfo -L <copied log> -r <peer> -a <db>`): `Copied Active Info.`(copied), `Active Info.`(active)의 `EOF LSA` 페이지 번호 |
| `cubrid_ha_copy_delay_pages` | gauge | db, source | 원본 서버의 로그 중 아직 복사하지 않은 페이지 수. | `gethaapplyinfo` task (`cubrid applyinfo -L <copied log> -r <peer> -a <db>`): `Delay in Copying Active Log`의 `Delayed log page count` |
| `cubrid_ha_copy_delay_seconds` | gauge | db, source | 로그 복사의 추정 지연 (없으면 0). | `gethaapplyinfo` task (`cubrid applyinfo -L <copied log> -r <peer> -a <db>`): `Delay in Copying Active Log`의 `Estimated Delay` |
| `cubrid_ha_apply_delay_pages` | gauge | db, source | 복사된 로그 중 아직 반영하지 않은 페이지 수. | `gethaapplyinfo` task (`cubrid applyinfo -L <copied log> -r <peer> -a <db>`): `Delay in Applying Copied Log`의 `Delayed log page count` |
| `cubrid_ha_apply_delay_seconds` | gauge | db, source | 복사된 로그 반영의 추정 지연 (없으면 0). | `gethaapplyinfo` task (`cubrid applyinfo -L <copied log> -r <peer> -a <db>`): `Delay in Applying Copied Log`의 `Estimated Delay` |

### 브로커

| 메트릭 | 타입 | 라벨 | 설명 | CUBRID 값 |
|---|---|---|---|---|
| `cubrid_broker_service_up` | gauge | - | CUBRID 브로커 서비스가 실행 중인지. | `getbrokersinfo` task (브로커 공유 메모리): `brokerstatus`가 `ON`인지 |
| `cubrid_brokers` | gauge | - | 설정된 브로커 수. | `getbrokersinfo` task (브로커 공유 메모리): `broker` 항목 수 |
| `cubrid_broker_info` | gauge | broker, type, access_mode | 브로커 정보 (항상 1). 상태는 `cubrid_broker_up`. 브로커가 꺼져 있는 동안 access_mode는 마지막으로 알던 값. | `getbrokersinfo` task (브로커 공유 메모리): `name`, `type`, `access_mode` (`cubrid_broker.conf`의 `ACCESS_MODE`) |
| `cubrid_broker_up` | gauge | broker | 브로커가 실행 중인지 (1) 아닌지 (0). | `getbrokersinfo` task (브로커 공유 메모리): `state`가 `OFF`가 아닌지 |
| `cubrid_broker_port` | gauge | broker | 브로커의 수신 포트. | `getbrokersinfo` task (broker shared memory): `port` (`BROKER_PORT`) |
| `cubrid_broker_cas` | gauge | broker | 브로커의 CAS 프로세스 수. | `getbrokersinfo` task (브로커 공유 메모리): `as` (실행 중인 CAS 수, `appl_server_num`) |
| `cubrid_broker_job_queue` | gauge | broker | 브로커의 작업 큐에서 기다리는 요청 수. | `getbrokersinfo` task (브로커 공유 메모리): `jq` (job queue 길이) |
| `cubrid_broker_threads` | gauge | broker | 브로커 프로세스의 스레드 수 (`/proc/<pid>/stat`). | `/proc/<broker pid>/stat`의 `num_threads` (pid는 `getbrokersinfo`) |
| `cubrid_broker_cpu_percent` | gauge | broker | 이전 수집 이후 브로커 프로세스의 CPU 사용률. CPU 하나 기준 백분율 (두 번째 수집부터). | `/proc/<broker pid>/stat`의 `utime` + `stime`, 두 수집 사이 증가분 |
| `cubrid_broker_transactions_total` | counter | broker | 브로커의 CAS가 처리한 트랜잭션 수. | `getbrokersinfo` task (브로커 공유 메모리): `tran` = 브로커 CAS들의 `num_transactions_processed` 합 |
| `cubrid_broker_queries_total` | counter | broker | 브로커의 CAS가 처리한 쿼리 수. | `getbrokersinfo` task (브로커 공유 메모리): `query` = 브로커 CAS들의 `num_queries_processed` 합 |
| `cubrid_broker_long_transactions_total` | counter | broker | LONG_TRANSACTION_TIME보다 오래 걸린 트랜잭션 수. | `getbrokersinfo` task (브로커 공유 메모리): `long_tran` = 브로커 CAS들의 `num_long_transactions` 합 |
| `cubrid_broker_long_queries_total` | counter | broker | LONG_QUERY_TIME보다 오래 걸린 쿼리 수. | `getbrokersinfo` task (브로커 공유 메모리): `long_query` = 브로커 CAS들의 `num_long_queries` 합 |
| `cubrid_broker_error_queries_total` | counter | broker | 실패한 쿼리 수. | `getbrokersinfo` task (브로커 공유 메모리): `error_query` = 브로커 CAS들의 `num_error_queries` 합 |
| `cubrid_broker_long_query_threshold_seconds` | gauge | broker | 브로커의 LONG_QUERY_TIME. | `getbrokersinfo` task (broker shared memory): `long_query_time` (`LONG_QUERY_TIME`) |
| `cubrid_broker_long_transaction_threshold_seconds` | gauge | broker | 브로커의 LONG_TRANSACTION_TIME. | `getbrokersinfo` task (broker shared memory): `long_tran_time` (`LONG_TRANSACTION_TIME`) |
| `cubrid_broker_cas_by_status` | gauge | broker, status | 상태별 브로커의 CAS 수. | `getbrokerstatus` task: `as_status`별 CAS 수 |

### CAS

`cms_metrics_cas=NO`이면 나오지 않습니다.

| 메트릭 | 타입 | 라벨 | 설명 | CUBRID 값 |
|---|---|---|---|---|
| `cubrid_cas_status` | gauge | broker, cas | CAS의 상태: 1 IDLE, 2 BUSY, 3 CLIENT_WAIT, 4 CLOSE_WAIT, 5 RESTART, 0 그 밖. | `getbrokerstatus` task (브로커 공유 메모리의 CAS): `as_status` (`IDLE`, `BUSY`, `CLIENT WAIT`, `CLOSE WAIT`, `RESTART`) |
| `cubrid_cas_transactions_total` | counter | broker, cas | CAS가 처리한 트랜잭션 수. | `getbrokerstatus` task (브로커 공유 메모리의 CAS): `as_num_tran` (`num_transactions_processed`) |
| `cubrid_cas_queries_total` | counter | broker, cas | CAS가 처리한 쿼리 수. | `getbrokerstatus` task (브로커 공유 메모리의 CAS): `as_num_query` (`num_queries_processed`) |
| `cubrid_cas_error_queries_total` | counter | broker, cas | CAS에서 실패한 쿼리 수. | `getbrokerstatus` task (브로커 공유 메모리의 CAS): `as_error_query` (`num_error_queries`) |
| `cubrid_cas_long_queries_total` | counter | broker, cas | CAS의 장시간 쿼리 수. | `getbrokerstatus` task (브로커 공유 메모리의 CAS): `as_long_query` (`num_long_queries`) |
| `cubrid_cas_long_transactions_total` | counter | broker, cas | CAS의 장시간 트랜잭션 수. | `getbrokerstatus` task (브로커 공유 메모리의 CAS): `as_long_tran` (`num_long_transactions`) |
| `cubrid_cas_cpu_percent` | gauge | broker, cas | 이전 수집 이후 CAS 프로세스의 CPU 사용률. CPU 하나 기준 백분율 (두 번째 수집부터). | `/proc/<CAS pid>/stat`의 `utime` + `stime`, 두 수집 사이 증가분 (pid는 `as_pid`) |
| `cubrid_cas_memory_bytes` | gauge | broker, cas | CAS의 프로세스 크기. | `getbrokerstatus` task (브로커 공유 메모리의 CAS): `as_psize` (kB × 1024) |
