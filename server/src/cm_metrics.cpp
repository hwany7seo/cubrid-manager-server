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
 * cm_metrics.cpp - Prometheus exporter of cub_manager (GET /metrics)
 *
 * See cm_metrics.h for the design and the cm.conf parameters, and
 * docs/metrics.md for the metric reference.
 *
 * Collectors (all run in the one collector thread, never in a request thread):
 *   cms        version, start time (static)
 *   version    task getenv (CUBRIDVER), with the space collection
 *   host       /proc/stat, /proc/meminfo, /proc/loadavg, /proc/uptime, statvfs
 *   database   tasks startinfo, getdbprocstat
 *   statdump   tasks start_statdump (keeps the statistics on), statdump
 *   space      task dbspaceinfo (cubrid spacedb) every cms_metrics_space_interval
 *   plandump   task plandump (cubrid plandump) every cms_metrics_plandump_interval
 *   broker     tasks getbrokersinfo, getbrokerstatus; /proc/<pid>/stat for CPU
 *   transaction task gettransactioninfo (cubrid tranlist)
 *   ha         tasks heartbeatlist, gethaapplyinfo
 *   lockevent  $CUBRID/log/server/<db>_latest.event (DEADLOCK / LOCK_TIMEOUT entries)
 *
 * Only what the tasks return today is used: /metrics adds no field to any task.
 */

#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
#include <time.h>
#include <math.h>
#include <stdarg.h>

#include <string>
#include <vector>
#include <map>
#include <set>
#include <sstream>

#include <event2/http.h>
#include <event2/buffer.h>
#include <event2/keyvalq_struct.h>
#include <event2/http_struct.h>
#include <openssl/evp.h>

#if !defined (WINDOWS)
#include <unistd.h>
#include <fcntl.h>
#include <sys/types.h>
#include <sys/time.h>
#include <sys/statvfs.h>
#include <sys/stat.h>
#include <dirent.h>
#endif

#include "json/json.h"
#include "cm_log.h"
#include "cm_porting.h"
#include "cm_config.h"
#include "cm_metrics.h"
/*
 * Everything about CUBRID comes through the CMS tasks of cm_metrics_source.h.
 * No cm_common (engine) header here: this file is built without that include
 * directory, so that /metrics cannot call the engine directly.
 */
#include "cm_metrics_source.h"

using namespace std;

#define METRICS_STR1(x) #x
#define METRICS_STR(x) METRICS_STR1(x)

#define METRICS_CONTENT_TYPE "text/plain; version=0.0.4; charset=utf-8"

/* a snapshot older than this many cms_metrics_interval (and at least the seconds) is stale */
#define METRICS_STALE_CYCLES        3
#define METRICS_STALE_MIN_SECONDS   60

/* ------------------------------------------------------------------------- */
/* Prometheus text format writer                                              */
/* ------------------------------------------------------------------------- */

typedef vector<pair<string, string> > label_list;

class prom_writer
{
  public:
    void add (const string &name, const char *type, const char *help, const label_list &labels, double value)
    {
      map<string, size_t>::iterator it = _index.find (name);
      family *f;

      if (it == _index.end ())
	{
	  _index[name] = _families.size ();
	  _families.push_back (family ());
	  f = &_families.back ();
	  f->name = name;
	  f->type = type;
	  f->help = help;
	}
      else
	{
	  f = &_families[it->second];
	}

      string line = name;
      if (!labels.empty ())
	{
	  line += '{';
	  for (size_t i = 0; i < labels.size (); i++)
	    {
	      if (i > 0)
		{
		  line += ',';
		}
	      line += labels[i].first;
	      line += "=\"";
	      line += escape_label (labels[i].second);
	      line += '"';
	    }
	  line += '}';
	}
      line += ' ';
      line += format_value (value);
      f->samples.push_back (line);
    }

    void add (const string &name, const char *type, const char *help, double value)
    {
      add (name, type, help, label_list (), value);
    }

    string render () const
    {
      string out;
      for (size_t i = 0; i < _families.size (); i++)
	{
	  const family &f = _families[i];
	  out += "# HELP " + f.name + " " + f.help + "\n";
	  out += "# TYPE " + f.name + " " + f.type + "\n";
	  for (size_t j = 0; j < f.samples.size (); j++)
	    {
	      out += f.samples[j];
	      out += '\n';
	    }
	}
      return out;
    }

    static string format_value (double v)
    {
      char buf[64];

      if (isnan (v))
	{
	  return "NaN";
	}
      if (isinf (v))
	{
	  return v > 0 ? "+Inf" : "-Inf";
	}
      if (v == floor (v) && fabs (v) < 9.0e15)
	{
	  snprintf (buf, sizeof (buf), "%lld", (long long) v);
	}
      else
	{
	  snprintf (buf, sizeof (buf), "%.10g", v);
	}
      return buf;
    }

    static string escape_label (const string &s)
    {
      string r;
      r.reserve (s.size ());
      for (size_t i = 0; i < s.size (); i++)
	{
	  switch (s[i])
	    {
	    case '\\':
	      r += "\\\\";
	      break;
	    case '"':
	      r += "\\\"";
	      break;
	    case '\n':
	      r += "\\n";
	      break;
	    default:
	      r += s[i];
	    }
	}
      return r;
    }

  private:
    struct family
    {
      string name;
      string type;
      string help;
      vector<string> samples;
    };
    vector<family> _families;
    map<string, size_t> _index;
};

static label_list
L (const char *k1, const string &v1)
{
  label_list l;
  l.push_back (make_pair (string (k1), v1));
  return l;
}

static label_list
L (const char *k1, const string &v1, const char *k2, const string &v2)
{
  label_list l = L (k1, v1);
  l.push_back (make_pair (string (k2), v2));
  return l;
}

static label_list
L (const char *k1, const string &v1, const char *k2, const string &v2, const char *k3, const string &v3)
{
  label_list l = L (k1, v1, k2, v2);
  l.push_back (make_pair (string (k3), v3));
  return l;
}

static string
itos (long long v)
{
  char buf[32];
  snprintf (buf, sizeof (buf), "%lld", v);
  return buf;
}

static double
now_seconds (void)
{
#if defined (WINDOWS)
  return (double) time (NULL);
#else
  struct timeval tv;
  gettimeofday (&tv, NULL);
  return tv.tv_sec + tv.tv_usec / 1e6;
#endif
}

/* ------------------------------------------------------------------------- */
/* shared state                                                               */
/* ------------------------------------------------------------------------- */

struct collector_stat
{
  double duration;
  int success;
  long long errors;
};

static MUTEX_T g_snapshot_mutex;
static string g_snapshot;                 /* rendered collector output */
static double g_snapshot_time = 0;        /* when g_snapshot was made */
static long long g_scrapes = 0;
static long long g_auth_failures = 0;
static double g_start_time = 0;
static bool g_started = false;

/* only touched by the collector thread */
static map<string, collector_stat> g_collector_stats;
static long long g_cycles = 0;
static string g_space_cache;             /* output of the last space collection */
static double g_space_time = 0;
static string g_plandump_cache;          /* output of the last plandump collection */
static string g_version_cache;           /* output of the last version collection */
static set<string> g_space_dbs;          /* databases in g_space_cache */
static set<string> g_plandump_dbs;       /* databases in g_plandump_cache */
static double g_plandump_time = 0;
static int g_space_every = 1;            /* space collection every this many cycles */
static int g_plandump_every = 1;         /* plandump collection every this many cycles */
static long long g_space_cycle = 0;      /* cycle of the last space collection */
static long long g_plandump_cycle = 0;   /* cycle of the last plandump collection */
static long long g_version_cycle = 0;    /* cycle of the last version collection */
static string g_running_collector;       /* collector the thread is in, under g_snapshot_mutex */
static double g_running_since = 0;

/* ------------------------------------------------------------------------- */
/* helpers                                                                    */
/* ------------------------------------------------------------------------- */

static double
json_num (const Json::Value &v)
{
  if (v.isNumeric ())
    {
      return v.asDouble ();
    }
  if (v.isString ())
    {
      return atof (v.asCString ());
    }
  return 0;
}

/*
 * metrics_warn () / metrics_ok () - a failure that repeats every cycle is
 * logged once, when it starts, and its end once, instead of a line a cycle.
 * key names what failed ("statdump:demodb"). Collector thread only.
 */
static map<string, bool> g_failing;

static void
metrics_warn (const string &key, const char *fmt, ...)
{
  bool &failing = g_failing[key];
  if (!failing)
    {
      char buf[1024];
      va_list ap;

      va_start (ap, fmt);
      vsnprintf (buf, sizeof (buf), fmt, ap);
      va_end (ap);
      LOG_WARN ("metrics: %s (logged again only after it works)", buf);
    }
  failing = true;
}

static void
metrics_ok (const string &key)
{
  map<string, bool>::iterator it = g_failing.find (key);
  if (it != g_failing.end () && it->second)
    {
      LOG_INFO ("metrics: %s works again", key.c_str ());
      it->second = false;
    }
}

/* a database or broker name that is safe to pass to a CUBRID utility */
static bool
is_safe_name (const string &s)
{
  if (s.empty () || s.size () > 128 || s[0] == '-')
    {
      return false;
    }
  for (size_t i = 0; i < s.size (); i++)
    {
      char c = s[i];
      if (! (isalnum ((unsigned char) c) || c == '_' || c == '-' || c == '.' || c == '@'))
	{
	  return false;
	}
    }
  return true;
}

#if !defined (WINDOWS)
static bool
read_file (const string &path, string &content)
{
  FILE *fp = fopen (path.c_str (), "r");
  char buf[4096];
  size_t n;

  content.clear ();
  if (fp == NULL)
    {
      return false;
    }
  while ((n = fread (buf, 1, sizeof (buf), fp)) > 0)
    {
      content.append (buf, n);
    }
  fclose (fp);
  return true;
}
#endif

/* ------------------------------------------------------------------------- */
/* collector: host                                                            */
/* ------------------------------------------------------------------------- */

#if !defined (WINDOWS)
static bool
collect_host (prom_writer &w)
{
  string content;
  bool ok = true;
  double tck = (double) sysconf (_SC_CLK_TCK);

  if (tck <= 0)
    {
      tck = 100;
    }

  /* CPU time per mode, and the number of CPUs */
  if (read_file ("/proc/stat", content))
    {
      istringstream is (content);
      string line;
      int ncpu = 0;

      while (getline (is, line))
	{
	  if (line.compare (0, 4, "cpu ") == 0)
	    {
	      static const char *modes[] = { "user", "nice", "system", "idle", "iowait", "irq", "softirq", "steal" };
	      istringstream ls (line.substr (4));
	      for (int i = 0; i < 8; i++)
		{
		  unsigned long long v = 0;
		  if (! (ls >> v))
		    {
		      break;
		    }
		  w.add ("cubrid_host_cpu_seconds_total", "counter", "CPU time of the host spent in each mode.",
			 L ("mode", modes[i]), v / tck);
		}
	    }
	  else if (line.compare (0, 3, "cpu") == 0 && line.size () > 3 && isdigit ((unsigned char) line[3]))
	    {
	      ncpu++;
	    }
	  else if (line.compare (0, 6, "btime ") == 0)
	    {
	      w.add ("cubrid_host_boot_time_seconds", "gauge", "Boot time of the host, in unix time.",
		     atof (line.c_str () + 6));
	    }
	  else if (line.compare (0, 14, "procs_running ") == 0)
	    {
	      w.add ("cubrid_host_procs_running", "gauge", "Number of runnable processes on the host.",
		     atof (line.c_str () + 14));
	    }
	}
      w.add ("cubrid_host_cpus", "gauge", "Number of logical CPUs of the host.", ncpu);
    }
  else
    {
      ok = false;
    }

  if (read_file ("/proc/loadavg", content))
    {
      double l1 = 0, l5 = 0, l15 = 0;
      if (sscanf (content.c_str (), "%lf %lf %lf", &l1, &l5, &l15) == 3)
	{
	  w.add ("cubrid_host_load1", "gauge", "1-minute load average of the host.", l1);
	  w.add ("cubrid_host_load5", "gauge", "5-minute load average of the host.", l5);
	  w.add ("cubrid_host_load15", "gauge", "15-minute load average of the host.", l15);
	}
    }

  /* memory */
  if (read_file ("/proc/meminfo", content))
    {
      static const struct
      {
	const char *key;
	const char *metric;
	const char *help;
      } mem_items[] =
      {
	{ "MemTotal:", "cubrid_host_memory_total_bytes", "Total physical memory of the host." },
	{ "MemFree:", "cubrid_host_memory_free_bytes", "Free physical memory of the host." },
	{ "MemAvailable:", "cubrid_host_memory_available_bytes", "Physical memory available for new work (MemAvailable)." },
	{ "Buffers:", "cubrid_host_memory_buffers_bytes", "Memory used for block device buffers." },
	{ "Cached:", "cubrid_host_memory_cached_bytes", "Memory used for the page cache." },
	{ "SwapTotal:", "cubrid_host_swap_total_bytes", "Total swap space of the host." },
	{ "SwapFree:", "cubrid_host_swap_free_bytes", "Free swap space of the host." },
      };
      istringstream is (content);
      string line;

      while (getline (is, line))
	{
	  for (size_t i = 0; i < sizeof (mem_items) / sizeof (mem_items[0]); i++)
	    {
	      size_t klen = strlen (mem_items[i].key);
	      if (line.compare (0, klen, mem_items[i].key) == 0)
		{
		  w.add (mem_items[i].metric, "gauge", mem_items[i].help, atof (line.c_str () + klen) * 1024.0);
		}
	    }
	}
    }
  else
    {
      ok = false;
    }

  if (read_file ("/proc/uptime", content))
    {
      w.add ("cubrid_host_uptime_seconds", "gauge", "Uptime of the host.", atof (content.c_str ()));
    }

  /* file systems: the disk-backed ones, plus the one holding $CUBRID_DATABASES */
  if (read_file ("/proc/mounts", content))
    {
      static const char *fstypes[] = { "ext2", "ext3", "ext4", "xfs", "btrfs", "zfs", "jfs", "reiserfs", "nfs", "nfs4",
				       "cifs", "ocfs2", "gfs2", "vfat", NULL
				     };
      istringstream is (content);
      string line;
      set<string> seen;

      while (getline (is, line))
	{
	  char dev[512], mnt[1024], type[64];
	  bool wanted = false;

	  if (sscanf (line.c_str (), "%511s %1023s %63s", dev, mnt, type) != 3)
	    {
	      continue;
	    }
	  for (int i = 0; fstypes[i] != NULL; i++)
	    {
	      if (strcmp (type, fstypes[i]) == 0)
		{
		  wanted = true;
		}
	    }
	  if (strcmp (mnt, "/") == 0)
	    {
	      wanted = true;	/* the root file system, whatever its type (e.g. overlay in a container) */
	    }
	  if (!wanted || seen.count (mnt) > 0)
	    {
	      continue;
	    }
	  seen.insert (mnt);

	  struct statvfs vfs;
	  if (statvfs (mnt, &vfs) != 0)
	    {
	      continue;
	    }
	  label_list lb = L ("mountpoint", mnt, "device", dev, "fstype", type);
	  double bs = (double) vfs.f_frsize;
	  w.add ("cubrid_host_filesystem_size_bytes", "gauge", "Size of the file system.", lb, vfs.f_blocks * bs);
	  w.add ("cubrid_host_filesystem_free_bytes", "gauge", "Free space of the file system (including reserved blocks).",
		 lb, vfs.f_bfree * bs);
	  w.add ("cubrid_host_filesystem_avail_bytes", "gauge", "Space of the file system available to non-root users.",
		 lb, vfs.f_bavail * bs);
	  w.add ("cubrid_host_filesystem_files", "gauge", "Number of inodes of the file system.", lb, (double) vfs.f_files);
	  w.add ("cubrid_host_filesystem_files_free", "gauge", "Number of free inodes of the file system.", lb,
		 (double) vfs.f_ffree);
	}
    }

  return ok;
}
#endif

