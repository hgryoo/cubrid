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
 * system_parameter.h - system parameters
 */

#ifndef _SYSTEM_PARAMETER_H_
#define _SYSTEM_PARAMETER_H_

#ident "$Id$"

#include "config.h"

#include <stdio.h>

#include "error_manager.h"
#include "error_code.h"
#include "porting.h"
#include "porting_inline.hpp"
#include "chartype.h"
#include "db_multi_threads_connections.h"

typedef enum
{
  PRM_ERR_NO_ERROR = NO_ERROR,
  PRM_ERR_NOT_DIRECTORY = 2,
  PRM_ERR_INIT_FILE_NOT_CREATED = 3,
  PRM_ERR_CANT_WRITE = 4,
  PRM_ERR_CANT_ACCESS = 6,
  PRM_ERR_NO_HOME = 7,
  PRM_ERR_NO_VALUE = 8,
  PRM_ERR_CANT_OPEN_INIT = 9,
  PRM_ERR_BAD_LINE = 10,
  PRM_ERR_BAD_ENV_VAR = 11,
  PRM_ERR_UNKNOWN_PARAM = 12,
  PRM_ERR_BAD_VALUE = 13,
  PRM_ERR_NO_MEM_FOR_PRM = 14,
  PRM_ERR_BAD_STRING = 15,
  PRM_ERR_BAD_RANGE = 16,
  PRM_ERR_UNIX_ERROR = 17,
  PRM_ERR_NO_MSG = 18,
  PRM_ERR_RESET_BAD_RANGE = 19,
  PRM_ERR_KEYWROD_INFO_INT = 20,
  PRM_ERR_KEYWORK_INFO_FLOAT = 21,
  PRM_ERR_DEPRICATED = 22,
  PRM_ERR_NOT_BOTH = 23,
  PRM_ERR_CANNOT_CHANGE = 24,
  PRM_ERR_NOT_FOR_CLIENT = 25,
  PRM_ERR_NOT_FOR_SERVER = 26,
  PRM_ERR_NOT_SOLE_TRAN = 27,
  PRM_ERR_COMM_ERR = 28,
  PRM_ERR_FILE_ERR = 29,
  PRM_ERR_NOT_FOR_CLIENT_NO_AUTH = 30,
  PRM_ERR_BAD_PARAM = 31,
  PRM_ERR_INVALID_HOSTNAME = 32,
  PRM_ERR_EMPTY_HOSTS_CONF = 33,
  PRM_ERR_FILE_NOT_FOUND = 34
} SYSPRM_ERR;

enum compat_mode
{
  COMPAT_CUBRID,
  COMPAT_MYSQL,
  COMPAT_ORACLE
    /*
     * COMPAT_ANSI, COMPAT_DB2, COMPAT_MAXDB, COMPAT_MSSQL, COMPAT_POSTGRESQL */
};
typedef enum compat_mode COMPAT_MODE;

enum query_trace_format
{
  QUERY_TRACE_TEXT = 1,
  QUERY_TRACE_JSON
};
typedef enum query_trace_format QUERY_TRACE_FORMAT;

/* index_sort_method: how the b+tree index build sorts its in-memory runs (btsort_run_pick_sorter);
 * compare by default in a release build, auto in a debug build */
enum index_sort_method
{
  INDEX_SORT_METHOD_AUTO = 0,	/* the radix when the key domain has a radix key, else the merge sort */
  INDEX_SORT_METHOD_RADIX,	/* the same choice, logging (debug) when it has to fall back */
  INDEX_SORT_METHOD_COMPARE	/* always the merge sort */
};
typedef enum index_sort_method INDEX_SORT_METHOD;

enum param_id
{
#define SYSPRM_DEF(id, ...) id,
#include "system_parameter.def"
#undef SYSPRM_DEF
  PRM_ID_COUNT,
  PRM_FIRST_ID = 0,
  PRM_LAST_ID = PRM_ID_COUNT - 1
};
typedef enum param_id PARAM_ID;

/*
 *  System parameter data types
 */
typedef enum
{
  PRM_INTEGER = 0,
  PRM_FLOAT,
  PRM_BOOLEAN,
  PRM_KEYWORD,
  PRM_BIGINT,
  PRM_STRING,
  PRM_INTEGER_LIST,

  PRM_NO_TYPE
} SYSPRM_DATATYPE;

typedef union sysprm_value SYSPRM_VALUE;
union sysprm_value
{
  int i;
  bool b;
  float f;
  char *str;
  int *integer_list;
  UINT64 bi;
};

