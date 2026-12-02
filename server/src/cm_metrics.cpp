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
 *   host       /proc/stat, /proc/meminfo, /proc/loadavg, /proc/uptime, statvfs
 *   database   ts_startinfo, cms_get_db_proc_stat_all, /proc/<pid>/...
 *   statdump   a `cub_admin statdump -c -i 5 <db>` watcher per active database
 *   space      ts_dbspaceinfo (cubrid spacedb) every cms_metrics_space_interval
 *   broker     cm_get_broker_info, cm_get_cas_info (broker shared memory)
 *   ha         cub_commdb -N/-L (heartbeat nodes and processes), cub_admin applyinfo
 *   lockevent  the .event file the server has open (/proc/<pid>/fd), else
 *              $CUBRID/log/server/<db>_latest.event (DEADLOCK / LOCK_TIMEOUT entries)
 */

#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
#include <time.h>
#include <math.h>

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
#include <poll.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/time.h>
#include <sys/statvfs.h>
#include <sys/stat.h>
#include <dirent.h>
#if defined (__linux__)
#include <sys/prctl.h>
#endif
#endif

#include "json/json.h"
#include "cm_log.h"
#include "cm_porting.h"
#include "cm_config.h"
#include "cm_stat.h"
#include "cm_dep.h"
#include "cm_server_util.h"
#include "cm_job_task.h"
#include "cm_cmd_exec.h"
#include "cm_user.h"
#include "cm_text_encryption.h"
#include "cm_metrics.h"

using namespace std;

/* defined in cm_server_interface.cpp */
int json_to_nv (Json::Value &root, const char *name, nvplist *nv);
int nv_to_json (nvplist *ref, char *value, int &index, Json::Value &root);

#define METRICS_CONTENT_TYPE "text/plain; version=0.0.4; charset=utf-8"
#define METRICS_CMD_OUTPUT_MAX (4 * 1024 * 1024)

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

/* ------------------------------------------------------------------------- */
/* helpers                                                                    */
/* ------------------------------------------------------------------------- */

/*
 * call_task () - run a CMS task (T_TASK_FUNC) with a JSON request and convert
 * its nvplist response to JSON, as cm_mon_stat.cpp does.
 */
static bool
call_task (Json::Value &req, Json::Value &res, T_TASK_FUNC func, string &errmsg)
{
  bool ret = false;
  nvplist *cli_request = nv_create (5, NULL, "\n", ":", "\n");
  nvplist *cli_response = nv_create (5, NULL, "\n", ":", "\n");

  if (cli_request == NULL || cli_response == NULL)
    {
      nv_destroy (cli_request);
      nv_destroy (cli_response);
      return false;
    }

  try
    {
      int index = 0;
      char dbmt_error[DBMT_ERROR_MSG_SIZE];
      dbmt_error[0] = '\0';

      json_to_nv (req, NULL, cli_request);
      int retval = (*func) (cli_request, cli_response, dbmt_error);
      nv_to_json (cli_response, NULL, index, res);
      res["retval"] = retval;
      errmsg = dbmt_error;
      ret = (retval == 1 || retval == ERR_NO_ERROR);
    }
  catch (exception &)
    {
      ret = false;
    }
  nv_destroy (cli_request);
  nv_destroy (cli_response);
  return ret;
}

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
/*
 * spawn_child () - start argv[0] (no shell) with its stdout on a non-blocking
 * pipe; stdin and stderr go to /dev/null. Returns the pid, or -1.
 *
 * On Linux the child gets SIGTERM when cub_manager exits, however it exits
 * (PR_SET_PDEATHSIG), so that no watcher outlives it: the CUBRID utilities
 * ignore SIGPIPE and would keep running, and keep the database connection,
 * after the reader of their output is gone.
 */
static pid_t
spawn_child (const vector<string> &args, int &out_fd)
{
  int pipefd[2];
  vector<char *> argv;
  pid_t pid;
  pid_t parent = getpid ();

  out_fd = -1;
  for (size_t i = 0; i < args.size (); i++)
    {
      argv.push_back (const_cast<char *> (args[i].c_str ()));
    }
  argv.push_back (NULL);

  if (pipe (pipefd) < 0)
    {
      return -1;
    }

  pid = fork ();
  if (pid < 0)
    {
      close (pipefd[0]);
      close (pipefd[1]);
      return -1;
    }

  if (pid == 0)
    {
      /* child: only async-signal-safe calls until execv () */
      int devnull = open ("/dev/null", O_RDWR);
      dup2 (pipefd[1], STDOUT_FILENO);
      if (devnull >= 0)
	{
	  dup2 (devnull, STDIN_FILENO);
	  dup2 (devnull, STDERR_FILENO);
	}
      for (int fd = 3; fd < 1024; fd++)
	{
	  close (fd);
	}
      signal (SIGPIPE, SIG_DFL);
#if defined (__linux__)
      prctl (PR_SET_PDEATHSIG, SIGTERM);
      if (getppid () != parent)
	{
	  _exit (1);		/* cub_manager exited before prctl () */
	}
#endif
      execv (argv[0], &argv[0]);
      _exit (127);
    }

  close (pipefd[1]);
  fcntl (pipefd[0], F_SETFL, fcntl (pipefd[0], F_GETFL, 0) | O_NONBLOCK);
  fcntl (pipefd[0], F_SETFD, FD_CLOEXEC);
  out_fd = pipefd[0];
  return pid;
}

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

#if !defined (WINDOWS)
/* pid of the server of each running database, from the last database collection */
static map<string, int> g_db_server_pids;
#endif

struct active_db
{
  string name;
  string target;   /* name passed to the utilities: dbname, or dbname@host for HA */
  int ha_mode;
};

static bool
collect_databases (prom_writer &w, vector<active_db> &actives)
{
  Json::Value req, res;
  string errmsg;
  set<string> active_set;

  actives.clear ();
  if (!call_task (req, res, ts_startinfo, errmsg))
    {
      LOG_WARN ("metrics: startinfo failed: %s", errmsg.c_str ());
      return false;
    }

  if (res.isMember ("activelist") && res["activelist"].size () > 0
      && res["activelist"][0u].isMember ("active"))
    {
      Json::Value &a = res["activelist"][0u]["active"];
      for (unsigned int i = 0; i < a.size (); i++)
	{
	  active_set.insert (a[i]["dbname"].asString ());
	}
    }

  int registered = 0;
  if (res.isMember ("dblist") && res["dblist"].size () > 0 && res["dblist"][0u].isMember ("dbs"))
    {
      Json::Value &d = res["dblist"][0u]["dbs"];
      for (unsigned int i = 0; i < d.size (); i++)
	{
	  string name = d[i]["dbname"].asString ();
	  bool up = active_set.count (name) > 0;

	  registered++;
	  w.add ("cubrid_db_up", "gauge", "Whether the database server is running (1) or not (0).",
		 L ("db", name), up ? 1 : 0);
	  if (up && is_safe_name (name))
	    {
	      active_db adb;
	      char namebuf[DB_NAME_LEN + MAXHOSTNAMELEN];
	      strcpy_limit (namebuf, name.c_str (), sizeof (namebuf));

	      adb.name = name;
	      adb.ha_mode = 0;
	      cms_database_mode (namebuf, &adb.ha_mode);
	      if (adb.ha_mode != 0)
		{
		  char at_host[DB_NAME_LEN + MAXHOSTNAMELEN];
		  append_host_to_dbname (at_host, name.c_str (), sizeof (at_host));
		  adb.target = at_host;
		}
	      else
		{
		  adb.target = name;
		}
	      actives.push_back (adb);
	      w.add ("cubrid_db_ha_mode", "gauge", "Whether the database runs in HA mode (1) or not (0).",
		     L ("db", name), adb.ha_mode);
	    }
	}
    }
  w.add ("cubrid_databases", "gauge", "Number of databases by state.", L ("state", "registered"), registered);
  w.add ("cubrid_databases", "gauge", "Number of databases by state.", L ("state", "active"), (double) actives.size ());

#if !defined (WINDOWS)
  /* server processes */
  T_CM_ERROR err;
  memset (&err, 0, sizeof (err));
  T_CM_DB_PROC_STAT_ALL *all = cms_get_db_proc_stat_all (&err);
  g_db_server_pids.clear ();
  if (all != NULL)
    {
      double tck = (double) sysconf (_SC_CLK_TCK);
      double page = (double) sysconf (_SC_PAGESIZE);
      double btime = 0;
      string content;

      if (tck <= 0)
	{
	  tck = 100;
	}
      if (read_file ("/proc/stat", content))
	{
	  size_t p = content.find ("\nbtime ");
	  if (p != string::npos)
	    {
	      btime = atof (content.c_str () + p + 7);
	    }
	}

      for (int i = 0; i < all->num_stat; i++)
	{
	  T_CM_DB_PROC_STAT *s = &all->db_stats[i];
	  int pid = s->stat.pid;
	  string db = s->name;
	  string base = "/proc/" + itos (pid);

	  if (pid <= 0)
	    {
	      continue;
	    }
	  w.add ("cubrid_db_server_pid", "gauge", "Process id of the database server.", L ("db", db), pid);
	  g_db_server_pids[db] = pid;

	  if (read_file (base + "/stat", content))
	    {
	      /* the fields after "(comm)": state is field 3; utime 14, stime 15, num_threads 20, starttime 22 */
	      size_t rp = content.rfind (')');
	      if (rp != string::npos)
		{
		  istringstream ls (content.substr (rp + 2));
		  vector<string> f;
		  string tok;
		  while (ls >> tok)
		    {
		      f.push_back (tok);
		    }
		  if (f.size () > 19)
		    {
		      w.add ("cubrid_db_server_cpu_seconds_total", "counter", "CPU time used by the database server process.",
			     L ("db", db, "mode", "user"), atof (f[11].c_str ()) / tck);
		      w.add ("cubrid_db_server_cpu_seconds_total", "counter", "CPU time used by the database server process.",
			     L ("db", db, "mode", "system"), atof (f[12].c_str ()) / tck);
		      w.add ("cubrid_db_server_threads", "gauge", "Number of threads of the database server process.",
			     L ("db", db), atof (f[17].c_str ()));
		      if (btime > 0)
			{
			  w.add ("cubrid_db_server_start_time_seconds", "gauge",
				 "Start time of the database server process, in unix time.", L ("db", db),
				 btime + atof (f[19].c_str ()) / tck);
			}
		    }
		}
	    }
	  if (read_file (base + "/statm", content))
	    {
	      double vsize = 0, rss = 0;
	      if (sscanf (content.c_str (), "%lf %lf", &vsize, &rss) == 2)
		{
		  w.add ("cubrid_db_server_resident_memory_bytes", "gauge",
			 "Resident memory size of the database server process.", L ("db", db), rss * page);
		  w.add ("cubrid_db_server_virtual_memory_bytes", "gauge",
			 "Virtual memory size of the database server process.", L ("db", db), vsize * page);
		}
	    }
	  DIR *dir = opendir ((base + "/fd").c_str ());
	  if (dir != NULL)
	    {
	      int nfd = 0;
	      struct dirent *de;
	      while ((de = readdir (dir)) != NULL)
		{
		  if (de->d_name[0] != '.')
		    {
		      nfd++;
		    }
		}
	      closedir (dir);
	      w.add ("cubrid_db_server_open_fds", "gauge", "Number of open file descriptors of the database server process.",
		     L ("db", db), nfd);
	    }
	}
      cms_db_proc_stat_all_free (all);
    }
#endif
  return true;
}

