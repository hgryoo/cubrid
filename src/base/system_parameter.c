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
 * system_parameter.c - system parameters
 */

#ident "$Id$"

#include "config.h"

#include <algorithm>
#include <mutex>
#include <string>
#include <type_traits>
#include <stdio.h>
#include <stdlib.h>
#include <limits.h>
#include <float.h>
#include <errno.h>
#include <time.h>
#if defined (WINDOWS)
#include <io.h>
#include <direct.h>
#else
#include <unistd.h>
#endif /* !WINDOWS */
#include <sys/types.h>
#include <sys/stat.h>
#if !defined(WINDOWS)
#include <sys/param.h>
#endif
#include <assert.h>
#include <ctype.h>

#include "porting.h"
#include "chartype.h"
#include "misc_string.h"
#include "error_manager.h"
#include "storage_common.h"
#include "system_parameter.h"
#include "util_func.h"
#include "log_comm.h"
#include "memory_alloc.h"
#include "object_representation.h"
#include "environment_variable.h"
#include "intl_support.h"
#include "message_catalog.h"
#include "language_support.h"
#include "connection_defs.h"
#if defined (SERVER_MODE) || defined (SA_MODE)
#include "server_support.h"
#include "boot_sr.h"
#include "page_buffer.h"
#include "session.h"
#include "vacuum.h"
#include "log_manager.h"
#include "xserver_interface.h"
#include "double_write_buffer.hpp"
#endif /* SERVER_MODE */
#if defined (LINUX)
#include "stack_dump.h"
#endif
#include "ini_parser.h"
#if defined(WINDOWS)
#include "wintcp.h"
#else /* WINDOWS */
#include "tcp.h"
#endif /* WINDOWS */
#include "heartbeat.h"
#include "log_applier.h"
#include "utility.h"
#include "tz_support.h"
#include "perf_monitor.h"
#include "fault_injection.h"
#include "tde.h"
#if defined (SERVER_MODE)
#include "thread_worker_pool.hpp"	// for cubthread::system_core_count
#include "thread_manager.hpp"	// for thread_get_thread_entry_info
#endif // SERVER_MODE
#include "string_regex.hpp"
#if !defined (SERVER_MODE)
#include "optimizer.h"
#endif
#include "host_lookup.h"

// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

#if defined (SERVER_MODE)
/*
 * A string or an integer list that prm_set_string_value () or prm_set_integer_list_value () replaced in the server:
 * by SET SYSTEM PARAMETERS, or by a later load at boot. Other threads read these values without a lock: they load
 * the pointer and then read the memory it points to (sysprm_find_fi_code_in_integer_list (),
 * sysprm_find_err_in_integer_list (), the callers of prm_get_string_value ()). The replaced value is therefore kept
 * until sysprm_final (), so a pointer that a reader has loaded stays readable. The paths that reset a value at boot
 * (prm_set_default_internal (), prm_tune_parameters ()) still free it at once: no other thread runs then.
 */
typedef struct sysprm_replaced_value SYSPRM_REPLACED_VALUE;
struct sysprm_replaced_value
{
  SYSPRM_REPLACED_VALUE *next;
  void *value;
};

static SYSPRM_REPLACED_VALUE *sysprm_Replaced_values = NULL;
/* The setters hold it from reading the old value to keeping it, so that two changes of one parameter at the same
 * time do not both keep the same old value. */
/* *INDENT-OFF* */
static std::mutex sysprm_Replaced_values_mutex;
/* *INDENT-ON* */
#endif /* SERVER_MODE */

#if defined (SUPPRESS_STRLEN_WARNING)
#define strlen(s1)  ((int) strlen(s1))
#endif /* defined (SUPPRESS_STRLEN_WARNING) */

#define ER_LOG_FILE_DIR	"server"
#if !defined (CS_MODE)
static const char sysprm_error_log_file[] = "cub_server.err";
#else /* CS_MODE */
static const char sysprm_error_log_file[] = "cub_client.err";
#endif /* CS_MODE */
static const char sysprm_conf_file_name[] = "cubrid.conf";
static const char sysprm_ha_conf_file_name[] = "cubrid_ha.conf";


#define PRM_VALUE_DEFAULT "DEFAULT"
#define PRM_VALUE_MAX "MAX"
#define PRM_VALUE_MIN "MIN"

/*
 * Note about ERROR_LIST and INTEGER_LIST type
 * ERROR_LIST type is an array of bool type with the size of -(ER_LAST_ERROR)
 * INTEGER_LIST type is an array of int type where the first element is
 * the size of the array. The max size of INTEGER_LIST is 255.
 */

/*
 * Bit masks for flag representing status words
 */

/*
 * Macros to call functions
 */

#define PRM_ADJUST_FOR_SET_BIGINT_TO_INTEGER(prm,out_val,in_val,err) \
  do \
    { \
      assert ((prm) != NULL && (out_val) != NULL && (in_val) != NULL); \
      assert (sizeof (*(out_val)) == sizeof (int)); \
      assert (sizeof (*(in_val)) == sizeof (UINT64)); \
      *(err) = (SYSPRM_ERR) (*((prm)->set_dup)) ((void *) (out_val), PRM_INTEGER, (void *) (in_val), PRM_BIGINT); \
    } \
  while (0)

#define PRM_ADJUST_FOR_SET_BIGINT_TO_FLOAT(prm,out_val,in_val,err) \
  do \
    { \
      assert ((prm) != NULL && (out_val) != NULL && (in_val) != NULL); \
      assert (sizeof (*(out_val)) == sizeof (float)); \
      assert (sizeof (*(in_val)) == sizeof (UINT64)); \
      *(err) = (SYSPRM_ERR) (*((prm)->set_dup)) ((void *) (out_val), PRM_FLOAT, (void *) (in_val), PRM_BIGINT); \
    } \
  while (0)

#define PRM_ADJUST_FOR_SET_INTEGER_TO_INTEGER(prm,out_val,in_val,err) \
  do \
    { \
      assert ((prm) != NULL && (out_val) != NULL && (in_val) != NULL); \
      assert (sizeof (*(out_val)) == sizeof (int)); \
      assert (sizeof (*(in_val)) == sizeof (int)); \
      *(err) = (SYSPRM_ERR) (*((prm)->set_dup)) ((void *) (out_val), PRM_INTEGER, (void *) (in_val), PRM_INTEGER);\
    } \
  while (0)

#define PRM_ADJUST_FOR_SET_FLOAT_TO_FLOAT(prm,out_val,in_val,err) \
  do \
    { \
      assert ((prm) != NULL && (out_val) != NULL && (in_val) != NULL); \
      assert (sizeof (*(out_val)) == sizeof (float)); \
      assert (sizeof (*(in_val)) == sizeof (float)); \
      *(err) = (SYSPRM_ERR) (*((prm)->set_dup)) ((void *) (out_val), PRM_FLOAT, (void *) (in_val), PRM_FLOAT); \
    } \
  while (0)

#define PRM_ADJUST_FOR_SET_BIGINT_TO_BIGINT(prm,out_val,in_val,err) \
  do \
    { \
      assert ((prm) != NULL && (out_val) != NULL && (in_val) != NULL); \
      assert (sizeof (*(out_val)) == sizeof (UINT64)); \
      assert (sizeof (*(in_val)) == sizeof (UINT64)); \
      *(err) = (*((prm)->set_dup)) ((void *) (out_val), PRM_BIGINT, (void *) (in_val), PRM_BIGINT); \
    } \
  while (0)

#define PRM_ADJUST_FOR_GET_INTEGER_TO_BIGINT(prm,out_val,in_val,err) \
  do \
    { \
      assert ((prm) != NULL && (out_val) != NULL && (in_val) != NULL); \
      assert (sizeof (*(out_val)) == sizeof (UINT64)); \
      assert (sizeof (*(in_val)) == sizeof (int)); \
      *(err) = (SYSPRM_ERR) (*((prm)->get_dup)) ((void *) (out_val), PRM_BIGINT, (void *) (in_val), PRM_INTEGER); \
    } \
  while (0)

#define PRM_ADJUST_FOR_GET_FLOAT_TO_BIGINT(prm,out_val,in_val,err) \
  do \
    { \
      assert ((prm) != NULL && (out_val) != NULL && (in_val) != NULL); \
      assert (sizeof (*(out_val)) == sizeof (UINT64)); \
      assert (sizeof (*(in_val)) == sizeof (float)); \
      *(err) = (SYSPRM_ERR) (*((prm)->get_dup)) ((void *) (out_val), PRM_BIGINT, (void *) (in_val), PRM_FLOAT); \
    } \
  while (0)

#define PRM_ADJUST_FOR_GET_INTEGER_TO_INTEGER(prm,out_val,in_val,err) \
  do \
    { \
      assert ((prm) != NULL && (out_val) != NULL && (in_val) != NULL);\
      assert (sizeof (*(out_val)) == sizeof (int)); \
      assert (sizeof (*(in_val)) == sizeof (int)); \
      *(err) = (SYSPRM_ERR) (*((prm)->get_dup)) ((void *) (out_val), PRM_INTEGER, (void *) (in_val), PRM_INTEGER); \
    } \
  while (0)

#define PRM_ADJUST_FOR_GET_FLOAT_TO_FLOAT(prm,out_val,in_val,err) \
  do \
    { \
      assert ((prm) != NULL && (out_val) != NULL && (in_val) != NULL); \
      assert (sizeof (*(out_val)) == sizeof (float)); \
      assert (sizeof (*(in_val)) == sizeof (float)); \
      *(err) = (SYSPRM_ERR) (*((prm)->get_dup)) ((void *) (out_val), PRM_FLOAT, (void *) (in_val), PRM_FLOAT); \
    } \
  while (0)

#define PRM_ADJUST_FOR_GET_BIGINT_TO_BIGINT(prm,out_val,in_val,err) \
  do \
    { \
      assert ((prm) != NULL && (out_val) != NULL && (in_val) != NULL); \
      assert (sizeof (*(out_val)) == sizeof (UINT64));\
      assert (sizeof (*(in_val)) == sizeof (UINT64)); \
      *(err) = (SYSPRM_ERR) (*((prm)->get_dup)) ((void *) (out_val), PRM_BIGINT, (void *) (in_val), PRM_BIGINT); \
    } \
  while (0)

/* the largest integer list: the parameter parser (sysprm_generate_new_value) keeps the count and the values in an
 * array of PRM_MAX_INT_LIST_COUNT + 1 integers */
#define PRM_MAX_INT_LIST_COUNT 1023

/*
 * Macros to access bit fields
 */
#define PRM_USER_CAN_CHANGE(x)     ((x)->static_flag & PRM_USER_CHANGE)
#define PRM_IS_FOR_CLIENT(x)       ((x)->static_flag & PRM_FOR_CLIENT)
#define PRM_IS_FOR_SERVER(x)       ((x)->static_flag & PRM_FOR_SERVER)
#define PRM_IS_HIDDEN(x)           ((x)->static_flag & PRM_HIDDEN)
#define PRM_IS_RELOADABLE(x)       ((x)->static_flag & PRM_RELOADABLE)
#define PRM_IS_COMPOUND(x)         ((x)->static_flag & PRM_COMPOUND)
#define PRM_TEST_CHANGE_ONLY(x)    ((x)->static_flag & PRM_TEST_CHANGE)
#define PRM_IS_FOR_HA(x)           ((x)->static_flag & PRM_FOR_HA)
#define PRM_IS_FOR_SESSION(x)	   ((x)->static_flag & PRM_FOR_SESSION)
#define PRM_GET_FROM_SERVER(x)	   ((x)->static_flag & PRM_FORCE_SERVER)
#define PRM_IS_FOR_QRY_STRING(x)   ((x)->static_flag & PRM_FOR_QRY_STRING)
#define PRM_CLIENT_SESSION_ONLY(x) ((x)->static_flag & PRM_CLIENT_SESSION)
#define PRM_HAS_SIZE_UNIT(x)       ((x)->static_flag & PRM_SIZE_UNIT)
#define PRM_HAS_TIME_UNIT(x)       ((x)->static_flag & PRM_TIME_UNIT)
#define PRM_DIFFERENT_UNIT(x)      ((x)->static_flag & PRM_DIFFER_UNIT)
#define PRM_IS_FOR_HA_CONTEXT(x)   ((x)->static_flag & PRM_FOR_HA_CONTEXT)
#define PRM_IS_FOR_PL_CONTEXT(x)   ((x)->static_flag & PRM_FOR_PL_CONTEXT)
#define PRM_IS_GET_SERVER(x)       ((x)->static_flag & PRM_GET_SERVER)
#define PRM_IS_DEPRECATED(x)       ((x)->static_flag & PRM_DEPRECATED)
#define PRM_IS_OBSOLETED(x)        ((x)->static_flag & PRM_OBSOLETED)

#define PRM_IS_SET(x)              (((x)->dynamic_flag) & PRM_SET)
#define PRM_DEFAULT_VAL_USED(x)    (((x)->dynamic_flag) & PRM_DEFAULT_USED)
#define PRM_IS_DIFFERENT(x)	   (((x)->dynamic_flag) & PRM_DIFFERENT)
#define PRM_IS_ALLOCATED(x)        (((x)->dynamic_flag) & PRM_ALLOCATED)

/*
* Macros to manipulate bit fields
*/
#define PRM_CLEAR_BIT(this, here)  (here &= ~this)
#define PRM_SET_BIT(this, here)    (here |= this)

#if defined (CS_MODE)
#define PRM_PRINT_QRY_STRING(id) (PRM_IS_DIFFERENT (GET_PRM (id)) && PRM_IS_FOR_QRY_STRING (GET_PRM (id)))
#else
#define PRM_PRINT_QRY_STRING(id) (PRM_IS_FOR_QRY_STRING (GET_PRM (id)))
#endif

/*
 * Other macros
 */
#define PRM_DEFAULT_BUFFER_SIZE 256
#define PRM_REQUEST_CONCURRENCY_PER_CORE 6

/* initial error and integer lists */
static const int int_list_initial[1] = { 0 };
static const int prm_stored_procedure_return_numeric_size_default_arr[] = { 2, 38, 15 };

#if !defined (SERVER_MODE) && !defined (SA_MODE)
#define LOGPB_BUFFER_NPAGES_LOWER 128
#endif /* !defined (SERVER_MODE) && !defined (SA_MODE) */

#if !defined (SERVER_MODE) && !defined (SA_MODE)
#define CSS_MAX_CLIENT_COUNT 4000
#endif /* !defined (SERVER_MODE) && !defined (SA_MODE) */

#if !defined (SERVER_MODE) && !defined (SA_MODE)
typedef enum
{
  PGBUF_DEBUG_NO_PAGE_VALIDATION,
  PGBUF_DEBUG_PAGE_VALIDATION_FETCH,
  PGBUF_DEBUG_PAGE_VALIDATION_FREE,
  PGBUF_DEBUG_PAGE_VALIDATION_ALL
} PGBUF_DEBUG_PAGE_VALIDATION_LEVEL;
#endif /* !defined (SERVER_MODE) && !defined (SA_MODE) */

#if !defined (SERVER_MODE) && !defined (SA_MODE)
#define VACUUM_LOG_BLOCK_PAGES_DEFAULT 0
#define VACUUM_MAX_WORKER_COUNT 0
#endif /* !defined (SERVER_MODE) && !defined (SA_MODE) */

typedef int (*DUP_PRM_FUNC) (void *, SYSPRM_DATATYPE, void *, SYSPRM_DATATYPE);

static int prm_size_to_io_pages (void *out_val, SYSPRM_DATATYPE out_type, void *in_val, SYSPRM_DATATYPE in_type);
static int prm_io_pages_to_size (void *out_val, SYSPRM_DATATYPE out_type, void *in_val, SYSPRM_DATATYPE in_type);

static int prm_size_to_log_pages (void *out_val, SYSPRM_DATATYPE out_type, void *in_val, SYSPRM_DATATYPE in_type);
static int prm_log_pages_to_size (void *out_val, SYSPRM_DATATYPE out_type, void *in_val, SYSPRM_DATATYPE in_type);

static int prm_msec_to_sec (void *out_val, SYSPRM_DATATYPE out_type, void *in_val, SYSPRM_DATATYPE in_type);
static int prm_sec_to_msec (void *out_val, SYSPRM_DATATYPE out_type, void *in_val, SYSPRM_DATATYPE in_type);

static int prm_sec_to_min (void *out_val, SYSPRM_DATATYPE out_type, void *in_val, SYSPRM_DATATYPE in_type);
static int prm_min_to_sec (void *out_val, SYSPRM_DATATYPE out_type, void *in_val, SYSPRM_DATATYPE in_type);

static int prm_equal_to_ori (void *out_val, SYSPRM_DATATYPE out_type, void *in_val, SYSPRM_DATATYPE in_type);
#if defined(SERVER_MODE)
static void update_session_state_from_sys_params (THREAD_ENTRY * thread_p, SESSION_PARAM * session_params);
#endif

#if defined (SERVER_MODE)
/*
 * prm_default_max_connection_worker () - built-in default value of max_connection_worker
 *   return: half of the cores available to the server, but never less than one
 *
 * Note: cubthread::system_core_count () returns 1 on a single core machine and also when the server
 *       is restricted to a single core (taskset, docker --cpuset-cpus, cpu manager, ...). Halving it
 *       without a lower bound gives 0, and a connection pool with no connection worker cannot serve
 *       any client. The lower bound is the lower limit declared for the parameter.
 */
static int
prm_default_max_connection_worker (void)
{
  int half_of_cores;

  half_of_cores = (int) cubthread::system_core_count () / 2;

  return half_of_cores < 1 ? 1 : half_of_cores;
}
#endif /* SERVER_MODE */

static const SYSPRM_PARAM_VALUE NULL_SYSPRM_PARAM_VALUE = { true, {.str = NULL} };


#define PRMV_INT(v)	{false, {.i = (v)}}
#define PRMV_BOOL(v)	{false, {.b = (v)}}
#define PRMV_FLOAT(v)	{false, {.f = (v)}}
#define PRMV_BIGINT(v)	{false, {.bi = (v)}}
#define PRMV_STR(v)	{false, {.str = (v)}}
#define PRMV_INT_LIST(v)	{false, {.integer_list = (v)}}
#define PRMV_NONE	NULL_SYSPRM_PARAM_VALUE

/* *INDENT-OFF* */
SYSPRM_PARAM prm_Def[] = {
#define SYSPRM_DEF(id, name, flags, type, dflt, value, upper, lower, set_dup, get_dup) \
  {id, name, (flags), type, PRM_CLEAR_DYNAMIC_FLAG, dflt, value, upper, lower, (char *) NULL, \
   (DUP_PRM_FUNC) (set_dup), (DUP_PRM_FUNC) (get_dup)},
#include "system_parameter.def"
#undef SYSPRM_DEF
};
#undef PRMV_INT
#undef PRMV_BOOL
#undef PRMV_FLOAT
#undef PRMV_BIGINT
#undef PRMV_STR
#undef PRMV_INT_LIST
#undef PRMV_NONE

/* sorted: the order check below runs on it when compiling, and sysprm_find_id () binary-searches it */
static constexpr const char *prm_Names[] = {
#define SYSPRM_DEF(id, name, ...) name,
#include "system_parameter.def"
#undef SYSPRM_DEF
};

static constexpr char
sysprm_lower (char c)
{
  return (c >= 'A' && c <= 'Z') ? (char) (c - 'A' + 'a') : c;
}

/* the order of system_parameter.def: names compared without case */
static constexpr int
sysprm_compare_names (const char *a, const char *b)
{
  while (*a != '\0' && sysprm_lower (*a) == sysprm_lower (*b))
    {
      a++;
      b++;
    }
  return (unsigned char) sysprm_lower (*a) - (unsigned char) sysprm_lower (*b);
}

static constexpr bool
sysprm_names_are_in_order ()
{
  for (int i = 1; i < PRM_ID_COUNT; i++)
    {
      if (sysprm_compare_names (prm_Names[i - 1], prm_Names[i]) >= 0)
	{
	  return false;
	}
    }
  return true;
}

static_assert (sysprm_names_are_in_order (), "system_parameter.def: put the entry where its name sorts, case ignored");

/* exactly, as the PL server looks names up */
static constexpr bool
sysprm_has_name (const char *name)
{
  for (const char *prm_name : prm_Names)
    {
      const char *a = prm_name, *b = name;

      while (*a != '\0' && *a == *b)
	{
	  a++;
	  b++;
	}
      if (*a == *b)
	{
	  return true;
	}
    }
  return false;
}

/* names the PL server looks up (pl_engine/pl_server/src/main/java/com/cubrid/jsp/SysParam.java), kept in step here */
static_assert (sysprm_has_name ("oracle_style_empty_string"), "update SysParam.java");
static_assert (sysprm_has_name ("compat_numeric_division_scale"), "update SysParam.java");
static_assert (sysprm_has_name ("intl_number_lang"), "update SysParam.java");
static_assert (sysprm_has_name ("intl_date_lang"), "update SysParam.java");
static_assert (sysprm_has_name ("intl_collation"), "update SysParam.java");
static_assert (sysprm_has_name ("timezone"), "update SysParam.java");
static_assert (sysprm_has_name ("oracle_compat_number_behavior"), "update SysParam.java");
static_assert (sysprm_has_name ("stored_procedure_dump_icode"), "update SysParam.java");
static_assert (sysprm_has_name ("numeric_empty_string_as_null"), "update SysParam.java");

/* the id of the parameter named name (case ignored), or PRM_ID_COUNT for an unknown or NULL name */
static PARAM_ID
sysprm_find_id (const char *name)
{
  if (name == NULL)
    {
      return PRM_ID_COUNT;
    }

  const auto less = [] (const char *a, const char *b) { return sysprm_compare_names (a, b) < 0; };
  const auto it = std::lower_bound (std::begin (prm_Names), std::end (prm_Names), name, less);

  if (it == std::end (prm_Names) || less (name, *it))
    {
      return PRM_ID_COUNT;
    }
  return (PARAM_ID) (it - std::begin (prm_Names));
}
/* *INDENT-ON* */

SYSPRM_INDIRECT_POS prm_Def_session_idx[DIM (prm_Def)];

static const int prm_Def_size = (int) (DIM (prm_Def));
#define MAX_SYSTEM_PARAMS  prm_Def_size

static int num_session_parameters = 0;
#define NUM_SESSION_PRM num_session_parameters

/* *INDENT-OFF* */
/* two names of one setting, the old one and the one that replaced it: setting either sets both */
static const struct
{
  PARAM_ID old_id;
  PARAM_ID new_id;
} prm_Same_value_pairs[] = {
  {PRM_ID_SR_NBUFFERS, PRM_ID_SORT_BUFFER_SIZE},
  {PRM_ID_PB_NBUFFERS, PRM_ID_PAGE_BUFFER_SIZE},
  {PRM_ID_BT_OID_NBUFFERS, PRM_ID_BT_OID_BUFFER_SIZE},
  {PRM_ID_LK_TIMEOUT_SECS, PRM_ID_LK_TIMEOUT},
  {PRM_ID_LOG_NBUFFERS, PRM_ID_LOG_BUFFER_SIZE},
  {PRM_ID_LOG_CHECKPOINT_NPAGES, PRM_ID_LOG_CHECKPOINT_SIZE},
  {PRM_ID_LOG_CHECKPOINT_INTERVAL_SECS, PRM_ID_LOG_CHECKPOINT_INTERVAL},
  {PRM_ID_INDEX_SCAN_KEY_BUFFER_PAGES, PRM_ID_INDEX_SCAN_KEY_BUFFER_SIZE},
  {PRM_ID_PAGE_BG_FLUSH_INTERVAL_MSECS, PRM_ID_PAGE_BG_FLUSH_INTERVAL},
  {PRM_ID_MAX_FLUSH_PAGES_PER_SECOND, PRM_ID_MAX_FLUSH_SIZE_PER_SECOND},
  {PRM_ID_PB_SYNC_ON_NFLUSH, PRM_ID_PB_SYNC_ON_FLUSH_SIZE},
  {PRM_ID_HA_APPLYLOGDB_MAX_COMMIT_INTERVAL_IN_MSECS, PRM_ID_HA_APPLYLOGDB_MAX_COMMIT_INTERVAL},
  {PRM_ID_SQL_TRACE_SLOW_MSECS, PRM_ID_SQL_TRACE_SLOW},
  {PRM_ID_JAVA_STORED_PROCEDURE, PRM_ID_STORED_PROCEDURE},
  {PRM_ID_JAVA_STORED_PROCEDURE_PORT, PRM_ID_STORED_PROCEDURE_PORT},
  {PRM_ID_JAVA_STORED_PROCEDURE_JVM_OPTIONS, PRM_ID_STORED_PROCEDURE_JVM_OPTIONS},
  {PRM_ID_JAVA_STORED_PROCEDURE_DEBUG, PRM_ID_STORED_PROCEDURE_DEBUG},
  {PRM_ID_JAVA_STORED_PROCEDURE_UDS, PRM_ID_STORED_PROCEDURE_UDS},
};
/* *INDENT-ON* */


#if defined (CS_MODE)
/*
 * Session parameters should be cached with the default values or the values
 * loaded from cubrid.conf file. When a new client connects to CAS, it should
 * reload these parameters (because some may be changed by previous clients)
 */
SESSION_PARAM *cached_session_parameters = NULL;
#endif /* CS_MODE */

#if defined (CS_MODE) && defined (MULTI_CONN_TO_A_SERVER)
/*
 * session parameter values of the sub-client of the current thread (see sysprm_set_sub_client_session_parameters ())
 *
 * TODO: It is read by prm_get_* () for every session parameter, and in a shared library each access may call
 *       __tls_get_addr () (general-dynamic TLS model). If it matters on hot paths (e.g., parser, type conversion),
 *       consider __attribute__ ((tls_model ("initial-exec"))) for this variable only. It is small (a pointer), so
 *       it fits in the static TLS surplus even when libcubridcs is loaded by dlopen () (e.g., the cubrid utility).
 *       Do not apply initial-exec to the whole library for that reason.
 */
CUB_THREAD_LOCAL SESSION_PARAM *sysprm_Sub_client_session_params = NULL;
#define PRM_SUB_CLIENT_SESSION_PARAM(id) (&sysprm_Sub_client_session_params[prm_Def_session_idx[(id)]])
#endif

/*
 * Keyword searches do a intl_mbs_ncasecmp(), using the LENGTH OF THE TABLE KEY
 * as the limit, so make sure that overlapping keywords are ordered
 * correctly.  For example, make sure that "yes" precedes "y".
 */

typedef struct keyval KEYVAL;
struct keyval
{
  const char *key;
  int val;
};

static const KEYVAL boolean_words[] = {
  {"yes", 1},
  {"y", 1},
  {"1", 1},
  {"true", 1},
  {"on", 1},
  {"no", 0},
  {"n", 0},
  {"0", 0},
  {"false", 0},
  {"off", 0}
};

static const KEYVAL er_log_level_words[] = {
  {"fatal", ER_FATAL_ERROR_SEVERITY},
  {"error", ER_ERROR_SEVERITY},
  {"syntax", ER_SYNTAX_ERROR_SEVERITY},
  {"warning", ER_WARNING_SEVERITY},
  {"notification", ER_NOTIFICATION_SEVERITY}
};

static const KEYVAL isolation_level_words[] = {
  {"tran_serializable", TRAN_SERIALIZABLE},
  {"tran_no_phantom_read", TRAN_SERIALIZABLE},

  {"tran_rep_class_rep_instance", TRAN_REPEATABLE_READ},
  {"tran_rep_read", TRAN_REPEATABLE_READ},
  {"tran_rep_class_commit_instance", TRAN_READ_COMMITTED},
  {"tran_read_committed", TRAN_READ_COMMITTED},
  {"tran_cursor_stability", TRAN_READ_COMMITTED},

  {"serializable", TRAN_SERIALIZABLE},
  {"no_phantom_read", TRAN_SERIALIZABLE},

  {"rep_class_rep_instance", TRAN_REPEATABLE_READ},
  {"rep_read", TRAN_REPEATABLE_READ},
  {"rep_class_commit_instance", TRAN_READ_COMMITTED},
  {"read_committed", TRAN_READ_COMMITTED},
  {"cursor_stability", TRAN_READ_COMMITTED},
};

static const KEYVAL pgbuf_debug_page_validation_level_words[] = {
  {"fetch", PGBUF_DEBUG_PAGE_VALIDATION_FETCH},
  {"free", PGBUF_DEBUG_PAGE_VALIDATION_FREE},
  {"all", PGBUF_DEBUG_PAGE_VALIDATION_ALL}
};

static const KEYVAL null_words[] = {
  {"null", 0},
  {"0", 0}
};

static const KEYVAL index_sort_method_words[] = {
  {"auto", INDEX_SORT_METHOD_AUTO},
  {"radix", INDEX_SORT_METHOD_RADIX},
  {"compare", INDEX_SORT_METHOD_COMPARE}
};

static const KEYVAL ha_mode_words[] = {
  {HA_MODE_OFF_STR, HA_MODE_OFF},
  {"no", HA_MODE_OFF},
  {"n", HA_MODE_OFF},
  {"0", HA_MODE_OFF},
  {"false", HA_MODE_OFF},
  {"off", HA_MODE_OFF},
  {"yes", HA_MODE_FAIL_BACK},
  {"y", HA_MODE_FAIL_BACK},
  {"1", HA_MODE_FAIL_BACK},
  {"true", HA_MODE_FAIL_BACK},
  {"on", HA_MODE_FAIL_BACK},
  /* {HA_MODE_FAIL_OVER_STR, HA_MODE_FAIL_OVER}, *//* unused */
  {HA_MODE_FAIL_BACK_STR, HA_MODE_FAIL_BACK},
  /* {HA_MODE_LAZY_BACK_STR, HA_MODE_LAZY_BACK}, *//* not implemented yet */
  {HA_MODE_ROLE_CHANGE_STR, HA_MODE_ROLE_CHANGE},
  {"r", HA_MODE_REPLICA},
  {"repl", HA_MODE_REPLICA},
  {"replica", HA_MODE_REPLICA},
  {"2", HA_MODE_REPLICA}
};

static const KEYVAL ha_server_state_words[] = {
  {HA_SERVER_STATE_IDLE_STR, HA_SERVER_STATE_IDLE},
  {HA_SERVER_STATE_ACTIVE_STR, HA_SERVER_STATE_ACTIVE},
  {HA_SERVER_STATE_TO_BE_ACTIVE_STR, HA_SERVER_STATE_TO_BE_ACTIVE},
  {HA_SERVER_STATE_STANDBY_STR, HA_SERVER_STATE_STANDBY},
  {HA_SERVER_STATE_TO_BE_STANDBY_STR, HA_SERVER_STATE_TO_BE_STANDBY},
  {HA_SERVER_STATE_MAINTENANCE_STR, HA_SERVER_STATE_MAINTENANCE},
  {HA_SERVER_STATE_DEAD_STR, HA_SERVER_STATE_DEAD}
};

static const KEYVAL ha_log_applier_state_words[] = {
  {HA_LOG_APPLIER_STATE_UNREGISTERED_STR, HA_LOG_APPLIER_STATE_UNREGISTERED},
  {HA_LOG_APPLIER_STATE_RECOVERING_STR, HA_LOG_APPLIER_STATE_RECOVERING},
  {HA_LOG_APPLIER_STATE_WORKING_STR, HA_LOG_APPLIER_STATE_WORKING},
  {HA_LOG_APPLIER_STATE_DONE_STR, HA_LOG_APPLIER_STATE_DONE},
  {HA_LOG_APPLIER_STATE_ERROR_STR, HA_LOG_APPLIER_STATE_ERROR}
};

static const KEYVAL compat_words[] = {
  {"cubrid", COMPAT_CUBRID},
  {"default", COMPAT_CUBRID},
  {"mysql", COMPAT_MYSQL},
  {"oracle", COMPAT_ORACLE}
};

static const KEYVAL check_peer_alive_words[] = {
  {"none", CSS_CHECK_PEER_ALIVE_NONE},
  {"server_only", CSS_CHECK_PEER_ALIVE_SERVER_ONLY},
  {"client_only", CSS_CHECK_PEER_ALIVE_CLIENT_ONLY},
  {"both", CSS_CHECK_PEER_ALIVE_BOTH},
};

static const KEYVAL query_trace_format_words[] = {
  {"text", QUERY_TRACE_TEXT},
  {"json", QUERY_TRACE_JSON},
};

static const KEYVAL fi_test_words[] = {
  {"recovery", FI_GROUP_RECOVERY},
};

static const KEYVAL ha_repl_filter_type_words[] = {
  {"none", REPL_FILTER_NONE},
  {"include_table", REPL_FILTER_INCLUDE_TBL},
  {"exclude_table", REPL_FILTER_EXCLUDE_TBL}
};

static const KEYVAL tde_algorithm_words[] = {
  /* {"none", TDE_ALGORITHM_NONE}, */
  {"aes", TDE_ALGORITHM_AES},
  {"aria", TDE_ALGORITHM_ARIA}
};

/* *INDENT-OFF* */
using namespace cubregex;
static const KEYVAL regexp_engine_words[] = {
  {get_engine_name(engine_type::LIB_CPPSTD), engine_type::LIB_CPPSTD},
  {get_engine_name(engine_type::LIB_RE2), engine_type::LIB_RE2}
};
/* *INDENT-ON* */

