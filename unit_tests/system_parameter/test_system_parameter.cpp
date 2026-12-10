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
 * test_system_parameter.cpp - the messages that carry system parameters between a client and the server, and the
 *			       server check of a request to change them
 *
 * - a request is built as a client builds it (sysprm_pack_assign_values) or by hand, as a client that skips its own
 *   checks could send it, and is read back with sysprm_unpack_assign_values, as sprm_server_change_parameters does
 * - sysprm_check_server_assignments must refuse what the client refuses: a parameter that cannot be changed on-line,
 *   a value out of the limits, a float value that is not finite. It must ask for a DBA group member for a parameter
 *   that is not a session parameter of the client
 * - an assignment or a session parameter whose name or datatype this side does not have is skipped, and what follows
 *   it is read; a session parameter the peer does not send takes the value of fill_from, or of prm_Def without it
 * - the parameter table is loaded from an empty cubrid.conf, so it has its default values; no database is needed
 */

#include "catch2/catch.hpp"

#include "config.h"
#include "error_manager.h"
#include "object_representation.h"
#include "system_parameter.h"
#include "thread_manager.hpp"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <limits>
#include <string>
#include <vector>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

namespace
{
  /*
   * what a server has before it reads a request, set up once for the run: the error manager, an entry of this
   * thread with its error context, where an unpack that fails sets its error, and the parameters loaded by
   * sysprm_load_and_init (), which also numbers the session parameters from an empty cubrid.conf. A new directory
   * holds that file and the error log. In SERVER_MODE er_init () uses the error context of the thread entry, so the
   * thread entry comes first
   */
  class test_environment
  {
    public:
      test_environment ()
      {
	THREAD_ENTRY *thread_p = NULL;

	/* a CUBRID process needs $CUBRID; without an installed one, the new directory stands for it */
	if (mkdtemp (m_root) == NULL || setenv ("CUBRID", m_root, 0) != 0)
	  {
	    perror ("test_system_parameter: $CUBRID");
	    abort ();
	  }
	m_conf = std::string (m_root) + "/cubrid.conf";
	m_log = std::string (m_root) + "/test_system_parameter.err";
	if (!std::ofstream (m_conf))
	  {
	    perror ("test_system_parameter: cubrid.conf");
	    abort ();
	  }
	cubthread::initialize (thread_p);
	/* without the message catalogs of an installed $CUBRID, er_init () returns an error, but the error manager
	 * still sets errors with its built-in messages, which is all a failed unpack needs */
	(void) er_init (m_log.c_str (), ER_NEVER_EXIT);
	/* with a database name, the message catalogs are not opened */
	if (sysprm_load_and_init ("test_system_parameter", m_conf.c_str (), SYSPRM_LOAD_ALL) != NO_ERROR)
	  {
	    fprintf (stderr, "test_system_parameter: sysprm_load_and_init failed\n");
	    abort ();
	  }
      }

      ~test_environment ()
      {
	(void) remove (m_conf.c_str ());
	(void) remove (m_log.c_str ());
	(void) rmdir (m_root);
      }

    private:
      char m_root[sizeof ("/tmp/test_system_parameter_XXXXXX")] = "/tmp/test_system_parameter_XXXXXX";
      std::string m_conf;
      std::string m_log;
  };

  test_environment environment;

  /* pack one change as a client does, then unpack it as the server does */
  SYSPRM_ERR
  check_one (PARAM_ID prm_id, const SYSPRM_VALUE &value, bool *need_dba)
  {
    SYSPRM_ASSIGN_VALUE assign;
    SYSPRM_ASSIGN_VALUE *unpacked = NULL;
    SYSPRM_ERR rc;

    assign.prm_id = prm_id;
    assign.value = value;
    assign.next = NULL;

    std::vector<char> buf (sysprm_packed_assign_values_length (&assign, 0) + MAX_ALIGNMENT);
    char *start = PTR_ALIGN (buf.data (), MAX_ALIGNMENT);

    (void) sysprm_pack_assign_values (start, &assign);
    REQUIRE (sysprm_unpack_assign_values (start, &unpacked, NULL) != NULL);
    REQUIRE (unpacked != NULL);

    rc = sysprm_check_server_assignments (unpacked, need_dba);
    sysprm_free_assign_values (&unpacked);
    return rc;
  }

