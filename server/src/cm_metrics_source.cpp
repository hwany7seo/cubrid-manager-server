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
 * cm_metrics_source.cpp - the CMS tasks /metrics reads CUBRID through.
 * See cm_metrics_source.h.
 */

#include <string.h>
#include <exception>

#include "cm_metrics_source.h"
#include "cm_porting.h"
#include "cm_dep.h"
#include "cm_config.h"
#include "cm_server_util.h"
#include "cm_job_task.h"
#include "cm_cmd_exec.h"
#include "cm_user.h"
#include "cm_text_encryption.h"
#include "cm_server_extend_interface.h"

using namespace std;

int json_to_nv (Json::Value &root, const char *name, nvplist *nv);
int nv_to_json (nvplist *ref, char *value, int &index, Json::Value &root);

/* the tasks /metrics may call: the /cm_api task name and its function */
static const struct
{
  const char *name;
  T_TASK_FUNC func;
  T_EXT_TASK_FUNC ext_func;
} metrics_tasks[] =
{
  { "startinfo", ts_startinfo, NULL },
  { "dbspaceinfo", tsDbspaceInfo, NULL },
  { "getdbprocstat", ts_get_dbproc_stat, NULL },
  { "getbrokersinfo", ts2_get_unicas_info, NULL },
  { "getbrokerstatus", ts2_get_broker_status, NULL },
  { "heartbeatlist", ts_heartbeat_list, NULL },
  { "statdump", ts_statdump, NULL },
  { "start_statdump", ts_start_statdump, NULL },
  { "gettransactioninfo", ts_get_tran_info, NULL },
  { "plandump", ts_plandump, NULL },
  { "getenv", tsGetEnvironment, NULL },
  { "gethaapplyinfo", NULL, ext_get_ha_apply_info },
};

/* an nvplist task (T_TASK_FUNC) with a JSON request, as cm_mon_stat.cpp calls them */
static bool
call_nv_task (T_TASK_FUNC func, Json::Value &req, Json::Value &res, string &errmsg)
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
      /* as /cm_api does (cm_server_interface.cpp), so that the task can set its status and note */
      nv_add_nvp (cli_response, "status", "none");
      nv_add_nvp (cli_response, "note", "none");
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

bool
metrics_call_task (const char *task, Json::Value &req, Json::Value &res, string &errmsg)
{
  for (size_t i = 0; i < sizeof (metrics_tasks) / sizeof (metrics_tasks[0]); i++)
    {
      if (strcmp (metrics_tasks[i].name, task) != 0)
	{
	  continue;
	}
      if (metrics_tasks[i].func != NULL)
	{
	  return call_nv_task (metrics_tasks[i].func, req, res, errmsg);
	}
      try
	{
	  (*metrics_tasks[i].ext_func) (req, res);
	  errmsg = res["note"].asString ();
	  return res["status"].asString () == STATUS_SUCCESS;
	}
      catch (exception &e)
	{
	  errmsg = e.what ();
	  return false;
	}
    }
  errmsg = string ("task not allowed for /metrics: ") + task;
  return false;
}

void
metrics_db_target (const string &db, string &target, int &ha_mode)
{
  char namebuf[DB_NAME_LEN + MAXHOSTNAMELEN];

  strcpy_limit (namebuf, db.c_str (), sizeof (namebuf));
  ha_mode = 0;
  cms_database_mode (namebuf, &ha_mode);
  if (ha_mode != 0)
    {
      char at_host[DB_NAME_LEN + MAXHOSTNAMELEN];
      append_host_to_dbname (at_host, db.c_str (), sizeof (at_host));
      target = at_host;
      ha_mode = 1;
    }
  else
    {
      target = db;
    }
}

bool
metrics_check_user (const string &user, const string &pass)
{
  T_DBMT_USER dbmt_user;
  char errbuf[DBMT_ERROR_MSG_SIZE];
  bool ok = false;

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