/* *INDENT-OFF* */
/* the value compat_mode gives a parameter in each mode; NULL sets its default */
static const struct
{
  PARAM_ID id;
  const char *value[COMPAT_ORACLE + 1];
} prm_Compat_mode_values[] = {
  /*                                         COMPAT_CUBRID, COMPAT_MYSQL, COMPAT_ORACLE */
  {PRM_ID_ANSI_QUOTES,                      {NULL,          "no",         NULL}},
  {PRM_ID_ORACLE_STYLE_EMPTY_STRING,        {NULL,          NULL,         "yes"}},
  {PRM_ID_ORACLE_STYLE_OUTERJOIN,           {NULL,          NULL,         "yes"}},
  {PRM_ID_PIPES_AS_CONCAT,                  {NULL,          "no",         NULL}},
  /* Oracle's trigger correlation names are not yet supported. */
  {PRM_ID_MYSQL_TRIGGER_CORRELATION_NAMES,  {NULL,          "yes",        NULL}},
  {PRM_ID_REQUIRE_LIKE_ESCAPE_CHARACTER,    {NULL,          "yes",        NULL}},
  {PRM_ID_NO_BACKSLASH_ESCAPES,             {NULL,          "no",         NULL}},
  /* COMPAT_ORACLE: leave it in cubrid mode for now */
  {PRM_ID_ADD_COLUMN_UPDATE_HARD_DEFAULT,   {NULL,          "yes",        NULL}},
  {PRM_ID_RETURN_NULL_ON_FUNCTION_ERRORS,   {NULL,          "yes",        NULL}},
  {PRM_ID_PLUS_AS_CONCAT,                   {"yes",         "no",         NULL}},
};
/* *INDENT-ON* */

static const int call_stack_dump_error_codes[] = {
  ER_GENERIC_ERROR,
  ER_IO_FORMAT_BAD_NPAGES,
  ER_IO_READ,
  ER_IO_WRITE,
  ER_PB_BAD_PAGEID,
  ER_PB_UNFIXED_PAGEPTR,
  ER_DISK_UNKNOWN_SECTOR,
  ER_DISK_UNKNOWN_PAGE,
  ER_SP_BAD_INSERTION_SLOT,
  ER_SP_UNKNOWN_SLOTID,
  ER_HEAP_UNKNOWN_OBJECT,
  ER_HEAP_BAD_RELOCATION_RECORD,
  ER_HEAP_OOS_BAD_INLINE_HEADER,
  ER_HEAP_OOS_CORRUPTED_RECORD,
  ER_HEAP_OOS_INVALID_ARGUMENT,
  ER_HEAP_BAD_OBJECT_TYPE,
  ER_HEAP_OVFADDRESS_CORRUPTED,
  ER_LK_PAGE_TIMEOUT,
  ER_LOG_READ,
  ER_LOG_WRITE,
  ER_LOG_PAGE_CORRUPTED,
  ER_LOG_REDO_INTERFACE,
  ER_LOG_MAYNEED_MEDIA_RECOVERY,
  ER_LOG_NOTIN_ARCHIVE,
  ER_TF_BUFFER_UNDERFLOW,
  ER_TF_BUFFER_OVERFLOW,
  ER_BTREE_UNKNOWN_KEY,
  ER_CT_INVALID_CLASSID,
  ER_CT_UNKNOWN_REPRID,
  ER_CT_INVALID_REPRID,
  ER_FILE_ALLOC_NOPAGES,
  ER_FILE_TABLE_CORRUPTED,
  ER_PAGE_LATCH_TIMEDOUT,
  ER_PAGE_LATCH_ABORTED,
  ER_PARTITION_WORK_FAILED,
  ER_PARTITION_NOT_EXIST,
  ER_FILE_TABLE_OVERFLOW,
  ER_HA_GENERIC_ERROR,
  ER_DESC_ISCAN_ABORTED,
  ER_SP_INVALID_HEADER,
  ER_LOG_CHECKPOINT_SKIP_INVALID_PAGE
};

typedef enum
{
  PRM_PRINT_NONE = 0,
  PRM_PRINT_NAME
} PRM_PRINT_MODE;

typedef enum
{
  PRM_PRINT_CURR_VAL = 0,
  PRM_PRINT_DEFAULT_VAL
} PRM_PRINT_VALUE_MODE;

static int prm_print (const SYSPRM_PARAM * prm, char *buf, size_t len, PRM_PRINT_MODE print_mode,
		      PRM_PRINT_VALUE_MODE print_value_mode);
static int sysprm_load_and_init_internal (const char *db_name, const char *conf_file, bool reload,
					  const int load_flags);
static void prm_check_environment (void);
static void prm_set_from_environment (SYSPRM_PARAM * prm);
#if defined(_ENABLE_SYSTEM_PARAMS_CHECK_)
static int prm_check_parameters (void);
#endif
#if !defined (SERVER_MODE)
static SYSPRM_ERR sysprm_validate_escape_char_parameters (const SYSPRM_ASSIGN_VALUE * assignment_list);
#endif
static int prm_load_by_section (INI_TABLE * ini, const char *section, bool ignore_section, bool reload,
				const char *file, const int load_flags, bool ignore_case, bool is_common_section);
static int prm_read_and_parse_ini_file (const char *prm_file_name, const char *db_name, const bool reload,
					const int load_flags);
#if defined (SERVER_MODE)
static void prm_ini_take_ha_node_lists (INI_TABLE * ini, const char *section, bool ignore_case, char *node_list,
					size_t node_size, char *replica_list, size_t replica_size);
#endif /* SERVER_MODE */
static void prm_report_bad_entry (const char *key, int line, int err, const char *where);
static SYSPRM_ERR sysprm_get_param_range (SYSPRM_PARAM * prm, void *min, void *max);
static int prm_check_range (SYSPRM_PARAM * prm, void *value);
#if defined (SERVER_MODE)
static SYSPRM_ERR prm_check_stored_range (const SYSPRM_PARAM * prm, const SYSPRM_VALUE * value);
#endif /* SERVER_MODE */
static int prm_set (SYSPRM_PARAM * prm, const char *value, bool set_flag);
static int prm_set_force (SYSPRM_PARAM * prm, const char *value);
static int prm_set_default (SYSPRM_PARAM * prm);
static SYSPRM_PARAM *prm_find (const char *pname, const char *section);
static const KEYVAL *prm_keyword (int val, const char *name, const KEYVAL * tbl, int dim);
static void prm_tune_parameters (void);
static int prm_compound_has_changed (SYSPRM_PARAM * prm, bool set_flag);
static void prm_set_compat_mode_values (const SYSPRM_PARAM * compat_mode_prm, bool set_flag);
static int prm_get_next_param_value (char **data, char **prm, char **value);
static int sysprm_compare_values (SYSPRM_PARAM * prm);
static void sysprm_set_sysprm_value_from_parameter (SYSPRM_VALUE * prm_value, SYSPRM_PARAM * prm);
static SESSION_PARAM *sysprm_alloc_session_parameters (void);
static SYSPRM_ERR sysprm_generate_new_value (SYSPRM_PARAM * prm, const char *value, bool check,
					     SYSPRM_VALUE * new_value);
static int sysprm_set_value (SYSPRM_PARAM * prm, SYSPRM_VALUE value, bool set_flag, bool duplicate);
static void sysprm_set_system_parameter_value (SYSPRM_PARAM * prm, SYSPRM_VALUE value, bool set_flag);
static int sysprm_print_sysprm_value (PARAM_ID prm_id, SYSPRM_VALUE value, char *buf, size_t len,
				      PRM_PRINT_MODE print_mode);

static void sysprm_update_flag_different (SYSPRM_PARAM * prm);
#if defined(UNUSED_FUNCTIONS)
static void sysprm_update_flag_allocated (SYSPRM_PARAM * prm);
#endif
static void sysprm_update_session_prm_flag_allocated (SESSION_PARAM * prm);
static int sysprm_copy_session_param (SESSION_PARAM * dst, const SESSION_PARAM * src);
static int sysprm_fill_session_parameters (SESSION_PARAM * session_params, const SESSION_PARAM * fill_from,
					   const bool * filled);
static PARAM_ID sysprm_next_session_param (int prm_id);

static void sysprm_clear_sysprm_value (SYSPRM_VALUE * value, SYSPRM_DATATYPE datatype);
static char *sysprm_pack_sysprm_value (char *ptr, SYSPRM_VALUE value, SYSPRM_DATATYPE datatype);
static int sysprm_packed_sysprm_value_length (SYSPRM_VALUE value, SYSPRM_DATATYPE datatype, int offset);
static char *sysprm_unpack_sysprm_value (char *ptr, SYSPRM_VALUE * value, SYSPRM_DATATYPE datatype);
static char *sysprm_pack_named_value (char *ptr, PARAM_ID prm_id, SYSPRM_VALUE value);
static int sysprm_packed_named_value_length (PARAM_ID prm_id, SYSPRM_VALUE value, int offset);
static PARAM_ID sysprm_unpack_named_value (char **ptr, SYSPRM_VALUE * value, PARAM_ID expected);

static bool prm_set_default_internal (SYSPRM_PARAM * prm);
static int sysprm_set_value_internal (SYSPRM_PARAM * prm, SYSPRM_VALUE value, bool set_flag, bool duplicate);
static SYSPRM_PARAM *sysprm_find_same_value_partner (const SYSPRM_PARAM * prm);
static void sysprm_release_replaced_value (void *value);
static void sysprm_free_replaced_values (void);

#if defined (SERVER_MODE) || (defined (CS_MODE) && defined (MULTI_CONN_TO_A_SERVER))
static SYSPRM_ERR sysprm_set_session_parameter_value (SESSION_PARAM * session_parameter, SYSPRM_VALUE value);
static SYSPRM_ERR sysprm_set_session_parameter_default (SESSION_PARAM * session_parameter, PARAM_ID prm_id);
#endif /* SERVER_MODE */
#if defined (CS_MODE) && defined (MULTI_CONN_TO_A_SERVER)
static bool sysprm_set_sub_client_session_value (PARAM_ID prm_id, SYSPRM_VALUE value);
#endif

#if defined (CS_MODE)
static void sysprm_update_cached_session_param_val (const PARAM_ID prm_id);
#endif

#if defined (SA_MODE) || defined (SERVER_MODE)
static void init_server_timezone_parameter (void);
#endif

/* conf files that have been loaded */
#define MAX_NUM_OF_PRM_FILES_LOADED	(10)
typedef struct
{
  char *conf_path;
  char *db_name;
} conf_file_n_db_name_map;
struct prm_config_files_loaded
{
private:
  conf_file_n_db_name_map m_loaded[MAX_NUM_OF_PRM_FILES_LOADED];
  int m_used;

public:
    prm_config_files_loaded ()
  {
    m_used = 0;
  }

   ~prm_config_files_loaded ()
  {
    clear ();
  }

  void clear ()
  {
    assert (m_used >= 0 && m_used <= MAX_NUM_OF_PRM_FILES_LOADED);
    while (m_used > 0)
      {
	m_used--;
	if (m_loaded[m_used].conf_path)
	  {
	    free_and_init (m_loaded[m_used].conf_path);
	  }
	if (m_loaded[m_used].db_name)
	  {
	    free_and_init (m_loaded[m_used].db_name);
	  }
      }
  }

  void add (const char *conf_path, const char *db_name)
  {
    assert (conf_path != NULL);
    assert (m_used >= 0);

    for (int i = 0; i < m_used; i++)
      {
	if (m_loaded[i].conf_path != NULL && strcmp (conf_path, m_loaded[i].conf_path) == 0)
	  {
	    if (db_name)
	      {
		if (m_loaded[i].db_name != NULL && strcmp (db_name, m_loaded[i].db_name) == 0)
		  {
		    return;
		  }
	      }
	    else if (m_loaded[i].db_name == NULL)
	      {
		return;
	      }
	  }
      }

    if (m_used < MAX_NUM_OF_PRM_FILES_LOADED)
      {
	assert (m_loaded[m_used].conf_path == NULL);

	m_loaded[m_used].conf_path = strdup (conf_path);
	m_loaded[m_used].db_name = db_name ? strdup (db_name) : NULL;
	m_used++;
      }
  }

  void dump (FILE * fp)
  {
    assert (m_used >= 0 && m_used <= MAX_NUM_OF_PRM_FILES_LOADED);

    for (int i = 0; i < m_used; i++)
      {
	assert (m_loaded[i].conf_path != NULL);

	fprintf (fp, "# %s", m_loaded[i].conf_path);
	if (m_loaded[i].db_name)
	  {
	    fprintf (fp, " [@%s]\n", m_loaded[i].db_name);
	  }
	else
	  {
	    fprintf (fp, "\n");
	  }
      }
  }
};				// struct prm_config_files_loaded

static struct prm_config_files_loaded prm_file_has_been_loaded;

/*
 * sysprm_dump_parameters - Print out current system parameters
 *   return: none
 *   fp(in): file descriptor to save results
 *   pmarker(in): prefix marker
 *   in_flags(in): combination of bit flags you want to dump 
 *   if_cond(in): dumping condition of including flags (OR, AND)
 *   out_flags(in): combination of bit flags that you want to exclude from the dump
 *   of_cond(in): dumping condition of excluding flags (OR, AND)
 *   old_style(in): print in the old sytle
 */
void
sysprm_dump_parameters (FILE * fp, char pmarker, unsigned int in_flags, SYSPRM_DUMP_CONDITION if_cond,
			unsigned int out_flags, SYSPRM_DUMP_CONDITION of_cond, bool old_style)
{
  char buf[LINE_MAX], tmpbuf[LINE_MAX];
  int i;
  const SYSPRM_PARAM *prm;
  char dmarker;
  char *ptr;

  fprintf (fp, "#\n# cubrid.conf\n#\n\n");
  fprintf (fp, "# system parameters were loaded from the files ([@section])\n");

  prm_file_has_been_loaded.dump (fp);

  fprintf (fp, "\n# system parameters\n");
  for (i = 0; i < MAX_SYSTEM_PARAMS; i++)
    {
      prm = GET_PRM (i);

      if (PRM_IS_OBSOLETED (prm))
	{
	  continue;
	}

      /* skip matched excluding flags */
      if (of_cond == PRM_OR_CONDITION && (prm->static_flag & out_flags))
	{
	  continue;
	}
      else if (of_cond == PRM_AND_CONDITION && ((prm->static_flag & out_flags) == out_flags))
	{
	  continue;
	}

      /* skip unmatched including flags */
      if (if_cond == PRM_OR_CONDITION && !(prm->static_flag | in_flags))
	{
	  continue;
	}
      else if (if_cond == PRM_AND_CONDITION && ((prm->static_flag & in_flags) != in_flags))
	{
	  continue;
	}

      prm_print (prm, buf, LINE_MAX, PRM_PRINT_NAME, PRM_PRINT_CURR_VAL);
      prm_print (prm, tmpbuf, LINE_MAX, PRM_PRINT_NONE, PRM_PRINT_DEFAULT_VAL);

      /* check if it is different from the default value */
      dmarker = ' ';
      ptr = strchr (buf, '=');
      if (ptr != NULL && strcmp (ptr + 1, tmpbuf) != 0)
	{
	  dmarker = '*';
	}

      if (old_style)
	{
	  fprintf (fp, "%s\n", buf);
	}
      else
	{
	  fprintf (fp, "[%c%c] %s (%s)\n", pmarker, dmarker, buf, tmpbuf);
	}
    }
}

/*
 * sysprm_set_er_log_file -
 *   return: void
 *   base_db_name(in): database name
 *
 */
void
sysprm_set_er_log_file (const char *db_name)
{
  char *s, *base_db_name;
  char local_db_name[DB_MAX_IDENTIFIER_LENGTH];
  time_t log_time;
  struct tm log_tm, *log_tm_p = &log_tm;
  char error_log_name[PATH_MAX];

  if (db_name == NULL)
    {
      return;
    }

  if (PRM_IS_SET (GET_PRM (PRM_ID_ER_LOG_FILE)))
    {
      return;
    }

  strncpy_bufsize (local_db_name, db_name);
  s = strchr (local_db_name, '@');
  if (s)
    {
      *s = '\0';
    }
  base_db_name = basename ((char *) local_db_name);
  if (base_db_name == NULL)
    {
      return;
    }

  log_time = time (NULL);
  log_tm_p = localtime_r (&log_time, &log_tm);
  if (log_tm_p != NULL)
    {
      snprintf (error_log_name, PATH_MAX - 1, "%s%c%s_%04d%02d%02d_%02d%02d.err", ER_LOG_FILE_DIR, PATH_SEPARATOR,
		base_db_name, log_tm_p->tm_year + 1900, log_tm_p->tm_mon + 1, log_tm_p->tm_mday, log_tm_p->tm_hour,
		log_tm_p->tm_min);
      prm_set (GET_PRM (PRM_ID_ER_LOG_FILE), error_log_name, true);
    }
}

#if defined (CS_MODE)
void
sysprm_load_session_parameters ()
{
  /* cache session parameters */
  if (cached_session_parameters != NULL)
    {
      /* free previous cache */
      sysprm_free_session_parameters (&cached_session_parameters);
    }
  cached_session_parameters = sysprm_alloc_session_parameters ();
  if (cached_session_parameters != NULL)
    {
      (void) sysprm_fill_session_parameters (cached_session_parameters, NULL, NULL);
    }
}
#endif /* CS_MODE */

/*
 * sysprm_load_and_init_internal - Read system parameters from the init files
 *   return: NO_ERROR or ER_FAILED
 *   db_name(in): database name
 *   conf_file(in): config file
 *   reload(in):
 *   load_flags(in):
 *
 * Note: Parameters would be tuned and forced according to the internal rules.
 */
static int
sysprm_load_and_init_internal (const char *db_name, const char *conf_file, bool reload, const int load_flags)
{
  char *base_db_name = NULL;
  const char *file_path_ptr = NULL;
  char file_being_dealt_with[PATH_MAX];
  char local_db_name[DB_MAX_IDENTIFIER_LENGTH];
  int i;
  struct stat stat_buf;
  int r = NO_ERROR;
  char *s;

  if (reload)
    {
      for (i = 0; i < MAX_SYSTEM_PARAMS; i++)
	{
	  if (PRM_IS_RELOADABLE (GET_PRM (i)))
	    {
	      if (prm_set_default (GET_PRM (i)) != PRM_ERR_NO_ERROR)
		{
		  GET_PRM (i)->value = NULL_SYSPRM_PARAM_VALUE;
		}
	    }
	}
    }

  if (db_name == NULL)
    {
      /* initialize message catalog at here because there could be a code path that did not call msgcat_init() before */
      if (msgcat_init () != NO_ERROR)
	{
	  return ER_FAILED;
	}
      base_db_name = NULL;
    }
  else
    {
      strncpy_bufsize (local_db_name, db_name);
      s = strchr (local_db_name, '@');
      if (s)
	{
	  *s = '\0';
	}
      base_db_name = basename ((char *) local_db_name);
    }

#if !defined (CS_MODE)
  if (base_db_name != NULL && reload == false)
    {
      sysprm_set_er_log_file (base_db_name);
    }
#endif /* !CS_MODE */

  /*
   * Read installation configuration file - $CUBRID/conf/cubrid.conf
   * or use conf_file if exist
   */

  if (conf_file == NULL)
    {
      /* use environment variable's value if exist */
      conf_file = envvar_get ("CONF_FILE");
      if (conf_file != NULL && *conf_file == '\0')
	{
	  conf_file = NULL;
	}
    }

  if (conf_file != NULL)
    {
      /* use user specified config path and file */
      file_path_ptr = conf_file;
    }
  else
    {
      envvar_confdir_file (file_being_dealt_with, PATH_MAX, sysprm_conf_file_name);
      file_path_ptr = file_being_dealt_with;
    }

  if (stat (file_path_ptr, &stat_buf) != 0)
    {
      fprintf (stderr, msgcat_message (MSGCAT_CATALOG_CUBRID, MSGCAT_SET_PARAMETERS, PRM_ERR_CANT_ACCESS),
	       file_path_ptr, strerror (errno));
    }
  else
    {
      r = prm_read_and_parse_ini_file (file_path_ptr, base_db_name, reload, load_flags | SYSPRM_IGNORE_HA);
      if (r != NO_ERROR)
	{
	  return r;
	}
    }

  if (prm_get_integer_value (PRM_ID_HA_MODE) != HA_MODE_OFF)
    {
      /* use environment variable's value if exist */
      conf_file = envvar_get ("HA_CONF_FILE");
      if (conf_file != NULL && conf_file[0] != '\0')
	{
	  file_path_ptr = conf_file;
	}
      else
	{
	  envvar_confdir_file (file_being_dealt_with, PATH_MAX, sysprm_ha_conf_file_name);
	  file_path_ptr = file_being_dealt_with;
	}
      if (stat (file_path_ptr, &stat_buf) == 0)
	{
	  r = prm_read_and_parse_ini_file (file_path_ptr, NULL, reload, load_flags);
	  if (r != NO_ERROR)
	    {
	      return r;
	    }
	}
    }

  /*
   * If a parameter is not given, set it by default
   */
  for (i = 0; i < MAX_SYSTEM_PARAMS; i++)
    {
      if (!PRM_IS_SET (GET_PRM (i)) && !PRM_IS_OBSOLETED (GET_PRM (i)))
	{
	  if (prm_set_default (GET_PRM (i)) != PRM_ERR_NO_ERROR)
	    {
	      fprintf (stderr, msgcat_message (MSGCAT_CATALOG_CUBRID, MSGCAT_SET_PARAMETERS, PRM_ERR_NO_VALUE),
		       GET_PRM (i)->name);
	      assert (0);
	      return ER_FAILED;
	    }
	}
    }

#if defined (SA_MODE) || defined (SERVER_MODE)
  init_server_timezone_parameter ();
#endif

  /*
   * Perform system parameter check and tuning.
   */
  prm_check_environment ();
  prm_tune_parameters ();
#if defined(_ENABLE_SYSTEM_PARAMS_CHECK_)
  if (prm_check_parameters () != NO_ERROR)
    {
      return ER_FAILED;
    }
#endif

  /*
   * Perform forced system parameter setting.
   */
  for (i = 0; i < MAX_SYSTEM_PARAMS; i++)
    {
      if (GET_PRM (i)->force_value)
	{
	  prm_set (GET_PRM (i), GET_PRM (i)->force_value, false);
	}
    }

#if 0
  if (envvar_get ("PARAM_DUMP"))
    {
      sysprm_dump_parameters (stdout, ' ', PRM_ALL_FLAGS, SYSPRM_OR_CONDITION, PRM_EMPTY_FLAG, SYSPRM_OR_CONDITION,
			      false);
    }
#endif

  intl_Mbs_support = prm_get_bool_value (PRM_ID_INTL_MBS_SUPPORT);
  intl_String_validation = prm_get_bool_value (PRM_ID_INTL_CHECK_INPUT_STRING);

  /* count the number of session parameters */
  if (num_session_parameters == 0)
    {
      for (i = 0; i < MAX_SYSTEM_PARAMS; i++)
	{
	  prm_Def_session_idx[i] = (PRM_IS_FOR_SESSION (GET_PRM (i))) ? num_session_parameters++ : -1;
	}
    }

#if defined (CS_MODE)
  sysprm_load_session_parameters ();
#endif /* CS_MODE */

#if !defined(NDEBUG)
  /* verify flags are not incorrect or confusing */
  for (i = 0; i < MAX_SYSTEM_PARAMS; i++)
    {
      SYSPRM_PARAM *prm = GET_PRM (i);

      /* the session tests read prm_Session_flags, so these flags must not change at run time */
      assert ((prm->static_flag & SERVER_SESSION_MASK) == prm_Session_flags[i]);
      if (PRM_IS_FOR_SESSION (prm) && (!PRM_IS_FOR_CLIENT (prm) || !PRM_USER_CAN_CHANGE (prm)))
	{
	  /* session parameters can only be parameters for client that are changeable on-line */
	  assert (0);
	}
      if (PRM_IS_FOR_SESSION (prm) && PRM_IS_HIDDEN (prm))
	{
	  /* hidden parameters are not allowed to use PRM_FOR_SESSION flag */
	  assert (0);
	}
      if (PRM_CLIENT_SESSION_ONLY (prm) && (!PRM_IS_FOR_SERVER (prm) || !PRM_IS_FOR_SESSION (prm)))
	{
	  /* client session only makes sense if the parameter is for session and for server */
	  assert (0);
	}
      if (PRM_USER_CAN_CHANGE (prm) && PRM_TEST_CHANGE_ONLY (prm))
	{
	  /* do not set both parameters: USER_CHANGE: the user can change parameter value on-line TEST_CHANGE: for QA
	   * only */
	  assert (0);
	}
      if (PRM_IS_GET_SERVER (prm) && (PRM_IS_FOR_SESSION (prm) || PRM_IS_HIDDEN (prm)))
	{
	  /* session and hidden parameters are not allowed to use PRM_GET_SERVER flag */
	  assert (0);
	}
      if (PRM_IS_GET_SERVER (prm)
	  && (!PRM_IS_FOR_CLIENT (prm) || !PRM_IS_FOR_SERVER (prm) || !PRM_USER_CAN_CHANGE (prm)))
	{
	  /* Note that PRM_GET_SERVER flag only can be set if the parameter has PRM_FOR_CLIENT, PRM_FOR_SERVER, and
	   * PRM_USER_CHANGE flags. */
	  assert (0);
	}
    }
#endif

  return NO_ERROR;
}

/*
 * sysprm_load_and_init - Read system parameters from the init files
 *   return: NO_ERROR or ER_FAILED
 *   db_name(in): database name
 *   conf_file(in): config file
 *
 */
int
sysprm_load_and_init (const char *db_name, const char *conf_file, const int load_flags)
{
  return sysprm_load_and_init_internal (db_name, conf_file, false, load_flags);
}

/*
 * sysprm_load_and_init_client - Read system parameters from the init files
 *				 (client version)
 *   return: NO_ERROR or ER_FAILED
 *   db_name(in): database name
 *   conf_file(in): config file
 *
 */
int
sysprm_load_and_init_client (const char *db_name, const char *conf_file)
{
  return sysprm_load_and_init_internal (db_name, conf_file, false, SYSPRM_LOAD_ALL);
}

/*
 * sysprm_reload_and_init - Read system parameters from the init files
 *   return: NO_ERROR or ER_FAILED
 *   db_name(in): database name
 *   conf_file(in): config file
 *
 */
int
sysprm_reload_and_init (const char *db_name, const char *conf_file)
{
  return sysprm_load_and_init_internal (db_name, conf_file, true, SYSPRM_LOAD_ALL);
}

#if defined (SERVER_MODE)
/*
 * prm_file_stamp () - what tells whether a parameter file has changed
 *   return: false when there is no such file
 *   path(in): the file
 *   stamp(out): the file's path, size and modification time
 *   stamp_size(in): size of stamp
 */
static bool
prm_file_stamp (const char *path, char *stamp, size_t stamp_size)
{
  struct stat st;

  stamp[0] = '\0';
  if (stat (path, &st) != 0)
    {
      return false;
    }
#if defined (WINDOWS)
  snprintf (stamp, stamp_size, "%s|%lld|%lld", path, (long long) st.st_size, (long long) st.st_mtime);
#else
  snprintf (stamp, stamp_size, "%s|%lld|%lld|%lld|%lld.%09ld", path, (long long) st.st_dev, (long long) st.st_ino,
	    (long long) st.st_size, (long long) st.st_mtim.tv_sec, (long) st.st_mtim.tv_nsec);
#endif
  return true;
}

/*
 * sysprm_read_ha_node_lists () - read ha_node_list and ha_replica_list as the
 *   parameter files and the environment have them now
 *   return: NO_ERROR, or ER_FAILED when the HA configuration file cannot be read
 *           or a list does not fit
 *   db_name(in): the database, for its section of cubrid.conf
 *   node_list(out): ha_node_list, empty when not set
 *   node_size(in): size of node_list
 *   replica_list(out): ha_replica_list, empty when not set
 *   replica_size(in): size of replica_list
 *
 * Note: the lists are taken as sysprm_load_and_init_internal () sets them in
 *   cub_master and the other HA processes (the server's own load skips
 *   ha_replica_list, a client parameter): from cubrid.conf, then the HA
 *   configuration file, each by section in the order
 *   prm_read_and_parse_ini_file () goes through them, then the environment; a
 *   later one wins. The files are parsed again only when one of them changed.
 */
int
sysprm_read_ha_node_lists (const char *db_name, char *node_list, size_t node_size, char *replica_list,
			   size_t replica_size)
{
  char conf_path[PATH_MAX], ha_conf_path[PATH_MAX];
  char host_name[CUB_MAXHOSTNAMELEN];
  char user_name[CUB_MAXHOSTNAMELEN];
  char section[LINE_MAX];
  const char *conf_file, *ha_conf_file;
  const char *value;
  char conf_stamp[PATH_MAX + 128], ha_conf_stamp[PATH_MAX + 128];
  bool conf_exists, conf_read = false;
  INI_TABLE *ini;
  /* the ini parser works in static buffers: one reader at a time. The lists the files gave are kept with the
   * stamps of the files they were read from */
  static std::mutex ini_mutex;
  static std::string cached_db_name, cached_conf_stamp, cached_ha_conf_stamp, cached_node_list, cached_replica_list;
  static bool cache_valid = false;
  std::lock_guard < std::mutex > lock (ini_mutex);

  node_list[0] = '\0';
  replica_list[0] = '\0';

  conf_file = envvar_get ("CONF_FILE");
  if (conf_file == NULL || conf_file[0] == '\0')
    {
      envvar_confdir_file (conf_path, PATH_MAX, sysprm_conf_file_name);
      conf_file = conf_path;
    }
  ha_conf_file = envvar_get ("HA_CONF_FILE");
  if (ha_conf_file == NULL || ha_conf_file[0] == '\0')
    {
      envvar_confdir_file (ha_conf_path, PATH_MAX, sysprm_ha_conf_file_name);
      ha_conf_file = ha_conf_path;
    }

  /* stamped before they are read: a change made while reading is read again next time */
  if (db_name == NULL)
    {
      db_name = "";
    }
  conf_exists = prm_file_stamp (conf_file, conf_stamp, sizeof (conf_stamp));
  if (!prm_file_stamp (ha_conf_file, ha_conf_stamp, sizeof (ha_conf_stamp)))
    {
      cache_valid = false;
      return ER_FAILED;
    }

  if (cache_valid && cached_db_name == db_name && cached_conf_stamp == conf_stamp
      && cached_ha_conf_stamp == ha_conf_stamp)
    {
      snprintf (node_list, node_size, "%s", cached_node_list.c_str ());
      snprintf (replica_list, replica_size, "%s", cached_replica_list.c_str ());
    }
  else
    {
      cache_valid = false;

      /* cubrid.conf: [common] and keys before any section, then [@db_name] */
      ini = ini_parser_load (conf_file);
      if (ini != NULL)
	{
	  prm_ini_take_ha_node_lists (ini, "common", true, node_list, node_size, replica_list, replica_size);
	  if (db_name[0] != '\0')
	    {
	      snprintf (section, LINE_MAX, "@%s", db_name);
	      prm_ini_take_ha_node_lists (ini, section, false, node_list, node_size, replica_list, replica_size);
	    }
	  ini_parser_free (ini);
	  conf_read = true;
	}

      /* the HA configuration file: [common] and keys before any section, then [%host|*] and [%host|user] */
      ini = ini_parser_load (ha_conf_file);
      if (ini == NULL)
	{
	  return ER_FAILED;
	}
      prm_ini_take_ha_node_lists (ini, "common", true, node_list, node_size, replica_list, replica_size);
      if (GETHOSTNAME (host_name, CUB_MAXHOSTNAMELEN) == 0)
	{
	  snprintf (section, LINE_MAX, "%%%s|*", host_name);
	  prm_ini_take_ha_node_lists (ini, section, true, node_list, node_size, replica_list, replica_size);
	  if (getlogin_r (user_name, CUB_MAXHOSTNAMELEN) == 0)
	    {
	      snprintf (section, LINE_MAX, "%%%s|%s", host_name, user_name);
	      prm_ini_take_ha_node_lists (ini, section, true, node_list, node_size, replica_list, replica_size);
	    }
	}
      ini_parser_free (ini);

      cached_db_name = db_name;
      cached_conf_stamp = conf_stamp;
      cached_ha_conf_stamp = ha_conf_stamp;
      cached_node_list = node_list;
      cached_replica_list = replica_list;
      /* a cubrid.conf that is there but could not be read is read again next time */
      cache_valid = conf_read || !conf_exists;
    }

  /* CUBRID_HA_NODE_LIST and CUBRID_HA_REPLICA_LIST, as prm_check_environment () takes them. A list cut short
   * could end in another host's name, so one that does not fit takes no peer for a node */
  value = envvar_get ("HA_NODE_LIST");
  if (value != NULL && value[0] != '\0' && snprintf (node_list, node_size, "%s", value) >= (int) node_size)
    {
      return ER_FAILED;
    }
  value = envvar_get ("HA_REPLICA_LIST");
  if (value != NULL && value[0] != '\0' && snprintf (replica_list, replica_size, "%s", value) >= (int) replica_size)
    {
      return ER_FAILED;
    }

  return NO_ERROR;
}
#endif /* SERVER_MODE */



static bool
prm_section_cmp (const char *key1, const char *key2, int key_len, bool ignore_case)
{
  const char *s1 = strchr (key1, ':');
  int len = (s1) ? CAST_STRLEN (s1 - key1) : strlen (key1);

  if (len != key_len)
    {
      return false;
    }

  if (ignore_case)
    {
      return (strncasecmp (key1, key2, key_len) == 0);
    }

  return (memcmp (key1, key2, key_len) == 0);
}