/* ------------------------------------------------------------------------- */
/* collector: statdump                                                        */
/* ------------------------------------------------------------------------- */

/*
 * Well-known statdump items exposed under their own metric names. Every item
 * (these included) is also exposed as cubrid_db_statdump{db,stat}.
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
  { "Num_tran_commits", "cubrid_db_transactions_total", "counter", "Transactions ended, by result.", "result", "commit", 1 },
  { "Num_tran_rollbacks", "cubrid_db_transactions_total", "counter", "Transactions ended, by result.", "result", "rollback", 1 },
  { "Num_tran_savepoints", "cubrid_db_savepoints_total", "counter", "Savepoints taken.", NULL, NULL, 1 },
  { "Num_tran_interrupts", "cubrid_db_transaction_interrupts_total", "counter", "Interrupted transactions.", NULL, NULL, 1 },

  { "Num_query_selects", "cubrid_db_queries_total", "counter", "Queries executed, by type.", "type", "select", 1 },
  { "Num_query_inserts", "cubrid_db_queries_total", "counter", "Queries executed, by type.", "type", "insert", 1 },
  { "Num_query_updates", "cubrid_db_queries_total", "counter", "Queries executed, by type.", "type", "update", 1 },
  { "Num_query_deletes", "cubrid_db_queries_total", "counter", "Queries executed, by type.", "type", "delete", 1 },
  { "Num_query_sscans", "cubrid_db_query_scans_total", "counter", "Scans started, by kind.", "scan", "sequential", 1 },
  { "Num_query_iscans", "cubrid_db_query_scans_total", "counter", "Scans started, by kind.", "scan", "index", 1 },
  { "Num_query_lscans", "cubrid_db_query_scans_total", "counter", "Scans started, by kind.", "scan", "list", 1 },
  { "Num_query_nljoins", "cubrid_db_query_joins_total", "counter", "Joins executed, by kind.", "join", "nested_loop", 1 },
  { "Num_query_mjoins", "cubrid_db_query_joins_total", "counter", "Joins executed, by kind.", "join", "merge", 1 },
  { "Num_query_holdable_cursors", "cubrid_db_holdable_cursors", "gauge", "Holdable cursors.", NULL, NULL, 1 },

  { "Num_data_page_fetches", "cubrid_db_page_fetches_total", "counter", "Data page fetches (logical reads).", NULL, NULL, 1 },
  { "Num_data_page_dirties", "cubrid_db_page_dirties_total", "counter", "Data pages dirtied.", NULL, NULL, 1 },
  { "Num_data_page_ioreads", "cubrid_db_page_io_total", "counter", "Data page physical I/O, by operation.", "op", "read", 1 },
  { "Num_data_page_iowrites", "cubrid_db_page_io_total", "counter", "Data page physical I/O, by operation.", "op", "write", 1 },
  { "Data_page_buffer_hit_ratio", "cubrid_db_page_buffer_hit_ratio", "gauge", "Data page buffer hit ratio (0..1).", NULL, NULL, 0.01 },

  { "Num_file_ioreads", "cubrid_db_file_io_total", "counter", "File I/O, by operation.", "op", "read", 1 },
  { "Num_file_iowrites", "cubrid_db_file_io_total", "counter", "File I/O, by operation.", "op", "write", 1 },
  { "Num_file_iosynches", "cubrid_db_file_io_total", "counter", "File I/O, by operation.", "op", "sync", 1 },
  { "Num_file_page_allocs", "cubrid_db_file_pages_total", "counter", "File pages allocated or deallocated.", "op", "alloc", 1 },
  { "Num_file_page_deallocs", "cubrid_db_file_pages_total", "counter", "File pages allocated or deallocated.", "op", "dealloc", 1 },

  { "Num_log_page_fetches", "cubrid_db_log_page_fetches_total", "counter", "Log page fetches.", NULL, NULL, 1 },
  { "Num_log_page_ioreads", "cubrid_db_log_page_io_total", "counter", "Log page physical I/O, by operation.", "op", "read", 1 },
  { "Num_log_page_iowrites", "cubrid_db_log_page_io_total", "counter", "Log page physical I/O, by operation.", "op", "write", 1 },
  { "Num_log_append_records", "cubrid_db_log_append_records_total", "counter", "Log records appended.", NULL, NULL, 1 },
  { "Num_log_archives", "cubrid_db_log_archives_total", "counter", "Log archives created.", NULL, NULL, 1 },
  { "Num_log_start_checkpoints", "cubrid_db_checkpoints_total", "counter", "Checkpoints started.", NULL, NULL, 1 },
  { "Num_log_wals", "cubrid_db_log_wals_total", "counter", "Log flushes forced by write-ahead logging.", NULL, NULL, 1 },

  { "Num_page_locks_acquired", "cubrid_db_locks_acquired_total", "counter", "Locks acquired, by target.", "target", "page", 1 },
  { "Num_object_locks_acquired", "cubrid_db_locks_acquired_total", "counter", "Locks acquired, by target.", "target", "object", 1 },
  { "Num_page_locks_converted", "cubrid_db_locks_converted_total", "counter", "Locks converted, by target.", "target", "page", 1 },
  { "Num_object_locks_converted", "cubrid_db_locks_converted_total", "counter", "Locks converted, by target.", "target", "object", 1 },
  { "Num_page_locks_re-requested", "cubrid_db_locks_rerequested_total", "counter", "Locks re-requested, by target.", "target", "page", 1 },
  { "Num_object_locks_re-requested", "cubrid_db_locks_rerequested_total", "counter", "Locks re-requested, by target.", "target", "object", 1 },
  { "Num_page_locks_waits", "cubrid_db_lock_waits_total", "counter", "Lock requests that had to wait, by target.", "target", "page", 1 },
  { "Num_object_locks_waits", "cubrid_db_lock_waits_total", "counter", "Lock requests that had to wait, by target.", "target", "object", 1 },
  { "Num_object_locks_time_waited_usec", "cubrid_db_lock_wait_seconds_total", "counter", "Time spent waiting for object locks.", NULL, NULL, 1e-6 },
  { "Num_lock_deadlocks", "cubrid_db_deadlocks_total", "counter", "Deadlocks detected.", NULL, NULL, 1 },
  { "Num_deadlocks", "cubrid_db_deadlocks_total", "counter", "Deadlocks detected.", NULL, NULL, 1 },

  { "Num_btree_inserts", "cubrid_db_btree_ops_total", "counter", "B-tree operations, by kind.", "op", "insert", 1 },
  { "Num_btree_deletes", "cubrid_db_btree_ops_total", "counter", "B-tree operations, by kind.", "op", "delete", 1 },
  { "Num_btree_updates", "cubrid_db_btree_ops_total", "counter", "B-tree operations, by kind.", "op", "update", 1 },
  { "Num_btree_splits", "cubrid_db_btree_ops_total", "counter", "B-tree operations, by kind.", "op", "split", 1 },
  { "Num_btree_merges", "cubrid_db_btree_ops_total", "counter", "B-tree operations, by kind.", "op", "merge", 1 },
  { "Num_btree_covered", "cubrid_db_btree_ops_total", "counter", "B-tree operations, by kind.", "op", "covered", 1 },
  { "Num_btree_noncovered", "cubrid_db_btree_ops_total", "counter", "B-tree operations, by kind.", "op", "noncovered", 1 },

  { "Num_sort_io_pages", "cubrid_db_sort_pages_total", "counter", "Sort pages, by kind.", "kind", "io", 1 },
  { "Num_sort_data_pages", "cubrid_db_sort_pages_total", "counter", "Sort pages, by kind.", "kind", "data", 1 },
  { "Num_network_requests", "cubrid_db_network_requests_total", "counter", "Client requests received by the server.", NULL, NULL, 1 },

  { "Num_plan_cache_lookup", "cubrid_db_plan_cache_total", "counter", "Query plan cache events.", "event", "lookup", 1 },
  { "Num_plan_cache_hit", "cubrid_db_plan_cache_total", "counter", "Query plan cache events.", "event", "hit", 1 },
  { "Num_plan_cache_miss", "cubrid_db_plan_cache_total", "counter", "Query plan cache events.", "event", "miss", 1 },
  { "Num_plan_cache_add", "cubrid_db_plan_cache_total", "counter", "Query plan cache events.", "event", "add", 1 },
  { "Num_plan_cache_full", "cubrid_db_plan_cache_total", "counter", "Query plan cache events.", "event", "full", 1 },
  { "Num_plan_cache_delete", "cubrid_db_plan_cache_total", "counter", "Query plan cache events.", "event", "delete", 1 },
  { "Num_plan_cache_entries", "cubrid_db_plan_cache_entries", "gauge", "Entries in the query plan cache.", NULL, NULL, 1 },

  { "Time_ha_replication_delay", "cubrid_db_ha_replication_delay_seconds", "gauge", "HA replication delay.", NULL, NULL, 1 },
  { "Num_prior_lsa_list_size", "cubrid_db_prior_lsa_list_size", "gauge", "Size of the prior LSA list.", NULL, NULL, 1 },
  { "Num_data_page_fixed", "cubrid_db_page_buffer_pages", "gauge", "Pages in the page buffer, by state.", "state", "fixed", 1 },
  { "Num_data_page_dirty", "cubrid_db_page_buffer_pages", "gauge", "Pages in the page buffer, by state.", "state", "dirty", 1 },
  { "Num_data_page_lru1", "cubrid_db_page_buffer_pages", "gauge", "Pages in the page buffer, by state.", "state", "lru1", 1 },
  { "Num_data_page_lru2", "cubrid_db_page_buffer_pages", "gauge", "Pages in the page buffer, by state.", "state", "lru2", 1 },
  { "Num_data_page_lru3", "cubrid_db_page_buffer_pages", "gauge", "Pages in the page buffer, by state.", "state", "lru3", 1 },
  { "Num_data_page_victim_candidate", "cubrid_db_page_buffer_pages", "gauge", "Pages in the page buffer, by state.", "state", "victim_candidate", 1 },
  { "Num_data_page_flushed", "cubrid_db_page_flushed_total", "counter", "Data pages flushed.", NULL, NULL, 1 },
  { "Num_data_page_read_ahead", "cubrid_db_page_read_ahead_total", "counter", "Data pages read ahead.", NULL, NULL, 1 },
  { "Num_query_hashjoins", "cubrid_db_query_joins_total", "counter", "Joins executed, by kind.", "join", "hash", 1 },
  { "Num_vacuum_log_pages_vacuumed", "cubrid_db_vacuum_log_pages_total", "counter", "Log pages processed by vacuum.", NULL, NULL, 1 },
  { "Num_vacuum_log_pages_to_vacuum", "cubrid_db_vacuum_log_pages_pending", "gauge", "Log pages waiting for vacuum.", NULL, NULL, 1 },
};

/*
 * parse_statdump () - collect "Name = value" lines of `cubrid statdump`.
 * Lines of the per-module tables (names with commas, headers) are skipped.
 */