/* ------------------------------------------------------------------------- */
/* collector: database                                                        */
/* ------------------------------------------------------------------------- */

struct active_db
{
  string name;
};

/* active databases of the last collection that could tell them (see collect_databases) */
static set<string> g_last_active;

static bool
collect_databases (prom_writer &w, vector<active_db> &actives)
{
  Json::Value req, res;
  string errmsg;
  set<string> active_set;
  bool ok = true;

  actives.clear ();
  if (!metrics_call_task ("startinfo", req, res, errmsg))
    {
      metrics_warn ("startinfo", "startinfo failed: %s", errmsg.c_str ());
      return false;
    }
  metrics_ok ("startinfo");

  if (res.isMember ("activelist") && res["activelist"].size () > 0
      && res["activelist"][0u].isMember ("active"))
    {
      Json::Value &a = res["activelist"][0u]["active"];
      for (unsigned int i = 0; i < a.size (); i++)
	{
	  active_set.insert (a[i]["dbname"].asString ());
	}
    }

  vector<string> registered;
  if (res.isMember ("dblist") && res["dblist"].size () > 0 && res["dblist"][0u].isMember ("dbs"))
    {
      Json::Value &d = res["dblist"][0u]["dbs"];
      for (unsigned int i = 0; i < d.size (); i++)
	{
	  registered.push_back (d[i]["dbname"].asString ());
	}
    }

  /*
   * server processes: the getdbprocstat task (also cubrid server status), its
   * running servers. With no server running the task succeeds with no dbstat.
   */
  Json::Value preq, pres;
  string perr;
  bool procstat_ok = metrics_call_task ("getdbprocstat", preq, pres, perr);
  bool procstat_running = false;
  if (procstat_ok && pres.isMember ("dbstat"))
    {
      const Json::Value &all = pres["dbstat"];
      for (unsigned int i = 0; i < all.size (); i++)
	{
	  procstat_running = procstat_running || !all[i]["dbname"].asString ().empty ();
	}
    }

  /*
   * startinfo answers an empty active list when cubrid server status fails,
   * as if every database were down. When the list is empty although databases
   * are registered and getdbprocstat failed too, or saw servers, the list is
   * not trusted: the last one is used and the collection counts as failed.
   */
  if (active_set.empty () && !registered.empty () && (!procstat_ok || procstat_running))
    {
      metrics_warn ("active database list",
		    "no active database in startinfo, but getdbprocstat %s; keeping the last list",
		    procstat_ok ? "saw servers" : "failed");
      active_set = g_last_active;
      ok = false;
    }
  else
    {
      metrics_ok ("active database list");
      g_last_active = active_set;
    }

  for (size_t i = 0; i < registered.size (); i++)
    {
      const string &name = registered[i];
      bool up = active_set.count (name) > 0;

      w.add ("cubrid_db_up", "gauge", "Whether the database server is running (1) or not (0).", L ("db", name),
	     up ? 1 : 0);
      if (up && is_safe_name (name))
	{
	  active_db adb;

	  adb.name = name;
	  actives.push_back (adb);
#if defined (WINDOWS)
	  w.add ("cubrid_db_ha_mode", "gauge", "Whether the database runs in HA mode (1) or not (0).", L ("db", name),
		 0);	/* no HA on Windows; on Linux from the ha collector */
#endif
	}
    }
  w.add ("cubrid_databases", "gauge", "Number of databases by state.", L ("state", "registered"),
	 (double) registered.size ());
  w.add ("cubrid_databases", "gauge", "Number of databases by state.", L ("state", "active"), (double) actives.size ());

#if !defined (WINDOWS)
  /* CPU and memory of the server processes as getdbprocstat reports them (CPU in clock ticks on Linux) */
  if (procstat_ok && pres.isMember ("dbstat"))
    {
      const Json::Value &all = pres["dbstat"];
      double tck = (double) sysconf (_SC_CLK_TCK);

      if (tck <= 0)
	{
	  tck = 100;
	}
      for (unsigned int i = 0; i < all.size (); i++)
	{
	  string db = all[i]["dbname"].asString ();

	  if (db.empty ())
	    {
	      continue;
	    }
	  w.add ("cubrid_db_server_cpu_seconds_total", "counter", "CPU time used by the database server process.",
		 L ("db", db, "mode", "user"), json_num (all[i]["cpu_user"]) / tck);
	  w.add ("cubrid_db_server_cpu_seconds_total", "counter", "CPU time used by the database server process.",
		 L ("db", db, "mode", "system"), json_num (all[i]["cpu_kernel"]) / tck);
	  w.add ("cubrid_db_server_resident_memory_bytes", "gauge",
		 "Resident memory size of the database server process.", L ("db", db), json_num (all[i]["mem_physical"]));
	  w.add ("cubrid_db_server_virtual_memory_bytes", "gauge",
		 "Virtual memory size of the database server process.", L ("db", db), json_num (all[i]["mem_virtual"]));
	}
    }
#endif
  return ok;
}

/* ------------------------------------------------------------------------- */
/* collector: statdump                                                        */
/* ------------------------------------------------------------------------- */

/*
 * Well-known statdump items exposed under their own metric names, by the
 * names the statdump task returns them under. With cms_metrics_statdump_raw
 * the other items are exposed as cubrid_statdump{db,stat}.
 */
static const struct
{
  const char *stat;
  const char *metric;
  const char *type;
  const char *help;
  const char *label;
  const char *label_value;
  double scale;
} statdump_map[] =
{
  { "num_tran_commits", "cubrid_statdump_transactions_total", "counter", "Transactions ended, by result.", "result", "commit", 1 },
  { "num_tran_rollbacks", "cubrid_statdump_transactions_total", "counter", "Transactions ended, by result.", "result", "rollback", 1 },
  { "num_tran_savepoints", "cubrid_statdump_savepoints_total", "counter", "Savepoints taken.", NULL, NULL, 1 },
  { "num_tran_interrupts", "cubrid_statdump_transaction_interrupts_total", "counter", "Interrupted transactions.", NULL, NULL, 1 },

  { "num_query_selects", "cubrid_statdump_queries_total", "counter", "Queries executed, by type.", "type", "select", 1 },
  { "num_query_inserts", "cubrid_statdump_queries_total", "counter", "Queries executed, by type.", "type", "insert", 1 },
  { "num_query_updates", "cubrid_statdump_queries_total", "counter", "Queries executed, by type.", "type", "update", 1 },
  { "num_query_deletes", "cubrid_statdump_queries_total", "counter", "Queries executed, by type.", "type", "delete", 1 },
  { "num_query_sscans", "cubrid_statdump_query_scans_total", "counter", "Scans started, by kind.", "scan", "sequential", 1 },
  { "num_query_iscans", "cubrid_statdump_query_scans_total", "counter", "Scans started, by kind.", "scan", "index", 1 },
  { "num_query_lscans", "cubrid_statdump_query_scans_total", "counter", "Scans started, by kind.", "scan", "list", 1 },
  { "num_query_nljoins", "cubrid_statdump_query_joins_total", "counter", "Joins executed, by kind.", "join", "nested_loop", 1 },
  { "num_query_mjoins", "cubrid_statdump_query_joins_total", "counter", "Joins executed, by kind.", "join", "merge", 1 },
  { "num_query_holdable_cursors", "cubrid_statdump_holdable_cursors", "gauge", "Holdable cursors.", NULL, NULL, 1 },

  { "num_data_page_fetches", "cubrid_statdump_page_fetches_total", "counter", "Data page fetches (logical reads).", NULL, NULL, 1 },
  { "num_data_page_dirties", "cubrid_statdump_page_dirties_total", "counter", "Data pages dirtied.", NULL, NULL, 1 },
  { "num_data_page_ioreads", "cubrid_statdump_page_io_total", "counter", "Data page physical I/O, by operation.", "op", "read", 1 },
  { "num_data_page_iowrites", "cubrid_statdump_page_io_total", "counter", "Data page physical I/O, by operation.", "op", "write", 1 },

  { "num_file_ioreads", "cubrid_statdump_file_io_total", "counter", "File I/O, by operation.", "op", "read", 1 },
  { "num_file_iowrites", "cubrid_statdump_file_io_total", "counter", "File I/O, by operation.", "op", "write", 1 },
  { "num_file_iosynches", "cubrid_statdump_file_io_total", "counter", "File I/O, by operation.", "op", "sync", 1 },
  { "num_file_page_allocs", "cubrid_statdump_file_pages_total", "counter", "File pages allocated or deallocated.", "op", "alloc", 1 },
  { "num_file_page_deallocs", "cubrid_statdump_file_pages_total", "counter", "File pages allocated or deallocated.", "op", "dealloc", 1 },

  { "num_log_page_ioreads", "cubrid_statdump_log_page_io_total", "counter", "Log page physical I/O, by operation.", "op", "read", 1 },
  { "num_log_page_iowrites", "cubrid_statdump_log_page_io_total", "counter", "Log page physical I/O, by operation.", "op", "write", 1 },
  { "num_log_append_records", "cubrid_statdump_log_append_records_total", "counter", "Log records appended.", NULL, NULL, 1 },
  { "num_log_archives", "cubrid_statdump_log_archives_total", "counter", "Log archives created.", NULL, NULL, 1 },
  { "num_log_wals", "cubrid_statdump_log_wals_total", "counter", "Log flushes forced by write-ahead logging.", NULL, NULL, 1 },

  { "num_page_locks_acquired", "cubrid_statdump_locks_acquired_total", "counter", "Locks acquired, by target.", "target", "page", 1 },
  { "num_object_locks_acquired", "cubrid_statdump_locks_acquired_total", "counter", "Locks acquired, by target.", "target", "object", 1 },
  { "num_page_locks_converted", "cubrid_statdump_locks_converted_total", "counter", "Locks converted, by target.", "target", "page", 1 },
  { "num_object_locks_converted", "cubrid_statdump_locks_converted_total", "counter", "Locks converted, by target.", "target", "object", 1 },
  { "num_page_locks_re_requested", "cubrid_statdump_locks_rerequested_total", "counter", "Locks re-requested, by target.", "target", "page", 1 },
  { "num_object_locks_re_requested", "cubrid_statdump_locks_rerequested_total", "counter", "Locks re-requested, by target.", "target", "object", 1 },
  { "num_page_locks_waits", "cubrid_statdump_lock_waits_total", "counter", "Lock requests that had to wait, by target.", "target", "page", 1 },
  { "num_object_locks_waits", "cubrid_statdump_lock_waits_total", "counter", "Lock requests that had to wait, by target.", "target", "object", 1 },

  { "num_btree_inserts", "cubrid_statdump_btree_ops_total", "counter", "B-tree operations, by kind.", "op", "insert", 1 },
  { "num_btree_deletes", "cubrid_statdump_btree_ops_total", "counter", "B-tree operations, by kind.", "op", "delete", 1 },
  { "num_btree_updates", "cubrid_statdump_btree_ops_total", "counter", "B-tree operations, by kind.", "op", "update", 1 },
  { "num_btree_splits", "cubrid_statdump_btree_ops_total", "counter", "B-tree operations, by kind.", "op", "split", 1 },
  { "num_btree_merges", "cubrid_statdump_btree_ops_total", "counter", "B-tree operations, by kind.", "op", "merge", 1 },
  { "num_btree_covered", "cubrid_statdump_btree_ops_total", "counter", "B-tree operations, by kind.", "op", "covered", 1 },
  { "num_btree_noncovered", "cubrid_statdump_btree_ops_total", "counter", "B-tree operations, by kind.", "op", "noncovered", 1 },

  { "num_sort_io_pages", "cubrid_statdump_sort_pages_total", "counter", "Sort pages, by kind.", "kind", "io", 1 },
  { "num_sort_data_pages", "cubrid_statdump_sort_pages_total", "counter", "Sort pages, by kind.", "kind", "data", 1 },
  { "num_network_requests", "cubrid_statdump_network_requests_total", "counter", "Client requests received by the server.", NULL, NULL, 1 },

  { "num_plan_cache_lookup", "cubrid_statdump_plan_cache_total", "counter", "Query plan cache events.", "event", "lookup", 1 },
  { "num_plan_cache_hit", "cubrid_statdump_plan_cache_total", "counter", "Query plan cache events.", "event", "hit", 1 },
  { "num_plan_cache_miss", "cubrid_statdump_plan_cache_total", "counter", "Query plan cache events.", "event", "miss", 1 },
  { "num_plan_cache_add", "cubrid_statdump_plan_cache_total", "counter", "Query plan cache events.", "event", "add", 1 },
  { "num_plan_cache_full", "cubrid_statdump_plan_cache_total", "counter", "Query plan cache events.", "event", "full", 1 },
  { "num_plan_cache_delete", "cubrid_statdump_plan_cache_total", "counter", "Query plan cache events.", "event", "delete", 1 },

  { "time_ha_replication_delay", "cubrid_statdump_ha_replication_delay_seconds", "gauge", "HA replication delay.", NULL, NULL, 1 },
  { "num_prior_lsa_list_size", "cubrid_statdump_prior_lsa_list_size", "gauge", "Size of the prior LSA list.", NULL, NULL, 1 },
};