  SYSPRM_VALUE
  int_value (int i)
  {
    SYSPRM_VALUE v;
    v.i = i;
    return v;
  }

  SYSPRM_VALUE
  float_value (float f)
  {
    SYSPRM_VALUE v;
    v.f = f;
    return v;
  }

  /* the session parameters as prm_Def has them: a message that sends none, unpacked */
  SESSION_PARAM *
  session_parameters_of_prm_def ()
  {
    alignas (MAX_ALIGNMENT) char buf[OR_INT_SIZE];
    SESSION_PARAM *params = NULL;

    (void) or_pack_int (buf, 0);	/* count */
    REQUIRE (sysprm_unpack_session_parameters (buf, NULL, &params) == buf + OR_INT_SIZE);
    REQUIRE (params != NULL);
    return params;
  }

  SESSION_PARAM &
  session_entry (SESSION_PARAM *params, PARAM_ID prm_id)
  {
    REQUIRE (prm_Def_session_idx[prm_id] >= 0);
    return params[prm_Def_session_idx[prm_id]];
  }

  void
  set_string (SESSION_PARAM &param, const char *str)
  {
    free (param.value.str);
    param.value.str = strdup (str);
    param.flag |= PRM_ALLOCATED;
  }

  /* the same parameter and value; a string or an integer list is compared by its content */
  bool
  same_session_entry (const SESSION_PARAM &a, const SESSION_PARAM &b)
  {
    if (a.prm_id != b.prm_id || a.flag != b.flag || a.datatype != b.datatype)
      {
	return false;
      }

    switch (a.datatype)
      {
      case PRM_STRING:
	if (a.value.str == NULL || b.value.str == NULL)
	  {
	    return a.value.str == b.value.str;
	  }
	return strcmp (a.value.str, b.value.str) == 0;
      case PRM_INTEGER_LIST:
	if (a.value.integer_list == NULL || b.value.integer_list == NULL)
	  {
	    return a.value.integer_list == b.value.integer_list;
	  }
	return std::equal (a.value.integer_list, a.value.integer_list + a.value.integer_list[0] + 1,
			   b.value.integer_list);
      case PRM_FLOAT:
	return a.value.f == b.value.f;
      case PRM_BOOLEAN:
	return a.value.b == b.value.b;
      case PRM_BIGINT:
	return a.value.bi == b.value.bi;
      default:
	return a.value.i == b.value.i;
      }
  }
}

TEST_CASE ("a server parameter in its limits is accepted and needs a DBA group member", "[sysprm]")
{
  bool need_dba = false;

  /* data_buffer_neighbor_flush_pages: user change, server only, [0, 32] */
  REQUIRE (check_one (PRM_ID_PB_NEIGHBOR_FLUSH_PAGES, int_value (16), &need_dba) == PRM_ERR_NO_ERROR);
  REQUIRE (need_dba);
}

TEST_CASE ("a session parameter of the client does not need a DBA group member", "[sysprm]")
{
  bool need_dba = true;

  /* lock_timeout: client and session; the stored unit is seconds, -1 is infinite */
  REQUIRE (check_one (PRM_ID_LK_TIMEOUT, int_value (5000), &need_dba) == PRM_ERR_NO_ERROR);
  REQUIRE_FALSE (need_dba);
}