static void
parse_statdump (const string &out, vector<pair<string, double> > &items)
{
  istringstream is (out);
  string line;
  set<string> seen;

  while (getline (is, line))
    {
      size_t eq = line.find ('=');
      if (eq == string::npos)
	{
	  continue;
	}
      string name = line.substr (0, eq);
      string val = line.substr (eq + 1);
      size_t b = name.find_first_not_of (" \t");
      size_t e = name.find_last_not_of (" \t");
      if (b == string::npos)
	{
	  continue;
	}
      name = name.substr (b, e - b + 1);

      bool good = isalpha ((unsigned char) name[0]) != 0;
      for (size_t i = 0; good && i < name.size (); i++)
	{
	  char c = name[i];
	  if (! (isalnum ((unsigned char) c) || c == '_' || c == '-'))
	    {
	      good = false;
	    }
	}
      if (!good || seen.count (name) > 0)
	{
	  continue;
	}

      char *endp = NULL;
      const char *vs = val.c_str ();
      while (*vs == ' ' || *vs == '\t')
	{
	  vs++;
	}
      double v = strtod (vs, &endp);
      if (endp == vs)
	{
	  continue;
	}
      while (*endp == ' ' || *endp == '\t' || *endp == '\r')
	{
	  endp++;
	}
      if (*endp != '\0')
	{
	  continue;
	}
      seen.insert (name);
      items.push_back (make_pair (name, v));
    }
}

#if !defined (WINDOWS)
/*
 * statdump watchers
 *
 * The server counts its global statistics only while a client watches them
 * (perfmon n_watchers > 0, or the hidden stats_on parameter), so a one-shot
 * `cubrid statdump` always reads zeros. For every active database a
 * `cubrid statdump -c -i STATDUMP_WATCH_INTERVAL <db>` child is kept running:
 * it keeps the statistics on and prints a cumulative block every interval.
 * The collector drains its pipe and parses the latest complete block.
 */
#define STATDUMP_WATCH_INTERVAL   5
#define STATDUMP_BLOCK_MARKER     "*** SERVER EXECUTION STATISTICS ***"
#define STATDUMP_RESTART_DELAY    30

struct statdump_watcher
{
  pid_t pid;
  int fd;
  string buf;			/* output not yet made into a block */
  string block;			/* the latest complete block */
  double block_time;		/* when block was completed */
  double last_data;		/* when output was last read */
  double started;
  double last_spawn;
  long long restarts;
  string target;

  statdump_watcher () : pid (-1), fd (-1), block_time (0), last_data (0), started (0), last_spawn (0), restarts (0) {}
};

static map<string, statdump_watcher> g_watchers;
/* databases whose statdump has a deadlock counter (engine with one): see collect_lockevents */
static set<string> g_engine_deadlock_dbs;

static void
watcher_stop (statdump_watcher &w)
{
  if (w.fd >= 0)
    {
      close (w.fd);
      w.fd = -1;
    }
  if (w.pid > 0)
    {
      int status;
      kill (w.pid, SIGTERM);
      for (int i = 0; i < 20 && waitpid (w.pid, &status, WNOHANG) == 0; i++)
	{
	  usleep (50 * 1000);
	}
      if (waitpid (w.pid, &status, WNOHANG) == 0)
	{
	  kill (w.pid, SIGKILL);
	  waitpid (w.pid, &status, 0);
	}
      w.pid = -1;
    }
  w.buf.clear ();
}