#if !defined (WINDOWS)
/*
 * The server counts its global statistics only while a client watches them
 * (perfmon n_watchers > 0), so a one-shot `cubrid statdump` reads zeros unless
 * a `cubrid statdump -i` runs. For every active database the start_statdump
 * task makes sure one runs (the one CUBRID Manager starts and stops, shared
 * with it), called again only when that statdump is gone, and the statdump
 * task reads every item.
 */
#define STATDUMP_KEEP_INTERVAL  "60"	/* output of the kept statdump is discarded */

struct statdump_state
{
  int pid;		/* of the statdump that keeps the statistics on, -1 when unknown */
  double started;	/* when this collector started it, 0 when unknown */
  bool up;
  long long restarts;
  double plan_lookups;	/* num_plan_cache_lookup / _hit of the previous collection, -1 when none */
  double plan_hits;
  double page_fetches;	/* num_data_page_fetches / _ioreads of the previous collection, -1 when none */
  double page_ioreads;

  statdump_state () : pid (-1), started (0), up (false), restarts (0), plan_lookups (-1), plan_hits (-1),
    page_fetches (-1), page_ioreads (-1) {}
};
static map<string, statdump_state> g_statdump;

/*
 * proc_start_time () - when the process started, in unix time: its start time
 * since boot (/proc/<pid>/stat) plus the boot time (/proc/stat); 0 if unknown
 */
static double
proc_start_time (int pid)
{
#if !defined (WINDOWS)
  string pstat, hstat, tok;
  double tck = (double) sysconf (_SC_CLK_TCK);
  double ticks = -1;
  int n = 0;

  if (pid <= 0 || tck <= 0 || !read_file ("/proc/" + itos (pid) + "/stat", pstat)
      || !read_file ("/proc/stat", hstat))
    {
      return 0;
    }
  size_t rp = pstat.rfind (')');
  size_t bt = hstat.find ("\nbtime ");
  if (rp == string::npos || bt == string::npos)
    {
      return 0;
    }
  istringstream ls (pstat.substr (rp + 2));
  while (ls >> tok)
    {
      if (n++ == 19)	/* starttime, field 22 */
	{
	  ticks = atof (tok.c_str ());
	  break;
	}
    }
  return ticks < 0 ? 0 : atof (hstat.c_str () + bt + 7) + ticks / tck;
#else
  return 0;
#endif
}

/* whether pid is a running cubrid statdump (its /proc/<pid>/cmdline) */
static bool
is_statdump_process (int pid)
{
  string cmd;

  if (pid <= 0 || !read_file ("/proc/" + itos (pid) + "/cmdline", cmd))
    {
      return false;
    }
  return cmd.find ("statdump") != string::npos;
}

/* an item of the statdump task response: num_..., time_... or data_page_buffer_hit_ratio */
static bool
is_statdump_item (const string &name)
{
  return name.compare (0, 4, "num_") == 0 || name.compare (0, 5, "time_") == 0
	 || name == "data_page_buffer_hit_ratio";
}

/* an item exported under its own name (statdump_map), so not again in cubrid_statdump{db,stat} */
static bool
is_named_statdump_item (const string &name)
{
  for (size_t k = 0; k < sizeof (statdump_map) / sizeof (statdump_map[0]); k++)
    {
      if (name == statdump_map[k].stat)
	{
	  return true;
	}
    }
  return false;
}

static bool
collect_statdump (prom_writer &w, const vector<active_db> &actives)
{
  bool ok = true;
  set<string> wanted;

  for (size_t i = 0; i < actives.size (); i++)
    {
      wanted.insert (actives[i].name);
    }
  for (map<string, statdump_state>::iterator it = g_statdump.begin (); it != g_statdump.end ();)
    {
      if (wanted.count (it->first) == 0)
	{
	  g_statdump.erase (it++);
	}
      else
	{
	  ++it;
	}
    }

  for (size_t i = 0; i < actives.size (); i++)
    {
      const active_db &db = actives[i];
      statdump_state &sd = g_statdump[db.name];
      label_list lb = L ("db", db.name);
      Json::Value kreq, kres, req, res;
      string errmsg;

      /*
       * keep the statistics on: while the statdump of the last cycle still runs
       * (/proc), nothing to do. Otherwise the task starts one ("launch":"new"),
       * or reports the one that runs ("launch":"existing", note "already
       * running"), with its pid either way. A new one, or another pid, after one
       * ran means the watch was interrupted: a restart. The start time of one
       * that runs already is the start of its process.
       */
      if (sco.iMetricsStatdumpWatch == TRUE)
	{
	  int pid = -1;
	  bool existing = false;
	  if (sd.up && is_statdump_process (sd.pid))
	    {
	      /* still runs: no task call (start_statdump runs cubrid server status every time) */
	      pid = sd.pid;
	      existing = true;
	    }
	  else
	    {
	      kreq["dbname"] = db.name;
	      kreq["interval"] = STATDUMP_KEEP_INTERVAL;
	      metrics_call_task ("start_statdump", kreq, kres, errmsg);        /* returns 0 on success: see pid */
	      pid = (int) json_num (kres["pid"]);
	      existing = (kres["launch"].asString () == "existing" || kres["note"].asString () == "already running");
	    }
	  if (pid > 0 && !existing)
	    {
	      if (sd.up)
		{
		  sd.restarts++;        /* the one before ended, and the task started another */
		}
	      sd.pid = pid;
	      sd.started = (double) time (NULL);
	      sd.up = true;
	    }
	  else if (existing)
	    {
	      if (pid > 0 && pid != sd.pid)
		{
		  if (sd.up && sd.pid > 0)
		    {
		      sd.restarts++;        /* replaced by someone else (e.g. a CUBRID Manager client) */
		    }
		  sd.pid = pid;
		  sd.started = proc_start_time (pid);        /* started elsewhere or by an earlier cub_manager */
		}
	      sd.up = true;
	    }
	  else
	    {
	      metrics_warn ("start_statdump:" + db.name, "cannot keep the statistics of %s on: %s", db.name.c_str (),
			    kres["note"].asString ().c_str ());
	      sd.up = false;
	    }
	  if (sd.up)
	    {
	      metrics_ok ("start_statdump:" + db.name);
	    }
	  w.add ("cubrid_statdump_watcher_up", "gauge", "Whether the cubrid statdump that keeps the statistics on runs.",
		 lb, sd.up ? 1 : 0);
	  w.add ("cubrid_statdump_watcher_restarts_total", "counter",
		 "Times the cubrid statdump that keeps the statistics on was started again.", lb, (double) sd.restarts);
	}

      req["dbname"] = db.name;
      if (!metrics_call_task ("statdump", req, res, errmsg))
	{
	  metrics_warn ("statdump:" + db.name, "statdump of %s failed: %s", db.name.c_str (), errmsg.c_str ());
	  w.add ("cubrid_statdump_success", "gauge", "Whether the statdump of the database succeeded.", lb, 0);
	  ok = false;
	  continue;
	}
      metrics_ok ("statdump:" + db.name);
      w.add ("cubrid_statdump_success", "gauge", "Whether the statdump of the database succeeded.", lb, 1);
      if (sco.iMetricsStatdumpWatch == TRUE && sd.up && sd.started > 0)
	{
	  w.add ("cubrid_statdump_watch_start_time_seconds", "gauge",
		 "When the statistics watch of the database started (counters only count while watched).", lb, sd.started);
	}

      set<string> done_metric_label;
      for (size_t k = 0; k < sizeof (statdump_map) / sizeof (statdump_map[0]); k++)
	{
	  if (!res.isMember (statdump_map[k].stat))
	    {
	      continue;
	    }
	  label_list ml = lb;
	  string key = statdump_map[k].metric;
	  if (statdump_map[k].label != NULL)
	    {
	      ml.push_back (make_pair (string (statdump_map[k].label), string (statdump_map[k].label_value)));
	      key += string ("|") + statdump_map[k].label_value;
	    }
	  if (done_metric_label.count (key) > 0)
	    {
	      continue;
	    }
	  done_metric_label.insert (key);
	  w.add (statdump_map[k].metric, statdump_map[k].type, statdump_map[k].help, ml,
		 json_num (res[statdump_map[k].stat]) * statdump_map[k].scale);
	}

      /*
       * XASL plan cache hit ratio since the previous collection. num_plan_cache_lookup and _hit
       * count where the XASL cache counts the Lookups and Hits that plandump prints
       * (xcache_find_sha1 ()), so this is the hit ratio of plandump over the interval. Not
       * exported for an interval without lookups, nor after the counters went down (server restart).
       */
      /*
       * Data page buffer hit ratio since the previous collection, as the engine
       * computes Data_page_buffer_hit_ratio ((fetches - ioreads) / fetches), but
       * over the interval and not cut to an integer percent: the task reads the
       * printed "99.87" as 99.
       */
      if (res.isMember ("num_data_page_fetches") && res.isMember ("num_data_page_ioreads"))
	{
	  double fetches = json_num (res["num_data_page_fetches"]);
	  double ioreads = json_num (res["num_data_page_ioreads"]);
	  double df = fetches - sd.page_fetches;
	  double dr = ioreads - sd.page_ioreads;

	  if (sd.page_fetches >= 0 && df > 0 && dr >= 0 && dr <= df)
	    {
	      w.add ("cubrid_statdump_page_buffer_hit_ratio", "gauge",
		     "Data page buffer hit ratio since the previous collection (0..1): (fetches - ioreads) / fetches.",
		     lb, (df - dr) / df);
	    }
	  sd.page_fetches = fetches;
	  sd.page_ioreads = ioreads;
	}

      if (res.isMember ("num_plan_cache_lookup") && res.isMember ("num_plan_cache_hit"))
	{
	  double lookups = json_num (res["num_plan_cache_lookup"]);
	  double hits = json_num (res["num_plan_cache_hit"]);
	  double dl = lookups - sd.plan_lookups;
	  double dh = hits - sd.plan_hits;

	  if (sd.plan_lookups >= 0 && dl > 0 && dh >= 0 && dh <= dl)
	    {
	      w.add ("cubrid_statdump_plan_cache_hit_ratio", "gauge",
		     "XASL plan cache hits per lookup since the previous collection (0..1).", lb, dh / dl);
	    }
	  sd.plan_lookups = lookups;
	  sd.plan_hits = hits;
	}

      if (sco.iMetricsStatdumpRaw != TRUE)
	{
	  continue;
	}
      Json::Value::Members names = res.getMemberNames ();
      for (size_t k = 0; k < names.size (); k++)
	{
	  if (is_statdump_item (names[k]) && !is_named_statdump_item (names[k]))
	    {
	      w.add ("cubrid_statdump", "untyped",
		     "Items of the statdump task without a metric of their own (counters are cumulative while watched).",
		     L ("db", db.name, "stat", names[k]), json_num (res[names[k]]));
	    }
	}
    }
  return ok;
}
#endif

/* ------------------------------------------------------------------------- */
/* collector: transactions                                                    */
/* ------------------------------------------------------------------------- */

#define TRANSACTION_PROGRAM_MAX 50	/* distinct programs per database, then "other" */

/* the program of a tranlist entry: the broker for a CAS ("broker1_cub_cas_2" -> "broker1") */
static string
transaction_program (const string &prog)
{
  size_t cas = prog.rfind ("_cub_cas_");
  if (cas != string::npos && cas > 0)
    {
      return prog.substr (0, cas);
    }
  return prog;
}