TEST_CASE ("a value out of the limits is refused", "[sysprm]")
{
  bool need_dba = false;

  REQUIRE (check_one (PRM_ID_PB_NEIGHBOR_FLUSH_PAGES, int_value (33), &need_dba) == PRM_ERR_BAD_RANGE);
  REQUIRE (check_one (PRM_ID_PB_NEIGHBOR_FLUSH_PAGES, int_value (-1), &need_dba) == PRM_ERR_BAD_RANGE);
  REQUIRE (check_one (PRM_ID_LK_TIMEOUT, int_value (-2), &need_dba) == PRM_ERR_BAD_RANGE);
  /* unfill_factor: [0.0, 0.3] */
  REQUIRE (check_one (PRM_ID_HF_UNFILL_FACTOR, float_value (0.5f), &need_dba) == PRM_ERR_BAD_RANGE);
}

TEST_CASE ("a time value given by the client parser that does not fit in int is refused", "[sysprm]")
{
  /* the client parser gives a time value as INT64 milliseconds; it must not be cut to the lower 32 bits */
  INT64 msec;

  /* log_trace_flush_time: stored in milliseconds without conversion */
  msec = 4294967396LL;		/* 2^32 + 100 */
  REQUIRE (sysprm_check_range (PRM_ID_LOG_TRACE_FLUSH_TIME_MSECS, &msec) == PRM_ERR_BAD_VALUE);
  msec = 100;
  REQUIRE (sysprm_check_range (PRM_ID_LOG_TRACE_FLUSH_TIME_MSECS, &msec) == PRM_ERR_NO_ERROR);

  /* lock_timeout: a negative value is stored as it is */
  msec = -4294967297LL;		/* -(2^32 + 1) */
  REQUIRE (sysprm_check_range (PRM_ID_LK_TIMEOUT, &msec) == PRM_ERR_BAD_VALUE);
  msec = -1;
  REQUIRE (sysprm_check_range (PRM_ID_LK_TIMEOUT, &msec) == PRM_ERR_NO_ERROR);
}

TEST_CASE ("a float value that is not finite is refused", "[sysprm]")
{
  bool need_dba = false;

  REQUIRE (check_one (PRM_ID_HF_UNFILL_FACTOR, float_value (std::numeric_limits<float>::quiet_NaN ()), &need_dba)
	   == PRM_ERR_BAD_VALUE);
  REQUIRE (check_one (PRM_ID_HF_UNFILL_FACTOR, float_value (std::numeric_limits<float>::infinity ()), &need_dba)
	   == PRM_ERR_BAD_VALUE);
  REQUIRE (check_one (PRM_ID_HF_UNFILL_FACTOR, float_value (0.2f), &need_dba) == PRM_ERR_NO_ERROR);
}

TEST_CASE ("a parameter that cannot be changed on-line is refused", "[sysprm]")
{
  bool need_dba = false;

  /* data_buffer_size (deprecated name of the buffer count) is not PRM_USER_CHANGE */
  REQUIRE (check_one (PRM_ID_PB_NBUFFERS, int_value (1024), &need_dba) == PRM_ERR_CANNOT_CHANGE);
}