static bool
watcher_start (statdump_watcher &w, const string &target)
{
  vector<string> args;

  /*
   * Run cub_admin itself rather than the cubrid wrapper, which forks
   * cub_admin and would leave it behind when the wrapper is killed.
   */
  args.push_back (string (sco.szCubrid) + "/bin/cub_admin");
  args.push_back ("statdump");
  args.push_back ("-c");
  args.push_back ("-i");
  args.push_back (itos (STATDUMP_WATCH_INTERVAL));
  args.push_back (target);

  w.target = target;
  w.last_spawn = now_seconds ();
  w.pid = spawn_child (args, w.fd);
  if (w.pid < 0)
    {
      LOG_WARN ("metrics: cannot start cubrid statdump for %s: %s", target.c_str (), strerror (errno));
      return false;
    }
  w.started = w.last_data = w.last_spawn;
  w.buf.clear ();
  LOG_INFO ("metrics: statdump watcher of %s started (pid %d)", target.c_str (), (int) w.pid);
  return true;
}

/* read what the watcher printed; returns false when it has exited */
static bool
watcher_drain (statdump_watcher &w)
{
  bool alive = true;
  double quiet_until = 0;
  char buf[16384];

  if (w.fd < 0)
    {
      return false;
    }

  /*
   * Read until the child has been silent for 300 ms (it prints a block and
   * then sleeps), so that the last block read is complete. Give up after 3 s.
   */
  double deadline = now_seconds () + 3.0;
  for (;;)
    {
      ssize_t n = read (w.fd, buf, sizeof (buf));
      if (n > 0)
	{
	  w.buf.append (buf, n);
	  w.last_data = now_seconds ();
	  quiet_until = w.last_data + 0.3;
	  if (w.buf.size () > METRICS_CMD_OUTPUT_MAX)
	    {
	      w.buf.erase (0, w.buf.size () - METRICS_CMD_OUTPUT_MAX / 2);
	    }
	  continue;
	}
      if (n == 0)
	{
	  alive = false;	/* EOF: the child has exited */
	  break;
	}
      if (errno == EINTR)
	{
	  continue;
	}
      if (errno != EAGAIN && errno != EWOULDBLOCK)
	{
	  alive = false;
	  break;
	}
      double now = now_seconds ();
      if (now >= quiet_until || now >= deadline)
	{
	  break;
	}
      struct pollfd pfd;
      pfd.fd = w.fd;
      pfd.events = POLLIN;
      pfd.revents = 0;
      poll (&pfd, 1, (int) ((quiet_until - now) * 1000) + 1);
    }

  /* the text from the last marker on is the latest block */
  size_t last = w.buf.rfind (STATDUMP_BLOCK_MARKER);
  if (last != string::npos && quiet_until > 0)
    {
      w.block = w.buf.substr (last);
      w.block_time = w.last_data;
      w.buf.clear ();		/* the child was silent: nothing after this block yet */
    }
  return alive;
}

static bool
collect_statdump (prom_writer &w, const vector<active_db> &actives)
{
  bool ok = true;
  double now = now_seconds ();
  set<string> wanted;

  g_engine_deadlock_dbs.clear ();

  for (size_t i = 0; i < actives.size (); i++)
    {
      wanted.insert (actives[i].name);
    }

  /* stop the watchers of databases that are no longer active */
  for (map<string, statdump_watcher>::iterator it = g_watchers.begin (); it != g_watchers.end ();)
    {
      if (wanted.count (it->first) == 0)
	{
	  LOG_INFO ("metrics: statdump watcher of %s stopped (database not active)", it->first.c_str ());
	  watcher_stop (it->second);
	  g_watchers.erase (it++);
	}
      else
	{
	  ++it;
	}
    }

  for (size_t i = 0; i < actives.size (); i++)
    {
      const active_db &db = actives[i];
      statdump_watcher &sw = g_watchers[db.name];
      label_list lb = L ("db", db.name);

      if (sw.pid > 0 && sw.target != db.target)
	{
	  watcher_stop (sw);	/* switched to/from HA */
	}

      if (sw.pid > 0)
	{
	  bool alive = watcher_drain (sw);
	  bool stalled = now - sw.last_data > STATDUMP_WATCH_INTERVAL * 3 + sco.iMetricsCmdTimeout;
	  if (!alive || stalled)
	    {
	      LOG_WARN ("metrics: statdump watcher of %s %s; restarting", db.name.c_str (), alive ? "stalled" : "exited");
	      watcher_stop (sw);
	    }
	}
      if (sw.pid <= 0 && now - sw.last_spawn >= STATDUMP_RESTART_DELAY)
	{
	  if (sw.last_spawn > 0)
	    {
	      sw.restarts++;
	    }
	  watcher_start (sw, db.target);
	}

      w.add ("cubrid_db_statdump_watcher_up", "gauge", "Whether the cubrid statdump watcher of the database runs.", lb,
	     sw.pid > 0 ? 1 : 0);
      w.add ("cubrid_db_statdump_watcher_restarts_total", "counter", "Restarts of the cubrid statdump watcher.", lb,
	     (double) sw.restarts);

      vector<pair<string, double> > items;
      if (!sw.block.empty ())
	{
	  parse_statdump (sw.block, items);
	}
      if (items.empty ())
	{
	  /* no block yet: just started, or the watcher does not work */
	  w.add ("cubrid_db_statdump_success", "gauge", "Whether a statdump block of the database is available.", lb, 0);
	  if (sw.pid <= 0 || now - sw.started > STATDUMP_WATCH_INTERVAL * 3)
	    {
	      ok = false;
	    }
	  continue;
	}
      w.add ("cubrid_db_statdump_success", "gauge", "Whether a statdump block of the database is available.", lb, 1);
      w.add ("cubrid_db_statdump_age_seconds", "gauge", "Age of the statdump block exposed for the database.", lb,
	     now > sw.block_time ? now - sw.block_time : 0);
      w.add ("cubrid_db_statdump_watch_start_time_seconds", "gauge",
	     "When the statistics watch of the database started (counters only count while watched).", lb, sw.started);

      map<string, double> by_name (items.begin (), items.end ());
      set<string> done_metric_label;
      for (size_t k = 0; k < sizeof (statdump_map) / sizeof (statdump_map[0]); k++)
	{
	  map<string, double>::iterator it = by_name.find (statdump_map[k].stat);
	  if (it == by_name.end ())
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
	      continue;   /* aliases of the same item in different versions */
	    }
	  done_metric_label.insert (key);
	  if (strcmp (statdump_map[k].metric, "cubrid_db_deadlocks_total") == 0)
	    {
	      g_engine_deadlock_dbs.insert (db.name);
	    }
	  w.add (statdump_map[k].metric, statdump_map[k].type, statdump_map[k].help, ml,
		 it->second * statdump_map[k].scale);
	}

      for (size_t k = 0; k < items.size (); k++)
	{
	  w.add ("cubrid_db_statdump", "untyped",
		 "Every item of cubrid statdump -c, as printed (counters are cumulative while watched).",
		 L ("db", db.name, "stat", items[k].first), items[k].second);
	}
    }
  return ok;
}
#endif

/* ------------------------------------------------------------------------- */
/* collector: HA                                                              */
/* ------------------------------------------------------------------------- */

#if !defined (WINDOWS)
/*
 * run_command () - run args[0] (no shell) and capture its stdout, killing it
 * after timeout_sec. Returns the exit status, or -1 when it could not be run
 * or timed out.
 */
static int
run_command (const vector<string> &args, int timeout_sec, string &out)
{
  int fd, status = 0;
  bool timed_out = false;
  double deadline = now_seconds () + timeout_sec;
  pid_t pid = spawn_child (args, fd);

  out.clear ();
  if (pid < 0)
    {
      return -1;
    }

  for (;;)
    {
      char buf[8192];
      ssize_t n = read (fd, buf, sizeof (buf));
      if (n > 0)
	{
	  if (out.size () < METRICS_CMD_OUTPUT_MAX)
	    {
	      out.append (buf, n);
	    }
	  continue;
	}
      if (n == 0)
	{
	  break;
	}
      if (errno == EINTR)
	{
	  continue;
	}
      if (errno != EAGAIN && errno != EWOULDBLOCK)
	{
	  break;
	}
      double remain = deadline - now_seconds ();
      if (remain <= 0)
	{
	  timed_out = true;
	  break;
	}
      struct pollfd pfd;
      pfd.fd = fd;
      pfd.events = POLLIN;
      pfd.revents = 0;
      poll (&pfd, 1, (int) (remain * 1000) + 1);
    }
  close (fd);

  if (timed_out)
    {
      kill (pid, SIGKILL);
    }
  while (waitpid (pid, &status, 0) < 0 && errno == EINTR)
    {
      ;
    }
  if (timed_out)
    {
      return -1;
    }
  return WIFEXITED (status) ? WEXITSTATUS (status) : -1;
}