typedef struct session_param SESSION_PARAM;
struct session_param
{
  PARAM_ID prm_id;
  unsigned int flag;
  int datatype;
  SYSPRM_VALUE value;
};

typedef struct sysprm_assign_value SYSPRM_ASSIGN_VALUE;
struct sysprm_assign_value
{
  PARAM_ID prm_id;
  SYSPRM_VALUE value;
  SYSPRM_ASSIGN_VALUE *next;
};

enum sysprm_load_flag
{
  SYSPRM_LOAD_ALL = 0x0,
  SYSPRM_IGNORE_HA = 0x1,
  SYSPRM_IGNORE_INTL_PARAMS = 0x2
};
typedef enum sysprm_load_flag SYSPRM_LOAD_FLAG;

typedef enum
{
  PRM_OR_CONDITION = 1,
  PRM_AND_CONDITION
} SYSPRM_DUMP_CONDITION;

#define SYSPRM_LOAD_IS_IGNORE_HA(flags) ((flags) & SYSPRM_IGNORE_HA)
#define SYSPRM_LOAD_IS_IGNORE_INTL(flags) ((flags) & SYSPRM_IGNORE_INTL_PARAMS)

#ifdef __cplusplus
extern "C"
{
#endif


/*
 * Static flags
 */
#define PRM_EMPTY_FLAG	    0x00000000	/* empty flag */
#define PRM_USER_CHANGE     0x00000001	/* user can change, not implemented */
#define PRM_FOR_CLIENT      0x00000002	/* is for client parameter */
#define PRM_FOR_SERVER      0x00000004	/* is for server parameter */
#define PRM_HIDDEN          0x00000008	/* is hidden */
#define PRM_RELOADABLE      0x00000010	/* is reloadable */
#define PRM_COMPOUND        0x00000020	/* sets the value of several others */
#define PRM_TEST_CHANGE     0x00000040	/* can only be changed in the test mode */
#define PRM_FOR_HA          0x00000080	/* is for heartbeat */
#define PRM_FOR_SESSION	    0x00000100	/* is a session parameter - all client or client/server parameters that can be
					 * changed on-line */
#define PRM_FORCE_SERVER    0x00000200	/* client should get value from server */
#define PRM_FOR_QRY_STRING  0x00000400	/* if a parameter can affect the plan generation it should be included in the
					 * query string */
#define PRM_CLIENT_SESSION  0x00000800	/* mark those client/server session parameters that should not affect the
					 * server */
#define PRM_SIZE_UNIT       0x00001000	/* has size unit interface */
#define PRM_TIME_UNIT       0x00002000	/* has time unit interface */
#define PRM_DIFFER_UNIT     0x00004000	/* parameter unit need to be changed */
#define PRM_FOR_HA_CONTEXT  0x00008000	/* should be replicated into HA log applier */

#define PRM_GET_SERVER      0x00010000	/* return the value of server parameter from client/server parameter. Note that
					 * this flag only can be set if the parameter has PRM_FOR_CLIENT,
					 * PRM_FOR_SERVER, and PRM_USER_CHANGE flags. */

#define PRM_FOR_PL_CONTEXT  0x00020000	/* is for PL parameter */

#define PRM_DEPRECATED      0x40000000	/* is deprecated */
#define PRM_OBSOLETED       0x80000000	/* is obsoleted */

#define PRM_ALL_FLAGS       0xFFFFFFFF	/* all flags */

/*
 * Dynamic flags
 */
#define PRM_CLEAR_DYNAMIC_FLAG 0x00000000
#define PRM_SET             0x00000001	/* has been set */
#define PRM_ALLOCATED       0x00000002	/* storage has been malloc'd */
#define PRM_DEFAULT_USED    0x00000004	/* Default value has been used */
#define PRM_DIFFERENT	    0x00000008	/* mark those parameters that have values different than their default.
					 * currently used by parameters that should be printed to query string */

/*
 * Macros to get values
 */

#define PRM_GET_INT(x)          ((x).v.i)
#define PRM_GET_FLOAT(x)        ((x).v.f)
#define PRM_GET_STRING(x)       ((x).v.str)
#define PRM_GET_BOOL(x)         ((x).v.b)
#define PRM_GET_INTEGER_LIST(x) ((x).v.integer_list)
#define PRM_GET_BIGINT(x)       ((x).v.bi)

#define PRM_GET_INT_P(v)          ((v)->i)
#define PRM_GET_FLOAT_P(v)        ((v)->f)
#define PRM_GET_STRING_P(v)       ((v)->str)
#define PRM_GET_BOOL_P(v)         ((v)->b)
#define PRM_GET_INTEGER_LIST_P(v) ((v)->integer_list)
#define PRM_GET_BIGINT_P(v)       ((v)->bi)

/*
 * Macros to get data type
 */
#define PRM_IS_STRING(x)          ((x)->datatype == PRM_STRING)
#define PRM_IS_INTEGER(x)         ((x)->datatype == PRM_INTEGER)
#define PRM_IS_FLOAT(x)           ((x)->datatype == PRM_FLOAT)
#define PRM_IS_BOOLEAN(x)         ((x)->datatype == PRM_BOOLEAN)
#define PRM_IS_KEYWORD(x)         ((x)->datatype == PRM_KEYWORD)
#define PRM_IS_INTEGER_LIST(x)    ((x)->datatype == PRM_INTEGER_LIST)
#define PRM_IS_BIGINT(x)          ((x)->datatype == PRM_BIGINT)

#define PARAM_MSG_FMT(msgid) msgcat_message (MSGCAT_CATALOG_CUBRID, MSGCAT_SET_PARAMETERS, (msgid))

#define GET_PRM(id) (&prm_Def[(id)])

#define SERVER_SESSION_MASK  ((PRM_FOR_SESSION | PRM_FOR_SERVER) | PRM_CLIENT_SESSION)	// 0x00000904
#define SERVER_SESSION_CHCK  ((PRM_FOR_SESSION | PRM_FOR_SERVER) & ~PRM_CLIENT_SESSION)	// 0x00000104
#define PRM_SERVER_SESSION(id)  (((GET_PRM (id))->static_flag & SERVER_SESSION_MASK) == SERVER_SESSION_CHCK)

/*
 * for PRM_ID_PARALLELISM
 */
#define PRM_MAX_PARALLELISM	32	/* Limit set to 32 for flexibility; efficiency is low beyond 16. */

  typedef int (*DUP_PRM_FUNC) (void *, SYSPRM_DATATYPE, void *, SYSPRM_DATATYPE);

  typedef struct
  {
    bool is_null;
    SYSPRM_VALUE v;
  } SYSPRM_PARAM_VALUE;

  struct sysprm_param
  {
    PARAM_ID id;		/* parameter ID */
    const char *name;		/* the keyword expected */
    unsigned int static_flag;	/* bitmask flag representing status words */
    SYSPRM_DATATYPE datatype;	/* value data type */
    unsigned int dynamic_flag;	/* shared by both original and duplicated */
    const SYSPRM_PARAM_VALUE default_value;	/* default value */
    SYSPRM_PARAM_VALUE value;	/* current value */
    const SYSPRM_PARAM_VALUE upper_limit;	/* highest allowable value */
    const SYSPRM_PARAM_VALUE lower_limit;	/* lowest allowable value */
    char *force_value;		/* address of (pointer to) force value string */
    DUP_PRM_FUNC set_dup;	/* set duplicated value to original value */
    DUP_PRM_FUNC get_dup;	/* get duplicated value from original value */
  };
  typedef struct sysprm_param SYSPRM_PARAM;

  extern SYSPRM_PARAM prm_Def[];
  typedef int SYSPRM_INDIRECT_POS;
  extern SYSPRM_INDIRECT_POS prm_Def_session_idx[];

#if defined (CS_MODE)
/* when system parameters are loaded, session parameters need to be cached for
 * future clients that connect to broker
 */
  extern SESSION_PARAM *cached_session_parameters;
#if defined (MULTI_CONN_TO_A_SERVER)
  /*
   * Session parameter values of the sub-client of the current thread. NULL on the other threads (e.g., the main
   * client), which use prm_Def. It is set when the session of the sub-client is created.
   */
  extern CUB_THREAD_LOCAL SESSION_PARAM *sysprm_Sub_client_session_params;
#define PRM_SUB_CLIENT_SESSION(id) \
  (((GET_PRM (id))->static_flag & PRM_FOR_SESSION) && sysprm_Sub_client_session_params != NULL)

  extern int sysprm_set_sub_client_session_parameters (const SESSION_PARAM * session_params);
  extern void sysprm_free_sub_client_session_parameters (void);
#endif
#endif				/* CS_MODE */

  extern const char *prm_get_name (PARAM_ID prm_id);

  extern SYSPRM_VALUE *prm_get_value (PARAM_ID prm_id);

  extern void prm_set_integer_value (PARAM_ID prm_id, int value);
  extern void prm_set_float_value (PARAM_ID prm_id, float value);
  extern void prm_set_bool_value (PARAM_ID prm_id, bool value);
  extern void prm_set_string_value (PARAM_ID prm_id, char *value);
  extern void prm_set_integer_list_value (PARAM_ID prm_id, int *value);
  extern void prm_set_bigint_value (PARAM_ID prm_id, UINT64 value);

  extern bool sysprm_find_err_in_integer_list (PARAM_ID prm_id, int error_code);
  extern bool sysprm_find_fi_code_in_integer_list (PARAM_ID prm_id, int fi_code);

  extern int sysprm_load_and_init (const char *db_name, const char *conf_file, const int load_flags);
  extern int sysprm_load_and_init_client (const char *db_name, const char *conf_file);
  extern int sysprm_reload_and_init (const char *db_name, const char *conf_file);
#if defined (SERVER_MODE)
  extern int sysprm_read_ha_node_lists (const char *db_name, char *node_list, size_t node_size, char *replica_list,
					size_t replica_size);
#endif				/* SERVER_MODE */
  extern void sysprm_final (void);
  extern void sysprm_dump_parameters (FILE * fp, char pmarker, unsigned int in_flags, SYSPRM_DUMP_CONDITION if_cond,
				      unsigned int out_flags, SYSPRM_DUMP_CONDITION of_cond, bool old_style);
  extern void sysprm_set_er_log_file (const char *base_db_name);
  extern void sysprm_dump_server_parameters (FILE * fp, unsigned int in_flags, SYSPRM_DUMP_CONDITION if_cond,
					     unsigned int out_flags, SYSPRM_DUMP_CONDITION of_cond, bool old_style);
  extern SYSPRM_ERR sysprm_obtain_parameters (char *data, SYSPRM_ASSIGN_VALUE ** prm_values);
  extern SYSPRM_ERR sysprm_change_server_parameters (const SYSPRM_ASSIGN_VALUE * assignments);
  extern SYSPRM_ERR sysprm_obtain_server_parameters (SYSPRM_ASSIGN_VALUE ** prm_values_ptr);
  extern int sysprm_get_force_server_parameters (SYSPRM_ASSIGN_VALUE ** change_values);
  extern void sysprm_tune_client_parameters (void);
  extern void sysprm_free_session_parameters (SESSION_PARAM ** session_parameters);

#if !defined (CS_MODE)
#if defined (SERVER_MODE)
  extern SYSPRM_ERR sysprm_check_server_assignments (const SYSPRM_ASSIGN_VALUE * assignments, bool * need_dba);
#endif
  extern void xsysprm_change_server_parameters (const SYSPRM_ASSIGN_VALUE * assignments);
  extern void xsysprm_obtain_server_parameters (SYSPRM_ASSIGN_VALUE * prm_values);
  extern SYSPRM_ASSIGN_VALUE *xsysprm_get_force_server_parameters (void);
  extern void xsysprm_dump_server_parameters (FILE * fp, unsigned int in_flags, SYSPRM_DUMP_CONDITION if_cond,
					      unsigned int out_flags, SYSPRM_DUMP_CONDITION of_cond, bool old_style);
  extern SYSPRM_ASSIGN_VALUE *xsysprm_get_pl_context_parameters (int flag);
#endif				/* !CS_MODE */

  extern int sysprm_set_force (PARAM_ID param_id, const char *pvalue);
  extern int sysprm_set_to_default (PARAM_ID param_id, bool set_to_force);
  extern int sysprm_check_range (PARAM_ID param_id, void *value);
  extern int sysprm_get_range (PARAM_ID id, void *min, void *max);
  extern int prm_get_master_port_id (void);
  extern bool prm_get_commit_on_shutdown (void);

  extern char *sysprm_pack_session_parameters (char *ptr, SESSION_PARAM * session_parameters);
  extern int sysprm_packed_session_parameters_length (SESSION_PARAM * session_parameters, int offset);
  extern char *sysprm_unpack_session_parameters (char *ptr, SESSION_PARAM ** session_parameters_ptr);
  extern char *sysprm_pack_assign_values (char *ptr, const SYSPRM_ASSIGN_VALUE * assign_values);
  extern int sysprm_packed_assign_values_length (const SYSPRM_ASSIGN_VALUE * assign_values, int offset);
  extern char *sysprm_unpack_assign_values (char *ptr, SYSPRM_ASSIGN_VALUE ** assign_values_ptr);
  extern void sysprm_free_assign_values (SYSPRM_ASSIGN_VALUE ** assign_values_ptr);
  extern void sysprm_change_parameter_values (const SYSPRM_ASSIGN_VALUE * assignments, bool check, bool set_flag);

#if defined (SERVER_MODE)
  extern int sysprm_session_init_session_parameters (SESSION_PARAM ** session_params, int *found_session_parameters);
#endif				/* SERVER_MODE */

#if defined (CS_MODE)
  extern void sysprm_update_client_session_parameters (SESSION_PARAM * session_parameters);
#endif				/* CS_MODE */

#if !defined (SERVER_MODE)
  extern char *sysprm_print_parameters_for_qry_string (void);
  extern bool sysprm_is_in_qry_string (PARAM_ID prm_id, const char *qry_string);
  extern char *sysprm_print_parameters_for_ha_repl (void);
  extern SYSPRM_ERR sysprm_validate_change_parameters (const char *data, bool check,
						       SYSPRM_ASSIGN_VALUE ** assignments_ptr);
  extern SYSPRM_ERR sysprm_make_default_values (const char *data, char *default_val_buf, const int buf_size);
  extern int sysprm_init_intl_param (void);
#endif				/* !SERVER_MODE */

  extern int sysprm_print_assign_values (SYSPRM_ASSIGN_VALUE * prm_values, char *buffer, int length);
  extern int sysprm_set_error (SYSPRM_ERR rc, const char *data);
  extern int sysprm_get_session_parameters_count (void);
  /* in the client library only (CS_MODE); for a broker */
  extern int sysprm_get_cached_session_param_int (PARAM_ID prm_id, int default_value);

#if defined (WINDOWS)
  /* FIXME!!! Segmentation fault when using inline function on Window. Temporarily, disable inline functions on Window. */
  extern int prm_get_integer_value (PARAM_ID prm_id);
  extern bool prm_get_bool_value (PARAM_ID prm_id);
  extern float prm_get_float_value (PARAM_ID prm_id);
  extern char *prm_get_string_value (PARAM_ID prm_id);
  extern int *prm_get_integer_list_value (PARAM_ID prm_id);
  extern UINT64 prm_get_bigint_value (PARAM_ID prm_id);
#else				/* window */
  STATIC_INLINE int prm_get_integer_value (PARAM_ID prm_id) __attribute__ ((ALWAYS_INLINE));
  STATIC_INLINE bool prm_get_bool_value (PARAM_ID prm_id) __attribute__ ((ALWAYS_INLINE));
  STATIC_INLINE float prm_get_float_value (PARAM_ID prm_id) __attribute__ ((ALWAYS_INLINE));
  STATIC_INLINE char *prm_get_string_value (PARAM_ID prm_id) __attribute__ ((ALWAYS_INLINE));
  STATIC_INLINE int *prm_get_integer_list_value (PARAM_ID prm_id) __attribute__ ((ALWAYS_INLINE));
  STATIC_INLINE UINT64 prm_get_bigint_value (PARAM_ID prm_id) __attribute__ ((ALWAYS_INLINE));

/*
 * prm_get_integer_value () - get the value of a parameter of type integer
 *
 * return      : value
 * prm_id (in) : parameter id
 *
 * NOTE: keywords are stored as integers
 */
  STATIC_INLINE int prm_get_integer_value (PARAM_ID prm_id)
  {
    assert (prm_id <= PRM_LAST_ID);
    assert (PRM_IS_INTEGER (GET_PRM (prm_id)) || PRM_IS_KEYWORD (GET_PRM (prm_id)));

#if defined (SERVER_MODE)
    if (PRM_SERVER_SESSION (prm_id))
      {
	return PRM_GET_INT_P (prm_get_value (prm_id));
      }
#endif
#if defined (CS_MODE) && defined (MULTI_CONN_TO_A_SERVER)
    if (PRM_SUB_CLIENT_SESSION (prm_id))
      {
	return PRM_GET_INT_P (prm_get_value (prm_id));
      }
#endif
    return PRM_GET_INT (GET_PRM (prm_id)->value);
  }

/*
 * prm_get_bool_value () - get the value of a parameter of type bool
 *
 * return      : value
 * prm_id (in) : parameter id
 */
  STATIC_INLINE bool prm_get_bool_value (PARAM_ID prm_id)
  {
    assert (prm_id <= PRM_LAST_ID);
    assert (PRM_IS_BOOLEAN (GET_PRM (prm_id)));

#if defined (SERVER_MODE)
    if (PRM_SERVER_SESSION (prm_id))
      {
	return PRM_GET_BOOL_P (prm_get_value (prm_id));
      }
#endif
#if defined (CS_MODE) && defined (MULTI_CONN_TO_A_SERVER)
    if (PRM_SUB_CLIENT_SESSION (prm_id))
      {
	return PRM_GET_BOOL_P (prm_get_value (prm_id));
      }
#endif
    return PRM_GET_BOOL (GET_PRM (prm_id)->value);
  }

/*
 * prm_get_float_value () - get the value of a parameter of type float
 *
 * return      : value
 * prm_id (in) : parameter id
 */
  STATIC_INLINE float prm_get_float_value (PARAM_ID prm_id)
  {
    assert (prm_id <= PRM_LAST_ID);
    assert (PRM_IS_FLOAT (GET_PRM (prm_id)));

#if defined (SERVER_MODE)
    if (PRM_SERVER_SESSION (prm_id))
      {
	return PRM_GET_FLOAT_P (prm_get_value (prm_id));
      }
#endif
#if defined (CS_MODE) && defined (MULTI_CONN_TO_A_SERVER)
    if (PRM_SUB_CLIENT_SESSION (prm_id))
      {
	return PRM_GET_FLOAT_P (prm_get_value (prm_id));
      }
#endif
    return PRM_GET_FLOAT (GET_PRM (prm_id)->value);
  }

/*
 * prm_get_string_value () - get the value of a parameter of type string
 *
 * return      : value
 * prm_id (in) : parameter id
 */
  STATIC_INLINE char *prm_get_string_value (PARAM_ID prm_id)
  {
    assert (prm_id <= PRM_LAST_ID);
    assert (PRM_IS_STRING (GET_PRM (prm_id)));

#if defined (SERVER_MODE)
    if (PRM_SERVER_SESSION (prm_id))
      {
	return PRM_GET_STRING_P (prm_get_value (prm_id));
      }
#endif
#if defined (CS_MODE) && defined (MULTI_CONN_TO_A_SERVER)
    if (PRM_SUB_CLIENT_SESSION (prm_id))
      {
	return PRM_GET_STRING_P (prm_get_value (prm_id));
      }
#endif
    return PRM_GET_STRING (GET_PRM (prm_id)->value);
  }

/*
 * prm_get_integer_list_value () - get the value of a parameter of type
 *				   integer list
 *
 * return      : value
 * prm_id (in) : parameter id
 */
  STATIC_INLINE int *prm_get_integer_list_value (PARAM_ID prm_id)
  {
    assert (prm_id <= PRM_LAST_ID);
    assert (PRM_IS_INTEGER_LIST (GET_PRM (prm_id)));

#if defined (SERVER_MODE)
    if (PRM_SERVER_SESSION (prm_id))
      {
	return PRM_GET_INTEGER_LIST_P (prm_get_value (prm_id));
      }
#endif
#if defined (CS_MODE) && defined (MULTI_CONN_TO_A_SERVER)
    if (PRM_SUB_CLIENT_SESSION (prm_id))
      {
	return PRM_GET_INTEGER_LIST_P (prm_get_value (prm_id));
      }
#endif
    return PRM_GET_INTEGER_LIST (GET_PRM (prm_id)->value);
  }

/*
 * prm_get_bigint_value () - get the value of a parameter of type size
 *
 * return      : value
 * prm_id (in) : parameter id
 */
  STATIC_INLINE UINT64 prm_get_bigint_value (PARAM_ID prm_id)
  {
    assert (prm_id <= PRM_LAST_ID);
    assert (PRM_IS_BIGINT (GET_PRM (prm_id)));

#if defined (SERVER_MODE)
    if (PRM_SERVER_SESSION (prm_id))
      {
	return PRM_GET_BIGINT_P (prm_get_value (prm_id));
      }
#endif
#if defined (CS_MODE) && defined (MULTI_CONN_TO_A_SERVER)
    if (PRM_SUB_CLIENT_SESSION (prm_id))
      {
	return PRM_GET_BIGINT_P (prm_get_value (prm_id));
      }
#endif
    return PRM_GET_BIGINT (GET_PRM (prm_id)->value);
  }

#endif /* window */

#ifdef __cplusplus
}
#endif



#endif /* _SYSTEM_PARAMETER_H_ */