TEST_CASE ("an assignment whose name or datatype this side does not have is skipped, and the next one is read",
	   "[sysprm]")
{
  const char *unknown_value = "a string value";
  std::vector<char> buf (OR_INT_SIZE							/* count */
			 + or_packed_string_length ("no_such_parameter", NULL) + OR_INT_SIZE	/* name, datatype */
			 + or_packed_string_length (unknown_value, NULL)			/* value */
			 + 2 * (or_packed_string_length ("lock_timeout", NULL) + OR_INT_SIZE + OR_INT_SIZE)
			 + MAX_ALIGNMENT);
  char *start = PTR_ALIGN (buf.data (), MAX_ALIGNMENT);
  SYSPRM_ASSIGN_VALUE *unpacked = NULL;
  int skipped_count = -1;
  char *ptr = start;

  ptr = or_pack_int (ptr, 3);				/* count */
  ptr = or_pack_string (ptr, "no_such_parameter");	/* name */
  ptr = or_pack_int (ptr, PRM_STRING);		/* datatype */
  ptr = or_pack_string (ptr, unknown_value);		/* value, which the unpack copies and frees */
  ptr = or_pack_string (ptr, "lock_timeout");		/* a PRM_INTEGER */
  ptr = or_pack_int (ptr, PRM_BOOLEAN);
  ptr = or_pack_int (ptr, 1);
  ptr = or_pack_string (ptr, "lock_timeout");
  ptr = or_pack_int (ptr, PRM_INTEGER);
  ptr = or_pack_int (ptr, 7);

  REQUIRE (sysprm_unpack_assign_values (start, &unpacked, &skipped_count) == ptr);
  REQUIRE (skipped_count == 2);
  REQUIRE (unpacked != NULL);
  REQUIRE (unpacked->prm_id == PRM_ID_LK_TIMEOUT);
  REQUIRE (unpacked->value.i == 7);
  REQUIRE (unpacked->next == NULL);
  sysprm_free_assign_values (&unpacked);
}

TEST_CASE ("an assignment of a datatype this side does not know fails the unpack", "[sysprm]")
{
  const int unknown_datatype = 99;
  std::vector<char> buf (OR_INT_SIZE							/* count */
			 + or_packed_string_length ("lock_timeout", NULL) + OR_INT_SIZE		/* name, datatype */
			 + OR_INT_SIZE								/* value */
			 + MAX_ALIGNMENT);
  char *start = PTR_ALIGN (buf.data (), MAX_ALIGNMENT);
  SYSPRM_ASSIGN_VALUE *unpacked = NULL;
  char *ptr = start;

  ptr = or_pack_int (ptr, 1);
  ptr = or_pack_string (ptr, "lock_timeout");
  ptr = or_pack_int (ptr, unknown_datatype);
  ptr = or_pack_int (ptr, 7);

  er_clear ();
  REQUIRE (sysprm_unpack_assign_values (start, &unpacked, NULL) == NULL);
  REQUIRE (unpacked == NULL);
  REQUIRE (er_errid () == ER_NET_DATASIZE_MISMATCH);
}

TEST_CASE ("an integer list longer than the parser allows is not unpacked", "[sysprm]")
{
  /* call_stack_dump_activation_list is an integer list; a client parser keeps at most 1023 values */
  const char *name = "call_stack_dump_activation_list";
  std::vector<char> area (OR_INT_SIZE					/* count */
			  + or_packed_string_length (name, NULL) + OR_INT_SIZE	/* name, datatype */
			  + OR_INT_SIZE * (1 + 1024)				/* list count, values */
			  + MAX_ALIGNMENT);
  char *buf = PTR_ALIGN (area.data (), MAX_ALIGNMENT);
  SYSPRM_ASSIGN_VALUE *unpacked = NULL;
  char *ptr = buf;

  ptr = or_pack_int (ptr, 1);		/* count */
  ptr = or_pack_string (ptr, name);	/* name */
  ptr = or_pack_int (ptr, PRM_INTEGER_LIST);	/* datatype */
  ptr = or_pack_int (ptr, 1024);	/* list count */
  for (int i = 0; i < 1024; i++)
    {
      ptr = or_pack_int (ptr, -1);
    }

  REQUIRE (sysprm_unpack_assign_values (buf, &unpacked, NULL) == NULL);
  REQUIRE (unpacked == NULL);

  /* 1023 values are unpacked */
  ptr = buf;
  ptr = or_pack_int (ptr, 1);
  ptr = or_pack_string (ptr, name);
  ptr = or_pack_int (ptr, PRM_INTEGER_LIST);
  ptr = or_pack_int (ptr, 1023);

  REQUIRE (sysprm_unpack_assign_values (buf, &unpacked, NULL) != NULL);
  REQUIRE (unpacked != NULL);
  REQUIRE (unpacked->prm_id == PRM_ID_CALL_STACK_DUMP_ACTIVATION);
  sysprm_free_assign_values (&unpacked);
}