#if defined (SERVER_MODE)
/*
 * prm_ini_take_ha_node_lists () - take ha_node_list and ha_replica_list from
 *   one section as prm_load_by_section () with ignore_section would set them
 *   ini(in): a parameter file
 *   section(in): the section; the keys before any section are taken with it
 *   ignore_case(in): compare the section name ignoring case
 *   node_list(in/out): ha_node_list, left as it is when the section has none
 *   node_size(in): size of node_list
 *   replica_list(in/out): ha_replica_list, left as it is when the section has none
 *   replica_size(in): size of replica_list
 */
static void
prm_ini_take_ha_node_lists (INI_TABLE * ini, const char *section, bool ignore_case, char *node_list, size_t node_size,
			    char *replica_list, size_t replica_size)
{
  int sec_len = (int) strlen (section);
  const char *key;
  int i;

  /* in the order of the file, as the loader sets them: a later key wins */
  for (i = 0; i < ini->size; i++)
    {
      key = ini->key[i];
      if (key == NULL || ini->val[i] == NULL)
	{
	  continue;
	}

      if (key[0] == ':')
	{
	  key += 1;
	}
      else if (prm_section_cmp (key, section, sec_len, ignore_case))
	{
	  key += sec_len + 1;
	}
      else
	{
	  continue;
	}

      if (intl_mbs_casecmp (key, prm_get_name (PRM_ID_HA_NODE_LIST)) == 0)
	{
	  snprintf (node_list, node_size, "%s", ini->val[i]);
	}
      else if (intl_mbs_casecmp (key, prm_get_name (PRM_ID_HA_REPLICA_LIST)) == 0)
	{
	  snprintf (replica_list, replica_size, "%s", ini->val[i]);
	}
    }
}
#endif /* SERVER_MODE */

/*
 * prm_load_by_section - Set system parameters from a file
 *   return: void
 *   ini(in):
 *   section(in):
 *   ignore_section(in):
 *   reload(in):
 *   file(in):
 *   load_flags(in):
 *   ignore_case(in):
 */
static int
prm_load_by_section (INI_TABLE * ini, const char *section, bool ignore_section, bool reload, const char *file,
		     const int load_flags, bool ignore_case, bool is_common_section)
{
  int i, error;
  int sec_len;
  const char *sec_p;
  const char *key, *value;
  SYSPRM_PARAM *prm;
  int sec_key_len;

  sec_p = strchr (section, ':');
  sec_key_len = (sec_p) ? CAST_STRLEN (sec_p - section) : strlen (section);

  sec_p = (ignore_section) ? NULL : section;

  for (i = 0; i < ini->size; i++)
    {
      if (ini->key[i] == NULL || ini->val[i] == NULL)
	{
	  continue;
	}

      key = ini->key[i];
      value = ini->val[i];

      if (key[0] != ':')
	{
	  if (!prm_section_cmp (key, section, sec_key_len, ignore_case))
	    {
	      continue;
	    }
	  sec_len = sec_key_len + 1;
	}
      else if (ignore_section)
	{
	  sec_len = 1;
	}
      else
	{
	  continue;
	}

      prm = prm_find (key + sec_len, sec_p);
      if (prm == NULL)
	{
	  error = PRM_ERR_UNKNOWN_PARAM;
	  prm_report_bad_entry (key + sec_len, ini->lineno[i], error, file);
	  return error;
	}

#if defined (CS_MODE)
      if (PRM_IS_FOR_SERVER (prm) && !PRM_IS_FOR_CLIENT (prm))
	{
	  /* prm for only server */
	  continue;
	}
#endif /* CS_MODE */

#if defined (SERVER_MODE)
      if (PRM_IS_FOR_CLIENT (prm) && !PRM_IS_FOR_SERVER (prm))
	{
	  /* prm for only client */
	  continue;
	}
#endif /* SERVER_MODE */

      if (reload && !PRM_IS_RELOADABLE (prm))
	{
	  continue;
	}
      if (!SYSPRM_LOAD_IS_IGNORE_HA (load_flags) && !PRM_IS_FOR_HA (prm))
	{
	  continue;
	}

      if (PRM_IS_OBSOLETED (prm))
	{
	  continue;
	}

      if (PRM_IS_DEPRECATED (prm))
	{
	  prm_report_bad_entry (key + sec_len, ini->lineno[i], PRM_ERR_DEPRICATED, file);
	}

#if defined(SERVER_MODE)
      if (prm->id == PRM_ID_TIMEZONE)
	{
	  continue;
	}
#endif

      if (SYSPRM_LOAD_IS_IGNORE_INTL (load_flags)
	  && (prm->id == PRM_ID_INTL_CHECK_INPUT_STRING
	      || prm->id == PRM_ID_INTL_NUMBER_LANG || prm->id == PRM_ID_INTL_DATE_LANG
	      || prm->id == PRM_ID_INTL_COLLATION || prm->id == PRM_ID_INTL_MBS_SUPPORT
	      || prm->id == PRM_ID_SERVER_TIMEZONE || prm->id == PRM_ID_TIMEZONE))
	{
	  continue;
	}

#if !defined(SERVER_MODE)
      if (prm->id == PRM_ID_OPTIMIZATION_LEVEL)
	{
	  if (value != NULL)
	    {
	      int level;
	      if (parse_int (&level, value, 10) < 0 || CHECK_INVALID_OPTIMIZATION_LEVEL (level))
		{
		  error = PRM_ERR_BAD_VALUE;
		  prm_report_bad_entry (key + sec_len, ini->lineno[i], error, file);
		  return error;
		}
	    }
	}
#endif
      /* The contents of the cubrid_hosts.conf file associated with use_user_hosts are also considered system parameters. */
      if (prm->id == PRM_ID_USE_USER_HOSTS)
	{
	  if (value != NULL)
	    {
	      const KEYVAL *keyvalp = NULL;
	      keyvalp = prm_keyword (-1, value, boolean_words, DIM (boolean_words));
	      if (keyvalp != NULL && keyvalp->val == 1)
		{
		  if (validate_uhost_conf () == false)
		    {
		      return PRM_ERR_BAD_VALUE;
		    }
		}
	    }
	}

      if (prm->id == PRM_ID_SERVER_TIMEZONE)
	{
	  TZ_REGION tz_region_system;
	  int er_status = NO_ERROR;

	  if (value != NULL)
	    {
	      /* offset timezone can work without timezone lib */
	      er_status = tz_str_to_region (value, strlen (value), &tz_region_system);
	      if (er_status != NO_ERROR)
		{
		  /* we may have geographic region name, make sure timezone lib is loaded */
		  if (tz_load () != NO_ERROR)
		    {
		      return PRM_ERR_BAD_VALUE;
		    }
		  er_status = tz_str_to_region (value, strlen (value), &tz_region_system);
		}
	      if (er_status != NO_ERROR)
		{
		  error = PRM_ERR_BAD_VALUE;
		  prm_report_bad_entry (key + sec_len, ini->lineno[i], error, file);
		  return error;
		}
	      tz_set_tz_region_system (&tz_region_system);
	    }
	}

#if defined(SERVER_MODE) || defined(CS_MODE)
      if (prm->id == PRM_ID_SERVER_TIMEZONE || prm->id == PRM_ID_TIMEZONE)
	{
	  int er_status = NO_ERROR;

	  if (value != NULL)
	    {
	      /* offset timezone can work without timezone lib */
#if !defined(SERVER_MODE)
	      er_status = tz_str_to_region (value, strlen (value), tz_get_client_tz_region_session ());
#else
	      er_status = tz_str_to_region (value, strlen (value), NULL);
#endif
	      if (er_status != NO_ERROR)
		{
		  /* we may have geographic region name, make sure timezone lib is loaded */
		  if (tz_load () != NO_ERROR)
		    {
		      return PRM_ERR_BAD_VALUE;
		    }
#if !defined(SERVER_MODE)
		  er_status = tz_str_to_region (value, strlen (value), tz_get_client_tz_region_session ());
#else
		  er_status = tz_str_to_region (value, strlen (value), NULL);
#endif
		}
	      if (er_status != NO_ERROR)
		{
		  error = PRM_ERR_BAD_VALUE;
		  prm_report_bad_entry (key + sec_len, ini->lineno[i], error, file);
		  return error;
		}
	    }
	}
#endif

      if (is_common_section && (prm->id == PRM_ID_STORED_PROCEDURE_PORT))
	{
	  error = PRM_ERR_CANNOT_CHANGE;
	  prm_report_bad_entry (key + sec_len, ini->lineno[i], error, file);
	  return error;
	}

      error = prm_set (prm, value, true);
      if (error != NO_ERROR)
	{
	  prm_report_bad_entry (key + sec_len, ini->lineno[i], error, file);
	  return error;
	}
    }

  return NO_ERROR;
}

/*
 * prm_read_and_parse_ini_file - Set system parameters from a file
 *   return: NO_ERROR or error code defined in enum SYSPRM_ERR
 *   prm_file_name(in):
 *   db_name(in):
 *   reload(in):
 *   load_flags(in):
 */
static int
prm_read_and_parse_ini_file (const char *prm_file_name, const char *db_name, const bool reload, const int load_flags)
{
  INI_TABLE *ini;
  char sec_name[LINE_MAX];
  char host_name[CUB_MAXHOSTNAMELEN];
  char user_name[CUB_MAXHOSTNAMELEN];
  int error;

  ini = ini_parser_load (prm_file_name);
  if (ini == NULL)
    {
      fprintf (stderr, msgcat_message (MSGCAT_CATALOG_CUBRID, MSGCAT_SET_PARAMETERS, PRM_ERR_CANT_OPEN_INIT),
	       prm_file_name, strerror (errno));
      return PRM_ERR_FILE_ERR;
    }

  error = prm_load_by_section (ini, "common", true, reload, prm_file_name, load_flags, true, true);
  if (error == NO_ERROR && SYSPRM_LOAD_IS_IGNORE_HA (load_flags) && db_name != NULL && *db_name != '\0')
    {
      snprintf (sec_name, LINE_MAX, "@%s", db_name);
      error = prm_load_by_section (ini, sec_name, true, reload, prm_file_name, load_flags, false, false);
    }

#if defined (SA_MODE)
  if (error == NO_ERROR)
    {
      error = prm_load_by_section (ini, "standalone", true, reload, prm_file_name, load_flags, true, false);
    }
#endif /* SA_MODE */

  if (error == NO_ERROR && SYSPRM_LOAD_IS_IGNORE_HA (load_flags))
    {
      error = prm_load_by_section (ini, "service", false, reload, prm_file_name, load_flags, true, false);
    }
  if (error == NO_ERROR && !SYSPRM_LOAD_IS_IGNORE_HA (load_flags)
      && prm_get_integer_value (PRM_ID_HA_MODE) != HA_MODE_OFF && GETHOSTNAME (host_name, CUB_MAXHOSTNAMELEN) == 0)
    {
      snprintf (sec_name, LINE_MAX, "%%%s|*", host_name);
      error = prm_load_by_section (ini, sec_name, true, reload, prm_file_name, load_flags, true, false);
      if (error == NO_ERROR && getlogin_r (user_name, CUB_MAXHOSTNAMELEN) == 0)
	{
	  snprintf (sec_name, LINE_MAX, "%%%s|%s", host_name, user_name);
	  error = prm_load_by_section (ini, sec_name, true, reload, prm_file_name, load_flags, true, false);
	}
    }

  ini_parser_free (ini);

  prm_file_has_been_loaded.add (prm_file_name, db_name);

  return error;
}

/*
 * prm_size_to_io_pages -
 *   return: value
 */
static int
prm_size_to_io_pages (void *out_val, SYSPRM_DATATYPE out_type, void *in_val, SYSPRM_DATATYPE in_type)
{
  if (out_val == NULL || in_val == NULL)
    {
      return PRM_ERR_BAD_VALUE;
    }

  if (out_type == PRM_INTEGER && in_type == PRM_BIGINT)
    {
      int *page_value = (int *) out_val;
      UINT64 *size_value = (UINT64 *) in_val;
      UINT64 tmp_value;

      tmp_value = *size_value / IO_PAGESIZE;
      if (*size_value % IO_PAGESIZE > 0)
	{
	  tmp_value++;
	}

      if (tmp_value > INT_MAX)
	{
	  return PRM_ERR_BAD_RANGE;
	}
      else
	{
	  *page_value = (int) tmp_value;
	}
    }
  else if (out_type == PRM_FLOAT && in_type == PRM_BIGINT)
    {
      float *page_value = (float *) out_val;
      UINT64 *size_value = (UINT64 *) in_val;
      double tmp_value;

      tmp_value = (double) *size_value / IO_PAGESIZE;

      if (tmp_value > FLT_MAX)
	{
	  return PRM_ERR_BAD_RANGE;
	}
      else
	{
	  *page_value = ceilf ((float) tmp_value * 100) / 100;
	}
    }
  else
    {
      assert_release (false);
      return PRM_ERR_BAD_VALUE;
    }

  return NO_ERROR;
}

/*
 * prm_io_pages_to_size -
 *   return: value
 */
static int
prm_io_pages_to_size (void *out_val, SYSPRM_DATATYPE out_type, void *in_val, SYSPRM_DATATYPE in_type)
{
  if (out_val == NULL || in_val == NULL)
    {
      return PRM_ERR_BAD_VALUE;
    }

  if (out_type == PRM_BIGINT && in_type == PRM_INTEGER)
    {
      UINT64 *size_value = (UINT64 *) out_val;
      UINT64 page_value = *(int *) in_val;

      *size_value = (UINT64) (page_value * IO_PAGESIZE);
    }
  else if (out_type == PRM_BIGINT && in_type == PRM_FLOAT)
    {
      UINT64 *size_value = (UINT64 *) out_val;
      float page_value = *(float *) in_val;

      *size_value = (UINT64) (page_value * IO_PAGESIZE);
    }
  else
    {
      assert_release (false);
      return PRM_ERR_BAD_VALUE;
    }

  return NO_ERROR;
}

/*
 * prm_size_to_log_pages -
 *   return: value
 */
static int
prm_size_to_log_pages (void *out_val, SYSPRM_DATATYPE out_type, void *in_val, SYSPRM_DATATYPE in_type)
{
  if (out_val == NULL || in_val == NULL)
    {
      return PRM_ERR_BAD_VALUE;
    }

  if (out_type == PRM_INTEGER && in_type == PRM_BIGINT)
    {
      int *page_value = (int *) out_val;
      UINT64 *size_value = (UINT64 *) in_val;
      UINT64 tmp_value;

      tmp_value = *size_value / LOG_PAGESIZE;
      if (*size_value % LOG_PAGESIZE)
	{
	  tmp_value++;
	}

      if (tmp_value > INT_MAX)
	{
	  return PRM_ERR_BAD_RANGE;
	}
      else
	{
	  *page_value = (int) tmp_value;
	}
    }
  else if (out_type == PRM_FLOAT && in_type == PRM_BIGINT)
    {
      float *page_value = (float *) out_val;
      UINT64 *size_value = (UINT64 *) in_val;
      double tmp_value;

      tmp_value = (double) *size_value / LOG_PAGESIZE;

      if (tmp_value > FLT_MAX)
	{
	  return PRM_ERR_BAD_RANGE;
	}
      else
	{
	  *page_value = ceilf ((float) tmp_value * 100) / 100;
	}
    }
  else
    {
      assert_release (false);
      return PRM_ERR_BAD_VALUE;
    }

  return NO_ERROR;
}

/*
 * prm_log_pages_to_size -
 *   return: value
 */
static int
prm_log_pages_to_size (void *out_val, SYSPRM_DATATYPE out_type, void *in_val, SYSPRM_DATATYPE in_type)
{
  if (out_val == NULL || in_val == NULL)
    {
      return PRM_ERR_BAD_VALUE;
    }

  if (out_type == PRM_BIGINT && in_type == PRM_INTEGER)
    {
      UINT64 *size_value = (UINT64 *) out_val;
      UINT64 page_value = *(int *) in_val;

      *size_value = (UINT64) (page_value * LOG_PAGESIZE);
    }
  else if (out_type == PRM_BIGINT && in_type == PRM_FLOAT)
    {
      UINT64 *size_value = (UINT64 *) out_val;
      float page_value = *(float *) in_val;

      *size_value = (UINT64) (page_value * LOG_PAGESIZE);
    }
  else if (out_type == PRM_INTEGER && in_type == PRM_INTEGER)
    {
      int *size_value = (int *) out_val;
      int page_value = *(int *) in_val;
      UINT64 t;

      t = ((UINT64) page_value) * LOG_PAGESIZE;
      if (t > INT_MAX)
	{
	  return PRM_ERR_BAD_VALUE;
	}

      *size_value = (int) t;
    }
  else
    {
      assert_release (false);
      return PRM_ERR_BAD_VALUE;
    }

  return NO_ERROR;
}

/*
 * prm_msec_to_sec -
 *   return: value
 */
static int
prm_msec_to_sec (void *out_val, SYSPRM_DATATYPE out_type, void *in_val, SYSPRM_DATATYPE in_type)
{
  if (out_val == NULL || in_val == NULL)
    {
      return PRM_ERR_BAD_VALUE;
    }

  if (out_type == PRM_INTEGER && in_type == PRM_BIGINT)
    {
      int *sec_value = (int *) out_val;
      UINT64 *msec_value = (UINT64 *) in_val;
      UINT64 tmp_value;

      tmp_value = *msec_value / ONE_SEC;

      if (tmp_value > INT_MAX)
	{
	  return PRM_ERR_BAD_RANGE;
	}
      else
	{
	  *sec_value = (int) tmp_value;
	  if (*msec_value % ONE_SEC > 0)
	    {
	      *sec_value = *sec_value + 1;
	    }
	}
    }
  else
    {
      assert_release (false);
      return PRM_ERR_BAD_VALUE;
    }

  return NO_ERROR;
}

/*
 * prm_sec_to_msec -
 *   return: value
 */
static int
prm_sec_to_msec (void *out_val, SYSPRM_DATATYPE out_type, void *in_val, SYSPRM_DATATYPE in_type)
{
  if (out_val == NULL || in_val == NULL)
    {
      return PRM_ERR_BAD_VALUE;
    }

  if (out_type == PRM_BIGINT && in_type == PRM_INTEGER)
    {
      UINT64 *msec_value = (UINT64 *) out_val;
      int sec_value = *(int *) in_val;

      *msec_value = ((UINT64) sec_value) * ONE_SEC;
    }
  else if (out_type == PRM_INTEGER && in_type == PRM_INTEGER)
    {
      int *msec_value = (int *) out_val;
      int sec_value = *(int *) in_val;
      UINT64 t;

      t = ((UINT64) sec_value) * ONE_SEC;
      if (t > INT_MAX)
	{
	  return PRM_ERR_BAD_VALUE;
	}

      *msec_value = (int) t;
    }
  else
    {
      assert_release (false);
      return PRM_ERR_BAD_VALUE;
    }

  return NO_ERROR;
}

/*
 * prm_sec_to_min -
 *   return: value
 */
static int
prm_sec_to_min (void *out_val, SYSPRM_DATATYPE out_type, void *in_val, SYSPRM_DATATYPE in_type)
{
  if (out_val == NULL || in_val == NULL)
    {
      return PRM_ERR_BAD_VALUE;
    }

  if (out_type == PRM_INTEGER && in_type == PRM_INTEGER)
    {
      int *min_value = (int *) out_val;
      int sec_value = *((int *) in_val);

      if (sec_value < 0)
	{
	  *min_value = sec_value;
	}
      else
	{
	  *min_value = sec_value / 60;
	  if (sec_value % 60 > 0)
	    {
	      *min_value = *min_value + 1;
	    }
	}
    }
  else
    {
      assert_release (false);
      return PRM_ERR_BAD_VALUE;
    }

  return NO_ERROR;
}

/*
 * prm_min_to_sec -
 *   return: value
 */
static int
prm_min_to_sec (void *out_val, SYSPRM_DATATYPE out_type, void *in_val, SYSPRM_DATATYPE in_type)
{
  if (out_val == NULL || in_val == NULL)
    {
      return PRM_ERR_BAD_VALUE;
    }

  if (out_type == PRM_INTEGER && in_type == PRM_INTEGER)
    {
      int *sec_value = (int *) out_val;
      int *min_value = (int *) in_val;
      UINT64 tmp_value;

      if (*min_value < 0)
	{
	  *sec_value = *min_value;
	}
      else
	{
	  tmp_value = *min_value * 60;

	  if (tmp_value > INT_MAX)
	    {
	      return PRM_ERR_BAD_RANGE;
	    }
	  else
	    {
	      *sec_value = (int) tmp_value;
	    }
	}
    }
  else
    {
      assert_release (false);
      return PRM_ERR_BAD_VALUE;
    }

  return NO_ERROR;
}

/*
 * prm_equal_to_ori -
 *   return: value
 */
static int
prm_equal_to_ori (void *out_val, SYSPRM_DATATYPE out_type, void *in_val, SYSPRM_DATATYPE in_type)
{
  if (out_val == NULL || in_val == NULL)
    {
      return PRM_ERR_BAD_VALUE;
    }

  if (out_type == PRM_INTEGER && in_type == PRM_INTEGER)
    {
      int *in_value = (int *) in_val;
      int *out_value = (int *) out_val;

      *out_value = *in_value;
    }
  else if (out_type == PRM_FLOAT && in_type == PRM_FLOAT)
    {
      float *in_value = (float *) in_val;
      float *out_value = (float *) out_val;

      *out_value = *in_value;
    }
  else if (out_type == PRM_BIGINT && in_type == PRM_BIGINT)
    {
      UINT64 *in_value = (UINT64 *) in_val;
      UINT64 *out_value = (UINT64 *) out_val;

      *out_value = *in_value;
    }
  else if (out_type == PRM_INTEGER && in_type == PRM_BIGINT)
    {
      UINT64 *in_value = (UINT64 *) in_val;
      int *out_value = (int *) out_val;

      if (*in_value > INT_MAX)
	{
	  return PRM_ERR_BAD_RANGE;
	}

      *out_value = (int) *in_value;
    }
  else if (out_type == PRM_BIGINT && in_type == PRM_INTEGER)
    {
      int *in_value = (int *) in_val;
      UINT64 *out_value = (UINT64 *) out_val;

      *out_value = (UINT64) (*in_value);
    }
  else
    {
      assert_release (false);
      return PRM_ERR_BAD_VALUE;
    }

  return NO_ERROR;
}

#if defined(_ENABLE_SYSTEM_PARAMS_CHECK_)
/*
 * prm_check_parameters -
 *   return: int
 */
static int
prm_check_parameters (void)
{
  /*
   * ha_node_list and ha_db_list should be not null for ha_mode=yes|replica
   */
  if (prm_get_integer_value (PRM_ID_HA_MODE) != HA_MODE_OFF)
    {
      char *node_list = prm_get_string_value (PRM_ID_HA_NODE_LIST);
      char *db_list = prm_get_string_value (PRM_ID_HA_DB_LIST);

      if (node_list == NULL || node_list[0] == 0 || db_list == NULL || db_list[0] == 0)
	{
	  fprintf (stderr, msgcat_message (MSGCAT_CATALOG_CUBRID, MSGCAT_SET_PARAMETERS, PRM_ERR_NO_VALUE),
		   prm_get_name (PRM_ID_HA_NODE_LIST));
	  return ER_FAILED;
	}
    }

  return NO_ERROR;
}
#endif

/*
 * prm_check_environment -
 *   return: none
 */
/* *INDENT-OFF* */
static void
prm_check_environment (void)
{
  const auto is_new_name = [] (int id)
  {
    return std::any_of (std::begin (prm_Same_value_pairs), std::end (prm_Same_value_pairs),
			[id] (const auto &pair) { return pair.new_id == id; });
  };

  for (int i = 0; i < MAX_SYSTEM_PARAMS; i++)
    {
      if (i != PRM_ID_COMPAT_MODE && !is_new_name (i))
	{
	  prm_set_from_environment (GET_PRM (i));
	}
    }

  /* after the others, so that when both are set compat_mode wins over the parameters it sets, and the new name of a
   * setting over its old name */
  prm_set_from_environment (GET_PRM (PRM_ID_COMPAT_MODE));
  for (const auto &pair : prm_Same_value_pairs)
    {
      prm_set_from_environment (GET_PRM (pair.new_id));
    }
}
/* *INDENT-ON* */

static void
prm_set_from_environment (SYSPRM_PARAM * prm)
{
  char buf[PRM_DEFAULT_BUFFER_SIZE];
  const char *str;

  strncpy (buf, prm->name, sizeof (buf) - 1);
  buf[sizeof (buf) - 1] = '\0';
  ustr_upper (buf);

  str = envvar_get (buf);
  if (str && str[0])
    {
      int error;
      error = prm_set (prm, str, true);
      if (error != 0)
	{
	  prm_report_bad_entry (prm->name, -1, error, buf);
	}
    }
}

#if !defined (SERVER_MODE)
/*
 * sysprm_validate_escape_char_parameters () - validate escape char setting
 *
 * return                : SYSPRM_ERR
 * assignments_list (in) : list of assignments to validate.
 *
 * NOTE: To validate whether there will be conflictive settings between
 *       PRM_ID_REQUIRE_LIKE_ESCAPE_CHARACTER and PRM_ID_NO_BACKSLASH_ESCAPES.
 *       Since both must not simultaneously be true.
 */
static SYSPRM_ERR
sysprm_validate_escape_char_parameters (const SYSPRM_ASSIGN_VALUE * assignment_list)
{
  SYSPRM_PARAM *prm = NULL;
  const SYSPRM_ASSIGN_VALUE *assignment = NULL;
  bool set_require_like_escape, set_no_backslash_escape;
  bool is_require_like_escape = false, is_no_backslash_escape = false;

  set_require_like_escape = set_no_backslash_escape = false;
  for (assignment = assignment_list; assignment != NULL; assignment = assignment->next)
    {
      if (assignment->prm_id == PRM_ID_REQUIRE_LIKE_ESCAPE_CHARACTER)
	{
	  set_require_like_escape = true;
	  is_require_like_escape = assignment->value.b;
	}
      else if (assignment->prm_id == PRM_ID_NO_BACKSLASH_ESCAPES)
	{
	  set_no_backslash_escape = true;
	  is_no_backslash_escape = assignment->value.b;
	}
    }

  if (!set_require_like_escape && !set_no_backslash_escape)
    {
      return PRM_ERR_NO_ERROR;
    }

  if (!set_no_backslash_escape)
    {
      prm = GET_PRM (PRM_ID_NO_BACKSLASH_ESCAPES);
      is_no_backslash_escape = PRM_GET_BOOL (prm->value);
    }

  if (!set_require_like_escape)
    {
      prm = GET_PRM (PRM_ID_REQUIRE_LIKE_ESCAPE_CHARACTER);
      is_require_like_escape = PRM_GET_BOOL (prm->value);
    }

  if (is_require_like_escape == true && is_no_backslash_escape == true)
    {
      return PRM_ERR_CANNOT_CHANGE;
    }

  return PRM_ERR_NO_ERROR;
}

/*
 * sysprm_validate_change_parameters () - validate the parameter value changes
 *
 * return		 : SYSPRM_ERR
 * data (in)		 : string containing "parameter = value" assignments
 * check (in)		 : check if user can change parameter and if
 *			   parameter should also change on server. set to
 *			   false if assignments are supposed to be forced and
 *			   not checked.
 * assignments_ptr (out) : list of assignments.
 *
 * NOTE: Data string is parsed entirely and if all changes are valid a list
 *	 of SYSPRM_ASSIGN_VALUEs is generated. If any change is invalid an
 *	 error is returned and no list is generated.
 *	 If changes need to be done on server too PRM_ERR_NOT_FOR_CLIENT or
 *	 PRM_ERR_NOT_FOR_CLIENT_NO_AUTH is returned.
 */
SYSPRM_ERR
sysprm_validate_change_parameters (const char *data, bool check, SYSPRM_ASSIGN_VALUE ** assignments_ptr)
{
  char buf[LINE_MAX], *p = NULL, *name = NULL, *value = NULL;
  SYSPRM_PARAM *prm = NULL;
  SYSPRM_ERR err = PRM_ERR_NO_ERROR;
  SYSPRM_ASSIGN_VALUE *assignments = NULL, *last_assign = NULL;
  SYSPRM_ERR change_error = PRM_ERR_NO_ERROR;

  assert (assignments_ptr != NULL);
  *assignments_ptr = NULL;

  if (!data || *data == '\0')
    {
      return PRM_ERR_BAD_VALUE;
    }

  if (intl_mbs_ncpy (buf, data, sizeof (buf)) == NULL)
    {
      return PRM_ERR_BAD_VALUE;
    }

  p = buf;
  do
    {
      /* parse data */
      SYSPRM_ASSIGN_VALUE *assign = NULL;

      /* get parameter name and value */
      err = (SYSPRM_ERR) prm_get_next_param_value (&p, &name, &value);
      if (err != PRM_ERR_NO_ERROR || name == NULL || value == NULL)
	{
	  break;
	}

      prm = prm_find (name, NULL);
      if (prm == NULL)
	{
	  err = PRM_ERR_UNKNOWN_PARAM;
	  break;
	}

      if (!check || PRM_USER_CAN_CHANGE (prm) || (PRM_TEST_CHANGE_ONLY (prm) && prm_get_bool_value (PRM_ID_TEST_MODE)))
	{
	  /* We allow changing the parameter value. */
	}
      else
	{
	  err = PRM_ERR_CANNOT_CHANGE;
	  break;
	}

      /* create a SYSPRM_CHANGE_VAL object */
      assign = (SYSPRM_ASSIGN_VALUE *) malloc (sizeof (SYSPRM_ASSIGN_VALUE));
      if (assign == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (SYSPRM_ASSIGN_VALUE));
	  err = PRM_ERR_NO_MEM_FOR_PRM;
	  break;
	}
      err = sysprm_generate_new_value (prm, value, check, &assign->value);
      if (err != PRM_ERR_NO_ERROR)
	{
	  if (err == PRM_ERR_NOT_FOR_CLIENT || err == PRM_ERR_NOT_FOR_CLIENT_NO_AUTH)
	    {
	      /* update change_error */
	      if (change_error != PRM_ERR_NOT_FOR_CLIENT || err != PRM_ERR_NOT_FOR_CLIENT_NO_AUTH)
		{
		  /* do not replace change_error PRM_ERR_NOT_FOR_CLIENT with PRM_ERR_NOT_FOR_CLIENT_NO_AUTH */
		  change_error = err;
		}
	      /* do not invalidate assignments */
	      err = PRM_ERR_NO_ERROR;
	    }
	  else
	    {
	      /* bad value */
	      free_and_init (assign);
	      break;
	    }
	}
      assign->prm_id = prm->id;
      assign->next = NULL;

      /* append to assignments list */
      if (assignments != NULL)
	{
	  last_assign->next = assign;
	  last_assign = assign;
	}
      else
	{
	  assignments = last_assign = assign;
	}
    }
  while (p);

  if (err == PRM_ERR_NO_ERROR)
    {
      err = sysprm_validate_escape_char_parameters (assignments);
    }

  if (err == PRM_ERR_NO_ERROR)
    {
      /* changes are valid, save assignments list */
      *assignments_ptr = assignments;

      /* return change_error in order to update values on server too */
      return change_error;
    }

  /* changes are not valid, clean up */
  sysprm_free_assign_values (&assignments);
  return err;
}

/*
 * sysprm_make_default_values () -
 *
 * return		 : SYSPRM_ERR
 * data (in)		 : string containing "parameter = value" assignments
 * default_val_buf(out)	 : string containing "parameter = def_value"
 *			   assignments created from data argument
 * buf_size(in)		 : size available in default_val_buf
 *
 */
SYSPRM_ERR
sysprm_make_default_values (const char *data, char *default_val_buf, const int buf_size)
{
  char buf[LINE_MAX], *p = NULL, *out_p = NULL;
  char *name = NULL, *value = NULL;
  int remaining_size, n;
  SYSPRM_ERR err = PRM_ERR_NO_ERROR;
  SYSPRM_PARAM *prm = NULL;

  if (intl_mbs_ncpy (buf, data, sizeof (buf)) == NULL)
    {
      return PRM_ERR_BAD_VALUE;
    }

  p = buf;
  out_p = default_val_buf;
  remaining_size = buf_size - 1;
  do
    {
      /* get parameter name and value */
      err = (SYSPRM_ERR) prm_get_next_param_value (&p, &name, &value);
      if (err != PRM_ERR_NO_ERROR || name == NULL || value == NULL)
	{
	  break;
	}

      prm = prm_find (name, NULL);
      if (prm == NULL)
	{
	  err = PRM_ERR_UNKNOWN_PARAM;
	  break;
	}

      if (PRM_ID_INTL_COLLATION == prm->id)
	{
	  n = snprintf (out_p, remaining_size, "%s=%s", prm_get_name (PRM_ID_INTL_COLLATION),
			lang_get_collation_name (LANG_GET_BINARY_COLLATION (LANG_SYS_CODESET)));
	}
      else if (PRM_ID_INTL_DATE_LANG == prm->id)
	{
	  n = snprintf (out_p, remaining_size, "%s=%s", prm_get_name (PRM_ID_INTL_DATE_LANG), lang_get_Lang_name ());
	}
      else if (PRM_ID_INTL_NUMBER_LANG == prm->id)
	{
	  n = snprintf (out_p, remaining_size, "%s=%s", prm_get_name (PRM_ID_INTL_NUMBER_LANG), lang_get_Lang_name ());
	}
      else if (PRM_ID_TIMEZONE == prm->id)
	{
	  n = snprintf (out_p, remaining_size, "%s=%s", prm_get_name (PRM_ID_TIMEZONE), tz_get_system_timezone ());
	}
      else
	{
	  n = prm_print (prm, out_p, remaining_size, PRM_PRINT_NAME, PRM_PRINT_DEFAULT_VAL);
	}

      out_p += n;
      remaining_size -= n;

      n = snprintf (out_p, remaining_size, ";");
      out_p += n;
      remaining_size -= n;
    }
  while (p && remaining_size > 0);

  return err;
}
#endif /* !SERVER_MODE */