/*
 * collect_transactions () - the transactions of every active database, from
 * the gettransactioninfo task (cubrid tranlist): how many there are, by
 * program, how many wait for a lock, and how many and how long run long.
 * The SQL text, user, host and pid of a transaction are not exported: one
 * series per value is no metric (use gettransactioninfo for the list).
 */
static bool
collect_transactions (prom_writer &w, const vector<active_db> &actives)
{
  bool ok = true;
  double threshold = (double) sco.iMetricsLongTransactionTime;

  w.add ("cubrid_tranlist_long_transaction_threshold_seconds", "gauge",
	 "cms_metrics_long_transaction_time: query or transaction time counted as long.", threshold);
  for (size_t i = 0; i < actives.size (); i++)
    {
      const active_db &db = actives[i];
      label_list lb = L ("db", db.name);
      Json::Value req, res;
      string errmsg;

      req["dbname"] = db.name;
      req["dbuser"] = "dba";	/* only read before CUBRID 11, where tranlist asks for a DBA user */
      if (!metrics_call_task ("gettransactioninfo", req, res, errmsg))
	{
	  metrics_warn ("gettransactioninfo:" + db.name, "gettransactioninfo of %s failed: %s", db.name.c_str (),
			errmsg.c_str ());
	  w.add ("cubrid_tranlist_success", "gauge", "Whether the tranlist of the database succeeded.", lb, 0);
	  ok = false;
	  continue;
	}
      metrics_ok ("gettransactioninfo:" + db.name);
      w.add ("cubrid_tranlist_success", "gauge", "Whether the tranlist of the database succeeded.", lb, 1);

      static const Json::Value none (Json::arrayValue);
      const Json::Value &info = res["transactioninfo"];
      const Json::Value &trans = (info.isArray () && info.size () > 0 && info[0u].isMember ("transaction"))
				 ? info[0u]["transaction"] : none;
      map<string, double> by_program;
      double lock_waiting = 0, long_query = 0, long_tran = 0, max_query = 0, max_tran = 0;

      for (unsigned int k = 0; k < trans.size (); k++)
	{
	  const Json::Value &t = trans[k];
	  string program = transaction_program (t["program"].asString ());
	  string holder = t["wait_for_lock_holder"].asString ();
	  double qt = json_num (t["query_time"]);
	  double tt = json_num (t["tran_time"]);

	  if (by_program.count (program) == 0 && by_program.size () >= TRANSACTION_PROGRAM_MAX)
	    {
	      program = "other";
	    }
	  by_program[program]++;
	  if (!holder.empty () && holder != "-1")
	    {
	      lock_waiting++;
	    }
	  if (qt > threshold)
	    {
	      long_query++;
	    }
	  if (tt > threshold)
	    {
	      long_tran++;
	    }
	  max_query = (qt > max_query) ? qt : max_query;
	  max_tran = (tt > max_tran) ? tt : max_tran;
	}

      w.add ("cubrid_tranlist_transactions_active", "gauge",
	     "Transactions of the database (cubrid tranlist), including those of the utilities and HA processes.",
	     lb, (double) trans.size ());
      for (map<string, double>::iterator it = by_program.begin (); it != by_program.end (); ++it)
	{
	  w.add ("cubrid_tranlist_transactions_by_program", "gauge",
		 "Transactions by client program, broker name for CAS (50 programs at most, then \"other\").",
		 L ("db", db.name, "program", it->first), it->second);
	}
      w.add ("cubrid_tranlist_transactions_lock_waiting", "gauge", "Transactions waiting for a lock holder.", lb,
	     lock_waiting);
      w.add ("cubrid_tranlist_transactions_long", "gauge",
	     "Transactions whose current query (query) or transaction (transaction) runs longer than the threshold.",
	     L ("db", db.name, "kind", "query"), long_query);
      w.add ("cubrid_tranlist_transactions_long", "gauge",
	     "Transactions whose current query (query) or transaction (transaction) runs longer than the threshold.",
	     L ("db", db.name, "kind", "transaction"), long_tran);
      w.add ("cubrid_tranlist_transaction_longest_seconds", "gauge",
	     "Longest query time (query) and transaction time (transaction) among the transactions.",
	     L ("db", db.name, "kind", "query"), max_query);
      w.add ("cubrid_tranlist_transaction_longest_seconds", "gauge",
	     "Longest query time (query) and transaction time (transaction) among the transactions.",
	     L ("db", db.name, "kind", "transaction"), max_tran);
    }
  return ok;
}

/* ------------------------------------------------------------------------- */
/* collector: plandump (plan caches)                                          */
/* ------------------------------------------------------------------------- */

/*
 * plandump_stat () - the number after "<key>:" in a line of cubrid plandump, or false.
 */
static bool
plandump_stat (const string &line, const char *key, double &value)
{
  size_t n = strlen (key);
  size_t b = line.find_first_not_of (" \t");

  if (b == string::npos || line.compare (b, n, key) != 0 || line.size () <= b + n || line[b + n] != ':')
    {
      return false;
    }
  const char *v = line.c_str () + b + n + 1;
  char *endp = NULL;
  value = strtod (v, &endp);
  return endp != v;
}

/*
 * collect_plandump () - hit ratios of the XASL cache and of the filter
 * predicate cache of every active database, from the Stats of the plandump
 * task (cubrid plandump, never with plandrop). They are the ratios plandump
 * prints the counters of: since the server started. The filter predicate
 * cache has no statdump counter, so plandump is the only source of it; it
 * dumps every cached plan, hence its own, longer, interval.
 */
static bool
collect_plandump (prom_writer &w, const vector<active_db> &actives)
{
  bool ok = true;

  for (size_t i = 0; i < actives.size (); i++)
    {
      const active_db &db = actives[i];
      label_list lb = L ("db", db.name);
      Json::Value req, res;
      string errmsg;

      req["dbname"] = db.name;
      if (!metrics_call_task ("plandump", req, res, errmsg))
	{
	  metrics_warn ("plandump:" + db.name, "plandump of %s failed: %s", db.name.c_str (), errmsg.c_str ());
	  w.add ("cubrid_plandump_success", "gauge", "Whether the plandump of the database succeeded.", lb, 0);
	  ok = false;
	  continue;
	}
      metrics_ok ("plandump:" + db.name);
      w.add ("cubrid_plandump_success", "gauge", "Whether the plandump of the database succeeded.", lb, 1);

      static const Json::Value none (Json::arrayValue);
      const Json::Value &log = res["log"];
      const Json::Value &lines = (log.isArray () && log.size () > 0 && log[0u].isMember ("line")) ? log[0u]["line"] : none;
      enum { NONE, XASL, FILTER } section = NONE;
      double xl = -1, xh = -1, fl = -1, fh = -1, v;

      for (unsigned int k = 0; k < lines.size (); k++)
	{
	  string line = lines[k].asString ();

	  if (line.compare (0, 10, "XASL cache") == 0)
	    {
	      section = (line == "XASL cache") ? XASL : NONE;	/* not "XASL cache is disabled." */
	      continue;
	    }
	  if (line.compare (0, 22, "Filter predicate cache") == 0)
	    {
	      section = (line == "Filter predicate cache") ? FILTER : NONE;
	      continue;
	    }
	  /* the Stats come first in each section: the first value of each key is the one */
	  if (section == XASL)
	    {
	      if (xl < 0 && plandump_stat (line, "Lookups", v))
		{
		  xl = v;
		}
	      else if (xh < 0 && plandump_stat (line, "Hits", v))
		{
		  xh = v;
		}
	    }
	  else if (section == FILTER)
	    {
	      if (fl < 0 && plandump_stat (line, "Lookups", v))
		{
		  fl = v;
		}
	      else if (fh < 0 && plandump_stat (line, "Entry Hits", v))
		{
		  fh = v;
		}
	    }
	}
      if (xl > 0 && xh >= 0)
	{
	  w.add ("cubrid_plandump_xasl_cache_hit_ratio", "gauge",
		 "XASL cache hits per lookup since the server started, from cubrid plandump (0..1).", lb, xh / xl);
	}
      if (fl > 0 && fh >= 0)
	{
	  w.add ("cubrid_plandump_filter_cache_hit_ratio", "gauge",
		 "Filter predicate cache entry hits per lookup since the server started, from cubrid plandump (0..1).",
		 lb, fh / fl);
	}
    }
  return ok;
}

/* ------------------------------------------------------------------------- */
/* collector: version                                                         */
/* ------------------------------------------------------------------------- */

/*
 * collect_version () - the CUBRID version the getenv task reports as
 * CUBRIDVER, the second line of cubrid_rel: "CUBRID 11.5.0
 * (11.5.0.3144-a28b0c5) (64bit release build for Linux) (...)". BROKERVER
 * (cubrid_broker --version) is the same release, so it is not exported.
 */
static bool
collect_version (prom_writer &w)
{
  Json::Value req, res;
  string errmsg;

  if (!metrics_call_task ("getenv", req, res, errmsg))
    {
      metrics_warn ("getenv", "getenv failed: %s", errmsg.c_str ());
      return false;
    }
  metrics_ok ("getenv");

  /* "CUBRID 11.5.0 (11.5.0.3144-a28b0c5) (...)": version 11.5.0, build 11.5.0.3144-a28b0c5 */
  string rel = res["CUBRIDVER"].asString ();
  string version, build;
  size_t sp = rel.find (' ');
  if (rel.compare (0, 7, "CUBRID ") == 0 && sp != string::npos)
    {
      size_t e = rel.find (' ', sp + 1);
      version = rel.substr (sp + 1, e == string::npos ? string::npos : e - sp - 1);
      size_t lp = rel.find ('(');
      size_t rp = (lp == string::npos) ? string::npos : rel.find (')', lp);
      if (rp != string::npos)
	{
	  build = rel.substr (lp + 1, rp - lp - 1);
	}
    }
  label_list sv = L ("version", version, "build", build);
  sv.push_back (make_pair (string ("release"), rel));
  w.add ("cubrid_server_version_info", "gauge",
	 "CUBRID server version from the getenv task (cubrid_rel), always 1.", sv, 1);
  return !rel.empty ();
}

/* ------------------------------------------------------------------------- */
/* collector: HA                                                              */
/* ------------------------------------------------------------------------- */

#if !defined (WINDOWS)
struct ha_copylog
{
  string db;
  string peer;
  string path;
};

/* the first element of a block of a task response ("open"/"close" pairs become arrays) */
static const Json::Value &
first_of (const Json::Value &v)
{
  static const Json::Value empty (Json::objectValue);
  if (v.isArray () && v.size () > 0)
    {
      return v[0u];
    }
  return v.isObject () ? v : empty;
}

/*
 * collect_applyinfo () - replication progress of one copied log, from the
 * gethaapplyinfo task (cubrid applyinfo -L <copylog dir> -r <peer> -a <db>).
 */
static bool
collect_applyinfo (prom_writer &w, const ha_copylog &c)
{
  Json::Value req, res;
  string errmsg;
  label_list lb = L ("db", c.db, "source", c.peer);

  req["copylogpath"] = c.path;
  req["remotehostname"] = c.peer;
  req["dbname"] = c.db;
  if (!metrics_call_task ("gethaapplyinfo", req, res, errmsg))
    {
      metrics_warn ("gethaapplyinfo:" + c.db + "@" + c.peer, "applyinfo of %s from %s failed: %s", c.db.c_str (),
		    c.peer.c_str (), errmsg.c_str ());
      w.add ("cubrid_ha_applyinfo_success", "gauge", "Whether the last applyinfo of the copied log succeeded.", lb, 0);
      return false;
    }
  metrics_ok ("gethaapplyinfo:" + c.db + "@" + c.peer);
  w.add ("cubrid_ha_applyinfo_success", "gauge", "Whether the last applyinfo of the copied log succeeded.", lb, 1);

  static const struct
  {
    const char *log;
    const char *eof_key;
  } logs[] =
  {
    { "copied", "copied_active_eof_lsa" },
    { "active", "active_eof_lsa" },
  };
  for (size_t k = 0; k < sizeof (logs) / sizeof (logs[0]); k++)
    {
      label_list ll = lb;
      ll.push_back (make_pair (string ("log"), string (logs[k].log)));
      const Json::Value &eof = res[logs[k].eof_key];
      if (eof.isObject () && !eof["pageid"].asString ().empty ())
	{
	  w.add ("cubrid_ha_log_eof_pageid", "gauge",
		 "Page id of the end of log: in the copied log (copied) and in the source server (active).", ll,
		 json_num (eof["pageid"]));
	}
    }

  /* the estimated delays are "" when applyinfo prints "-" (nothing to estimate) */
  w.add ("cubrid_ha_copy_delay_pages", "gauge", "Log pages of the source server not yet copied.", lb,
	 json_num (res["copyinglog_count"]));
  w.add ("cubrid_ha_copy_delay_seconds", "gauge", "Estimated delay of copying the log (0 when none).", lb,
	 json_num (res["copyinglog_estimated_time"]));
  w.add ("cubrid_ha_apply_delay_pages", "gauge", "Copied log pages not yet applied.", lb,
	 json_num (res["applyinglog_count"]));
  w.add ("cubrid_ha_apply_delay_seconds", "gauge", "Estimated delay of applying the copied log (0 when none).", lb,
	 json_num (res["applyinglog_estimated_time"]));
  return true;
}

/*
 * ha_process () - one process of the heartbeatlist task: its metrics, and the
 * copied log of a copylogdb.
 */