TEST_CASE ("the session parameters are unpacked as they were packed, at an offset of either alignment", "[sysprm]")
{
  SESSION_PARAM *sent = session_parameters_of_prm_def ();

  /* values that are not the defaults, of the datatypes packed in different ways */
  session_entry (sent, PRM_ID_LK_TIMEOUT).value.i = 7;
  session_entry (sent, PRM_ID_STRING_MAX_SIZE_BYTES).value.bi = 4096;
  set_string (session_entry (sent, PRM_ID_TIMEZONE), "Asia/Seoul");

  /* a PRM_BIGINT value is aligned in the message, so the packed length depends on where the parameters start */
  const int offsets[] = { 0, OR_INT_SIZE };

  for (int offset : offsets)
    {
      const int length = sysprm_packed_session_parameters_length (sent, offset);
      std::vector<char> buf (MAX_ALIGNMENT + offset + length);
      char *start = PTR_ALIGN (buf.data (), MAX_ALIGNMENT) + offset;
      SESSION_PARAM *received = NULL;

      REQUIRE (sysprm_pack_session_parameters (start, sent) == start + length);
      REQUIRE (sysprm_unpack_session_parameters (start, NULL, &received) == start + length);
      for (int i = 0; i < sysprm_get_session_parameters_count (); i++)
	{
	  REQUIRE (same_session_entry (received[i], sent[i]));
	}
      sysprm_free_session_parameters (&received);
    }

  sysprm_free_session_parameters (&sent);
}

TEST_CASE ("a session parameter this side cannot take is skipped, and the ones after it are read", "[sysprm]")
{
  const char *unknown_value = "a string value";
  const UINT64 bigint_value = 4096;
  const bool bool_kept = GET_PRM (PRM_ID_NO_BACKSLASH_ESCAPES)->value.v.b;
  std::vector<char> buf (OR_INT_SIZE								/* count */
			 + 5 * (OR_INT_SIZE + OR_INT_SIZE)					/* flag, datatype */
			 + or_packed_string_length ("no_such_parameter", NULL)
			 + or_packed_string_length ("string_max_size_bytes", NULL)
			 + or_packed_string_length ("data_buffer_neighbor_flush_pages", NULL)
			 + or_packed_string_length ("no_backslash_escapes", NULL)
			 + or_packed_string_length ("lock_timeout", NULL)				/* names */
			 + or_packed_string_length (unknown_value, NULL)
			 + (MAX_ALIGNMENT - OR_INT_SIZE) + OR_INT64_SIZE + 3 * OR_INT_SIZE	/* values */
			 + MAX_ALIGNMENT);
  char *start = PTR_ALIGN (buf.data (), MAX_ALIGNMENT);
  SESSION_PARAM *received = NULL;
  char *ptr = start;

  /* data_buffer_neighbor_flush_pages is a server parameter, not a session parameter */
  REQUIRE (prm_Def_session_idx[PRM_ID_PB_NEIGHBOR_FLUSH_PAGES] < 0);

  ptr = or_pack_int (ptr, 5);					/* count */

  ptr = or_pack_int (ptr, 0);					/* flag */
  ptr = or_pack_string (ptr, "no_such_parameter");		/* name */
  ptr = or_pack_int (ptr, PRM_STRING);			/* datatype */
  ptr = or_pack_string (ptr, unknown_value);			/* value, which the unpack copies and frees */

  ptr = or_pack_int (ptr, 0);
  ptr = or_pack_string (ptr, "string_max_size_bytes");
  ptr = or_pack_int (ptr, PRM_BIGINT);
  REQUIRE ((ptr - start) % MAX_ALIGNMENT != 0);		/* the value is packed after a padding */
  ptr = or_pack_int64 (ptr, (INT64) bigint_value);

  ptr = or_pack_int (ptr, 0);
  ptr = or_pack_string (ptr, "data_buffer_neighbor_flush_pages");
  ptr = or_pack_int (ptr, PRM_INTEGER);
  ptr = or_pack_int (ptr, 16);

  ptr = or_pack_int (ptr, 0);
  ptr = or_pack_string (ptr, "no_backslash_escapes");	/* a PRM_BOOLEAN */
  ptr = or_pack_int (ptr, PRM_INTEGER);
  ptr = or_pack_int (ptr, !bool_kept);

  ptr = or_pack_int (ptr, 0);
  ptr = or_pack_string (ptr, "lock_timeout");
  ptr = or_pack_int (ptr, PRM_INTEGER);
  ptr = or_pack_int (ptr, 7);

  REQUIRE (sysprm_unpack_session_parameters (start, NULL, &received) == ptr);
  REQUIRE (session_entry (received, PRM_ID_STRING_MAX_SIZE_BYTES).value.bi == bigint_value);
  REQUIRE (session_entry (received, PRM_ID_NO_BACKSLASH_ESCAPES).value.b == bool_kept);
  REQUIRE (session_entry (received, PRM_ID_LK_TIMEOUT).value.i == 7);
  sysprm_free_session_parameters (&received);
}