/*
 * sysprm_change_parameter_values () - update system parameter values
 *
 * return	    : void
 * assignments (in) : list of assignments
 * check (in)	    : check if the parameter belongs to current scope
 * set_flag (in)    : update PRM_SET flag if true
 *
 * NOTE: This function does not check if the new values are valid (e.g. in
 *	 the restricted range). First validate new values before calling this
 *	 function.
 */
void
sysprm_change_parameter_values (const SYSPRM_ASSIGN_VALUE * assignments, bool check, bool set_flag)
{
  SYSPRM_PARAM *prm = NULL;
  for (; assignments != NULL; assignments = assignments->next)
    {
      prm = GET_PRM (assignments->prm_id);
#if defined (CS_MODE)
      if (check)
	{
	  if (!PRM_IS_FOR_CLIENT (prm))
	    {
	      /* skip this assignment */
	      continue;
	    }
	}
#endif
#if defined (SERVER_MODE)
      if (check)
	{
	  if (!PRM_IS_FOR_SERVER (prm) && !PRM_IS_FOR_SESSION (prm))
	    {
	      /* skip this assignment */
	      continue;
	    }
	}
#endif
      sysprm_set_value (prm, assignments->value, set_flag, true);
#if defined (SERVER_MODE)
      if (prm->id == PRM_ID_ACCESS_IP_CONTROL)
	{
	  css_set_accessible_ip_info ();
	}
#endif
    }
}

static int
prm_rewrite_int_list (int *int_list, char *left_side, char *buf, int len)
{
  int list_size, i;
  char *s;
  int n;

  if (int_list == NULL)
    {
      return snprintf (buf, len, "%s", left_side);
    }

  list_size = int_list[0];
  s = buf;
  n = snprintf (s, len, "%s", left_side);
  s += n;
  len -= n;

  for (i = 1; i <= list_size; i++)
    {
      n = snprintf (s, len, "%d,", int_list[i]);
      s += n;
      len -= n;
    }

  if (list_size > 0)
    {
      /* remove last "," */
      s -= 1;
      len += 1;
    }
  if (len > 0)
    {
      *s = '\0';
    }

  return strlen (buf);
}

static const KEYVAL *
prm_get_keyval (const SYSPRM_PARAM * prm, int value, const char *name)
{
  switch (prm->id)
    {
    case PRM_ID_ER_LOG_LEVEL:
      return prm_keyword (value, name, er_log_level_words, DIM (er_log_level_words));

    case PRM_ID_LOG_ISOLATION_LEVEL:
      return prm_keyword (value, name, isolation_level_words, DIM (isolation_level_words));

    case PRM_ID_PB_DEBUG_PAGE_VALIDATION_LEVEL:
      return prm_keyword (value, name, pgbuf_debug_page_validation_level_words,
			  DIM (pgbuf_debug_page_validation_level_words));

    case PRM_ID_HA_MODE:
    case PRM_ID_HA_MODE_FOR_SA_UTILS_ONLY:
      return prm_keyword (value, name, ha_mode_words, DIM (ha_mode_words));

    case PRM_ID_HA_SERVER_STATE:
      return prm_keyword (value, name, ha_server_state_words, DIM (ha_server_state_words));

    case PRM_ID_HA_LOG_APPLIER_STATE:
      return prm_keyword (value, name, ha_log_applier_state_words, DIM (ha_log_applier_state_words));

    case PRM_ID_COMPAT_MODE:
      return prm_keyword (value, name, compat_words, DIM (compat_words));

    case PRM_ID_INDEX_SORT_METHOD:
      return prm_keyword (value, name, index_sort_method_words, DIM (index_sort_method_words));

    case PRM_ID_CHECK_PEER_ALIVE:
      return prm_keyword (value, name, check_peer_alive_words, DIM (check_peer_alive_words));

    case PRM_ID_QUERY_TRACE_FORMAT:
      return prm_keyword (value, name, query_trace_format_words, DIM (query_trace_format_words));

    case PRM_ID_FAULT_INJECTION_TEST:
      return prm_keyword (value, name, fi_test_words, DIM (fi_test_words));

    case PRM_ID_HA_REPL_FILTER_TYPE:
      return prm_keyword (value, name, ha_repl_filter_type_words, DIM (ha_repl_filter_type_words));

    case PRM_ID_TDE_DEFAULT_ALGORITHM:
      return prm_keyword (value, name, tde_algorithm_words, DIM (tde_algorithm_words));

    case PRM_ID_REGEXP_ENGINE:
      return prm_keyword (value, name, regexp_engine_words, DIM (regexp_engine_words));

    default:
      assert (false);
      break;
    }

  return NULL;
}

/*
 * prm_print - Print a parameter to the buffer
 *   return: number of chars printed
 *   prm(in): parameter
 *   buf(out): print buffer
 *   len(in): length of the buffer
 *   print_mode(in): print name/id or just value of the parameter
 */
static int
prm_print (const SYSPRM_PARAM * prm, char *buf, size_t len, PRM_PRINT_MODE print_mode,
	   PRM_PRINT_VALUE_MODE print_value_mode)
{
  int n = 0;
  int error = NO_ERROR;
  char left_side[PRM_DEFAULT_BUFFER_SIZE];
  const SYSPRM_PARAM_VALUE *prm_value;

  if (len == 0)
    {
      /* don't print anything */
      return 0;
    }

  memset (left_side, 0, PRM_DEFAULT_BUFFER_SIZE);

  assert (prm != NULL && buf != NULL && len > 0);

  if (PRM_DIFFERENT_UNIT (prm))
    {
      assert (prm->get_dup != NULL);
    }

  if (print_mode == PRM_PRINT_NAME)
    {
      snprintf (left_side, PRM_DEFAULT_BUFFER_SIZE, "%s=", prm->name);
    }

  if (print_value_mode == PRM_PRINT_DEFAULT_VAL)
    {
      prm_value = &prm->default_value;
    }
  else
    {
      prm_value = &prm->value;
    }

  if (PRM_IS_INTEGER (prm))
    {
      int val = PRM_GET_INT (*prm_value);
      int left_side_len = strlen (left_side);

      if (PRM_DIFFERENT_UNIT (prm) && !PRM_HAS_SIZE_UNIT (prm) && !PRM_HAS_TIME_UNIT (prm))
	{
	  PRM_ADJUST_FOR_GET_INTEGER_TO_INTEGER (prm, &val, &val, &error);
	  if (error != NO_ERROR)
	    {
	      assert_release (false);
	      return n;
	    }
	}

      if (PRM_HAS_SIZE_UNIT (prm))
	{
	  UINT64 dup_val = 0;
	  val = PRM_GET_INT (*prm_value);

	  if (PRM_DIFFERENT_UNIT (prm))
	    {
	      PRM_ADJUST_FOR_GET_INTEGER_TO_BIGINT (prm, &dup_val, &val, &error);
	      if (error != NO_ERROR)
		{
		  assert_release (false);
		  return n;
		}
	    }
	  else
	    {
	      assert_release (false);
	    }

	  (void) util_byte_to_size_string (left_side + left_side_len, PRM_DEFAULT_BUFFER_SIZE - left_side_len, dup_val);
	  n = snprintf (buf, len, "%s", left_side);
	}
      else if (PRM_HAS_TIME_UNIT (prm))
	{
	  INT64 dup_val;
	  val = PRM_GET_INT (*prm_value);

	  if (PRM_DIFFERENT_UNIT (prm) && val >= 0)
	    {
	      UINT64 tmp_val;
	      PRM_ADJUST_FOR_GET_INTEGER_TO_BIGINT (prm, &tmp_val, &val, &error);
	      if (error != NO_ERROR)
		{
		  assert_release (false);
		  return n;
		}
	      dup_val = (INT64) tmp_val;
	    }
	  else
	    {
	      dup_val = (INT64) val;
	    }

	  (void) util_msec_to_time_string (left_side + left_side_len, PRM_DEFAULT_BUFFER_SIZE - left_side_len, dup_val);
	  n = snprintf (buf, len, "%s", left_side);
	}
      else
	{
	  n = snprintf (buf, len, "%s%d", left_side, val);
	}
    }
  else if (PRM_IS_BIGINT (prm))
    {
      UINT64 val = PRM_GET_BIGINT (*prm_value);
      int left_side_len = strlen (left_side);

      if (PRM_DIFFERENT_UNIT (prm))
	{
	  PRM_ADJUST_FOR_GET_BIGINT_TO_BIGINT (prm, &val, &val, &error);
	  if (error != NO_ERROR)
	    {
	      assert_release (false);
	      return n;
	    }
	}

      if (PRM_HAS_SIZE_UNIT (prm))
	{
	  (void) util_byte_to_size_string (left_side + left_side_len, PRM_DEFAULT_BUFFER_SIZE - left_side_len, val);
	  n = snprintf (buf, len, "%s", left_side);
	}
      else
	{
	  n = snprintf (buf, len, "%s%lld", left_side, (unsigned long long) val);
	}
    }
  else if (PRM_IS_BOOLEAN (prm))
    {
      n = snprintf (buf, len, "%s%c", left_side, (PRM_GET_BOOL (*prm_value) ? 'y' : 'n'));
    }
  else if (PRM_IS_FLOAT (prm))
    {
      float val = PRM_GET_FLOAT (*prm_value);
      int left_side_len = strlen (left_side);

      if (PRM_DIFFERENT_UNIT (prm) && !PRM_HAS_SIZE_UNIT (prm))
	{
	  PRM_ADJUST_FOR_GET_FLOAT_TO_FLOAT (prm, &val, &val, &error);
	  if (error != NO_ERROR)
	    {
	      assert_release (false);
	      return n;
	    }
	}

      if (PRM_HAS_SIZE_UNIT (prm))
	{
	  UINT64 dup_val = 0;
	  val = PRM_GET_FLOAT (*prm_value);

	  if (PRM_DIFFERENT_UNIT (prm))
	    {
	      PRM_ADJUST_FOR_GET_FLOAT_TO_BIGINT (prm, &dup_val, &val, &error);
	      if (error != NO_ERROR)
		{
		  assert_release (false);
		  return n;
		}
	    }
	  else
	    {
	      assert_release (false);
	    }

	  (void) util_byte_to_size_string (left_side + left_side_len, PRM_DEFAULT_BUFFER_SIZE - left_side_len, dup_val);
	  n = snprintf (buf, len, "%s", left_side);
	}
      else
	{
	  n = snprintf (buf, len, "%s%f", left_side, val);
	}
    }
  else if (PRM_IS_STRING (prm))
    {
      n = snprintf (buf, len, "%s\"%s\"", left_side, (PRM_GET_STRING (*prm_value) ? PRM_GET_STRING (*prm_value) : ""));
    }
  else if (PRM_IS_KEYWORD (prm))
    {
      const KEYVAL *keyvalp = NULL;

      switch (prm->id)
	{
	case PRM_ID_HA_REPL_FILTER_TYPE:
	case PRM_ID_TDE_DEFAULT_ALGORITHM:
	case PRM_ID_REGEXP_ENGINE:
	  keyvalp = prm_get_keyval (prm, PRM_GET_INT (prm->value), NULL);
	  break;
	default:
	  keyvalp = prm_get_keyval (prm, PRM_GET_INT (*prm_value), NULL);
	  break;
	}

      if (keyvalp)
	{
	  n = snprintf (buf, len, "%s\"%s\"", left_side, keyvalp->key);
	}
      else
	{
	  n = snprintf (buf, len, "%s%d", left_side, PRM_GET_INT (*prm_value));
	}
    }
  else if (PRM_IS_INTEGER_LIST (prm))
    {
      n = prm_rewrite_int_list (PRM_GET_INTEGER_LIST (*prm_value), left_side, buf, len);
    }
  else
    {
      n = snprintf (buf, len, "%s?", left_side);
    }

  return n;
}

/*
 * sysprm_print_sysprm_value () - print sysprm_value
 *
 * return	   : length of printed string
 * prm_id (in)	   : parameter ID (to which sysprm_value belongs).
 * value (in)	   : printed sysprm_value
 * buf (in/out)	   : printing destination
 * len (in)	   : maximum size of printed string
 * print_mode (in) : PRM_PRINT_MODE
 */
static int
sysprm_print_sysprm_value (PARAM_ID prm_id, SYSPRM_VALUE value, char *buf, size_t len, PRM_PRINT_MODE print_mode)
{
  int n = 0;
  int error = NO_ERROR;
  char left_side[PRM_DEFAULT_BUFFER_SIZE];
  SYSPRM_PARAM *prm = NULL;

  if (len == 0)
    {
      /* don't print anything */
      return 0;
    }

  memset (left_side, 0, PRM_DEFAULT_BUFFER_SIZE);

  assert (buf != NULL && len > 0);
  prm = GET_PRM (prm_id);

  if (PRM_DIFFERENT_UNIT (prm))
    {
      assert (prm->get_dup != NULL);
    }

  if (print_mode == PRM_PRINT_NAME)
    {
      snprintf (left_side, PRM_DEFAULT_BUFFER_SIZE, "%s=", prm->name);
    }

  if (PRM_IS_INTEGER (prm))
    {
      int val = value.i;
      int left_side_len = strlen (left_side);

      if (PRM_DIFFERENT_UNIT (prm) && !PRM_HAS_SIZE_UNIT (prm) && !PRM_HAS_TIME_UNIT (prm))
	{
	  PRM_ADJUST_FOR_GET_INTEGER_TO_INTEGER (prm, &val, &val, &error);
	  if (error != NO_ERROR)
	    {
	      assert_release (false);
	      return n;
	    }
	}

      if (PRM_HAS_SIZE_UNIT (prm))
	{
	  UINT64 dup_val = 0;
	  val = value.i;

	  if (PRM_DIFFERENT_UNIT (prm))
	    {
	      PRM_ADJUST_FOR_GET_INTEGER_TO_BIGINT (prm, &dup_val, &val, &error);
	      if (error != NO_ERROR)
		{
		  assert_release (false);
		  return n;
		}
	    }
	  else
	    {
	      assert_release (false);
	    }

	  (void) util_byte_to_size_string (left_side + left_side_len, PRM_DEFAULT_BUFFER_SIZE - left_side_len, dup_val);
	  n = snprintf (buf, len, "%s", left_side);
	}
      else if (PRM_HAS_TIME_UNIT (prm))
	{
	  INT64 dup_val;
	  val = value.i;

	  if (PRM_DIFFERENT_UNIT (prm) && val >= 0)
	    {
	      UINT64 tmp_val;
	      PRM_ADJUST_FOR_GET_INTEGER_TO_BIGINT (prm, &tmp_val, &val, &error);
	      if (error != NO_ERROR)
		{
		  assert_release (false);
		  return n;
		}
	      dup_val = (INT64) tmp_val;
	    }
	  else
	    {
	      dup_val = (INT64) val;
	    }

	  (void) util_msec_to_time_string (left_side + left_side_len, PRM_DEFAULT_BUFFER_SIZE - left_side_len, dup_val);
	  n = snprintf (buf, len, "%s", left_side);
	}
      else
	{
	  n = snprintf (buf, len, "%s%d", left_side, val);
	}
    }
  else if (PRM_IS_BIGINT (prm))
    {
      UINT64 val = value.bi;
      int left_side_len = strlen (left_side);

      if (PRM_DIFFERENT_UNIT (prm))
	{
	  PRM_ADJUST_FOR_GET_BIGINT_TO_BIGINT (prm, &val, &val, &error);
	  if (error != NO_ERROR)
	    {
	      assert_release (false);
	      return n;
	    }
	}

      if (PRM_HAS_SIZE_UNIT (prm))
	{
	  (void) util_byte_to_size_string (left_side + left_side_len, PRM_DEFAULT_BUFFER_SIZE - left_side_len, val);
	  n = snprintf (buf, len, "%s", left_side);
	}
      else
	{
	  n = snprintf (buf, len, "%s%lld", left_side, (unsigned long long) val);
	}
    }
  else if (PRM_IS_BOOLEAN (prm))
    {
      n = snprintf (buf, len, "%s%c", left_side, (value.b ? 'y' : 'n'));
    }
  else if (PRM_IS_FLOAT (prm))
    {
      float val = value.f;
      int left_side_len = strlen (left_side);

      if (PRM_DIFFERENT_UNIT (prm) && !PRM_HAS_SIZE_UNIT (prm))
	{
	  PRM_ADJUST_FOR_GET_FLOAT_TO_FLOAT (prm, &val, &val, &error);
	  if (error != NO_ERROR)
	    {
	      assert_release (false);
	      return n;
	    }
	}

      if (PRM_HAS_SIZE_UNIT (prm))
	{
	  UINT64 dup_val = 0;
	  val = value.f;

	  if (PRM_DIFFERENT_UNIT (prm))
	    {
	      PRM_ADJUST_FOR_GET_FLOAT_TO_BIGINT (prm, &dup_val, &val, &error);
	      if (error != NO_ERROR)
		{
		  assert_release (false);
		  return n;
		}
	    }
	  else
	    {
	      assert_release (false);
	    }

	  (void) util_byte_to_size_string (left_side + left_side_len, PRM_DEFAULT_BUFFER_SIZE - left_side_len, dup_val);
	  n = snprintf (buf, len, "%s", left_side);
	}
      else
	{
	  n = snprintf (buf, len, "%s%f", left_side, val);
	}
    }
  else if (PRM_IS_STRING (prm))
    {
      n = snprintf (buf, len, "%s\"%s\"", left_side, (value.str != NULL ? value.str : ""));
    }
  else if (PRM_IS_KEYWORD (prm))
    {
      const KEYVAL *keyvalp = NULL;

      keyvalp = prm_get_keyval (prm, value.i, NULL);
      if (keyvalp)
	{
	  n = snprintf (buf, len, "%s\"%s\"", left_side, keyvalp->key);
	}
      else
	{
	  n = snprintf (buf, len, "%s%d", left_side, value.i);
	}
    }
  else if (PRM_IS_INTEGER_LIST (prm))
    {
      n = prm_rewrite_int_list (value.integer_list, left_side, buf, len);
    }
  else
    {
      n = snprintf (buf, len, "%s?", left_side);
    }

  return n;
}

/*
 * sysprm_obtain_parameters () - Get parameter values
 *
 * return		: SYSPRM_ERR code.
 * data (in)	        : string containing the names of parameters.
 * prm_values_ptr (out) : list of ids and values for the parameters read from
 *			  data.
 *
 * NOTE: Multiple parameters can be obtained by providing a string like:
 *	 "param_name1; param_name2; ..."
 *	 If some values must be read from server, PRM_ERR_NOT_FOR_CLIENT is
 *	 returned.
 */
SYSPRM_ERR
sysprm_obtain_parameters (char *data, SYSPRM_ASSIGN_VALUE ** prm_values_ptr)
{
  char buf[LINE_MAX], *p = NULL, *name = NULL;
  SYSPRM_PARAM *prm = NULL;
  SYSPRM_ASSIGN_VALUE *prm_value_list = NULL, *last_prm_value = NULL;
  SYSPRM_ASSIGN_VALUE *prm_value = NULL;
  SYSPRM_ERR error = PRM_ERR_NO_ERROR, scope_error = PRM_ERR_NO_ERROR;

  if (!data || *data == '\0')
    {
      return PRM_ERR_BAD_VALUE;
    }

  if (intl_mbs_ncpy (buf, data, LINE_MAX) == NULL)
    {
      return PRM_ERR_BAD_VALUE;
    }

  assert (prm_values_ptr != NULL);
  *prm_values_ptr = NULL;

  p = buf;
  do
    {
      /* read name */
      while (char_isspace (*p))
	{
	  p++;
	}
      if (*p == '\0')
	{
	  break;
	}
      name = p;

      while (*p && !char_isspace (*p) && *p != ';')
	{
	  p++;
	}

      if (*p)
	{
	  *p++ = '\0';
	  while (char_isspace (*p))
	    {
	      p++;
	    }
	  if (*p == ';')
	    {
	      p++;
	    }
	}

      prm = prm_find (name, NULL);
      if (prm == NULL)
	{
	  error = PRM_ERR_UNKNOWN_PARAM;
	  break;
	}
      else if (prm->value.is_null == true)
	{
	  error = PRM_ERR_NO_VALUE;
	  break;
	}

#if defined (CS_MODE)
      if (!PRM_IS_FOR_CLIENT (prm) && !PRM_IS_FOR_SERVER (prm))
	{
	  error = PRM_ERR_CANNOT_CHANGE;
	  break;
	}

      if ((PRM_IS_FOR_SERVER (prm) && !PRM_IS_FOR_CLIENT (prm)) || PRM_IS_GET_SERVER (prm))
	{
	  /* have to read the value on server */
	  scope_error = PRM_ERR_NOT_FOR_CLIENT;
	}
#endif /* CS_MODE */

      /* create a SYSPRM_ASSING_VALUE object to store parameter value */
      prm_value = (SYSPRM_ASSIGN_VALUE *) malloc (sizeof (SYSPRM_ASSIGN_VALUE));
      if (prm_value == NULL)
	{
	  error = PRM_ERR_NO_MEM_FOR_PRM;
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (SYSPRM_ASSIGN_VALUE));
	  break;
	}
      memset (prm_value, 0x00, sizeof (SYSPRM_ASSIGN_VALUE));
      prm_value->prm_id = prm->id;

#if defined (CS_MODE)
      if (PRM_IS_FOR_CLIENT (prm))
	{
	  /* set the value here */
#if defined (MULTI_CONN_TO_A_SERVER)
	  if (PRM_SUB_CLIENT_SESSION (prm->id))
	    {
	      /* the value of the session of the sub-client of this thread */
	      SYSPRM_PARAM sub_client_prm = *prm;

	      sub_client_prm.value.v = PRM_SUB_CLIENT_SESSION_PARAM (prm->id)->value;
	      sysprm_set_sysprm_value_from_parameter (&prm_value->value, &sub_client_prm);
	    }
	  else
#endif
	    {
	      sysprm_set_sysprm_value_from_parameter (&prm_value->value, prm);
	    }
	}
      else
	{
	  memset (&prm_value->value, 0, sizeof (SYSPRM_VALUE));
	}
#else /* CS_MODE */
      sysprm_set_sysprm_value_from_parameter (&prm_value->value, prm);
#endif /* !CS_MODE */

      /* append prm_value to prm_value_list */
      if (prm_value_list != NULL)
	{
	  last_prm_value->next = prm_value;
	  last_prm_value = prm_value;
	}
      else
	{
	  prm_value_list = last_prm_value = prm_value;
	}
    }
  while (*p);

  if (error == PRM_ERR_NO_ERROR)
    {
      /* all parameter names are valid and values can be obtained */
      *prm_values_ptr = prm_value_list;
      /* update error in order to get values from server too if needed */
      error = scope_error;
    }
  else
    {
      /* error obtaining values, clean up */
      sysprm_free_assign_values (&prm_value_list);
    }

  return error;
}

#if !defined(CS_MODE)
/*
 * xsysprm_change_server_parameters () - changes parameter values on server
 *
 * return	    : void
 * assignments (in) : list of changes
 */
void
xsysprm_change_server_parameters (const SYSPRM_ASSIGN_VALUE * assignments)
{
  sysprm_change_parameter_values (assignments, true, true);
}

/*
 * xsysprm_obtain_server_parameters () - get parameter values from server
 *
 * return	   : void
 * prm_values (in) : list of parameters
 *
 * NOTE: Obtains value for parameters that are for server only. For parameters
 *       that are client/server, values should be obtained from client UNLESS
 *       it has PRM_GET_SERVER flag.
 */
void
xsysprm_obtain_server_parameters (SYSPRM_ASSIGN_VALUE * prm_values)
{
  SYSPRM_PARAM *prm = NULL;

  for (; prm_values != NULL; prm_values = prm_values->next)
    {
      prm = GET_PRM (prm_values->prm_id);

      if ((PRM_IS_FOR_SERVER (prm) && !PRM_IS_FOR_CLIENT (prm)) || PRM_IS_GET_SERVER (prm))
	{
	  /* set value */
	  sysprm_set_sysprm_value_from_parameter (&prm_values->value, prm);
	}
    }
}

/*
 * xsysprm_get_force_server_parameters () - obtain values for parameters
 *					    marked as PRM_FORCE_SERVER
 *
 * return : list of values
 *
 * NOTE: This is called after client registers to server.
 */
SYSPRM_ASSIGN_VALUE *
xsysprm_get_force_server_parameters (void)
{
  SYSPRM_ASSIGN_VALUE *force_values = NULL, *last_assign = NULL;
  SYSPRM_PARAM *prm = NULL;
  int i;

  for (i = 0; i < MAX_SYSTEM_PARAMS; i++)
    {
      prm = GET_PRM (i);
      if (PRM_GET_FROM_SERVER (prm))
	{
	  SYSPRM_ASSIGN_VALUE *change_val = (SYSPRM_ASSIGN_VALUE *) malloc (sizeof (SYSPRM_ASSIGN_VALUE));
	  if (change_val == NULL)
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (SYSPRM_ASSIGN_VALUE));
	      goto cleanup;
	    }
	  memset (change_val, 0x00, sizeof (SYSPRM_ASSIGN_VALUE));
	  change_val->prm_id = (PARAM_ID) i;
	  sysprm_set_sysprm_value_from_parameter (&change_val->value, prm);
	  if (force_values != NULL)
	    {
	      last_assign->next = change_val;
	      last_assign = change_val;
	    }
	  else
	    {
	      force_values = last_assign = change_val;
	    }
	}
    }

  return force_values;

cleanup:
  sysprm_free_assign_values (&force_values);
  return NULL;
}

/*
 * xsysprm_dump_server_parameters -
 *   return: none
 */
void
xsysprm_dump_server_parameters (FILE * outfp, unsigned int in_flags, SYSPRM_DUMP_CONDITION if_cond,
				unsigned int out_flags, SYSPRM_DUMP_CONDITION of_cond, bool old_style)
{
  sysprm_dump_parameters (outfp, 'S', in_flags, if_cond, out_flags, of_cond, old_style);
}

/*
 * xsysprm_get_pl_context_parameters () - obtain values for parameters
 *					    marked as PRM_FOR_PL_CONTEXT
 *
 * return : list of values
 *
 */
SYSPRM_ASSIGN_VALUE *
xsysprm_get_pl_context_parameters (int flag)
{
  SYSPRM_ASSIGN_VALUE *pl_ctx_values = NULL, *last_assign = NULL;
  SYSPRM_PARAM *prm = NULL;
  int i;

  for (i = 0; i < MAX_SYSTEM_PARAMS; i++)
    {
      prm = GET_PRM (i);
      if (PRM_IS_FOR_PL_CONTEXT (prm) && (prm->static_flag & flag))
	{
	  SYSPRM_ASSIGN_VALUE *change_val = (SYSPRM_ASSIGN_VALUE *) malloc (sizeof (SYSPRM_ASSIGN_VALUE));
	  if (change_val == NULL)
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (SYSPRM_ASSIGN_VALUE));
	      goto cleanup;
	    }
	  memset (change_val, 0x00, sizeof (SYSPRM_ASSIGN_VALUE));
	  change_val->prm_id = (PARAM_ID) i;
	  sysprm_set_sysprm_value_from_parameter (&change_val->value, prm);
	  if (pl_ctx_values != NULL)
	    {
	      last_assign->next = change_val;
	      last_assign = change_val;
	    }
	  else
	    {
	      pl_ctx_values = last_assign = change_val;
	    }
	}
    }

  return pl_ctx_values;

cleanup:
  sysprm_free_assign_values (&pl_ctx_values);
  return NULL;
}
#endif /* !CS_MODE */

/*
 * sysprm_get_param_range - returns the minimum and maximum value for a SYSPRM_PARAM
 *   return: error code
 *   prm (in): the parameter for which we want the limits
 *   min (out): the minimum possible value for the parameter
 *   max (out): the maximum possible value for the parameter
 */
static SYSPRM_ERR
sysprm_get_param_range (SYSPRM_PARAM * prm, void *min, void *max)
{
  SYSPRM_ERR error = PRM_ERR_NO_ERROR;
  if (PRM_IS_INTEGER (prm))
    {
      if (prm->lower_limit.is_null == false)
	{
	  *((int *) min) = PRM_GET_INT (prm->lower_limit);
	  if (PRM_DIFFERENT_UNIT (prm))
	    {
	      PRM_ADJUST_FOR_GET_INTEGER_TO_INTEGER (prm, (int *) min, (int *) min, &error);
	    }
	}
      else
	{
	  *((int *) min) = INT_MIN;
	}

      if (prm->upper_limit.is_null == false)
	{
	  *((int *) max) = PRM_GET_INT (prm->upper_limit);
	  if (PRM_DIFFERENT_UNIT (prm))
	    {
	      PRM_ADJUST_FOR_GET_INTEGER_TO_INTEGER (prm, (int *) max, (int *) max, &error);
	    }
	}
      else
	{
	  *((int *) max) = INT_MAX;
	}
    }
  else if (PRM_IS_FLOAT (prm))
    {
      if (prm->lower_limit.is_null == false)
	{
	  *((float *) min) = PRM_GET_FLOAT (prm->lower_limit);
	  if (PRM_DIFFERENT_UNIT (prm))
	    {
	      PRM_ADJUST_FOR_GET_FLOAT_TO_FLOAT (prm, (float *) min, (float *) min, &error);
	    }
	}
      else
	{
	  *((float *) min) = FLT_MIN;
	}

      if (prm->upper_limit.is_null == false)
	{
	  *((float *) max) = PRM_GET_FLOAT (prm->upper_limit);
	  if (PRM_DIFFERENT_UNIT (prm))
	    {
	      PRM_ADJUST_FOR_GET_FLOAT_TO_FLOAT (prm, (float *) max, (float *) max, &error);
	    }
	}
      else
	{
	  *((float *) max) = FLT_MAX;
	}
    }
  else if (PRM_IS_BIGINT (prm))
    {
      if (prm->lower_limit.is_null == false)
	{
	  *((UINT64 *) min) = PRM_GET_BIGINT (prm->lower_limit);
	  if (PRM_DIFFERENT_UNIT (prm))
	    {
	      PRM_ADJUST_FOR_GET_BIGINT_TO_BIGINT (prm, (UINT64 *) min, (UINT64 *) min, &error);
	    }
	}
      else
	{
	  *((UINT64 *) min) = 0ULL;
	}

      if (prm->upper_limit.is_null == false)
	{
	  *((UINT64 *) max) = PRM_GET_BIGINT (prm->upper_limit);
	  if (PRM_DIFFERENT_UNIT (prm))
	    {
	      PRM_ADJUST_FOR_GET_BIGINT_TO_BIGINT (prm, (UINT64 *) max, (UINT64 *) max, &error);
	    }
	}
      else
	{
	  *((UINT64 *) max) = ULLONG_MAX;
	}
    }
  else
    {
      return PRM_ERR_BAD_VALUE;
    }

  if (error != NO_ERROR)
    {
      return PRM_ERR_BAD_VALUE;
    }

  return PRM_ERR_NO_ERROR;
}

/*
 * sysprm_get_range - returns the minimum and maximum value
 *                    for a paramter, given by its name
 *   return: error code
 *   param_id (in): parameter id
 *   min (out): the minimum possible value for the parameter
 *   max (out): the maximum possible value for the parameter
 */
int
sysprm_get_range (PARAM_ID param_id, void *min, void *max)
{
  if (param_id < PRM_FIRST_ID || param_id > PRM_LAST_ID)
    {
      return PRM_ERR_UNKNOWN_PARAM;
    }

  if (PRM_DIFFERENT_UNIT (GET_PRM (param_id)))
    {
      assert (GET_PRM (param_id)->get_dup != NULL);
    }
  return sysprm_get_param_range (GET_PRM (param_id), min, max);
}

/*
 * sysprm_check_range -
 *   return:
 *   param_id (in): parameter id
 *   value (in): parameter value
 */
int
sysprm_check_range (PARAM_ID param_id, void *value)
{
  if (param_id < PRM_FIRST_ID || param_id > PRM_LAST_ID)
    {
      return PRM_ERR_UNKNOWN_PARAM;
    }

  return prm_check_range (GET_PRM (param_id), value);
}

/*
 * prm_check_range -
 *   return:
 *   prm(in):
 *   value (in):
 */