static string
trim (const string &s)
{
  size_t b = s.find_first_not_of (" \t\r\n");
  size_t e = s.find_last_not_of (" \t\r\n");
  return (b == string::npos) ? string () : s.substr (b, e - b + 1);
}

/* "<name> (<k1> <v1>, <k2> <v2>)" -> name, {k1: v1, k2: v2} */
static bool
parse_paren_line (const string &line, string &name, map<string, string> &kv)
{
  size_t lp = line.rfind ('(');
  size_t rp = line.rfind (')');
  if (lp == string::npos || rp == string::npos || rp < lp)
    {
      return false;
    }
  name = trim (line.substr (0, lp));
  kv.clear ();
  istringstream is (line.substr (lp + 1, rp - lp - 1));
  string item;
  while (getline (is, item, ','))
    {
      item = trim (item);
      size_t sp = item.rfind (' ');
      if (sp != string::npos)
	{
	  kv[trim (item.substr (0, sp))] = trim (item.substr (sp + 1));
	}
    }
  return true;
}

struct ha_copylog
{
  string db;
  string peer;
  string path;
};

/*
 * collect_applyinfo () - replication progress of one copied log:
 * `cub_admin applyinfo -L <copylog dir> -r <peer> -a <db>`
 */
static bool
collect_applyinfo (prom_writer &w, const ha_copylog &c)
{
  vector<string> args;
  string out;
  label_list lb = L ("db", c.db, "source", c.peer);

  args.push_back (string (sco.szCubrid) + "/bin/cub_admin");
  args.push_back ("applyinfo");
  args.push_back ("-L");
  args.push_back (c.path);
  args.push_back ("-r");
  args.push_back (c.peer);
  args.push_back ("-a");
  args.push_back (c.db);

  int rc = run_command (args, sco.iMetricsCmdTimeout, out);
  if (rc != 0 || out.find ("***") == string::npos)
    {
      LOG_WARN ("metrics: applyinfo of %s from %s failed (rc=%d)", c.db.c_str (), c.peer.c_str (), rc);
      w.add ("cubrid_ha_applyinfo_success", "gauge", "Whether the last applyinfo of the copied log succeeded.", lb, 0);
      return false;
    }
  w.add ("cubrid_ha_applyinfo_success", "gauge", "Whether the last applyinfo of the copied log succeeded.", lb, 1);

  istringstream is (out);
  string line, section;
  while (getline (is, line))
    {
      if (line.find ("***") != string::npos)
	{
	  section = trim (line);
	  continue;
	}
      size_t colon = line.find (':');
      if (colon == string::npos)
	{
	  continue;
	}
      string key = trim (line.substr (0, colon));
      string val = trim (line.substr (colon + 1));

      if (section.find ("Applied Info") != string::npos)
	{
	  static const struct
	  {
	    const char *key;
	    const char *op;
	  } ops[] =
	  {
	    { "Insert count", "insert" }, { "Update count", "update" }, { "Delete count", "delete" },
	    { "Schema count", "schema" }, { "Commit count", "commit" }, { "Fail count", "fail" },
	  };
	  for (size_t k = 0; k < sizeof (ops) / sizeof (ops[0]); k++)
	    {
	      if (key == ops[k].key)
		{
		  label_list ol = lb;
		  ol.push_back (make_pair (string ("op"), string (ops[k].op)));
		  w.add ("cubrid_ha_applied_total", "counter",
			 "Log records applied by applylogdb, by kind (fail: records that failed to apply).", ol, atof (val.c_str ()));
		}
	    }
	}
      else if (section.find ("Copied Active Info") != string::npos || section.find ("Active Info") != string::npos)
	{
	  bool copied = section.find ("Copied") != string::npos;
	  label_list ll = lb;
	  ll.push_back (make_pair (string ("log"), string (copied ? "copied" : "active")));
	  if (key == "EOF LSA")
	    {
	      w.add ("cubrid_ha_log_eof_pageid", "gauge",
		     "Page id of the end of log: in the copied log (copied) and in the source server (active).", ll,
		     atof (val.c_str ()));
	    }
	  else if (key == "HA server state")
	    {
	      label_list sl = ll;
	      sl.push_back (make_pair (string ("state"), val));
	      w.add ("cubrid_ha_log_server_state", "gauge", "HA state of the server, as recorded in the log header (1 for it).",
		     sl, 1);
	    }
	  else if (key == "HA promotion time" && !copied)
	    {
	      size_t lp = val.rfind ('(');
	      if (lp != string::npos)
		{
		  w.add ("cubrid_ha_promotion_time_seconds", "gauge",
			 "When the source server last became active, in unix time.", lb, atof (val.c_str () + lp + 1));
		}
	    }
	}
      else if (section.find ("Delay in Copying") != string::npos || section.find ("Delay in Applying") != string::npos)
	{
	  bool copying = section.find ("Copying") != string::npos;
	  if (key == "Delayed log page count")
	    {
	      w.add (copying ? "cubrid_ha_copy_delay_pages" : "cubrid_ha_apply_delay_pages", "gauge",
		     copying ? "Log pages of the source server not yet copied." : "Copied log pages not yet applied.", lb,
		     atof (val.c_str ()));
	    }
	  else if (key == "Estimated Delay")
	    {
	      /* "N second(s)", or "- second(s)" when there is no delay to estimate */
	      double secs = isdigit ((unsigned char) val[0]) ? atof (val.c_str ()) : 0;
	      w.add (copying ? "cubrid_ha_copy_delay_seconds" : "cubrid_ha_apply_delay_seconds", "gauge",
		     copying ? "Estimated delay of copying the log (0 when none)." :
		     "Estimated delay of applying the copied log (0 when none).", lb, secs);
	    }
	}
    }
  return true;
}