static void
ha_process (prom_writer &w, const string &type, const Json::Value &e, vector<ha_copylog> &copylogs)
{
  string db = e["dbname"].asString ();
  string host = e["hostname"].asString ();
  string path = e["logpath"].asString ();

  /* the copied log directory is <db>_<peer host> */
  size_t base = path.rfind ('/');
  string dir = path.substr (base == string::npos ? 0 : base + 1);
  string peer = (dir.compare (0, db.size () + 1, db + "_") == 0) ? dir.substr (db.size () + 1) : host;

  if (type == "copylogdb")
    {
      ha_copylog c;
      c.db = db;
      c.peer = peer;
      c.path = path;
      copylogs.push_back (c);
    }
  label_list pl = L ("type", type, "db", db, "source", peer);
  w.add ("cubrid_ha_process_pid", "gauge", "Pid of the HA process (server, copylogdb, applylogdb).", pl,
	 json_num (e["pid"]));
  pl.push_back (make_pair (string ("state"), e["state"].asString ()));
  w.add ("cubrid_ha_process_state", "gauge", "State of the HA process as registered in cub_master (1 for it).", pl, 1);
}

/*
 * collect_ha () - the heartbeatlist task (cubrid heartbeat list: nodes and
 * HA processes), and gethaapplyinfo for every copied log.
 */
/* cubrid_db_ha_mode of every active database: 1 for those heartbeat runs a server of */
static void
ha_mode_of_dbs (prom_writer &w, const vector<active_db> &actives, const set<string> &ha_dbs)
{
  for (size_t i = 0; i < actives.size (); i++)
    {
      w.add ("cubrid_db_ha_mode", "gauge", "Whether the database runs in HA mode (1) or not (0).",
	     L ("db", actives[i].name), ha_dbs.count (actives[i].name) ? 1 : 0);
    }
}

static bool
collect_ha (prom_writer &w, const vector<active_db> &actives)
{
  Json::Value req, res;
  string errmsg;
  bool ok = true;
  set<string> ha_dbs;

  req["dbmodeall"] = "y";
  if (!metrics_call_task ("heartbeatlist", req, res, errmsg) || res["currentnode"].asString ().empty ())
    {
      w.add ("cubrid_ha_enabled", "gauge", "Whether CUBRID HA (heartbeat) runs on this host.", 0);
      ha_mode_of_dbs (w, actives, ha_dbs);
      return true;   /* HA not configured or heartbeat not running: not an error */
    }
  /* after cubrid heartbeat stop, cub_master still answers, with the node state unknown */
  string state = res["currentnodestate"].asString ();
  w.add ("cubrid_ha_enabled", "gauge", "Whether CUBRID HA (heartbeat) runs on this host.", state == "unknown" ? 0 : 1);
  w.add ("cubrid_ha_local_node", "gauge", "This host in the HA group, with its state (1 for it).",
	 L ("node", res["currentnode"].asString (), "state", state), 1);
  w.add ("cubrid_ha_is_master", "gauge", "Whether this host is the HA master node.", state == "master" ? 1 : 0);

  const Json::Value &nodes = first_of (res["hanodelist"])["node"];
  for (unsigned int i = 0; i < nodes.size (); i++)
    {
      const Json::Value &n = nodes[i];
      string node = n["hostname"].asString ();
      w.add ("cubrid_ha_node_state", "gauge", "State of each HA node as seen from this host (1 for it).",
	     L ("node", node, "state", n["state"].asString ()), 1);
      w.add ("cubrid_ha_node_priority", "gauge", "Priority of the HA node (1 is the highest).", L ("node", node),
	     json_num (n["priority"]));
    }

  vector<ha_copylog> copylogs;
  const Json::Value &servers = first_of (res["hadbinfolist"])["server"];
  for (unsigned int i = 0; i < servers.size (); i++)
    {
      const Json::Value &sv = servers[i];
      const Json::Value &proc = first_of (sv["dbprocinfo"]);
      if (proc.isMember ("pid"))
	{
	  string db = proc["dbname"].asString ();
	  string st = proc["state"].asString ();
	  ha_dbs.insert (db);
	  size_t us = st.rfind ("_and_");
	  w.add ("cubrid_ha_server_state", "gauge", "HA state of the local database server (1 for it).",
		 L ("db", db, "state", us != string::npos ? st.substr (us + 5) : st), 1);
	  label_list pl = L ("type", "server", "db", db, "source", "");
	  w.add ("cubrid_ha_process_pid", "gauge", "Pid of the HA process (server, copylogdb, applylogdb).", pl,
		 json_num (proc["pid"]));
	  pl.push_back (make_pair (string ("state"), st));
	  w.add ("cubrid_ha_process_state", "gauge", "State of the HA process as registered in cub_master (1 for it).", pl,
		 1);
	}
      const Json::Value &ap = first_of (sv["applylogdb"])["element"];
      for (unsigned int k = 0; k < ap.size (); k++)
	{
	  ha_process (w, "applylogdb", ap[k], copylogs);
	}
      const Json::Value &cp = first_of (sv["copylogdb"])["element"];
      for (unsigned int k = 0; k < cp.size (); k++)
	{
	  ha_process (w, "copylogdb", cp[k], copylogs);
	}
    }
  ha_mode_of_dbs (w, actives, ha_dbs);

  /*
   * applyinfo fails while the peer server is down; cubrid_ha_applyinfo_success
   * reports it for each copied log, the collector itself has not failed
   */
  for (size_t i = 0; i < copylogs.size (); i++)
    {
      if (is_safe_name (copylogs[i].db) && is_safe_name (copylogs[i].peer))
	{
	  (void) collect_applyinfo (w, copylogs[i]);
	}
    }
  return ok;
}
#endif

/* ------------------------------------------------------------------------- */
/* collector: space (volumes)                                                 */
/* ------------------------------------------------------------------------- */

static bool
collect_space (prom_writer &w, const vector<active_db> &actives)
{
  bool ok = true;

  for (size_t i = 0; i < actives.size (); i++)
    {
      const active_db &db = actives[i];
      Json::Value req, res;
      string errmsg;

      req["dbname"] = db.name;
      req["_DBNAME"] = db.name;
      if (!metrics_call_task ("dbspaceinfo", req, res, errmsg))
	{
	  metrics_warn ("dbspaceinfo:" + db.name, "spacedb %s failed: %s", db.name.c_str (), errmsg.c_str ());
	  ok = false;
	  continue;
	}
      metrics_ok ("dbspaceinfo:" + db.name);

      double pagesize = json_num (res["pagesize"]);
      double logpagesize = json_num (res["logpagesize"]);
      if (pagesize <= 0)
	{
	  ok = false;
	  continue;
	}
      w.add ("cubrid_dbspace_page_size_bytes", "gauge", "Data page size of the database.", L ("db", db.name), pagesize);
      w.add ("cubrid_dbspace_log_page_size_bytes", "gauge", "Log page size of the database.", L ("db", db.name), logpagesize);

      const Json::Value &dbinfo = res["dbinfo"];
      for (unsigned int k = 0; k < dbinfo.size (); k++)
	{
	  label_list lb = L ("db", db.name, "type", dbinfo[k]["type"].asString (), "purpose", dbinfo[k]["purpose"].asString ());
	  w.add ("cubrid_dbspace_total_bytes", "gauge", "Total space of the database, by volume type and purpose.", lb,
		 json_num (dbinfo[k]["total_size"]) * pagesize);
	  w.add ("cubrid_dbspace_used_bytes", "gauge", "Used space of the database, by volume type and purpose.", lb,
		 json_num (dbinfo[k]["used_size"]) * pagesize);
	  w.add ("cubrid_dbspace_free_bytes", "gauge", "Free space of the database, by volume type and purpose.", lb,
		 json_num (dbinfo[k]["free_size"]) * pagesize);
	  w.add ("cubrid_dbspace_volumes", "gauge", "Number of volumes, by volume type and purpose.", lb,
		 json_num (dbinfo[k]["volume_count"]));
	}

      const Json::Value &vols = res["spaceinfo"];
      int archive_logs = 0;
      for (unsigned int k = 0; k < vols.size (); k++)
	{
	  string vtype = vols[k]["type"].asString ();
	  if (vtype == "Active_log" || vtype == "Archive_log")
	    {
	      /* log volumes come with their file size only (totalpage), no used/free */
	      w.add ("cubrid_dbspace_log_volume_bytes", "gauge", "Size of the log volume (active or archive).",
		     L ("db", db.name, "volume", vols[k]["spacename"].asString (), "type", vtype),
		     json_num (vols[k]["totalpage"]) * (logpagesize > 0 ? logpagesize : pagesize));
	      if (vtype == "Archive_log")
		{
		  archive_logs++;
		}
	      continue;
	    }
	  label_list lb = L ("db", db.name, "volume", vols[k]["spacename"].asString (), "volid", vols[k]["volid"].asString ());
	  lb.push_back (make_pair (string ("type"), vols[k]["type"].asString ()));
	  lb.push_back (make_pair (string ("purpose"), vols[k]["purpose"].asString ()));
	  double total = json_num (vols[k]["totalpage"]) * pagesize;
	  double used = json_num (vols[k]["usedpage"]) * pagesize;
	  double freeb = json_num (vols[k]["freepage"]) * pagesize;
	  w.add ("cubrid_dbspace_volume_total_bytes", "gauge", "Total size of the volume.", lb, total);
	  w.add ("cubrid_dbspace_volume_used_bytes", "gauge", "Used size of the volume.", lb, used);
	  w.add ("cubrid_dbspace_volume_free_bytes", "gauge", "Free size of the volume.", lb, freeb);
	}
      w.add ("cubrid_dbspace_archive_logs", "gauge", "Number of archive log volumes (including the temporary one).",
	     L ("db", db.name), archive_logs);

      const Json::Value &files = res["fileinfo"];
      for (unsigned int k = 0; k < files.size (); k++)
	{
	  string dt = files[k]["data_type"].asString ();
	  w.add ("cubrid_dbspace_files", "gauge", "Number of files, by data type.", L ("db", db.name, "data_type", dt),
		 json_num (files[k]["file_count"]));
	  w.add ("cubrid_dbspace_file_space_bytes", "gauge", "Space of the files, by data type and kind.",
		 L ("db", db.name, "data_type", dt, "kind", "used"), json_num (files[k]["used_size"]) * pagesize);
	  w.add ("cubrid_dbspace_file_space_bytes", "gauge", "Space of the files, by data type and kind.",
		 L ("db", db.name, "data_type", dt, "kind", "file_table"), json_num (files[k]["file_table_size"]) * pagesize);
	  w.add ("cubrid_dbspace_file_space_bytes", "gauge", "Space of the files, by data type and kind.",
		 L ("db", db.name, "data_type", dt, "kind", "reserved"), json_num (files[k]["reserved_size"]) * pagesize);
	  w.add ("cubrid_dbspace_file_space_bytes", "gauge", "Space of the files, by data type and kind.",
		 L ("db", db.name, "data_type", dt, "kind", "total"), json_num (files[k]["total_size"]) * pagesize);
	}
    }
  return ok;
}

/* ------------------------------------------------------------------------- */
/* collector: broker / CAS                                                    */
/* ------------------------------------------------------------------------- */

static string
cas_status_label (const string &s)
{
  string r = s.empty () ? "UNKNOWN" : s;
  for (size_t i = 0; i < r.size (); i++)
    {
      if (r[i] == ' ')
	{
	  r[i] = '_';
	}
    }
  return r;
}

/*
 * cubrid_cas_status value of a status label: a number, not a label, so that a
 * CAS keeps one series while its status changes.
 */
static int
cas_status_code (const string &label)
{
  static const char *codes[] = { "IDLE", "BUSY", "CLIENT_WAIT", "CLOSE_WAIT", "RESTART" };

  for (size_t i = 0; i < sizeof (codes) / sizeof (codes[0]); i++)
    {
      if (label == codes[i])
	{
	  return (int) i + 1;
	}
    }
  return 0;
}

#if !defined (WINDOWS)
/*
 * CPU usage of a process in percent of one CPU since the previous cycle,
 * from /proc/<pid>/stat (the broker shared memory has no CPU usage). False on
 * the first sample of a pid. Also the number of threads.
 */
struct proc_cpu_sample
{
  double ticks;
  double when;
  bool seen;
};
static map<int, proc_cpu_sample> g_proc_cpu;

static bool
proc_cpu_percent (int pid, double &percent, double &threads)
{
  string content;
  double tck = (double) sysconf (_SC_CLK_TCK);

  if (pid <= 0 || !read_file ("/proc/" + itos (pid) + "/stat", content))
    {
      return false;
    }
  size_t rp = content.rfind (')');
  if (rp == string::npos)
    {
      return false;
    }
  istringstream ls (content.substr (rp + 2));
  vector<string> f;
  string tok;
  while (ls >> tok)
    {
      f.push_back (tok);
    }
  if (f.size () < 18)
    {
      return false;
    }
  threads = atof (f[17].c_str ());

  double ticks = atof (f[11].c_str ()) + atof (f[12].c_str ());
  double now = now_seconds ();
  proc_cpu_sample &prev = g_proc_cpu[pid];
  bool have = prev.when > 0 && now > prev.when && ticks >= prev.ticks;
  if (have)
    {
      percent = (ticks - prev.ticks) / (tck > 0 ? tck : 100) / (now - prev.when) * 100.0;
    }
  prev.ticks = ticks;
  prev.when = now;
  prev.seen = true;
  return have;
}

/* forget the processes not sampled in this cycle */
static void
proc_cpu_prune (void)
{
  for (map<int, proc_cpu_sample>::iterator it = g_proc_cpu.begin (); it != g_proc_cpu.end ();)
    {
      if (!it->second.seen)
	{
	  g_proc_cpu.erase (it++);
	}
      else
	{
	  it->second.seen = false;
	  ++it;
	}
    }
}
#endif