static int
prm_check_range (SYSPRM_PARAM * prm, void *value)
{
  int error = NO_ERROR;

  if (PRM_DIFFERENT_UNIT (prm))
    {
      assert (prm->set_dup != NULL);
    }

  if (PRM_IS_INTEGER (prm) || PRM_IS_KEYWORD (prm))
    {
      int val;

      if (PRM_DIFFERENT_UNIT (prm))
	{
	  if (PRM_HAS_SIZE_UNIT (prm))
	    {
	      PRM_ADJUST_FOR_SET_BIGINT_TO_INTEGER (prm, &val, (UINT64 *) value, &error);
	    }
	  else if (PRM_HAS_TIME_UNIT (prm))
	    {
	      INT64 *dup_val = (INT64 *) value;

	      if (*dup_val >= 0)
		{
		  UINT64 tmp_val = (UINT64) * dup_val;
		  PRM_ADJUST_FOR_SET_BIGINT_TO_INTEGER (prm, &val, &tmp_val, &error);
		}
	      else
		{
		  /* a negative value is stored as it is; it must fit in int to keep its meaning (-1 infinite) */
		  if (*dup_val < INT_MIN)
		    {
		      return PRM_ERR_BAD_VALUE;
		    }
		  val = (int) *dup_val;
		}
	    }
	  else
	    {
	      PRM_ADJUST_FOR_SET_INTEGER_TO_INTEGER (prm, &val, (int *) value, &error);
	    }
	  if (error != NO_ERROR)
	    {
	      return PRM_ERR_BAD_VALUE;
	    }
	}
      else if (PRM_HAS_TIME_UNIT (prm))
	{
	  /* sysprm_generate_new_value gives a time value as INT64; it is stored as int without conversion */
	  INT64 dup_val = *((INT64 *) value);

	  if (dup_val < INT_MIN || dup_val > INT_MAX)
	    {
	      return PRM_ERR_BAD_VALUE;
	    }
	  val = (int) dup_val;
	}
      else
	{
	  val = *((int *) value);
	}

      if ((prm->upper_limit.is_null == false && PRM_GET_INT (prm->upper_limit) < val)
	  || (prm->lower_limit.is_null == false && PRM_GET_INT (prm->lower_limit) > val))
	{
	  return PRM_ERR_BAD_RANGE;
	}
    }
  else if (PRM_IS_FLOAT (prm))
    {
      float val;
      float lower, upper;

      lower = upper = 0;	/* to make compilers be silent */
      if (PRM_DIFFERENT_UNIT (prm))
	{
	  if (PRM_HAS_SIZE_UNIT (prm))
	    {
	      PRM_ADJUST_FOR_SET_BIGINT_TO_FLOAT (prm, &val, (UINT64 *) value, &error);
	    }
	  else
	    {
	      PRM_ADJUST_FOR_SET_FLOAT_TO_FLOAT (prm, &val, (float *) value, &error);
	    }
	  if (error != NO_ERROR)
	    {
	      return PRM_ERR_BAD_VALUE;
	    }

	  if (prm->upper_limit.is_null == false)
	    {
	      upper = ceilf (PRM_GET_FLOAT (prm->upper_limit) * 100) / 100;
	    }

	  if (prm->lower_limit.is_null == false)
	    {
	      lower = ceilf (PRM_GET_FLOAT (prm->lower_limit) * 100) / 100;
	    }
	}
      else
	{
	  val = *((float *) value);

	  if (prm->upper_limit.is_null == false)
	    {
	      upper = PRM_GET_FLOAT (prm->upper_limit);
	    }

	  if (prm->lower_limit.is_null == false)
	    {
	      lower = PRM_GET_FLOAT (prm->lower_limit);
	    }
	}

      if ((prm->upper_limit.is_null == false && upper < val) || (prm->lower_limit.is_null == false && lower > val))
	{
	  return PRM_ERR_BAD_RANGE;
	}
    }
  else if (PRM_IS_BIGINT (prm))
    {
      UINT64 val;

      if (PRM_DIFFERENT_UNIT (prm))
	{
	  PRM_ADJUST_FOR_SET_BIGINT_TO_BIGINT (prm, &val, (UINT64 *) value, &error);
	  if (error != NO_ERROR)
	    {
	      return PRM_ERR_BAD_VALUE;
	    }
	}
      else
	{
	  val = *((UINT64 *) value);
	}

      if ((prm->upper_limit.is_null == false && PRM_GET_BIGINT (prm->upper_limit) < val)
	  || (prm->lower_limit.is_null == false && PRM_GET_BIGINT (prm->lower_limit) > val))
	{
	  return PRM_ERR_BAD_RANGE;
	}
    }
  else
    {
      return PRM_ERR_BAD_VALUE;
    }

  return PRM_ERR_NO_ERROR;
}

#if defined (SERVER_MODE)
/*
 * prm_check_stored_range () - check a value that is already in the stored unit against the limits of the parameter
 *
 * return     : PRM_ERR_NO_ERROR, PRM_ERR_BAD_VALUE or PRM_ERR_BAD_RANGE
 * prm (in)   : system parameter
 * value (in) : value in the stored unit, as a client packs it after sysprm_generate_new_value
 *
 * NOTE: prm_check_range converts a value from the user unit and compares the result with the limits, so the limits
 *       are in the stored unit and this function compares the value with them directly. The rounding of the float
 *       limits of a parameter with a different unit is the same as in prm_check_range, so a value the client accepts
 *       is accepted here too. Types without limits (bool, string, integer list) have no range to check.
 */
static SYSPRM_ERR
prm_check_stored_range (const SYSPRM_PARAM * prm, const SYSPRM_VALUE * value)
{
  if (PRM_IS_INTEGER (prm) || PRM_IS_KEYWORD (prm))
    {
      if ((prm->upper_limit.is_null == false && PRM_GET_INT (prm->upper_limit) < value->i)
	  || (prm->lower_limit.is_null == false && PRM_GET_INT (prm->lower_limit) > value->i))
	{
	  return PRM_ERR_BAD_RANGE;
	}
    }
  else if (PRM_IS_FLOAT (prm))
    {
      float lower = 0, upper = 0;

      if (!isfinite (value->f))
	{
	  /* a comparison with NaN is false, so the limits would not refuse it */
	  return PRM_ERR_BAD_VALUE;
	}
      if (prm->upper_limit.is_null == false)
	{
	  upper = PRM_GET_FLOAT (prm->upper_limit);
	}
      if (prm->lower_limit.is_null == false)
	{
	  lower = PRM_GET_FLOAT (prm->lower_limit);
	}
      if (PRM_DIFFERENT_UNIT (prm))
	{
	  upper = ceilf (upper * 100) / 100;
	  lower = ceilf (lower * 100) / 100;
	}

      if ((prm->upper_limit.is_null == false && upper < value->f)
	  || (prm->lower_limit.is_null == false && lower > value->f))
	{
	  return PRM_ERR_BAD_RANGE;
	}
    }
  else if (PRM_IS_BIGINT (prm))
    {
      if ((prm->upper_limit.is_null == false && PRM_GET_BIGINT (prm->upper_limit) < value->bi)
	  || (prm->lower_limit.is_null == false && PRM_GET_BIGINT (prm->lower_limit) > value->bi))
	{
	  return PRM_ERR_BAD_RANGE;
	}
    }

  return PRM_ERR_NO_ERROR;
}

/*
 * sysprm_check_server_assignments () - check on the server a list of changes a client asked for
 *
 * return	     : PRM_ERR_NO_ERROR or the error of the first change that is refused
 * assignments (in)  : list of changes unpacked from the request
 * need_dba (out)    : true if a change is for a parameter only a DBA group member may change
 *
 * NOTE: The client checks these rules and more before it sends the request (sysprm_validate_change_parameters and
 *       db_set_system_parameters), but the server cannot trust the request. The server checks again what it reads
 *       or what could harm it; checks of the client for values the server keeps for the session but does not use
 *       (for example optimization_level or the names of the intl_* languages) are not repeated. The checks are:
 *       - the parameter can be changed on-line (PRM_USER_CHANGE, or PRM_TEST_CHANGE in test mode);
 *       - the value is within the limits of the parameter, and a float value is finite;
 *       - the time zone string is a valid region, because applying it reads the string;
 *       - a parameter that is not a session parameter for the client needs a DBA group member, which the caller
 *         checks, because it needs the transaction of the client.
 *       Changes for parameters that are neither for server nor for session are skipped, as when they are applied
 *       (sysprm_change_parameter_values): a client sends them in the same request.
 */
SYSPRM_ERR
sysprm_check_server_assignments (const SYSPRM_ASSIGN_VALUE * assignments, bool * need_dba)
{
  const SYSPRM_PARAM *prm = NULL;
  SYSPRM_ERR rc = PRM_ERR_NO_ERROR;

  assert (need_dba != NULL);
  *need_dba = false;

  for (; assignments != NULL; assignments = assignments->next)
    {
      prm = GET_PRM (assignments->prm_id);
      if (!PRM_IS_FOR_SERVER (prm) && !PRM_IS_FOR_SESSION (prm))
	{
	  /* not applied on the server */
	  continue;
	}

      if (!PRM_USER_CAN_CHANGE (prm) && !(PRM_TEST_CHANGE_ONLY (prm) && prm_get_bool_value (PRM_ID_TEST_MODE)))
	{
	  return PRM_ERR_CANNOT_CHANGE;
	}

      if (prm->id == PRM_ID_TIMEZONE)
	{
	  const char *tz_str = assignments->value.str;

	  if (tz_str == NULL || tz_str_to_region (tz_str, strlen (tz_str), NULL) != NO_ERROR)
	    {
	      return PRM_ERR_BAD_VALUE;
	    }
	}

      rc = prm_check_stored_range (prm, &assignments->value);
      if (rc != PRM_ERR_NO_ERROR)
	{
	  return rc;
	}

      if (!PRM_IS_FOR_CLIENT (prm) || !PRM_IS_FOR_SESSION (prm))
	{
	  *need_dba = true;
	}
    }

  return PRM_ERR_NO_ERROR;
}
#endif /* SERVER_MODE */

/*
 * sysprm_generate_new_value () - converts string into a system parameter value
 *
 * return	   : SYSPRM_ERR
 * prm (in)	   : target system parameter
 * value (in)	   : parameter value in char * format
 * check (in)	   : check if value can be changed. set to false if value
 *		     should be forced
 * new_value (out) : SYSPRM_VALUE converted from string
 */
static SYSPRM_ERR
sysprm_generate_new_value (SYSPRM_PARAM * prm, const char *value, bool check, SYSPRM_VALUE * new_value)
{
  char *end = NULL;
  int error = NO_ERROR;
  int set_min = 0, set_max = 0, set_default = 0;
  SYSPRM_ERR ret = PRM_ERR_NO_ERROR;
  SYSPRM_VALUE min, max;

  if (prm == NULL)
    {
      return PRM_ERR_UNKNOWN_PARAM;
    }
  if (value == NULL)
    {
      return PRM_ERR_BAD_VALUE;
    }

  assert (new_value != NULL);

  if (PRM_DIFFERENT_UNIT (prm))
    {
      assert (prm->set_dup != NULL);
    }

#if defined (CS_MODE)
  if (check)
    {
      /* check the scope of parameter */
      if (PRM_IS_FOR_CLIENT (prm))
	{
	  if (PRM_IS_FOR_SESSION (prm))
	    {
	      /* the value in session state must also be updated. user doesn't have to be part of DBA group. */
	      ret = PRM_ERR_NOT_FOR_CLIENT_NO_AUTH;
	    }
	  else if (PRM_IS_FOR_SERVER (prm))
	    {
	      /* the value has to be changed on server too. user has to be part of DBA group. */
	      ret = PRM_ERR_NOT_FOR_CLIENT;
	    }
	}
      else
	{
	  if (PRM_IS_FOR_SERVER (prm))
	    {
	      /* this value is only for server. user has to be DBA. */
	      ret = PRM_ERR_NOT_FOR_CLIENT;
	    }
	  else
	    {
	      /* not for client or server, cannot be changed on-line */
	      return PRM_ERR_CANNOT_CHANGE;
	    }
	}
    }
#endif /* CS_MODE */

#if defined (SERVER_MODE)
  if (check)
    {
      if (!PRM_IS_FOR_SERVER (prm) && !PRM_IS_FOR_SESSION (prm))
	{
	  return PRM_ERR_NOT_FOR_SERVER;
	}
    }
#endif /* SERVER_MODE */

  if (strcasecmp (value, PRM_VALUE_DEFAULT) == 0)
    {
      set_default = true;
    }
  else if (strcasecmp (value, PRM_VALUE_MAX) == 0)
    {
      set_max = true;
    }
  else if (strcasecmp (value, PRM_VALUE_MIN) == 0)
    {
      set_min = true;
    }
#if defined(CS_MODE)
  if (!set_default)
    {
      if (prm->id == PRM_ID_INTL_NUMBER_LANG || prm->id == PRM_ID_INTL_DATE_LANG)
	{
	  INTL_LANG dummy;

	  if (lang_get_lang_id_from_name (value, &dummy) != 0)
	    {
	      return PRM_ERR_BAD_VALUE;
	    }
	}
      if (prm->id == PRM_ID_INTL_COLLATION)
	{
	  LANG_COLLATION *lc = NULL;
	  if (value != NULL)
	    {
	      lc = lang_get_collation_by_name (value);
	    }

	  if (lc == NULL)
	    {
	      return PRM_ERR_BAD_VALUE;
	    }
	}
      if (prm->id == PRM_ID_TIMEZONE)
	{
	  int er_status = NO_ERROR;

	  if (value != NULL)
	    {
	      er_status = tz_str_to_region (value, strlen (value), NULL);
	      if (er_status != NO_ERROR)
		{
		  return PRM_ERR_BAD_VALUE;
		}
	    }
	}
    }
#endif
  if (set_max || set_min)
    {
      ret = sysprm_get_param_range (prm, &min, &max);
      if (ret != PRM_ERR_NO_ERROR)
	{
	  return PRM_ERR_BAD_VALUE;
	}
      if (set_min)
	{
	  *new_value = min;
	}
      else
	{
	  *new_value = max;
	}
      return PRM_ERR_NO_ERROR;
    }
  switch (prm->datatype)
    {
    case PRM_INTEGER:
      {
	/* convert string to int */
	int val = 0;

	if (set_default)
	  {
	    new_value->i = PRM_GET_INT (prm->default_value);
	    break;
	  }

	if (PRM_HAS_SIZE_UNIT (prm))
	  {
	    UINT64 dup_val;
	    if (util_size_string_to_byte (&dup_val, value) != NO_ERROR)
	      {
		return PRM_ERR_BAD_VALUE;
	      }

	    if (prm_check_range (prm, (void *) &dup_val) != NO_ERROR)
	      {
		return PRM_ERR_BAD_RANGE;
	      }

	    if (PRM_DIFFERENT_UNIT (prm))
	      {
		PRM_ADJUST_FOR_SET_BIGINT_TO_INTEGER (prm, &val, &dup_val, &error);
		if (error != NO_ERROR)
		  {
		    return PRM_ERR_BAD_VALUE;
		  }
	      }
	    else
	      {
		return PRM_ERR_BAD_VALUE;
	      }
	  }
	else if (PRM_HAS_TIME_UNIT (prm))
	  {
	    INT64 dup_val;

	    if (util_time_string_to_msec (&dup_val, (char *) value) != NO_ERROR)
	      {
		return PRM_ERR_BAD_VALUE;
	      }

	    if (prm_check_range (prm, (void *) &dup_val) != NO_ERROR)
	      {
		return PRM_ERR_BAD_RANGE;
	      }

	    if (PRM_DIFFERENT_UNIT (prm) && dup_val >= 0)
	      {
		UINT64 tmp_val = (UINT64) dup_val;
		PRM_ADJUST_FOR_SET_BIGINT_TO_INTEGER (prm, &val, &tmp_val, &error);
		if (error != NO_ERROR)
		  {
		    return PRM_ERR_BAD_VALUE;
		  }
	      }
	    else
	      {
		val = (int) dup_val;
	      }
	  }
	else
	  {
	    int result;

	    result = parse_int (&val, value, 10);

	    if (result != 0)
	      {
		return PRM_ERR_BAD_VALUE;
	      }

	    if (prm_check_range (prm, (void *) &val) != NO_ERROR)
	      {
		return PRM_ERR_BAD_RANGE;
	      }

	    if (PRM_DIFFERENT_UNIT (prm))
	      {
		PRM_ADJUST_FOR_SET_INTEGER_TO_INTEGER (prm, &val, &val, &error);
		if (error != NO_ERROR)
		  {
		    return PRM_ERR_BAD_VALUE;
		  }
	      }
	  }

	new_value->i = val;
	break;
      }

    case PRM_BIGINT:
      {
	/* convert string to UINT64 */
	int result;
	UINT64 val;
	char *end_p;

	if (set_default)
	  {
	    new_value->bi = PRM_GET_BIGINT (prm->default_value);
	    break;
	  }

	if (PRM_HAS_SIZE_UNIT (prm))
	  {
	    if (util_size_string_to_byte (&val, value) != NO_ERROR)
	      {
		return PRM_ERR_BAD_VALUE;
	      }
	  }
	else
	  {
	    result = str_to_uint64 (&val, &end_p, value, 10);
	    if (result != 0)
	      {
		return PRM_ERR_BAD_VALUE;
	      }
	  }

	if (prm_check_range (prm, (void *) &val) != NO_ERROR)
	  {
	    return PRM_ERR_BAD_RANGE;
	  }

	if (PRM_DIFFERENT_UNIT (prm))
	  {
	    PRM_ADJUST_FOR_SET_BIGINT_TO_BIGINT (prm, &val, &val, &error);
	    if (error != NO_ERROR)
	      {
		return PRM_ERR_BAD_VALUE;
	      }
	  }

	new_value->bi = val;
	break;
      }

    case PRM_FLOAT:
      {
	/* convert string to float */
	float val = 0.f;

	if (set_default)
	  {
	    new_value->f = PRM_GET_FLOAT (prm->default_value);
	    break;
	  }

	if (PRM_HAS_SIZE_UNIT (prm))
	  {
	    UINT64 dup_val;
	    if (util_size_string_to_byte (&dup_val, value) != NO_ERROR)
	      {
		return PRM_ERR_BAD_VALUE;
	      }

	    if (prm_check_range (prm, (void *) &dup_val) != NO_ERROR)
	      {
		return PRM_ERR_BAD_RANGE;
	      }

	    if (PRM_DIFFERENT_UNIT (prm))
	      {
		PRM_ADJUST_FOR_SET_BIGINT_TO_FLOAT (prm, &val, &dup_val, &error);
		if (error != NO_ERROR)
		  {
		    return PRM_ERR_BAD_VALUE;
		  }
	      }
	    else
	      {
		return PRM_ERR_BAD_VALUE;
	      }
	  }
	else
	  {
	    val = (float) strtod (value, &end);
	    if (end == value || !isfinite (val))
	      {
		/* "nan" or "inf" would pass the limit checks */
		return PRM_ERR_BAD_VALUE;
	      }
	    else if (*end != '\0')
	      {
		return PRM_ERR_BAD_VALUE;
	      }

	    if (prm_check_range (prm, (void *) &val) != NO_ERROR)
	      {
		return PRM_ERR_BAD_RANGE;
	      }

	    if (PRM_DIFFERENT_UNIT (prm))
	      {
		PRM_ADJUST_FOR_SET_FLOAT_TO_FLOAT (prm, &val, &val, &error);
		if (error != NO_ERROR)
		  {
		    return PRM_ERR_BAD_VALUE;
		  }
	      }
	  }

	new_value->f = val;
	break;
      }

    case PRM_BOOLEAN:
      {
	const KEYVAL *keyvalp = NULL;

	if (set_default)
	  {
	    new_value->b = PRM_GET_BOOL (prm->default_value);
	    break;
	  }

	/* convert string to boolean */

	keyvalp = prm_keyword (-1, value, boolean_words, DIM (boolean_words));
	if (keyvalp == NULL)
	  {
	    return PRM_ERR_BAD_VALUE;
	  }

	new_value->b = (bool) keyvalp->val;
	break;
      }

    case PRM_STRING:
      {
	/* duplicate string */
	const char *val = NULL;

	if (set_default)
	  {
	    val = PRM_GET_STRING (prm->default_value);
	    if (val == NULL)
	      {
		switch (prm->id)
		  {
		  case PRM_ID_INTL_COLLATION:
		    val = lang_get_collation_name (LANG_GET_BINARY_COLLATION (LANG_SYS_CODESET));
		    break;
		  case PRM_ID_INTL_DATE_LANG:
		  case PRM_ID_INTL_NUMBER_LANG:
		    val = lang_get_Lang_name ();
		    break;
		  case PRM_ID_TIMEZONE:
		    val = prm_get_string_value (PRM_ID_SERVER_TIMEZONE);
		    break;
		  default:
		    /* do nothing */
		    break;
		  }
	      }

	    if (val == NULL)
	      {
		new_value->str = NULL;
	      }
	    else
	      {
		new_value->str = strdup (val);
		if (new_value->str == NULL)
		  {
		    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) (strlen (val)));
		    return PRM_ERR_NO_MEM_FOR_PRM;
		  }
	      }
	    break;
	  }

	/* check if the value is represented as a null keyword */
	if (prm_keyword (-1, value, null_words, DIM (null_words)) != NULL)
	  {
	    new_value->str = NULL;
	  }
	else
	  {
	    new_value->str = strdup (value);
	    if (new_value->str == NULL)
	      {
		er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) (strlen (value)));
		return PRM_ERR_NO_MEM_FOR_PRM;
	      }
	  }
	break;
      }

    case PRM_INTEGER_LIST:
      {
	/* convert string into an array of integers */
	int *val = NULL;

	if (set_default && prm->id != PRM_ID_CALL_STACK_DUMP_ACTIVATION)
	  {
	    val = PRM_GET_INTEGER_LIST (prm->default_value);
	    if (val == NULL)
	      {
		new_value->integer_list = NULL;
	      }
	    else
	      {
		size_t size = (size_t) ((val[0] + 1) * sizeof (int));
		new_value->integer_list = (int *) malloc (size);

		if (new_value->integer_list == NULL)
		  {
		    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size);
		    return PRM_ERR_NO_MEM_FOR_PRM;
		  }

		memcpy (new_value->integer_list, val, size);
	      }

	    break;
	  }

	/* check if the value is represented as a null keyword */
	if (prm_keyword (-1, value, null_words, DIM (null_words)) != NULL)
	  {
	    val = NULL;
	  }
	else
	  {
	    char *s, *p;
	    char save;
	    int list_size, tmp;

	    val = (int *) calloc (PRM_MAX_INT_LIST_COUNT + 1, sizeof (int));
	    if (val == NULL)
	      {
		size_t size = (PRM_MAX_INT_LIST_COUNT + 1) * sizeof (int);
		er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size);
		return PRM_ERR_NO_MEM_FOR_PRM;
	      }

	    list_size = 0;
	    s = (char *) value;
	    p = s;

	    while (true)
	      {
		if (*s == ',' || *s == '\0')
		  {
		    save = *s;
		    *s = '\0';
		    if (intl_mbs_casecmp ("default", p) == 0)	// TODO: strcasecmp
		      {
			if (prm->id == PRM_ID_CALL_STACK_DUMP_ACTIVATION)
			  {
			    if (list_size + (int) DIM (call_stack_dump_error_codes) > PRM_MAX_INT_LIST_COUNT)
			      {
				/* the list would overflow val */
				*s = save;
				free_and_init (val);
				return PRM_ERR_BAD_VALUE;
			      }
			    memcpy (&val[list_size + 1], call_stack_dump_error_codes,
				    sizeof (call_stack_dump_error_codes));
			    list_size += DIM (call_stack_dump_error_codes);
			  }
			else
			  {
			    *s = save;
			    free_and_init (val);
			    return PRM_ERR_BAD_VALUE;
			  }
		      }
		    else
		      {
			int result;

			result = parse_int (&tmp, p, 10);
			if (result != 0 || list_size >= PRM_MAX_INT_LIST_COUNT)
			  {
			    /* not an integer, or the list would overflow val */
			    *s = save;
			    free_and_init (val);
			    return PRM_ERR_BAD_VALUE;
			  }
			val[++list_size] = tmp;
		      }
		    *s = save;
		    if (*s == '\0')
		      {
			break;
		      }
		    p = s + 1;
		  }
		s++;
	      }
	    /* save size in the first position */
	    val[0] = list_size;
	  }

	new_value->integer_list = val;
	break;
      }

    case PRM_KEYWORD:
      {
	/* check if string can be identified as a keyword */
	int val;
	const KEYVAL *keyvalp = NULL;

	if (set_default)
	  {
	    new_value->i = PRM_GET_INT (prm->default_value);
	    break;
	  }

	keyvalp = prm_get_keyval (prm, -1, value);
	if (keyvalp)
	  {
	    val = (int) keyvalp->val;
	  }
	else
	  {
	    int result;
	    /* check if string can be converted to an integer */
	    result = parse_int (&val, value, 10);
	    if (result != 0)
	      {
		return PRM_ERR_BAD_VALUE;
	      }
	  }

	if ((prm->upper_limit.is_null == false && PRM_GET_INT (prm->upper_limit) < val)
	    || (prm->lower_limit.is_null == false && PRM_GET_INT (prm->lower_limit) > val))
	  {
	    return PRM_ERR_BAD_RANGE;
	  }
	new_value->i = val;
      }
      break;
    case PRM_NO_TYPE:
      break;

    default:
      assert (false);
    }

  return ret;
}

/*
 * prm_set () - Set a new value for parameter.
 *
 * return	 : SYSPRM_ERR code.
 * prm (in)	 : system parameter that will have its value changed.
 * value (in)	 : new value as string.
 * set_flag (in) : updates PRM_SET flag is true.
 */
static int
prm_set (SYSPRM_PARAM * prm, const char *value, bool set_flag)
{
  SYSPRM_ERR error = PRM_ERR_NO_ERROR;
  SYSPRM_VALUE new_value;

  error = sysprm_generate_new_value (prm, value, false, &new_value);
  if (error != PRM_ERR_NO_ERROR)
    {
      return error;
    }

  return sysprm_set_value (prm, new_value, set_flag, false);
}


static int
sysprm_set_value_internal (SYSPRM_PARAM * prm, SYSPRM_VALUE value, bool set_flag, bool duplicate)
{
#if defined (SERVER_MODE)
  THREAD_ENTRY *thread_p;
#endif
  void *tmp_ptr = NULL;

  if (prm == NULL)
    {
      return PRM_ERR_UNKNOWN_PARAM;
    }

  if (duplicate)
    {
      /* duplicate values for data types that need memory allocation */
      switch (prm->datatype)
	{
	case PRM_STRING:
	  if (value.str != NULL)
	    {
	      tmp_ptr = strdup (value.str);
	      if (tmp_ptr == NULL)
		{
		  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
			  (size_t) (strlen (value.str) + 1));
		  return PRM_ERR_NO_MEM_FOR_PRM;
		}

	      value.str = (char *) tmp_ptr;
	    }
	  break;

	case PRM_INTEGER_LIST:
	  if (value.integer_list != NULL)
	    {
	      int *integer_list = value.integer_list;
	      tmp_ptr = (int *) malloc ((integer_list[0] + 1) * sizeof (int));
	      if (tmp_ptr == NULL)
		{
		  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
			  (integer_list[0] + 1) * sizeof (int));
		  return PRM_ERR_NO_MEM_FOR_PRM;
		}

	      value.integer_list = (int *) tmp_ptr;
	      memcpy (value.integer_list, integer_list, (integer_list[0] + 1) * sizeof (int));
	    }

	default:
	  break;
	}
    }

#if defined (SERVER_MODE)
  if (PRM_IS_FOR_SESSION (prm) && BO_IS_SERVER_RESTARTED ())
    {
      SESSION_PARAM *param;
      TZ_REGION *session_tz_region;

      /* update session parameter */
      thread_p = thread_get_thread_entry_info ();

      param = session_get_session_parameter (thread_p, prm->id);
      if (param == NULL)
	{
	  if (tmp_ptr != NULL)
	    {
	      free (tmp_ptr);
	    }

	  return PRM_ERR_UNKNOWN_PARAM;
	}

      if (prm->id == PRM_ID_TIMEZONE)
	{
	  session_tz_region = session_get_session_tz_region (thread_p);
	  if (session_tz_region != NULL)
	    {
	      tz_str_to_region (value.str, strlen (value.str), session_tz_region);
	    }
	}

      SYSPRM_ERR err = sysprm_set_session_parameter_value (param, value);

      // err always returns PRM_ERR_NO_ERROR
      if (PRM_IS_FOR_PL_CONTEXT (prm))
	{
	  (void) session_set_pl_session_parameter (thread_p, prm->id);
	}

      return err;
    }

  /* if prm is not for session or if session_parameters have not been initialized just set the system parameter stored
   * on server */
#endif /* SERVER_MODE */

#if defined (CS_MODE) && defined (MULTI_CONN_TO_A_SERVER)
  if (PRM_SUB_CLIENT_SESSION (prm->id))
    {
      /* update the session parameter of the sub-client of this thread, not prm_Def shared with the other clients */
      (void) sysprm_set_session_parameter_value (PRM_SUB_CLIENT_SESSION_PARAM (prm->id), value);

      /* Set the cached parsed session timezone region of the sub-client of this thread */
      if (prm->id == PRM_ID_TIMEZONE
	  && tz_str_to_region (value.str, strlen (value.str), tz_get_sub_client_tz_region_session ()) != NO_ERROR)
	{
	  return PRM_ERR_BAD_PARAM;
	}

      return PRM_ERR_NO_ERROR;
    }
#endif

  sysprm_set_system_parameter_value (prm, value, set_flag);

  /* Set the cached parsed system timezone region on the server */
  if (prm->id == PRM_ID_SERVER_TIMEZONE)
    {
      TZ_REGION tz_region_system;
      int err_status = 0;

      err_status = tz_str_to_region (value.str, strlen (value.str), &tz_region_system);
      if (err_status != NO_ERROR)
	{
	  return PRM_ERR_BAD_PARAM;
	}
      tz_set_tz_region_system (&tz_region_system);
    }

  /* Set the cached parsed session timezone region on the client */
#if !defined(SERVER_MODE)
  if (prm->id == PRM_ID_TIMEZONE)
    {
      int err_status = 0;
      err_status = tz_str_to_region (value.str, strlen (value.str), tz_get_client_tz_region_session ());
      if (err_status != NO_ERROR)
	{
	  return PRM_ERR_BAD_PARAM;
	}
    }
#endif

  if (PRM_IS_COMPOUND (prm))
    {
      prm_compound_has_changed (prm, set_flag);
    }

  if (set_flag)
    {
      PRM_SET_BIT (PRM_SET, prm->dynamic_flag);
      /* Indicate that the default value was not used */
      PRM_CLEAR_BIT (PRM_DEFAULT_USED, prm->dynamic_flag);
    }

  return PRM_ERR_NO_ERROR;
}

/*
 * sysprm_set_value () - Set a new value for parameter.
 *
 * return	  : SYSPRM_ERR code
 * prm (in)       : system parameter that will have its value changed.
 * value (in)     : new values as sysprm_value
 * set_flag (in)  : updates PRM_SET flag.
 * duplicate (in) : duplicate values for data types that need memory
 *		    allocation.
 */
static int
sysprm_set_value (SYSPRM_PARAM * prm, SYSPRM_VALUE value, bool set_flag, bool duplicate)
{
  int ret = PRM_ERR_NO_ERROR;

  ret = sysprm_set_value_internal (prm, value, set_flag, duplicate);
  if (ret == PRM_ERR_NO_ERROR)
    {
      SYSPRM_PARAM *shared_prm = sysprm_find_same_value_partner (prm);
      if (shared_prm != NULL)
	{
	  ret = sysprm_set_value_internal (shared_prm, value, set_flag, true);
	  if (ret != PRM_ERR_NO_ERROR)
	    {
	      return ret;
	    }
	}
    }

  return PRM_ERR_NO_ERROR;
}


/*
 * sysprm_find_same_value_partner () - the other parameter of the prm_Same_value_pairs entry of prm, or NULL
 */
/* *INDENT-OFF* */
static SYSPRM_PARAM *
sysprm_find_same_value_partner (const SYSPRM_PARAM * prm)
{
  for (const auto &pair : prm_Same_value_pairs)
    {
      if (pair.old_id == prm->id)
	{
	  return GET_PRM (pair.new_id);
	}
      if (pair.new_id == prm->id)
	{
	  return GET_PRM (pair.old_id);
	}
    }

  return NULL;
}
/* *INDENT-ON* */

/*
 * sysprm_set_system_parameter_value () - change a parameter value in prm_Def
 *					  array.
 *
 * return     : void.
 * prm (in)   : parameter that needs changed.
 * value (in) : new value.
 */
static void
sysprm_set_system_parameter_value (SYSPRM_PARAM * prm, SYSPRM_VALUE value, bool set_flag)
{
  switch (prm->datatype)
    {
    case PRM_INTEGER:
    case PRM_KEYWORD:
      prm_set_integer_value (prm->id, value.i);
      break;

    case PRM_FLOAT:
      prm_set_float_value (prm->id, value.f);
      break;

    case PRM_BOOLEAN:
      prm_set_bool_value (prm->id, value.b);
      break;

    case PRM_STRING:
      prm_set_string_value (prm->id, value.str);
      break;

    case PRM_INTEGER_LIST:
      prm_set_integer_list_value (prm->id, value.integer_list);
      break;

    case PRM_BIGINT:
      prm_set_bigint_value (prm->id, value.bi);
      break;

    default:
      assert_release (0);
      break;
    }
}

/*
 * prm_compound_has_changed () - update all affected system parameters if prm
 *				 is a compound.
 *
 * return	 : error code
 * prm (in)	 : system parameter that has changed
 * set_flag (in) : updates PRM_SET flag.
 */
static int
prm_compound_has_changed (SYSPRM_PARAM * prm, bool set_flag)
{
  assert (PRM_IS_COMPOUND (prm));

  if (prm->id == PRM_ID_COMPAT_MODE)
    {
      prm_set_compat_mode_values (prm, set_flag);
    }
  else
    {
      assert (false);
    }
  return NO_ERROR;
}


/*
 * prm_set_force -
 *   return: NO_ERROR or error code defined in enum SYSPRM_ERR
 *   prm(in):
 *   value(in):
 */
static int
prm_set_force (SYSPRM_PARAM * prm, const char *value)
{
  if (prm->force_value)
    {
      free_and_init (prm->force_value);
    }

  prm->force_value = strdup (value);
  if (prm->force_value == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) (strlen (value) + 1));
      return PRM_ERR_NO_MEM_FOR_PRM;
    }

  return NO_ERROR;
}

