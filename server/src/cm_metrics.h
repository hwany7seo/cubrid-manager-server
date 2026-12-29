/*
 * Copyright 2008 Search Solution Corporation
 * Copyright 2016 CUBRID Corporation
 *
 *  Licensed under the Apache License, Version 2.0 (the "License");
 *  you may not use this file except in compliance with the License.
 *  You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 *  Unless required by applicable law or agreed to in writing, software
 *  distributed under the License is distributed on an "AS IS" BASIS,
 *  WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 *  See the License for the specific language governing permissions and
 *  limitations under the License.
 *
 */

/*
 * cm_metrics.h - Prometheus exporter of cub_manager (GET /metrics)
 *
 * A background thread collects host, database, volume and broker metrics
 * every cms_metrics_interval seconds and renders them in the Prometheus text
 * exposition format (version 0.0.4) into a snapshot. GET /metrics on the CMS
 * port (the same TLS listener as /cm_api) only copies that snapshot, so a
 * scrape never runs a CUBRID utility and never blocks the request threads.
 *
 * cm.conf:
 *   cms_metrics                  YES/NO, default NO (no thread, no route)
 *   cms_metrics_interval         seconds between collections, default 15
 *   cms_metrics_space_interval   seconds between spacedb runs, default 60
 *   cms_metrics_auth             BASIC (a cm.pass user) / NONE, default BASIC
 *   cms_metrics_lock_events      YES/NO, default YES: count DEADLOCK and LOCK_TIMEOUT
 *                                entries of $CUBRID/log/server/<db>_latest.event
 *   cms_metrics_lock_event_labels NONE/TABLE/PROGRAM/ALL, default PROGRAM: the
 *                                per-table / per-program deadlock series to expose
 *   cms_metrics_host             YES/NO, default YES: the host metrics
 *   cms_metrics_space            YES/NO, default YES: the volume metrics (spacedb)
 *   cms_metrics_statdump         YES/NO, default YES: the statdump metrics
 *   cms_metrics_statdump_watch   YES/NO, default YES: keep one cubrid statdump -i per
 *                                active database running (start_statdump), so that the
 *                                server counts its statistics
 *   cms_metrics_statdump_raw     YES/NO, default NO: also the statdump task items that have
 *                                no metric of their own, as cubrid_statdump{db,stat}
 *   cms_metrics_transactions     YES/NO, default YES: the transactions of each database
 *                                (gettransactioninfo task, cubrid tranlist)
 *   cms_metrics_long_transaction_time seconds (1 - 86400), default 3: query or
 *                                transaction time counted as long
 *   cms_metrics_ha               YES/NO, default YES: the HA metrics
 *   cms_metrics_broker           YES/NO, default YES: the broker metrics (and the CAS ones)
 *   cms_metrics_cas              YES/NO, default YES: the cubrid_cas_* series (several per
 *                                CAS); the broker totals are exported either way
 *   cms_metrics_plandump         YES/NO, default YES: plan cache hit ratios (plandump task)
 *   cms_metrics_plandump_interval seconds between plandump runs (60 - 86400), default 600
 */

#ifndef _CM_METRICS_H_
#define _CM_METRICS_H_

#define DEFAULT_METRICS_INTERVAL          15
#define MIN_METRICS_INTERVAL              5
#define MAX_METRICS_INTERVAL              3600
#define DEFAULT_METRICS_SPACE_INTERVAL    60
#define DEFAULT_METRICS_LONG_TRAN_TIME    3
#define MAX_METRICS_LONG_TRAN_TIME        86400
#define DEFAULT_METRICS_PLANDUMP_INTERVAL 600
#define MIN_METRICS_PLANDUMP_INTERVAL     60
#define MAX_METRICS_PLANDUMP_INTERVAL     86400

/* cms_metrics_lock_event_labels, a bit set */
#define METRICS_LOCK_LABEL_TABLE          1
#define METRICS_LOCK_LABEL_PROGRAM        2
#define DEFAULT_METRICS_LOCK_LABELS       METRICS_LOCK_LABEL_PROGRAM

struct evhttp_request;

/* start the collector thread; call once, after cm.conf is read */
int cm_metrics_start (void);

/* evhttp callback for /metrics */
void cub_metrics_request_handler (struct evhttp_request *req, void *arg);

#endif /* _CM_METRICS_H_ */