/*
 * collect_brokers () - the getbrokersinfo task (brokers) and the
 * getbrokerstatus task (their CAS and job queues), as CUBRID Manager shows them.
 */
static bool
collect_brokers_of (prom_writer &w)
{
  Json::Value req, res, sreq, sres;
  string errmsg;

  if (!metrics_call_task ("getbrokersinfo", req, res, errmsg))
    {
      metrics_warn ("getbrokersinfo", "getbrokersinfo failed: %s", errmsg.c_str ());
      return false;
    }
  metrics_ok ("getbrokersinfo");
  if (res["brokerstatus"].asString () != "ON")
    {
      /* the broker service is not running */
      w.add ("cubrid_broker_service_up", "gauge", "Whether the CUBRID broker service is running.", 0);
      return true;
    }
  w.add ("cubrid_broker_service_up", "gauge", "Whether the CUBRID broker service is running.", 1);

  Json::Value brokers (Json::arrayValue);
  if (res.isMember ("brokersinfo") && res["brokersinfo"].size () > 0 && res["brokersinfo"][0u].isMember ("broker"))
    {
      brokers = res["brokersinfo"][0u]["broker"];
    }
  w.add ("cubrid_brokers", "gauge", "Number of configured brokers.", (double) brokers.size ());

  /* CAS and job queue of every running broker, in one getbrokerstatus call */
  string on_list;
  for (unsigned int i = 0; i < brokers.size (); i++)
    {
      string name = brokers[i]["name"].asString ();
      if (brokers[i]["state"].asString () != "OFF" && is_safe_name (name))
	{
	  on_list += (on_list.empty () ? "" : ",") + name;
	}
    }
  map<string, Json::Value> status_of;
  if (!on_list.empty ())
    {
      sreq["bname"] = on_list;
      if (metrics_call_task ("getbrokerstatus", sreq, sres, errmsg))
	{
	  metrics_ok ("getbrokerstatus");
	  if (sres.isMember ("broker"))
	    {
	      for (unsigned int i = 0; i < sres["broker"].size (); i++)
		{
		  status_of[sres["broker"][i]["bname"].asString ()] = sres["broker"][i];
		}
	    }
	  else
	    {
	      status_of[sres["bname"].asString ()] = sres;	/* one broker: not wrapped */
	    }
	}
      else
	{
	  metrics_warn ("getbrokerstatus", "getbrokerstatus failed: %s", errmsg.c_str ());
	}
    }

  for (unsigned int i = 0; i < brokers.size (); i++)
    {
      const Json::Value &b = brokers[i];
      string name = b["name"].asString ();
      string status = b["state"].asString ();
      bool on = status != "OFF";
      label_list lb = L ("broker", name);

      /*
       * no status label (cubrid_broker_up has it): a label that changes makes a
       * new series. access_mode is known only while the broker runs; the last
       * one known is kept while it is off.
       */
      static map<string, string> access_mode_of;
      if (on)
	{
	  access_mode_of[name] = b["access_mode"].asString ();
	}
      label_list info = L ("broker", name, "type", b["type"].asString (), "access_mode", access_mode_of[name]);
      w.add ("cubrid_broker_info", "gauge", "Broker information (always 1).", info, 1);
      w.add ("cubrid_broker_up", "gauge", "Whether the broker is running (1) or not (0).", lb, on ? 1 : 0);
      if (!on)
	{
	  continue;
	}

      w.add ("cubrid_broker_port", "gauge", "Listening port of the broker.", lb, json_num (b["port"]));
      w.add ("cubrid_broker_cas", "gauge", "Number of CAS processes of the broker.", lb, json_num (b["as"]));
      w.add ("cubrid_broker_job_queue", "gauge", "Requests waiting in the job queue of the broker.", lb,
	     json_num (b["jq"]));
#if !defined (WINDOWS)
      double pcpu = 0, threads = 0;
      bool have_cpu = proc_cpu_percent ((int) json_num (b["pid"]), pcpu, threads);
      if (threads > 0)
	{
	  w.add ("cubrid_broker_threads", "gauge", "Threads of the broker process.", lb, threads);
	}
      if (have_cpu)
	{
	  w.add ("cubrid_broker_cpu_percent", "gauge",
		 "CPU usage of the broker process since the previous collection, in percent of one CPU.", lb, pcpu);
	}
#endif
      w.add ("cubrid_broker_transactions_total", "counter", "Transactions processed by the CAS of the broker.", lb,
	     json_num (b["tran"]));
      w.add ("cubrid_broker_queries_total", "counter", "Queries processed by the CAS of the broker.", lb,
	     json_num (b["query"]));
      w.add ("cubrid_broker_long_transactions_total", "counter", "Transactions longer than LONG_TRANSACTION_TIME.", lb,
	     json_num (b["long_tran"]));
      w.add ("cubrid_broker_long_queries_total", "counter", "Queries longer than LONG_QUERY_TIME.", lb,
	     json_num (b["long_query"]));
      w.add ("cubrid_broker_error_queries_total", "counter", "Queries that failed.", lb, json_num (b["error_query"]));
      w.add ("cubrid_broker_long_query_threshold_seconds", "gauge", "LONG_QUERY_TIME of the broker.", lb,
	     json_num (b["long_query_time"]));
      w.add ("cubrid_broker_long_transaction_threshold_seconds", "gauge", "LONG_TRANSACTION_TIME of the broker.", lb,
	     json_num (b["long_tran_time"]));

      /* CAS of the broker */
      map<string, Json::Value>::iterator st = status_of.find (name);
      if (st == status_of.end ())
	{
	  continue;
	}
      const Json::Value &cas = st->second["asinfo"];

      map<string, int> by_status;
      by_status["IDLE"] = 0;
      by_status["BUSY"] = 0;
      by_status["CLIENT_WAIT"] = 0;
      by_status["CLOSE_WAIT"] = 0;
      for (unsigned int k = 0; k < cas.size (); k++)
	{
	  const Json::Value &c = cas[k];
	  string st_label = cas_status_label (c["as_status"].asString ());
	  string id = c["as_id"].asString ();
	  label_list cl = L ("broker", name, "cas", id);

	  by_status[st_label]++;
	  if (sco.iMetricsCas != TRUE)
	    {
	      continue;        /* counted in cubrid_broker_cas_by_status only */
	    }
	  w.add ("cubrid_cas_status", "gauge",
		 "Status of the CAS: 1 IDLE, 2 BUSY, 3 CLIENT_WAIT, 4 CLOSE_WAIT, 5 RESTART, 0 other.", cl,
		 cas_status_code (st_label));
	  w.add ("cubrid_cas_transactions_total", "counter", "Transactions processed by the CAS.", cl,
		 json_num (c["as_num_tran"]));
	  w.add ("cubrid_cas_queries_total", "counter", "Queries processed by the CAS.", cl, json_num (c["as_num_query"]));
	  w.add ("cubrid_cas_error_queries_total", "counter", "Queries of the CAS that failed.", cl,
		 json_num (c["as_error_query"]));
	  w.add ("cubrid_cas_long_queries_total", "counter", "Long queries of the CAS.", cl, json_num (c["as_long_query"]));
	  w.add ("cubrid_cas_long_transactions_total", "counter", "Long transactions of the CAS.", cl,
		 json_num (c["as_long_tran"]));
#if !defined (WINDOWS)
	  double cpcpu = 0, cthreads = 0;
	  if (proc_cpu_percent ((int) json_num (c["as_pid"]), cpcpu, cthreads))
	    {
	      w.add ("cubrid_cas_cpu_percent", "gauge",
		     "CPU usage of the CAS process since the previous collection, in percent of one CPU.", cl, cpcpu);
	    }
#endif
	  w.add ("cubrid_cas_memory_bytes", "gauge", "Process size of the CAS.", cl, json_num (c["as_psize"]) * 1024.0);
	}
      for (map<string, int>::iterator it = by_status.begin (); it != by_status.end (); ++it)
	{
	  w.add ("cubrid_broker_cas_by_status", "gauge", "Number of CAS of the broker, by status.",
		 L ("broker", name, "status", it->first), it->second);
	}
    }
  return true;
}

static bool
collect_brokers (prom_writer &w)
{
  bool ok = collect_brokers_of (w);
#if !defined (WINDOWS)
  proc_cpu_prune ();	/* on every way out, so that a reused pid never meets an old sample */
#endif
  return ok;
}

/* ------------------------------------------------------------------------- */
/* collector: lock events (deadlocks, lock timeouts) from the event log       */
/* ------------------------------------------------------------------------- */

#if !defined (WINDOWS)
/*
 * CUBRID 11.x has no deadlock counter in statdump, but the server writes one
 * "<time> - DEADLOCK" entry per deadlock victim and one "<time> - LOCK_TIMEOUT"
 * entry per lock timeout to $CUBRID/log/server/<db>_<boot time>.event, which
 * <db>_latest.event links to. This collector follows that file, reading only
 * what was added since the last cycle, and counts the entries. It needs no
 * CUBRID API: only the file and the documented entry format.
 *
 * The counters are "since the server started" (the event file is per server
 * boot), so they come out the same after a cub_manager restart: a new file
 * resets them, which Prometheus handles as a counter reset. When the server
 * rotates the file (it renames it to <file>.bak past error_log_size), the
 * rest of the old file is read before the new one, and on the first read of
 * a file its .bak is counted too.
 */

#define LOCKEVENT_READ_MAX      (64 * 1024 * 1024)	/* per database per cycle */
#define LOCKEVENT_LABEL_MAX     50	/* distinct tables / programs per database */
#define LOCKEVENT_LINE_MAX      (64 * 1024)

struct lockevent_parser
{
  /* counters */
  double deadlocks = 0;
  double lock_timeouts = 0;
  double last_deadlock = 0;
  double last_lock_timeout = 0;
  map<string, double> by_table;
  map<string, double> by_program;

  /* the entry being read */
  int entry = 0;		/* 0 none or other, 1 DEADLOCK, 2 LOCK_TIMEOUT */
  bool attributed = false;
  bool in_wait = false;		/* in a "wait:" section of a DEADLOCK entry */
  bool victim = false;		/* the client of that section is the victim */
  string program;

  void count_label (map<string, double> &m, const string &value)
  {
    string v = value.empty () ? "unknown" : value;
    if (m.count (v) == 0 && m.size () >= LOCKEVENT_LABEL_MAX)
      {
	v = "other";
      }
    m[v] += 1;
  }

  void attribute (const string &table)
  {
    count_label (by_table, table);
    count_label (by_program, program);
    attributed = true;
  }

  void end_entry ()
  {
    if (entry == 1 && !attributed)
      {
	program.clear ();
	attribute ("");		/* truncated entry: no victim block */
      }
    entry = 0;
  }

  /* "12/01/26 16:13:30.145 - DEADLOCK" */
  static bool parse_header (const string &line, string &name, double &when)
  {
    int mo, d, y, h, mi, s, ms;
    char rest[32];
    struct tm tm;

    if (line.size () < 25 || line.size () > 64 || line.compare (21, 3, " - ") != 0)
      {
	return false;
      }
    if (sscanf (line.c_str (), "%2d/%2d/%2d %2d:%2d:%2d.%3d - %31s", &mo, &d, &y, &h, &mi, &s, &ms, rest) != 8)
      {
	return false;
      }
    memset (&tm, 0, sizeof (tm));
    tm.tm_year = y + 100;
    tm.tm_mon = mo - 1;
    tm.tm_mday = d;
    tm.tm_hour = h;
    tm.tm_min = mi;
    tm.tm_sec = s;
    tm.tm_isdst = -1;
    time_t t = mktime (&tm);
    when = t == (time_t) -1 ? 0 : t + ms / 1000.0;
    name = rest;
    return true;
  }

  /* "broker1_cub_cas_2" -> "broker1"; other programs as they are */
  static string program_of (const string &line)
  {
    size_t bar = line.find ('|');
    if (bar == string::npos)
      {
	return "";
      }
    size_t paren = line.find ('(', bar);
    string prog = line.substr (bar + 1, paren == string::npos ? string::npos : paren - bar - 1);
    size_t cas = prog.rfind ("_cub_cas_");
    if (cas != string::npos && cas > 0)
      {
	prog.erase (cas);
      }
    return prog;
  }

  /* "lock: S_LOCK (..., table=dba.dl_test, wanted=X_LOCK)" -> "dba.dl_test" */
  static string table_of (const string &line)
  {
    size_t p = line.find ("table=");
    if (p == string::npos)
      {
	return "";
      }
    p += 6;
    size_t e = line.find_first_of (",)", p);
    return line.substr (p, e == string::npos ? string::npos : e - p);
  }

  void line (const string &l)
  {
    string name;
    double when;

    if (!l.empty () && isdigit ((unsigned char) l[0]) && parse_header (l, name, when))
      {
	end_entry ();
	if (name == "DEADLOCK")
	  {
	    entry = 1;
	    deadlocks += 1;
	    last_deadlock = when;
	  }
	else if (name == "LOCK_TIMEOUT")
	  {
	    entry = 2;
	    lock_timeouts += 1;
	    last_lock_timeout = when;
	  }
	attributed = in_wait = victim = false;
	program.clear ();
	return;
      }
    if (entry != 1 || attributed)
      {
	return;
      }

    /* DEADLOCK entry: the victim's "wait:" section names the lock it waited for */
    if (l == "wait:" || l == "hold:")
      {
	in_wait = (l == "wait:");
	victim = false;
	return;
      }
    size_t i = l.find_first_not_of (' ');
    if (!in_wait || i == string::npos || i == 0)
      {
	return;
      }
    if (l.compare (i, 7, "client:") == 0)
      {
	victim = l.find ("(Deadlock Victim)") != string::npos;
	if (victim)
	  {
	    program = program_of (l);
	  }
      }
    else if (victim && l.compare (i, 5, "lock:") == 0)
      {
	attribute (table_of (l));
      }
  }
};