TEST_CASE ("a session parameter the peer does not send is copied from fill_from, or from prm_Def without it",
	   "[sysprm]")
{
  std::vector<char> buf (OR_INT_SIZE								/* count */
			 + OR_INT_SIZE + or_packed_string_length ("lock_timeout", NULL)		/* flag, name */
			 + OR_INT_SIZE + OR_INT_SIZE						/* datatype, value */
			 + MAX_ALIGNMENT);
  char *start = PTR_ALIGN (buf.data (), MAX_ALIGNMENT);
  SESSION_PARAM *fill_from, *from_fill_from = NULL, *from_prm_def = NULL;
  char *ptr = start;

  /* timezone, which the message does not carry, has another value in prm_Def and in fill_from */
  prm_set_string_value (PRM_ID_TIMEZONE, strdup ("UTC"));
  fill_from = session_parameters_of_prm_def ();
  set_string (session_entry (fill_from, PRM_ID_TIMEZONE), "Asia/Seoul");

  ptr = or_pack_int (ptr, 1);				/* count */
  ptr = or_pack_int (ptr, 0);				/* flag */
  ptr = or_pack_string (ptr, "lock_timeout");		/* name */
  ptr = or_pack_int (ptr, PRM_INTEGER);		/* datatype */
  ptr = or_pack_int (ptr, 7);				/* value */

  REQUIRE (sysprm_unpack_session_parameters (start, fill_from, &from_fill_from) == ptr);
  REQUIRE (session_entry (from_fill_from, PRM_ID_LK_TIMEOUT).value.i == 7);
  REQUIRE (strcmp (session_entry (from_fill_from, PRM_ID_TIMEZONE).value.str, "Asia/Seoul") == 0);
  REQUIRE (session_entry (from_fill_from, PRM_ID_TIMEZONE).value.str
	   != session_entry (fill_from, PRM_ID_TIMEZONE).value.str);

  REQUIRE (sysprm_unpack_session_parameters (start, NULL, &from_prm_def) == ptr);
  REQUIRE (session_entry (from_prm_def, PRM_ID_LK_TIMEOUT).value.i == 7);
  REQUIRE (strcmp (session_entry (from_prm_def, PRM_ID_TIMEZONE).value.str, "UTC") == 0);
  REQUIRE (session_entry (from_prm_def, PRM_ID_TIMEZONE).value.str != GET_PRM (PRM_ID_TIMEZONE)->value.v.str);

  sysprm_free_session_parameters (&from_prm_def);
  sysprm_free_session_parameters (&from_fill_from);
  sysprm_free_session_parameters (&fill_from);
}