static bool
prm_set_default_internal (SYSPRM_PARAM * prm)
{
  switch (prm->datatype)
    {
    case PRM_INTEGER:
    case PRM_KEYWORD:
    case PRM_BIGINT:
    case PRM_BOOLEAN:
    case PRM_FLOAT:
      prm->value = prm->default_value;
      break;

    case PRM_STRING:
      if (PRM_IS_ALLOCATED (prm))
	{
	  char *str = PRM_GET_STRING (prm->value);
	  free_and_init (str);
	  PRM_CLEAR_BIT (PRM_ALLOCATED, prm->dynamic_flag);
	}

      prm->value = prm->default_value;
      break;

    case PRM_INTEGER_LIST:
      if (PRM_IS_ALLOCATED (prm))
	{
	  int *int_list = PRM_GET_INTEGER_LIST (prm->value);

	  free_and_init (int_list);
	  PRM_CLEAR_BIT (PRM_ALLOCATED, prm->dynamic_flag);
	}
      prm->value = prm->default_value;
      break;

    default:
      return false;
    }

  /* Indicate that the default value was used */
  PRM_SET_BIT (PRM_DEFAULT_USED, prm->dynamic_flag);

  if (PRM_IS_FOR_QRY_STRING (prm))
    {
      PRM_CLEAR_BIT (PRM_DIFFERENT, prm->dynamic_flag);
    }

  return true;
}

/*
 * prm_set_default -
 *   return: NO_ERROR or error code defined in enum SYSPRM_ERR
 *   prm(in):
 */
static int
prm_set_default (SYSPRM_PARAM * prm)
{
#if defined (SERVER_MODE)
  if (PRM_IS_FOR_SESSION (prm) && BO_IS_SERVER_RESTARTED ())
    {
      SESSION_PARAM *sprm = NULL;
      THREAD_ENTRY *thread_p = thread_get_thread_entry_info ();

      sprm = session_get_session_parameter (thread_p, prm->id);
      if (sprm == NULL)
	{
	  return PRM_ERR_UNKNOWN_PARAM;
	}

      return sysprm_set_session_parameter_default (sprm, prm->id);
    }
#endif /* SERVER_MODE */

  if (prm == NULL)
    {
      return ER_FAILED;
    }

#if defined (CS_MODE) && defined (MULTI_CONN_TO_A_SERVER)
  if (PRM_SUB_CLIENT_SESSION (prm->id))
    {
      /* set a copy of the default value to the session parameter of the sub-client of this thread */
      return sysprm_set_value_internal (prm, prm->default_value.v, false, true);
    }
#endif

  if (!prm_set_default_internal (prm))
    {
      return ER_FAILED;
    }

  SYSPRM_PARAM *shared_prm = sysprm_find_same_value_partner (prm);
  if (shared_prm != NULL && !prm_set_default_internal (shared_prm))
    {
      return ER_FAILED;
    }

  return NO_ERROR;
}

/*
 * prm_find -
 *   return: NULL or found parameter
 *   pname(in): parameter name to find
 */
static SYSPRM_PARAM *
prm_find (const char *pname, const char *section)
{
  const char *key;
  char buf[4096];
  PARAM_ID id;

  if (pname == NULL)
    {
      return NULL;
    }

  if (section != NULL)
    {
      snprintf (buf, sizeof (buf) - 1, "%s::%s", section, pname);
      key = buf;
    }
  else
    {
      key = pname;
    }

  id = sysprm_find_id (key);
  return (id == PRM_ID_COUNT) ? NULL : GET_PRM (id);
}

/*
 * sysprm_set_force -
 *   return: NO_ERROR or error code
 *   param_id(in): parameter id to set
 *   pvalue(in): value to be set to the parameter
 */
int
sysprm_set_force (PARAM_ID param_id, const char *pvalue)
{
  if ((param_id < PRM_FIRST_ID || param_id > PRM_LAST_ID) || pvalue == NULL)
    {
      return ER_PRM_BAD_VALUE;
    }

  if (prm_set_force (GET_PRM (param_id), pvalue) != NO_ERROR)
    {
      return ER_PRM_CANNOT_CHANGE;
    }

  return NO_ERROR;
}

/*
 * sysprm_set_to_default -
 *   return: NO_ERROR or error code
 *   pname(in): parameter name to set to default value
 */
int
sysprm_set_to_default (PARAM_ID param_id, bool set_to_force)
{
  SYSPRM_PARAM *prm;

  if (param_id < PRM_FIRST_ID || param_id > PRM_LAST_ID)
    {
      return ER_PRM_BAD_VALUE;
    }

  prm = GET_PRM (param_id);
  if (prm_set_default (prm) != NO_ERROR)
    {
      return ER_PRM_CANNOT_CHANGE;
    }

  if (set_to_force)
    {
      char val[LINE_MAX];
      prm_print (prm, val, LINE_MAX, PRM_PRINT_NONE, PRM_PRINT_CURR_VAL);
      prm_set_force (prm, val);
    }

  return NO_ERROR;
}

/*
 * prm_keyword - Search a keyword within the keyword table
 *   return: NULL or found keyword
 *   val(in): keyword value
 *   name(in): keyword name
 *   tbl(in): keyword table
 *   dim(in): size of the table
 */
static const KEYVAL *
prm_keyword (int val, const char *name, const KEYVAL * tbl, int dim)
{
  int i;

  if (name != NULL)
    {
      for (i = 0; i < dim; i++)
	{
	  if (intl_mbs_casecmp (name, tbl[i].key) == 0)
	    {
	      return &tbl[i];
	    }
	}
    }
  else
    {
      for (i = 0; i < dim; i++)
	{
	  if (tbl[i].val == val)
	    {
	      return &tbl[i];
	    }
	}
    }

  return NULL;
}

/*
 * prm_report_bad_entry -
 *   return:
 *   line(in):
 *   err(in):
 *   where(in):
 */
static void
prm_report_bad_entry (const char *key, int line, int err, const char *where)
{
  if (line > 0)
    {
      fprintf (stderr, PARAM_MSG_FMT (PRM_ERR_BAD_LINE), key, line, where);
    }
  else if (line == 0)
    {
      fprintf (stderr, PARAM_MSG_FMT (PRM_ERR_BAD_PARAM), key, line, where);
    }
  else
    {
      fprintf (stderr, PARAM_MSG_FMT (PRM_ERR_BAD_ENV_VAR), where);
    }

  if (err > 0)
    {
      switch (err)
	{
	case PRM_ERR_DEPRICATED:
	case PRM_ERR_NO_MEM_FOR_PRM:
	  fprintf (stderr, "%s\n", PARAM_MSG_FMT (err));
	  break;

	case PRM_ERR_UNKNOWN_PARAM:
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_PRM_UNKNOWN_SYSPRM, 3, key, line, where);
	  fprintf (stderr, "%s\n", PARAM_MSG_FMT (err));
	  break;

	case PRM_ERR_BAD_VALUE:
	case PRM_ERR_BAD_STRING:
	case PRM_ERR_BAD_RANGE:
	case PRM_ERR_RESET_BAD_RANGE:
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_PRM_BAD_VALUE, 1, key);
	  fprintf (stderr, "%s\n", PARAM_MSG_FMT (err));
	  break;

	default:
	  break;
	}
    }
  else
    {
      fprintf (stderr, PARAM_MSG_FMT (PRM_ERR_UNIX_ERROR), strerror (err));
    }

  fflush (stderr);
}


/*
 * sysprm_final - Clean up the storage allocated during parameter parsing
 *   return: none
 */
void
sysprm_final (void)
{
  SYSPRM_PARAM *prm;
  int i;

  for (i = 0; i < MAX_SYSTEM_PARAMS; i++)
    {
      prm = GET_PRM (i);
      if (PRM_IS_ALLOCATED (prm))
	{
	  switch (prm->datatype)
	    {
	    case PRM_STRING:
	      free_and_init (PRM_GET_STRING (prm->value));
	      PRM_CLEAR_BIT (PRM_ALLOCATED, prm->dynamic_flag);
	      break;

	    case PRM_INTEGER_LIST:
	      free_and_init (PRM_GET_INTEGER_LIST (prm->value));
	      PRM_CLEAR_BIT (PRM_ALLOCATED, prm->dynamic_flag);
	      break;

	    default:
	      /* do nothing */
	      break;
	    }
	}

      /* reset all dynamic flags */
      prm->dynamic_flag = 0;
    }

  sysprm_free_replaced_values ();

  prm_file_has_been_loaded.clear ();
}

#if defined (SA_MODE) || defined (SERVER_MODE)
static void
init_server_timezone_parameter (void)
{
  SYSPRM_PARAM *prm_server_timezone = GET_PRM (PRM_ID_SERVER_TIMEZONE);

  if (!PRM_IS_SET (prm_server_timezone))
    {
      char timezone_name[TZ_GENERIC_NAME_SIZE + 1];
      int ret;

      if (PRM_GET_STRING (prm_server_timezone->value))
	{
	  free_and_init (PRM_GET_STRING (prm_server_timezone->value));
	}
      PRM_CLEAR_BIT (PRM_ALLOCATED, prm_server_timezone->dynamic_flag);

      ret = tz_resolve_os_timezone (timezone_name, TZ_GENERIC_NAME_SIZE);
      if (ret < 0)
	{
	  if (tz_get_data () != NULL)
	    {
	      strcpy (timezone_name, "Asia/Seoul");
	    }
	  else
	    {
	      /* IANA timezone data not available, just use offset timezone */
	      strcpy (timezone_name, "+09:00");
	    }
	}
      prm_set (prm_server_timezone, timezone_name, true);
    }
}
#endif

/*
 * prm_tune_parameters - Sets the values of various system parameters
 *                       depending on the value of other parameters
 *   return: none
 *
 * Note: Used for providing a mechanism for tuning various system parameters.
 *       The parameters are only tuned if the user has not set them
 *       explictly, this can be ascertained by checking if the default
 *       value has been used.
 */
#if defined (SA_MODE) || defined (SERVER_MODE)
static void
prm_tune_parameters (void)
{
  SYSPRM_PARAM *pb_aout_ratio_prm;
  SYSPRM_PARAM *max_clients_prm;
  SYSPRM_PARAM *max_plan_cache_entries_prm;
  SYSPRM_PARAM *query_cache_mode_prm;
  SYSPRM_PARAM *max_query_cache_entries_prm;
  SYSPRM_PARAM *query_cache_size_in_pages_prm;
  SYSPRM_PARAM *ha_mode_prm;
  SYSPRM_PARAM *ha_server_state_prm;
  SYSPRM_PARAM *auto_restart_server_prm;
  SYSPRM_PARAM *log_background_archiving_prm;
  SYSPRM_PARAM *ha_node_list_prm;
  SYSPRM_PARAM *max_log_archives_prm;
  SYSPRM_PARAM *force_remove_log_archives_prm;
  SYSPRM_PARAM *call_stack_dump_activation_prm;
  SYSPRM_PARAM *test_mode_prm;
  SYSPRM_PARAM *tz_leap_second_support_prm;
#if defined (SERVER_MODE)
  SYSPRM_PARAM *max_request_worker_prm;
  SYSPRM_PARAM *max_request_concurrency_prm;
  SYSPRM_PARAM *max_parallel_workers_prm;
  SYSPRM_PARAM *parallelism_prm;
  SYSPRM_PARAM *max_connection_workers_prm;
  int system_cpu_count;
  int client_limit;
  int max_value;
#endif
  char newval[LINE_MAX];
  char host_name[CUB_MAXHOSTNAMELEN];
  int max_clients;

  /* Find the parameters that require tuning */
  pb_aout_ratio_prm = GET_PRM (PRM_ID_PB_AOUT_RATIO);
  max_clients_prm = GET_PRM (PRM_ID_CSS_MAX_CLIENTS);
  max_plan_cache_entries_prm = GET_PRM (PRM_ID_XASL_CACHE_MAX_ENTRIES);
  query_cache_mode_prm = GET_PRM (PRM_ID_LIST_QUERY_CACHE_MODE);
  max_query_cache_entries_prm = GET_PRM (PRM_ID_LIST_MAX_QUERY_CACHE_ENTRIES);
  query_cache_size_in_pages_prm = GET_PRM (PRM_ID_LIST_MAX_QUERY_CACHE_PAGES);
  test_mode_prm = GET_PRM (PRM_ID_TEST_MODE);
  tz_leap_second_support_prm = GET_PRM (PRM_ID_TZ_LEAP_SECOND_SUPPORT);

  /* disable AOUT list until we fix CBRD-20741 */
  prm_set (pb_aout_ratio_prm, "0", false);

  ha_mode_prm = GET_PRM (PRM_ID_HA_MODE);
  ha_server_state_prm = GET_PRM (PRM_ID_HA_SERVER_STATE);
  auto_restart_server_prm = GET_PRM (PRM_ID_AUTO_RESTART_SERVER);
  log_background_archiving_prm = GET_PRM (PRM_ID_LOG_BACKGROUND_ARCHIVING);
  ha_node_list_prm = GET_PRM (PRM_ID_HA_NODE_LIST);
  max_log_archives_prm = GET_PRM (PRM_ID_LOG_MAX_ARCHIVES);
  force_remove_log_archives_prm = GET_PRM (PRM_ID_FORCE_REMOVE_LOG_ARCHIVES);

  /* Check that max clients has been set */
#if 0
  if (!(PRM_IS_SET (max_clients_prm)))
    {
      if (prm_set_default (max_clients_prm) != PRM_ERR_NO_ERROR)
	{
	  fprintf (stderr, msgcat_message (MSGCAT_CATALOG_CUBRID, MSGCAT_SET_PARAMETERS, PRM_ERR_NO_VALUE),
		   max_clients_prm->name);
	  assert (0);
	  return;
	}
    }
  else
#endif
    {
      max_clients = MIN (CSS_MAX_CLIENT_COUNT, css_get_max_socket_fds ());
      if (PRM_GET_INT (max_clients_prm->value) > max_clients)
	{
	  sprintf (newval, "%d", max_clients);
	  (void) prm_set (max_clients_prm, newval, false);
	}

#if defined (SERVER_MODE)
      system_cpu_count = cubthread::system_core_count ();

      /* request worker, request concurrency */
      max_request_worker_prm = GET_PRM (PRM_ID_MAX_REQUEST_WORKER);
      max_request_concurrency_prm = GET_PRM (PRM_ID_MAX_REQUEST_CONCURRENCY);

      if (!PRM_IS_SET (max_request_concurrency_prm))
	{
	  /* client count describes ingress pressure, not useful execution concurrency. Keep the normal target stable */
	  /* the elastic worker pool adds temporary capacity only when queued work stops making progress. */
	  client_limit = std::min (PRM_GET_INT (max_clients_prm->value), CSS_MAX_CLIENT_COUNT);
	  max_value = std::min (system_cpu_count * PRM_REQUEST_CONCURRENCY_PER_CORE,
				std::min (client_limit, CSS_MAX_CLIENT_COUNT / 2));
	  sprintf (newval, "%d", std::max (system_cpu_count, max_value));
	  (void) prm_set (max_request_concurrency_prm, newval, false);
	}
      /* max_request_worker is an absolute lazy hard cap. keep its default at CSS_MAX_CLIENT_COUNT. the worker pool */
      /* approaches it with bounded pool-wide growth and reserves a small portion for blocking continuations. */
      if (PRM_GET_INT (max_request_worker_prm->value) < PRM_GET_INT (max_request_concurrency_prm->value))
	{
	  sprintf (newval, "%d", PRM_GET_INT (max_request_concurrency_prm->value));
	  if (prm_set (max_request_worker_prm, newval, false) != PRM_ERR_NO_ERROR)
	    {
	      sprintf (newval, "%d", system_cpu_count);
	      (void) prm_set (max_request_worker_prm, newval, false);
	    }
	}

      /* connection worker */
      max_connection_workers_prm = GET_PRM (PRM_ID_CSS_MAX_CONNECTION_WORKER);

      if (PRM_GET_INT (max_connection_workers_prm->value) > system_cpu_count)
	{
	  sprintf (newval, "%d", system_cpu_count);
	  (void) prm_set (max_connection_workers_prm, newval, false);
	}

      /* set parallelism to system_cpu_count if it is greater than cubthread::system_core_count () */
      parallelism_prm = GET_PRM (PRM_ID_PARALLELISM);
      if (PRM_GET_INT (parallelism_prm->value) > system_cpu_count)
	{
	  sprintf (newval, "%d", system_cpu_count);
	  (void) prm_set (parallelism_prm, newval, false);
	}

      /* set parallelism to max_parallel_workers if it is greater than max_parallel_workers */
      max_parallel_workers_prm = GET_PRM (PRM_ID_MAX_PARALLEL_WORKERS);
      if (PRM_GET_INT (parallelism_prm->value) > PRM_GET_INT (max_parallel_workers_prm->value))
	{
	  sprintf (newval, "%d", PRM_GET_INT (max_parallel_workers_prm->value));
	  (void) prm_set (parallelism_prm, newval, false);
	}

      if (PRM_GET_BOOL (test_mode_prm->value) == true)
	{
	  SYSPRM_PARAM *scan_page_threshold_prm = GET_PRM (PRM_ID_PARALLEL_SCAN_PAGE_THRESHOLD);
	  SYSPRM_PARAM *hash_join_page_threshold_prm = GET_PRM (PRM_ID_PARALLEL_HASH_JOIN_PAGE_THRESHOLD);
	  SYSPRM_PARAM *sort_page_threshold_prm = GET_PRM (PRM_ID_PARALLEL_SORT_PAGE_THRESHOLD);

	  if (PRM_GET_INT (scan_page_threshold_prm->value) == PRM_GET_INT (scan_page_threshold_prm->default_value))
	    {
	      sprintf (newval, "%d", 32);	/* TODO: 0 ? */
	      (void) prm_set (scan_page_threshold_prm, newval, false);
	    }

	  if (PRM_GET_INT (hash_join_page_threshold_prm->value) ==
	      PRM_GET_INT (hash_join_page_threshold_prm->default_value))
	    {
	      sprintf (newval, "%d", 0);
	      (void) prm_set (hash_join_page_threshold_prm, newval, false);
	    }

	  if (PRM_GET_INT (sort_page_threshold_prm->value) == PRM_GET_INT (sort_page_threshold_prm->default_value))
	    {
	      sprintf (newval, "%d", 0);
	      (void) prm_set (sort_page_threshold_prm, newval, false);
	    }
	}
#endif
    }

  /* check Plan Cache and Query Cache parameters */
  if (max_plan_cache_entries_prm == NULL || query_cache_mode_prm == NULL || max_query_cache_entries_prm == NULL)
    {
      return;
    }

  if (PRM_GET_INT (max_plan_cache_entries_prm->value) == 0)
    {
      /* 0 means disable plan cache */
      (void) prm_set (max_plan_cache_entries_prm, "-1", false);
    }

  if (PRM_GET_INT (max_plan_cache_entries_prm->value) <= 0)
    {
      /* disable query cache mode by default */
      (void) prm_set (max_query_cache_entries_prm, 0, false);
      (void) prm_set (query_cache_size_in_pages_prm, 0, false);
    }

  /* check HA related parameters */
#if defined (SA_MODE) || defined (WINDOWS)
  /* we should save original PRM_HA_MODE value before tuning */
  prm_set_integer_value (PRM_ID_HA_MODE_FOR_SA_UTILS_ONLY, prm_get_integer_value (PRM_ID_HA_MODE));

  /* reset to default 'active mode' */
  (void) prm_set_default (ha_mode_prm);
  (void) prm_set (ha_server_state_prm, HA_SERVER_STATE_ACTIVE_STR, false);

  if (force_remove_log_archives_prm != NULL && !PRM_GET_BOOL (force_remove_log_archives_prm->value))
    {
      (void) prm_set_default (max_log_archives_prm);
    }
#else /* SA_MODE || WINDOWS */
  if (PRM_GET_INT (ha_mode_prm->value) != HA_MODE_OFF)
    {
      if (PRM_DEFAULT_VAL_USED (ha_server_state_prm))
	{
	  sprintf (newval, "%s", HA_SERVER_STATE_STANDBY_STR);
	  prm_set (ha_server_state_prm, newval, false);
	}
      prm_set (auto_restart_server_prm, "no", false);

      if (PRM_GET_INT (ha_mode_prm->value) == HA_MODE_REPLICA)
	{
	  prm_set (force_remove_log_archives_prm, "yes", false);
	}
    }
  else
    {
      sprintf (newval, "%s", HA_SERVER_STATE_ACTIVE_STR);
      prm_set (ha_server_state_prm, newval, false);

      if (force_remove_log_archives_prm != NULL && !PRM_GET_BOOL (force_remove_log_archives_prm->value))
	{
	  (void) prm_set_default (max_log_archives_prm);
	}
    }
#endif /* !SA_MODE && !WINDOWS */
  /* disable them temporarily */

  if (ha_node_list_prm == NULL || PRM_DEFAULT_VAL_USED (ha_node_list_prm))
    {
      if (GETHOSTNAME (host_name, sizeof (host_name)))
	{
	  strncpy (host_name, "localhost", sizeof (host_name) - 1);
	  er_clear ();
	}

      snprintf (newval, sizeof (newval) - 1, "%s@%s", host_name, host_name);
      prm_set (ha_node_list_prm, newval, false);
    }

  call_stack_dump_activation_prm = GET_PRM (PRM_ID_CALL_STACK_DUMP_ACTIVATION);
  if (!PRM_IS_SET (call_stack_dump_activation_prm))
    {
      int dim;
      int *integer_list = NULL;

      if (PRM_IS_ALLOCATED (call_stack_dump_activation_prm))
	{
	  free_and_init (PRM_GET_INTEGER_LIST (call_stack_dump_activation_prm->value));
	}

      dim = DIM (call_stack_dump_error_codes);
      integer_list = (int *) malloc ((dim + 1) * sizeof (int));
      if (integer_list == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (dim + 1) * sizeof (int));
	  return;
	}

      integer_list[0] = dim;
      memcpy (&integer_list[1], call_stack_dump_error_codes, dim * sizeof (int));
      prm_set_integer_list_value (PRM_ID_CALL_STACK_DUMP_ACTIVATION, integer_list);
      PRM_SET_BIT (PRM_SET, call_stack_dump_activation_prm->dynamic_flag);
      PRM_CLEAR_BIT (PRM_DEFAULT_USED, call_stack_dump_activation_prm->dynamic_flag);
    }

#if !defined(NDEBUG)
  SYSPRM_PARAM *fault_injection_ids_prm = GET_PRM (PRM_ID_FAULT_INJECTION_IDS);
  SYSPRM_PARAM *fault_injection_test_prm = GET_PRM (PRM_ID_FAULT_INJECTION_TEST);
  if (PRM_IS_SET (fault_injection_test_prm))
    {
      int group_code;
      int dim;
      int *integer_list = NULL;

      group_code = PRM_GET_INT (fault_injection_test_prm->value);

      if (PRM_IS_ALLOCATED (fault_injection_ids_prm))
	{
	  free_and_init (PRM_GET_INTEGER_LIST (fault_injection_ids_prm->value));
	}

      for (dim = 0; fi_Groups[group_code][dim] != FI_TEST_NONE; dim++)
	{
	  ;
	}

      integer_list = (int *) malloc ((dim + 1) * sizeof (int));
      if (integer_list == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (dim + 1) * sizeof (int));
	  return;
	}

      integer_list[0] = dim;
      memcpy (&integer_list[1], fi_Groups[group_code], dim * sizeof (int));
      prm_set_integer_list_value (PRM_ID_FAULT_INJECTION_IDS, integer_list);
      PRM_SET_BIT (PRM_SET, fault_injection_ids_prm->dynamic_flag);
      PRM_CLEAR_BIT (PRM_DEFAULT_USED, fault_injection_ids_prm->dynamic_flag);
    }
#endif

  if (PRM_GET_BOOL (test_mode_prm->value) == true)
    {
      tz_leap_second_support_prm->static_flag |= PRM_FOR_QRY_STRING;
    }

  return;
}
#else /* SA_MODE || SERVER_MODE */
static void
prm_tune_parameters (void)
{
  SYSPRM_PARAM *max_plan_cache_entries_prm;
  SYSPRM_PARAM *ha_node_list_prm;
  SYSPRM_PARAM *ha_mode_prm;
  SYSPRM_PARAM *ha_process_dereg_confirm_interval_in_msecs_prm;
  SYSPRM_PARAM *ha_max_process_dereg_confirm_prm;
  SYSPRM_PARAM *shutdown_wait_time_in_secs_prm;
  SYSPRM_PARAM *ha_copy_log_timeout_prm;
  SYSPRM_PARAM *ha_check_disk_failure_interval_prm;
  SYSPRM_PARAM *test_mode_prm;
  SYSPRM_PARAM *tz_leap_second_support_prm;

  char newval[LINE_MAX];
  char host_name[CUB_MAXHOSTNAMELEN];

  /* Find the parameters that require tuning */
  max_plan_cache_entries_prm = GET_PRM (PRM_ID_XASL_CACHE_MAX_ENTRIES);
  ha_node_list_prm = GET_PRM (PRM_ID_HA_NODE_LIST);

  ha_mode_prm = GET_PRM (PRM_ID_HA_MODE);
  ha_process_dereg_confirm_interval_in_msecs_prm = GET_PRM (PRM_ID_HA_PROCESS_DEREG_CONFIRM_INTERVAL_IN_MSECS);
  ha_max_process_dereg_confirm_prm = GET_PRM (PRM_ID_HA_MAX_PROCESS_DEREG_CONFIRM);
  shutdown_wait_time_in_secs_prm = GET_PRM (PRM_ID_SHUTDOWN_WAIT_TIME_IN_SECS);
  ha_copy_log_timeout_prm = GET_PRM (PRM_ID_HA_COPY_LOG_TIMEOUT);
  ha_check_disk_failure_interval_prm = GET_PRM (PRM_ID_HA_CHECK_DISK_FAILURE_INTERVAL_IN_SECS);
  test_mode_prm = GET_PRM (PRM_ID_TEST_MODE);
  tz_leap_second_support_prm = GET_PRM (PRM_ID_TZ_LEAP_SECOND_SUPPORT);

  /* check Plan Cache and Query Cache parameters */
  if (PRM_GET_INT (max_plan_cache_entries_prm->value) == 0)
    {
      /* 0 means disable plan cache */
      (void) prm_set (max_plan_cache_entries_prm, "-1", false);
    }

#if defined (WINDOWS)
  /* reset to default 'active mode' */
  (void) prm_set_default (ha_mode_prm);
#endif

  if (PRM_GET_INT (ha_mode_prm->value) != HA_MODE_OFF)
    {
      int ha_check_disk_failure_interval_value;
      int ha_copy_log_timeout_value;

      ha_check_disk_failure_interval_value = PRM_GET_INT (ha_check_disk_failure_interval_prm->value);
      ha_copy_log_timeout_value = PRM_GET_INT (ha_copy_log_timeout_prm->value);
      if (ha_copy_log_timeout_value == -1)
	{
	  prm_set (ha_check_disk_failure_interval_prm, "0", false);
	}
      else if (ha_check_disk_failure_interval_value - ha_copy_log_timeout_value <
	       HB_MIN_DIFF_CHECK_DISK_FAILURE_INTERVAL_IN_SECS)
	{
	  ha_check_disk_failure_interval_value =
	    ha_copy_log_timeout_value + HB_MIN_DIFF_CHECK_DISK_FAILURE_INTERVAL_IN_SECS;
	  sprintf (newval, "%ds", ha_check_disk_failure_interval_value);
	  prm_set (ha_check_disk_failure_interval_prm, newval, false);
	}
    }

  /* disable them temporarily */

  if (PRM_DEFAULT_VAL_USED (ha_node_list_prm))
    {
      if (GETHOSTNAME (host_name, sizeof (host_name)))
	{
	  strncpy (host_name, "localhost", sizeof (host_name) - 1);
	  er_clear ();
	}

      snprintf (newval, sizeof (newval) - 1, "%s@%s", host_name, host_name);
      prm_set (ha_node_list_prm, newval, false);
    }

  assert (ha_mode_prm != NULL);

  if (PRM_GET_BOOL (test_mode_prm->value) == true)
    {
      tz_leap_second_support_prm->static_flag |= PRM_FOR_QRY_STRING;
    }

  return;
}
#endif /* CS_MODE */

#if defined (CS_MODE)
/*
 * sysprm_tune_client_parameters () - Synchronize system parameters marked
 *				      with PRM_FORCE_SERVER flag with server.
 *
 * return : void.
 */
void
sysprm_tune_client_parameters (void)
{
  SYSPRM_ASSIGN_VALUE *force_server_values = NULL;

  /* get values from server */
  if (sysprm_get_force_server_parameters (&force_server_values) == NO_ERROR && force_server_values != NULL)
    {
      /* update system parameters on client */
      sysprm_change_parameter_values (force_server_values, false, true);
    }

  /* free list of assign_values */
  sysprm_free_assign_values (&force_server_values);
}
#endif /* CS_MODE */

int
prm_get_master_port_id (void)
{
  return prm_get_integer_value (PRM_ID_TCP_PORT_ID);
}

bool
prm_get_commit_on_shutdown (void)
{
  return prm_get_bool_value (PRM_ID_COMMIT_ON_SHUTDOWN);
  //return PRM_COMMIT_ON_SHUTDOWN;
}

/*
 * prm_set_compat_mode_values - set the parameters prm_Compat_mode_values lists to the values of the mode compat_mode
 *				has now
 */
/* *INDENT-OFF* */
static void
prm_set_compat_mode_values (const SYSPRM_PARAM * compat_mode_prm, bool set_flag)
{
  const int mode = PRM_GET_INT (compat_mode_prm->value);

  assert (compat_mode_prm->id == PRM_ID_COMPAT_MODE);
  assert (0 <= mode && mode <= COMPAT_ORACLE);

  for (const auto &compat : prm_Compat_mode_values)
    {
      if (compat.value[mode] == NULL)
	{
	  prm_set_default (GET_PRM (compat.id));
	}
      else
	{
	  prm_set (GET_PRM (compat.id), compat.value[mode], set_flag);
	}
    }
}
/* *INDENT-ON* */

/*
 * prm_get_next_param_value - get next param=value token from a string
 *			      containing a "param1=val1;param2=val2..." list
 *   return: NO_ERROR or error code if data format is incorrect
 *   data (in): the string containing the list
 *   prm (out): parameter name
 *   val (out): parameter value
 */
static int
prm_get_next_param_value (char **data, char **prm, char **val)
{
  char *p = *data;
  char *name = NULL;
  char *value = NULL;
  int err = PRM_ERR_NO_ERROR;

  while (char_isspace (*p))
    {
      p++;
    }

  if (*p == '\0')
    {
      /* reached the end of the list */
      err = PRM_ERR_NO_ERROR;
      goto cleanup;
    }

  name = p;
  while (*p && !char_isspace (*p) && *p != '=')
    {
      p++;
    }

  if (*p == '\0')
    {
      err = PRM_ERR_BAD_VALUE;
      goto cleanup;
    }
  else if (*p == '=')
    {
      *p++ = '\0';
    }
  else
    {
      *p++ = '\0';
      while (char_isspace (*p))
	{
	  p++;
	}
      if (*p == '=')
	{
	  p++;
	}
    }

  while (char_isspace (*p))
    {
      p++;
    }
  if (*p == '\0')
    {
      err = PRM_ERR_BAD_VALUE;
      goto cleanup;
    }

  value = p;

  if (*p == '"' || *p == '\'')
    {
      char *t, delim;

      delim = *p++;
      value = t = p;
      while (*t && *t != delim)
	{
	  if (*t == '\\')
	    {
	      t++;
	    }
	  *p++ = *t++;
	}
      if (*t != delim)
	{
	  err = PRM_ERR_BAD_STRING;
	  goto cleanup;
	}
    }
  else
    {
      while (*p && !char_isspace (*p) && *p != ';')
	{
	  p++;
	}
    }

  if (*p)
    {
      *p++ = '\0';
      while (char_isspace (*p))
	{
	  p++;
	}
      if (*p == ';')
	{
	  p++;
	}
    }

  *data = p;
  *val = value;
  *prm = name;

  return err;

cleanup:
  *prm = NULL;
  *val = NULL;
  *data = NULL;

  return err;
}

/*
 * prm_get_name () - returns the name of a parameter
 *
 * return      : parameter name
 * prm_id (in) : parameter id
 */
const char *
prm_get_name (PARAM_ID prm_id)
{
  assert (prm_id <= PRM_LAST_ID);

  return GET_PRM (prm_id)->name;
}

/*
 * prm_get_value () - returns a pointer to the value of a system parameter
 *
 * return      : pointer to value
 * prm_id (in) : parameter id
 *
 * NOTE: for session parameters, in server mode, the value stored in
 *	 conn_entry->session_parameters is returned instead of the value
 *	 from prm_Def array.
 */