struct lockevent_file
{
  int fd = -1;
  string path;			/* real path of the file being read */
  dev_t dev = 0;
  ino_t ino = 0;
  off_t offset = 0;
  int bak_fd = -1;		/* <file>.bak still to read before the file, on the first read */
  off_t bak_offset = 0;
  bool caught_up = false;	/* reached the end of the file once: the counters are complete */
  string partial;		/* an incomplete last line */
  double bytes_read = 0;
  double rotations = 0;
  lockevent_parser p;

  void close_fd ()
  {
    if (fd >= 0)
      {
	close (fd);
	fd = -1;
      }
    close_bak ();
  }

  void close_bak ()
  {
    if (bak_fd >= 0)
      {
	close (bak_fd);
	bak_fd = -1;
      }
  }

  void feed (const char *buf, size_t n)
  {
    bytes_read += n;
    partial.append (buf, n);
    size_t start = 0, nl;
    while ((nl = partial.find ('\n', start)) != string::npos)
      {
	p.line (partial.substr (start, nl - start));
	start = nl + 1;
      }
    partial.erase (0, start);
    if (partial.size () > LOCKEVENT_LINE_MAX)
      {
	partial.clear ();	/* a long sql: line; it is not needed */
      }
  }

  /*
   * read fd from offset toward EOF, at most budget bytes (budget is reduced by
   * what was read); eof tells whether EOF was reached. False on a read error.
   */
  bool read_fd (int rfd, off_t &off, size_t &budget, bool &eof)
  {
    char buf[65536];

    eof = false;
    while (budget > 0)
      {
	ssize_t n = pread (rfd, buf, budget < sizeof (buf) ? budget : sizeof (buf), off);
	if (n < 0)
	  {
	    if (errno == EINTR)
	      {
		continue;
	      }
	    return false;
	  }
	if (n == 0)
	  {
	    eof = true;
	    break;
	  }
	feed (buf, (size_t) n);
	off += n;
	budget -= (size_t) n;
      }
    return true;
  }

  void finish_partial ()
  {
    if (!partial.empty ())
      {
	p.line (partial);
	partial.clear ();
      }
  }

  bool open_path (const string &rp)
  {
    struct stat st;

    close_fd ();
    fd = open (rp.c_str (), O_RDONLY | O_CLOEXEC);
    if (fd < 0 || fstat (fd, &st) != 0)
      {
	close_fd ();
	return false;
      }
    path = rp;
    dev = st.st_dev;
    ino = st.st_ino;
    offset = 0;
    partial.clear ();
    return true;
  }

  /*
   * one cycle: follow the link, handle restart/rotation, read what is new, at
   * most LOCKEVENT_READ_MAX bytes. A file is read from its start (its .bak
   * first) when first seen, so the counters are "since the server started";
   * until the first EOF they are incomplete (caught_up false) and not exported.
   */
  bool update (const string &link)	/* the file, or a link to it */
  {
    char rp[PATH_MAX];
    struct stat st;
    size_t budget = LOCKEVENT_READ_MAX;
    bool eof = false;

    if (realpath (link.c_str (), rp) == NULL)
      {
	return false;
      }

    if (fd < 0 || path != rp)
      {
	/* first read, or the server restarted: a new file, counters from 0 */
	p = lockevent_parser ();
	caught_up = false;
	if (!open_path (rp))
	  {
	    return false;
	  }
	bak_fd = open ((path + ".bak").c_str (), O_RDONLY | O_CLOEXEC);
	bak_offset = 0;
      }
    else if (stat (path.c_str (), &st) == 0 && (st.st_ino != ino || st.st_dev != dev))
      {
	/*
	 * rotated: finish the old file through the open fd, then the new one. When
	 * it rotated twice since the last cycle, <file>.bak is a file never read:
	 * read it too. A third rotation within one cycle loses a file; that needs
	 * an error_log_size near its minimum and a burst of entries.
	 */
	dev_t old_dev = dev;
	ino_t old_ino = ino;
	struct stat bst;
	size_t all = (size_t) -1;

	if (bak_fd < 0)
	  {
	    read_fd (fd, offset, all, eof);
	    finish_partial ();
	    string bak = path + ".bak";
	    if (stat (bak.c_str (), &bst) == 0 && (bst.st_ino != old_ino || bst.st_dev != old_dev))
	      {
		int bfd = open (bak.c_str (), O_RDONLY | O_CLOEXEC);
		if (bfd >= 0)
		  {
		    off_t boff = 0;
		    all = (size_t) -1;
		    read_fd (bfd, boff, all, eof);
		    finish_partial ();
		    close (bfd);
		  }
	      }
	  }
	else
	  {
	    /*
	     * rotated while still reading the old .bak (first read): the engine
	     * removed that .bak, but it is open: read the rest of it now. The old
	     * file, still open, is the new .bak: it is read next.
	     */
	    size_t rest = (size_t) -1;
	    read_fd (bak_fd, bak_offset, rest, eof);
	    finish_partial ();
	    close_bak ();
	    bak_fd = fd;
	    bak_offset = offset;
	    fd = -1;
	  }
	rotations++;
	int keep_bak = bak_fd;
	bak_fd = -1;
	if (!open_path (path))
	  {
	    if (keep_bak >= 0)
	      {
		close (keep_bak);
	      }
	    return false;
	  }
	bak_fd = keep_bak;
      }

    if (bak_fd >= 0)
      {
	if (!read_fd (bak_fd, bak_offset, budget, eof))
	  {
	    return false;
	  }
	if (!eof)
	  {
	    return true;	/* still in the .bak: the budget is used up */
	  }
	finish_partial ();
	close_bak ();
      }
    if (fstat (fd, &st) == 0 && st.st_size < offset)
      {
	offset = 0;		/* truncated */
	partial.clear ();
      }
    if (!read_fd (fd, offset, budget, eof))
      {
	return false;
      }
    if (eof)
      {
	caught_up = true;
      }
    return true;
  }
};

static map<string, lockevent_file> g_lockevents;
static bool
collect_lockevents (prom_writer &w)
{
  const string suffix = "_latest.event";
  map<string, string> sources;	/* db -> the file, or the <db>_latest.event link, to follow */
  set<string> dirs;
  set<string> found;
  bool ok = true;
  bool any_dir = false;

  /* <db>_latest.event in the server log directory: $CUBRID/log/server for every server (envvar_logdir_file ()) */
  dirs.insert (string (sco.szCubrid) + "/log/server");
  for (set<string>::iterator d = dirs.begin (); d != dirs.end (); ++d)
    {
      DIR *dp = opendir (d->c_str ());
      struct dirent *de;

      if (dp == NULL)
	{
	  continue;
	}
      any_dir = true;
      while ((de = readdir (dp)) != NULL)
	{
	  string n = de->d_name;
	  if (n.size () > suffix.size () && n.compare (n.size () - suffix.size (), suffix.size (), suffix) == 0)
	    {
	      string db = n.substr (0, n.size () - suffix.size ());
	      if (sources.count (db) == 0)
		{
		  sources[db] = *d + "/" + n;
		}
	    }
	}
      closedir (dp);
    }
  if (!any_dir && sources.empty ())
    {
      return false;
    }
  for (map<string, string>::iterator it = sources.begin (); it != sources.end (); ++it)
    {
      found.insert (it->first);
    }

  for (map<string, lockevent_file>::iterator it = g_lockevents.begin (); it != g_lockevents.end ();)
    {
      if (found.count (it->first) == 0)
	{
	  it->second.close_fd ();
	  g_lockevents.erase (it++);
	}
      else
	{
	  ++it;
	}
    }

  bool by_table = sco.iMetricsLockEventLabels & METRICS_LOCK_LABEL_TABLE;
  bool by_program = sco.iMetricsLockEventLabels & METRICS_LOCK_LABEL_PROGRAM;

  for (set<string>::iterator dbit = found.begin (); dbit != found.end (); ++dbit)
    {
      const string &db = *dbit;
      lockevent_file &f = g_lockevents[db];
      label_list lb = L ("db", db);

      if (!f.update (sources[db]))
	{
	  /* the link of a removed database, or no permission */
	  if (f.fd < 0)
	    {
	      g_lockevents.erase (db);
	      continue;
	    }
	  ok = false;
	}

      w.add ("cubrid_cms_metrics_lockevent_bytes_read_total", "counter",
	     "Bytes of the event log read by the lock event collector.", lb, f.bytes_read);
      w.add ("cubrid_cms_metrics_lockevent_rotations_total", "counter",
	     "Rotations of the event log (to .bak) the lock event collector followed.", lb, f.rotations);
      w.add ("cubrid_cms_metrics_lockevent_caught_up", "gauge",
	     "Whether the lock event collector has read the event log to its end once (else no cubrid_event_*).",
	     lb, f.caught_up ? 1 : 0);
      if (!f.caught_up)
	{
	  continue;	/* still reading the file of an earlier time: the counts are not complete */
	}

      const lockevent_parser &p = f.p;
      w.add ("cubrid_event_deadlocks_total", "counter",
	     "Deadlock victims since the server started, from the DEADLOCK entries of the event log.", lb, p.deadlocks);
      w.add ("cubrid_event_lock_timeouts_total", "counter",
	     "Lock timeouts since the server started, from the LOCK_TIMEOUT entries of the event log.", lb,
	     p.lock_timeouts);
      if (p.last_deadlock > 0)
	{
	  w.add ("cubrid_event_deadlock_last_timestamp_seconds", "gauge",
		 "When the last deadlock victim was chosen, in unix time.", lb, p.last_deadlock);
	}
      if (p.last_lock_timeout > 0)
	{
	  w.add ("cubrid_event_lock_timeout_last_timestamp_seconds", "gauge",
		 "When the last lock timeout happened, in unix time.", lb, p.last_lock_timeout);
	}
      if (by_table)
	{
	  for (map<string, double>::const_iterator t = p.by_table.begin (); t != p.by_table.end (); ++t)
	    {
	      w.add ("cubrid_event_deadlocks_by_table_total", "counter",
		     "Deadlock victims by the table of the lock the victim waited for (50 tables at most, then \"other\").",
		     L ("db", db, "table", t->first), t->second);
	    }
	}
      if (by_program)
	{
	  for (map<string, double>::const_iterator t = p.by_program.begin (); t != p.by_program.end (); ++t)
	    {
	      w.add ("cubrid_event_deadlocks_by_program_total", "counter",
		     "Deadlock victims by client program (broker name for CAS; 50 at most, then \"other\").",
		     L ("db", db, "program", t->first), t->second);
	    }
	}
    }
  return ok;
}
#endif

/* ------------------------------------------------------------------------- */
/* collector thread                                                           */
/* ------------------------------------------------------------------------- */

template <typename F>
static void
timed (const char *name, F f)
{
  double t0 = now_seconds ();
  bool ok = false;

  MUTEX_LOCK (g_snapshot_mutex);
  g_running_collector = name;
  g_running_since = t0;
  MUTEX_UNLOCK (g_snapshot_mutex);
  try
    {
      ok = f ();
    }
  catch (exception &e)
    {
      LOG_ERROR ("metrics: collector %s threw: %s", name, e.what ());
    }
  catch (...)
    {
      LOG_ERROR ("metrics: collector %s threw", name);
    }
  MUTEX_LOCK (g_snapshot_mutex);
  g_running_collector.clear ();
  MUTEX_UNLOCK (g_snapshot_mutex);
  collector_stat &s = g_collector_stats[name];
  s.duration = now_seconds () - t0;
  s.success = ok ? 1 : 0;
  if (!ok)
    {
      s.errors++;
    }
}