static bool
collect_ha (prom_writer &w)
{
  string cub_commdb = string (sco.szCubrid) + "/bin/cub_commdb";
  vector<string> args;
  string out;
  bool ok = true;

  /* nodes: cub_commdb -N --verbose */
  args.push_back (cub_commdb);
  args.push_back ("-N");
  args.push_back ("--verbose");
  run_command (args, sco.iMetricsCmdTimeout, out);
  if (out.find ("HA-Node Info") == string::npos)
    {
      w.add ("cubrid_ha_enabled", "gauge", "Whether CUBRID HA (heartbeat) runs on this host.", 0);
      return true;   /* HA not configured or heartbeat not running: not an error */
    }
  w.add ("cubrid_ha_enabled", "gauge", "Whether CUBRID HA (heartbeat) runs on this host.", 1);

  istringstream is (out);
  string line, node;
  while (getline (is, line))
    {
      string t = trim (line);
      string name;
      map<string, string> kv;

      if (t.compare (0, 12, "HA-Node Info") == 0 && parse_paren_line (t, name, kv))
	{
	  w.add ("cubrid_ha_local_node", "gauge", "This host in the HA group, with its state (1 for it).",
		 L ("node", kv["current"], "state", kv["state"]), 1);
	  w.add ("cubrid_ha_is_master", "gauge", "Whether this host is the HA master node.", kv["state"] == "master" ? 1 : 0);
	}
      else if (t.compare (0, 5, "Node ") == 0 && parse_paren_line (t.substr (5), name, kv))
	{
	  node = name;
	  w.add ("cubrid_ha_node_state", "gauge", "State of each HA node as seen from this host (1 for it).",
		 L ("node", node, "state", kv["state"]), 1);
	  w.add ("cubrid_ha_node_priority", "gauge", "Priority of the HA node (1 is the highest).", L ("node", node),
		 atof (kv["priority"].c_str ()));
	}
      else if (t.compare (0, 8, "- score ") == 0 && !node.empty ())
	{
	  w.add ("cubrid_ha_node_score", "gauge", "Heartbeat score of the HA node (lowest is the master candidate).",
		 L ("node", node), atof (t.c_str () + 8));
	}
      else if (t.compare (0, 18, "- missed heartbeat") == 0 && !node.empty ())
	{
	  w.add ("cubrid_ha_node_missed_heartbeats", "gauge", "Consecutive heartbeats missed from the HA node.",
		 L ("node", node), atof (t.c_str () + 18));
	}
    }

  /* processes: cub_commdb -L */
  args.clear ();
  args.push_back (cub_commdb);
  args.push_back ("-L");
  run_command (args, sco.iMetricsCmdTimeout, out);

  vector<ha_copylog> copylogs;
  istringstream ps (out);
  while (getline (ps, line))
    {
      string t = trim (line);
      string name, type, db, peer, path;
      map<string, string> kv;

      if (t.compare (0, 15, "HA-Process Info") == 0 || !parse_paren_line (t, name, kv) || kv.count ("pid") == 0)
	{
	  continue;
	}
      size_t sp = name.find (' ');
      if (sp == string::npos)
	{
	  continue;
	}
      type = name.substr (0, sp);
      string target = name.substr (sp + 1);

      if (type == "Server")
	{
	  db = target;
	  string st = kv["state"];
	  size_t us = st.rfind ("_and_");
	  w.add ("cubrid_ha_server_state", "gauge", "HA state of the local database server (1 for it).",
		 L ("db", db, "state", us != string::npos ? st.substr (us + 5) : st), 1);
	}
      else
	{
	  /* "<db>@<host>:<copylog dir>" */
	  size_t at = target.find ('@');
	  size_t colon = target.find (':', at == string::npos ? 0 : at);
	  if (at == string::npos || colon == string::npos)
	    {
	      continue;
	    }
	  db = target.substr (0, at);
	  path = target.substr (colon + 1);
	  /* the copied log directory is <db>_<peer host> */
	  size_t base = path.rfind ('/');
	  string dir = path.substr (base == string::npos ? 0 : base + 1);
	  peer = (dir.compare (0, db.size () + 1, db + "_") == 0) ? dir.substr (db.size () + 1) : target.substr (at + 1,
		 colon - at - 1);
	  if (type == "Copylogdb")
	    {
	      ha_copylog c;
	      c.db = db;
	      c.peer = peer;
	      c.path = path;
	      copylogs.push_back (c);
	    }
	}

      string ptype = type;
      for (size_t k = 0; k < ptype.size (); k++)
	{
	  ptype[k] = (char) tolower ((unsigned char) ptype[k]);
	}
      label_list pl = L ("type", ptype, "db", db, "source", peer);
      w.add ("cubrid_ha_process_pid", "gauge", "Pid of the HA process (server, copylogdb, applylogdb).", pl,
	     atof (kv["pid"].c_str ()));
      pl.push_back (make_pair (string ("state"), kv["state"]));
      w.add ("cubrid_ha_process_state", "gauge", "State of the HA process as registered in cub_master (1 for it).", pl, 1);
    }

  for (size_t i = 0; i < copylogs.size (); i++)
    {
      if (is_safe_name (copylogs[i].db) && is_safe_name (copylogs[i].peer) && !collect_applyinfo (w, copylogs[i]))
	{
	  ok = false;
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
      if (!call_task (req, res, tsDbspaceInfo, errmsg))
	{
	  LOG_WARN ("metrics: spacedb %s failed: %s", db.name.c_str (), errmsg.c_str ());
	  ok = false;
	  continue;
	}

      double pagesize = json_num (res["pagesize"]);
      double logpagesize = json_num (res["logpagesize"]);
      if (pagesize <= 0)
	{
	  ok = false;
	  continue;
	}
      w.add ("cubrid_db_page_size_bytes", "gauge", "Data page size of the database.", L ("db", db.name), pagesize);
      w.add ("cubrid_db_log_page_size_bytes", "gauge", "Log page size of the database.", L ("db", db.name), logpagesize);

      const Json::Value &dbinfo = res["dbinfo"];
      for (unsigned int k = 0; k < dbinfo.size (); k++)
	{
	  label_list lb = L ("db", db.name, "type", dbinfo[k]["type"].asString (), "purpose", dbinfo[k]["purpose"].asString ());
	  w.add ("cubrid_db_space_total_bytes", "gauge", "Total space of the database, by volume type and purpose.", lb,
		 json_num (dbinfo[k]["total_size"]) * pagesize);
	  w.add ("cubrid_db_space_used_bytes", "gauge", "Used space of the database, by volume type and purpose.", lb,
		 json_num (dbinfo[k]["used_size"]) * pagesize);
	  w.add ("cubrid_db_space_free_bytes", "gauge", "Free space of the database, by volume type and purpose.", lb,
		 json_num (dbinfo[k]["free_size"]) * pagesize);
	  w.add ("cubrid_db_volumes", "gauge", "Number of volumes, by volume type and purpose.", lb,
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
	      w.add ("cubrid_db_log_volume_bytes", "gauge", "Size of the log volume (active or archive).",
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
	  w.add ("cubrid_db_volume_total_bytes", "gauge", "Total size of the volume.", lb, total);
	  w.add ("cubrid_db_volume_used_bytes", "gauge", "Used size of the volume.", lb, used);
	  w.add ("cubrid_db_volume_free_bytes", "gauge", "Free size of the volume.", lb, freeb);
	}
      w.add ("cubrid_db_archive_logs", "gauge", "Number of archive log volumes (including the temporary one).",
	     L ("db", db.name), archive_logs);

      const Json::Value &files = res["fileinfo"];
      for (unsigned int k = 0; k < files.size (); k++)
	{
	  string dt = files[k]["data_type"].asString ();
	  w.add ("cubrid_db_files", "gauge", "Number of files, by data type.", L ("db", db.name, "data_type", dt),
		 json_num (files[k]["file_count"]));
	  w.add ("cubrid_db_file_space_bytes", "gauge", "Space of the files, by data type and kind.",
		 L ("db", db.name, "data_type", dt, "kind", "used"), json_num (files[k]["used_size"]) * pagesize);
	  w.add ("cubrid_db_file_space_bytes", "gauge", "Space of the files, by data type and kind.",
		 L ("db", db.name, "data_type", dt, "kind", "file_table"), json_num (files[k]["file_table_size"]) * pagesize);
	  w.add ("cubrid_db_file_space_bytes", "gauge", "Space of the files, by data type and kind.",
		 L ("db", db.name, "data_type", dt, "kind", "reserved"), json_num (files[k]["reserved_size"]) * pagesize);
	  w.add ("cubrid_db_file_space_bytes", "gauge", "Space of the files, by data type and kind.",
		 L ("db", db.name, "data_type", dt, "kind", "total"), json_num (files[k]["total_size"]) * pagesize);
	}
    }
  return ok;
}

/* ------------------------------------------------------------------------- */
/* collector: broker / CAS                                                    */
/* ------------------------------------------------------------------------- */

static string
cas_status_label (const char *s)
{
  string r = (s == NULL) ? "UNKNOWN" : s;
  for (size_t i = 0; i < r.size (); i++)
    {
      if (r[i] == ' ')
	{
	  r[i] = '_';
	}
    }
  return r;
}

static bool
collect_brokers (prom_writer &w)
{
  T_CM_BROKER_INFO_ALL all;
  T_CM_ERROR err;

  memset (&all, 0, sizeof (all));
  memset (&err, 0, sizeof (err));

  if (cm_get_broker_info (&all, &err) < 0)
    {
      /* the broker service is not running */
      w.add ("cubrid_broker_service_up", "gauge", "Whether the CUBRID broker service is running.", 0);
      return true;
    }
  w.add ("cubrid_broker_service_up", "gauge", "Whether the CUBRID broker service is running.", 1);
  w.add ("cubrid_brokers", "gauge", "Number of configured brokers.", all.num_info);

  time_t now = time (NULL);
  for (int i = 0; i < all.num_info; i++)
    {
      T_CM_BROKER_INFO *b = &all.br_info[i];
      string name = b->name ? b->name : "";
      string status = b->status ? b->status : "";
      bool on = status != "OFF";
      label_list lb = L ("broker", name);

      label_list info = L ("broker", name, "type", b->as_type ? b->as_type : "", "status", status);
      info.push_back (make_pair (string ("access_mode"), string (b->access_mode && on ? b->access_mode : "")));
      w.add ("cubrid_broker_info", "gauge", "Broker information (always 1).", info, 1);
      w.add ("cubrid_broker_up", "gauge", "Whether the broker is running (1) or not (0).", lb, on ? 1 : 0);
      if (!on)
	{
	  continue;
	}

      w.add ("cubrid_broker_port", "gauge", "Listening port of the broker.", lb, b->port);
      w.add ("cubrid_broker_cas", "gauge", "Number of CAS processes of the broker.", lb, b->num_as);
      w.add ("cubrid_broker_cas_min", "gauge", "MIN_NUM_APPL_SERVER of the broker.", lb, b->min_as);
      w.add ("cubrid_broker_cas_max", "gauge", "MAX_NUM_APPL_SERVER of the broker.", lb, b->max_as);
      w.add ("cubrid_broker_job_queue", "gauge", "Requests waiting in the job queue of the broker.", lb, b->num_job_q);
      w.add ("cubrid_broker_threads", "gauge", "Threads of the broker process.", lb, b->num_thr);
      w.add ("cubrid_broker_cpu_percent", "gauge", "CPU usage of the broker process, in percent.", lb, b->pcpu);
      w.add ("cubrid_broker_requests_total", "counter", "Requests handled by the CAS of the broker.", lb,
	     (double) b->num_req);
      w.add ("cubrid_broker_transactions_total", "counter", "Transactions processed by the CAS of the broker.", lb,
	     (double) b->num_tran);
      w.add ("cubrid_broker_queries_total", "counter", "Queries processed by the CAS of the broker.", lb,
	     (double) b->num_query);
      w.add ("cubrid_broker_long_transactions_total", "counter", "Transactions longer than LONG_TRANSACTION_TIME.", lb,
	     (double) b->num_long_tran);
      w.add ("cubrid_broker_long_queries_total", "counter", "Queries longer than LONG_QUERY_TIME.", lb,
	     (double) b->num_long_query);
      w.add ("cubrid_broker_error_queries_total", "counter", "Queries that failed.", lb, (double) b->num_error_query);
      w.add ("cubrid_broker_long_query_threshold_seconds", "gauge", "LONG_QUERY_TIME of the broker.", lb,
	     b->long_query_time / 1000.0);
      w.add ("cubrid_broker_long_transaction_threshold_seconds", "gauge", "LONG_TRANSACTION_TIME of the broker.", lb,
	     b->long_transaction_time / 1000.0);

      /* CAS of the broker */
      T_CM_CAS_INFO_ALL cas;
      T_CM_JOB_INFO_ALL job;
      memset (&cas, 0, sizeof (cas));
      memset (&job, 0, sizeof (job));
      memset (&err, 0, sizeof (err));
      if (b->name == NULL || cm_get_cas_info (b->name, &cas, &job, &err) < 0)
	{
	  continue;
	}

      map<string, int> by_status;
      by_status["IDLE"] = 0;
      by_status["BUSY"] = 0;
      by_status["CLIENT_WAIT"] = 0;
      by_status["CLOSE_WAIT"] = 0;
      long long interrupts = 0;
      for (int k = 0; k < cas.num_info; k++)
	{
	  T_CM_CAS_INFO *c = &cas.as_info[k];
	  if (c->service_flag != NULL && strcmp (c->service_flag, "ON") != 0)
	    {
	      continue;
	    }
	  string st = cas_status_label (c->status);
	  label_list cl = L ("broker", name, "cas", itos (c->id));

	  by_status[st]++;
	  interrupts += c->num_interrupts;
	  w.add ("cubrid_cas_status", "gauge", "Status of the CAS (1 for its current status).",
		 L ("broker", name, "cas", itos (c->id), "status", st), 1);
	  w.add ("cubrid_cas_requests_total", "counter", "Requests received by the CAS.", cl,
		 (double) c->num_requests_received);
	  w.add ("cubrid_cas_transactions_total", "counter", "Transactions processed by the CAS.", cl,
		 (double) c->num_transactions_processed);
	  w.add ("cubrid_cas_queries_total", "counter", "Queries processed by the CAS.", cl,
		 (double) c->num_queries_processed);
	  w.add ("cubrid_cas_error_queries_total", "counter", "Queries of the CAS that failed.", cl,
		 (double) c->num_error_queries);
	  w.add ("cubrid_cas_long_queries_total", "counter", "Long queries of the CAS.", cl, (double) c->num_long_queries);
	  w.add ("cubrid_cas_long_transactions_total", "counter", "Long transactions of the CAS.", cl,
		 (double) c->num_long_transactions);
	  w.add ("cubrid_cas_cpu_percent", "gauge", "CPU usage of the CAS process, in percent.", cl, c->pcpu);
	  w.add ("cubrid_cas_memory_bytes", "gauge", "Process size of the CAS.", cl, c->psize * 1024.0);
	  if (c->last_access_time > 0)
	    {
	      w.add ("cubrid_cas_last_access_age_seconds", "gauge", "Seconds since the CAS was last accessed.", cl,
		     (double) (now - c->last_access_time));
	    }
	}
      for (map<string, int>::iterator it = by_status.begin (); it != by_status.end (); ++it)
	{
	  w.add ("cubrid_broker_cas_by_status", "gauge", "Number of CAS of the broker, by status.",
		 L ("broker", name, "status", it->first), it->second);
	}
      w.add ("cubrid_broker_interrupts_total", "counter", "Interrupts of the CAS of the broker.", lb, (double) interrupts);

      time_t oldest = 0;
      for (int k = 0; k < job.num_info; k++)
	{
	  if (oldest == 0 || (job.job_info[k].recv_time > 0 && job.job_info[k].recv_time < oldest))
	    {
	      oldest = job.job_info[k].recv_time;
	    }
	}
      w.add ("cubrid_broker_job_queue_oldest_wait_seconds", "gauge",
	     "Seconds the oldest request in the job queue has been waiting (0 when empty).", lb,
	     oldest > 0 ? (double) (now - oldest) : 0);

      cm_cas_info_free (&cas, &job);
    }

  cm_broker_info_free (&all);
  return true;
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
 * CUBRID API: only the file and the documented entry format. For a running
 * server the file is the one the server process has open (/proc/<pid>/fd), so
 * the log directory is never assumed; the link is used for stopped servers.
 *
 * The counters are "since the server started" (the event file is per server
 * boot), so they come out the same after a cub_manager restart: a new file
 * resets them, which Prometheus handles as a counter reset. When the server
 * rotates the file (it renames it to <file>.bak past error_log_size), the
 * rest of the old file is read before the new one, and on the first read of
 * a file its .bak is counted too.
 */

#define LOCKEVENT_READ_MAX      (4 * 1024 * 1024)	/* per database per cycle */
#define LOCKEVENT_BAK_READ_MAX  (64 * 1024 * 1024)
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

  /* read fd from offset to EOF, at most max bytes; false on a read error */
  bool read_fd (int rfd, off_t &off, size_t max)
  {
    char buf[65536];
    size_t total = 0;

    while (total < max)
      {
	ssize_t n = pread (rfd, buf, sizeof (buf), off);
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
	    break;
	  }
	feed (buf, (size_t) n);
	off += n;
	total += (size_t) n;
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

  /* one cycle: follow the link, handle restart/rotation, read what is new */
  bool update (const string &link)	/* the file, or a link to it */
  {
    char rp[PATH_MAX];
    struct stat st;

    if (realpath (link.c_str (), rp) == NULL)
      {
	return false;
      }

    if (fd < 0 || path != rp)
      {
	/* first read, or the server restarted: a new file, counters from 0 */
	p = lockevent_parser ();
	if (!open_path (rp))
	  {
	    return false;
	  }
	int bfd = open ((path + ".bak").c_str (), O_RDONLY | O_CLOEXEC);
	if (bfd >= 0)
	  {
	    off_t boff = 0;
	    read_fd (bfd, boff, LOCKEVENT_BAK_READ_MAX);
	    finish_partial ();
	    close (bfd);
	  }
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

	read_fd (fd, offset, LOCKEVENT_BAK_READ_MAX);
	finish_partial ();
	string bak = path + ".bak";
	if (stat (bak.c_str (), &bst) == 0 && (bst.st_ino != old_ino || bst.st_dev != old_dev))
	  {
	    int bfd = open (bak.c_str (), O_RDONLY | O_CLOEXEC);
	    if (bfd >= 0)
	      {
		off_t boff = 0;
		read_fd (bfd, boff, LOCKEVENT_BAK_READ_MAX);
		finish_partial ();
		close (bfd);
	      }
	  }
	rotations++;
	if (!open_path (path))
	  {
	    return false;
	  }
      }

    if (fstat (fd, &st) == 0 && st.st_size < offset)
      {
	offset = 0;		/* truncated */
	partial.clear ();
      }
    return read_fd (fd, offset, LOCKEVENT_READ_MAX);
  }
};

static map<string, lockevent_file> g_lockevents;
/* the event log a running server has open: db -> (server pid, path) */
static map<string, pair<int, string> > g_server_event_files;

/*
 * server_event_file () - the .event file the server process has open. This is
 * the file the server really writes, wherever its log directory is, so the
 * collector does not depend on the install layout.
 */
static string
server_event_file (int pid)
{
  string dir = "/proc/" + itos (pid) + "/fd";
  string found;
  char buf[PATH_MAX];
  DIR *dp;
  struct dirent *de;

  dp = opendir (dir.c_str ());
  if (dp == NULL)
    {
      return found;
    }
  while ((de = readdir (dp)) != NULL)
    {
      if (de->d_name[0] == '.')
	{
	  continue;
	}
      ssize_t n = readlink ((dir + "/" + de->d_name).c_str (), buf, sizeof (buf) - 1);
      if (n > 6)
	{
	  buf[n] = '\0';
	  if (strcmp (buf + n - 6, ".event") == 0)
	    {
	      found = buf;
	      break;
	    }
	}
    }
  closedir (dp);
  return found;
}

static bool
collect_lockevents (prom_writer &w)
{
  const string suffix = "_latest.event";
  map<string, string> sources;	/* db -> the file, or the <db>_latest.event link, to follow */
  set<string> dirs;
  set<string> found;
  bool ok = true;
  bool any_dir = false;

  /* running databases: the file the server has open (looked up again when the pid changes) */
  for (map<string, pair<int, string> >::iterator it = g_server_event_files.begin ();
       it != g_server_event_files.end ();)
    {
      if (g_db_server_pids.count (it->first) == 0)
	{
	  g_server_event_files.erase (it++);
	}
      else
	{
	  ++it;
	}
    }
  for (map<string, int>::iterator it = g_db_server_pids.begin (); it != g_db_server_pids.end (); ++it)
    {
      pair<int, string> &c = g_server_event_files[it->first];
      struct stat st;

      if (c.first != it->second || c.second.empty () || stat (c.second.c_str (), &st) != 0)
	{
	  c.first = it->second;
	  c.second = server_event_file (it->second);
	}
      if (!c.second.empty ())
	{
	  sources[it->first] = c.second;
	  dirs.insert (c.second.substr (0, c.second.rfind ('/')));
	}
    }

  /*
   * stopped databases: <db>_latest.event in the server log directory, which is
   * $CUBRID/log/server for every server (envvar_logdir_file ()), plus the
   * directories the running servers write to
   */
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

      const lockevent_parser &p = f.p;
      /* the engine counter, when there is one, keeps the plain name (see statdump_map) */
      const char *dl_name = g_engine_deadlock_dbs.count (db) ? "cubrid_db_deadlock_events_total"
			    : "cubrid_db_deadlocks_total";
      w.add (dl_name, "counter",
	     "Deadlock victims since the server started, from the DEADLOCK entries of the event log.", lb, p.deadlocks);
      w.add ("cubrid_db_lock_timeouts_total", "counter",
	     "Lock timeouts since the server started, from the LOCK_TIMEOUT entries of the event log.", lb,
	     p.lock_timeouts);
      if (p.last_deadlock > 0)
	{
	  w.add ("cubrid_db_deadlock_last_timestamp_seconds", "gauge",
		 "When the last deadlock victim was chosen, in unix time.", lb, p.last_deadlock);
	}
      if (p.last_lock_timeout > 0)
	{
	  w.add ("cubrid_db_lock_timeout_last_timestamp_seconds", "gauge",
		 "When the last lock timeout happened, in unix time.", lb, p.last_lock_timeout);
	}
      if (by_table)
	{
	  for (map<string, double>::const_iterator t = p.by_table.begin (); t != p.by_table.end (); ++t)
	    {
	      w.add ("cubrid_db_deadlocks_by_table_total", "counter",
		     "Deadlock victims by the table of the lock the victim waited for (50 tables at most, then \"other\").",
		     L ("db", db, "table", t->first), t->second);
	    }
	}
      if (by_program)
	{
	  for (map<string, double>::const_iterator t = p.by_program.begin (); t != p.by_program.end (); ++t)
	    {
	      w.add ("cubrid_db_deadlocks_by_program_total", "counter",
		     "Deadlock victims by client program (broker name for CAS; 50 at most, then \"other\").",
		     L ("db", db, "program", t->first), t->second);
	    }
	}
      w.add ("cubrid_cms_metrics_lockevent_bytes_read_total", "counter",
	     "Bytes of the event log read by the lock event collector.", lb, f.bytes_read);
      w.add ("cubrid_cms_metrics_lockevent_rotations_total", "counter",
	     "Rotations of the event log (to .bak) the lock event collector followed.", lb, f.rotations);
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
  timed ("host", [&]()
  {
    return collect_host (w);
  });
#endif
  timed ("database", [&]()
  {
    return collect_databases (w, actives);
  });
#if !defined (WINDOWS)
  timed ("statdump", [&]()
  {
    return collect_statdump (w, actives);
  });
#endif
  timed ("broker", [&]()
  {
    return collect_brokers (w);
  });
#if !defined (WINDOWS)
  timed ("ha", [&]()
  {
    return collect_ha (w);
  });
  if (sco.iMetricsLockEvents == TRUE)
    {
      timed ("lockevent", [&]()
      {
	return collect_lockevents (w);
      });
    }
#endif

  if (g_space_time == 0 || t0 - g_space_time >= sco.iMetricsSpaceInterval)
    {
      timed ("space", [&]()
      {
	prom_writer sw;
	bool ok = collect_space (sw, actives);
	g_space_cache = sw.render ();
	return ok;
      });
      g_space_time = t0;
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
  cw.add ("cubrid_cms_metrics_space_last_collect_timestamp_seconds", "gauge",
	  "When the volume (space) metrics were last collected, in unix time.", g_space_time);

  body = w.render () + g_space_cache + cw.render ();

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
	  LOG_WARN ("metrics: a collection took %.1f s, longer than cms_metrics_interval (%d s)", spent,
		    sco.iMetricsInterval);
	}
      SLEEP_SEC (wait > 1 ? wait : 1);
    }

#if defined (WINDOWS)
  return;
#else
  return NULL;
#endif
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
  g_start_time = now_seconds ();
  g_started = true;
  THREAD_BEGIN (tid, metrics_collector_thread, NULL);
  LOG_INFO ("metrics: /metrics enabled (interval %d s, space interval %d s, auth %s)", sco.iMetricsInterval,
	    sco.iMetricsSpaceInterval, sco.iMetricsAuth ? "BASIC" : "NONE");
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
  T_DBMT_USER dbmt_user;
  char errbuf[DBMT_ERROR_MSG_SIZE];
  bool ok = false;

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
  if (user.empty () || pass.size () > PASSWD_LENGTH)
    {
      return false;
    }

  if (dbmt_user_read (&dbmt_user, errbuf) != ERR_NO_ERROR)
    {
      return false;
    }
  for (int i = 0; i < dbmt_user.num_dbmt_user; i++)
    {
      if (strcmp (dbmt_user.user_info[i].user_name, user.c_str ()) == 0)
	{
	  char decrypted[PASSWD_LENGTH + 1];
	  uDecrypt (PASSWD_LENGTH, dbmt_user.user_info[i].user_passwd, decrypted);
	  ok = uStringEqual (pass.c_str (), decrypted) != 0;
	  memset (decrypted, 0, sizeof (decrypted));
	  break;
	}
    }
  dbmt_user_free (&dbmt_user);
  return ok;
}

void
cub_metrics_request_handler (struct evhttp_request *req, void *arg)
{
  struct evkeyvalq *out_headers = evhttp_request_get_output_headers (req);
  enum evhttp_cmd_type cmd = evhttp_request_get_command (req);
  struct evbuffer *evb;
  string body;
  double snap_time, now;
  long long scrapes, auth_failures;

  if (cmd != EVHTTP_REQ_GET && cmd != EVHTTP_REQ_HEAD)
    {
      evhttp_add_header (out_headers, "Allow", "GET, HEAD");
      evhttp_send_reply (req, 405, "Method Not Allowed", NULL);
      return;
    }

  if (sco.iMetricsAuth && !check_basic_auth (req))
    {
      MUTEX_LOCK (g_snapshot_mutex);
      g_auth_failures++;
      MUTEX_UNLOCK (g_snapshot_mutex);
      LOG_WARN ("metrics: unauthorized request from %s", req->remote_host ? req->remote_host : "-");
      evhttp_add_header (out_headers, "WWW-Authenticate", "Basic realm=\"CUBRID Manager Server metrics\"");
      evhttp_send_reply (req, 401, "Unauthorized", NULL);
      return;
    }

  MUTEX_LOCK (g_snapshot_mutex);
  body = g_snapshot;
  snap_time = g_snapshot_time;
  scrapes = ++g_scrapes;
  auth_failures = g_auth_failures;
  MUTEX_UNLOCK (g_snapshot_mutex);

  now = now_seconds ();
  prom_writer w;
  label_list info = L ("version", makestring (BUILD_NUMBER));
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
  if (snap_time > 0)
    {
      w.add ("cubrid_cms_metrics_snapshot_age_seconds", "gauge", "Age of the served snapshot.", now - snap_time);
      w.add ("cubrid_cms_metrics_last_collect_timestamp_seconds", "gauge", "When the snapshot was made, in unix time.",
	     snap_time);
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
