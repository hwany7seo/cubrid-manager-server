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
 * cm_metrics_source.h - what /metrics reads CUBRID through
 *
 * cm_metrics.cpp gets everything about CUBRID from the CMS tasks that /cm_api
 * serves (getbrokersinfo, heartbeatlist, statdump, ...), called in process by
 * name through metrics_call_task (). This header is its only door to the CMS
 * task layer, and it uses no CUBRID (cm_common) type: cm_metrics.cpp is built
 * without the cm_common include directory, so that a direct call of an engine
 * function (cm_get_broker_info (), nv_*, ...) from /metrics does not compile.
 * When the task layer stops depending on the engine, /metrics follows with no
 * change.
 */

#ifndef _CM_METRICS_SOURCE_H_
#define _CM_METRICS_SOURCE_H_

#include <string>
#include "json/json.h"

/*
 * metrics_call_task () - run a CMS task in process and return its response
 * as /cm_api would (nvplist responses converted to JSON). Only the tasks
 * /metrics uses are allowed. Returns false when the task is unknown or fails;
 * res still holds what the task returned, with "retval" for nvplist tasks.
 */
bool metrics_call_task (const char *task, Json::Value &req, Json::Value &res, std::string &errmsg);

/*
 * metrics_db_target () - how the CUBRID utilities name a running database:
 * "db", or "db@host" for a database in HA mode (ha_mode 1).
 */
void metrics_db_target (const std::string &db, std::string &target, int &ha_mode);

/* metrics_check_user () - user and password against the users of cm.pass (the login check) */
bool metrics_check_user (const std::string &user, const std::string &pass);

#endif /* _CM_METRICS_SOURCE_H_ */