SYSPRM_VALUE *
prm_get_value (PARAM_ID prm_id)
{
  assert (prm_id <= PRM_LAST_ID);
#if defined (SERVER_MODE)
  THREAD_ENTRY *thread_p;

  if (PRM_SERVER_SESSION (prm_id) && BO_IS_SERVER_RESTARTED ())
    {
      SESSION_PARAM *sprm;
      thread_p = thread_get_thread_entry_info ();
      sprm = session_get_session_parameter (thread_p, prm_id);
      if (sprm)
	{
	  return &(sprm->value);
	}
    }
#endif
#if defined (CS_MODE) && defined (MULTI_CONN_TO_A_SERVER)
  if (PRM_SUB_CLIENT_SESSION (prm_id))
    {
      return &(PRM_SUB_CLIENT_SESSION_PARAM (prm_id)->value);
    }
#endif

  switch (GET_PRM (prm_id)->datatype)
    {
    case PRM_INTEGER:
    case PRM_KEYWORD:
    case PRM_FLOAT:
    case PRM_BOOLEAN:
    case PRM_BIGINT:
    case PRM_STRING:
    case PRM_INTEGER_LIST:
      assert (GET_PRM (prm_id)->value.is_null == false);
      return &(GET_PRM (prm_id)->value.v);
    default:
      break;
    }

  assert (false);
  return NULL;
}

#if defined (CS_MODE) && defined (MULTI_CONN_TO_A_SERVER)
/*
 * sysprm_set_sub_client_session_value () - set a session parameter of the sub-client of this thread
 *
 * return      : true if prm_id is a session parameter of the sub-client of this thread and the value is set to it,
 *		 false otherwise (the caller sets prm_Def)
 * prm_id (in) : parameter id
 * value (in)  : new value; a string or an integer list is owned by the parameter, as prm_set_*_value () does
 *
 * Note: prm_get_* () reads the session parameters of a sub-client from sysprm_Sub_client_session_params, so
 *	 prm_set_*_value () must write them there too, not to prm_Def shared with the other connections.
 */
static bool
sysprm_set_sub_client_session_value (PARAM_ID prm_id, SYSPRM_VALUE value)
{
  if (!PRM_SUB_CLIENT_SESSION (prm_id))
    {
      return false;
    }

  (void) sysprm_set_session_parameter_value (PRM_SUB_CLIENT_SESSION_PARAM (prm_id), value);
  return true;
}
#endif

/* *INDENT-OFF* */
/* the member of SYSPRM_VALUE that holds a value of type T */
template <typename T> struct sysprm_member;
template <> struct sysprm_member<int> { static int &of (SYSPRM_VALUE &v) { return v.i; } };
template <> struct sysprm_member<bool> { static bool &of (SYSPRM_VALUE &v) { return v.b; } };
template <> struct sysprm_member<float> { static float &of (SYSPRM_VALUE &v) { return v.f; } };
template <> struct sysprm_member<UINT64> { static UINT64 &of (SYSPRM_VALUE &v) { return v.bi; } };
template <> struct sysprm_member<char *> { static char *&of (SYSPRM_VALUE &v) { return v.str; } };
template <> struct sysprm_member<int *> { static int *&of (SYSPRM_VALUE &v) { return v.integer_list; } };

/*
 * prm_set_typed_value () - set the value of a parameter, of the sub-client session when one is set on this thread
 *
 * NOTE: a value that points to memory (a string, an integer list) becomes owned by the parameter; the value it
 *	 replaces is released by sysprm_release_replaced_value ().
 */
template <typename T>
static void
prm_set_typed_value (PARAM_ID prm_id, T value)
{
  SYSPRM_PARAM *prm = GET_PRM (prm_id);

#if defined (CS_MODE) && defined (MULTI_CONN_TO_A_SERVER)
  SYSPRM_VALUE sub_client_value;
  sysprm_member<T>::of (sub_client_value) = value;
  if (sysprm_set_sub_client_session_value (prm_id, sub_client_value))
    {
      return;
    }
#endif

  if constexpr (std::is_pointer_v<T>)
    {
#if defined (SERVER_MODE)
      /* from reading the old value to keeping it: two changes at the same time must not take the same old value */
      std::lock_guard<std::mutex> lock (sysprm_Replaced_values_mutex);
#endif
      T old_value = NULL;

      if (PRM_IS_ALLOCATED (prm))
	{
	  old_value = sysprm_member<T>::of (prm->value.v);
	  PRM_CLEAR_BIT (PRM_ALLOCATED, prm->dynamic_flag);
	}
      sysprm_member<T>::of (prm->value.v) = value;
      if (value != NULL)
	{
	  PRM_SET_BIT (PRM_ALLOCATED, prm->dynamic_flag);
	}
      sysprm_release_replaced_value (old_value);
      sysprm_update_flag_different (prm);
    }
  else
    {
      sysprm_member<T>::of (prm->value.v) = value;
      sysprm_update_flag_different (prm);
    }
}
/* *INDENT-ON* */

/*
 * prm_set_integer_value () - set a new value to a parameter of type integer
 *
 * return      : void
 * prm_id (in) : parameter id
 * value (in)  : new value
 *
 * NOTE: keywords are stored as integers
 */
void
prm_set_integer_value (PARAM_ID prm_id, int value)
{
  assert (prm_id <= PRM_LAST_ID);
  assert (PRM_IS_INTEGER (GET_PRM (prm_id)) || PRM_IS_KEYWORD (GET_PRM (prm_id)));
  prm_set_typed_value (prm_id, value);
}

/*
 * prm_set_bool_value () - set a new value to a parameter of type bool
 *
 * return      : void
 * prm_id (in) : parameter id
 * value (in)  : new value
 */
void
prm_set_bool_value (PARAM_ID prm_id, bool value)
{
  assert (prm_id <= PRM_LAST_ID);
  assert (PRM_IS_BOOLEAN (GET_PRM (prm_id)));
  prm_set_typed_value (prm_id, value);
}

/*
 * prm_set_float_value () - set a new value to a parameter of type float
 *
 * return      : void
 * prm_id (in) : parameter id
 * value (in)  : new value
 */
void
prm_set_float_value (PARAM_ID prm_id, float value)
{
  assert (prm_id <= PRM_LAST_ID);
  assert (PRM_IS_FLOAT (GET_PRM (prm_id)));
  prm_set_typed_value (prm_id, value);
}

/*
 * prm_set_string_value () - set a new value to a parameter of type string
 *
 * return      : void
 * prm_id (in) : parameter id
 * value (in)  : new value
 */
void
prm_set_string_value (PARAM_ID prm_id, char *value)
{
  assert (prm_id <= PRM_LAST_ID);
  assert (PRM_IS_STRING (GET_PRM (prm_id)));
  prm_set_typed_value (prm_id, value);
}

/*
 * prm_set_integer_list_value () - set a new value to a parameter of type
 *				   integer list
 *
 * return      : void
 * prm_id (in) : parameter id
 * value (in)  : new value
 */
void
prm_set_integer_list_value (PARAM_ID prm_id, int *value)
{
  assert (prm_id <= PRM_LAST_ID);
  assert (PRM_IS_INTEGER_LIST (GET_PRM (prm_id)));
  prm_set_typed_value (prm_id, value);
}

/*
 * sysprm_release_replaced_value () - release the value that a parameter held before it was changed
 *
 * return     : void
 * value (in) : the replaced string or integer list; NULL does nothing
 *
 * NOTE: in the server, another thread may have loaded the pointer just before the change and still read it, so
 *	 the value is kept until sysprm_final (). The caller holds sysprm_Replaced_values_mutex from reading the
 *	 value out of the parameter to this call.
 */
static void
sysprm_release_replaced_value (void *value)
{
  if (value == NULL)
    {
      return;
    }

#if defined (SERVER_MODE)
  SYSPRM_REPLACED_VALUE *node = (SYSPRM_REPLACED_VALUE *) malloc (sizeof (SYSPRM_REPLACED_VALUE));
  if (node == NULL)
    {
      /* do not free it: a reader may still use it */
      return;
    }

  node->value = value;
  node->next = sysprm_Replaced_values;
  sysprm_Replaced_values = node;
#else /* SERVER_MODE */
  free_and_init (value);
#endif /* !SERVER_MODE */
}

/*
 * sysprm_free_replaced_values () - free the values kept by sysprm_release_replaced_value ()
 *
 * return : void
 */
static void
sysprm_free_replaced_values (void)
{
#if defined (SERVER_MODE)
  SYSPRM_REPLACED_VALUE *node;
  std::lock_guard < std::mutex > lock (sysprm_Replaced_values_mutex);

  while (sysprm_Replaced_values != NULL)
    {
      node = sysprm_Replaced_values;
      sysprm_Replaced_values = node->next;
      free_and_init (node->value);
      free_and_init (node);
    }
#endif /* SERVER_MODE */
}

/*
 * prm_set_bigint_value () - set a new value to a parameter of type size
 *
 * return      : void
 * prm_id (in) : parameter id
 * value (in)  : new value
 */
void
prm_set_bigint_value (PARAM_ID prm_id, UINT64 value)
{
  assert (prm_id <= PRM_LAST_ID);
  assert (PRM_IS_BIGINT (GET_PRM (prm_id)));
  prm_set_typed_value (prm_id, value);
}

/*
 * sysprm_find_err_in_integer_list () - function that searches a error_code in an
 *				     integer list
 *
 * return      : true if error_code is found, false otherwise
 * prm_id (in) : id of the system parameter that contains an integer list
 * error_code (in)  : error_code to look for
 */
bool
sysprm_find_err_in_integer_list (PARAM_ID prm_id, int error_code)
{
  int i;
  int *integer_list = prm_get_integer_list_value (prm_id);

  if (integer_list == NULL)
    {
      return false;
    }

  for (i = 1; i <= integer_list[0]; i++)
    {
      // TODO: Is "integer_list[i] == -error_code" necessary? Why is it necessary?
      if (integer_list[i] == error_code || integer_list[i] == -error_code)
	{
	  return true;
	}
    }
  return false;
}

/*
 * sysprm_find_fi_code_in_integer_list () - function that searches a FI_TEST_CODE in an
 *                                   integer list
 *
 * return      : true if FI_TEST_CODE is found, false otherwise
 * prm_id (in) : id of the system parameter that contains an integer list
 * fi_code (in)  : FI_TEST_CODE to look for
 */
bool
sysprm_find_fi_code_in_integer_list (PARAM_ID prm_id, int fi_code)
{
  int i;
  int *integer_list = prm_get_integer_list_value (prm_id);

  if (integer_list == NULL)
    {
      return false;
    }

  for (i = 1; i <= integer_list[0]; i++)
    {
      if (integer_list[i] == fi_code)
	{
	  return true;
	}
    }
  return false;
}

/*
 * sysprm_update_flag_different () - updates the PRM_DIFFERENT bit in flag.
 *
 * return   : void
 * prm (in) : system parameter to update
 *
 * NOTE: Should be called whenever a system parameter changes value.
 *	 This only affects parameters on client (there is no use for this flag
 *	 on server side) that are also flagged with PRM_FOR_QRY_STRING.
 */
static void
sysprm_update_flag_different (SYSPRM_PARAM * prm)
{
#if defined (CS_MODE)
  if (!PRM_IS_FOR_QRY_STRING (prm) && !PRM_IS_FOR_HA_CONTEXT (prm))
    {
      /* nothing to do */
      return;
    }

  /* compare current value with default value and update PRM_DIFFERENT bit */
  if (sysprm_compare_values (prm) != 0)
    {
      PRM_SET_BIT (PRM_DIFFERENT, prm->dynamic_flag);
    }
  else
    {
      PRM_CLEAR_BIT (PRM_DIFFERENT, prm->dynamic_flag);
    }
#endif /* CS_MODE */
}

#if defined(UNUSED_FUNCTIONS)
/*
 * sysprm_update_flag_allocated () - update PRM_ALLOCATED flag. If value is
 *				     NULL, the bit is cleared, if not, the bit
 *				     is set.
 *
 * return   : void.
 * prm (in) : system parameter.
 */
static void
sysprm_update_flag_allocated (SYSPRM_PARAM * prm)
{
  bool allocated;
  switch (prm->datatype)
    {
    case PRM_STRING:
      allocated = PRM_GET_STRING (prm->value) != NULL;
      break;

    case PRM_INTEGER_LIST:
      allocated = PRM_GET_INTEGER_LIST (prm->value) != NULL;
      break;

    default:
      allocated = false;
      break;
    }

  if (allocated)
    {
      PRM_SET_BIT (PRM_ALLOCATED, prm->dynamic_flag);
    }
  else
    {
      PRM_CLEAR_BIT (PRM_ALLOCATED, prm->dynamic_flag);
    }
}
#endif
/*
 * sysprm_update_session_prm_flag_allocated () - update PRM_ALLOCATED flag for
 *						 session parameters. If the
 *						 value is null, the bit is
 *						 cleared, if not, the bit is
 *						 set.
 *
 * return   : void
 * prm (in) : session parameter
 */
static void
sysprm_update_session_prm_flag_allocated (SESSION_PARAM * prm)
{
  bool allocated;
  switch (prm->datatype)
    {
    case PRM_STRING:
      allocated = prm->value.str != NULL;
      break;

    case PRM_INTEGER_LIST:
      allocated = prm->value.integer_list != NULL;
      break;

    default:
      allocated = false;
      break;
    }

  if (allocated)
    {
      PRM_SET_BIT (PRM_ALLOCATED, prm->flag);
    }
  else
    {
      PRM_CLEAR_BIT (PRM_ALLOCATED, prm->flag);
    }
}

/*
 * sysprm_clear_sysprm_value () - Clears a SYSPRM_VALUE.
 *
 * return	 : void.
 * value (in)	 : value that needs cleared.
 * datatype (in) : data type for value.
 */
static void
sysprm_clear_sysprm_value (SYSPRM_VALUE * value, SYSPRM_DATATYPE datatype)
{
  switch (datatype)
    {
    case PRM_STRING:
      free_and_init (value->str);
      break;

    case PRM_INTEGER_LIST:
      free_and_init (value->integer_list);
      break;

    default:
      /* do nothing */
      break;
    }
}

/*
 * sysprm_alloc_session_parameters () - allocates memory for session
 *					parameters array
 *
 * return : NULL or pointer to array of session parameters
 */
static SESSION_PARAM *
sysprm_alloc_session_parameters (void)
{
  SESSION_PARAM *result = NULL;
  size_t size;

  assert (NUM_SESSION_PRM > 0);

  size = NUM_SESSION_PRM * sizeof (SESSION_PARAM);
  result = (SESSION_PARAM *) malloc (size);
  if (result == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size);
      return NULL;
    }
  memset (result, 0, size);
  return result;
}

/*
 * sysprm_copy_session_param () - copy a session parameter, with its own copy of a string or an integer list
 *
 * return    : NO_ERROR, or ER_OUT_OF_VIRTUAL_MEMORY with dst holding no memory
 * dst (out) : session parameter that holds no memory
 * src (in)  : session parameter to copy
 */
static int
sysprm_copy_session_param (SESSION_PARAM * dst, const SESSION_PARAM * src)
{
  dst->prm_id = src->prm_id;
  dst->flag = src->flag;
  dst->datatype = src->datatype;
  dst->value = src->value;
  PRM_CLEAR_BIT (PRM_ALLOCATED, dst->flag);

  if (dst->datatype == PRM_STRING && src->value.str != NULL)
    {
      dst->value.str = strdup (src->value.str);
      if (dst->value.str == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, strlen (src->value.str) + 1);
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
    }
  else if (dst->datatype == PRM_INTEGER_LIST && src->value.integer_list != NULL)
    {
      size_t size = (src->value.integer_list[0] + 1) * sizeof (int);

      dst->value.integer_list = (int *) malloc (size);
      if (dst->value.integer_list == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size);
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
      memcpy (dst->value.integer_list, src->value.integer_list, size);
    }
  sysprm_update_session_prm_flag_allocated (dst);

  return NO_ERROR;
}

/*
 * sysprm_fill_session_parameters () - set each session parameter of the array to its value in fill_from, or in prm_Def
 *				       when fill_from is NULL
 *
 * return : NO_ERROR or ER_OUT_OF_VIRTUAL_MEMORY
 * session_params (in/out) : array of NUM_SESSION_PRM session parameters; the ones it sets hold no memory
 * fill_from (in)	   : array of NUM_SESSION_PRM session parameters, or NULL
 * filled (in)		   : by session index, the parameters already set and left alone; NULL sets them all
 */
static int
sysprm_fill_session_parameters (SESSION_PARAM * session_params, const SESSION_PARAM * fill_from, const bool * filled)
{
  if (fill_from != NULL)
    {
      for (int i = 0; i < NUM_SESSION_PRM; i++)
	{
	  if ((filled == NULL || !filled[i])
	      && sysprm_copy_session_param (&session_params[i], &fill_from[i]) != NO_ERROR)
	    {
	      return ER_OUT_OF_VIRTUAL_MEMORY;
	    }
	}
      return NO_ERROR;
    }

  for (int i = 0; i < MAX_SYSTEM_PARAMS; i++)
    {
      if (prm_Def_session_idx[i] < 0 || (filled != NULL && filled[prm_Def_session_idx[i]]))
	{
	  continue;
	}

      SESSION_PARAM *sprm = &session_params[prm_Def_session_idx[i]];

      sprm->prm_id = (PARAM_ID) i;
      sprm->flag = GET_PRM (i)->dynamic_flag;
      sprm->datatype = GET_PRM (i)->datatype;
      sysprm_set_sysprm_value_from_parameter (&sprm->value, GET_PRM (i));
      sysprm_update_session_prm_flag_allocated (sprm);
    }
  return NO_ERROR;
}

/*
 * sysprm_free_session_parameters () - free session parameter array
 *
 * return		       : void
 * session_parameters_ptr (in) : pointer to session parameter array
 */
void
sysprm_free_session_parameters (SESSION_PARAM ** session_parameters_ptr)
{
  int i = 0;
  SESSION_PARAM *sprm = NULL;

  assert (session_parameters_ptr != NULL);

  if (*session_parameters_ptr == NULL)
    {
      return;
    }

  for (i = 0; i < NUM_SESSION_PRM; i++)
    {
      sprm = &((*session_parameters_ptr)[i]);
      sysprm_clear_sysprm_value (&sprm->value, (SYSPRM_DATATYPE) sprm->datatype);
    }

  free_and_init (*session_parameters_ptr);
}

#if defined (CS_MODE) && defined (MULTI_CONN_TO_A_SERVER)
/*
 * sysprm_set_sub_client_session_parameters () - set the session parameter values of the sub-client of this thread
 *
 * return : NO_ERROR or ER_OUT_OF_VIRTUAL_MEMORY
 * session_params (in) : session parameter values (an array of NUM_SESSION_PRM entries)
 *
 * Note: The values are copied into the thread-local sysprm_Sub_client_session_params, which is used instead of
 *	 prm_Def for the session parameters on this thread, like the session parameters of a connection on server.
 *	 prm_Def is shared with the main client and the other sub-clients, so it must not be changed by a sub-client.
 */
int
sysprm_set_sub_client_session_parameters (const SESSION_PARAM * session_params)
{
  SESSION_PARAM *params;
  int i;
  char *timezone;

  assert (session_params != NULL);

  params = sysprm_alloc_session_parameters ();
  if (params == NULL)
    {
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  for (i = 0; i < NUM_SESSION_PRM; i++)
    {
      if (sysprm_copy_session_param (&params[i], &session_params[i]) != NO_ERROR)
	{
	  sysprm_free_session_parameters (&params);
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
    }

  sysprm_free_sub_client_session_parameters ();
  sysprm_Sub_client_session_params = params;

  /* Set the cached parsed session timezone region of the sub-client of this thread */
  timezone = prm_get_string_value (PRM_ID_TIMEZONE);
  if (timezone != NULL)
    {
      (void) tz_str_to_region (timezone, strlen (timezone), tz_get_sub_client_tz_region_session ());
    }

  return NO_ERROR;
}

/*
 * sysprm_free_sub_client_session_parameters () - free the session parameter values of the sub-client of this thread
 *
 * return : void
 */
void
sysprm_free_sub_client_session_parameters (void)
{
  sysprm_free_session_parameters (&sysprm_Sub_client_session_params);
  tz_reset_sub_client_tz_region_session ();
}
#endif /* CS_MODE && MULTI_CONN_TO_A_SERVER */

/*
 * sysprm_pack_sysprm_value () - Packs a sysprm_value.
 *
 * return	 : pointer after the packed value.
 * ptr (in)	 : pointer to position where the value should be packed.
 * value (in)	 : sysprm_value to be packed.
 * datatype (in) : value data type.
 */
static char *
sysprm_pack_sysprm_value (char *ptr, SYSPRM_VALUE value, SYSPRM_DATATYPE datatype)
{
  if (ptr == NULL)
    {
      return NULL;
    }

  ASSERT_ALIGN (ptr, INT_ALIGNMENT);

  switch (datatype)
    {
    case PRM_INTEGER:
    case PRM_KEYWORD:
      ptr = or_pack_int (ptr, value.i);
      break;

    case PRM_BOOLEAN:
      ptr = or_pack_int (ptr, value.b);
      break;

    case PRM_FLOAT:
      ptr = or_pack_float (ptr, value.f);
      break;

    case PRM_STRING:
      ptr = or_pack_string (ptr, value.str);
      break;

    case PRM_INTEGER_LIST:
      if (value.integer_list != NULL)
	{
	  int i;
	  ptr = or_pack_int (ptr, value.integer_list[0]);
	  for (i = 1; i <= value.integer_list[0]; i++)
	    {
	      ptr = or_pack_int (ptr, value.integer_list[i]);
	    }
	}
      else
	{
	  ptr = or_pack_int (ptr, -1);
	}
      break;

    case PRM_BIGINT:
      ptr = or_pack_int64 (ptr, value.bi);
      break;
    default:
      assert_release (0);
      break;
    }

  return ptr;
}

/*
 * sysprm_packed_sysprm_value_length () - size of packed sysprm_value.
 *
 * return	 : size of packed sysprm_value.
 * value (in)	 : sysprm_value.
 * datatype (in) : value data type.
 * offset (in)	 : offset to pointer where sysprm_value will be packed
 *		   (required for PRM_BIGINT data type)
 */
static int
sysprm_packed_sysprm_value_length (SYSPRM_VALUE value, SYSPRM_DATATYPE datatype, int offset)
{
  switch (datatype)
    {
    case PRM_INTEGER:
    case PRM_KEYWORD:
    case PRM_BOOLEAN:
      return OR_INT_SIZE;

    case PRM_FLOAT:
      return OR_FLOAT_SIZE;

    case PRM_STRING:
      return or_packed_string_length (value.str, NULL);

    case PRM_INTEGER_LIST:
      if (value.integer_list != NULL)
	{
	  return OR_INT_SIZE * (value.integer_list[0] + 1);
	}
      else
	{
	  return OR_INT_SIZE;
	}

    case PRM_BIGINT:
      /* pointer will be aligned to MAX_ALIGNMENT */
      return DB_ALIGN (offset, MAX_ALIGNMENT) - offset + OR_INT64_SIZE;

    default:
      return 0;
    }
}

/*
 * sysprm_unpack_sysprm_value () - unpacks a sysprm_value.
 *
 * return        : pointer after the unpacked sysprm_value.
 * ptr (in)      : pointer to the position where sysprm_value is packed.
 * value (out)   : pointer to unpacked sysprm_value.
 * datatype (in) : value data type.
 */
static char *
sysprm_unpack_sysprm_value (char *ptr, SYSPRM_VALUE * value, SYSPRM_DATATYPE datatype)
{
  assert (value != NULL);

  if (ptr == NULL)
    {
      return NULL;
    }

  ASSERT_ALIGN (ptr, INT_ALIGNMENT);

  switch (datatype)
    {
    case PRM_INTEGER:
    case PRM_KEYWORD:
      ptr = or_unpack_int (ptr, &value->i);
      break;

    case PRM_BOOLEAN:
      {
	int temp;
	ptr = or_unpack_int (ptr, &temp);
	value->b = temp;
      }
      break;

    case PRM_FLOAT:
      ptr = or_unpack_float (ptr, &value->f);
      break;

    case PRM_STRING:
      {
	char *str = NULL;
	ptr = or_unpack_string_nocopy (ptr, &str);
	if (str != NULL)
	  {
	    value->str = strdup (str);
	    if (value->str == NULL)
	      {
		er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) (strlen (str) + 1));
		return NULL;
	      }
	  }
	else
	  {
	    value->str = NULL;
	  }
      }
      break;

    case PRM_INTEGER_LIST:
      {
	int temp, i;
	ptr = or_unpack_int (ptr, &temp);
	if (temp == -1)
	  {
	    value->integer_list = NULL;
	  }
	else if (temp < 0 || temp > PRM_MAX_INT_LIST_COUNT)
	  {
	    /* the count comes from the peer; the parser of a client refuses a longer list */
	    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NET_DATASIZE_MISMATCH, 2, PRM_MAX_INT_LIST_COUNT, temp);
	    return NULL;
	  }
	else
	  {
	    value->integer_list = (int *) malloc ((temp + 1) * OR_INT_SIZE);
	    if (value->integer_list == NULL)
	      {
		er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
			(size_t) ((temp + 1) * OR_INT_SIZE));
		return NULL;
	      }
	    else
	      {
		value->integer_list[0] = temp;
		for (i = 1; i <= temp; i++)
		  {
		    ptr = or_unpack_int (ptr, &value->integer_list[i]);
		  }
	      }
	  }
      }
      break;

    case PRM_BIGINT:
      {
	INT64 size;
	ptr = or_unpack_int64 (ptr, &size);
	value->bi = (UINT64) size;
      }
      break;

    default:
      /* a value of a type this side does not know cannot be skipped */
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_NET_DATASIZE_MISMATCH, 2, (int) PRM_NO_TYPE - 1, (int) datatype);
      return NULL;
    }

  return ptr;
}

/*
 * sysprm_pack_named_value () - packs a value with the name and the datatype of its parameter, as both the session
 *				parameters and the assignments carry it
 *
 * return      : pointer after the packed value.
 * ptr (in)    : pointer to position where the value should be packed.
 * prm_id (in) : parameter of the value.
 * value (in)  : value.
 */
static char *
sysprm_pack_named_value (char *ptr, PARAM_ID prm_id, SYSPRM_VALUE value)
{
  ptr = or_pack_string (ptr, prm_get_name (prm_id));
  ptr = or_pack_int (ptr, GET_PRM (prm_id)->datatype);
  return sysprm_pack_sysprm_value (ptr, value, GET_PRM (prm_id)->datatype);
}

/*
 * sysprm_packed_named_value_length () - size of a value packed by sysprm_pack_named_value ().
 *
 * return      : size of the packed value.
 * prm_id (in) : parameter of the value.
 * value (in)  : value.
 * offset (in) : offset to pointer where the value will be packed (required for PRM_BIGINT data type)
 */
static int
sysprm_packed_named_value_length (PARAM_ID prm_id, SYSPRM_VALUE value, int offset)
{
  int size = 0;

  size += or_packed_string_length (prm_get_name (prm_id), NULL);	/* name */
  size += OR_INT_SIZE;		/* datatype */
  size += sysprm_packed_sysprm_value_length (value, GET_PRM (prm_id)->datatype, offset + size);

  return size;
}

/*
 * sysprm_next_session_param () - the first session parameter after prm_id, or PRM_ID_COUNT
 */
static PARAM_ID
sysprm_next_session_param (int prm_id)
{
  for (int i = prm_id + 1; i < MAX_SYSTEM_PARAMS; i++)
    {
      if (prm_Def_session_idx[i] >= 0)
	{
	  return (PARAM_ID) i;
	}
    }
  return PRM_ID_COUNT;
}

/*
 * sysprm_unpack_named_value () - unpacks a value packed by sysprm_pack_named_value ().
 *
 * return	: parameter of the value, or PRM_ID_COUNT when the value is skipped or cannot be unpacked.
 * ptr (in/out) : position of the packed value; the position after it, or NULL when it cannot be unpacked.
 * value (out)	: value, which holds no memory when PRM_ID_COUNT is returned.
 * expected (in): the parameter the value most likely belongs to, tried before the search; PRM_ID_COUNT for none
 */
static PARAM_ID
sysprm_unpack_named_value (char **ptr, SYSPRM_VALUE * value, PARAM_ID expected)
{
  char *name = NULL;
  int datatype;
  PARAM_ID prm_id;

  *ptr = or_unpack_string_nocopy (*ptr, &name);
  *ptr = or_unpack_int (*ptr, &datatype);
  *ptr = sysprm_unpack_sysprm_value (*ptr, value, (SYSPRM_DATATYPE) datatype);
  if (*ptr == NULL)
    {
      return PRM_ID_COUNT;
    }

  if (expected != PRM_ID_COUNT && name != NULL && sysprm_compare_names (prm_get_name (expected), name) == 0)
    {
      prm_id = expected;
    }
  else
    {
      prm_id = sysprm_find_id (name);
    }
  if (prm_id == PRM_ID_COUNT || GET_PRM (prm_id)->datatype != datatype)
    {
      /* a name or datatype this side does not have */
      sysprm_clear_sysprm_value (value, (SYSPRM_DATATYPE) datatype);
      return PRM_ID_COUNT;
    }

  return prm_id;
}

/*
 * sysprm_pack_session_parameters () - packs the array of session parameters
 *
 * return		   : new position pointer after packing
 * ptr (in)		   : pointer to the position where the packing starts
 * session_parameters (in) : array of session parameters
 */
char *
sysprm_pack_session_parameters (char *ptr, SESSION_PARAM * session_parameters)
{
  SESSION_PARAM *prm = NULL;
  int i = 0;

  if (ptr == NULL)
    {
      return NULL;
    }

  ASSERT_ALIGN (ptr, INT_ALIGNMENT);

  ptr = or_pack_int (ptr, NUM_SESSION_PRM);
  for (i = 0; i < NUM_SESSION_PRM; i++)
    {
      prm = &session_parameters[i];

      ptr = or_pack_int (ptr, prm->flag);
      ptr = sysprm_pack_named_value (ptr, prm->prm_id, prm->value);
    }

  return ptr;
}

/*
 * sysprm_packed_session_parameters_length () - returns the length needed to
 *						pack an array of session
 *						parameters
 *
 * return		   : size of packed data
 * session_parameters (in) : array of session parameters
 * offset (in)		   : the offset to packed session parameters
 */
int
sysprm_packed_session_parameters_length (SESSION_PARAM * session_parameters, int offset)
{
  SESSION_PARAM *prm = NULL;
  int size = 0, i = 0;

  size += OR_INT_SIZE;		/* count */
  for (i = 0; i < NUM_SESSION_PRM; i++)
    {
      prm = &session_parameters[i];
      size += OR_INT_SIZE;	/* flag */
      size += sysprm_packed_named_value_length (prm->prm_id, prm->value, size + offset);
    }

  return size;
}

/*
 * sysprm_unpack_session_parameters () - unpacks an array of session parameters
 *					 from buffer
 *
 * return			: new pointer position after unpacking
 * ptr (in)			: pointer to position where unpacking starts
 * fill_from (in)		: the values of the session parameters the peer does not send, or NULL to take them
 *				  from prm_Def
 * session_parameters_ptr (out) : pointer to the unpacked list of session
 *				  parameters
 */
char *
sysprm_unpack_session_parameters (char *ptr, const SESSION_PARAM * fill_from, SESSION_PARAM ** session_parameters_ptr)
{
  SESSION_PARAM *prm, *session_params = NULL;
  int prm_index, count;
  /* the peer sends its session parameters in id order, which is name order: each one is most likely the next of
   * this side's after the last one found, which spares the search */
  PARAM_ID expected = sysprm_next_session_param (-1);
  bool received[DIM (prm_Def)] = { false };

  assert (session_parameters_ptr != NULL);
  *session_parameters_ptr = NULL;

  if (ptr == NULL)
    {
      return NULL;
    }

  ASSERT_ALIGN (ptr, INT_ALIGNMENT);

  session_params = sysprm_alloc_session_parameters ();
  if (session_params == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (SESSION_PARAM));
      goto error;
    }

  ptr = or_unpack_int (ptr, &count);
  for (prm_index = 0; prm_index < count; prm_index++)
    {
      int flag;
      SYSPRM_VALUE value;
      PARAM_ID prm_id;

      ptr = or_unpack_int (ptr, &flag);
      prm_id = sysprm_unpack_named_value (&ptr, &value, expected);
      if (ptr == NULL)
	{
	  goto error;
	}
      if (prm_id == PRM_ID_COUNT)
	{
	  continue;
	}
      if (prm_Def_session_idx[prm_id] < 0)
	{
	  /* not a session parameter here */
	  sysprm_clear_sysprm_value (&value, GET_PRM (prm_id)->datatype);
	  continue;
	}

      prm = &session_params[prm_Def_session_idx[prm_id]];
      if (received[prm_Def_session_idx[prm_id]])
	{
	  sysprm_clear_sysprm_value (&prm->value, (SYSPRM_DATATYPE) prm->datatype);
	}
      received[prm_Def_session_idx[prm_id]] = true;
      prm->prm_id = prm_id;
      prm->datatype = GET_PRM (prm_id)->datatype;
      prm->flag = (unsigned int) flag;
      prm->value = value;
      sysprm_update_session_prm_flag_allocated (prm);
      expected = sysprm_next_session_param (prm_id);
    }

  /* a session parameter the peer does not send takes the value of fill_from, or of prm_Def */
  if (sysprm_fill_session_parameters (session_params, fill_from, received) != NO_ERROR)
    {
      goto error;
    }

  *session_parameters_ptr = session_params;
  return ptr;

error:
  /* clean up */
  sysprm_free_session_parameters (&session_params);
  return NULL;
}

/*
 * sysprm_pack_assign_values () - packs a list of SYSPRM_ASSIGN_VALUEs.
 *
 * return	      : pointer after the packed list.
 * ptr (in)	      : pointer to position where the list should be packed.
 * assign_values (in) : list of sysprm_assign_values.
 */