static void
collect_once (void)
{
  prom_writer w, cw;
  vector<active_db> actives;
  double t0 = now_seconds ();
  string body;

#if !defined (WINDOWS)
  if (sco.iMetricsHost == TRUE)
    {
      timed ("host", [&]()
      {
	return collect_host (w);
      });
    }
#endif
  /* always: the other database collectors run on its list of active databases */
  timed ("database", [&]()
  {
    return collect_databases (w, actives);
  });
#if !defined (WINDOWS)
  if (sco.iMetricsStatdump == TRUE)
    {
      timed ("statdump", [&]()
      {
	return collect_statdump (w, actives);
      });
    }
#endif
  if (sco.iMetricsTransactions == TRUE)
    {
      timed ("transaction", [&]()
      {
	return collect_transactions (w, actives);
      });
    }
  if (sco.iMetricsBroker == TRUE)
    {
      timed ("broker", [&]()
      {
	return collect_brokers (w);
      });
    }
#if !defined (WINDOWS)
  if (sco.iMetricsHa == TRUE)
    {
      timed ("ha", [&]()
      {
	return collect_ha (w, actives);
      });
    }
  if (sco.iMetricsLockEvents == TRUE)
    {
      timed ("lockevent", [&]()
      {
	return collect_lockevents (w);
      });
    }
#endif

  /*
   * the volume and plandump outputs are kept between their runs: collect them
   * again when a database in them is no longer active, so that a database
   * that went down does not keep its last values
   */
  set<string> active_names;
  for (size_t i = 0; i < actives.size (); i++)
    {
      active_names.insert (actives[i].name);
    }
  bool space_gone = false, plandump_gone = false;
  for (set<string>::iterator it = g_space_dbs.begin (); it != g_space_dbs.end (); ++it)
    {
      space_gone = space_gone || active_names.count (*it) == 0;
    }
  for (set<string>::iterator it = g_plandump_dbs.begin (); it != g_plandump_dbs.end (); ++it)
    {
      plandump_gone = plandump_gone || active_names.count (*it) == 0;
    }

  if (sco.iMetricsSpace == TRUE && (g_space_time == 0 || g_cycles - g_space_cycle >= g_space_every || space_gone))
    {
      timed ("space", [&]()
      {
	prom_writer sw;
	bool ok = collect_space (sw, actives);
	g_space_cache = sw.render ();
	g_space_dbs = active_names;
	return ok;
      });
      g_space_time = t0;
      g_space_cycle = g_cycles;
    }
  /* the versions change only with an upgrade: collected at the interval of the volumes */
  if (g_version_cache.empty () || g_cycles - g_version_cycle >= g_space_every)
    {
      timed ("version", [&]()
      {
	prom_writer vw;
	bool ok = collect_version (vw);
	g_version_cache = vw.render ();
	return ok;
      });
      g_version_cycle = g_cycles;
    }
  if (sco.iMetricsPlandump == TRUE
      && (g_plandump_time == 0 || g_cycles - g_plandump_cycle >= g_plandump_every || plandump_gone))
    {
      timed ("plandump", [&]()
      {
	prom_writer pw;
	bool ok = collect_plandump (pw, actives);
	g_plandump_cache = pw.render ();
	g_plandump_dbs = active_names;
	return ok;
      });
      g_plandump_time = t0;
      g_plandump_cycle = g_cycles;
    }

  g_cycles++;
  for (map<string, collector_stat>::iterator it = g_collector_stats.begin (); it != g_collector_stats.end (); ++it)
    {
      cw.add ("cubrid_cms_metrics_collector_duration_seconds", "gauge", "Time taken by the last run of the collector.",
	      L ("collector", it->first), it->second.duration);
      cw.add ("cubrid_cms_metrics_collector_success", "gauge", "Whether the last run of the collector succeeded.",
	      L ("collector", it->first), it->second.success);
      cw.add ("cubrid_cms_metrics_collector_errors_total", "counter", "Failed runs of the collector.",
	      L ("collector", it->first), (double) it->second.errors);
    }
  cw.add ("cubrid_cms_metrics_collect_duration_seconds", "gauge", "Time taken by the last collection cycle.",
	  now_seconds () - t0);
  cw.add ("cubrid_cms_metrics_collect_cycles_total", "counter", "Collection cycles run.", (double) g_cycles);
  if (sco.iMetricsSpace == TRUE)
    {
      cw.add ("cubrid_cms_metrics_space_last_collect_timestamp_seconds", "gauge",
	      "When the volume (space) metrics were last collected, in unix time.", g_space_time);
    }

  if (sco.iMetricsPlandump == TRUE)
    {
      cw.add ("cubrid_cms_metrics_plandump_last_collect_timestamp_seconds", "gauge",
	      "When the plandump metrics were last collected, in unix time.", g_plandump_time);
    }

  body = w.render () + g_version_cache + g_space_cache + g_plandump_cache + cw.render ();

  MUTEX_LOCK (g_snapshot_mutex);
  g_snapshot.swap (body);
  g_snapshot_time = now_seconds ();
  MUTEX_UNLOCK (g_snapshot_mutex);
}

static THREAD_FUNC
metrics_collector_thread (void *arg)
{
  /* let the servers come up before the first collection, as start_monitor_stat_cb does */
  SLEEP_SEC (2);

  for (;;)
    {
      double t0 = now_seconds ();

      collect_once ();

      double spent = now_seconds () - t0;
      int wait = sco.iMetricsInterval - (int) spent;
      if (spent > sco.iMetricsInterval)
	{
	  metrics_warn ("collection time", "a collection took %.1f s, longer than cms_metrics_interval (%d s)", spent,
			sco.iMetricsInterval);
	}
      else
	{
	  metrics_ok ("collection time");
	}
      SLEEP_SEC (wait > 1 ? wait : 1);
    }

#if defined (WINDOWS)
  return;
#else
  return NULL;
#endif
}

/*
 * cycles_of () - the number of collection cycles for an interval of another
 * collector: it runs every so many cycles of cms_metrics_interval, so an
 * interval shorter than cms_metrics_interval or not a multiple of it is
 * rounded up to one, and the interval is set to what it runs at.
 */
static int
cycles_of (const char *name, int *interval)
{
  int cycles = (*interval + sco.iMetricsInterval - 1) / sco.iMetricsInterval;

  if (cycles < 1)
    {
      cycles = 1;
    }
  if (cycles * sco.iMetricsInterval != *interval)
    {
      LOG_WARN ("metrics: %s %d s is not a multiple of cms_metrics_interval (%d s); using %d s", name, *interval,
		sco.iMetricsInterval, cycles * sco.iMetricsInterval);
      *interval = cycles * sco.iMetricsInterval;
    }
  return cycles;
}

int
cm_metrics_start (void)
{
  T_THREAD tid;

  if (g_started)
    {
      return 0;
    }
  MUTEX_INIT (g_snapshot_mutex);
  g_space_every = cycles_of ("cms_metrics_space_interval", &sco.iMetricsSpaceInterval);
  g_plandump_every = cycles_of ("cms_metrics_plandump_interval", &sco.iMetricsPlandumpInterval);
  g_start_time = now_seconds ();
  g_started = true;
  THREAD_BEGIN (tid, metrics_collector_thread, NULL);
  string off;
  const struct
  {
    const char *name;
    int on;
  } groups[] =
  {
    {"host", sco.iMetricsHost}, {"space", sco.iMetricsSpace}, {"statdump", sco.iMetricsStatdump},
    {"statdump_watch", sco.iMetricsStatdumpWatch}, {"statdump_raw", sco.iMetricsStatdumpRaw},
    {"transactions", sco.iMetricsTransactions}, {"lock_events", sco.iMetricsLockEvents},
    {"plandump", sco.iMetricsPlandump}, {"ha", sco.iMetricsHa}, {"broker", sco.iMetricsBroker},
    {"cas", sco.iMetricsCas}
  };
  for (size_t i = 0; i < sizeof (groups) / sizeof (groups[0]); i++)
    {
      if (groups[i].on != TRUE)
	{
	  off += (off.empty () ? "" : ",") + string (groups[i].name);
	}
    }
  LOG_INFO ("metrics: /metrics enabled (interval %d s, space interval %d s, plandump interval %d s, off: %s, auth %s)",
	    sco.iMetricsInterval, sco.iMetricsSpaceInterval, sco.iMetricsPlandumpInterval,
	    off.empty () ? "none" : off.c_str (), sco.iMetricsAuth ? "BASIC" : "NONE");
  return 0;
}

/* ------------------------------------------------------------------------- */
/* HTTP handler                                                               */
/* ------------------------------------------------------------------------- */

/*
 * check_basic_auth () - "Authorization: Basic base64(user:password)" against
 * the users of cm.pass, the same check as the login task.
 */
static bool
check_basic_auth (struct evhttp_request *req)
{
  const char *h = evhttp_find_header (evhttp_request_get_input_headers (req), "Authorization");
  const char *p;
  unsigned char decoded[512];
  int len, pad = 0;
  if (h == NULL || strncasecmp (h, "Basic ", 6) != 0)
    {
      return false;
    }
  p = h + 6;
  while (*p == ' ')
    {
      p++;
    }
  len = (int) strlen (p);
  if (len == 0 || len % 4 != 0 || len / 4 * 3 >= (int) sizeof (decoded))
    {
      return false;
    }
  int dlen = EVP_DecodeBlock (decoded, (const unsigned char *) p, len);
  if (dlen < 0)
    {
      return false;
    }
  if (p[len - 1] == '=')
    {
      pad++;
    }
  if (p[len - 2] == '=')
    {
      pad++;
    }
  dlen -= pad;
  decoded[dlen] = '\0';

  string cred ((const char *) decoded, dlen);
  size_t colon = cred.find (':');
  if (colon == string::npos)
    {
      return false;
    }
  string user = cred.substr (0, colon);
  string pass = cred.substr (colon + 1);

  return metrics_check_user (user, pass);
}

void
cub_metrics_request_handler (struct evhttp_request *req, void *arg)
{
  struct evkeyvalq *out_headers = evhttp_request_get_output_headers (req);
  enum evhttp_cmd_type cmd = evhttp_request_get_command (req);
  struct evbuffer *evb;
  string body;
  double snap_time, now, running_since;
  long long scrapes, auth_failures;
  string running;

  if (cmd != EVHTTP_REQ_GET && cmd != EVHTTP_REQ_HEAD)
    {
      evhttp_add_header (out_headers, "Allow", "GET, HEAD");
      evhttp_send_reply (req, 405, "Method Not Allowed", NULL);
      return;
    }

  if (sco.iMetricsAuth && !check_basic_auth (req))
    {
      /* log the first failure, then at most one line a minute with the count */
      static double last_log = 0;
      static long long unlogged = 0;
      double t = now_seconds ();
      long long count = 0;

      MUTEX_LOCK (g_snapshot_mutex);
      g_auth_failures++;
      unlogged++;
      if (t - last_log >= 60)
	{
	  count = unlogged;
	  unlogged = 0;
	  last_log = t;
	}
      MUTEX_UNLOCK (g_snapshot_mutex);
      if (count > 0)
	{
	  LOG_WARN ("metrics: %lld unauthorized request(s), the last from %s", count,
		    req->remote_host ? req->remote_host : "-");
	}
      evhttp_add_header (out_headers, "WWW-Authenticate", "Basic realm=\"CUBRID Manager Server metrics\"");
      evhttp_send_reply (req, 401, "Unauthorized", NULL);
      return;
    }

  MUTEX_LOCK (g_snapshot_mutex);
  body = g_snapshot;
  snap_time = g_snapshot_time;
  scrapes = ++g_scrapes;
  auth_failures = g_auth_failures;
  running = g_running_collector;
  running_since = g_running_since;
  MUTEX_UNLOCK (g_snapshot_mutex);

  now = now_seconds ();
  prom_writer w;
  label_list info = L ("version", METRICS_STR (BUILD_NUMBER));
  char engine[128];
  snprintf (engine, sizeof (engine), "%d.%d", cubrid_version_major, cubrid_version_minor);
  info.push_back (make_pair (string ("engine_version"), string (engine)));
  info.push_back (make_pair (string ("engine_build"), string (cubrid_version_build)));
  w.add ("cubrid_cms_up", "gauge", "Whether the CUBRID Manager Server answers (always 1).", 1);
  w.add ("cubrid_cms_info", "gauge", "CUBRID Manager Server and engine versions (always 1).", info, 1);
  w.add ("cubrid_cms_start_time_seconds", "gauge", "When the metrics module of cub_manager started, in unix time.",
	 g_start_time);
  w.add ("cubrid_cms_metrics_scrapes_total", "counter", "Requests served by /metrics.", (double) scrapes);
  w.add ("cubrid_cms_metrics_auth_failures_total", "counter", "Requests to /metrics refused for authentication.",
	 (double) auth_failures);
  w.add ("cubrid_cms_metrics_interval_seconds", "gauge", "cms_metrics_interval.", sco.iMetricsInterval);
  w.add ("cubrid_cms_metrics_snapshot_ready", "gauge", "Whether a collection has completed since the start.",
	 snap_time > 0 ? 1 : 0);
  /*
   * A utility the tasks run has no timeout: when a server hangs, the collector
   * thread waits with it. A snapshot older than METRICS_STALE_CYCLES intervals
   * is then not served as current values: only the cubrid_cms_* metrics go out,
   * with cubrid_cms_metrics_snapshot_stale 1 and the collector that is stuck.
   */
  double stale_after = (double) sco.iMetricsInterval * METRICS_STALE_CYCLES;
  bool stale = false;
  if (stale_after < METRICS_STALE_MIN_SECONDS)
    {
      stale_after = METRICS_STALE_MIN_SECONDS;
    }
  if (snap_time > 0)
    {
      stale = now - snap_time > stale_after;
      w.add ("cubrid_cms_metrics_snapshot_age_seconds", "gauge", "Age of the served snapshot.", now - snap_time);
      w.add ("cubrid_cms_metrics_last_collect_timestamp_seconds", "gauge", "When the snapshot was made, in unix time.",
	     snap_time);
      w.add ("cubrid_cms_metrics_snapshot_stale", "gauge",
	     "Whether the snapshot is too old to serve (collection stuck); then only cubrid_cms_* metrics are served.",
	     stale ? 1 : 0);
    }
  if (!running.empty ())
    {
      w.add ("cubrid_cms_metrics_collector_running_seconds", "gauge",
	     "How long the collector the collection thread is in has been running.", L ("collector", running),
	     now - running_since);
    }
  if (stale)
    {
      body.clear ();
    }
  body = w.render () + body;

  evhttp_add_header (out_headers, "Content-Type", METRICS_CONTENT_TYPE);
  evhttp_add_header (out_headers, "Cache-Control", "no-store");
  evb = evbuffer_new ();
  if (evb == NULL)
    {
      evhttp_send_reply (req, 500, "Internal Server Error", NULL);
      return;
    }
  evbuffer_add (evb, body.data (), body.size ());
  evhttp_send_reply (req, HTTP_OK, "OK", evb);
  evbuffer_free (evb);
}