char *
sysprm_pack_assign_values (char *ptr, const SYSPRM_ASSIGN_VALUE * assign_values)
{
  char *old_ptr = ptr;
  int count;

  ASSERT_ALIGN (ptr, INT_ALIGNMENT);

  /* skip one int -> size of assign_values */
  ptr += OR_INT_SIZE;

  for (count = 0; assign_values != NULL; assign_values = assign_values->next, count++)
    {
      ptr = sysprm_pack_named_value (ptr, assign_values->prm_id, assign_values->value);
    }

  OR_PUT_INT (old_ptr, count);
  return ptr;
}

/*
 * sysprm_packed_assign_values_length () - size of packed list of
 *					   sysprm_assing_values.
 *
 * return	      : size of packed list of sysprm_assing_values.
 * assign_values (in) : list of sysprm_assing_values.
 * offset (in)	      : offset to pointer where assign values will be packed.
 */
int
sysprm_packed_assign_values_length (const SYSPRM_ASSIGN_VALUE * assign_values, int offset)
{
  int size = 0;

  size += OR_INT_SIZE;		/* size of assign_values list */

  for (; assign_values != NULL; assign_values = assign_values->next)
    {
      size += sysprm_packed_named_value_length (assign_values->prm_id, assign_values->value, size + offset);
    }

  return size;
}

/*
 * sysprm_unpack_assign_values () - Unpacks a list of sysprm_assign_values.
 *
 * return		   : pointer after unpacking sysprm_assing_values.
 * ptr (in)		   : pointer to the position where
 *			     sysprm_assing_values are packed.
 * assign_values_ptr (out) : pointer to the unpacked list of
 *			     sysprm_assing_values.
 * skipped_count (out)	   : number of values skipped for a name or datatype this side does not have; may be NULL
 */
char *
sysprm_unpack_assign_values (char *ptr, SYSPRM_ASSIGN_VALUE ** assign_values_ptr, int *skipped_count)
{
  SYSPRM_ASSIGN_VALUE *assign_values = NULL, *last_assign_val = NULL;
  SYSPRM_ASSIGN_VALUE *assign_val = NULL;
  int i = 0, count = 0, skipped = 0;

  assert (assign_values_ptr != NULL);
  *assign_values_ptr = NULL;
  if (skipped_count != NULL)
    {
      *skipped_count = 0;
    }

  if (ptr == NULL)
    {
      return NULL;
    }

  ASSERT_ALIGN (ptr, INT_ALIGNMENT);

  ptr = or_unpack_int (ptr, &count);
  if (count <= 0)
    {
      return ptr;
    }

  for (i = 0; i < count; i++)
    {
      assign_val = (SYSPRM_ASSIGN_VALUE *) malloc (sizeof (SYSPRM_ASSIGN_VALUE));
      if (assign_val == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (SYSPRM_ASSIGN_VALUE));
	  goto error;
	}

      assign_val->prm_id = sysprm_unpack_named_value (&ptr, &assign_val->value, PRM_ID_COUNT);
      if (ptr == NULL)
	{
	  free_and_init (assign_val);
	  goto error;
	}
      if (assign_val->prm_id == PRM_ID_COUNT)
	{
	  free_and_init (assign_val);
	  skipped++;
	  continue;
	}

      assign_val->next = NULL;
      if (assign_values != NULL)
	{
	  last_assign_val->next = assign_val;
	  last_assign_val = assign_val;
	}
      else
	{
	  assign_values = last_assign_val = assign_val;
	}
    }

  *assign_values_ptr = assign_values;
  if (skipped_count != NULL)
    {
      *skipped_count = skipped;
    }
  return ptr;

error:
  sysprm_free_assign_values (&assign_values);
  return NULL;
}

/*
 * sysprm_free_assign_values () - free a list of sysprm_assign_values.
 *
 * return		      : void
 * assign_values_ptr (in/out) : pointer to list to free.
 */
void
sysprm_free_assign_values (SYSPRM_ASSIGN_VALUE ** assign_values_ptr)
{
  SYSPRM_ASSIGN_VALUE *assignment = NULL, *save_next = NULL;

  if (assign_values_ptr == NULL || *assign_values_ptr == NULL)
    {
      return;
    }
  assignment = *assign_values_ptr;

  while (assignment != NULL)
    {
      save_next = assignment->next;
      sysprm_clear_sysprm_value (&assignment->value, GET_PRM (assignment->prm_id)->datatype);
      free_and_init (assignment);
      assignment = save_next;
    }

  *assign_values_ptr = NULL;
}

#if defined (SERVER_MODE)
/*
 * update_session_state_from_sys_params () - Updates the session state members
 *                                           from session system parameters
 *
 * return		   : void
 * thread_p (in)	   : thread entry
 * session_params (in)     : pointer to session parameters vector
 *
 */
static void
update_session_state_from_sys_params (THREAD_ENTRY * thread_p, SESSION_PARAM * session_params)
{
  TZ_REGION *session_tz_region;

  session_tz_region = session_get_session_tz_region (thread_p);
  if (session_tz_region != NULL)
    {
#ifndef NDEBUG
      int i;
      for (i = 0; i < NUM_SESSION_PRM; i++)
	{
	  if (session_params[i].prm_id == PRM_ID_TIMEZONE)
	    {
	      assert (prm_Def_session_idx[PRM_ID_TIMEZONE] == i);
	      break;
	    }
	}
      if (i >= NUM_SESSION_PRM)
	{
	  assert (prm_Def_session_idx[PRM_ID_TIMEZONE] == -1);
	}
#endif

      if (prm_Def_session_idx[PRM_ID_TIMEZONE] >= 0)
	{
	  SESSION_PARAM *ssession_prm = &(session_params[prm_Def_session_idx[PRM_ID_TIMEZONE]]);
	  assert (ssession_prm->prm_id == PRM_ID_TIMEZONE);
	  tz_str_to_region (ssession_prm->value.str, strlen (ssession_prm->value.str), session_tz_region);
	}
    }
}

/*
 * sysprm_session_init_session_parameters () - adds array of session
 *					       parameters to session state and
 *					       connection entry.
 *
 * return                          : NO_ERROR or error_code
 * session_parameters_ptr (in/out) : array of session parameters sent by
 *				     client while registering to server
 * found_session_parameters (out)  : true if session parameters were found in
 *				     session state, false otherwise
 *
 * NOTE: If the session state already has session parameters, the client must
 *	 have reconnected. The values stored in session state will be used
 *	 instead of the values sent by client (this way the client recovers
 *	 the session parameters changed before disconnecting).
 */
int
sysprm_session_init_session_parameters (SESSION_PARAM ** session_parameters_ptr, int *found_session_parameters)
{
  THREAD_ENTRY *thread_p = thread_get_thread_entry_info ();
  int error_code = NO_ERROR;
  SESSION_PARAM *session_params = NULL;

  assert (found_session_parameters != NULL);
  *found_session_parameters = 0;

  /* first check if there is a list in session state */
  error_code = session_get_session_parameters (thread_p, &session_params);
  if (error_code != NO_ERROR)
    {
      return error_code;
    }

  if (session_params == NULL)
    {
      /* set the parameter values sent by client to session state */
      session_params = *session_parameters_ptr;
      error_code = session_set_session_parameters (thread_p, session_params);
      if (error_code != NO_ERROR)
	{
	  return error_code;
	}
      update_session_state_from_sys_params (thread_p, session_params);
    }
  else
    {
      /* use the values stored in session state and free the session parameters received from client */
      sysprm_free_session_parameters (session_parameters_ptr);
      *session_parameters_ptr = session_params;
      *found_session_parameters = 1;
    }

  return NO_ERROR;
}

#endif /* SERVER_MODE */

#if defined (SERVER_MODE) || (defined (CS_MODE) && defined (MULTI_CONN_TO_A_SERVER))
/*
 * sysprm_set_session_parameter_value - set a new value for the session
 *					parameter identified by id.
 * return : PRM_ERR_NO_ERROR or error_code
 * session_parameter (in)  : session parameter to set the value of
 * value (in)		   : new value
 */
static SYSPRM_ERR
sysprm_set_session_parameter_value (SESSION_PARAM * session_parameter, SYSPRM_VALUE value)
{
  switch (session_parameter->datatype)
    {
    case PRM_INTEGER:
    case PRM_KEYWORD:
      session_parameter->value.i = value.i;
      break;

    case PRM_FLOAT:
      session_parameter->value.f = value.f;
      break;

    case PRM_BOOLEAN:
      session_parameter->value.b = value.b;
      break;

    case PRM_STRING:
      if (session_parameter->flag & PRM_ALLOCATED)
	{
	  free_and_init (session_parameter->value.str);
	  PRM_CLEAR_BIT (PRM_ALLOCATED, session_parameter->flag);
	}
      session_parameter->value.str = value.str;
      if (session_parameter->value.str != NULL)
	{
	  PRM_SET_BIT (PRM_ALLOCATED, session_parameter->flag);
	}
      break;

    case PRM_INTEGER_LIST:
      if (session_parameter->flag & PRM_ALLOCATED)
	{
	  free_and_init (session_parameter->value.integer_list);
	  PRM_CLEAR_BIT (PRM_ALLOCATED, session_parameter->flag);
	}
      session_parameter->value.integer_list = value.integer_list;
      if (session_parameter->value.integer_list != NULL)
	{
	  PRM_SET_BIT (PRM_ALLOCATED, session_parameter->flag);
	}
      break;

    case PRM_BIGINT:
      session_parameter->value.bi = value.bi;
      break;
    }

  return PRM_ERR_NO_ERROR;
}

/*
 * sysprm_set_session_parameter_default - set session parameter value to default
 *
 * return		  : PRM_ERR_NO_ERROR or SYSPRM_ERR error code
 * session_parameter(in)  : session parameter
 * prm_id(in)		  : parameter id
 */
static SYSPRM_ERR
sysprm_set_session_parameter_default (SESSION_PARAM * session_parameter, PARAM_ID prm_id)
{
  SYSPRM_PARAM *prm = GET_PRM (prm_id);

  switch (session_parameter->datatype)
    {
    case PRM_INTEGER:
    case PRM_KEYWORD:
      session_parameter->value.i = PRM_GET_INT (prm->default_value);
      break;
    case PRM_FLOAT:
      session_parameter->value.f = PRM_GET_FLOAT (prm->default_value);
      break;
    case PRM_BOOLEAN:
      session_parameter->value.b = PRM_GET_BOOL (prm->default_value);
      break;
    case PRM_BIGINT:
      session_parameter->value.bi = PRM_GET_BIGINT (prm->default_value);
      break;
    case PRM_STRING:
      {
	if (session_parameter->flag & PRM_ALLOCATED)
	  {
	    free_and_init (session_parameter->value.str);
	    PRM_CLEAR_BIT (PRM_ALLOCATED, session_parameter->flag);
	  }
	session_parameter->value.str = PRM_GET_STRING (prm->default_value);
	break;
      }
    case PRM_INTEGER_LIST:
      {
	if (session_parameter->flag & PRM_ALLOCATED)
	  {
	    free_and_init (session_parameter->value.integer_list);
	    PRM_CLEAR_BIT (PRM_ALLOCATED, session_parameter->flag);
	  }
	session_parameter->value.integer_list = PRM_GET_INTEGER_LIST (prm->default_value);
	break;
      }
    }

  return PRM_ERR_NO_ERROR;
}
#endif /* SERVER_MODE || (CS_MODE && MULTI_CONN_TO_A_SERVER) */

/*
 * sysprm_compare_values () - compare two system parameter values
 *
 * return	     : comparison result (0 - equal, otherwise - different).
 * first_value (in)  : pointer to first value
 * second_value (in) : pointer to second value
 * val_type (in)     : datatype for values (make sure the values that are
 *		       compared have the same datatype)
 */
static int
sysprm_compare_values (SYSPRM_PARAM * prm)
{
  switch (prm->datatype)
    {
    case PRM_INTEGER:
    case PRM_KEYWORD:
      return (PRM_GET_INT (prm->value) != PRM_GET_INT (prm->default_value));

    case PRM_BOOLEAN:
      return (PRM_GET_BOOL (prm->value) != PRM_GET_BOOL (prm->default_value));

    case PRM_FLOAT:
      return (PRM_GET_FLOAT (prm->value) != PRM_GET_FLOAT (prm->default_value));

    case PRM_STRING:
      {
	char *first_str = PRM_GET_STRING (prm->value);
	char *second_str = PRM_GET_STRING (prm->default_value);

	if (first_str == NULL && second_str == NULL)
	  {
	    /* both values are null, return equal */
	    return 0;
	  }

	if (first_str == NULL || second_str == NULL)
	  {
	    /* only one is null, return different */
	    return 1;
	  }

	return intl_mbs_casecmp (first_str, second_str);
      }

    case PRM_BIGINT:
      return (PRM_GET_BIGINT (prm->value) != PRM_GET_BIGINT (prm->default_value));

    case PRM_INTEGER_LIST:
      {
	int i;
	int *first_int_list = PRM_GET_INTEGER_LIST (prm->value);
	int *second_int_list = PRM_GET_INTEGER_LIST (prm->default_value);

	if (first_int_list == NULL && second_int_list == NULL)
	  {
	    /* both values are null, return equal */
	    return 0;
	  }

	if (second_int_list == NULL || second_int_list == NULL)
	  {
	    /* only one value is null, return different */
	    return 1;
	  }

	if (first_int_list[0] != second_int_list[0])
	  {
	    /* different size for integer lists, return different */
	    return 1;
	  }

	for (i = 1; i <= second_int_list[0]; i++)
	  {
	    if (first_int_list[i] != second_int_list[i])
	      {
		/* found a different integer, return different */
		return 0;
	      }
	  }

	/* all integers are equal, return equal */
	return 1;
      }

    default:
      assert (0);
      break;
    }

  return 0;
}

/*
 * sysprm_set_sysprm_value_from_parameter () - set the value of sysprm_value
 *					       from a system parameter.
 *
 * return	  : void.
 * prm_value (in) : sysprm_value.
 * prm (in)	  : system parameter.
 */
static void
sysprm_set_sysprm_value_from_parameter (SYSPRM_VALUE * prm_value, SYSPRM_PARAM * prm)
{
  size_t size;

  assert (&prm->value.v != prm_value);

  switch (prm->datatype)
    {
    case PRM_INTEGER:
    case PRM_KEYWORD:
      prm_value->i = PRM_GET_INT (prm->value);
      break;
    case PRM_FLOAT:
      prm_value->f = PRM_GET_FLOAT (prm->value);
      break;
    case PRM_BOOLEAN:
      prm_value->b = PRM_GET_BOOL (prm->value);
      break;
    case PRM_BIGINT:
      prm_value->bi = PRM_GET_BIGINT (prm->value);
      break;
    case PRM_STRING:
      {
	char *str = PRM_GET_STRING (prm->value);
	char *old_str;
	if (str != NULL)
	  {
	    old_str = prm_value->str;

	    prm_value->str = strdup (str);
	    if (prm_value->str == NULL)
	      {
		er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
			(size_t) (strlen (PRM_GET_STRING (prm->value)) + 1));
		prm_value->str = old_str;
	      }
	    else
	      {
		free (old_str);
	      }
	  }
	else
	  {
	    prm_value->str = NULL;
	  }
      }
      break;
    case PRM_INTEGER_LIST:
      {
	int *integer_list = PRM_GET_INTEGER_LIST (prm->value);
	int *old_list;
	if (integer_list != NULL)
	  {
	    old_list = prm_value->integer_list;

	    size = (integer_list[0] + 1) * sizeof (int);
	    prm_value->integer_list = (int *) malloc (size);
	    if (prm_value->integer_list == NULL)
	      {
		er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size);
		prm_value->integer_list = old_list;
	      }
	    else
	      {
		memcpy (prm_value->integer_list, integer_list, size);
		free (old_list);
	      }
	  }
	else
	  {
	    prm_value->integer_list = NULL;
	  }
	break;
      }
    case PRM_NO_TYPE:
      break;
    default:
      assert_release (0);
      break;
    }
}

#if defined (CS_MODE)
/*
 * sysprm_update_client_session_parameters () - update the session parameters
 *						stored on client from array of
 *						session parameters
 *
 * return		   : void
 * session_parameters (in) : array of session parameters
 */
void
sysprm_update_client_session_parameters (SESSION_PARAM * session_parameters)
{
  int i;

  if (session_parameters == NULL)
    {
      /* nothing to do */
      return;
    }

  for (i = 0; i < NUM_SESSION_PRM; i++)
    {
      /* update value */
      sysprm_set_value (GET_PRM (session_parameters[i].prm_id), session_parameters[i].value, true, true);
    }
}
#endif /* CS_MODE */

/*
 * sysprm_print_assign_values () - print list of sysprm_assign_values.
 *
 * return	   : size of printed string.
 * prm_values (in) : list of values that need printing.
 * buffer (in)	   : print destination.
 * length (in)	   : maximum allowed size for printed string.
 */
int
sysprm_print_assign_values (SYSPRM_ASSIGN_VALUE * prm_values, char *buffer, int length)
{
  int n = 0;
  char *ptr = buffer;

  if (length == 0)
    {
      /* don't print anything */
      return 0;
    }

  for (; prm_values != NULL; prm_values = prm_values->next)
    {
      n = sysprm_print_sysprm_value (prm_values->prm_id, prm_values->value, ptr, length, PRM_PRINT_NAME);
      ptr += n;
      length -= n;

      if (prm_values->next)
	{
	  *ptr++ = ';';
	  *ptr++ = ' ';
	  length -= 2;
	}
      assert (length > 0);
    }
  *ptr = '\0';

  return (int) (ptr - buffer);
}

#if !defined (SERVER_MODE)
/*
 * sysprm_is_in_qry_string () - is the parameter, with the value it has now, a part of the query string?
 *
 * return : true when the string names the parameter with its current value
 * prm_id (in) : a parameter flagged PRM_FOR_QRY_STRING
 * qry_string (in) : a query string made with sysprm_print_parameters_for_qry_string () (an XASL cache key text)
 *
 * NOTE: A statement keeps the key text it was prepared with.  A parameter changed in the session since then is not in
 *	 that text, and a caller that acts on the parameter for such a statement would act on a cache entry of
 *	 the sessions that never changed it (CBRD-28659).
 */
bool
sysprm_is_in_qry_string (PARAM_ID prm_id, const char *qry_string)
{
  char buf[LINE_MAX];
  const char *params, *found;
  int n;

  if (qry_string == NULL || !PRM_IS_FOR_QRY_STRING (GET_PRM (prm_id)))
    {
      return false;
    }
  /* the parameters follow the last '?' of the text, each as "<name>=<value>;" */
  params = strrchr (qry_string, '?');
  if (params == NULL)
    {
      return false;
    }
  n = prm_print (GET_PRM (prm_id), buf, LINE_MAX - 2, PRM_PRINT_NAME, PRM_PRINT_CURR_VAL);
  if (n <= 0)
    {
      return false;
    }
  buf[n] = ';';
  buf[n + 1] = '\0';
  for (found = strstr (params, buf); found != NULL; found = strstr (found + 1, buf))
    {
      if (found[-1] == '?' || found[-1] == ';')
	{
	  return true;
	}
    }
  return false;
}

/*
 * sysprm_print_parameters_for_qry_string () - print parameters for query
 *					       string
 *
 * return : Printed string of system parameters. Only parameters marked with
 *	    both PRM_FOR_QRY_STRING and PRM_DIFFERENT flags are printed.
 */
char *
sysprm_print_parameters_for_qry_string (void)
{
  int i, n, len = LINE_MAX;
  /* the PRM_FOR_QRY_STRING parameters, 22 in test mode, take 516 bytes as "name=;" and leave 69 for each value */
  char buf[LINE_MAX];
  char *ptr = NULL, *q = NULL;
  int size;

  memset (buf, 0, LINE_MAX);
  ptr = buf;

  for (i = 0; i < MAX_SYSTEM_PARAMS; i++)
    {
#if defined (CS_MODE) && defined (MULTI_CONN_TO_A_SERVER)
      if (PRM_SUB_CLIENT_SESSION (i))
	{
	  /* print the value of the session of the sub-client of this thread, if it differs from the default value */
	  SYSPRM_PARAM sub_client_prm = *GET_PRM (i);

	  sub_client_prm.value.v = PRM_SUB_CLIENT_SESSION_PARAM (i)->value;
	  if (PRM_IS_FOR_QRY_STRING (&sub_client_prm) && sysprm_compare_values (&sub_client_prm) != 0)
	    {
	      n = prm_print (&sub_client_prm, ptr, len, PRM_PRINT_NAME, PRM_PRINT_CURR_VAL);
	      ptr += n;
	      len -= n;

	      *ptr++ = ';';
	      len--;
	      assert (len > 0);
	    }
	  continue;
	}
#endif

      if (PRM_PRINT_QRY_STRING (i))
	{
	  n = prm_print (GET_PRM (i), ptr, len, PRM_PRINT_NAME, PRM_PRINT_CURR_VAL);
	  ptr += n;
	  len -= n;

	  *ptr++ = ';';
	  len--;
	  assert (len > 0);
	}
    }
  *ptr = '\0';

  /* TODO: 
   *     If we pass the buffer and its size as arguments,
   *    we can reduce the cost of allocating new memory and copying it here.
   */

  /* verify the length of the printed parameters does not exceed LINE_MAX */
  assert (len > 0);

  size = (LINE_MAX - len) * sizeof (char);
  if (size == 0)
    {
      return NULL;
    }

  q = (char *) malloc (size + 1);
  if (q == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size + 1);
      return NULL;
    }

  memcpy (q, buf, size + 1);

  return q;
}

/*
 * sysprm_print_parameters_for_ha_repl () - print parameters for HA
 *					    replication
 *
 * return : Printed string of system parameters which should be reproduced
 *	    in HA log applier context before HA replication
 */
char *
sysprm_print_parameters_for_ha_repl (void)
{
  int i, n, len = LINE_MAX;
  char buf[LINE_MAX];
  char *ptr = NULL, *q = NULL;
  size_t size;

  memset (buf, 0, LINE_MAX);
  ptr = buf;

  for (i = 0; i < MAX_SYSTEM_PARAMS; i++)
    {
      SYSPRM_PARAM *prm = GET_PRM (i);
      bool is_different;

      if (!PRM_IS_FOR_HA_CONTEXT (prm))
	{
	  continue;
	}

      is_different = PRM_IS_DIFFERENT (prm);
#if defined (CS_MODE) && defined (MULTI_CONN_TO_A_SERVER)
      /* copy-initialized, since SYSPRM_PARAM has const members and cannot be assigned */
      SYSPRM_PARAM sub_client_prm = *prm;

      if (PRM_SUB_CLIENT_SESSION (i))
	{
	  /* print the value of the session of the sub-client of this thread, not prm_Def of the main client */
	  sub_client_prm.value.v = PRM_SUB_CLIENT_SESSION_PARAM (i)->value;
	  prm = &sub_client_prm;
	  is_different = (sysprm_compare_values (prm) != 0);
	}
#endif

      if (i == PRM_ID_INTL_COLLATION || i == PRM_ID_INTL_DATE_LANG || i == PRM_ID_INTL_NUMBER_LANG)
	{
	  char *val = prm_get_string_value ((PARAM_ID) i);

	  if (val == NULL)
	    {
	      continue;
	    }

	  if (i == PRM_ID_INTL_COLLATION)
	    {
	      if (strcasecmp (val, lang_get_collation_name (LANG_GET_BINARY_COLLATION (LANG_SYS_CODESET))) == 0)
		{
		  continue;
		}
	    }
	  else
	    {
	      if (strcasecmp (val, lang_get_Lang_name ()) == 0)
		{
		  continue;
		}
	    }
	}
      else if (!is_different)
	{
	  continue;
	}

      n = prm_print (prm, ptr, len, PRM_PRINT_NAME, PRM_PRINT_CURR_VAL);
      ptr += n;
      len -= n;

      *ptr++ = ';';
      len--;
      assert (len > 0);
    }
  *ptr = '\0';

  /* verify the length of the printed parameters does not exceed LINE_MAX */
  assert (len > 0);

  size = (LINE_MAX - len) * sizeof (char);
  if (size == 0)
    {
      return NULL;
    }

  q = (char *) malloc (size + 1);
  if (q == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size + 1);
      return NULL;
    }

  memcpy (q, buf, size + 1);

  return q;
}

/*
 * sysprm_init_intl_param () -
 *
 * return:
 */
int
sysprm_init_intl_param (void)
{
  SYSPRM_PARAM *prm_date_lang = GET_PRM (PRM_ID_INTL_DATE_LANG);
  SYSPRM_PARAM *prm_number_lang = GET_PRM (PRM_ID_INTL_NUMBER_LANG);
  SYSPRM_PARAM *prm_intl_collation = GET_PRM (PRM_ID_INTL_COLLATION);
  SYSPRM_PARAM *prm_timezone = GET_PRM (PRM_ID_TIMEZONE);
  int error = NO_ERROR;

  /* intl system parameters are session based and depend on system language; The language is read from DB (and client
   * from server), after the system parameters module was initialized and default values read from configuration file.
   * This function avoids to override any value already read from config. If no values are set from config, then this
   * function sets the values according to the default language. On client (CAS), we set the client copy of the value,
   * and also the cached session parameter value (which is the default starting value, when the existing CAS serves
   * another session) is intialized. */

  if (!PRM_IS_SET (prm_date_lang))
    {
      prm_set (prm_date_lang, lang_get_Lang_name (), true);
#if defined (CS_MODE)
      sysprm_update_cached_session_param_val (PRM_ID_INTL_DATE_LANG);
#endif
    }

  if (!PRM_IS_SET (prm_number_lang))
    {
      prm_set (prm_number_lang, lang_get_Lang_name (), true);
#if defined (CS_MODE)
      sysprm_update_cached_session_param_val (PRM_ID_INTL_NUMBER_LANG);
#endif
    }

  if (!PRM_IS_SET (prm_intl_collation))
    {
      prm_set (prm_intl_collation, lang_get_collation_name (LANG_GET_BINARY_COLLATION (LANG_SYS_CODESET)), true);
#if defined (CS_MODE)
      sysprm_update_cached_session_param_val (PRM_ID_INTL_COLLATION);
#endif
    }

  if (!PRM_IS_SET (prm_timezone))
    {
      prm_set (prm_timezone, prm_get_string_value (PRM_ID_SERVER_TIMEZONE), true);
#if defined (CS_MODE)
      sysprm_update_cached_session_param_val (PRM_ID_TIMEZONE);
#endif
    }

  return error;
}
#endif /* !SERVER_MODE */

/*
 * sysprm_set_error () - sets an error for system parameter errors
 *
 * return    : error code
 * rc (in)   : SYSPRM_ERR error
 * data (in) : data to be printed with error
 */
int
sysprm_set_error (SYSPRM_ERR rc, const char *data)
{
  int error;

  /* first check if error was already set */
  error = er_errid ();
  if (error != NO_ERROR)
    {
      /* already set */
      return error;
    }

  if (rc != PRM_ERR_NO_ERROR)
    {
      switch (rc)
	{
	case PRM_ERR_UNKNOWN_PARAM:
	case PRM_ERR_BAD_VALUE:
	case PRM_ERR_BAD_STRING:
	case PRM_ERR_BAD_RANGE:
	  if (data)
	    {
	      error = ER_PRM_BAD_VALUE;
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error, 1, data);
	    }
	  else
	    {
	      error = ER_PRM_BAD_VALUE_NO_DATA;
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error, 0);
	    }
	  break;
	case PRM_ERR_CANNOT_CHANGE:
	case PRM_ERR_NOT_FOR_CLIENT:
	case PRM_ERR_NOT_FOR_SERVER:
	  if (data)
	    {
	      error = ER_PRM_CANNOT_CHANGE;
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error, 1, data);
	    }
	  else
	    {
	      error = ER_PRM_CANNOT_CHANGE_NO_DATA;
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error, 0);
	    }
	  break;
	case PRM_ERR_NOT_SOLE_TRAN:
	  error = ER_NOT_SOLE_TRAN;
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error, 0);
	  break;
	case PRM_ERR_COMM_ERR:
	  error = ER_NET_SERVER_COMM_ERROR;
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error, 1, "db_set_system_parameters");
	  break;
	case PRM_ERR_NO_MEM_FOR_PRM:
	default:
	  error = ER_GENERIC_ERROR;
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error, 0);
	  break;
	}
    }

  return error;
}

/*
 * sysprm_get_session_parameters_count () - get the count of session
 *					    parameters
 * return : count
 */
int
sysprm_get_session_parameters_count (void)
{
  return NUM_SESSION_PRM;
}

#if defined (CS_MODE)
/*
 * sysprm_get_cached_session_param_int () - the value of the conf of an integer session parameter, kept for the
 *					     sessions to create
 *
 * return : the value, or default_value if prm_id is not a session parameter or the values are not loaded
 * prm_id (in)	      : a session parameter of PRM_INTEGER or PRM_KEYWORD
 * default_value (in) : the value to return otherwise
 *
 * Note: for a broker, whose current values may be those of the session its client reconnected to.
 */
int
sysprm_get_cached_session_param_int (PARAM_ID prm_id, int default_value)
{
  int idx;

  if (cached_session_parameters == NULL || prm_id < 0 || prm_id > PRM_LAST_ID)
    {
      return default_value;
    }

  idx = prm_Def_session_idx[prm_id];
  if (idx < 0)
    {
      return default_value;
    }

  assert (cached_session_parameters[idx].datatype == PRM_INTEGER
	  || cached_session_parameters[idx].datatype == PRM_KEYWORD);
  return cached_session_parameters[idx].value.i;
}

/*
 * sysprm_update_cached_session_param_val () - updates value of a cached
 *		 session parameter
 * prm_id (in) : cached session system paramater id to update
 *
 *  Note : cached session parameters (global cached_session_parameters) are
 *	   default value copies of the system parameters which can be changed
 *	   in a session context; this should be used only during init process
 *	   to alter the default initial value of system parameter for session.
 */
static void
sysprm_update_cached_session_param_val (const PARAM_ID prm_id)
{
  SESSION_PARAM *cached_session_prm;
  SYSPRM_PARAM *sys_prm = GET_PRM (prm_id);

  assert (NUM_SESSION_PRM > 0);

#ifndef NDEBUG
  int i;
  for (i = 0; i < NUM_SESSION_PRM; i++)
    {
      if (cached_session_parameters[i].prm_id == prm_id)
	{
	  assert (prm_Def_session_idx[prm_id] == i);
	  break;
	}
    }
  if (i >= NUM_SESSION_PRM)
    {
      assert (prm_Def_session_idx[prm_id] == -1);
    }
#endif

  if (prm_Def_session_idx[prm_id] >= 0)
    {
      cached_session_prm = &cached_session_parameters[prm_Def_session_idx[prm_id]];
      assert (cached_session_prm->prm_id == prm_id);

      cached_session_prm->flag = sys_prm->dynamic_flag;
      sysprm_set_sysprm_value_from_parameter (&cached_session_prm->value, sys_prm);
      sysprm_update_session_prm_flag_allocated (cached_session_prm);
    }
}
#endif /* CS_MODE */

#if defined (WINDOWS)
/*
 * prm_get_integer_value () - get the value of a parameter of type integer
 *
 * return      : value
 * prm_id (in) : parameter id
 *
 * NOTE: keywords are stored as integers
 */
int
prm_get_integer_value (PARAM_ID prm_id)
{
  assert (prm_id <= PRM_LAST_ID);
  assert (PRM_IS_INTEGER (GET_PRM (prm_id)) || PRM_IS_KEYWORD (GET_PRM (prm_id)));

  return PRM_GET_INT_P (prm_get_value (prm_id));
}

/*
 * prm_get_bool_value () - get the value of a parameter of type bool
 *
 * return      : value
 * prm_id (in) : parameter id
 */
bool
prm_get_bool_value (PARAM_ID prm_id)
{
  assert (prm_id <= PRM_LAST_ID);
  assert (PRM_IS_BOOLEAN (GET_PRM (prm_id)));

  return PRM_GET_BOOL_P (prm_get_value (prm_id));
}

/*
 * prm_get_float_value () - get the value of a parameter of type float
 *
 * return      : value
 * prm_id (in) : parameter id
 */
float
prm_get_float_value (PARAM_ID prm_id)
{
  assert (prm_id <= PRM_LAST_ID);
  assert (PRM_IS_FLOAT (GET_PRM (prm_id)));

  return PRM_GET_FLOAT_P (prm_get_value (prm_id));
}

/*
 * prm_get_string_value () - get the value of a parameter of type string
 *
 * return      : value
 * prm_id (in) : parameter id
 */
char *
prm_get_string_value (PARAM_ID prm_id)
{
  assert (prm_id <= PRM_LAST_ID);
  assert (PRM_IS_STRING (GET_PRM (prm_id)));

  return PRM_GET_STRING_P (prm_get_value (prm_id));
}

/*
 * prm_get_integer_list_value () - get the value of a parameter of type
 *				   integer list
 *
 * return      : value
 * prm_id (in) : parameter id
 */
int *
prm_get_integer_list_value (PARAM_ID prm_id)
{
  assert (prm_id <= PRM_LAST_ID);
  assert (PRM_IS_INTEGER_LIST (GET_PRM (prm_id)));

  return PRM_GET_INTEGER_LIST_P (prm_get_value (prm_id));
}

/*
 * prm_get_bigint_value () - get the value of a parameter of type size
 *
 * return      : value
 * prm_id (in) : parameter id
 */
UINT64
prm_get_bigint_value (PARAM_ID prm_id)
{
  assert (prm_id <= PRM_LAST_ID);
  assert (PRM_IS_BIGINT (GET_PRM (prm_id)));

  return PRM_GET_BIGINT_P (prm_get_value (prm_id));
}
#endif /* window */
