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
 * load_sa_loader.cpp - Database loader (Optimized version)
 */

#include "config.h"

#include <assert.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <fstream>
#include <new>
#include <signal.h>
#include <string>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>
#if defined (WINDOWS)
#include <io.h>
#else
#include <unistd.h>
#endif /* !WINDOWS */

#include "authenticate.h"
#include "db.h"
#include "db_client_type.hpp"
#include "db_json.hpp"
#include "dbi.h"
#include "dbtype.h"
#include "elo.h"
#include "environment_variable.h"
#include "execute_schema.h"
#include "heap_file.h"
#include "intl_support.h"
#include "language_support.h"
#include "load_class_registry.hpp"
#include "load_db_value_converter.hpp"
#include "load_driver.hpp"
#include "load_error_handler.hpp"
#include "load_object.h"
#include "load_object_table.h"
#include "load_sa_loader.hpp"
#include "load_scanner.hpp"
#include "locator_cl.h"
#include "memory_alloc.h"
#include "message_catalog.h"
#include "network.h"
#include "object_accessor.h"
#include "object_primitive.h"
#include "object_representation.h"
#include "porting.h"
#include "schema_manager.h"
#include "set_object.h"
#include "system_parameter.h"
#include "thread_manager.hpp"
#include "transaction_cl.h"
#include "trigger_manager.h"
#include "utility.h"
#include "work_space.h"
#include "schema_system_catalog_constants.h"

#include <algorithm>
#include <string>

#if !defined(SA_MODE)
#error Does not belong to SA_MODE
#endif

using namespace cubload;

const std::size_t LDR_MAX_ARGS = 32;

static bool ldr_internal_lob_sidecar_loaded = false;
static bool ldr_internal_lob_sidecar_available = false;
static internal_lob_sidecar_map ldr_internal_lob_sidecar;

/* filter out ignorable errid */
#define FILTER_OUT_ERR_INTERNAL(err, expr)                              \
  ( err = ((expr) == NO_ERROR ? NO_ERROR : er_filter_errid(false)) )

/*
 * ENSURE_ERR_SET - make a bare error code speak
 *
 * A converter that returns a code without er_set () leaves er_errid () empty, and the
 * filter reads er_errid (), not the code it was handed: er_filter_errid () answers
 * NO_ERROR for an empty one, so the failure is taken for an error the control file
 * ignores - the row is skipped, nothing is written against it and nothing counts it,
 * and the load ends a success. Say something instead, so a converter that forgets
 * fails loudly rather than silently.
 *
 * Use this where a converter has just returned and nothing has filtered yet. It does
 * not belong in CHECK_ERR (): er_filter_errid () clears the errid of an error it does
 * ignore, so a code that has already passed one filter - ldr_convert_value () runs its
 * own - arrives bare for a good reason, and asking again there would call an ignored
 * error an unreported one. An error of a stopped load can be bare too, see CHECK_ERR ().
 */
#define ENSURE_ERR_SET(inner_err)                                       \
  do {                                                                  \
    if ((inner_err) != NO_ERROR && er_errid () == NO_ERROR              \
        && !ldr_Driver->is_stopped ()) {                                \
      assert (false);                                                   \
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);   \
    }                                                                   \
  } while (0)

/*
 * CHECK_ERR says the error and leaves, unless --error-control-file ignores it. Once the load
 * is stopped it only leaves: the transaction is over, what there was to say has been said, and
 * the context may be gone, so an ignored error must not let the caller go on either.
 */
#define CHECK_ERR(err, expr)                                            \
  do {                                                                  \
    int inner_err = (expr);                                             \
    if (inner_err != NO_ERROR && ldr_Driver->is_stopped ()) {           \
      err = inner_err;                                                  \
      goto error_exit;                                                  \
    }                                                                   \
    if (FILTER_OUT_ERR_INTERNAL(err, inner_err) != NO_ERROR) {          \
      display_error(0);                                                 \
      goto error_exit;                                                  \
    }                                                                   \
    if (inner_err != NO_ERROR && err == NO_ERROR ) {                    \
      skip_current_instance = true;                                     \
    }                                                                   \
  } while (0)

/*
 * CHECK_ERR_QUIET is CHECK_ERR without the message. A value that cannot be converted
 * passes through several layers on its way out, and each CHECK_ERR () on that way
 * prints the same sentence again - the engine's message carries no layer of its own,
 * so the repeats are byte for byte identical and tell the reader nothing. The layer
 * that answers for a row - ldr_act_attr (), ldr_act_meth () - says it once; the ones
 * in between hand the error up with this.
 */
#define CHECK_ERR_QUIET(err, expr)                                      \
  do {                                                                  \
    int inner_err = (expr);                                             \
    if (FILTER_OUT_ERR_INTERNAL(err, inner_err) != NO_ERROR) {          \
      goto error_exit;                                                  \
    }                                                                   \
    if (inner_err != NO_ERROR && err == NO_ERROR ) {                    \
      skip_current_instance = true;                                     \
    }                                                                   \
  } while (0)

/*
 * CHECK_PARSE_ERR names the token and the attribute it was going into - which the
 * engine's own message does not - and then says that message too. It is for a caller
 * that answers for the row, where nothing above will print it.
 */
#define CHECK_PARSE_ERR(err, expr, cont, type, str)                     \
  do {                                                                  \
    int inner_err = (expr);                                             \
    ENSURE_ERR_SET (inner_err);                                         \
    if (FILTER_OUT_ERR_INTERNAL(err, inner_err) != NO_ERROR) {          \
      parse_error(cont, type, str);                                     \
      display_error(0);                                                 \
      goto error_exit;                                                  \
    }                                                                   \
    if (inner_err != NO_ERROR && err == NO_ERROR) {                     \
      skip_current_instance = true;                                     \
    }                                                                   \
  } while (0)

/*
 * CHECK_PARSE_ERR_QUIET leaves the engine's message out, for the reason CHECK_ERR_QUIET
 * does: the element converters are an inner layer, and the layer that answers for the
 * row - ldr_act_elem (), ldr_act_meth (), ldr_act_class_attr () - wraps them in
 * CHECK_ERR () and says it there. Naming the token is this layer's own contribution
 * and stays, so a refused element reads as one informative line and then the engine's,
 * the way an attribute's conversion already does.
 */
#define CHECK_PARSE_ERR_QUIET(err, expr, cont, type, str)               \
  do {                                                                  \
    int inner_err = (expr);                                             \
    ENSURE_ERR_SET (inner_err);                                         \
    if (FILTER_OUT_ERR_INTERNAL(err, inner_err) != NO_ERROR) {          \
      parse_error(cont, type, str);                                     \
      goto error_exit;                                                  \
    }                                                                   \
    if (inner_err != NO_ERROR && err == NO_ERROR) {                     \
      skip_current_instance = true;                                     \
    }                                                                   \
  } while (0)

/*
 * CHECK_COMMIT commits. A lack of memory rolls the transaction back, all rows since the last commit
 * with it, so --error-control-file, which skips one row for an error, cannot ignore it.
 */
#define CHECK_COMMIT(err)                                               \
  do {                                                                  \
    if ((err = db_commit_transaction ()) == ER_OUT_OF_VIRTUAL_MEMORY) { \
      display_error(0);                                                 \
      goto error_exit;                                                  \
    }                                                                   \
    CHECK_ERR (err, err);                                               \
  } while (0)

#define CHECK_PTR(err, expr)                                            \
  do {                                                                  \
    if ((expr) == NULL) {                                               \
      display_error(0);                                                 \
      if (err == NO_ERROR) {                                            \
        if ((err = er_errid()) == NO_ERROR) { /* need to set errid */   \
          err = ER_GENERIC_ERROR;                                       \
          er_set(ER_ERROR_SEVERITY, ARG_FILE_LINE, err, 0);             \
        }                                                               \
      }                                                                 \
      goto error_exit;                                                  \
    }                                                                   \
  } while (0)

#define CHECK_CONTEXT_VALIDITY(context, expr)                           \
  do {                                                                  \
    if ((expr)) {                                                       \
      ldr_increment_err_count (context, 1);                             \
      context->valid = false;                                           \
    }                                                                   \
  } while (0)

#define RETURN_IF_NOT_VALID(context)                                    \
  do {                                                                  \
    if (!context->valid) return;                                        \
  } while (0)

#define RETURN_IF_NOT_VALID_WITH(context, ret)                          \
  do {                                                                  \
    if (!context->valid) return (ret);                                  \
  } while (0)

#define CHECK_VALIDATION_ONLY(context)                                  \
  do {                                                                  \
    if (context->validation_only) goto error_exit;                      \
  } while (0)

/*
 * The slot next_attr points at has no attribute descriptor when it is a
 * CONSTRUCTOR argument - ldr_act_add_attr () leaves att NULL there, because an
 * argument carries no domain of its own. Answer NULL rather than reading through
 * it; every caller reachable from an argument already handles a NULL domain,
 * which is also what "no domain was specified" has always meant here.
 */
#define GET_DOMAIN(context, domain)                                       \
	    do {                                                          \
	      if (context->collection == NULL && context->valid)          \
	        domain = (context->attrs[context->next_attr].att != NULL) \
	                 ? context->attrs[context->next_attr].att->domain \
	                 : NULL;                                          \
	      else                                                        \
	        domain = context->set_domain;                             \
	     } while (0)

#define  CHECK_SKIP()                        \
         do {                                \
           if (skip_current_class == true) { \
             return;                         \
           }                                 \
         } while (0)

#define  CHECK_SKIP_WITH(ret)                \
         do {                                \
           if (skip_current_class == true) { \
             return (ret);                   \
           }                                 \
         } while (0)

typedef struct ldr_context LDR_CONTEXT;

typedef void (*LDR_POST_COMMIT_HANDLER) (int64_t);
typedef void (*LDR_POST_INTERRUPT_HANDLER) (int64_t);

/*
 * LDR_ACT_MODE
 *    What the values of the current line are being loaded into.
 *    This is decided once per line, before any value arrives,
 *    and does not change while the line is being read.
 */
typedef enum
{
  LDR_ACT_ATTR,			/* instance attribute */
  LDR_ACT_CLASS_ATTR,		/* class, shared or default attribute */
  LDR_ACT_METH			/* constructor argument */
} LDR_ACT_MODE;

struct LDR_ATTDESC;

typedef int (*LDR_SETTER) (LDR_CONTEXT *, const char *, size_t, struct LDR_ATTDESC *);
typedef int (*LDR_ELEM) (LDR_CONTEXT *, const char *, size_t, DB_VALUE *);

/*
 * LDR_STORE_SPEC
 *    What to do with a token of one parser type, for one attribute.
 *
 *    A token that is not a value to convert - a collection, an object
 *    reference, a system reference, NULL - keeps a handler instead, because
 *    "convert, then store" does not describe it. So does a slot the class does
 *    not accept, which holds ldr_mismatch ().
 *
 *    A converting slot either parses the token as the attribute's own type or
 *    casts it from another; name_attr says which, because only the first can
 *    report what failed to parse and where it was going.
 */
typedef struct LDR_STORE_SPEC
{
  LDR_SETTER handler;		/* NULL means convert the token, then store */

  bool name_attr;		/* a conversion that fails here names the token and the
				 * attribute. False where a quoted string merely stands in
				 * for another type: nothing was parsed as the attribute's
				 * type, so the domain conflict is the whole story. */
  bool direct;			/* the instance image can take the value as it is */
  bool bound_bit;		/* ... and the attribute carries a bound bit */
} LDR_STORE_SPEC;

/*
 * LDR_ATTDESC
 *    Loader attribute description structure.
 *    This contains the description, the attribute, and what to do with each
 *    kind of token the parser can hand to it.
 *    ctor_val holds the value of this slot on a %constructor line. The
 *    instance does not exist yet when such a token is parsed, so the value is
 *    converted then and written once the constructor has returned an object.
 */

typedef struct LDR_ATTDESC
{

  DB_ATTDESC *attdesc;		/* Attribute descriptor */
  SM_ATTRIBUTE *att;		/* Attribute */
  cubload::attribute *conv_att;	/* att as the shared converters see it. SM_ATTRIBUTE does not exist
				 * on the server side, so the converters take this instead. Rebuilt
				 * whenever att changes, by ldr_refresh_conv_att (). */
  LDR_STORE_SPEC store[NUM_LDR_TYPES];	/* What to do with a token, indexed by its parser type */

  DB_VALUE ctor_val;		/* Converted value of this slot on a %constructor line. Arguments take
				 * their natural type and db_send_argarray () coerces them to the
				 * method signature; attributes take the attribute domain. */

  DB_OBJECT *ref_class;		/* Class referenced by object reference */
  int instance_id;		/* Instance id of instance referenced by ref_class object ref */
  TP_DOMAIN *collection_domain;	/* Best domain for collection */

} LDR_ATTDESC;

/*
 * ldr_refresh_conv_att - keep attdesc->conv_att in step with attdesc->att
 *    return: NO_ERROR or ER_LDR_MEMORY_ERROR
 *    attdesc(in/out): attribute descriptor whose att has just been (re)fetched
 * Note:
 *    The shared converters describe an attribute with cubload::attribute, which
 *    carries only the domain, the not null flag and the representation id. The
 *    descriptor is reallocated as attributes are added, so this is held by
 *    pointer and rebuilt here rather than stored by value.
 */
static int
ldr_refresh_conv_att (LDR_ATTDESC *attdesc)
{
  delete attdesc->conv_att;
  attdesc->conv_att = NULL;

  if (attdesc->att == NULL)
    {
      return NO_ERROR;
    }

  attdesc->conv_att = new (std::nothrow) cubload::attribute (attdesc->att->header.name, 0, attdesc->att->domain,
      (attdesc->att->flags & SM_ATTFLAG_NON_NULL) != 0, attdesc->att->id);
  if (attdesc->conv_att == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LDR_MEMORY_ERROR, 0);
      return ER_LDR_MEMORY_ERROR;
    }

  return NO_ERROR;
}

/*
 * LDR_MOP_TEMPOID_MAP
 * LDR_MOP_TEMPOID_MAPS
 *    Information about a temporary OID created while parsing the load file,
 *    LDR_MOP_TEMPOID_MAP.
 *    An array of these structures will be used to hold MOP -> CLASS_TABLE
 *    entry information, LDR_MOP_TEMPOID_MAPS. The CLASS_TABLE and id will
 *    be used to access the INST_INFO structure to  directly access the
 *    oid pointer in the instances array of the loaders otable.
 *    Prior to flushing and LC_OIDSET is created with the list
 *    of mops in this structure. This set is sent to the server to obtain
 *    permanent OIDs. The loader's otable is updated with the permanent OIDs
 *    sent back from the server.
 */

typedef struct ldr_mop_tempoid_map
{

  MOP mop;			/* Workspace MOP */
  CLASS_TABLE *table;		/* otable class table */
  int id;			/* instance identifier in table */

} LDR_MOP_TEMPOID_MAP;

typedef struct ldr_mop_tempoid_maps
{

  int count;			/* number of LDR_MOP_TEMPOID_MAP maps */
  int index;			/* next available slot */
  int size;			/* size of LDR_MOP_TEMPOID_MAP array */

  LDR_MOP_TEMPOID_MAP *mop_tempoid_maps;	/* array of maps */

} LDR_MOP_TEMPOID_MAPS;

static LDR_MOP_TEMPOID_MAPS *ldr_Mop_tempoid_maps = NULL;

/*
 * LDR_CONTEXT
 *    The loader context, holds the state information for the parser actions
 *    to use when triggered.
 */

struct ldr_context
{
  DB_OBJECT *cls;		/* Current class */

  char *class_name;		/* Class name of current class */

  DB_OBJECT *obj;		/* Instance of class */
  MOBJ mobj;			/* Memory object of instance */
  int obj_pin;			/* pins returned when pinning the */
  int class_pin;		/* current class */
  int class_type;		/* not partitioned, partitioned, partition */
  LDR_ATTDESC *attrs;		/* array of attribute descriptors for */
  /* the current class.  */
  int num_attrs;		/* Number of attributes for class */
  int next_attr;		/* Index of current attribute */

  unsigned int instance_started:1;	/* Instance stared flag */
  bool valid;			/* State of the loader.  */

  load_args *args;		/* loaddb executable arguments */

  int err_count;		/* Current error count for instance */
  int err_total;		/* Total error counter */

  int64_t inst_count;		/* Instance count for this class */
  int64_t inst_total;		/* Total instance count */
  int64_t flush_ignored;	/* Instances of this class counted in inst_total that the server did not store */
  int inst_num;			/* Instance id of current instance */

  int flush_total;		/* Total number of flushes performed */
  /* for the current class */
  int flush_interval;		/* The number of instances before a */
  /* flush is performed */

  CLASS_TABLE *table;		/* Table of instances currently */
  /* accumlated for the class */

  bool validation_only;		/* Syntax checking only flag */

  INTL_LANG lang_id;		/* Current language */

  DB_COLLECTION *collection;	/* Pointer to hang collection from */
  TP_DOMAIN *set_domain;	/* Set domain of current set if */
  /* applicable.  */

  SM_METHOD *constructor;	/* Method constructor */
  int arg_index;		/* Index where arguments start in */
  /* the attr descriptor array.  */
  int max_arg;			/* Maximum number of arguments */
  SM_METHOD_ARGUMENT **method_args;	/* Pointer to the arguments */
  int arg_count;		/* argument counter */

  DB_OBJECT *id_class;		/* Holds class ptr when processing ids */

  attribute_type attr_type;	/* type of attribute if class */
  /* attribute, shared, default */

  LDR_ACT_MODE act_mode;

  int status_count;		/* Count used to indicate number of */
  /* instances committed for internal */
  /* debugging use only */
  int status_counter;		/* Internal debug instance counter */
  int commit_counter;		/* periodic commit counter */
  int default_count;		/* the number of instances with */
};

static bool skip_current_class = false;
static bool skip_current_instance = false;

/* Internal LOB chains of rows not flushed yet: a dropped row or an ignored flush failure must delete them. */
static std::vector<INTERNAL_LOB_LOCATOR> ldr_Lob_pending;
static size_t ldr_Lob_row_start = 0;
/*
 * What the syntax-checking walk counts. A row of a valid class answers for its own errors
 * and counts once. A class that cannot take rows - unknown, or none given - refuses every
 * row of it but says so once, so it counts once: on its %class line when that line says
 * it (ldr_count_invalid_class ()), or else on the first row that finds the context
 * invalid. The rest of the class does not count.
 */
static bool ldr_row_started_valid = false;
static bool ldr_invalid_class_counted = false;

extern bool locator_Dont_check_foreign_key;	/* from locator_sr.h */

/*
 * ldr_Current_context, ldr_Context
 *    Global variables holding the parser current context information.
 *    This pointer is exported and used by the parser module ld.g
 *
 */
static LDR_CONTEXT *ldr_Current_context = NULL;
static LDR_CONTEXT ldr_Context;

// Global driver instance for client loader
static driver *ldr_Driver;

/*
 * ldr_Hint_locks
 * ldr_Hint_class_names
 * ldr_Hint_subclasses
 * ldr_Hint_flags
 *    Global array used to hold the class read, instance write lock
 *    set up at initialization.  This will be used by ldr_find_class()
 *    This is a temporary solution to fix the client/server deadlock problem.
 *    This needs to be done for all classes, perhaps attached to the otable.
 */
#define LDR_LOCKHINT_COUNT 1
static LOCK ldr_Hint_locks[LDR_LOCKHINT_COUNT];
static const char *ldr_Hint_class_names[LDR_LOCKHINT_COUNT];
static int ldr_Hint_subclasses[LDR_LOCKHINT_COUNT];
static LC_PREFETCH_FLAGS ldr_Hint_flags[LDR_LOCKHINT_COUNT];

/*
 * elem_converter
 *   array to fucntions indexed by attribute type for for setting elements in
 *   in a collection.
 */
static LDR_ELEM elem_converter[NUM_LDR_TYPES];

/*
 * Total_objects
 *    Global total object count.
 */
static int64_t Total_objects = 0;
static int64_t Last_committed_line = 0;
static int Total_fails = 0;
static int64_t Total_objects_loaded = 0;	/* The number of objects inserted if an interrupted occurred. */
static int64_t Last_committed_objects = 0;	/* The number of objects stored by the last periodic commit */

/*
 * Flush_ignored_objects
 *    Objects counted in Total_objects that the server did not store because their flush error was on the
 *    --error-control-file list. Total_objects counts an object when it is created in the workspace, before the
 *    flush, so this is subtracted from it.
 */
static int64_t Flush_ignored_objects = 0;

/*
 * ldr_Reserved_mops
 *    Objects a forward reference created whose line has not been read yet. They are not counted in Total_objects,
 *    so the flush of one whose error is ignored is not subtracted either.
 */
static std::unordered_set<MOP> ldr_Reserved_mops;

/*
 * ldr_post_commit_handler
 *    Post commit callback function. Called with number of instances
 *    committed.
 */
static LDR_POST_COMMIT_HANDLER ldr_post_commit_handler = NULL;

/*
 * ldr_post_interrupt_handler
 *    Post commit interrupt handler. Called with number of instances
 *    committed.
 */

static LDR_POST_INTERRUPT_HANDLER ldr_post_interrupt_handler = NULL;

/*
 * ldr_Load_interrupted
 *    Global flag which is turned on when an interrupt is received, via
 *    Values : interrupt_type :
 *               LDR_NO_INTERRUPT
 *               LDR_STOP_AND_ABORT_INTERRUPT
 *               LDR_STOP_AND_COMMIT_INTERRUPT
 */

static volatile sig_atomic_t ldr_Load_interrupted = LDR_NO_INTERRUPT;
static int ldr_Interrupt_type = LDR_NO_INTERRUPT;

/*
 * Id_map
 * Id_map_size
 *    The global class id map.
 *    The class id map provides a textually shorter way to reference classes.
 *    When the %class <name> <id> statement is parsed, an entry will be made
 *    in this map table so the class can be referenced by id number rather
 *    than continually using the full class name.
 */
static DB_OBJECT **Id_map = NULL;
static int Id_map_size = 0;

/*
 * internal_classes
 *    Global list of internal_classes.
 *    These are the classes that we don't allow to be loaded.
 *    Initialized by clist_init().
 */
static DB_OBJLIST *internal_classes = NULL;

/*
 *                        DB_VALUE TEMPLATES
 *
 *  These templates are used to avoid the overhead of calling
 *  db_value_domain_init incessantly.  Incredibly, that adds up when you're
 *  dealing with thousands of attributes and values.
 *
 *  This is very dangerous from a maintenance standpoint, because it means
 *  that this code now has to know and obey all of the quirks for the various
 *  fields.  If any of the handling in dbtype.h and/or db_macro.c changes,
 *  this code will probably need to change, too.
 */

static DB_VALUE ldr_int_tmpl;
static DB_VALUE ldr_bigint_tmpl;
static DB_VALUE ldr_float_tmpl;
static DB_VALUE ldr_double_tmpl;
static DB_VALUE ldr_date_tmpl;
static DB_VALUE ldr_time_tmpl;
static DB_VALUE ldr_timestamp_tmpl;
static DB_VALUE ldr_timestampltz_tmpl;
static DB_VALUE ldr_timestamptz_tmpl;
static DB_VALUE ldr_datetime_tmpl;
static DB_VALUE ldr_datetimeltz_tmpl;
static DB_VALUE ldr_datetimetz_tmpl;
static DB_VALUE ldr_bfile_tmpl;
static DB_VALUE ldr_cfile_tmpl;
static DB_VALUE ldr_bit_tmpl;
static DB_VALUE ldr_json_tmpl;

/* default for 64 bit signed big integers, i.e., 9223372036854775807 (0x7FFFFFFFFFFFFFFF) */
#define MAX_DIGITS_FOR_BIGINT   19
/* default for 32 bit signed integers, i.e., 2147483647 (0x7FFFFFFF) */
#define MAX_DIGITS_FOR_INT      10
#define MAX_DIGITS_FOR_SHORT    5

#define ROUND(x) (int)((x) > 0 ? ((x) + .5) : ((x) - .5))

#define PARSE_ELO_STR(str, new_len)           \
do                                            \
  {                                           \
    if (str[0] == '\"')                       \
      str++;                                  \
    new_len = (int) strlen (str);                   \
    if (new_len && str[new_len-1] == '\"')   \
      new_len--;                              \
  }                                           \
while (0)

/*
 * presize for mop_tempoid_map  array.
 * Also used as the increment size to grow the maps array.
 */
#define LDR_MOP_TEMPOID_MAPS_PRESIZE 1000
#define LDR_ARG_GROW_SIZE 128

/* Loader initialization and shutdown functions */
static int ldr_start ();
static int ldr_destroy (LDR_CONTEXT *context, int err);
static int ldr_init (load_args *args);
static void ldr_init_driver ();
static int ldr_final (void);
static int ldr_internal_lob_sidecar_load (const std::string &object_file);
static void ldr_internal_lob_sidecar_clear ();

/* Statistics updating/retrieving functions */
static void ldr_stats (int *errors, int64_t *objects, int *defaults, int64_t *lastcommit, int *fails);
static int ldr_update_statistics (void);

/* Callback functions  */
static void ldr_register_post_commit_handler ();
static void ldr_register_post_interrupt_handler ();
static void ldr_signal_handler (void);
static void ldr_report_num_of_commits (int64_t num_committed);
static void ldr_get_num_of_inserted_objects (int64_t num_objects);

/* Action to initialize the parser context to deal with a new class */
static void ldr_act_init_context (LDR_CONTEXT *context, const char *class_name, size_t len);

/* Action to deal with attribute names and argument names */
static int ldr_act_check_missing_non_null_attrs (LDR_CONTEXT *context);

static void ldr_act_add_attr (LDR_CONTEXT *context, const char *attr_name, size_t len);

/* Actions for object references */
static void ldr_act_set_ref_class_id (LDR_CONTEXT *context, int id);
static void ldr_act_set_ref_class (LDR_CONTEXT *context, char *name);
static void ldr_act_set_instance_id (LDR_CONTEXT *context, int id);
static DB_OBJECT *ldr_act_get_ref_class (LDR_CONTEXT *context);

/* Special action for class, shared, default attributes */
static void ldr_act_restrict_attributes (LDR_CONTEXT *context, attribute_type type);

/* Actions for constructor syntax */
static int ldr_act_set_constructor (LDR_CONTEXT *context, const char *name);
static int ldr_act_add_argument (LDR_CONTEXT *context, const char *name);

static void ldr_act_set_skip_current_class (char *class_name, size_t size);
static bool ldr_is_ignore_class (const char *class_name, size_t size);

/* error handling functions */
static void ldr_increment_err_count (LDR_CONTEXT *context, int i);

static void ldr_clear_err_count (LDR_CONTEXT *context);
static void ldr_clear_err_total (LDR_CONTEXT *context);
static const char *ldr_class_name (LDR_CONTEXT *context);
static const char *ldr_attr_name (LDR_CONTEXT *context);
static int select_set_domain (LDR_CONTEXT *context, TP_DOMAIN *domain, TP_DOMAIN **set_domain_ptr);
static int check_object_domain (LDR_CONTEXT *context, DB_OBJECT *class_, DB_OBJECT **actual_class);
static int check_class_domain (LDR_CONTEXT *context);
static void idmap_init (void);
static void idmap_final (void);
static int idmap_grow (int size);
static int ldr_assign_class_id (DB_OBJECT *class_, int id);
static DB_OBJECT *ldr_find_class (const char *class_name);
static DB_OBJECT *ldr_find_class_by_name (const char *class_name);
static DB_OBJECT *ldr_find_partitioned_table (DB_OBJECT *class_);
static bool ldr_is_repartition_target (DB_OBJECT *table, const std::string &partition_name);
static DB_OBJECT *ldr_lock_class (DB_OBJECT *class_);
static int ldr_find_class_by_query (const char *name, char *buf, int buf_size);
static DB_OBJECT *ldr_get_class_from_id (int id);
static void ldr_clear_context (LDR_CONTEXT *context);
static void ldr_clear_and_free_context (LDR_CONTEXT *context);
static void ldr_internal_error (LDR_CONTEXT *context);
static void display_error_line (int adjust);
static void display_error (int adjust);
static void ldr_invalid_class_error (LDR_CONTEXT *context);
static void parse_error (LDR_CONTEXT *context, DB_TYPE token_type, const char *token);
static int clist_init (void);
static void clist_final (void);
static int is_internal_class (DB_OBJECT *class_);
static void ldr_act_elem (LDR_CONTEXT *context, const char *str, size_t len, data_type type);
static void ldr_act_attr (LDR_CONTEXT *context, const char *str, size_t len, data_type type);
static void ldr_act_binary_value (LDR_CONTEXT *context, cubload::binary_row_reader &reader,
				  const cubload::binary_column &col);
static void ldr_report_binary_error (LDR_CONTEXT *context, int error);
static const LDR_STORE_SPEC *ldr_binary_store_slot (LDR_ATTDESC *attdesc, const DB_VALUE *val);
static void ldr_act_meth (LDR_CONTEXT *context, const char *str, size_t len, data_type type);
static int ldr_mismatch (LDR_CONTEXT *context, const char *str, size_t len, LDR_ATTDESC *attdesc);
static int ldr_ignore (LDR_CONTEXT *context, const char *str, size_t len, LDR_ATTDESC *attdesc);
static int ldr_generic (LDR_CONTEXT *context, DB_VALUE *value);
static int ldr_convert_elem_value (LDR_CONTEXT *context, const char *str, size_t len, data_type type,
				   LDR_ATTDESC *attdesc, DB_VALUE *val);
static int ldr_store_value (LDR_CONTEXT *context, const char *str, size_t len, LDR_ATTDESC *attdesc,
			    data_type type);
static int ldr_convert_value (LDR_CONTEXT *context, const char *str, size_t len, LDR_ATTDESC *attdesc,
			      data_type type, bool name_attr, DB_VALUE *val);
static int ldr_null_elem (LDR_CONTEXT *context, const char *str, size_t len, DB_VALUE *val);
static int ldr_null_db_generic (LDR_CONTEXT *context, const char *str, size_t len, LDR_ATTDESC *attdesc);
static int ldr_null_instance_attr (LDR_CONTEXT *context, SM_ATTRIBUTE *att);
static int ldr_sink_class_object (LDR_CONTEXT *context, SM_ATTRIBUTE *att, DB_VALUE *val);
static int ldr_sink_instance (LDR_CONTEXT *context, LDR_ATTDESC *attdesc, DB_VALUE *val, bool direct, bool bound_bit);
static void ldr_act_class_attr (LDR_CONTEXT *context, const char *str, size_t len, data_type type);
static int ldr_sys_user_db_generic (LDR_CONTEXT *context, const char *str, size_t len, LDR_ATTDESC *attdesc);
static int ldr_sys_class_db_generic (LDR_CONTEXT *context, const char *str, size_t len, LDR_ATTDESC *attdesc);
static int ldr_int_elem (LDR_CONTEXT *context, const char *str, size_t len, DB_VALUE *val);
static int ldr_str_elem (LDR_CONTEXT *context, const char *str, size_t len, DB_VALUE *val);
static int ldr_str_db_clob (LDR_CONTEXT *context, const char *str, size_t len, LDR_ATTDESC *attdesc);
static int ldr_internal_lob_ref_db_lob (LDR_CONTEXT *context, const char *str, size_t len, LDR_ATTDESC *attdesc);
static int ldr_bstr_elem (LDR_CONTEXT *context, const char *str, size_t len, DB_VALUE *val);
static int ldr_bstr_db_blob (LDR_CONTEXT *context, const char *str, size_t len, LDR_ATTDESC *attdesc);
static int ldr_xstr_elem (LDR_CONTEXT *context, const char *str, size_t len, DB_VALUE *val);
static int ldr_xstr_db_blob (LDR_CONTEXT *context, const char *str, size_t len, LDR_ATTDESC *attdesc);

static int ldr_numeric_elem (LDR_CONTEXT *context, const char *str, size_t len, DB_VALUE *val);
static int ldr_double_elem (LDR_CONTEXT *context, const char *str, size_t len, DB_VALUE *val);
static int ldr_float_elem (LDR_CONTEXT *context, const char *str, size_t len, DB_VALUE *val);
static int ldr_date_elem (LDR_CONTEXT *context, const char *str, size_t len, DB_VALUE *val);
static int ldr_time_elem (LDR_CONTEXT *context, const char *str, size_t len, DB_VALUE *val);
static int ldr_timestamp_elem (LDR_CONTEXT *context, const char *str, size_t len, DB_VALUE *val);
static int ldr_timestamptz_elem (LDR_CONTEXT *context, const char *str, size_t len, DB_VALUE *val);
static int ldr_timestampltz_elem (LDR_CONTEXT *context, const char *str, size_t len, DB_VALUE *val);
static int ldr_datetime_elem (LDR_CONTEXT *context, const char *str, size_t len, DB_VALUE *val);
static int ldr_datetimetz_elem (LDR_CONTEXT *context, const char *str, size_t len, DB_VALUE *val);
static int ldr_datetimeltz_elem (LDR_CONTEXT *context, const char *str, size_t len, DB_VALUE *val);
static void ldr_date_time_conversion_error (const char *token, DB_TYPE type);
static int ldr_check_date_time_conversion (const char *str, data_type type);
static int ldr_elo_int_elem (LDR_CONTEXT *context, const char *str, size_t len, DB_VALUE *val);
static int ldr_elo_int_db_elo (LDR_CONTEXT *context, const char *str, size_t len, LDR_ATTDESC *attdesc);
static int ldr_elo_ext_elem (LDR_CONTEXT *context, const char *str, size_t len, DB_VALUE *val);
static int ldr_mop_tempoid_maps_init (void);
static void ldr_mop_tempoid_maps_final (void);
static int ldr_add_mop_tempoid_map (MOP mop, CLASS_TABLE *table, int id);
static int ldr_assign_all_perm_oids (void);
static int find_instance (LDR_CONTEXT *context, DB_OBJECT *class_, OID *oid, int id);
static int ldr_class_oid_elem (LDR_CONTEXT *context, const char *str, size_t len, DB_VALUE *val);
static int ldr_class_oid_db_object (LDR_CONTEXT *context, const char *str, size_t len, LDR_ATTDESC *attdesc);
static int ldr_oid_elem (LDR_CONTEXT *context, const char *str, size_t len, DB_VALUE *val);
static int ldr_oid_db_object (LDR_CONTEXT *context, const char *str, size_t len, LDR_ATTDESC *attdesc);
static int ldr_monetary_elem (LDR_CONTEXT *context, const char *str, size_t len, DB_VALUE *val);
static int ldr_collection_elem (LDR_CONTEXT *context, const char *str, size_t len, DB_VALUE *val);
static int ldr_collection_db_collection (LDR_CONTEXT *context, const char *str, size_t len, LDR_ATTDESC *attdesc);
static bool ldr_attr_is_listed (LDR_CONTEXT *context, SM_ATTRIBUTE *att);
static int ldr_null_unlisted_attrs (LDR_CONTEXT *context);
static int ldr_reset_context (LDR_CONTEXT *context);
static void ldr_flush (LDR_CONTEXT *context);
static int64_t ldr_stored_objects (void);
static void ldr_flush_ignored_handler (MOP mop);
static int check_commit (LDR_CONTEXT *context);
static void ldr_restore_pin_and_drop_obj (LDR_CONTEXT *context, bool drop_obj);
static void ldr_clear_ctor_values (LDR_CONTEXT *context);
static int ldr_delete_pending_internal_lobs (LDR_CONTEXT *context, size_t from);
static int ldr_finish_context (LDR_CONTEXT *context);
static int ldr_refresh_attrs (LDR_CONTEXT *context);
static int update_default_count (CLASS_TABLE *table, OID *oid);
static int update_default_instances_stats (LDR_CONTEXT *context);
static int insert_instance (LDR_CONTEXT *context);
static int construct_instance (LDR_CONTEXT *context, MOP *obj_ptr);
static int insert_meth_instance (LDR_CONTEXT *context);
static int add_element (void ***elements, int *count, int *max, int grow);
static int add_argument (LDR_CONTEXT *context);
static void invalid_class_id_error (LDR_CONTEXT *context, int id);
static int ldr_init_loader (LDR_CONTEXT *context);
static void ldr_abort (void);
static void ldr_count_invalid_class (LDR_CONTEXT *context);
static void ldr_process_object_ref (object_ref_type *ref, int type, bool is_element);
static int ldr_act_add_class_all_attrs (const char *class_name);
static int ldr_json_elem (LDR_CONTEXT *context, const char *str, size_t len, DB_VALUE *val);

/*
 * LDR_IS_COLLECTION_OPEN_BRACE - is this value the leading brace of a collection
 *    str(in): token text. NULL marks the trailing brace
 *    type(in): parser type of the token
 * Note:
 *    A collection is one attribute however many elements it holds, so the leading brace
 *    must not advance next_attr - only the trailing brace does. The token alone decides
 *    it, with no state to consult.
 *    When type is LDR_COLLECTION, str is either "{" or NULL. Refer to process_values()
 */
#define LDR_IS_COLLECTION_OPEN_BRACE(str, type) ((type) == LDR_COLLECTION && (str) != NULL)

/*
 * ldr_act_value - hand one value to whatever is reading this line
 *    context(in):
 *    str(in), len(in): the token
 *    type(in): parser type of the token
 *    is_element(in): true when the value is a collection element
 */
static void
ldr_act_value (LDR_CONTEXT *context, const char *str, size_t len, data_type type, bool is_element)
{
  if (is_element)
    {
      ldr_act_elem (context, str, len, type);
      return;
    }

  switch (context->act_mode)
    {
    case LDR_ACT_CLASS_ATTR:
      ldr_act_class_attr (context, str, len, type);
      break;
    case LDR_ACT_METH:
      ldr_act_meth (context, str, len, type);
      break;
    case LDR_ACT_ATTR:
    default:
      ldr_act_attr (context, str, len, type);
      break;
    }
}

namespace cubload
{

  void
  sa_class_installer::set_class_id (class_id clsid)
  {
    (void) clsid;
    // do nothing on SA_MODE
  }

  void
  sa_class_installer::check_class (const char *class_name, int class_id)
  {
    DB_OBJECT *class_;
    int err = NO_ERROR;
    bool is_ignore_class;

    // moved from grammar file;
    skip_current_class = false;

    if (!ldr_Current_context->validation_only)
      {
	class_ = ldr_find_class (class_name);
	if (class_ != NULL)
	  {
	    ldr_Current_context->id_class = class_;
	  }
	else
	  {
	    is_ignore_class = ldr_is_ignore_class (class_name, strlen (class_name));
	    if (!is_ignore_class)
	      {
		display_error (0);
		CHECK_CONTEXT_VALIDITY (ldr_Current_context, true);
	      }
	    else if (er_errid () == ER_LC_UNKNOWN_CLASSNAME)
	      {
		er_clear ();
	      }
	  }
      }

    if (ldr_Current_context->id_class != NULL)
      {
	ldr_Current_context->inst_num = class_id;
	CHECK_ERR (err, ldr_assign_class_id (ldr_Current_context->id_class, class_id));
	ldr_Current_context->id_class = NULL;
      }

error_exit:
    CHECK_CONTEXT_VALIDITY (ldr_Current_context, err != NO_ERROR);
  }

  int
  sa_class_installer::install_class (const char *class_name)
  {
    ldr_act_init_context (ldr_Current_context, class_name, strlen (class_name));

    /*
     * If there is no class or not authorized,
     * Error message is printed and ER_FAILED is returned.
     */
    return ldr_act_add_class_all_attrs (class_name);
  }

  void
  sa_class_installer::install_class (string_type *class_name, class_command_spec_type *cmd_spec)
  {
    if (class_name == NULL)
      {
	return;
      }

    if (cmd_spec == NULL)
      {
	// fallback on default attribute list
	install_class (class_name->val);
	return;
      }

    // setup class
    ldr_act_set_skip_current_class (class_name->val, class_name->size);
    ldr_act_init_context (ldr_Current_context, class_name->val, class_name->size);

    // setup class attributes
    if (cmd_spec->attr_type != LDR_ATTRIBUTE_ANY)
      {
	ldr_act_restrict_attributes (ldr_Current_context, cmd_spec->attr_type);
      }

    for (string_type *attr = cmd_spec->attr_list; attr; attr = attr->next)
      {
	ldr_act_add_attr (ldr_Current_context, attr->val, attr->size);
      }

    ldr_act_check_missing_non_null_attrs (ldr_Current_context);

    // setup class constructor
    if (cmd_spec->ctor_spec)
      {
	if (cmd_spec->ctor_spec->id_name)
	  {
	    ldr_act_set_constructor (ldr_Current_context, cmd_spec->ctor_spec->id_name->val);
	  }

	for (string_type *arg = cmd_spec->ctor_spec->arg_list; arg; arg = arg->next)
	  {
	    ldr_act_add_argument (ldr_Current_context, arg->val);
	  }
      }
  }

  void
  sa_object_loader::init (class_id clsid)
  {
    (void) clsid;
    // do nothing on SA_MODE
  }

  void
  sa_object_loader::destroy ()
  {
    /* do not display duplicate error msg */
    int err = er_filter_errid (false);
    if (ldr_destroy (ldr_Current_context, 0) && err == NO_ERROR && !ldr_Driver->is_stopped ())
      {
	display_error (-1);
      }
  }

  void
  sa_object_loader::flush_records ()
  {
    ; // Do nothing.
  }

  std::size_t
  sa_object_loader::get_rows_number ()
  {
    // Do nothing on SA_MODE
    assert (false);
    return 0;
  }

  /*
   * sa_object_loader::start_line - Finishes off the previous instance and resets the
   *                                     context to deal with a new instance.
   *    return: void
   *    object_id(in): id of current instance.
   * Note:
   *    This is called when a new instance if found by the parser.
   */
  void
  sa_object_loader::start_line (int object_id)
  {
    // moved from grammar file;
    skip_current_instance = false;
    ldr_Lob_row_start = ldr_Lob_pending.size ();

    ldr_clear_ctor_values (ldr_Current_context);

    CHECK_SKIP ();
    ldr_row_started_valid = ldr_Current_context->valid;
    if (ldr_Current_context->valid)
      {

	ldr_Current_context->inst_num = object_id;

	if (ldr_reset_context (ldr_Current_context) != NO_ERROR)
	  {
	    display_error (-1);
	  }

	ldr_Current_context->instance_started = 1;
      }
  }

  void
  sa_object_loader::process_line (constant_type *cons)
  {
    CHECK_SKIP ();

    if (er_errid () != NO_ERROR)
      {
	display_error (0);
	CHECK_CONTEXT_VALIDITY (ldr_Current_context, true);
	ldr_abort ();
	return;
      }
    if (cons != NULL && ldr_Current_context->num_attrs == 0)
      {
	er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LDR_NO_CLASS_OR_NO_ATTRIBUTE, 0);
	/* diplay the msg 1 time for each class */
	if (ldr_Current_context->valid)
	  {
	    display_error (0);
	  }
	CHECK_CONTEXT_VALIDITY (ldr_Current_context, true);
	ldr_abort ();
	return;
      }

    process_values (cons, false);
  }

  /*
   * sa_object_loader::process_binary_line - load one row of a binary section
   *    row(in): the row, as the scanner took it out of the object file
   * Note:
   *    The counterpart of process_line (). A row that does not follow the layout of a binary
   *    section stops where the layout was lost, nothing behind that point can be read.
   */
  void
  sa_object_loader::process_binary_line (const string_type *row)
  {
    cubload::binary_row_reader reader (row->val, row->size, ldr_Driver->get_scanner ().get_format_version ());

    CHECK_SKIP ();

    if (er_errid () != NO_ERROR)
      {
	display_error (0);
	CHECK_CONTEXT_VALIDITY (ldr_Current_context, true);
	ldr_abort ();
	return;
      }

    if (reader.has_more () && ldr_Current_context->num_attrs == 0)
      {
	er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LDR_NO_CLASS_OR_NO_ATTRIBUTE, 0);
	if (ldr_Current_context->valid)
	  {
	    display_error (0);
	  }
	CHECK_CONTEXT_VALIDITY (ldr_Current_context, true);
	ldr_abort ();
	return;
      }

    if (ldr_Current_context->act_mode == LDR_ACT_METH)
      {
	/* unloaddb never writes a binary section for a %class line with a constructor */
	er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LDR_INVALID_STATE, 0);
	display_error (0);
	CHECK_CONTEXT_VALIDITY (ldr_Current_context, true);
	ldr_abort ();
	return;
      }

    /* a column that breaks the layout ends the row, ldr_act_binary_value () reports one inside a collection */
    while (reader.has_more () && ldr_Current_context->valid)
      {
	cubload::binary_column col;

	if (reader.next (col) != NO_ERROR)
	  {
	    ldr_report_binary_error (ldr_Current_context, ER_LDR_CORRUPTED_BINARY_RECORD);
	    break;
	  }

	ldr_act_binary_value (ldr_Current_context, reader, col);
      }

    if (reader.is_corrupted ())
      {
	/*
	 * The row was reported where its layout was lost, and what is left of it cannot be read.
	 * Do not let finish_line () report the attributes it never reached as missing on top of
	 * that: the row is one failure, and with --error-control-file ignoring it, that second
	 * error would still fail the load.
	 */
	ldr_Current_context->next_attr = ldr_Current_context->num_attrs;
      }
  }

  /*
   * sa_object_loader::process_values - walk a value list
   *    cons(in): first value
   *    is_element(in): true when the list is a collection's elements
   */
  void
  sa_object_loader::process_values (constant_type *cons, bool is_element)
  {
    for (constant_type *c = cons; c != NULL; c = c->next)
      {
	switch (c->type)
	  {
	  case LDR_NULL:
	  case LDR_INT:
	  case LDR_FLOAT:
	  case LDR_DOUBLE:
	  case LDR_NUMERIC:
	  case LDR_DATE:
	  case LDR_TIME:
	  case LDR_TIMESTAMP:
	  case LDR_TIMESTAMPLTZ:
	  case LDR_TIMESTAMPTZ:
	  case LDR_DATETIME:
	  case LDR_DATETIMELTZ:
	  case LDR_DATETIMETZ:
	  case LDR_STR:
	  case LDR_MONETARY:
	  case LDR_BSTR:
	  case LDR_XSTR:
	  case LDR_ELO_INT:
	  case LDR_ELO_EXT:
	  case LDR_INTERNAL_LOB_REF:
	  case LDR_SYS_USER:
	  case LDR_SYS_CLASS:
	  {
	    text_token tok (c);

	    ldr_act_value (ldr_Current_context, tok.text (), tok.size (), c->type, is_element);
	  }
	  break;

	  case LDR_OID:
	  case LDR_CLASS_OID:
	    ldr_process_object_ref ((object_ref_type *) c->val, c->type, is_element);
	    break;

	  case LDR_COLLECTION:
	    ldr_act_value (ldr_Current_context, "{", 1, LDR_COLLECTION, is_element);
	    if (is_element)
	      {
		/* A nested set: ldr_act_elem () has refused it, and that is all of it. Its trailing
		 * brace must not reach ldr_act_attr (), which would take it for the end of the
		 * enclosing collection and leave the collection state inverted for the lines after,
		 * when --error-control-file lets the line go on. The server side stops here too. */
		break;
	      }
	    process_values ((constant_type *) c->val, true);
	    if (ldr_Current_context->act_mode == LDR_ACT_METH)
	      {
		/* A %constructor line: ldr_act_meth () refused the leading brace and spent the
		 * slot on it, so the collection is accounted for. The trailing brace would take a
		 * second slot, and the rest of the line would read into the wrong descriptors. */
		break;
	      }
	    /* The collection is finished and stored through the attribute path, for a class
	     * attribute as well: both keep the slot for the leading brace and spend it here. */
	    ldr_act_attr (ldr_Current_context, NULL, 0, LDR_COLLECTION);
	    break;

	  default:
	    break;
	  }
      }
  }

  /*
   * sa_object_loader::finish_line - Completes an instance line.
   *    return: void
   * Note:
   *   If there are missing attributes/arguments an error is flagged. The
   *   instance is inserted if it is not a class attribute modification. If
   *   the flush interval has been reached, the current set of instances created
   *   are flushed.
   */
  void
  sa_object_loader::finish_line ()
  {
    int err = NO_ERROR;

    if (ldr_Driver->is_stopped ())
      {
	return;
      }

    CHECK_SKIP ();
    if (ldr_Current_context->valid)
      {
	if (ldr_Current_context->next_attr < (ldr_Current_context->num_attrs + ldr_Current_context->arg_count))
	  {
	    if (ldr_Current_context->arg_count && (ldr_Current_context->next_attr >= ldr_Current_context->arg_index))
	      {
		err = ER_LDR_MISSING_ARGUMENT;
		er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, err, 2, ldr_Current_context->arg_count,
			ldr_Current_context->next_attr - ldr_Current_context->arg_index);
	      }
	    else
	      {
		err = ER_LDR_MISSING_ATTRIBUTES;
		er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, err, 2, ldr_Current_context->num_attrs,
			ldr_Current_context->next_attr);
	      }
	    ldr_increment_err_count (ldr_Current_context, 1);
	  }
      }

    {
      bool drop_obj = (ldr_Current_context->err_count != 0) || (err != NO_ERROR) || skip_current_instance;

      ldr_restore_pin_and_drop_obj (ldr_Current_context, drop_obj);
      if (drop_obj && ldr_delete_pending_internal_lobs (ldr_Current_context, ldr_Lob_row_start) != NO_ERROR
	  && err == NO_ERROR)
	{
	  err = er_errid ();
	}
    }
    CHECK_ERR (err, err);

    if (ldr_Current_context->valid && !ldr_Current_context->err_count && !skip_current_instance)
      {
	if (ldr_Current_context->constructor)
	  {
	    err = insert_meth_instance (ldr_Current_context);
	  }
	else if (ldr_Current_context->attr_type == LDR_ATTRIBUTE_ANY)
	  {
	    err = insert_instance (ldr_Current_context);
	  }

	if (err == NO_ERROR)
	  {
	    if (ldr_Current_context->flush_interval
		&& ldr_Current_context->inst_count >= ldr_Current_context->flush_interval)
	      {
		err = ldr_assign_all_perm_oids ();
		if (err == NO_ERROR)
		  {
		    if (!ldr_Current_context->validation_only)
		      {
			ldr_flush (ldr_Current_context);
			err = er_errid ();
			if (err != NO_ERROR)
			  {
			    /* flush failed */
			    err = er_filter_errid (true);	/* ignore warning */
			    if (err == NO_ERROR)
			      {
				/* Flush error was ignored. Objects in workspace must be decached for later flush */
				ws_decache_all_instances (ldr_Current_context->cls);
			      }
			  }
			/* flushed rows own their chains; the server deleted those of rows it refused */
			ldr_Lob_pending.clear ();
			CHECK_ERR (err, er_errid ());
		      }
		  }
		else
		  {
		    ldr_increment_err_count (ldr_Current_context, 1);
		  }
	      }
	  }
	else
	  {
	    ldr_increment_err_count (ldr_Current_context, 1);
	  }
      }

error_exit:
    if (ldr_Current_context->err_count || (err != NO_ERROR))
      {
	if (ldr_Current_context->validation_only)
	  {
	    /*
	     * The syntax-checking walk does not stop at a refused row: ldr_abort () stops the
	     * parse in the loading walk only. Count the row, so ldr_sa_load () does not go on to
	     * load a file it has just refused, and clear the error the row has already reported.
	     * Left set, process_line () takes it for an error raised outside the rows, prints it
	     * again for every row after this one and checks none of them.
	     *
	     * The count is per row, not per message: a row with two bad values prints both
	     * and counts 1. The rows of a class that cannot take rows count once between
	     * them, as the error is said once; see ldr_invalid_class_counted. What else goes
	     * into the count is listed at ldr_increment_err_total ().
	     */
	    if (ldr_row_started_valid || !ldr_invalid_class_counted)
	      {
		ldr_increment_err_total ();
	      }
	    if (!ldr_Current_context->valid)
	      {
		ldr_invalid_class_counted = true;
	      }
	    er_clear ();
	  }
	ldr_abort ();
      }
    ldr_Current_context->instance_started = 0;
  }

} // namespace cubload

/*
 * ldr_increment_err_total - increment err_total count of the current context
 *    return: void
 * Note:
 *    err_total is the N of "N errors detected." It counts what was refused, not the
 *    messages printed for it:
 *      - a row the syntax-checking walk refused counts 1, however many of its values
 *        were wrong and however many lines were printed for them;
 *      - a class that cannot take rows counts 1 on its %class line, and its rows do
 *        not count again (ldr_count_invalid_class, ldr_invalid_class_counted);
 *      - a syntax error of the data file counts 1 (error_handler::log_error_message).
 *    An error ignored through --error-control-file is not counted.
 */
void
ldr_increment_err_total ()
{
  if (ldr_Current_context)
    {
      ldr_Current_context->err_total += 1;
    }
}

/*
 * ldr_increment_fails - increment Total_fails count
 *    return: void
 */
void
ldr_increment_fails ()
{
  Total_fails++;
}

/*
 * ldr_increment_err_count - increment err_count of the given context
 *    return: void
 *    context(out): context
 *    i(in): count
 */
static void
ldr_increment_err_count (LDR_CONTEXT *context, int i)
{
  if (context)
    {
      context->err_count += i;
    }
}

/*
 * ldr_clear_err_count - clear err_count of a context
 *    return: in
 *    context(out): context
 */
static void
ldr_clear_err_count (LDR_CONTEXT *context)
{
  if (context)
    {
      context->err_count = 0;
    }
}

/*
 * ldr_clear_err_total - clear err_total of a context
 *    return: void
 *    context(out): context
 */
static void
ldr_clear_err_total (LDR_CONTEXT *context)
{
  if (context)
    {
      context->err_total = 0;
    }
}

/*
 * ldr_class_name - Returns the name of the class currently being loaded.
 *    return: name
 *    context(in): context
 * Note:
 *    Used predominately to get the class name when an error occurs.
 */
static const char *
ldr_class_name (LDR_CONTEXT *context)
{
  const char *name = NULL;

  if (context)
    {
      if (context->cls)
	{
	  name = db_get_class_name (context->cls);
	}
      else
	{
	  /* A validation run resolves no class object; the cached name is all it has. */
	  name = context->class_name;
	}
    }

  /* Never NULL: every caller hands this straight to er_set () or fprintf () as a %s. */
  return (name != NULL) ? name : "";
}

/*
 * ldr_attr_name - Returns the name of the attribute we are currently dealing
 * with.
 *    return: name
 *    context(in): context
 * Note:
 *    Used predominately to get the attribute name when an error occurs.
 */
static const char *
ldr_attr_name (LDR_CONTEXT *context)
{
  const char *name = "";

  /*
   * next_attr walks the attributes and then the %constructor arguments, so it
   * reaches num_attrs and goes past it. Only 0 .. num_attrs-1 name an attribute;
   * at num_attrs and beyond the slot is an argument, and ldr_act_add_attr ()
   * leaves att NULL on it because an argument has no attribute descriptor. Reading
   * the name there dereferences NULL.
   *
   * Return the empty string rather than NULL: every caller hands this straight to
   * er_set () or fprintf () as a %s.
   */
  if (context && context->attrs && context->valid
      && context->next_attr < context->num_attrs && context->attrs[context->next_attr].att != NULL)
    {
      name = context->attrs[context->next_attr].att->header.name;
    }

  return name;
}

/*
 * select_set_domain - looks through a domain list and selects a domain that
 * is one of the set types.
 *    return: NO_ERROR if successful, error code otherwise
 *    context(in): context
 *    domain(in): target domain
 *    set_domain_ptr(out): returned set domain
 * Note:
 *    Work functions for ldr_act_add*() functions, when the target type is
 *    collection.
 *    In all current cases, there will be only one element in the target
 *    domain list.
 *    Assuming there were more than one, we should be smarter and select
 *    the most "general" domain, for now, just pick the first one.
 *    NOTE : This is similar to tp_domain_select(), expect we are not dealing
 *    with a value here. The checking here should match the checking peformed
 *    by relevant code in tp_domain_select()
 */
static int
select_set_domain (LDR_CONTEXT *context, TP_DOMAIN *domain, TP_DOMAIN **set_domain_ptr)
{
  int err = NO_ERROR;
  TP_DOMAIN *best = NULL;

  /*
   * Must pick an appropriate set domain, probably we should pick
   * the most general if there are more than one possibilities.
   * In practice, this won't ever happen until we allow nested
   * sets or union domains.
   */
  for (TP_DOMAIN *d = domain; d != NULL && best == NULL; d = d->next)
    {
      if (TP_IS_SET_TYPE (TP_DOMAIN_TYPE (d)))
	{
	  /* pick the first one */
	  best = d;
	}
    }

  if (best == NULL)
    {
      err = ER_LDR_DOMAIN_MISMATCH;
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, err, 4, ldr_attr_name (context), ldr_class_name (context),
	      domain->type->name, db_get_type_name (DB_TYPE_SET));
    }
  else
    {
      if (set_domain_ptr != NULL)
	{
	  *set_domain_ptr = best;
	}
    }

  return err;
}

/*
 * check_object_domain - checks the type of an incoming value against the
 * target domain.
 *    return: NO_ERROR if successful, error code otherwise
 *    context(in): context
 *    class(in): class of incoming object reference
 *    actual_class(out): class to expect (if first arg is NULL)
 * Note:
 *    If they don't match LDR_DOMAIN_MISMATCH is returned.
 *    If "class" is NULL, we try to determine what the class will really
 *    be by examining the domain.  If there is only one possible class
 *    in the domain, we return it through "actual_class".
 *    If there are more than one possible classes in the domain,
 *    we return the LDR_AMBIGUOUS_DOMAIN error.
 */
static int
check_object_domain (LDR_CONTEXT *context, DB_OBJECT *class_, DB_OBJECT **actual_class)
{
  int err = NO_ERROR;
  TP_DOMAIN *domain = NULL, *best = NULL;

  GET_DOMAIN (context, domain);

  if (class_ == NULL)
    {
      /* its an object but no domain was specified, see if we can unambiguously select one. */
      if (domain == NULL)
	{
	  err = ER_LDR_AMBIGUOUS_DOMAIN;
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, err, 2, ldr_attr_name (context), ldr_class_name (context));
	}
      else
	{
	  for (TP_DOMAIN *d = domain; d != NULL; d = d->next)
	    {
	      if (d->type == tp_Type_object)
		{
		  if (class_ == NULL && d->class_mop != NULL)
		    {
		      class_ = d->class_mop;
		    }
		  else
		    {
		      class_ = NULL;
		      break;
		    }
		}
	    }
	  if (class_ == NULL)
	    {
	      err = ER_LDR_AMBIGUOUS_DOMAIN;
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, err, 2, ldr_attr_name (context), ldr_class_name (context));
	    }
	}
    }
  else
    {
      if (domain != NULL)
	{
	  /* make sure we have a compabile class in the domain list */
	  best = tp_domain_select_type (domain, DB_TYPE_OBJECT, class_, 1);
	  if (best == NULL)
	    {
	      err = ER_LDR_OBJECT_DOMAIN_MISMATCH;
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, err, 3, ldr_attr_name (context), ldr_class_name (context),
		      db_get_class_name (class_));
	    }
	}
    }

  if (actual_class != NULL)
    {
      *actual_class = class_;
    }

  return err;
}

/*
 * check_class_domain - checks the domain for an incoming reference to an
 * actual class object (not an instance).
 *    return: NO_ERROR if successful, error code otherwise
 *    context(in): context
 * Note:
 *    For these references, the target domain must contain a wildcard
 *    "object" domain.
 */
static int
check_class_domain (LDR_CONTEXT *context)
{
  int err = NO_ERROR;
  TP_DOMAIN *domain = NULL;

  GET_DOMAIN (context, domain);

  /* the domain must support "object" */
  if (domain != NULL)
    {
      for (TP_DOMAIN *d = domain; d != NULL; d = d->next)
	{
	  if (d->type == tp_Type_object && d->class_mop == NULL)
	    {
	      goto error_exit;	/* we found it */
	    }
	}

      /*
       * could make this more specific but not worth the trouble
       * right now, can only happen in internal trigger objects
       */
      err = ER_LDR_CLASS_OBJECT_REFERENCE;
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, err, 0);
    }

error_exit:
  return err;
}

/*
 * idmap_init - Initialize the global class id map.
 *    return: void
 */
static void
idmap_init (void)
{
  Id_map = NULL;
  Id_map_size = 0;
}

/*
 * idmap_final - free the class id map
 *    return: void
 */
static void
idmap_final (void)
{
  if (Id_map != NULL)
    {
      free_and_init (Id_map);
      Id_map_size = 0;
    }
}

/*
 * idmap_grow - This makes sure the class id map is large enough to accomodate
 * the given index.
 *    return: NO_ERROR if successful, error code otherwise
 *    size(in): element index we want to set
 */
static int
idmap_grow (int size)
{
  int err = NO_ERROR;
  int newsize, i;
  DB_OBJECT **id_map_old;

  if (size > Id_map_size)
    {
      newsize = size + 10;	/* some extra for growth */
      id_map_old = Id_map;
      Id_map = (DB_OBJECT **) realloc (Id_map, (sizeof (DB_OBJECT *) * newsize));
      if (Id_map == NULL)
	{
	  /* Prevent leakage if we get a memory problem. */
	  if (id_map_old)
	    {
	      free_and_init (id_map_old);
	    }
	  err = ER_LDR_MEMORY_ERROR;
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, err, 0);
	}
      else
	{
	  for (i = Id_map_size; i < newsize; i++)
	    {
	      Id_map[i] = NULL;
	    }

	  Id_map_size = newsize;
	}
    }

  return err;
}

/*
 * ldr_assign_class_id - assign an id to a class
 *    return: NO_ERROR if successful, error code otherwise
 *    class(in): class object
 *    id(in): id for this class
 * Note:
 *    An entry will be made to the global class map.
 */
static int
ldr_assign_class_id (DB_OBJECT *class_, int id)
{
  int err;

  err = idmap_grow (id + 1);
  if (err == NO_ERROR)
    {
      Id_map[id] = class_;
    }

  return err;
}

/*
 * ldr_find_class - find a class hinting that we need the class for reading and
 * for writing instances.
 *    return: class db_object
 *    class_name(in): string
 * Note:
 *   This uses the ldr_Hint* arrays global arrays. The lock that we require
 *   is setup once in ldr_init_loader().
 */
/*
 * ldr_find_class - find the class that the rows of a class name of the object file are loaded into
 *    return: the class, NULL when there is none
 *    class_name(in): a class name of the object file
 *
 * Note: Without --repartitioning, it is the class of the name. With it, when the class is a partition, or when the
 *       name is missing and is the name of a partition (<table>__p__<partition>) of a table that exists, the rows are
 *       loaded into that table instead, as in server_class_installer::locate_class (). A partitioned table routes
 *       them to its partitions; a row of no partition fails. --repartitioning=LIST limits this to the tables of LIST
 *       and to the partition names of LIST.
 *       Unlike the server, the loader does not check a row against the partition of its name first: the server
 *       searches all partitions for the row of a partition as well (partition_prune_insert ()).
 */
static DB_OBJECT *
ldr_find_class (const char *class_name)
{
  static const char partition_infix[] = "__p__";
  DB_OBJECT *class_ = NULL;
  DB_OBJECT *target = NULL;
  const char *found_name = NULL;

  if (ldr_Current_context == NULL || ldr_Current_context->args == NULL || !ldr_Current_context->args->repartitioning)
    {
      return ldr_find_class_by_name (class_name);
    }

  class_ = ldr_find_class_by_name (class_name);
  if (class_ != NULL)
    {
      target = ldr_find_partitioned_table (class_);
      found_name = sm_get_ch_name (class_);
      if (target != NULL && found_name != NULL && ldr_is_repartition_target (target, found_name))
	{
	  return ldr_lock_class (target);
	}
      return class_;
    }

  if (class_name == NULL || class_name[0] == '\0')
    {
      return NULL;
    }

  /* a missing name: the longest part before a "__p__" that names a class, since a table name may hold "__p__";
   * searched in lower case, as the server searches the names it lowers */
  std::vector<char> lower_buf (intl_identifier_lower_string_size (class_name) + 1);
  intl_identifier_lower (class_name, lower_buf.data ());
  const std::string name (lower_buf.data ());
  const std::size_t dot = name.find ('.');
  const std::size_t name_offset = (dot != std::string::npos) ? dot + 1 : 0;

  for (std::size_t pos = name.rfind (partition_infix); pos != std::string::npos && pos > name_offset;
       pos = name.rfind (partition_infix, pos - 1))
    {
      const std::string table_name = name.substr (0, pos);

      er_clear ();
      DB_OBJECT *table = ldr_find_class_by_name (table_name.c_str ());
      if (table == NULL)
	{
	  continue;
	}

      found_name = sm_get_ch_name (table);
      if (found_name == NULL)
	{
	  break;
	}

      /* the name --repartitioning=LIST gives the partition (see ldr_resolve_repartition_tables) */
      const std::string partition_name = std::string (found_name) + name.substr (pos);

      target = ldr_find_partitioned_table (table);
      if (target == NULL)
	{
	  int partition_type = DB_NOT_PARTITIONED_CLASS;
	  if (sm_partitioned_class_type (table, &partition_type, NULL, NULL) == NO_ERROR)
	    {
	      target = table;
	    }
	}

      if (target != NULL && ldr_is_repartition_target (target, partition_name))
	{
	  /* the table itself was locked when it was found */
	  return (target == table) ? table : ldr_lock_class (target);
	}
      break;
    }

  /* nothing to load the rows into: find the name again for the error of the name itself */
  er_clear ();
  return ldr_find_class_by_name (class_name);
}

/*
 * ldr_find_partitioned_table - give the partitioned table of a partition
 *    return: the partitioned table of class_, NULL when class_ is not a partition
 *    class_(in): a class
 */
static DB_OBJECT *
ldr_find_partitioned_table (DB_OBJECT *class_)
{
  int partition_type = DB_NOT_PARTITIONED_CLASS;
  DB_OBJLIST *supers = NULL;

  if (sm_partitioned_class_type (class_, &partition_type, NULL, NULL) != NO_ERROR
      || partition_type != DB_PARTITION_CLASS)
    {
      return NULL;
    }

  supers = db_get_superclasses (class_);
  if (supers == NULL || supers->op == NULL)
    {
      return NULL;
    }

  return supers->op;
}

/*
 * ldr_is_repartition_target - tell whether --repartitioning applies to the rows of a class name of the object file
 *    return: true when --repartitioning has no list, or lists the table or the partition name
 *    table(in): the table that the rows would be loaded into
 *    partition_name(in): the partition name of the class name, as --repartitioning=LIST names a partition
 */
static bool
ldr_is_repartition_target (DB_OBJECT *table, const std::string &partition_name)
{
  const std::vector<std::string> &tables = ldr_Current_context->args->repartition_tables;
  const std::vector<std::string> &partitions = ldr_Current_context->args->repartition_partitions;

  if (tables.empty () && partitions.empty ())
    {
      return true;
    }

  /* load_db.c replaced the names of the list with the names of their classes */
  if (std::find (partitions.begin (), partitions.end (), partition_name) != partitions.end ())
    {
      return true;
    }

  const char *table_name = sm_get_ch_name (table);
  return table_name != NULL && std::find (tables.begin (), tables.end (), table_name) != tables.end ();
}

/*
 * ldr_lock_class - take the lock of the loader on a class, as ldr_find_class_by_name () does on the class it finds
 *    return: class_, NULL when it cannot be locked
 *    class_(in): a class
 */
static DB_OBJECT *
ldr_lock_class (DB_OBJECT *class_)
{
  const char *class_name = sm_get_ch_name (class_);
  LC_FIND_CLASSNAME found = LC_CLASSNAME_ERROR;

  if (class_name == NULL)
    {
      return NULL;
    }

  ldr_Hint_class_names[0] = class_name;
  found = locator_lockhint_classes (1, ldr_Hint_class_names, ldr_Hint_locks, ldr_Hint_subclasses, ldr_Hint_flags, 1,
				    NULL_LOCK);
  ldr_Hint_class_names[0] = NULL;

  return (found == LC_CLASSNAME_EXIST) ? class_ : NULL;
}

/*
 * ldr_find_class_by_name - find and lock the class of a class name of the object file
 *    return: the class, NULL when there is none
 *    class_name(in): a class name
 */
static DB_OBJECT *
ldr_find_class_by_name (const char *class_name)
{
  DB_OBJECT *class_ = NULL;
  LC_FIND_CLASSNAME found = LC_CLASSNAME_EXIST;
  char realname[DB_MAX_IDENTIFIER_LENGTH] = { '\0' };

  /* Check for internal error */
  if (class_name == NULL || class_name[0] == '\0')
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
      display_error (0);
      return NULL;
    }

  sm_user_specified_name (class_name, realname, DB_MAX_IDENTIFIER_LENGTH);

  ldr_Hint_class_names[0] = realname;

  found = locator_lockhint_classes (1, ldr_Hint_class_names, ldr_Hint_locks, ldr_Hint_subclasses, ldr_Hint_flags, 1,
				    NULL_LOCK);
  if (found == LC_CLASSNAME_EXIST)
    {
      class_ = db_find_class (class_name);

      ldr_Hint_class_names[0] = NULL;

      return class_;
    }

  /* This is the case when the loaddb utility is executed with the --no-user-specified-name option as the dba user. */
  if (db_get_client_type() == DB_CLIENT_TYPE_ADMIN_LOADDB_COMPAT_UNDER_11_2)
    {
      /* Called by ldr_sa_load or ldr_server_load to load an object file; DDL must not be executed. */
      assert (db_get_client_statement_type () == CUBRID_STMT_NONE);

      char other_class_name[DB_MAX_IDENTIFIER_LENGTH] = { '\0' };

      ldr_find_class_by_query (realname, other_class_name, DB_MAX_IDENTIFIER_LENGTH);
      if (other_class_name[0] != '\0')
	{
	  ldr_Hint_class_names[0] = other_class_name;

	  found = locator_lockhint_classes (1, ldr_Hint_class_names, ldr_Hint_locks, ldr_Hint_subclasses, ldr_Hint_flags, 1,
					    NULL_LOCK);
	  if (found == LC_CLASSNAME_EXIST)
	    {
	      class_ = db_find_class (other_class_name);

	      ldr_Hint_class_names[0] = NULL;

	      return class_;
	    }
	}
    }

  ldr_Hint_class_names[0] = NULL;

  return class_;
}

static int
ldr_find_class_by_query (const char *name, char *buf, int buf_size)
{
#define QUERY_BUF_SIZE 2048
  DB_QUERY_RESULT *query_result = NULL;
  DB_QUERY_ERROR query_error;
  DB_VALUE value;
  const char *query = NULL;
  char query_buf[QUERY_BUF_SIZE] = { '\0' };
  const char *current_schema_name = NULL;
  const char *class_name = NULL;
  char qualifier_name[DB_MAX_USER_LENGTH] = { '\0' };
  int error = NO_ERROR;

  db_make_null (&value);
  query_error.err_lineno = 0;
  query_error.err_posno = 0;

  if (name == NULL || name[0] == '\0')
    {
      ERROR_SET_WARNING (error, ER_OBJ_INVALID_ARGUMENTS);
      return error;
    }

  assert (buf != NULL);

  current_schema_name = sc_current_schema_name ();

  if (sm_qualifier_name (name, qualifier_name, DB_MAX_USER_LENGTH) != NULL)
    {
      if (strcmp (qualifier_name, current_schema_name) != 0)
	{
	  /* Additional cross-schema object lookups during an ongoing cross-schema lookup
	   * are beyond the scope of the compatibility option */
	  assert (intl_identifier_casecmp (name, qualifier_name) != 0);
	  ERROR_SET_WARNING_1ARG (error, ER_LC_UNKNOWN_CLASSNAME, name);
	  return error;
	}
    }

  class_name = sm_remove_qualifier_name (name);
  query = "SELECT [unique_name] FROM [%s] WHERE [class_name] = '%s' AND [owner].[name] != UPPER ('%s')";
  assert (QUERY_BUF_SIZE > snprintf (NULL, 0, query, CT_CLASS_NAME, class_name, current_schema_name));
  snprintf (query_buf, QUERY_BUF_SIZE, query, CT_CLASS_NAME, class_name, current_schema_name);
  assert (query_buf[0] != '\0');

  error = db_compile_and_execute_local (query_buf, &query_result, &query_error);
  if (error < NO_ERROR)
    {
      ASSERT_ERROR ();
      goto end;
    }

  error = db_query_first_tuple (query_result);
  if (error != DB_CURSOR_SUCCESS)
    {
      if (error == DB_CURSOR_END)
	{
	  ERROR_SET_WARNING_1ARG (error, ER_LC_UNKNOWN_CLASSNAME, name);
	}
      else
	{
	  ASSERT_ERROR ();
	}

      goto end;
    }

  error = db_query_get_tuple_value (query_result, 0, &value);
  if (error != NO_ERROR)
    {
      ASSERT_ERROR ();
      goto end;
    }

  if (!DB_IS_NULL (&value))
    {
      assert (STATIC_CAST (int, strlen (db_get_string (&value))) < buf_size);
      strncpy (buf, db_get_string (&value), buf_size -1);
      buf[buf_size -1] = '\0';
    }
  else
    {
      /* unique_name must not be null. */
      ASSERT_ERROR_AND_SET (error);
      goto end;
    }

  error = db_query_next_tuple (query_result);
  if (error != DB_CURSOR_END)
    {
      /* No result can be returned because unique_name is not unique. */
      buf[0] = '\0';
    }

end:
  if (query_result)
    {
      db_query_end (query_result);
      query_result = NULL;
    }

  return error;
#undef QUERY_BUF_SIZE
}

/*
 * ldr_get_class_from_id - return the class with the given 'id' from global
 * class id map
 *    return: class object
 *    id(in): class id
 */
static DB_OBJECT *
ldr_get_class_from_id (int id)
{
  DB_OBJECT *class_ = NULL;

  if (id <= Id_map_size)
    {
      class_ = Id_map[id];
    }

  return (class_);
}

/*
 * ldr_clear_context - clears any information on the class/attribute/argument
 * definitions that have been made.
 *    return: void
 *    context(out): current context
 */
static void
ldr_clear_context (LDR_CONTEXT *context)
{
  context->cls = NULL;
  context->class_name = NULL;

  context->obj = NULL;
  context->mobj = NULL;
  context->obj_pin = 0;
  context->class_pin = 0;
  context->class_type = DB_NOT_PARTITIONED_CLASS;

  context->attrs = NULL;

  context->num_attrs = 0;
  context->next_attr = 0;

  context->instance_started = 0;
  context->valid = false;

  /* verbose and periodic_commit are should be set out side this function */

  ldr_clear_err_count (context);

  /* error_total should not be reset here */

  context->inst_count = 0;
  context->inst_total = 0;
  context->flush_ignored = 0;
  context->inst_num = -1;

  // not sure the param helps, however I don't like to change the existing behavior.
  // We may remove it someday.
  context->flush_interval = prm_get_integer_value (PRM_ID_LOADDB_FLUSH_INTERVAL);
  if (context->args->periodic_commit <= context->flush_interval)
    {
      // deactive flush_interval, since it is useless for this case
      context->flush_interval = 0;
    }

  context->table = NULL;

  /* validation_only, lang_id flag should be set outside this function */

  context->collection = NULL;
  context->set_domain = NULL;

  context->constructor = NULL;
  context->arg_index = 0;
  context->max_arg = 0;
  context->method_args = NULL;
  context->arg_count = 0;

  context->id_class = NULL;
  context->attr_type = LDR_ATTRIBUTE_ANY;
}

/*
 * ldr_clear_ctor_values - let go of what the line before left in the slots
 *    context(in/out): current context
 * Note:
 *    A %constructor line converts its tokens as they arrive and construct_instance ()
 *    reads them once the method has returned an object. A converted string does not own
 *    its characters - to_db_string () points the value at the parser's token and leaves
 *    need_clear false - so once the line is done the slot holds a pointer into memory
 *    that is gone.
 *
 *    A slot the next line does not fill must not hand that on, so empty them all here.
 *    finish_line () refuses a line short of a value today, but that is a count check,
 *    not a statement about lifetimes.
 *
 *    db_value_clear () alone does not empty one: pr_clear_value () returns without
 *    touching a value whose need_clear is false, which is exactly the borrowed one, so
 *    say null after it.
 */
static void
ldr_clear_ctor_values (LDR_CONTEXT *context)
{
  int i;

  if (context == NULL || context->attrs == NULL || context->constructor == NULL)
    {
      return;
    }

  for (i = 0; i < (context->num_attrs + context->arg_count); i += 1)
    {
      db_value_clear (&context->attrs[i].ctor_val);
      db_make_null (&context->attrs[i].ctor_val);
    }
}

/*
 * ldr_clear_and_free_context - Frees up the space allocated for the attribute
 * descriptors, the argument array and the class name.
 *    return: void
 *    context(in/out): current context
 * Note:
 *   Called if we have an internal error, or when we finish processing each
 *   class.
 */
static void
ldr_clear_and_free_context (LDR_CONTEXT *context)
{
  int i;

  if (context->attrs)
    {
      for (i = 0; i < (context->num_attrs + context->arg_count); i += 1)
	{
	  db_value_clear (&context->attrs[i].ctor_val);
	  if (context->attrs[i].attdesc)
	    {
	      db_free_attribute_descriptor (context->attrs[i].attdesc);
	    }
	  context->attrs[i].attdesc = NULL;
	  delete context->attrs[i].conv_att;
	  context->attrs[i].conv_att = NULL;
	}
      free_and_init (context->attrs);
    }

  if (context->method_args)
    {
      free_and_init (context->method_args);
    }

  if (context->class_name)
    {
      free_and_init (context->class_name);
    }

  ldr_clear_context (context);
}

/*
 *                        LOADER ERROR NOTIFICATION
 *
 * There are two levels of error handling here.  When a call
 * is made to a ldr_ function, those functions will return a int
 * and use er_set to set the global error state.  For those errors,
 * we simply use db_error_string to get the text and display it.
 *
 * Other errors are detected by the action routines in this file.
 * For these, we don't use er_set since it isn't really necessary.  Instead
 * we just have message catalog entries for the error text we wish
 * to display.
 *
 */

/*
 * ldr_internal_error - handle internal error
 *    return: void
 *    context(in/out): context
 * Note:
 *    This can be called by an upper level when an error is detected
 *    and we need to reset the internal loader state.
 *    Call this when serious errors are encountered and we need to
 *    stop immediately. The caller has to return an error at once: the
 *    descriptors of the context are freed.
 */
static void
ldr_internal_error (LDR_CONTEXT *context)
{
  ldr_clear_and_free_context (context);
  ldr_abort ();
}

/*
 * display_error_line - display error line
 *    return: void
 *    adjust(in): line number adjuster
 * Note:
 *    This will display the line number of the current input file.
 *    It is intended to give error messages context within the file.
 *    Its public because there are a few places in the loader internals
 *    where we need to display messages without propogating
 *    errors back up to the action routine level.
 */
static void
display_error_line (int adjust)
{
  int lineno = 0;
  if (adjust != 0)
    {
      // In case of adjustment required, use the old behavior of using the scanner line.
      lineno = ldr_Driver->get_scanner ().lineno() + adjust;
    }
  else
    {
      // No adjustment needed, we can report the current line.
      lineno = ldr_Driver->get_start_line ();
    }

  if (lineno == 0)
    {
      // Most likely parsing hasn't started yet so we should not print the line number.
      return;
    }

  fprintf (stderr, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_LOADDB, LOADDB_MSG_LINE), lineno);
}

/*
 * display_error - ldr_ function error handler
 *    return: void
 *    adjust(in): line number adjuster
 * Note:
 *    This is called whenever one of the ldr_ functions returns
 *    an error.  In this case, a standard system error has been set
 *    and the text is obtained through db_error_string.
 */
static void
display_error (int adjust)
{
  const char *msg;

  display_error_line (adjust);
  msg = db_error_string (3);
  fprintf (stderr, "%s", msg);
  fprintf (stderr, "\n");
}

/*
 * ldr_invalid_class_error - invalid class error handler
 *    return: void
 *    context(in): context
 * Note:
 *    Called when the name of an invalid class reference was specified.
 */
static void
ldr_invalid_class_error (LDR_CONTEXT *context)
{
  display_error_line (0);
  fprintf (stderr, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_LOADDB, LOADDB_MSG_UNKNOWN_ATT_CLASS),
	   ldr_attr_name (context), ldr_class_name (context));
}

/*
 * parse_error - parse error handler
 *    return: void
 *    context(in): context
 *    token_type(in): incoming token type
 *    token(in): token string
 * Note:
 *    Called when we have some sort of parsing problem with an incoming
 *    token that made it past parser's initial level of checking.
 *    System errors have not been set.
 *    This is called by serveral of the setters.
 */
static void
parse_error (LDR_CONTEXT *context, DB_TYPE token_type, const char *token)
{
  display_error_line (0);

  /*
   * This is called when we experience an error when performing a string to
   * DB_TYPE conversion. Called via the CHECK_PARSE_ERR() macros.
   */
  fprintf (stderr, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_LOADDB, LOADDB_MSG_PARSE_ERROR), token,
	   db_get_type_name (token_type), ldr_attr_name (context), ldr_class_name (context));
}

/*
 * clist_init - Initializes the list of internal classes.
 *    return: NO_ERROR if successful, error code otherwise
 * Note:
 *    These are the classes that we don't allow to be loaded.
 */
static int
clist_init (void)
{
  DB_OBJECT *class_;

  internal_classes = NULL;

  class_ = db_find_class (AU_ROOT_CLASS_NAME);
  if (class_ != NULL)
    {
      if (ml_ext_add (&internal_classes, class_, NULL))
	{
	  assert (er_errid () != NO_ERROR);
	  return er_errid ();
	}
    }
  class_ = db_find_class (AU_USER_CLASS_NAME);
  if (class_ != NULL)
    {
      if (ml_ext_add (&internal_classes, class_, NULL))
	{
	  assert (er_errid () != NO_ERROR);
	  return er_errid ();
	}
    }
  class_ = db_find_class (AU_PASSWORD_CLASS_NAME);
  if (class_ != NULL)
    {
      if (ml_ext_add (&internal_classes, class_, NULL))
	{
	  assert (er_errid () != NO_ERROR);
	  return er_errid ();
	}
    }
  class_ = db_find_class (AU_AUTH_CLASS_NAME);
  if (class_ != NULL)
    {
      if (ml_ext_add (&internal_classes, class_, NULL))
	{
	  assert (er_errid () != NO_ERROR);
	  return er_errid ();
	}
    }
  return NO_ERROR;
}

/*
 * clist_final - free the list of internal classes
 *    return: void
 */
static void
clist_final (void)
{
  ml_ext_free (internal_classes);
  internal_classes = NULL;
}

/*
 * is_internal_class - test to see if a class is an internal class
 *    return: non-zero if this is an internal class
 *    class(in): class to examine
 */
static int
is_internal_class (DB_OBJECT *class_)
{
  return (ml_find (internal_classes, class_));
}

static void
ldr_internal_lob_sidecar_clear ()
{
  ldr_internal_lob_sidecar.clear ();
  ldr_internal_lob_sidecar_loaded = false;
  ldr_internal_lob_sidecar_available = false;
}

static int
ldr_internal_lob_sidecar_load (const std::string &object_file)
{
  int error;

  ldr_internal_lob_sidecar_clear ();
  ldr_internal_lob_sidecar_loaded = true;

  error = load_internal_lob_sidecar (object_file, ldr_internal_lob_sidecar, ldr_internal_lob_sidecar_available);
  if (error != NO_ERROR)
    {
      /* The value-level handler only reports the offending token, which says nothing about why the
       * sidecar was rejected (a charset mismatch, for instance). Surface the real message. */
      display_error (0);
    }
  return error;
}

struct ldr_internal_lob_sidecar_stream_context
{
  const internal_lob_sidecar_entry *entry = NULL;
  DB_BIGINT offset = 0;              /* bytes consumed from the sidecar payload */
};

/* Pass the sidecar payload to the LOB writer as is: a charset mismatch was rejected earlier, so no transcoding. */
static int
ldr_internal_lob_sidecar_stream_reader (void *ctx, DB_BIGINT offset, char *buf, int size)
{
  ldr_internal_lob_sidecar_stream_context *stream_ctx = (ldr_internal_lob_sidecar_stream_context *) ctx;
  int nread = 0;
  int error;

  if (stream_ctx == NULL || stream_ctx->entry == NULL || buf == NULL || size <= 0 || offset < 0)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
      return ER_GENERIC_ERROR;
    }

  error = internal_lob_sidecar_read_raw_chunk (*stream_ctx->entry, offset, buf, size, &nread);
  if (error == NO_ERROR && nread != size)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LDR_INTERNAL_LOB_SIDECAR, 0);
      return ER_LDR_INTERNAL_LOB_SIDECAR;
    }
  return error;
}

/*
 *                         LEXER ACTION ROUTINES
 *
 * These routines are, for the most part, just dispatchers.  They allow us
 * factor out the information about the form of the incoming string (i.e.,
 * we know that it's an integer, a quoted string, a numeric, or a real),
 * which allows the the function we dispatch to to make certain significant
 * optimizations (usually based on the domain of the attribute it's known to
 * be setting).
 */

/*
 * ldr_act_attr - Invokes the appropriate setter from a vector of setters
 * indexed by the parser type.
 *    return: void
 *    context(in/out): current context
 *    str(in): parser token
 *    len(in): length of token
 *    type(in): Parser type
 */
static void
ldr_act_attr (LDR_CONTEXT *context, const char *str, size_t len, data_type type)
{
  LDR_ATTDESC *attdesc;
  int err = NO_ERROR;

  CHECK_SKIP ();

  /* we have reached an invalid state, ignore the tuples */

  RETURN_IF_NOT_VALID (context);

  /*
   * A value past the last attribute. Say it for the first such value of the row only - the
   * ones after it, and the trailing brace of a collection that overflowed, are the same
   * overflow - and leave the context valid. Marking the context invalid here ignored the
   * rest of the class, not the rest of the row: start_line () does not reset an invalid
   * context, so a validation walk reported nothing for the rows after this one, and a row
   * skipped through --error-control-file took every row after it in the class along.
   * finish_line () refuses the row; nothing below reads attrs[next_attr] for it, and the
   * instance reference setters, which run before this for an @class|id value, check
   * ldr_ref_slot_exists () because next_attr may by then be past the last descriptor.
   */
  if (context->next_attr >= context->num_attrs)
    {
      if (context->next_attr == context->num_attrs && (type != LDR_COLLECTION || str != NULL))
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LDR_VALUE_OVERFLOW, 1, context->num_attrs);
	  CHECK_ERR (err, ER_LDR_VALUE_OVERFLOW);
	}
      goto error_exit;
    }

  if (context->validation_only)
    {
      switch (type)
	{
	/*
	 * For validation only simply parse the set elements, by switching
	 * to the element setter
	 */
	case LDR_COLLECTION:
	  /* ending brace of collection */
	  if (str == NULL)
	    {
	      goto error_exit;
	    }
	  else
	    {
	      return;
	    }
	/* Check validity of date/time/timestamp string during validation */
	case LDR_TIME:
	case LDR_DATE:
	case LDR_TIMESTAMP:
	case LDR_TIMESTAMPLTZ:
	case LDR_TIMESTAMPTZ:
	case LDR_DATETIME:
	case LDR_DATETIMELTZ:
	case LDR_DATETIMETZ:
	  CHECK_ERR (err, ldr_check_date_time_conversion (str, type));
	  break;
	default:
	  break;
	}
    }
  else
    {
      attdesc = &context->attrs[context->next_attr];

      /*
       * A collection the attribute does not take. The leading brace was refused and
       * said so, ldr_act_elem () dropped the elements behind it because no collection
       * was opened, and the trailing brace would say the same thing a second time. The
       * test is the one ldr_act_elem () uses, and it is still true here: the trailing
       * brace clears context->collection inside ldr_collection_db_collection (), so an
       * attribute that does take a collection still has one at this point.
       */
      if (type == LDR_COLLECTION && !LDR_IS_COLLECTION_OPEN_BRACE (str, type) && context->collection == NULL)
	{
	  goto error_exit;
	}

      /* ^u and ^c are refused outright rather than through the setter table, so the
       * table is about conversion and nothing else. The server side's table has no
       * entry for them either. */
      if (type == LDR_SYS_USER)
	{
	  CHECK_ERR (err, ldr_sys_user_db_generic (context, str, len, attdesc));
	}
      else if (type == LDR_SYS_CLASS)
	{
	  CHECK_ERR (err, ldr_sys_class_db_generic (context, str, len, attdesc));
	}
      else
	{
	  CHECK_ERR (err, ldr_store_value (context, str, len, attdesc, type));
	}
    }

error_exit:
  if (!LDR_IS_COLLECTION_OPEN_BRACE (str, type))
    {
      context->next_attr += 1;
    }
  ldr_increment_err_count (context, (err != NO_ERROR));
}

/*
 * ldr_act_elem - Invokes the appropriate converter from a set of vectored
 * converters indexed by the parser type.
 *    return: void
 *    context(in/out): current context
 *    str(in): parser token
 *    len(in): length of token
 *    type(in): Parser type
 * Note:
 *      If an object reference is encountered we need to use a special
 *      function set_new_element() to generate a collection element, since we
 *      are dealing with DB_TYPE_OIDs not DB_TYPE_OBJECT.
 *      assign_set_value(), called by set_add_element(), calls
 *      tp_domain_check(), and tp_value_cast to determine if the domains are
 *      compatible, for DB_TYPE_OID, these do not return DB_DOMAIN_COMPATIBLE
 *      for DB_OBJECT and DB_OID.
 */
static void
ldr_act_elem (LDR_CONTEXT *context, const char *str, size_t len, data_type type)
{
  DB_VALUE tempval;
  int err = NO_ERROR;

  /* we have reached an invalid state, ignore the tuples */

  RETURN_IF_NOT_VALID (context);

  db_make_null (&tempval);

  /*
   * An element of a collection that came past the last attribute. ldr_act_attr () said
   * so for the leading brace and left the context valid, so the elements behind it get
   * here on both walks. The loading walk drops them below, having no slot to put them
   * in; the validation walk must drop them too, before checking them. Otherwise it says
   * more about a row that is refused anyway, and counts what the loading walk never
   * sees: with the overflow ignored through --error-control-file, a bad date or a
   * nested set inside it refused the whole file instead of skipping the row.
   *
   * LDR_ACT_ATTR only, which is every line of the validation walk but a %constructor
   * one: ldr_act_restrict_attributes () sets LDR_ACT_CLASS_ATTR on the loading walk
   * only. A %constructor line is bounded by num_attrs + arg_count, and on the loading
   * walk a class attribute line's elements are dropped by the test below.
   */
  if (context->act_mode == LDR_ACT_ATTR && context->next_attr >= context->num_attrs)
    {
      goto error_exit;
    }

  if (context->validation_only)
    {
      switch (type)
	{
	/*
	 * For validation only simply parse the set elements, by switching
	 * to the element setter
	 */
	case LDR_COLLECTION:
	  /*
	   * Through the filter, as the loading walk refuses it. finish_line () counts a refused
	   * row of this walk, and a count stops the load, so an error --error-control-file
	   * ignores must not be counted here: the loading walk skips only this row for it.
	   */
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LDR_NESTED_SET, 0);
	  CHECK_ERR (err, ER_LDR_NESTED_SET);
	  break;
	/* Check validity of date/time/timestamp string during validation */
	case LDR_TIME:
	case LDR_DATE:
	case LDR_TIMESTAMP:
	case LDR_TIMESTAMPLTZ:
	case LDR_TIMESTAMPTZ:
	case LDR_DATETIME:
	case LDR_DATETIMELTZ:
	case LDR_DATETIMETZ:
	  CHECK_ERR (err, ldr_check_date_time_conversion (str, type));
	  break;
	default:
	  break;
	}
    }
  else
    {
      /*
       * An element only means something inside a collection that was accepted, held
       * by the attribute next_attr names. A %constructor line is the way to get here
       * without either: ldr_act_meth () refuses the leading brace, reports it and
       * steps over the slot, and the elements still arrive here behind it - with
       * next_attr moved on, possibly past the last descriptor. The brace reported the
       * error; drop the element without adding another.
       *
       * Both halves are tested. The slot bound does not follow from the open
       * collection on its own, so do not make attrs[next_attr] depend on it.
       */
      if (context->collection == NULL || context->next_attr >= context->num_attrs)
	{
	  goto error_exit;
	}

      switch (type)
	{
	case LDR_COLLECTION:
	case LDR_OID:
	case LDR_CLASS_OID:
	case LDR_SYS_USER:
	case LDR_SYS_CLASS:
	  /* Nested sets, object references and the system object references are the
	   * standalone loader's own business; the shared element table has no entry for
	   * them. ^u and ^c keep landing on ldr_null_elem () here, as they always have. */
	  CHECK_ERR (err, (* (elem_converter[type])) (context, str, len, &tempval));
	  break;
	default:
	  CHECK_ERR (err, ldr_convert_elem_value (context, str, len, type, &context->attrs[context->next_attr],
						  &tempval));
	  /*
	   * Do not use GET_DOMAIN (): this only ever runs on a collection element,
	   * and the macro's other branch reads attrs[next_attr].att->domain.
	   * On a %constructor line's argument that att is NULL.
	   */
	  CHECK_ERR (err, cubload::cast_elem_to_set_domain (context->set_domain, &tempval));
	  break;
	}
      if ((err = set_add_element (context->collection, &tempval)) == ER_SET_DOMAIN_CONFLICT)
	{
	  display_error_line (0);
	  fprintf (stderr, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_LOADDB, LOADDB_MSG_SET_DOMAIN_ERROR),
		   ldr_attr_name (context), ldr_class_name (context), db_get_type_name (db_value_type (&tempval)));
	  CHECK_ERR (err, ER_SET_DOMAIN_CONFLICT);
	}
      else
	{
	  CHECK_ERR (err, err);
	}
    }

error_exit:
  /* The element was cloned into the collection, so release whatever the conversion and the cast allocated. */
  db_value_clear (&tempval);
  ldr_increment_err_count (context, (err != NO_ERROR));
}

/*
 * ldr_skip_binary_elements - step over the elements of a collection column
 *    return: NO_ERROR, or ER_LDR_CORRUPTED_BINARY_RECORD
 *    reader(in/out): the row, positioned after col
 *    col(in): the column, nothing is done unless it is a collection
 * Note:
 *    The elements of a collection follow it as columns of their own, so a collection that is not
 *    converted still has to be read through to reach the next attribute.
 */
static int
ldr_skip_binary_elements (cubload::binary_row_reader &reader, const cubload::binary_column &col)
{
  int count = 0;
  cubload::binary_column elem;

  if (!TP_IS_SET_TYPE (col.type))
    {
      return NO_ERROR;
    }

  /* how many element columns follow is not known, so the row cannot be read any further */
  if (col.size != sizeof (count))
    {
      return reader.set_corrupted_at (col.offset);
    }

  memcpy (&count, col.data, sizeof (count));
  if (count < 0)
    {
      return reader.set_corrupted_at (col.offset);
    }

  for (int i = 0; i < count; i++)
    {
      if (reader.next (elem) != NO_ERROR)
	{
	  return ER_LDR_CORRUPTED_BINARY_RECORD;
	}

      /* unloaddb does not write nested collections, and the elements of this one would be left unread */
      if (TP_IS_SET_TYPE (elem.type))
	{
	  return reader.set_corrupted_at (elem.offset);
	}
    }

  return NO_ERROR;
}

/*
 * ldr_report_binary_error - report an error of a binary section row that belongs to no attribute
 *    return: void
 *    context(in/out): current context
 *    error(in): the error, already set
 */
static void
ldr_report_binary_error (LDR_CONTEXT *context, int error)
{
  int err = NO_ERROR;

  CHECK_ERR (err, error);

error_exit:
  ldr_increment_err_count (context, (err != NO_ERROR));
}

/*
 * ldr_binary_store_slot - the store slot a value of a binary section row is written through
 *    return: the slot, or NULL to store the value through the object template
 *    attdesc(in): descriptor of the attribute being set
 *    val(in): the value, already in the attribute's domain (binary_to_db_value ())
 * Note:
 *    A value of the text form is written the way ldr_act_add_attr () set up the slot of its token:
 *    straight into the instance image (setmem) for the token that names the attribute's own type,
 *    through the object template (obj_desc_set ()) otherwise. A binary value carries no token, but
 *    it reaches the attribute in the attribute's domain, which is what the token of that domain
 *    makes of it. So it takes the slot of that token and is written the same way. A domain no
 *    token names directly, NUMERIC or BIT for instance, keeps the template, as it does in the text
 *    form.
 */
static const LDR_STORE_SPEC *
ldr_binary_store_slot (LDR_ATTDESC *attdesc, const DB_VALUE *val)
{
  DB_TYPE dom_type = TP_DOMAIN_TYPE (attdesc->att->domain);
  data_type token;

  if (db_value_type (val) != dom_type)
    {
      return NULL;
    }

  switch (dom_type)
    {
    case DB_TYPE_SHORT:
    case DB_TYPE_INTEGER:
    case DB_TYPE_BIGINT:
      token = LDR_INT;
      break;
    case DB_TYPE_FLOAT:
      token = LDR_FLOAT;
      break;
    case DB_TYPE_DOUBLE:
      token = LDR_DOUBLE;
      break;
    case DB_TYPE_DATE:
      token = LDR_DATE;
      break;
    case DB_TYPE_TIME:
      token = LDR_TIME;
      break;
    case DB_TYPE_TIMESTAMP:
      token = LDR_TIMESTAMP;
      break;
    case DB_TYPE_TIMESTAMPLTZ:
      token = LDR_TIMESTAMPLTZ;
      break;
    case DB_TYPE_TIMESTAMPTZ:
      token = LDR_TIMESTAMPTZ;
      break;
    case DB_TYPE_DATETIME:
      token = LDR_DATETIME;
      break;
    case DB_TYPE_DATETIMELTZ:
      token = LDR_DATETIMELTZ;
      break;
    case DB_TYPE_DATETIMETZ:
      token = LDR_DATETIMETZ;
      break;
    case DB_TYPE_CHAR:
    case DB_TYPE_VARCHAR:
      token = LDR_STR;
      break;
    case DB_TYPE_MONETARY:
      token = LDR_MONETARY;
      break;
    case DB_TYPE_BFILE:
    case DB_TYPE_CFILE:
      token = LDR_ELO_EXT;
      break;
    default:
      return NULL;
    }

  const LDR_STORE_SPEC *slot = &attdesc->store[token];
  if (slot->handler != NULL || !slot->direct)
    {
      return NULL;
    }

  return slot;
}

/*
 * ldr_act_binary_value - store one column of a binary section row
 *    return: void
 *    context(in/out): current context
 *    reader(in/out): the row, positioned after col. A collection reads its elements from it
 *    col(in): the column
 * Note:
 *    The counterpart of ldr_act_attr () for a row unloaddb --data-format wrote. The value is
 *    built by binary_to_db_value (), which the server side uses as well, and handed to the sink
 *    a collection goes to on a text line, see ldr_collection_db_collection ().
 */
static void
ldr_act_binary_value (LDR_CONTEXT *context, cubload::binary_row_reader &reader, const cubload::binary_column &col)
{
  LDR_ATTDESC *attdesc;
  DB_VALUE val;
  int err = NO_ERROR;
  int conv_err;

  db_make_null (&val);

  if (context->next_attr >= context->num_attrs)
    {
      context->valid = false;
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LDR_VALUE_OVERFLOW, 1, context->num_attrs);
      CHECK_ERR (err, ER_LDR_VALUE_OVERFLOW);
      goto error_exit;
    }

  if (context->validation_only)
    {
      /* there are no attribute descriptors to convert with, see ldr_act_add_attr () */
      CHECK_ERR (err, ldr_skip_binary_elements (reader, col));
      goto error_exit;
    }

  attdesc = &context->attrs[context->next_attr];

  conv_err = cubload::binary_to_db_value (reader, col, attdesc->conv_att, attdesc->collection_domain, &val);
  if (conv_err == ER_OBJ_ATTRIBUTE_CANT_BE_NULL)
    {
      /* name the class as well, see ldr_convert_value () */
      char class_attr[DB_MAX_IDENTIFIER_LENGTH * 2];

      snprintf (class_attr, DB_MAX_IDENTIFIER_LENGTH * 2, "%s.%s", context->class_name, attdesc->att->header.name);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, conv_err, 1, class_attr);
    }

  ENSURE_ERR_SET (conv_err);
  CHECK_ERR (err, conv_err);

  if (conv_err != NO_ERROR)
    {
      /* --error-control-file ignores the error and the instance is skipped, there is no value to store */
      goto error_exit;
    }

  if (context->attr_type != LDR_ATTRIBUTE_ANY)
    {
      CHECK_ERR (err, ldr_sink_class_object (context, attdesc->att, &val));
    }
  else if (DB_IS_NULL (&val))
    {
      /* what a NULL token of the text form does, see ldr_act_add_attr () */
      CHECK_ERR (err, ldr_null_db_generic (context, NULL, 0, attdesc));
    }
  else
    {
      const LDR_STORE_SPEC *slot = ldr_binary_store_slot (attdesc, &val);

      if (slot != NULL)
	{
	  CHECK_ERR (err, ldr_sink_instance (context, attdesc, &val, slot->direct, slot->bound_bit));
	}
      else
	{
	  CHECK_ERR (err, ldr_generic (context, &val));
	}
    }

error_exit:
  /* a collection is not freed by this, it was handed to the object, see ldr_collection_db_collection () */
  db_value_clear (&val);
  context->next_attr += 1;
  ldr_increment_err_count (context, (err != NO_ERROR));
}

/*
 * ldr_act_meth - set up the attr desc for an instance generated via a
 * constructor.
 *    return: void
 *    context(in/out): current context
 *    str(in): parser token
 *    len(in): length of token
 *    type(in): Parser type
 * Note:
 *      This simulates the parse phase here.
 */
static void
ldr_act_meth (LDR_CONTEXT *context, const char *str, size_t len, data_type type)
{
  int err = NO_ERROR;
  LDR_ATTDESC *attdesc = NULL;

  /* we have reached an invalid state, ignore the tuples */

  RETURN_IF_NOT_VALID (context);

  if ((context->next_attr) >= (context->num_attrs + context->arg_count))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LDR_UNEXPECTED_ARGUMENT, 1, context->arg_count);
      CHECK_ERR (err, ER_LDR_UNEXPECTED_ARGUMENT);
      /*
       * Leave even when the error stands no longer. context->attrs holds one
       * descriptor per attribute and per argument, and next_attr has run past the
       * last one, so there is nothing below to convert into. CHECK_ERR only jumps
       * for an error that is still an error; when --error-control-file ignores
       * this one it marks the line to be skipped and falls through, and falling
       * through here reads off the end of the array.
       */
      goto error_exit;
    }

  /*
   * A collection on a %constructor line is refused here, and said so. Its braces and
   * elements do not line up with the slots the way an attribute's do.
   *
   * The slot taken at error_exit below is the whole cost of it: process_values () drops
   * the trailing brace in this mode and ldr_act_elem () drops the elements, so the
   * collection takes exactly what any other value takes. Refuse it here rather than
   * leaving it to the count check at the end of the line.
   *
   * Refuse it before the validation-only bail-out below, because this is the shape of
   * the line rather than the value in it, and --data-file-check-only answers "will
   * this file load".
   *
   * Only a run whose whole job is to check says it there. An ordinary load walks the
   * file twice - once to check the syntax, once to load - and the second walk names
   * the attribute and its domain, which a validation walk cannot: it resolves no
   * class, so it builds no attribute descriptors. Saying it on both walks would
   * print the same refusal twice, the first time without the names.
   */
  if (type == LDR_COLLECTION)
    {
      if (!context->validation_only || (context->args != NULL && context->args->syntax_check))
	{
	  TP_DOMAIN *att_domain = NULL;

	  if (!context->validation_only && context->attrs != NULL
	      && context->attrs[context->next_attr].att != NULL)
	    {
	      att_domain = context->attrs[context->next_attr].att->domain;
	    }

	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LDR_UNEXPECTED_SET, 3, ldr_attr_name (context),
		  ldr_class_name (context), (att_domain != NULL) ? att_domain->type->name : "");
	  CHECK_ERR (err, ER_LDR_UNEXPECTED_SET);
	}

      goto error_exit;
    }

  CHECK_VALIDATION_ONLY (context);

  attdesc = &context->attrs[context->next_attr];

  /*
   * Convert the token now and keep the value. The instance the constructor
   * returns does not exist yet, so the setters cannot run here - they write
   * into its memory image. construct_instance () writes these values once the
   * object is back.
   */
  db_value_clear (&attdesc->ctor_val);

  if (context->next_attr >= context->arg_index)
    {
      /*
       * A constructor argument. Arguments carry no domain of their own, so
       * they take their natural type and db_send_argarray () coerces them
       * positionally against the method signature.
       *
       * TODO CBRD-21654 send this through ldr_convert_elem_value () as well. It is the
       * last caller that hands every type to elem_converter [], and it is what keeps the
       * standalone copies of the date, time, bit string, float, double and integer
       * conversions alive. The slot's conv_att is already NULL, which the shared table
       * takes - ldr_str_elem () passes NULL to it today. Measure first: ldr_float_elem ()
       * and ldr_bstr_elem () read GET_DOMAIN () to name a type and to pick a cast target,
       * and ldr_int_elem () has its own path for a digit string too long for a BIGINT, so
       * the message or the code a bad argument reports can move.
       */
      int conv_err = (* (elem_converter[type])) (context, str, len, &attdesc->ctor_val);

      ENSURE_ERR_SET (conv_err);
      CHECK_ERR (err, conv_err);
    }
  else if (type == LDR_OID || type == LDR_CLASS_OID)
    {
      /*
       * An object reference. It is the standalone loader's own business and the
       * shared table has no entry for it, so it would come back a domain conflict
       * from ldr_convert_value (). An ordinary attribute reaches the reference
       * through store[type].handler in ldr_store_value (); a %constructor line
       * does not go through that, so name the element converter here the way
       * ldr_act_class_attr () does. obj_desc_set () coerces the value against the
       * attribute domain once construct_instance () applies it.
       */
      int conv_err = (* (elem_converter[type])) (context, str, len, &attdesc->ctor_val);

      ENSURE_ERR_SET (conv_err);
      CHECK_ERR (err, conv_err);
    }
  else
    {
      /* An attribute of the instance, so the attribute domain applies. */
      CHECK_ERR (err,
		 ldr_convert_value (context, str, len, attdesc, type, attdesc->store[type].name_attr,
				    &attdesc->ctor_val));
    }

error_exit:
  context->next_attr += 1;
  ldr_increment_err_count (context, (err != NO_ERROR));
}

/*
 * ldr_mismatch -  always error handler.
 *    return: ER_OBJ_DOMAIN_CONFLICT
 *    context(in): not used
 *    str(in): not used
 *    len(in): not used
 *    att(in): attribute
 */
static int
ldr_mismatch (LDR_CONTEXT *context, const char *str, size_t len, LDR_ATTDESC *attdesc)
{
  SM_ATTRIBUTE *att = attdesc->att;
  int err;

  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OBJ_DOMAIN_CONFLICT, 1, att->header.name);
  CHECK_ERR_QUIET (err, ER_OBJ_DOMAIN_CONFLICT);
error_exit:
  return err;
}

/*
 * ldr_ignore - always ignoring handler.
 *    return: ER_OBJ_DOMAIN_CONFLICT
 *    context(in): not used
 *    str(in): not used
 *    len(in): not used
 *    att(in): not used
 */
static int
ldr_ignore (LDR_CONTEXT *context, const char *str, size_t len, LDR_ATTDESC *attdesc)
{
  /*
   * No need to set an error here, we've already issued a message when we were
   * studying the attribute in ldr_act_add_attr().  Just return an error code
   * so that the caller will increment context->err_count, causing us to
   * skip the row rather than flush it.
   */
  return ER_OBJ_DOMAIN_CONFLICT;
}

/*
 * ldr_generic - set attribute value
 *    return: NO_ERROR if successful, error code otherwise
 *    context(in): context
 *    value(in): DB_VALUE
 */
static int
ldr_generic (LDR_CONTEXT *context, DB_VALUE *value)
{
  int err;

  CHECK_ERR_QUIET (err, obj_desc_set (context->obj, context->attrs[context->next_attr].attdesc, value));
error_exit:
  return err;
}

/*
 * ldr_fetch_att - refresh attdesc->att from the class descriptor, and with it the
 *                 mode neutral copy the converters read
 *    return: NO_ERROR or an error code
 *    context(in): loader context, for the class
 *    attdesc(in/out): descriptor to refresh
 * Note:
 *    These two must not be done separately. conv_att is derived from att, so a
 *    caller that re-fetches one without the other leaves the converters looking
 *    at the attribute from before the re-fetch, with no error to show for it.
 */
static int
ldr_fetch_att (LDR_CONTEXT *context, LDR_ATTDESC *attdesc)
{
  SM_CLASS *class_ = NULL;
  SM_COMPONENT **comp_ptr = (SM_COMPONENT **) (&attdesc->att);
  const SM_ATTRIBUTE *att_before = attdesc->att;
  int err = sm_get_descriptor_component (context->cls, attdesc->attdesc, 1 /* for update */, &class_, comp_ptr);

  if (err != NO_ERROR)
    {
      return err;
    }

  if (attdesc->att == att_before && attdesc->conv_att != NULL)
    {
      /*
       * The same attribute came back, so the copy still describes it. Worth asking:
       * construct_instance () calls this for every attribute of every %constructor
       * row, and rebuilding means a delete and a new each time.
       */
      return NO_ERROR;
    }

  return ldr_refresh_conv_att (attdesc);
}

/*
 * ldr_convert_elem_value - turn a collection element token into a DB_VALUE
 *    return: NO_ERROR or an error code
 *    context(in):
 *    str(in): token text
 *    len(in): token length
 *    type(in): parser type of the token
 *    attdesc(in): descriptor the token belongs to. For a collection element this is
 *                 the collection attribute
 *    val(out): converted value
 * Note:
 *    Uses the shared element table, which the server side uses as well. The
 *    attribute is passed for error messages only - the element converters build the
 *    literal's natural type and never look at a target domain.
 *    It is taken as an argument rather than read from context->next_attr because the constructor
 *    argument path has no attribute descriptor of its own and cannot use this.
 */
static int
ldr_convert_elem_value (LDR_CONTEXT *context, const char *str, size_t len, data_type type, LDR_ATTDESC *attdesc,
			DB_VALUE *val)
{
  int err = NO_ERROR;

  db_make_null (val);
  CHECK_PARSE_ERR_QUIET (err, cubload::get_elem_conv_func (type) (str, len, attdesc->conv_att, val), context,
			 get_token_db_type (type), str);

error_exit:
  return err;
}

/*
 * ldr_convert_value - turn the token into a DB_VALUE with the shared converter
 *    return: NO_ERROR or an error code
 *    context(in):
 *    str(in): token text
 *    len(in): token length
 *    attdesc(in): descriptor of the attribute being set
 *    type(in): parser type of the token
 *    name_attr(in): a failure names the token and the attribute (see LDR_STORE_SPEC)
 *    val(out): converted value
 * Note:
 *    This replaces the ldr_*_elem () calls that used to sit in front of every
 *    setter. The conversion is the one the server side already uses, so the two
 *    modes cannot drift apart any more.
 *
 *    The failure is reported here and the error is still returned, because the
 *    caller's CHECK_ERR says only what went wrong, not what it was reading or
 *    where it was putting it. The type named is the attribute's, which is what
 *    the ldr_*_elem () functions this replaced passed in all but two places.
 */
static int
ldr_convert_value (LDR_CONTEXT *context, const char *str, size_t len, LDR_ATTDESC *attdesc, data_type type,
		   bool name_attr, DB_VALUE *val)
{
  DB_TYPE dom_type = TP_DOMAIN_TYPE (attdesc->att->domain);

  int err;

  db_make_null (val);

  err = cubload::get_conv_func (type, dom_type) (str, len, attdesc->conv_att, val);
  if (err == NO_ERROR)
    {
      /*
       * A conversion that succeeded can still have built a null, and a NOT NULL column
       * cannot take it. Ask here rather than inside the conversion: only the pairs that
       * fall back to the engine's cast went through check_not_null () before, so a
       * CHAR or VARCHAR column - which has a converter of its own - took the empty
       * string as a null and stored it.
       */
      err = cubload::check_not_null (attdesc->conv_att, val);
      if (err == NO_ERROR)
	{
	  return NO_ERROR;
	}
    }

  ENSURE_ERR_SET (err);

  if (err == ER_OBJ_ATTRIBUTE_CANT_BE_NULL)
    {
      /*
       * Qualify the attribute, the way the rest of the loader names it. The shared
       * converter has the attribute but not the class it belongs to - cubload::attribute
       * carries no class name - so it says the bare name. ldr_null_db_generic () spells
       * out class.attribute for a NULL token and the server loader does the same in
       * process_generic_constant (); this path was the only one left saying it another
       * way, and it is reached by a %constructor line's NULL and by an empty string the
       * cast turns into one under oracle_style_empty_string.
       *
       * Say it again rather than earlier: the converter has to report something of its
       * own, or er_filter_errid () below reads the silence as success.
       */
      char class_attr[DB_MAX_IDENTIFIER_LENGTH * 2];

      snprintf (class_attr, DB_MAX_IDENTIFIER_LENGTH * 2, "%s.%s", context->class_name, attdesc->att->header.name);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, err, 1, class_attr);
    }

  if (er_filter_errid (false) == NO_ERROR)
    {
      return err;
    }

  if (name_attr && err != ER_OBJ_ATTRIBUTE_CANT_BE_NULL)
    {
      /*
       * Name the token and the attribute. The engine's own message is left to the
       * caller, which prints it once for the row; saying it here as well would only
       * repeat it, since nothing between here and there adds to it.
       *
       * Not for a null the column refuses. The token parsed; it is the constraint that
       * turned it down, and "Error parsing '' as a 'character' value" would say the
       * opposite. The caller's message names the attribute anyway.
       */
      parse_error (context, dom_type, str);
    }

  return err;
}

/*
 * Value sinks
 *
 *    A converted value has three destinations, one function each: the workspace
 *    instance being built (ldr_sink_instance ()), the class object that holds class
 *    and shared attributes (ldr_sink_class_object ()), and, on the server side in
 *    load_server_loader.cpp, the heap attribute info (server_object_loader::
 *    sink_heap ()).
 *
 *    Whoever converts a value hands it to a sink and stops there, so it needs to know
 *    nothing about where the value lands.
 */

/*
 * ldr_sink_instance - the instance being built takes the value
 *    return: NO_ERROR or an error code
 *    context(in):
 *    attdesc(in): descriptor of the attribute being set
 *    val(in): the converted value
 *    direct(in): write the attribute's memory image directly, rather than
 *                going through the object template
 *    bound_bit(in): for a direct write, whether the attribute carries a bound
 *                   bit. Variable length attributes do not.
 * Note:
 *    ldr_act_add_attr () sets direct per (attribute domain, token type), and it is not
 *    "the token type that names the attribute's type". It keeps the write each pair
 *    already had: the ldr_*_db_* functions that called setmem () are the direct slots,
 *    and the ones that went through ldr_generic () are the rest.
 *
 *    So a FLOAT or DOUBLE column takes LDR_INT, LDR_NUMERIC, LDR_DOUBLE and LDR_FLOAT
 *    alike, because ldr_real_db_float () and ldr_real_db_double () served all four and
 *    wrote the image. A NUMERIC column takes none of them, and BIT and VARBIT take
 *    neither of their own literals, because those went through the template.
 */
static int
ldr_sink_instance (LDR_CONTEXT *context, LDR_ATTDESC *attdesc, DB_VALUE *val, bool direct, bool bound_bit)
{
  SM_ATTRIBUTE *att = attdesc->att;
  char *mem;
  int err;

  if (!direct)
    {
      return ldr_generic (context, val);
    }

  mem = context->mobj + att->offset;
  err = att->domain->type->setmem (mem, att->domain, val);
  if (err == NO_ERROR && bound_bit)
    {
      OBJ_SET_BOUND_BIT (context->mobj, att->storage_order);
    }

  return err;
}

/*
 * ldr_store_value - convert the token and put it where the slot says
 *    return: NO_ERROR or an error code
 *    context(in):
 *    str(in): token text
 *    len(in): token length
 *    attdesc(in): descriptor of the attribute being set
 *    type(in): parser type of the token
 * Note:
 *    The one place a token turns into a stored value. What used to be spread
 *    over the ldr_*_db_* wrappers is now read out of the slot: which
 *    conversion, and which of the instance sink's two writes.
 */
static int
ldr_store_value (LDR_CONTEXT *context, const char *str, size_t len, LDR_ATTDESC *attdesc, data_type type)
{
  const LDR_STORE_SPEC *slot = &attdesc->store[type];
  DB_VALUE val;
  int err;
  int conv_err;

  if (slot->handler != NULL)
    {
      return (* (slot->handler)) (context, str, len, attdesc);
    }

  conv_err = ldr_convert_value (context, str, len, attdesc, type, slot->name_attr, &val);

  CHECK_ERR_QUIET (err, conv_err);

  if (conv_err != NO_ERROR)
    {
      /*
       * The conversion failed and the user asked for that error to be ignored, so
       * CHECK_ERR_QUIET above cleared err and marked the instance to be skipped.
       * There is still no value to store.
       * Going on to the sink would write the null that
       * ldr_convert_value () left behind, and a NOT NULL column answers that with
       * ER_OBJ_ATTRIBUTE_CANT_BE_NULL - an error the user never asked to ignore, which
       * ends the whole load.
       * Stop here and let the row be skipped.
       */
      goto error_exit;
    }

  CHECK_ERR_QUIET (err, ldr_sink_instance (context, attdesc, &val, slot->direct, slot->bound_bit));

error_exit:
  /*
   * Clear either way. A direct store does not hand the value's memory to the
   * instance image - setmem () copies, and mr_setmem_elo () deep copies the
   * locator and the meta data into a DB_ELO of its own - so whatever the
   * converter allocated is still ours to free.
   */
  db_value_clear (&val);

  return err;
}

/*
 * ldr_null_elem - set db value to null
 *    return: NO_ERROR
 *    context(in):
 *    str(in): not used
 *    len(in): not used
 *    val(out): DB_VALUE
 */
static int
ldr_null_elem (LDR_CONTEXT *context, const char *str, size_t len, DB_VALUE *val)
{
  db_make_null (val);
  return NO_ERROR;
}

/*
 * ldr_null_db_generic - set attribute value to null
 *    return:
 *    context(in): context
 *    str(in): not used
 *    len(in): not used
 *    att(att): memory representation of attribute
 */
static int
ldr_null_db_generic (LDR_CONTEXT *context, const char *str, size_t len, LDR_ATTDESC *attdesc)
{
  return ldr_null_instance_attr (context, attdesc->att);
}

/*
 * ldr_null_instance_attr - set an instance attribute to NULL
 *    return: NO_ERROR if successful, error code otherwise
 *    context(in/out): context
 *    att(in): attribute of the current class
 */
static int
ldr_null_instance_attr (LDR_CONTEXT *context, SM_ATTRIBUTE *att)
{
  int err = NO_ERROR;
  char *mem;

  if (att->flags & SM_ATTFLAG_NON_NULL)
    {
      char class_attr[DB_MAX_IDENTIFIER_LENGTH * 2];

      snprintf (class_attr, DB_MAX_IDENTIFIER_LENGTH * 2, "%s.%s", context->class_name, att->header.name);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OBJ_ATTRIBUTE_CANT_BE_NULL, 1, class_attr);
      CHECK_ERR_QUIET (err, ER_OBJ_ATTRIBUTE_CANT_BE_NULL);
    }
  else
    {
      mem = context->mobj + att->offset;
      CHECK_ERR_QUIET (err, att->domain->type->setmem (mem, att->domain, NULL));
      if (!att->domain->type->variable_p)
	{
	  OBJ_CLEAR_BOUND_BIT (context->mobj, att->storage_order);
	}
    }

error_exit:
  return err;
}

/*
 * ldr_sink_class_object - the class object takes the value
 *    return: NO_ERROR if successful, error code otherwise
 *    context(in/out): context
 *    att(in): memory representation of attribute
 *    val(in): value to set
 * Note:
 *    Class and shared attributes live on the class, not on an instance,
 *    so they go through obj_set () and obj_set_shared () rather than the instance image,
 *    and a DEFAULT clause changes the attribute's default instead.
 */
static int
ldr_sink_class_object (LDR_CONTEXT *context, SM_ATTRIBUTE *att, DB_VALUE *val)
{
  int err = NO_ERROR;

  if (att->header.name_space == ID_SHARED_ATTRIBUTE)
    {
      CHECK_ERR_QUIET (err, obj_set_shared (context->cls, att->header.name, val));
    }
  else if (att->header.name_space == ID_CLASS_ATTRIBUTE)
    {
      CHECK_ERR_QUIET (err, obj_set (context->cls, att->header.name, val));
    }
  else if (context->attr_type == LDR_ATTRIBUTE_DEFAULT)
    {
      CHECK_ERR_QUIET (err, db_change_default (context->cls, att->header.name, val));
    }

error_exit:
  return err;
}

/*
 * ldr_act_class_attr -
 *    return:
 *    context():
 *    str():
 *    len():
 *    type():
 */
static void
ldr_act_class_attr (LDR_CONTEXT *context, const char *str, size_t len, data_type type)
{
  int err = NO_ERROR;
  DB_VALUE src_val, dest_val, *val;
  TP_DOMAIN *domain;

  /* we have reached an invalid state, ignore the tuples */

  RETURN_IF_NOT_VALID (context);

  db_make_null (&src_val);
  db_make_null (&dest_val);

  CHECK_VALIDATION_ONLY (context);

  /*
   * A value past the last attribute, said once per line and leaving the context valid, as
   * ldr_act_attr () does and for the same reason: an invalid context is not reset by
   * start_line (), so with the overflow ignored through --error-control-file every
   * following line of the block was dropped without a word. Only the loading walk gets
   * here; the validation walk reads a class attribute line through ldr_act_attr (), see
   * ldr_act_restrict_attributes (). No descriptor is left to read; ldr_act_meth () explains.
   */
  if (context->next_attr >= context->num_attrs)
    {
      if (context->next_attr == context->num_attrs && (type != LDR_COLLECTION || str != NULL))
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LDR_VALUE_OVERFLOW, 1, context->num_attrs);
	  CHECK_ERR (err, ER_LDR_VALUE_OVERFLOW);
	}
      goto error_exit;
    }

  if (type == LDR_COLLECTION)
    {
      if (context->attrs[context->next_attr].collection_domain == NULL)
	{
	  /*
	   * Name the attribute before the context is marked invalid. ldr_attr_name ()
	   * answers the empty string once context->valid is false, and this message is
	   * the only place the user is told which attribute refused the collection.
	   */
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OBJ_DOMAIN_CONFLICT, 1, ldr_attr_name (context));
	  CHECK_CONTEXT_VALIDITY (context, true);
	  CHECK_ERR (err, ER_OBJ_DOMAIN_CONFLICT);
	}
      CHECK_ERR (err, ldr_collection_db_collection (context, str, len, &context->attrs[context->next_attr]));
    }
  else
    {
      if (type == LDR_OID || type == LDR_CLASS_OID || type == LDR_SYS_USER || type == LDR_SYS_CLASS)
	{
	  /* Object references are the SA loader's own; the shared table has none. */
	  CHECK_ERR (err, (* (elem_converter[type])) (context, str, len, &src_val));
	}
      else
	{
	  CHECK_ERR (err, ldr_convert_elem_value (context, str, len, type,
						  &context->attrs[context->next_attr], &src_val));
	}
      GET_DOMAIN (context, domain);
      CHECK_ERR (err, db_value_domain_init (&dest_val, TP_DOMAIN_TYPE (domain), domain->precision, domain->scale));

      val = &dest_val;
      /* tp_value_cast does not handle DB_TYPE_OID coersions, simply use the value returned by the elem converter. */
      if (type == LDR_OID || type == LDR_CLASS_OID)
	{
	  if (TP_DOMAIN_TYPE (domain) == DB_TYPE_OBJECT)
	    {
	      val = &src_val;
	    }
	  else
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OBJ_DOMAIN_CONFLICT, 1, ldr_attr_name (context));
	      CHECK_ERR (err, ER_OBJ_DOMAIN_CONFLICT);
	    }
	}
      else if (tp_value_cast (&src_val, &dest_val, domain, false))
	{
	  if (er_errid () != ER_OUT_OF_VIRTUAL_MEMORY)
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OBJ_DOMAIN_CONFLICT, 1, ldr_attr_name (context));
	    }
	  /* The row level, so this one says the engine's message itself. */
	  CHECK_PARSE_ERR (err, er_errid (), context, TP_DOMAIN_TYPE (domain), str);
	}
      CHECK_ERR (err, ldr_sink_class_object (context, context->attrs[context->next_attr].att, val));
    }

error_exit:
  /* The class object keeps its own copy, so release whatever the conversion and the cast allocated. */
  db_value_clear (&src_val);
  db_value_clear (&dest_val);
  if (!LDR_IS_COLLECTION_OPEN_BRACE (str, type))
    {
      context->next_attr += 1;
    }
  ldr_increment_err_count (context, (err != NO_ERROR));
}

/*
 * ldr_sys_user_db_generic -
 *    return:
 *    context():
 *    str():
 *    len():
 *    att():
 */
static int
ldr_sys_user_db_generic (LDR_CONTEXT *context, const char *str, size_t len, LDR_ATTDESC *attdesc)
{
  display_error_line (0);
  fprintf (stderr, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_LOADDB, LOADDB_MSG_UNAUTHORIZED_CLASS),
	   CT_USER_NAME);
  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
  ldr_increment_err_count (context, 1);
  return (ER_GENERIC_ERROR);
}

/*
 * ldr_sys_class_db_generic -
 *    return:
 *    context():
 *    str():
 *    len():
 *    att():
 */
static int
ldr_sys_class_db_generic (LDR_CONTEXT *context, const char *str, size_t len, LDR_ATTDESC *attdesc)
{
  display_error_line (0);
  fprintf (stderr, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_LOADDB, LOADDB_MSG_UNAUTHORIZED_CLASS),
	   "*system class*");
  CHECK_CONTEXT_VALIDITY (context, true);

  ldr_increment_err_count (context, 1);
  return (NO_ERROR);
}

/*
 *  INT SETTERS
 *
 *  These are reached when the lexer hands an int constant to LDR_INT.  They
 *  probably only make sense for int, float, double, and numeric types.  An
 *  "int" string is known to consist only of digits with an optional preceding
 *  sign character.
 *
 *  Right now we don't have a special handler for DB_TYPE_SHORT attributes.
 *  We may want to build one if they turn out to be prevalent.  That handler
 *  would have to be on the lookout for overflow situations.  (For that
 *  matter, the int conversion maybe ought to look out for it too.)
 */

/*
 * ldr_int_elem -
 *    return:
 *    context():
 *    str():
 *    len():
 *    val():
 */
static int
ldr_int_elem (LDR_CONTEXT *context, const char *str, size_t len, DB_VALUE *val)
{
  int err = NO_ERROR;
  int result = 0;

  /*
   * Watch out for really long digit strings that really are being
   * assigned into a DB_TYPE_NUMERIC attribute; they can hold more than a
   * standard integer can, and calling atol() on that string will lose
   * data.
   * Is there some better way to test for this condition?
   */
  if (len < MAX_DIGITS_FOR_INT || (len == MAX_DIGITS_FOR_INT && (str[0] == '0' || str[0] == '1')))
    {
      val->domain = ldr_int_tmpl.domain;
      result = parse_int (&val->data.i, str, 10);
      if (result != 0)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_IT_DATA_OVERFLOW, 1, db_get_type_name (DB_TYPE_INTEGER));
	  CHECK_PARSE_ERR_QUIET (err, ER_IT_DATA_OVERFLOW, context, DB_TYPE_INTEGER, str);
	}
    }
  else if (len < MAX_DIGITS_FOR_BIGINT || (len == MAX_DIGITS_FOR_BIGINT && str[0] != '9'))
    {
      val->domain = ldr_bigint_tmpl.domain;
      result = parse_bigint (&val->data.bigint, str, 10);
      if (result != 0)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_IT_DATA_OVERFLOW, 1, db_get_type_name (DB_TYPE_BIGINT));
	  CHECK_PARSE_ERR_QUIET (err, ER_IT_DATA_OVERFLOW, context, DB_TYPE_BIGINT, str);
	}
    }
  else
    {
      DB_NUMERIC num;
      DB_BIGINT tmp_bigint;
      bool is_value_negative = false;

      numeric_coerce_dec_str_to_num (str, num.d.buf, &is_value_negative);
      if (numeric_coerce_num_to_bigint (num.d.buf, 0, &tmp_bigint, is_value_negative) != NO_ERROR)
	{
	  int precision = (int) len - (str[0] == '+' || str[0] == '-');
	  if (precision > DB_MAX_NUMERIC_PRECISION)
	    {
	      precision = DB_MAX_NUMERIC_PRECISION;
	    }

	  CHECK_PARSE_ERR_QUIET (err, db_value_domain_init (val, DB_TYPE_NUMERIC, precision, 0), context, DB_TYPE_BIGINT, str);
	  CHECK_PARSE_ERR_QUIET (err, db_value_put (val, DB_TYPE_C_CHAR, (char *) str, (int) len), context, DB_TYPE_BIGINT, str);
	}
      else
	{
	  val->domain = ldr_bigint_tmpl.domain;
	  val->data.bigint = tmp_bigint;
	}
    }

error_exit:
  return err;
}

/*
 *  STRING SETTERS
 *
 *  These functions (ldr_str_db_*) are called when quoted strings are
 *  processed by the lexer.  They probably only make sense for char, varchar,
 *  bit, and varbit domains.
 *
 *  WARNING:  these functions cheat and assume a char-is-a-byte model, which
 *  won't work when dealing with non-ASCII (or non-Latin, at least) charsets.
 *  We'll need new versions to cope with those other charsets, but DON'T ADD
 *  CHARSET TESTING INTO THE BODIES OF THESE FUNCTIONS.  Move those tests WAY
 *  out into the initialization code, and initialize function pointers to
 *  point to fast (ASCII) or slow (e.g., S-JIS) versions.
 */

/*
 * ldr_str_elem -
 *    return:
 *    context():
 *    str():
 *    len():
 *    val():
 */
static int
ldr_str_elem (LDR_CONTEXT *context, const char *str, size_t len, DB_VALUE *val)
{
  int err = NO_ERROR;

  // same with to_db_string (), which reads no attribute - a %constructor
  // argument slot has none (att and conv_att are both NULL on it)
  //
  // This copy called db_make_string (), which measures the token with strlen ().
  // A NUL inside the token cut the value short without a word, so '2.25\0junk'
  // reached the engine as "2.25" where INSERT refuses the string whole. The loader
  // knows the real length, so say it. Ownership is unchanged - both build the
  // value with db_make_db_char (), which points at the token and leaves
  // need_clear false.
  CHECK_PARSE_ERR_QUIET (err, cubload::get_elem_conv_func (LDR_STR) (str, len, NULL, val), context, DB_TYPE_VARCHAR, str);

error_exit:
  return err;
}

/*
 * ldr_str_db_clob -
 *    return:
 *    context():
 *    str():
 *    len():
 *    att():
 */
static int
ldr_str_db_clob (LDR_CONTEXT *context, const char *str, size_t len, LDR_ATTDESC *attdesc)
{
  int err = NO_ERROR;
  int char_count = 0;
  DB_VALUE val;

  db_make_null (&val);

  /*
   * Internal CLOB is stored inline like a character string, but it is not a
   * fixed-precision type: the trailing-pad truncation that ldr_str_db_varchar
   * performs for CHAR/VARCHAR is meaningless here. A CLOB only has the single
   * absolute LOB size limit (attdesc->att->domain->precision == DB_MAX_LOB_PRECISION),
   * so apply a plain bound check.
   */
  intl_char_count ((unsigned char *) str, (int) len, (INTL_CODESET) attdesc->att->domain->codeset, &char_count);
  if (char_count > attdesc->att->domain->precision)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_IT_DATA_OVERFLOW, 1, db_get_type_name (DB_TYPE_CLOB));
      CHECK_PARSE_ERR (err, ER_IT_DATA_OVERFLOW, context, DB_TYPE_CLOB, str);
    }

  CHECK_ERR (err, db_make_clob (&val, attdesc->att->domain->precision, str, (int) len));
  CHECK_ERR (err, ldr_generic (context, &val));

error_exit:
  db_value_clear (&val);
  return err;
}

static int
ldr_internal_lob_ref_make_value (LDR_CONTEXT *context, const char *str, size_t len, SM_ATTRIBUTE *att,
				 DB_TYPE expected_type, DB_VALUE *val)
{
  int err = NO_ERROR;
  char token_type;
  char expected_token_type;
  std::string key;
  auto found = ldr_internal_lob_sidecar.end ();
  INTERNAL_LOB_LOCATOR locator;
  OID *class_oid = NULL;
  ldr_internal_lob_sidecar_stream_context stream_ctx;
  DB_BIGINT bit_length = -1;

  db_make_null (val);
  OID_SET_NULL (&locator.oid);
  locator.length = 0;

  if (str == NULL || len < 3 || str[1] != '|')
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LDR_INTERNAL_LOB_SIDECAR, 0);
      CHECK_PARSE_ERR (err, ER_LDR_INTERNAL_LOB_SIDECAR, context, expected_type, str);
    }

  token_type = str[0];
  expected_token_type = (expected_type == DB_TYPE_BLOB) ? 'B' : 'C';
  if (token_type != expected_token_type)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OBJ_DOMAIN_CONFLICT, 1, ldr_attr_name (context));
      CHECK_PARSE_ERR (err, ER_OBJ_DOMAIN_CONFLICT, context, expected_type, str);
    }

  if (!ldr_internal_lob_sidecar_loaded)
    {
      CHECK_PARSE_ERR (err, ldr_internal_lob_sidecar_load (context->args->object_file), context,
		       expected_type, str);
    }

  if (!ldr_internal_lob_sidecar_available)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LDR_INTERNAL_LOB_SIDECAR, 0);
      CHECK_PARSE_ERR (err, ER_LDR_INTERNAL_LOB_SIDECAR, context, expected_type, str);
    }

  key.assign (str + 2, len - 2);
  found = ldr_internal_lob_sidecar.find (key);
  if (found == ldr_internal_lob_sidecar.end () || found->second.type != token_type)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LDR_INTERNAL_LOB_SIDECAR, 0);
      CHECK_PARSE_ERR (err, ER_LDR_INTERNAL_LOB_SIDECAR, context, expected_type, str);
    }

  /* The payload is streamed into the Internal LOB file, never materialized in a DB_VALUE, so the bound is the
   * storage limit on its byte length -- the check the client/server loader applies too -- not the DB_VALUE LOB
   * precision, which would refuse a BLOB above 128 MiB that loaddb -C accepts. */
  if (found->second.data_length > DB_MAX_INTERNAL_LOB_LENGTH)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_IT_DATA_OVERFLOW, 1, db_get_type_name (expected_type));
      CHECK_PARSE_ERR (err, ER_IT_DATA_OVERFLOW, context, expected_type, str);
    }

  if (expected_type == DB_TYPE_BLOB)
    {
      bit_length = found->second.bit_length;
    }

  class_oid = WS_OID (context->cls);
  if (class_oid == NULL || OID_ISNULL (class_oid) || OID_ISTEMP (class_oid))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
      CHECK_PARSE_ERR (err, ER_GENERIC_ERROR, context, expected_type, str);
    }

  /* The resolved locator is assigned through the workspace, whose memory representation drops the
   * value marker; tell locator force to re-read such records so the heap sink writes a stub. */
  /* never reset: stays on for the rest of this SA loaddb process */
  thread_get_thread_entry_info ()->internal_lob_adopts_locators = true;

  stream_ctx.entry = &found->second;
  stream_ctx.offset = 0;
  /* Only text payloads are transcoded; BLOB bytes are the value itself. */
  CHECK_ERR (err,
	     heap_internal_lob_insert_stream (thread_get_thread_entry_info (), class_oid,
		 ldr_internal_lob_sidecar_stream_reader, &stream_ctx, found->second.data_length, bit_length,
		 &locator));
  ldr_Lob_pending.push_back (locator);
  /* name the class whose LOB file holds the chain: a row the server routes to a partition moves it there */
  COPY_OID (&locator.class_oid, class_oid);
  CHECK_ERR (err, internal_lob_make_adopt_locator_db_value (val, expected_type, locator));

error_exit:
  return err;
}

/* the LDR_INTERNAL_LOB_REF setter of BLOB and CLOB attributes */
static int
ldr_internal_lob_ref_db_lob (LDR_CONTEXT *context, const char *str, size_t len, LDR_ATTDESC *attdesc)
{
  int err = NO_ERROR;
  DB_VALUE val;

  CHECK_ERR (err, ldr_internal_lob_ref_make_value (context, str, len, attdesc->att,
	     TP_DOMAIN_TYPE (attdesc->att->domain), &val));
  CHECK_ERR (err, ldr_generic (context, &val));

error_exit:
  db_value_clear (&val);
  return err;
}

/*
 * ldr_bstr_elem -
 *    return:
 *    context():
 *    str():
 *    len():
 *    val():
 */
static int
ldr_bstr_elem (LDR_CONTEXT *context, const char *str, size_t len, DB_VALUE *val)
{
  int err = NO_ERROR;
  size_t dest_size;
  char *bstring;
  TP_DOMAIN *domain;
  DB_VALUE temp;
  TP_DOMAIN *domain_ptr, temp_domain;

  dest_size = (len + 7) / 8;

  CHECK_PTR (err, bstring = (char *) db_private_alloc (NULL, dest_size + 1));

  if (qstr_bit_to_bin (bstring, dest_size, (char *) str, (int) len) != (int) len)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OBJ_DOMAIN_CONFLICT, 1, ldr_attr_name (context));
      CHECK_PARSE_ERR_QUIET (err, ER_OBJ_DOMAIN_CONFLICT, context, DB_TYPE_BIT, str);
    }

  db_make_varbit (&temp, TP_FLOATING_PRECISION_VALUE, bstring, (int) len);
  temp.need_clear = true;

  GET_DOMAIN (context, domain);

  if (domain == NULL)
    {
      CHECK_PARSE_ERR_QUIET (err, db_value_domain_init (val, DB_TYPE_BIT, DB_DEFAULT_PRECISION, DB_DEFAULT_SCALE), context,
			     DB_TYPE_BIT, str);
    }
  else
    {
      CHECK_PARSE_ERR_QUIET (err, db_value_domain_init (val, TP_DOMAIN_TYPE (domain), domain->precision, domain->scale),
			     context, DB_TYPE_BIT, str);
    }
  domain_ptr = tp_domain_resolve_value (val, &temp_domain);
  if (tp_value_cast (&temp, val, domain_ptr, false))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OBJ_DOMAIN_CONFLICT, 1, ldr_attr_name (context));
      CHECK_PARSE_ERR_QUIET (err, ER_OBJ_DOMAIN_CONFLICT, context, DB_TYPE_BIT, str);
    }

error_exit:
  /* cleanup */
  db_value_clear (&temp);
  return err;
}

/*
 * ldr_bstr_db_blob -
 *    return:
 *    context():
 *    str():
 *    len():
 *    att():
 * Note:
 *    Internal BLOB is stored inline like a bit string, but it must be built with
 *    the BLOB primitive (db_make_blob), not by borrowing the VARBIT loader path.
 *    The identical on-disk layout today is incidental; routing BLOB through the
 *    VARBIT functions couples the two types and would break if the BLOB storage
 *    diverges later. The bit literal is parsed into a raw buffer and handed to
 *    db_make_blob directly.
 */
static int
ldr_bstr_db_blob (LDR_CONTEXT *context, const char *str, size_t len, LDR_ATTDESC *attdesc)
{
  int err = NO_ERROR;
  size_t dest_size;
  char *bstring = NULL;
  DB_VALUE val;

  db_make_null (&val);

  /* A literal is materialized in a DB_VALUE, whose bit length is an int bounded by the LOB precision. */
  if (len > (size_t) DB_MAX_LOB_PRECISION)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_IT_DATA_OVERFLOW, 1, db_get_type_name (DB_TYPE_BLOB));
      CHECK_PARSE_ERR (err, ER_IT_DATA_OVERFLOW, context, DB_TYPE_BLOB, str);
    }

  dest_size = (len + 7) / 8;
  CHECK_PTR (err, bstring = (char *) db_private_alloc (NULL, dest_size + 1));

  if (qstr_bit_to_bin (bstring, (int) dest_size, (char *) str, (int) len) != (int) len)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OBJ_DOMAIN_CONFLICT, 1, ldr_attr_name (context));
      CHECK_PARSE_ERR (err, ER_OBJ_DOMAIN_CONFLICT, context, DB_TYPE_BLOB, str);
    }

  CHECK_ERR (err, db_make_blob (&val, DB_MAX_LOB_PRECISION, bstring, (int) len));

  /* val takes ownership of this piece of memory */
  val.need_clear = true;
  bstring = NULL;

  CHECK_ERR (err, ldr_generic (context, &val));

error_exit:
  if (bstring != NULL)
    {
      db_private_free_and_init (NULL, bstring);
    }
  db_value_clear (&val);
  return err;
}

/*
 * ldr_xstr_elem -
 *    return:
 *    context():
 *    str():
 *    len():
 *    val():
 */
static int
ldr_xstr_elem (LDR_CONTEXT *context, const char *str, size_t len, DB_VALUE *val)
{
  int err = NO_ERROR;
  size_t dest_size;
  char *bstring = NULL;
  TP_DOMAIN *domain;
  DB_VALUE temp;
  TP_DOMAIN *domain_ptr, temp_domain;

  db_make_null (&temp);

  dest_size = (len + 1) / 2;

  CHECK_PTR (err, bstring = (char *) db_private_alloc (NULL, dest_size + 1));

  if (qstr_hex_to_bin (bstring, dest_size, (char *) str, (int) len) != (int) len)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OBJ_DOMAIN_CONFLICT, 1, ldr_attr_name (context));
      CHECK_PARSE_ERR_QUIET (err, ER_OBJ_DOMAIN_CONFLICT, context, DB_TYPE_BIT, str);
    }

  db_make_varbit (&temp, TP_FLOATING_PRECISION_VALUE, bstring, (int) len * 4);
  temp.need_clear = true;

  /* temp takes ownership of this piece of memory */
  bstring = NULL;

  GET_DOMAIN (context, domain);

  if (domain == NULL)
    {
      db_value_domain_init (val, DB_TYPE_BIT, DB_DEFAULT_PRECISION, DB_DEFAULT_SCALE);
    }
  else
    {
      CHECK_PARSE_ERR_QUIET (err, db_value_domain_init (val, TP_DOMAIN_TYPE (domain), domain->precision, domain->scale),
			     context, DB_TYPE_BIT, str);
    }
  domain_ptr = tp_domain_resolve_value (val, &temp_domain);
  if (tp_value_cast (&temp, val, domain_ptr, false))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OBJ_DOMAIN_CONFLICT, 1, ldr_attr_name (context));
      CHECK_PARSE_ERR_QUIET (err, ER_OBJ_DOMAIN_CONFLICT, context, DB_TYPE_BIT, str);
    }

error_exit:
  /* cleanup */
  if (bstring != NULL)
    {
      db_private_free_and_init (NULL, bstring);
    }

  db_value_clear (&temp);
  return err;
}

/*
 * ldr_xstr_db_blob -
 *    return:
 *    context():
 *    str():
 *    len():
 *    att():
 * Note:
 *    Internal BLOB is stored inline like a bit string, but it must be built with
 *    the BLOB primitive (db_make_blob), not by borrowing the VARBIT loader path.
 *    The identical on-disk layout today is incidental; routing BLOB through the
 *    VARBIT functions couples the two types and would break if the BLOB storage
 *    diverges later. The hex literal is parsed into a raw buffer and handed to
 *    db_make_blob directly.
 */
static int
ldr_xstr_db_blob (LDR_CONTEXT *context, const char *str, size_t len, LDR_ATTDESC *attdesc)
{
  int err = NO_ERROR;
  size_t dest_size;
  char *bstring = NULL;
  DB_VALUE val;

  db_make_null (&val);

  /* Four bits per hex digit: the bit length len * 4 must stay within the int LOB precision. */
  if (len > (size_t) DB_MAX_LOB_PRECISION / 4)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_IT_DATA_OVERFLOW, 1, db_get_type_name (DB_TYPE_BLOB));
      CHECK_PARSE_ERR (err, ER_IT_DATA_OVERFLOW, context, DB_TYPE_BLOB, str);
    }

  dest_size = (len + 1) / 2;
  CHECK_PTR (err, bstring = (char *) db_private_alloc (NULL, dest_size + 1));

  if (qstr_hex_to_bin (bstring, (int) dest_size, (char *) str, (int) len) != (int) len)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OBJ_DOMAIN_CONFLICT, 1, ldr_attr_name (context));
      CHECK_PARSE_ERR (err, ER_OBJ_DOMAIN_CONFLICT, context, DB_TYPE_BLOB, str);
    }

  CHECK_ERR (err, db_make_blob (&val, DB_MAX_LOB_PRECISION, bstring, (int) len * 4));

  /* val takes ownership of this piece of memory */
  val.need_clear = true;
  bstring = NULL;

  CHECK_ERR (err, ldr_generic (context, &val));

error_exit:
  if (bstring != NULL)
    {
      db_private_free_and_init (NULL, bstring);
    }
  db_value_clear (&val);
  return err;
}

/*
 *  NUMERIC SETTERS
 *
 *  A "numeric" string is known to have a decimal point in it but *not* to
 *  have any exponent.  It may also have a leading sign character.  Most of
 *  the interesting cases (float and double attributes) will be handled by
 *  the ldr_numeric_db_{float, double} functions below, but this one will
 *  catch assignments into actual numeric attributes.
 */

/*
 * ldr_numeric_elem -
 *    return:
 *    context():
 *    str():
 *    len():
 *    val():
 */
static int
ldr_numeric_elem (LDR_CONTEXT *context, const char *str, size_t len, DB_VALUE *val)
{
  int err = NO_ERROR;

  // same with to_db_numeric (), which reads no attribute - a %constructor
  // argument slot has none (att and conv_att are both NULL on it)
  //
  // This copy measured the token as if it always had a decimal point: it took one
  // off the precision for the point and read the scale as len - strcspn (str, ".")
  // - 1, which is -1 when strcspn () reports no point and returns len. A plain
  // integer then became NUMERIC(digits - 1, -1) and the last digit was rounded
  // away - 12345678901234567891 came back 12345678901234567890. INSERT keeps it.
  // Only a %constructor argument reaches here, and only since integer literals
  // past BIGINT started arriving as LDR_NUMERIC.
  CHECK_PARSE_ERR_QUIET (err, cubload::get_elem_conv_func (LDR_NUMERIC) (str, len, NULL, val), context,
			 DB_TYPE_NUMERIC, str);

error_exit:
  return err;
}

/*
 * ldr_double_elem -
 *    return:
 *    context():
 *    str():
 *    len():
 *    val():
 */
static int
ldr_double_elem (LDR_CONTEXT *context, const char *str, size_t len, DB_VALUE *val)
{
  double d;
  char *str_ptr;
  int err = NO_ERROR;

  val->domain = ldr_double_tmpl.domain;
  d = strtod (str, &str_ptr);

  /* The ascii representation should be ok, check for overflow */

  if (str_ptr == str || OR_CHECK_DOUBLE_OVERFLOW (d))
    {
      TP_DOMAIN *domain;
      DB_TYPE dom_type;

      GET_DOMAIN (context, domain);

      /* A constructor argument has no domain, so name the literal's own type. */
      dom_type = (domain != NULL) ? TP_DOMAIN_TYPE (domain) : DB_TYPE_DOUBLE;

      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_IT_DATA_OVERFLOW, 1, db_get_type_name (dom_type));
      CHECK_PARSE_ERR_QUIET (err, ER_IT_DATA_OVERFLOW, context, dom_type, str);
    }
  else
    {
      val->data.d = d;
    }

error_exit:
  return err;
}

/*
 * ldr_float_elem -
 *    return:
 *    context():
 *    str():
 *    len():
 *    val():
 */
static int
ldr_float_elem (LDR_CONTEXT *context, const char *str, size_t len, DB_VALUE *val)
{
  float f;
  char *str_ptr;
  int err = NO_ERROR;

  val->domain = ldr_float_tmpl.domain;

  /* a FLOAT is read by strtof (): rounding the double that strtod () reads to a float would round twice */
  f = strtof (str, &str_ptr);

  /* The ascii representation should be ok, check for overflow */

  if (str_ptr == str || OR_CHECK_FLOAT_OVERFLOW (f))
    {
      TP_DOMAIN *domain;
      DB_TYPE dom_type;

      GET_DOMAIN (context, domain);

      /* A constructor argument has no domain, so name the literal's own type. */
      dom_type = (domain != NULL) ? TP_DOMAIN_TYPE (domain) : DB_TYPE_FLOAT;

      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_IT_DATA_OVERFLOW, 1, db_get_type_name (dom_type));
      CHECK_PARSE_ERR_QUIET (err, ER_IT_DATA_OVERFLOW, context, dom_type, str);
    }
  else
    {
      val->data.f = f;
    }

error_exit:
  return err;
}

/*
 *  DATE/TIME/TIMESTAMP/DATETIME SETTERS
 *
 *  Any of the "date", "time" , "timestamp" or "datetime" strings have already
 *  had the tag and surrounding quotes stripped off.  We know which one we
 *  have by virtue knowing which function has been called.
 */

/*
 * ldr_date_elem -
 *    return:
 *    context():
 *    str():
 *    len():
 *    val():
 */
static int
ldr_date_elem (LDR_CONTEXT *context, const char *str, size_t len, DB_VALUE *val)
{
  int err = NO_ERROR;

  val->domain = ldr_date_tmpl.domain;
  CHECK_PARSE_ERR_QUIET (err, db_string_to_date (str, &val->data.date), context, DB_TYPE_DATE, str);

error_exit:
  return err;
}

/*
 * ldr_time_elem -
 *    return:
 *    context():
 *    str():
 *    len():
 *    val():
 */
static int
ldr_time_elem (LDR_CONTEXT *context, const char *str, size_t len, DB_VALUE *val)
{
  int err = NO_ERROR;

  val->domain = ldr_time_tmpl.domain;
  CHECK_PARSE_ERR_QUIET (err, db_string_to_time (str, &val->data.time), context, DB_TYPE_TIME, str);

error_exit:
  return err;
}

/*
 * ldr_timestamp_elem -
 *    return:
 *    context():
 *    str():
 *    len():
 *    val():
 */
static int
ldr_timestamp_elem (LDR_CONTEXT *context, const char *str, size_t len, DB_VALUE *val)
{
  int err = NO_ERROR;

  val->domain = ldr_timestamp_tmpl.domain;
  CHECK_PARSE_ERR_QUIET (err, db_string_to_timestamp (str, &val->data.utime), context, DB_TYPE_TIMESTAMP, str);

error_exit:
  return err;
}

/*
 * ldr_timestamptz_elem -
 *    return:
 *    context():
 *    str():
 *    len():
 *    val():
 */
static int
ldr_timestamptz_elem (LDR_CONTEXT *context, const char *str, size_t len, DB_VALUE *val)
{
  int err = NO_ERROR;
  bool has_zone;

  val->domain = ldr_timestamptz_tmpl.domain;
  CHECK_PARSE_ERR_QUIET (err, db_string_to_timestamptz (str, &val->data.timestamptz, &has_zone), context,
			 DB_TYPE_TIMESTAMPTZ, str);
  /* if no zone text, than it is assumed session timezone */

error_exit:
  return err;
}

/*
 * ldr_timestampltz_elem -
 *    return:
 *    context():
 *    str():
 *    len():
 *    val():
 */
static int
ldr_timestampltz_elem (LDR_CONTEXT *context, const char *str, size_t len, DB_VALUE *val)
{
  int err = NO_ERROR;

  val->domain = ldr_timestampltz_tmpl.domain;
  CHECK_PARSE_ERR_QUIET (err, db_string_to_timestampltz (str, &val->data.utime), context, DB_TYPE_TIMESTAMPLTZ, str);
  /* if no zone text, than it is assumed session timezone */

error_exit:
  return err;
}

/*
 * ldr_datetime_elem -
 *    return:
 *    context():
 *    str():
 *    len():
 *    val():
 */
static int
ldr_datetime_elem (LDR_CONTEXT *context, const char *str, size_t len, DB_VALUE *val)
{
  int err = NO_ERROR;

  val->domain = ldr_datetime_tmpl.domain;
  CHECK_PARSE_ERR_QUIET (err, db_string_to_datetime (str, &val->data.datetime), context, DB_TYPE_DATETIME, str);

error_exit:
  return err;
}

/*
 * ldr_datetimetz_elem -
 *    return:
 *    context():
 *    str():
 *    len():
 *    val():
 */
static int
ldr_datetimetz_elem (LDR_CONTEXT *context, const char *str, size_t len, DB_VALUE *val)
{
  int err = NO_ERROR;
  bool has_zone;

  val->domain = ldr_datetimetz_tmpl.domain;
  CHECK_PARSE_ERR_QUIET (err, db_string_to_datetimetz (str, &val->data.datetimetz, &has_zone), context,
			 DB_TYPE_DATETIMETZ, str);
  /* if no zone text, than it is assumed session timezone */

error_exit:
  return err;
}

/*
 * ldr_datetimeltz_elem -
 *    return:
 *    context():
 *    str():
 *    len():
 *    val():
 */
static int
ldr_datetimeltz_elem (LDR_CONTEXT *context, const char *str, size_t len, DB_VALUE *val)
{
  int err = NO_ERROR;

  val->domain = ldr_datetimeltz_tmpl.domain;
  CHECK_PARSE_ERR_QUIET (err, db_string_to_datetimeltz (str, &val->data.datetime), context, DB_TYPE_DATETIMELTZ, str);
  /* if no zone text, than it is assumed session timezone */

error_exit:
  return err;
}

/*
 * ldr_date_time_conversion_error - display date/time validation error
 *    return: void
 *    token(in): string that failed.
 *    type(in): loader type
 */
static void
ldr_date_time_conversion_error (const char *token, DB_TYPE type)
{
  display_error_line (0);
  fprintf (stderr, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_LOADDB, LOADDB_MSG_CONVERSION_ERROR), token,
	   db_get_type_name (type));
}

/*
 * ldr_check_date_time_conversion - check time/date/timestamp string w.r.t. type
 *    return: NO_ERROR if successful, error code otherwise
 *    str(in): string to convert
 *    type(in): loader type
 * Note:
 *   Strings are checked for correctness during the validation only phase
 */
static int
ldr_check_date_time_conversion (const char *str, data_type type)
{
  int err = NO_ERROR;
  DB_TIME dummy_time;
  DB_DATE dummy_date;
  DB_TIMESTAMP dummy_timestamp;
  DB_TIMESTAMPTZ dummy_timestamptz;
  DB_DATETIME dummy_datetime;
  DB_DATETIMETZ dummy_datetimetz;
  DB_TYPE current_type = DB_TYPE_NULL;
  bool has_zone;

  /*
   * Flag invalid date/time/timestamp strings as errors.
   * e.g., DATE '01///' should be an error, this is not detected by the lexical
   * analysis phase since DATE 'str' is valid.
   * Attempt to do the string to type conversion here.
   */
  switch (type)
    {
    case LDR_TIME:
      current_type = DB_TYPE_TIME;
      err = db_string_to_time (str, &dummy_time);
      break;
    case LDR_DATE:
      current_type = DB_TYPE_DATE;
      err = db_string_to_date (str, &dummy_date);
      break;
    case LDR_TIMESTAMP:
      current_type = DB_TYPE_TIMESTAMP;
      err = db_string_to_timestamp (str, &dummy_timestamp);
      break;
    case LDR_TIMESTAMPLTZ:
      current_type = DB_TYPE_TIMESTAMPLTZ;
      err = db_string_to_timestampltz (str, &dummy_timestamp);
      break;
    case LDR_TIMESTAMPTZ:
      current_type = DB_TYPE_TIMESTAMPTZ;
      err = db_string_to_timestamptz (str, &dummy_timestamptz, &has_zone);
      break;
    case LDR_DATETIME:
      current_type = DB_TYPE_DATETIME;
      err = db_string_to_datetime (str, &dummy_datetime);
      break;
    case LDR_DATETIMELTZ:
      current_type = DB_TYPE_DATETIMELTZ;
      err = db_string_to_datetimeltz (str, &dummy_datetime);
      break;
    case LDR_DATETIMETZ:
      current_type = DB_TYPE_DATETIMETZ;
      err = db_string_to_datetimetz (str, &dummy_datetimetz, &has_zone);
      break;
    default:
      break;
    }

  if (err != NO_ERROR)
    {
      if (err == ER_DATE_CONVERSION)
	{
	  /* Name the token and the type. The caller prints the engine's message. */
	  ldr_date_time_conversion_error (str, current_type);
	}
    }

  return err;
}

/*
 * ldr_elo_int_elem -
 *    return:
 *    context():
 *    str():
 *    len():
 *    val():
 */
static int
ldr_elo_int_elem (LDR_CONTEXT *context, const char *str, size_t len, DB_VALUE *val)
{
  /* not implemented. should not be called */
  assert (0);
  return ER_FAILED;
}

/*
 * ldr_elo_int_db_elo -
 *    return:
 *    context():
 *    str():
 *    len():
 *    att():
 */
static int
ldr_elo_int_db_elo (LDR_CONTEXT *context, const char *str, size_t len, LDR_ATTDESC *attdesc)
{
  /* not implemented. should not be called */
  assert (0);
  return ER_FAILED;
}

/*
 * ldr_elo_ext_elem -
 *    return:
 *    context():
 *    str():
 *    len():
 *    val():
 */
static int
ldr_elo_ext_elem (LDR_CONTEXT *context, const char *str, size_t len, DB_VALUE *val)
{
  DB_ELO elo;
  int err = NO_ERROR;
  int result = 0;
  int new_len;
  INT64 size;
  char *locator = NULL;
  char *meta_data = NULL;

  if (!context->valid)
    {
      err = ER_LDR_INVALID_STATE;
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, err, 0);

      /* reset the error count by adding -1, since this is not real error */
      ldr_increment_err_count (context, -1);
      return (err);
    }

  PARSE_ELO_STR (str, new_len);

  /* parse elo string: see process_value () in unload_object.c */
  if (new_len > 0)
    {
      DB_TYPE type;
      char *size_sp, *size_ep;
      const char *locator_sp, *locator_ep;
      const char *meta_sp, *meta_ep;

      /* db type */
      assert (str[0] == 'B' || str[0] == 'C');
      if (str[0] == 'B')
	{
	  type = DB_TYPE_BFILE;
	  val->domain = ldr_bfile_tmpl.domain;
	}
      else
	{
	  type = DB_TYPE_CFILE;
	  val->domain = ldr_cfile_tmpl.domain;
	}

      /* size */
      size_sp = (char *) (str + 1);
      size_ep = strchr (size_sp, '|');
      if (size_ep == NULL || size_ep - size_sp == 0)
	{
	  /* FBO TODO: error message --> invalid elo format */
	  err = ER_LDR_ELO_INPUT_FILE;
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, err, 1, str);
	  goto error_exit;
	}

      /* locator */
      locator_sp = size_ep + 1;
      locator_ep = strchr (locator_sp, '|');
      if (locator_ep == NULL || locator_ep - locator_sp == 0)
	{
	  /* FBO TODO: error message --> invalid elo format */
	  err = ER_LDR_ELO_INPUT_FILE;
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, err, 1, str);
	  goto error_exit;
	}

      /* meta_data */
      meta_ep = meta_sp = locator_ep + 1;
      while (*meta_ep)
	{
	  meta_ep++;
	}

      /* make elo */
      elo_init_structure (&elo);

      result = str_to_int64 (&size, &size_ep, size_sp, 10);
      if (result != 0 || size < 0)
	{
	  err = ER_LDR_ELO_INPUT_FILE;
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LDR_ELO_INPUT_FILE, 1, str);
	  goto error_exit;
	}

      locator = (char *) db_private_alloc (NULL, locator_ep - locator_sp + 1);
      if (locator == NULL)
	{
	  goto error_exit;
	}
      memcpy (locator, locator_sp, locator_ep - locator_sp);
      locator[locator_ep - locator_sp] = '\0';

      if (meta_ep - meta_sp > 0)
	{
	  meta_data = (char *) db_private_alloc (NULL, meta_ep - meta_sp + 1);
	  if (meta_data == NULL)
	    {
	      goto error_exit;
	    }
	  memcpy (meta_data, meta_sp, meta_ep - meta_sp);
	  meta_data[meta_ep - meta_sp] = '\0';
	}

      elo.size = size;
      elo.locator = locator;
      elo.meta_data = meta_data;
      elo.type = ELO_FBO;

      err = db_make_elo (val, type, &elo);
      if (err == NO_ERROR)
	{
	  val->need_clear = true;
	  locator = NULL;
	  meta_data = NULL;
	}
    }

error_exit:
  if (locator != NULL)
    {
      db_private_free_and_init (NULL, locator);
    }

  if (meta_data != NULL)
    {
      db_private_free_and_init (NULL, meta_data);
    }

  if (err != NO_ERROR)
    {
      display_error (0);
    }

  return err;
}

/*
 * LDR_MOP_TEMPOID_MAP MAINTENANCE
 */

/*
 * ldr_mop_tempoid_maps_init - initialize ldr_Mop_tempoid_maps
 *    return: NO_ERROR if successful, error code otherwise
 */
static int
ldr_mop_tempoid_maps_init (void)
{
  int err = NO_ERROR;
  int presize = 0;

  if (ldr_Mop_tempoid_maps)
    {
      ldr_Mop_tempoid_maps->count = 0;
      ldr_Mop_tempoid_maps->index = 0;
      return (err);
    }
  ldr_Mop_tempoid_maps = NULL;

  if ((ldr_Mop_tempoid_maps = (LDR_MOP_TEMPOID_MAPS *) malloc (sizeof (LDR_MOP_TEMPOID_MAPS))) == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LDR_MEMORY_ERROR, 0);
      return ER_LDR_MEMORY_ERROR;
    }

  presize = LDR_MOP_TEMPOID_MAPS_PRESIZE;

  if ((ldr_Mop_tempoid_maps->mop_tempoid_maps =
	       (LDR_MOP_TEMPOID_MAP *) malloc (presize * sizeof (LDR_MOP_TEMPOID_MAP))) == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LDR_MEMORY_ERROR, 0);
      err = ER_LDR_MEMORY_ERROR;
      ldr_Mop_tempoid_maps->count = -1;
      ldr_Mop_tempoid_maps->index = -1;
      ldr_Mop_tempoid_maps->size = 0;
    }
  else
    {
      int i = 0;
      while (i < presize)
	{
	  ldr_Mop_tempoid_maps->mop_tempoid_maps[i].mop = NULL;
	  ldr_Mop_tempoid_maps->mop_tempoid_maps[i].table = NULL;
	  ldr_Mop_tempoid_maps->mop_tempoid_maps[i].id = 0;
	  i += 1;
	}
      ldr_Mop_tempoid_maps->count = 0;
      ldr_Mop_tempoid_maps->index = 0;
      ldr_Mop_tempoid_maps->size = presize;
    }

  return err;
}

/*
 * ldr_mop_tempoid_maps_final - Frees ldr_Mop_tempoid_maps.
 *    return: NO_ERROR if successful, error code otherwise
 */
static void
ldr_mop_tempoid_maps_final (void)
{
  if (!ldr_Mop_tempoid_maps)
    {
      return;
    }

  if (ldr_Mop_tempoid_maps->mop_tempoid_maps)
    {
      free_and_init (ldr_Mop_tempoid_maps->mop_tempoid_maps);
    }
  free_and_init (ldr_Mop_tempoid_maps);

  return;
}

/*
 * ldr_add_mop_tempoid_map - add a temporary oid mop to CLASS_TABLE mapping
 * to ldr_Mop_tempoid_maps.
 *    return: NO_ERROR if successful, error code otherwise
 *    mop(in): MOP to add
 *    table(out): CLASS_TABLE
 *    id(in): instance id.
 */
static int
ldr_add_mop_tempoid_map (MOP mop, CLASS_TABLE *table, int id)
{
  int err = NO_ERROR;

  if (ldr_Mop_tempoid_maps == NULL || ldr_Mop_tempoid_maps->mop_tempoid_maps == NULL)
    {
      err = ldr_mop_tempoid_maps_init ();
      if (err != NO_ERROR)
	{
	  display_error (0);
	  return err;
	}
    }

  ldr_Mop_tempoid_maps->mop_tempoid_maps[ldr_Mop_tempoid_maps->index].mop = mop;
  ldr_Mop_tempoid_maps->mop_tempoid_maps[ldr_Mop_tempoid_maps->index].table = table;
  ldr_Mop_tempoid_maps->mop_tempoid_maps[ldr_Mop_tempoid_maps->index].id = id;
  ldr_Mop_tempoid_maps->count += 1;
  ldr_Mop_tempoid_maps->index += 1;

  /* Grow array if required */

  if (ldr_Mop_tempoid_maps->index == ldr_Mop_tempoid_maps->size)
    {
      LDR_MOP_TEMPOID_MAP *mop_tempoid_maps_old;

      mop_tempoid_maps_old = ldr_Mop_tempoid_maps->mop_tempoid_maps;

      ldr_Mop_tempoid_maps->mop_tempoid_maps =
	      (LDR_MOP_TEMPOID_MAP *) realloc (ldr_Mop_tempoid_maps->mop_tempoid_maps,
		  sizeof (LDR_MOP_TEMPOID_MAP) * (ldr_Mop_tempoid_maps->size +
		      LDR_MOP_TEMPOID_MAPS_PRESIZE));

      if (ldr_Mop_tempoid_maps->mop_tempoid_maps == NULL)
	{
	  /* Prevent realloc memory leak, if error occurs. */
	  if (mop_tempoid_maps_old)
	    {
	      free_and_init (mop_tempoid_maps_old);
	    }
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LDR_MEMORY_ERROR, 0);
	  return ER_LDR_MEMORY_ERROR;
	}
      else
	{
	  ldr_Mop_tempoid_maps->size += LDR_MOP_TEMPOID_MAPS_PRESIZE;
	}
    }

  return err;
}

/*
 * ldr_assign_all_perm_oids - traverses ldr_Mop_tempoid_maps and creates a
 * list LC_OIDSET, to send to the server to get permanent oids.
 *    return: NO_ERROR if successful, error code otherwise
 */
static int
ldr_assign_all_perm_oids (void)
{
  int err = NO_ERROR;
  LC_OIDSET *oidset = NULL;
  LDR_MOP_TEMPOID_MAP *mop_tempoid_map = NULL;
  INST_INFO *inst;
  int i;

  if (!ldr_Mop_tempoid_maps)
    {
      return (err);
    }

  /* No permanent oids to assign */
  if (!ldr_Mop_tempoid_maps->count)
    {
      return (NO_ERROR);
    }

  oidset = locator_make_oid_set ();
  if (oidset == NULL)
    {
      assert (er_errid () != NO_ERROR);
      err = er_errid ();
    }
  else
    {
      i = 0;
      while (i < ldr_Mop_tempoid_maps->count)
	{
	  mop_tempoid_map = & (ldr_Mop_tempoid_maps->mop_tempoid_maps[i]);
	  if (mop_tempoid_map->mop && OID_ISTEMP (WS_REAL_OID (mop_tempoid_map->mop)))
	    {
	      if (locator_add_oidset_object (oidset, mop_tempoid_map->mop) == NULL)
		{
		  CHECK_ERR (err, er_errid ());
		}
	    }
	  i += 1;
	  if (oidset->total_oids > OID_BATCH_SIZE)
	    {
	      CHECK_ERR (err, locator_assign_oidset (oidset, NULL));
	      locator_clear_oid_set (NULL, oidset);
	    }
	}
      /* call locator_assign_oidset(). This will make a server call to get permanent oids. */
      if (oidset->total_oids)
	{
	  CHECK_ERR (err, locator_assign_oidset (oidset, NULL));
	}

      /* At this point the mapping between mop -> permanent oid should be complete. Update the otable oids via the oid
       * pointer obtained from the CLASS_TABLE and id. */

      if (!ldr_Current_context->args->no_oid_hint)
	{
	  i = 0;
	  while (i < ldr_Mop_tempoid_maps->count)
	    {
	      mop_tempoid_map = & (ldr_Mop_tempoid_maps->mop_tempoid_maps[i]);
	      CHECK_PTR (err, inst = otable_find (mop_tempoid_map->table, mop_tempoid_map->id));
	      COPY_OID (& (inst->oid), WS_REAL_OID (mop_tempoid_map->mop));
	      mop_tempoid_map->mop = NULL;
	      mop_tempoid_map->table = NULL;
	      mop_tempoid_map->id = 0;
	      i += 1;
	    }
	}

      ldr_Mop_tempoid_maps->index = 0;
      ldr_Mop_tempoid_maps->count = 0;
    }
error_exit:
  if (oidset)
    {
      locator_free_oid_set (NULL, oidset);
    }

  return err;
}

/*
 * find_instance - locates an instance OID given the class and an instance id.
 *    return: NO_ERROR if successful, error code otherwise
 *    context(in): context
 *    class(in): class object
 *    oid(out): instance OID (returned)
 *    id(in): instance identifier
 * Note:
 *    If the instance does not exist, an OID is reserved for this
 *    instance.
 *    Note : the oid references return are temporary OIDs. This will be
 *    when the objects are packed to be sent to the server, using a batch
 *    oid set.
 *    The oids in the workspace to which the references point to are updated
 *    via the call ldr_assign_all_perm_oids()
 */
static int
find_instance (LDR_CONTEXT *context, DB_OBJECT *class_, OID *oid, int id)
{
  int err = NO_ERROR;
  CLASS_TABLE *table;
  INST_INFO *inst;

  table = otable_find_class (class_);

  if (table == NULL)
    {
      OID_SET_NULL (oid);
      assert (er_errid () != NO_ERROR);
      err = er_errid ();
    }
  else
    {
      inst = otable_find (table, id);
      if (inst != NULL)
	{
	  /* Backward reference */
	  *oid = inst->oid;
	}
      else
	{
	  /* Forward reference */
	  if ((class_ == context->cls) && (context->inst_num == id) && context->obj != NULL)
	    {
	      /*
	       * We have a reference to the current object being processed.
	       * Simply use the oid of the object.
	       *
	       * context->obj has to be there. On a CONSTRUCTOR line the instance is
	       * not built until construct_instance () runs at the end of the line, so
	       * a value converted before that - an argument, say - finds it still NULL
	       * and the reference has to be left forward like any other.
	       */
	      COPY_OID (oid, WS_REAL_OID (context->obj));
	    }
	  else
	    {
	      /* Forward reference */
	      OID_SET_NULL (oid);

	      /* sigh, should try to catch this at a higher level */
	      if (is_internal_class (class_))
		{
		  err = ER_LDR_INTERNAL_REFERENCE;
		  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, err, 1, db_get_class_name (class_));
		}
	      else
		{
		  MOP mop;
		  INST_INFO *inst;
		  /*
		   * Create object, this will be used used when the instance
		   * is defined in the load file.
		   * We do not mark the MOP as released yet. This will be done
		   * when we encounter the real instance.
		   */
		  CHECK_PTR (err, mop = db_create_internal (context->attrs[context->next_attr].ref_class));
		  COPY_OID (oid, WS_REAL_OID (mop));
		  CHECK_ERR (err, otable_reserve (table, oid, id));
		  CHECK_PTR (err, inst = otable_find (table, id));
		  /*
		   * Mark forward references to class attributes so that we do
		   * not cull the objects they point to after we encounter them.
		   */
		  if (context->attr_type != LDR_ATTRIBUTE_ANY)
		    {
		      otable_class_att_ref (inst);
		    }

		  /*
		   * Add to the list of mops for which we need a permanent oid
		   * for
		   */
		  CHECK_ERR (err, ldr_add_mop_tempoid_map (mop, table, id));

		  /* not counted until its line is read: see ldr_flush_ignored_handler () */
		  try
		    {
		      ldr_Reserved_mops.insert (mop);
		    }
		  catch (const std::bad_alloc &)
		    {
		      err = ER_OUT_OF_VIRTUAL_MEMORY;
		      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, err, 1, sizeof (MOP));
		    }
		}
	    }
	}
    }
error_exit:
  return (err);
}

/*
 * ldr_class_oid_elem -
 *    return:
 *    context():
 *    str():
 *    len():
 *    val():
 */
static int
ldr_class_oid_elem (LDR_CONTEXT *context, const char *str, size_t len, DB_VALUE *val)
{
  int err = NO_ERROR;

  if (context->attrs[context->next_attr].ref_class == NULL)
    {
      ldr_internal_error (context);
      err = ER_FAILED;
      goto error_exit;
    }

  CHECK_ERR (err, check_class_domain (context));
  db_make_object (val, context->attrs[context->next_attr].ref_class);

error_exit:
  return err;
}

/*
 * ldr_class_oid_db_object -
 *    return:
 *    context():
 *    str():
 *    len():
 *    att():
 */
static int
ldr_class_oid_db_object (LDR_CONTEXT *context, const char *str, size_t len, LDR_ATTDESC *attdesc)
{
  SM_ATTRIBUTE *att = attdesc->att;
  int err = NO_ERROR;
  DB_VALUE val;
  char *mem;

  CHECK_ERR (err, ldr_class_oid_elem (context, str, len, &val));

  /*
   * We need to treat shared attributes in the generic way.
   * There is a problem when setting the bound bit for shared attributes.
   */
  if (att->header.name_space == ID_SHARED_ATTRIBUTE)
    {
      /*
       * Take the error. ldr_generic () says nothing of its own now, so dropping what
       * it returns would lose the failure altogether: err would stay NO_ERROR and
       * ldr_increment_err_count () below would not count the row either.
       */
      CHECK_ERR_QUIET (err, ldr_generic (context, &val));
    }
  else
    {
      mem = context->mobj + att->offset;
      CHECK_ERR (err, att->domain->type->setmem (mem, att->domain, &val));
      OBJ_SET_BOUND_BIT (context->mobj, att->storage_order);
    }

error_exit:
  ldr_increment_err_count (context, (err != NO_ERROR));
  return err;
}

/*
 * ldr_oid_elem -
 *    return:
 *    context():
 *    str():
 *    len():
 *    val():
 */
static int
ldr_oid_elem (LDR_CONTEXT *context, const char *str, size_t len, DB_VALUE *val)
{
  int err = NO_ERROR;
  DB_OBJECT *actual_class;
  OID oid;

  if (context->attrs[context->next_attr].ref_class == NULL)
    {
      ldr_internal_error (context);
      err = ER_FAILED;
      goto error_exit;
    }

  CHECK_ERR (err, check_object_domain (context, context->attrs[context->next_attr].ref_class, &actual_class));
  err = find_instance (context, actual_class, &oid, context->attrs[context->next_attr].instance_id);
  if (err == ER_LDR_INTERNAL_REFERENCE)
    {
      db_make_null (val);
    }
  else
    {
      DB_OBJECT *mop;

      if ((mop = ws_mop (&oid, context->attrs[context->next_attr].ref_class)) == NULL)
	{
	  if ((err = er_errid ()) == NO_ERROR)
	    {
	      err = ER_GENERIC_ERROR;
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, err, 0);
	    }
	  CHECK_ERR (err, err);
	}

      db_make_object (val, mop);
    }

error_exit:
  ldr_increment_err_count (context, (err != NO_ERROR));
  return err;
}

/*
 * ldr_oid_db_object -
 *    return:
 *    context():
 *    str():
 *    len():
 *    att():
 */
static int
ldr_oid_db_object (LDR_CONTEXT *context, const char *str, size_t len, LDR_ATTDESC *attdesc)
{
  SM_ATTRIBUTE *att = attdesc->att;
  int err = NO_ERROR;
  DB_VALUE val;
  char *mem;

  CHECK_ERR (err, ldr_oid_elem (context, str, len, &val));

  mem = context->mobj + att->offset;

  CHECK_ERR (err, att->domain->type->setmem (mem, att->domain, &val));
  OBJ_SET_BOUND_BIT (context->mobj, att->storage_order);

error_exit:
  return (err);
}

/*
 * ldr_monetary_elem -
 *    return:
 *    context():
 *    str():
 *    len():
 *    val():
 */
static int
ldr_monetary_elem (LDR_CONTEXT *context, const char *str, size_t len, DB_VALUE *val)
{
  int err = NO_ERROR;

  // same with to_db_monetary(), which reads no attribute - a %constructor
  // argument slot has none (att and conv_att are both NULL on it)
  CHECK_PARSE_ERR_QUIET (err, cubload::get_elem_conv_func (LDR_MONETARY) (str, len, NULL, val), context,
			 DB_TYPE_MONETARY, str);

error_exit:
  return err;
}

/*
 * ldr_collection_elem -
 *    return:
 *    context():
 *    str():
 *    len():
 *    val():
 */
static int
ldr_collection_elem (LDR_CONTEXT *context, const char *str, size_t len, DB_VALUE *val)
{
  int err = ER_LDR_NESTED_SET;
  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, err, 0);
  display_error (0);
  (void) ldr_null_elem (context, str, len, val);
  return err;
}

/*
 * ldr_collection_db_collection -
 *    return:
 *    context():
 *    str():
 *    len():
 *    att():
 */
static int
ldr_collection_db_collection (LDR_CONTEXT *context, const char *str, size_t len, LDR_ATTDESC *attdesc)
{
  SM_ATTRIBUTE *att = attdesc->att;
  int err = NO_ERROR;

  /*
   * Which brace this is comes from the token, not from whether a collection happens to
   * be open: the two are not the same thing, and only the token is always right.
   * LDR_IS_COLLECTION_OPEN_BRACE () says which it is.
   */
  if (LDR_IS_COLLECTION_OPEN_BRACE (str, LDR_COLLECTION))
    {
      /*
       * We've just seen the leading brace of a collection, and we need to
       * create the "holding" collection.
       */
      assert (context->collection == NULL);

      context->collection = db_col_create (TP_DOMAIN_TYPE (att->domain), 0, attdesc->collection_domain);

      if (context->collection == NULL)
	{
	  assert (er_errid () != NO_ERROR);
	  err = er_errid ();
	}
      else
	{
	  context->set_domain = attdesc->collection_domain->setdomain;
	}
    }
  else
    {
      /*
       * We've seen the trailing brace that ends the collection, and it's
       * now time to assign the collection to the instance.
       */
      DB_VALUE tmp;

      if (context->collection == NULL)
	{
	  /* Nothing was opened, so there is nothing to assign. */
	  return NO_ERROR;
	}

      db_make_collection (&tmp, context->collection);

      context->collection = NULL;
      context->set_domain = NULL;

      /* We finished dealing with elements of a collection. */
      if (context->attr_type == LDR_ATTRIBUTE_ANY)
	{
	  err = ldr_generic (context, &tmp);
	}
      else
	{
	  err = ldr_sink_class_object (context, context->attrs[context->next_attr].att, &tmp);
	}
    }
  return err;
}

/*
 * ldr_attr_is_listed - check whether the class line lists an attribute
 *    return: true if listed
 *    context(in): current context
 *    att(in): attribute of the current class
 */
static bool
ldr_attr_is_listed (LDR_CONTEXT *context, SM_ATTRIBUTE *att)
{
  DB_ATTDESC *db_attdesc;
  int i;

  for (i = 0; i < context->num_attrs; i++)
    {
      db_attdesc = context->attrs[i].attdesc;
      if (db_attdesc->name_space == att->header.name_space
	  && intl_identifier_casecmp (db_attdesc->name, att->header.name) == 0)
	{
	  return true;
	}
    }

  return false;
}

/*
 * ldr_null_unlisted_attrs - set every instance attribute the class line does
 *                           not list to NULL
 *    return: NO_ERROR if successful, error code otherwise
 *    context(in/out): context
 */
static int
ldr_null_unlisted_attrs (LDR_CONTEXT *context)
{
  int err = NO_ERROR;
  SM_CLASS *class_;
  SM_ATTRIBUTE *att;

  CHECK_ERR (err, au_fetch_class (context->cls, &class_, AU_FETCH_READ, AU_SELECT));

  for (att = class_->attributes; att != NULL; att = (SM_ATTRIBUTE *) att->header.next)
    {
      if (!ldr_attr_is_listed (context, att))
	{
	  CHECK_ERR (err, ldr_null_instance_attr (context, att));
	}
    }

error_exit:
  return err;
}

/*
 * ldr_reset_context -
 *    return:
 *    context():
 */
static int
ldr_reset_context (LDR_CONTEXT *context)
{
  int err = NO_ERROR;
  INST_INFO *inst = NULL;
  bool is_reserved = false;

  /*
   * Check that we are not dealing with class attributes, use attribute_type
   * Do not create instances for class attributes.
   */
  if (context->cls && context->attr_type == LDR_ATTRIBUTE_ANY && context->constructor == NULL)
    {

      /* Check that this instance was not a forward reference */
      if (context->table && context->inst_num > -1)
	{
	  inst = otable_find (context->table, context->inst_num);
	  is_reserved = (inst != NULL && (inst->flags & INST_FLAG_RESERVED));
	}

      if (is_reserved)
	{
	  /*
	   * This instance was already referenced and a workspace MOP created.
	   */
	  context->obj = ws_mop (& (inst->oid), context->cls);
	  if (context->obj == NULL)
	    {
	      err = er_filter_errid (false);
	      display_error (0);
	      goto error_exit;
	    }
	  /*
	   * If this was a forward reference from a class attribute than we
	   * do not want to mark it as releasable.
	   */
	  if (! (inst->flags & INST_FLAG_CLASS_ATT))
	    {
	      ws_release_instance (context->obj);
	    }
	}
      else
	{
	  /* an object lists the columns it carries; the rest are stored as NULL, not defaulted */
	  context->obj = db_create_without_defaults (context->cls);
	  if (context->obj == NULL)
	    {
	      err = er_filter_errid (false);
	      display_error (0);
	      goto error_exit;
	    }

	  /* set pruning type to be performed on this object */
	  context->obj->pruning_type = context->class_type;

	  /*
	   * Mark this mop as released so that we can cull it when we
	   * complete inserting this instance.
	   */
	  ws_release_instance (context->obj);
	}
      CHECK_ERR (err,
		 au_fetch_instance (context->obj, &context->mobj, AU_FETCH_UPDATE, LC_FETCH_MVCC_VERSION, AU_UPDATE));
      if (is_reserved)
	{
	  /* the forward reference created it with defaults */
	  CHECK_ERR (err, ldr_null_unlisted_attrs (context));
	}
      ws_pin_instance_and_class (context->obj, &context->obj_pin, &context->class_pin);
      ws_class_has_object_dependencies (context->cls);
    }
  context->next_attr = 0;
  ldr_clear_err_count (context);

error_exit:
  CHECK_CONTEXT_VALIDITY (context, err != NO_ERROR);
  return err;
}

/*
 * ldr_flush -
 *    return:
 *    context():
 */
static void
ldr_flush (LDR_CONTEXT *context)
{
  if (context->cls)
    {
      ws_intern_instances (context->cls);
    }
  context->flush_total += 1;
  context->inst_count = 0;
}

/*
 * ldr_stored_objects - the number of objects created so far less those the server did not store because their
 *                      flush error was ignored
 *    return: object count
 * Note:
 *    An ignored object is known only after it is flushed, so the count is exact only for objects flushed so far.
 */
static int64_t
ldr_stored_objects (void)
{
  return Total_objects - Flush_ignored_objects;
}

/*
 * ldr_flush_ignored_handler - called by the flush for each object the server did not store because its error was
 *                             on the --error-control-file list
 *    return: void
 *    mop(in): the object, or NULL when the workspace does not have it any longer
 * Note:
 *    A commit flushes every dirty object, also those a forward reference created before their line is read. Those
 *    are not counted yet, so they are left out. Any other object is one insert_instance () counted, and only the
 *    instances of the current class are flushed without their class being finished.
 */
static void
ldr_flush_ignored_handler (MOP mop)
{
  if (mop != NULL && ldr_Reserved_mops.find (mop) != ldr_Reserved_mops.end ())
    {
      return;
    }

  Flush_ignored_objects++;
  if (ldr_Current_context != NULL)
    {
      ldr_Current_context->flush_ignored++;
    }
}

/*
 * check_commit - check interrupt and commit w.r.t. commit period
 *    return: NO_ERROR if successful, error code otherwise
 *    context(in): context
 * Note:
 *    Checks to see if the interrupt flag was raised. If it was we check
 *    the interrupt type. We abort or commit based on the interrupt type.
 *    The interrupt type is determined by whether logging was enabled or not.
 *    Checks the state of the periodic commit counters.
 *    If this is enabled and the counter goes to zero, we commit
 *    the transaction.
 */
static int
check_commit (LDR_CONTEXT *context)
{
  int err = NO_ERROR;
  int64_t committed_instances = 0;

  /* Check interrupt flag */
  if (ldr_Load_interrupted)
    {
      print_log_msg (1, "%s", msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_LOADDB, LOADDB_MSG_SIG1));

      if (ldr_Load_interrupted == LDR_STOP_AND_ABORT_INTERRUPT)
	{
	  CHECK_ERR (err, db_abort_transaction ());
	  display_error_line (-1);
	  fprintf (stderr, "%s", msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_LOADDB, LOADDB_MSG_INTERRUPTED_ABORT));
	  committed_instances = Last_committed_objects;
	}
      else
	{
	  if (context->cls != NULL)
	    {
	      CHECK_ERR (err, ldr_assign_all_perm_oids ());
	      CHECK_COMMIT (err);
	      ldr_Lob_pending.clear ();
	      Last_committed_line = ldr_Driver->get_scanner ().lineno () - 1;
	      /* The current object is committed but not yet counted */
	      committed_instances = ldr_stored_objects () + 1;
	      display_error_line (-1);
	      fprintf (stderr,
		       "%s", msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_LOADDB, LOADDB_MSG_INTERRUPTED_COMMIT));
	    }
	}

      /* Invoke post interrupt callback function */
      if (ldr_post_interrupt_handler != NULL)
	{
	  (*ldr_post_interrupt_handler) (committed_instances);
	}

      /* the transaction is over; the error keeps the callers from counting the current object */
      ldr_Driver->stop ();
      return ER_FAILED;
    }

  if (context->args->periodic_commit)
    {
      context->commit_counter--;
      if (context->commit_counter <= 0)
	{
	  if (context->cls != NULL)
	    {
	      print_log_msg (context->args->verbose, "%s",
			     msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_LOADDB, LOADDB_MSG_COMMITTING));
	      CHECK_ERR (err, ldr_assign_all_perm_oids ());
	      CHECK_COMMIT (err);
	      ldr_Lob_pending.clear ();
	      Last_committed_line = ldr_Driver->get_scanner ().lineno () - 1;
	      context->commit_counter = context->args->periodic_commit;
	      /* The current object is committed but not yet counted. Count after the commit flushed the objects. */
	      Last_committed_objects = ldr_stored_objects () + 1;

	      /* Invoke post commit callback function */
	      if (ldr_post_commit_handler != NULL)
		{
		  (*ldr_post_commit_handler) (Last_committed_objects);
		}

	      /* After a commit we need to ensure that our attributes and attribute descriptors are updated. The commit
	       * process can pull these from under us if another client is also updating the class. */
	      CHECK_ERR (err, ldr_refresh_attrs (context));
	    }
	}
    }

error_exit:
  if (err != NO_ERROR)
    {
      display_error_line (-1);
      fprintf (stderr, "%s\n", db_error_string (3));
      committed_instances = (-1);
      CHECK_CONTEXT_VALIDITY (context, true);
      ldr_increment_err_count (context, 1);
    }
  return err;
}

/*
 * ldr_restore_pin_and_drop_obj - restore pin flag of a object and delete the
 * object optionally
 *    return: in
 *    context(in/out):
 *    drop_obj(in): if set, delete object also
 */
/*
 * ldr_delete_pending_internal_lobs - delete the chains written for rows the load will not store
 *    context(in): current class context
 *    from(in): first pending entry to delete; the entries before it stay pending
 */
static int
ldr_delete_pending_internal_lobs (LDR_CONTEXT *context, size_t from)
{
  THREAD_ENTRY *thread_p = thread_get_thread_entry_info ();
  OID *class_oid = (context->cls != NULL) ? WS_OID (context->cls) : NULL;
  VFID lob_vfid = VFID_INITIALIZER;
  int err = NO_ERROR;

  if (from < ldr_Lob_pending.size () && class_oid != NULL && !OID_ISNULL (class_oid))
    {
      err = heap_internal_lob_get_class_vfid (thread_p, class_oid, &lob_vfid);
      for (size_t i = from; err == NO_ERROR && i < ldr_Lob_pending.size (); i++)
	{
	  err = internal_lob_delete (thread_p, lob_vfid, ldr_Lob_pending[i], true);
	}
    }
  if (from < ldr_Lob_pending.size ())
    {
      ldr_Lob_pending.resize (from);
    }
  return err;
}

static void
ldr_restore_pin_and_drop_obj (LDR_CONTEXT *context, bool drop_obj)
{
  if (context->obj)
    {
      ws_restore_pin (context->obj, context->obj_pin, context->class_pin);
      if (drop_obj)
	{
	  db_drop (context->obj);
	  context->obj = NULL;
	}
    }
}

/*
 * ldr_fini_context - finish parse context
 *    return: NO_ERROR if successful, error code otherwise
 *    context(in/out): context
 */
static int
ldr_finish_context (LDR_CONTEXT *context)
{
  int err = er_filter_errid (false);

  if (err != NO_ERROR)
    {
      CHECK_CONTEXT_VALIDITY (context, true);
    }
  else
    {
      if (!context->validation_only)
	{
	  /*
	   * Get permanent oids for the current class,
	   * Note : we have to this even if the instance total is 0 since
	   * we might have had forward object references, specified from
	   * class DEFAULT, SHARED or CLASS attributes
	   */
	  CHECK_ERR (err, ldr_assign_all_perm_oids ());
	  /* Need to flush the class now, for class attributes. Class objects are flushed during a commit, if
	   * ws_intern_instances() is called and culls object references from within a class_object the class_object
	   * will loose these references. */
	  if (context->attr_type != LDR_ATTRIBUTE_ANY)
	    {
	      if (locator_flush_class (context->cls) != NO_ERROR)
		{
		  CHECK_ERR (err, er_errid ());
		}
	    }
	}
      if (context->inst_total && context->valid)
	{
	  if (!context->validation_only)
	    {
	      int flush_err;

	      ldr_flush (context);
	      flush_err = er_errid ();
	      CHECK_ERR (err, flush_err);
	      if (flush_err != NO_ERROR)
		{
		  /* an ignored flush error drops the rows, as the periodic flush does; a retry would find no chain */
		  ws_decache_all_instances (context->cls);
		}
	      /* All objects of the class are flushed now: leave out those the server did not store */
	      context->inst_total -= context->flush_ignored;
	    }
	  ldr_Lob_pending.clear ();
	  if (context->args->verbose)
	    {
	      /*
	       * Without the class name on a validation walk. The name is known there now -
	       * ldr_act_init_context () keeps it so a message can say which class refused a
	       * line - but this counting line has always come out bare on that walk, and
	       * callers filter it by that shape.
	       */
	      fprintf (stdout, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_LOADDB, LOADDB_MSG_INSTANCE_COUNT),
		       (!context->validation_only && context->class_name != NULL) ? context->class_name : "",
		       context->inst_total);
	    }
	}
    }

  /* Reset the mode to deal with attributes */
  context->act_mode = LDR_ACT_ATTR;

#if defined(CUBRID_DEBUG) || defined(CUBRID_DEBUG_TEST)
  if (err == NO_ERROR)
    {
      if (context->inst_total)
	{
	  printf ("%ld %s %s inserted in %d %s\n", context->inst_total, ldr_class_name (context),
		  context->inst_total == 1 ? "instance" : "instances", context->flush_total,
		  context->flush_total == 1 ? "flush" : "flushes");
	}

      if (context->err_total)
	{
	  printf ("%d %s %s ignored because of errors\n", context->err_total, ldr_class_name (context),
		  context->err_total == 1 ? "instance" : "instances");
	}
    }
#endif /* CUBRID_DEBUG */

  ldr_clear_and_free_context (context);

error_exit:
  if (err != NO_ERROR)
    {
      ldr_abort ();
    }
  return (err);
}

/*
 * ldr_count_invalid_class - count a class that cannot take rows, where it is reported
 *    return: void
 *    context(in): current context
 * Note:
 *    The syntax-checking walk only. The class is said to be wrong once, on its %class
 *    line, so it counts once there, and its rows do not count again; see
 *    ldr_invalid_class_counted. The error the lookup left is cleared too: it has been
 *    said, and left set, process_line () says it a second time on the first row.
 */
static void
ldr_count_invalid_class (LDR_CONTEXT *context)
{
  if (!context->validation_only)
    {
      return;
    }

  ldr_increment_err_total ();
  ldr_invalid_class_counted = true;
  er_clear ();
}

/*
 * ldr_act_init_context -
 *    return:
 *    context():
 *    class_name():
 *    len():
 */
static void
ldr_act_init_context (LDR_CONTEXT *context, const char *class_name, size_t len)
{
  int err = NO_ERROR;
  DB_OBJECT *class_mop;

  CHECK_SKIP ();

  er_clear ();

  /* A new class: its rows have not been counted yet. */
  ldr_invalid_class_counted = false;

  err = ldr_finish_context (context);
  if (err != NO_ERROR)
    {
      if (!ldr_Driver->is_stopped ())
	{
	  display_error (-1);
	}
      return;
    }
  if (class_name)
    {
      const char *dot = NULL;
      int len = 0, sub_len = 0;

      len = STATIC_CAST (int, strlen (class_name));

      dot = strchr (class_name, '.');
      if (dot)
	{
	  /* user specified name */
	  if (db_get_client_type () == DB_CLIENT_TYPE_ADMIN_LOADDB_COMPAT_UNDER_11_2)
	    {
	      db_set_client_type (DB_CLIENT_TYPE_ADMIN_LOADDB_COMPAT_UNDER_11_4);
	    }

	  /* user name of user specified name */
	  sub_len = STATIC_CAST (int, dot - class_name);
	  if (sub_len >= DB_MAX_USER_LENGTH)
	    {
	      display_error_line (0);
	      PRINT_AND_LOG_ERR_MSG (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_LOADDB,
						     LOADDB_MSG_EXCEED_MAX_USER_LEN),
				     DB_MAX_USER_LENGTH - 1);
	      CHECK_CONTEXT_VALIDITY (context, true);
	      ldr_count_invalid_class (context);
	      ldr_abort ();
	      goto error_exit;
	    }
	}

      /* class name, without the user name: it is stored in lower case, which can be longer than the name as typed */
      sub_len = intl_identifier_lower_string_size (dot != NULL ? dot + 1 : class_name);
      if (sub_len >= DB_MAX_IDENTIFIER_LENGTH - DB_MAX_USER_LENGTH)
	{
	  display_error_line (0);
	  PRINT_AND_LOG_ERR_MSG (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_LOADDB,
						 LOADDB_MSG_EXCEED_MAX_LEN),
				 DB_MAX_IDENTIFIER_LENGTH - DB_MAX_USER_LENGTH - 1);
	  CHECK_CONTEXT_VALIDITY (context, true);
	  ldr_count_invalid_class (context);
	  ldr_abort ();
	  goto error_exit;
	}

      class_mop = ldr_find_class (class_name);
      if (class_mop == NULL)
	{
	  display_error_line (0);
	  fprintf (stderr, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_LOADDB, LOADDB_MSG_UNKNOWN_CLASS),
		   class_name);
	  if (context->validation_only && er_errid () != NO_ERROR && er_errid () != ER_LC_UNKNOWN_CLASSNAME)
	    {
	      /* The lookup failed for a reason of its own; the message above does not say it. */
	      display_error (0);
	    }
	  CHECK_CONTEXT_VALIDITY (context, true);
	  ldr_count_invalid_class (context);
	  ldr_abort ();
	  goto error_exit;
	}
      /*
       * Cache the class name. This will be used if we have a periodic
       * commit and need to refresh the class
       * This is a temporary fix, we will have to cache all the class
       * names that we deal with, and refetch the classes and locks
       * after a periodic commit.
       *
       * A validation run keeps it too. It resolves no class object, so this is the
       * only name it has to put in a message.
       */
      context->class_name = (char *) malloc (len + 1);
      if (context->class_name == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LDR_MEMORY_ERROR, 0);
	  CHECK_CONTEXT_VALIDITY (context, true);
	  ldr_abort ();
	  goto error_exit;
	}
      memcpy (context->class_name, class_name, len);
      context->class_name[len] = '\0';

      if (!context->validation_only)
	{
	  context->cls = class_mop;

	  if (is_internal_class (context->cls))
	    {
	      err = ER_LDR_SYSTEM_CLASS;
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, err, 1, class_name);
	      CHECK_CONTEXT_VALIDITY (context, true);
	      display_error (-1);
	      ldr_abort ();
	      CHECK_ERR (err, err);
	    }
	  err = sm_partitioned_class_type (class_mop, &context->class_type, NULL, NULL);
	  if (err != NO_ERROR)
	    {
	      CHECK_CONTEXT_VALIDITY (context, true);
	      ldr_abort ();
	      goto error_exit;
	    }
	}
    }

  context->valid = true;
  if (context->args->verbose && class_name != NULL)
    {
      fprintf (stdout, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_LOADDB, LOADDB_MSG_CLASS_TITLE),
	       class_name);
      fflush (stdout);
    }

  CHECK_VALIDATION_ONLY (context);

  if (context->cls)
    {
      if ((context->table = otable_find_class (context->cls)) == NULL)
	{
	  err = ER_LDR_MEMORY_ERROR;
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, err, 0);
	  display_error (-1);
	  ldr_internal_error (context);
	  CHECK_CONTEXT_VALIDITY (context, true);
	}
    }

error_exit:
  return;
}

/*
 * ldr_act_check_missing_non_null_attrs - xxx
 *    return:
 *    context(in): current context
 * Note:
 *      xxx
 */
static int
ldr_act_check_missing_non_null_attrs (LDR_CONTEXT *context)
{
  int err = NO_ERROR;
  SM_CLASS *class_;
  SM_ATTRIBUTE *att;

  CHECK_SKIP_WITH (err);
  RETURN_IF_NOT_VALID_WITH (context, err);

  if (context->validation_only)
    {
      goto error_exit;
    }

  err = au_fetch_class (context->cls, &class_, AU_FETCH_READ, AU_SELECT);
  if (err != NO_ERROR)
    {
      goto error_exit;
    }

  switch (context->attr_type)
    {
    case LDR_ATTRIBUTE_CLASS:
      att = class_->class_attributes;
      break;
    case LDR_ATTRIBUTE_SHARED:
      att = class_->shared;
      break;
    case LDR_ATTRIBUTE_ANY:
    case LDR_ATTRIBUTE_DEFAULT:
      att = class_->attributes;
      break;
    default:
      att = NULL;		/* impossible case */
      break;
    }
  if (att == NULL)
    {
      goto error_exit;		/* do nothing */
    }

  for (; att != NULL; att = (SM_ATTRIBUTE *) att->header.next)
    {
      if ((att->flags & SM_ATTFLAG_NON_NULL) && !ldr_attr_is_listed (context, att))
	{
	  char class_attr[DB_MAX_IDENTIFIER_LENGTH * 2];

	  snprintf (class_attr, DB_MAX_IDENTIFIER_LENGTH * 2, "%s.%s", context->class_name, att->header.name);
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OBJ_ATTRIBUTE_CANT_BE_NULL, 1, class_attr);
	  CHECK_ERR (err, ER_OBJ_ATTRIBUTE_CANT_BE_NULL);
	}
    }

error_exit:
  if (err != NO_ERROR)
    {
      CHECK_CONTEXT_VALIDITY (context, true);
      ldr_abort ();
    }
  return err;
}

/*
 * ldr_store_convert - this slot converts the token and names it when that fails
 *    attdesc(out): descriptor being built
 *    slot(in): the parser type this applies to
 *    direct(in): the instance image can take the value as it is
 *    bound_bit(in): for a direct store, whether the attribute carries a bound bit
 * Note:
 *    The conversion is whatever the shared table holds for this slot and the
 *    attribute's domain: a parse as the attribute's own type where the two agree -
 *    LDR_DATE on a DATE column - and a parse into the literal's natural type followed
 *    by the engine's cast everywhere else.
 *
 *    What this says, and ldr_store_cast () does not, is that a failure names the value
 *    and the attribute. The file said "this is a time" and the attribute is a time, so
 *    the token is worth naming.
 */
static void
ldr_store_convert (LDR_ATTDESC *attdesc, data_type slot, bool direct, bool bound_bit)
{
  attdesc->store[slot].handler = NULL;
  attdesc->store[slot].name_attr = true;
  attdesc->store[slot].direct = direct;
  attdesc->store[slot].bound_bit = bound_bit;
}

/*
 * ldr_store_cast - this slot casts the token from another type, then stores
 *    attdesc(out): descriptor being built
 *    slot(in): the parser type this applies to
 *    direct(in): the instance image can take the value as it is
 *    bound_bit(in): for a direct store, whether the attribute carries a bound bit
 * Note:
 *    Same conversion, different failure. The token is a literal of one type
 *    standing in for another - a quoted string in a date column, say - which
 *    loaddb accepts the way INSERT does. When it does not fit, nothing was
 *    parsed as the attribute's type, so there is nothing to name beyond the
 *    domain conflict the caller already reports.
 */
static void
ldr_store_cast (LDR_ATTDESC *attdesc, data_type slot, bool direct, bool bound_bit)
{
  ldr_store_convert (attdesc, slot, direct, bound_bit);
  attdesc->store[slot].name_attr = false;
}

/*
 * ldr_store_handler - this slot is not "convert, then store"
 *    attdesc(out): descriptor being built
 *    slot(in): the parser type this applies to
 *    handler(in): what to call instead
 * Note:
 *    name_attr is cleared. A %constructor line converts by the slot's own type without
 *    going through the handler, and this slot holds one because the token is not a value
 *    of the attribute's type - a collection, a reference, or a type the class refuses. A
 *    failure there has nothing to name beyond the domain conflict the caller reports.
 */
static void
ldr_store_handler (LDR_ATTDESC *attdesc, data_type slot, LDR_SETTER handler)
{
  attdesc->store[slot].handler = handler;
  attdesc->store[slot].name_attr = false;
}

/*
 * ldr_act_add_attr - Sets up the appropriate setters for the dealing with the
 * attributes.
 *    return: void
 *    context(in/out): current context
 *    attr_name(in): attribute name token
 *    len(in): length of token
 * Note:
 *      Determines the target type and sets the setter accordingly
 */
static void
ldr_act_add_attr (LDR_CONTEXT *context, const char *attr_name, size_t len)
{
  int err = NO_ERROR;
  int i, n;
  LDR_ATTDESC *attdesc, *attrs_old;

  CHECK_SKIP ();
  RETURN_IF_NOT_VALID (context);

  if (context->validation_only)
    {
      context->num_attrs += 1;
      goto error_exit;
    }

  n = context->num_attrs + context->arg_count;

  attrs_old = context->attrs;
  context->attrs = (LDR_ATTDESC *) realloc (context->attrs, (n + 1) * sizeof (context->attrs[0]));
  if (context->attrs == NULL)
    {
      free_and_init (attrs_old);	/* Prevent leakage if realloc fails */
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LDR_MEMORY_ERROR, 0);
    }

  CHECK_PTR (err, context->attrs);
  attdesc = &context->attrs[n];

  attdesc->attdesc = NULL;
  attdesc->att = NULL;
  attdesc->conv_att = NULL;
  db_make_null (&attdesc->ctor_val);
  attdesc->ref_class = NULL;
  attdesc->collection_domain = NULL;

  /*
   * Initialize the setters to something that hopefully won't crash and
   * burn if either of the following initialization calls fails.
   */
  for (i = 0; i < NUM_LDR_TYPES; i++)
    {
      ldr_store_handler (attdesc, (data_type) i, &ldr_ignore);
    }

  if (context->constructor)
    {
      /*
       * At this point the parser has seen the CONSTRUCTOR syntax.
       * We are dealing with arguments for the constructor.
       * There is no attribute descriptor for method arguments so a check
       * to see that the number of args is within the number of args specified
       * is made and the function returns.
       */
      if (context->constructor->signatures->num_args
	  && (context->arg_count >= context->constructor->signatures->num_args))
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LDR_UNEXPECTED_ARGUMENT, 1,
		  context->constructor->signatures->num_args);
	  CHECK_ERR (err, ER_LDR_UNEXPECTED_ARGUMENT);
	}
      return;
    }

  CHECK_ERR (err,
	     db_get_attribute_descriptor (context->cls, attr_name, context->attr_type == LDR_ATTRIBUTE_CLASS, true,
					  &attdesc->attdesc));
  CHECK_ERR (err, ldr_fetch_att (context, attdesc));

  context->num_attrs += 1;

  /*
   * When dealing with class attributes the normal setters are not used, since
   * they rely on the use of an empty instance.
   */
  if (context->attr_type != LDR_ATTRIBUTE_ANY)
    {
      int invalid_attr = 0;
      /*
       * Set elements need to be gathhers in a collection value bucket
       * We can use the existing setter for this.
       */
      if (TP_IS_SET_TYPE (TP_DOMAIN_TYPE (attdesc->att->domain)))
	{
	  ldr_store_handler (attdesc, LDR_COLLECTION, &ldr_collection_db_collection);
	  CHECK_ERR (err, select_set_domain (context, attdesc->att->domain, & (attdesc->collection_domain)));
	}
      if (context->attr_type == LDR_ATTRIBUTE_SHARED)
	{
	  if (attdesc->att->header.name_space != ID_SHARED_ATTRIBUTE)
	    {
	      invalid_attr = 1;
	    }
	}
      else if (context->attr_type == LDR_ATTRIBUTE_CLASS)
	{
	  if (attdesc->att->header.name_space != ID_CLASS_ATTRIBUTE)
	    {
	      invalid_attr = 1;
	    }
	}
      if (invalid_attr)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LDR_INVALID_CLASS_ATTR, 2, ldr_attr_name (context),
		  ldr_class_name (context));
	  CHECK_ERR (err, ER_LDR_INVALID_CLASS_ATTR);
	}
      goto error_exit;
    }

  /*
   * Now that we know we really have an attribute descriptor and a
   * SM_ATTRIBUTE, we can go ahead and initialize our setters to
   * something that can exploit them.
   */
  for (i = 0; i < NUM_LDR_TYPES; i++)
    {
      ldr_store_handler (attdesc, (data_type) i, &ldr_mismatch);
    }

  /*
   * Allow loaddb to support the typecasts implicitly permitted by INSERT, ensuring
   * identical results between INSERT and loaddb.
   * These literal kinds are converted to their natural type and cast to the column's by
   * fallback_convert (), through the engine's own tp_value_cast () and in the coercion
   * mode check_att_domain () picks. The object template is handed a value already in
   * the attribute's domain, so it has nothing left to coerce.
   */
  ldr_store_handler (attdesc, LDR_NULL, &ldr_null_db_generic);
  ldr_store_convert (attdesc, LDR_INT, false, false);
  ldr_store_convert (attdesc, LDR_NUMERIC, false, false);
  ldr_store_convert (attdesc, LDR_DOUBLE, false, false);
  ldr_store_convert (attdesc, LDR_FLOAT, false, false);

  /*
   * A typed literal standing in for another domain is a cast, not a parse, so it is
   * quiet the way LDR_STR below is. The domain cases further down overwrite the slot
   * that really does parse the token - LDR_DATE on a DATE column, and so on - and those
   * keep naming the value and the attribute when they fail.
   */
  ldr_store_cast (attdesc, LDR_DATE, false, false);
  ldr_store_cast (attdesc, LDR_TIME, false, false);
  ldr_store_cast (attdesc, LDR_TIMESTAMP, false, false);
  ldr_store_cast (attdesc, LDR_TIMESTAMPLTZ, false, false);
  ldr_store_cast (attdesc, LDR_TIMESTAMPTZ, false, false);
  ldr_store_cast (attdesc, LDR_DATETIME, false, false);
  ldr_store_cast (attdesc, LDR_DATETIMELTZ, false, false);
  ldr_store_cast (attdesc, LDR_DATETIMETZ, false, false);
  ldr_store_cast (attdesc, LDR_BSTR, false, false);
  ldr_store_cast (attdesc, LDR_XSTR, false, false);
  ldr_store_cast (attdesc, LDR_MONETARY, false, false);

  /* To behave identically to CS mode, let an unspecified domain take a string as a cast, not a mismatch */
  ldr_store_cast (attdesc, LDR_STR, false, false);

  switch (TP_DOMAIN_TYPE (attdesc->att->domain))
    {
    case DB_TYPE_CHAR:
    case DB_TYPE_VARCHAR:
      ldr_store_convert (attdesc, LDR_STR, true, false);
      break;

    case DB_TYPE_BIGINT:
    case DB_TYPE_INTEGER:
    case DB_TYPE_SHORT:
      ldr_store_convert (attdesc, LDR_INT, true, true);
      break;

    case DB_TYPE_FLOAT:
    case DB_TYPE_DOUBLE:
      ldr_store_convert (attdesc, LDR_INT, true, true);
      ldr_store_convert (attdesc, LDR_NUMERIC, true, true);
      ldr_store_convert (attdesc, LDR_DOUBLE, true, true);
      ldr_store_convert (attdesc, LDR_FLOAT, true, true);
      break;

    case DB_TYPE_NUMERIC:
      ldr_store_convert (attdesc, LDR_INT, false, false);
      ldr_store_convert (attdesc, LDR_NUMERIC, false, false);
      ldr_store_convert (attdesc, LDR_DOUBLE, false, false);
      ldr_store_convert (attdesc, LDR_FLOAT, false, false);
      break;

    case DB_TYPE_DATE:
      ldr_store_convert (attdesc, LDR_DATE, true, true);
      break;

    case DB_TYPE_TIME:
      ldr_store_convert (attdesc, LDR_TIME, true, true);
      break;

    case DB_TYPE_TIMESTAMP:
      ldr_store_convert (attdesc, LDR_TIMESTAMP, true, true);
      break;

    case DB_TYPE_TIMESTAMPLTZ:
      ldr_store_convert (attdesc, LDR_TIMESTAMPLTZ, true, true);
      break;

    case DB_TYPE_TIMESTAMPTZ:
      ldr_store_convert (attdesc, LDR_TIMESTAMPTZ, true, true);
      break;

    case DB_TYPE_DATETIME:
      ldr_store_convert (attdesc, LDR_DATETIME, true, true);
      break;

    case DB_TYPE_DATETIMELTZ:
      ldr_store_convert (attdesc, LDR_DATETIMELTZ, true, true);
      break;

    case DB_TYPE_DATETIMETZ:
      ldr_store_convert (attdesc, LDR_DATETIMETZ, true, true);
      break;

    case DB_TYPE_SET:
    case DB_TYPE_MULTISET:
    case DB_TYPE_SEQUENCE:
      ldr_store_handler (attdesc, LDR_COLLECTION, &ldr_collection_db_collection);
      CHECK_ERR (err, select_set_domain (context, attdesc->att->domain, & (attdesc->collection_domain)));
      break;

    case DB_TYPE_OBJECT:
    case DB_TYPE_VOBJ:
      ldr_store_handler (attdesc, LDR_CLASS_OID, &ldr_class_oid_db_object);
      ldr_store_handler (attdesc, LDR_OID, &ldr_oid_db_object);
      break;

    case DB_TYPE_BIT:
    case DB_TYPE_VARBIT:
      ldr_store_convert (attdesc, LDR_BSTR, false, false);
      ldr_store_convert (attdesc, LDR_XSTR, false, false);
      break;

    case DB_TYPE_BLOB:
      ldr_store_handler (attdesc, LDR_BSTR, &ldr_bstr_db_blob);
      ldr_store_handler (attdesc, LDR_XSTR, &ldr_xstr_db_blob);
      ldr_store_handler (attdesc, LDR_INTERNAL_LOB_REF, &ldr_internal_lob_ref_db_lob);
      break;

    case DB_TYPE_CLOB:
      ldr_store_handler (attdesc, LDR_STR, &ldr_str_db_clob);
      ldr_store_handler (attdesc, LDR_INTERNAL_LOB_REF, &ldr_internal_lob_ref_db_lob);
      break;

    case DB_TYPE_BFILE:
    case DB_TYPE_CFILE:
      ldr_store_cast (attdesc, LDR_ELO_EXT, true, false);
      ldr_store_handler (attdesc, LDR_ELO_INT, &ldr_elo_int_db_elo);
      break;

    case DB_TYPE_MONETARY:
      ldr_store_convert (attdesc, LDR_MONETARY, true, true);
      break;

    case DB_TYPE_JSON:
      // Should be ldr_store_cast (attdesc, LDR_STR, false, false);
      // However, since it is already the default, we leave this trace as a comment.
      break;

    case DB_TYPE_ENUMERATION:
      /*
       * An integer picks the element by its index: a cast into the enumeration, as a
       * string is, not a parse as one. An index the enumeration does not have says the
       * domain conflict alone, as it does for a string, in CS mode and from a binary
       * section, where nothing names the token.
       */
      ldr_store_cast (attdesc, LDR_INT, false, false);
      break;

    default:
      break;
    }

error_exit:
  if (err != NO_ERROR)
    {
      CHECK_CONTEXT_VALIDITY (context, true);
      ldr_abort ();
    }
  return;
}

/*
 * ldr_refresh_attrs - refresh the attributes and attribute descriptors for
 * a class.
 *    return: error code
 *    context(in): context
 * Note:
 *   This is called after a periodic commit to refresh the attributes and
 *   attribute descriptors for a class. These may have been pulled from under
 *   us if another client updated the class.
 *   The attrs, LDR_ATTRS array, is traversed and each attribute, and
 *   attribute descriptor is refreshed for the current class.
 */
static int
ldr_refresh_attrs (LDR_CONTEXT *context)
{
  int err = NO_ERROR;
  DB_ATTDESC *db_attdesc;
  LDR_ATTDESC *attdesc;
  int i;

  context->cls = ldr_find_class (context->class_name);
  if (context->cls == NULL)
    {
      display_error (0);
      return er_filter_errid (false);
    }

  for (i = 0; i < context->num_attrs; i += 1)
    {
      attdesc = & (context->attrs[i]);
      CHECK_ERR (err,
		 db_get_attribute_descriptor (context->cls, attdesc->attdesc->name,
					      context->attr_type == LDR_ATTRIBUTE_CLASS, true, &db_attdesc));
      /* Free existing descriptor */
      db_free_attribute_descriptor (attdesc->attdesc);
      attdesc->attdesc = db_attdesc;
      /* Get refreshed attribute */
      CHECK_ERR (err, ldr_fetch_att (context, attdesc));
    }

error_exit:
  return err;
}

/*
 * ldr_act_restrict_attributes - called after ldr_start_class to indicate that
 * the attributes being added are class/shared attributes rather than normal
 * instance attributes.
 *    return: none
 *    context(in):
 *    type(in): type of attributes to expect
 */
static void
ldr_act_restrict_attributes (LDR_CONTEXT *context, attribute_type type)
{

  CHECK_SKIP ();
  RETURN_IF_NOT_VALID (context);

  context->attr_type = type;

  if (!context->validation_only)
    {
      /* Set the appropriate mode to handle class attributes */
      context->act_mode = LDR_ACT_CLASS_ATTR;
    }
}

/*
 * update_default_count - Updates the default instances counter.
 *    return: none
 *    table(out):
 *    oid(in): not used
 */
static int
update_default_count (CLASS_TABLE *table, OID *oid)
{
  ldr_Current_context->default_count++;
  table->total_inserts++;
  return NO_ERROR;
}

/*
 * update_default_instances_stats - Update the statics of the number of
 * instances referenced but never actually defined in the loader input file.
 *    return: NO_ERROR if successful, error code otherwise
 *    context(in): context
 * Note:
 *    These will be inserted with all default values.
 */
static int
update_default_instances_stats (LDR_CONTEXT *context)
{
  int err;

  context->default_count = 0;

  /*
   * note that if we run out of space, the context->valid flag will get
   * turned off, insert_default_instance needs to check this
   */
  err = otable_map_reserved (update_default_count, 1);

  return err;
}

/*
 * ldr_destroy -
 *    return:
 *    context():
 *    err():
 */
static int
ldr_destroy (LDR_CONTEXT *context, int err)
{
  int finish_error = NO_ERROR;

  if (err)
    {
      ldr_clear_and_free_context (context);
    }
  else
    {
      finish_error = ldr_finish_context (context);
      if (!finish_error && !context->validation_only && ! (context->err_total))
	{
	  finish_error = update_default_instances_stats (context);
	}
    }

  return finish_error;
}

/*
 * insert_instance - Adds the instance to the loader internal oid table,
 * otable, and adds the mop to the list of mops that require permanent oids,
 * prior to flushing.
 *    return: NO_ERROR if successful, error code otherwise
 *    context(in/out): context
 */
static int
insert_instance (LDR_CONTEXT *context)
{
  int err = NO_ERROR;
  INST_INFO *inst;

  if (!context->validation_only)
    {
      if (context->obj)
	{
	  /*
	   * Note : instances without ids are not inserted in the otable as
	   * there can not be referenced from the load file.
	   */
	  if (context->inst_num >= 0)
	    {
	      if (context->args->no_oid_hint)
		{
		  CHECK_ERR (err, ldr_add_mop_tempoid_map (context->obj, context->table, context->inst_num));
		}
	      else
		{
		  inst = otable_find (context->table, context->inst_num);

		  if (inst == NULL || ! (inst->flags & INST_FLAG_RESERVED))
		    {
		      CHECK_ERR (err, otable_insert (context->table, WS_REAL_OID (context->obj), context->inst_num));
		      CHECK_PTR (err, inst = otable_find (context->table, context->inst_num));
		      CHECK_ERR (err, ldr_add_mop_tempoid_map (context->obj, context->table, context->inst_num));
		    }
		  else
		    {
		      err = otable_update (context->table, context->inst_num);
		    }

		}
	    }
	  if (!err)
	    {
	      if (!ldr_Reserved_mops.empty ())
		{
		  /* a forward reference created this object: it is counted from now on */
		  ldr_Reserved_mops.erase (context->obj);
		}
	      context->obj = NULL;
	      context->table->total_inserts++;
	      err = check_commit (context);
	    }
	}
    }

  if (err)
    {
      ldr_internal_error (context);
    }
  else
    {
      context->inst_count++;
      context->inst_total += 1;
      Total_objects++;

      if (context->args->verbose && context->status_count)
	{
	  context->status_counter++;
	  if (context->status_counter >= context->status_count)
	    {
	      fprintf (stdout,
		       msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_LOADDB, LOADDB_MSG_INSTANCE_COUNT_EX),
		       context->inst_total);
	      fflush (stdout);
	      context->status_counter = 0;
	    }
	}
    }

error_exit:
  return err;
}

/*
 * construct_instance - called to insert an instance using the current
 * constructor method.
 *    return: NO_ERROR if successful, error code otherwise
 *    context(in/out):
 *    obj_ptr(out): the constructed instance, NULL on failure
 * Note:
 *    Nothing is parsed here. ldr_act_meth () converted every token on the line as it
 *    arrived and left the values in the slots; this hands the argument slots to the
 *    method and writes the attribute slots into the object it returns.
 */
static int
construct_instance (LDR_CONTEXT *context, MOP *obj_ptr)
{
  DB_VALUE *meth_args[LDR_MAX_ARGS + 1];
  DB_VALUE retval;
  int err = NO_ERROR;
  MOP obj = NULL;
  int i, a;
  LDR_ATTDESC *attdesc;

  *obj_ptr = NULL;

  /* ldr_act_meth () already converted every token on this line. */
  for (i = 0, a = context->arg_index; i < context->arg_count && i < (int) LDR_MAX_ARGS; i++, a++)
    {
      meth_args[i] = &context->attrs[a].ctor_val;
    }

  meth_args[i] = NULL;

  err = db_send_argarray (context->cls, context->constructor->header.name, &retval, meth_args);

  if (!err && DB_VALUE_TYPE (&retval) == DB_TYPE_OBJECT)
    {
      obj = db_get_object (&retval);
      context->obj = obj;
      err = au_fetch_instance (context->obj, &context->mobj, AU_FETCH_UPDATE, LC_FETCH_MVCC_VERSION, AU_UPDATE);
      if (err == NO_ERROR)
	{
	  ws_pin_instance_and_class (context->obj, &context->obj_pin, &context->class_pin);
	  ws_class_has_object_dependencies (context->cls);
	}

      /* now we have to initialize the instance with the supplied values */
      for (context->next_attr = 0; context->next_attr < context->arg_index && err == NO_ERROR; context->next_attr++)
	{
	  attdesc = &context->attrs[context->next_attr];

	  err = ldr_fetch_att (context, attdesc);

	  if (err == NO_ERROR)
	    {
	      err = ldr_generic (context, &attdesc->ctor_val);
	    }
	}
    }
  else
    {
      CHECK_ERR (err, ER_GENERIC_ERROR);
      ldr_internal_error (context);
      err = ER_FAILED;
    }

error_exit:
  *obj_ptr = (err == NO_ERROR) ? context->obj : NULL;

  return err;
}

/*
 * insert_meth_instance - Inserts the pending instance generated for by a
 * method call into the database.
 *    return: NO_ERROR if successful, error code otherwise
 *    context(in/out): context
 */
static int
insert_meth_instance (LDR_CONTEXT *context)
{
  int err = NO_ERROR;
  INST_INFO *inst;
  MOP real_obj;

  if (!context->validation_only)
    {
      if (context->constructor != NULL)
	{
	  /*
	   * A forward reference has already made an object for this instance number, and a
	   * constructor cannot fill an object it did not make. Find that out before the
	   * constructor runs: when --error-control-file ignores the error, the line is to be
	   * skipped, and the constructor would have made an object nobody asked for.
	   */
	  if (context->inst_num >= 0)
	    {
	      inst = otable_find (context->table, context->inst_num);
	      if (inst != NULL && (inst->flags & INST_FLAG_RESERVED))
		{
		  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LDR_FORWARD_CONSTRUCTOR, 0);
		  CHECK_ERR (err, ER_LDR_FORWARD_CONSTRUCTOR);
		}
	    }

	  if (!skip_current_instance)
	    {
	      CHECK_ERR (err, construct_instance (context, &real_obj));
	    }

	  if (skip_current_instance)
	    {
	      /* An error --error-control-file ignores: drop whatever the constructor made, and count nothing. */
	      ldr_restore_pin_and_drop_obj (context, true);
	      goto error_exit;
	    }

	  CHECK_PTR (err, real_obj);

	  /*
	   * construct_instance () pinned the instance, but finish_line () had
	   * already restored the pin for this line before calling us. Restore it
	   * here so the instance can be flushed and culled like any other.
	   */
	  ws_restore_pin (real_obj, context->obj_pin, context->class_pin);
	  ws_release_instance (real_obj);

	  /*
	   * Note : instances without ids are not inserted in the object table as
	   * there can not be referenced from the load file.
	   */
	  if (context->inst_num >= 0)
	    {
	      /*
	       * The object table and the tempoid map are the loader's own bookkeeping, and
	       * neither has a way to take an entry back out. Do not put these through the
	       * error filter: an --error-control-file naming the memory error they can fail
	       * with would drop the object while its entries stayed, and the next forward
	       * reference to this instance number would find one that is gone. A failure
	       * here ends the load, as the otable_find () between them already does.
	       *
	       * The line's own errors are all behind us - the forward reference above and
	       * whatever construct_instance () reported - and both were answered before the
	       * object reached the table.
	       */
	      err = otable_insert (context->table, WS_OID (real_obj), context->inst_num);
	      if (err != NO_ERROR)
		{
		  display_error (0);
		  goto error_exit;
		}

	      CHECK_PTR (err, inst = otable_find (context->table, context->inst_num));

	      err = ldr_add_mop_tempoid_map (real_obj, context->table, context->inst_num);
	      if (err != NO_ERROR)
		{
		  display_error (0);
		  goto error_exit;
		}
	    }

	  context->obj = NULL;
	  context->table->total_inserts++;
	  err = check_commit (context);
	}
      else
	{
	  err = ER_GENERIC_ERROR;
	}
    }

  if (err != NO_ERROR)
    {
      ldr_internal_error (context);
    }
  else
    {
      context->inst_count++;
      context->inst_total += 1;
      Total_objects++;

      if (context->args->verbose && context->status_count)
	{
	  context->status_counter++;
	  if (context->status_counter >= context->status_count)
	    {
	      fprintf (stdout,
		       msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_LOADDB, LOADDB_MSG_INSTANCE_COUNT_EX),
		       context->inst_total);
	      fflush (stdout);
	      context->status_counter = 0;
	    }
	}
    }
error_exit:
  return err;
}

/*
 * ldr_act_set_constructor - Specifies a constructor method for the instances
 * of the current class.
 *    return: NO_ERROR if successful, error code otherwise
 *    context(in/out): context
 *    name(in): method name
 * Note:
 *    The name must be the name of a class method that when called will return
 *    an instance.  After this function, the loader will expect zero or more
 *    calls to ldr_act_add_argument to specify any arguments that must be
 *    passed to the constructor method.
 */
static int
ldr_act_set_constructor (LDR_CONTEXT *context, const char *name)
{
  int err = NO_ERROR;
  SM_METHOD *meth;

  CHECK_SKIP_WITH (err);
  if (context->validation_only)
    {
      context->arg_index = context->num_attrs;

      /* setup the appropriate constructor handling mode */

      context->act_mode = LDR_ACT_METH;
      goto error_exit;
    }

  if (context->valid)
    {
      meth = db_get_class_method (context->cls, name);
      if (meth == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LDR_INVALID_CONSTRUCTOR, 2, name, ldr_class_name (context));
	  CHECK_ERR (err, ER_LDR_INVALID_CONSTRUCTOR);
	}
      else
	{
	  /* for now, a method can have exactly one signature */

	  context->constructor = meth;
	  context->arg_index = context->num_attrs;

	  /* setup the appropriate constructor handling mode */

	  context->act_mode = LDR_ACT_METH;
	}
    }

error_exit:
  if (err != NO_ERROR)
    {
      CHECK_CONTEXT_VALIDITY (context, true);
      ldr_abort ();
    }
  return err;
}

/*
 * add_element - add an element to either the loader's argument array
 *    return: success code (non-zero if ok)
 *    elements(in): pointer to an array of pointers
 *    count(in/out): current index (and returned new index)
 *    max(in/out): maximum size (and returned maximum size)
 *    grow(in): amount to grow if necessary
 * Note:
 *    We first check to see if *count is less than *max, if so we simply
 *    increment count.  If not, we extend the array, return the incremented
 *    count and also returned the new max size.
 */
static int
add_element (void ***elements, int *count, int *max, int grow)
{
  int new_ = -1, resize, i;
  int err = NO_ERROR;
  void ***elements_old;

  if (*count >= *max)
    {

      resize = *max + grow;

      elements_old = elements;

      *elements = (void **) realloc (*elements, sizeof (void *) * resize);
      if (*elements == NULL)
	{
	  free_and_init (*elements_old);	/* Prevent leak if realloc fails */
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LDR_MEMORY_ERROR, 0);
	}
      CHECK_PTR (err, *elements);

      for (i = *count; i < resize; i++)
	{
	  (*elements)[i] = NULL;
	}
      *max = resize;
    }
  new_ = *count;
  *count = new_ + 1;

error_exit:
  if (err != NO_ERROR || *elements == NULL)
    {
      return (-1);
    }
  return new_;
}

/*
 * add_argument - Extends the loader's argument array.
 *    return: next argument index
 *    context(out): context
 */
static int
add_argument (LDR_CONTEXT *context)
{
  int index;

  index =
	  add_element ((void ***) (& (context->method_args)), & (context->arg_count), & (context->max_arg), LDR_ARG_GROW_SIZE);
  return index;
}

/*
 * ldr_act_add_argument - specify parameters to an instance constructor method
 * previously specified with ldr_act_set_constructor.
 *    return: NO_ERROR if successful, error code otherwise
 *    context(in/out): context
 *    name(in): argument name
 * Note:
 *    The name isn't really important here since method argumetns don't
 *    have domains.  It is however important to specify as many arguments
 *    as the method expects because the domain validation will be
 *    done positionally according to the method signature in the schema.
 */
static int
ldr_act_add_argument (LDR_CONTEXT *context, const char *name)
{
  int err = NO_ERROR;
  SM_METHOD_SIGNATURE *sig;
  SM_METHOD_ARGUMENT *arg;
  int index;

  CHECK_SKIP_WITH (err);
  if (context->validation_only)
    {
      context->arg_count += 1;
      goto error_exit;
    }

  if (context->valid)
    {
      if (context->constructor == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LDR_UNEXPECTED_ARGUMENT, 1, 0);
	  CHECK_ERR (err, ER_LDR_UNEXPECTED_ARGUMENT);
	}
      else
	{
	  sig = context->constructor->signatures;
	  /* arg count of zero currently means "variable", not good */
	  if (sig->num_args && (context->arg_count) >= sig->num_args)
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_LDR_UNEXPECTED_ARGUMENT, 1, sig->num_args);
	      CHECK_ERR (err, ER_LDR_UNEXPECTED_ARGUMENT);
	    }
	  else
	    {
	      /* Locate the argument descriptor, remember to adjust for 1 based argument numbering. */
	      arg = classobj_find_method_arg (&sig->args, context->arg_count, 0);
	      /* This is called to setup the LDR_ATTDESC structure */
	      ldr_act_add_attr (context, name, strlen (name));
	      if (ldr_Driver->is_stopped ())
		{
		  goto error_exit;
		}
	      index = add_argument (context);
	      if (index >= 0)
		{
		  context->method_args[index] = arg;
		}
	      else
		{
		  err = ER_LDR_MEMORY_ERROR;
		  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, err, 0);
		  ldr_internal_error (context);
		  CHECK_ERR (err, err);
		}
	    }
	}
    }
error_exit:
  if (err != NO_ERROR)
    {
      CHECK_CONTEXT_VALIDITY (context, true);
      ldr_abort ();
    }
  return err;
}

/*
 * invalid_class_id_error - called when invalid class id is met.
 *    return:
 *    context(in):
 *    id(in): class id
 */
static void
invalid_class_id_error (LDR_CONTEXT *context, int id)
{
  display_error_line (0);
  fprintf (stderr, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_LOADDB, LOADDB_MSG_UNKNOWN_CLASS_ID), id,
	   ldr_attr_name (context), ldr_class_name (context));
  CHECK_CONTEXT_VALIDITY (context, true);
}

/*
 * ldr_ref_slot_exists - Whether attrs[next_attr] is there for an instance reference.
 *    return: true if next_attr names an allocated descriptor
 *    context(in): context
 * Note:
 *    attrs holds exactly num_attrs + arg_count descriptors. A reference that comes
 *    after the last one belongs to a row with too many values: next_attr has run past
 *    the end, and keeps running for each further value because an overflow no longer
 *    invalidates the context. The reference is resolved before ldr_act_attr () sees the
 *    value, so the setters below must not reach for the slot. ldr_act_attr () reports
 *    the overflow and finish_line () refuses the row.
 */
static bool
ldr_ref_slot_exists (const LDR_CONTEXT *context)
{
  return context->next_attr < context->num_attrs + context->arg_count;
}

/*
 * ldr_act_set_ref_class - Find the class that is about to be used in an
 * instance reference.
 *    return: void
 *    context(in/out): context
 *    name(in): class name
 */
static void
ldr_act_set_ref_class (LDR_CONTEXT *context, char *name)
{
  DB_OBJECT *mop;

  CHECK_SKIP ();
  RETURN_IF_NOT_VALID (context);

  if (!context->validation_only && ldr_ref_slot_exists (context))
    {
      mop = db_find_class (name);
      if (mop != NULL)
	{
	  context->attrs[context->next_attr].ref_class = mop;
	}
      else
	{
	  ldr_invalid_class_error (context);
	}
    }
}

/*
 * ldr_act_set_instance_id - Set the instance to be used from the reference
 * class
 *    return: void
 *    context(in/out): context
 *    id(in): instance id for ref_class already set
 */
static void
ldr_act_set_instance_id (LDR_CONTEXT *context, int id)
{
  CHECK_SKIP ();
  RETURN_IF_NOT_VALID (context);

  if (!context->validation_only && ldr_ref_slot_exists (context))
    {
      if (context->attrs[context->next_attr].ref_class != NULL)
	{
	  context->attrs[context->next_attr].instance_id = id;
	}
      else
	{
	  CHECK_CONTEXT_VALIDITY (context, true);
	}
    }
}

/*
 * ldr_act_set_ref_class_id - Find the class that is about to be used in an
 * instance reference
 *    return: void
 *    context(in/out): context
 *    id(in): class id
 * Note:
 *    Unlike act_set_ref_class, the class is identified through a previously
 *    assigned id number.
 */
static void
ldr_act_set_ref_class_id (LDR_CONTEXT *context, int id)
{
  DB_OBJECT *class_;

  CHECK_SKIP ();
  RETURN_IF_NOT_VALID (context);

  if (!context->validation_only && ldr_ref_slot_exists (context))
    {
      class_ = ldr_get_class_from_id (id);
      if (class_ != NULL)
	{
	  context->attrs[context->next_attr].ref_class = class_;
	}
      else
	{
	  invalid_class_id_error (context, id);
	}
    }
}

static DB_OBJECT *
ldr_act_get_ref_class (LDR_CONTEXT *context)
{
  RETURN_IF_NOT_VALID_WITH (context, NULL);

  if (!context->validation_only && ldr_ref_slot_exists (context))
    {
      return context->attrs[context->next_attr].ref_class;
    }

  return NULL;
}

/*
 * ldr_init_loader - Initializes the global loader state.
 *    return: NO_ERROR if successful, error code otherwise
 *    context(in/out): context
 * Note:
 *    This should be called once prior to loader operation.
 */
static int
ldr_init_loader (LDR_CONTEXT *context)
{
  int i;
  int err = NO_ERROR;
  DB_DATETIME datetime;
  DB_DATETIMETZ datetimetz;
  DB_TIMESTAMPTZ timestamptz;
  DB_ELO *null_elo = NULL;

  /*
   * Definitely *don't* want to use oid preflushing in this app; it just
   * gives us some extra overhead that we don't care about.
   */
  tm_Use_OID_preflush = false;

  /* Set the appropriate mode for normal attribute values */

  ldr_Current_context->act_mode = LDR_ACT_ATTR;

  /*
   * Optimization to avoid calling db_value_domain_init all of the time
   * during loading; we can simply copy these templates much more cheaply.
   */
  db_make_int (&ldr_int_tmpl, 0);
  db_make_bigint (&ldr_bigint_tmpl, 0);
  db_make_float (&ldr_float_tmpl, (float) 0.0);
  db_make_double (&ldr_double_tmpl, (double) 0.0);
  db_make_date (&ldr_date_tmpl, 1, 1, 1996);
  db_make_time (&ldr_time_tmpl, 0, 0, 0);
  db_make_timestamp (&ldr_timestamp_tmpl, 0);
  timestamptz.timestamp = 0;
  timestamptz.tz_id = 0;
  db_make_timestampltz (&ldr_timestampltz_tmpl, 0);
  db_make_timestamptz (&ldr_timestamptz_tmpl, &timestamptz);
  db_datetime_encode (&datetime, 1, 1, 1996, 0, 0, 0, 0);
  db_make_datetime (&ldr_datetime_tmpl, &datetime);
  datetimetz.datetime = datetime;
  datetimetz.tz_id = 0;
  db_make_datetimeltz (&ldr_datetimeltz_tmpl, & (datetimetz.datetime));
  db_make_datetimetz (&ldr_datetimetz_tmpl, &datetimetz);
  db_make_elo (&ldr_bfile_tmpl, DB_TYPE_BFILE, null_elo);
  db_make_elo (&ldr_cfile_tmpl, DB_TYPE_CFILE, null_elo);
  db_make_bit (&ldr_bit_tmpl, 1, "0", 1);
  db_make_json (&ldr_json_tmpl, NULL, false);

  /*
   * Set up the conversion functions for collection elements.  These
   * don't need to be done on a per-attribute basis (well, I suppose they
   * could if we were really worried about it, but for now we let the
   * usual domain coercion stuff take care of the dirty work).
   */
  for (i = 0; i < NUM_LDR_TYPES; i++)
    {
      elem_converter[i] = &ldr_null_elem;
    }
  elem_converter[LDR_NULL] = &ldr_null_elem;
  elem_converter[LDR_INT] = &ldr_int_elem;
  elem_converter[LDR_STR] = &ldr_str_elem;
  elem_converter[LDR_NUMERIC] = &ldr_numeric_elem;
  elem_converter[LDR_DOUBLE] = &ldr_double_elem;
  elem_converter[LDR_FLOAT] = &ldr_float_elem;
  elem_converter[LDR_OID] = &ldr_oid_elem;
  elem_converter[LDR_CLASS_OID] = &ldr_class_oid_elem;
  elem_converter[LDR_DATE] = &ldr_date_elem;
  elem_converter[LDR_TIME] = &ldr_time_elem;
  elem_converter[LDR_TIMESTAMP] = &ldr_timestamp_elem;
  elem_converter[LDR_TIMESTAMPLTZ] = &ldr_timestampltz_elem;
  elem_converter[LDR_TIMESTAMPTZ] = &ldr_timestamptz_elem;
  elem_converter[LDR_DATETIME] = &ldr_datetime_elem;
  elem_converter[LDR_DATETIMELTZ] = &ldr_datetimeltz_elem;
  elem_converter[LDR_DATETIMETZ] = &ldr_datetimetz_elem;
  elem_converter[LDR_COLLECTION] = &ldr_collection_elem;
  elem_converter[LDR_BSTR] = &ldr_bstr_elem;
  elem_converter[LDR_XSTR] = &ldr_xstr_elem;
  elem_converter[LDR_MONETARY] = &ldr_monetary_elem;
  elem_converter[LDR_ELO_EXT] = &ldr_elo_ext_elem;
  elem_converter[LDR_ELO_INT] = &ldr_elo_int_elem;
  elem_converter[LDR_JSON] = &ldr_json_elem;

  /* Set up the lockhint array. Used by ldr_find_class() when locating a class. */
  ldr_Hint_locks[0] = locator_fetch_mode_to_lock (DB_FETCH_CLREAD_INSTWRITE, LC_CLASS, LC_FETCH_CURRENT_VERSION);
  ldr_Hint_class_names[0] = NULL;
  ldr_Hint_subclasses[0] = 0;
  ldr_Hint_flags[0] = LC_PREF_FLAG_LOCK;

  Total_objects = 0;
  Total_fails = 0;
  Last_committed_objects = 0;
  Flush_ignored_objects = 0;
  ldr_Reserved_mops.clear ();
  ldr_clear_context (context);
  ldr_act_init_context (context, NULL, 0);
  ldr_Current_context = context;
  ldr_clear_err_total (context);
  context->validation_only = 0;
  context->valid = true;
  context->flush_total = 0;

  return (err);
}

/*
 * ldr_init - This prepares the loader for use.
 *    return: none
 *    verbose(in): non-zero to enable printing of status messages
 * Note:
 *    If the verbose flag is on, status messages will be displayed
 *    as the load proceeds.
 *    The loader is initially configured for validation mode.
 *    Call ldr_start() to clear the current state and enter
 *    insertion mode.
 */
static int
ldr_init (load_args *args)
{
  LDR_CONTEXT *context;

  ldr_Current_context = &ldr_Context;
  context = ldr_Current_context;

  context->args = args;

  if (ldr_init_loader (ldr_Current_context))
    {
      assert (er_errid () != NO_ERROR);
      return er_errid ();
    }

  if (ldr_internal_lob_sidecar_load (args->object_file) != NO_ERROR)
    {
      assert (er_errid () != NO_ERROR);
      return er_errid ();
    }

  idmap_init ();

  if (otable_init ())
    {
      assert (er_errid () != NO_ERROR);
      return er_errid ();
    }

  if (clist_init ())
    {
      assert (er_errid () != NO_ERROR);
      return er_errid ();
    }

  context->validation_only = true;

  context->status_count = 0;
  /* used to monitor the number of insertions performed */
  context->status_counter = 0;

  context->status_count = 10;

  obt_enable_unique_checking (false);

  return NO_ERROR;
}

/*
 * ldr_start - This prepares the loader for actual insertion of data.
 *    return: none
 *    periodic_commit(in): periodic_commit interval value
 * Note:
 *    It is commonly called after the input file has been processed
 *    once for syntax checking.  It can also be called immediately
 *    after ldr_init() to skip the syntax check and go right into
 *    insertion mode.
 */
static int
ldr_start ()
{
  int err;
  LDR_CONTEXT *context;

  if (!ldr_Current_context)
    {
      ldr_Current_context = &ldr_Context;
    }

  context = ldr_Current_context;

  ldr_clear_context (context);

  /*
   * Initialize the mop -> temporary_oid, table used to obtain a mapping
   * between permanent OID and workspace mop, when permanent OIDs are obtained.
   */
  err = ldr_mop_tempoid_maps_init ();
  if (err != NO_ERROR)
    {
      return err;
    }

  context->validation_only = 0;

  if (context->args->periodic_commit <= 0)
    {
      context->args->periodic_commit = 0;
    }
  else
    {
      context->commit_counter = context->args->periodic_commit;
    }

  /* make sure we reset this to get accurate statistics */
  Total_objects = 0;
  Total_fails = 0;
  Last_committed_objects = 0;
  Flush_ignored_objects = 0;
  ldr_Reserved_mops.clear ();
  return NO_ERROR;
}

/*
 * ldr_final - shut down the loader.
 *    return: void
 * Note:
 *    Since there may be a pending instance that has not yet been inserted,
 *    you must always call ldr_destroy to make sure this occurs.
 *    If the caller detects an error and wishes to abort the load immediate,
 *    pass in non-zero and the pending instance will not be inserted.
 *    After this call, the loader cannot be used and the session
 *    must begin again with a ldr_init() call.
 */
static int
ldr_final (void)
{
  int shutdown_error = NO_ERROR;
  LDR_CONTEXT *context;

  context = ldr_Current_context;

  shutdown_error = ldr_destroy (context, 1);

  clist_final ();
  idmap_final ();
  otable_final ();
  ldr_mop_tempoid_maps_final ();
  ldr_internal_lob_sidecar_clear ();

  return shutdown_error;
}

static void
ldr_init_driver ()
{
  if (ldr_Driver != NULL)
    {
      return;
    }

  ldr_Driver = new driver ();

  cubthread::get_entry ().m_loaddb_driver = ldr_Driver;

  error_handler *error_handler_ = new error_handler ();
  class_installer *cls_installer = new sa_class_installer ();
  object_loader *obj_loader = new sa_object_loader ();

  ldr_Driver->initialize (cls_installer, obj_loader, error_handler_);
}

void
ldr_sa_load (load_args *args, int *status, volatile bool *interrupted, std::vector<std::string> &loaded_classes)
{
  int errors = 0;
  int64_t objects = 0;
  int defaults = 0;
  int fails = 0;
  int64_t lastcommit = 0;
  volatile  bool is_emptyfile = false;
  int ldr_init_ret = NO_ERROR;
  int client_type = DB_CLIENT_TYPE_LOADDB_UTILITY;

  /*
   * Opened in binary mode, as the insert pass below and split () in load_common.cpp open it. A binary
   * section holds raw bytes, which a text mode stream on Windows changes ("\r\n" into "\n", and 0x1A
   * taken as the end of the file), and the scanner reads "\r\n" as a new line by itself.
   */
  std::ifstream object_file (args->object_file, std::fstream::in | std::fstream::binary);

  ldr_init_driver ();

  locator_Dont_check_foreign_key = true;
  locator_set_flush_ignored_handler (ldr_flush_ignored_handler);
  if (ldr_init (args) != NO_ERROR)
    {
      /* nothing was loaded (a rejected LOB sidecar, for one): fail as a refused row does */
      *status = 3;
      goto exit;
    }

  /* set the flag to indicate what type of interrupts to raise If logging has been disabled set commit flag. If
   * logging is enabled set abort flag. */

  if (args->ignore_logging)
    {
      ldr_Interrupt_type = LDR_STOP_AND_COMMIT_INTERRUPT;
    }
  else
    {
      ldr_Interrupt_type = LDR_STOP_AND_ABORT_INTERRUPT;
    }

  if (args->periodic_commit)
    {
      /* register the post commit function */
      ldr_register_post_commit_handler ();
    }

  /* get the size of object file */
  object_file.seekg (0, std::ios::end);
  if (object_file.tellg() <= 0)
    {
      is_emptyfile = true;
    }
  object_file.seekg (0, std::ios::beg);

  client_type = db_get_client_type ();

  /* Check if we need to perform syntax checking. */
  if (!args->load_only)
    {
      print_log_msg ((int) args->verbose,
		     "%s", msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_LOADDB, LOADDB_MSG_CHECKING));
      if (!args->table_name.empty ())
	{
	  ldr_init_ret = ldr_Driver->get_class_installer ().install_class (args->table_name.c_str ());
	}
      if (!is_emptyfile)
	{
	  ldr_Driver->parse (object_file);
	}
      ldr_stats (&errors, &objects, &defaults, &lastcommit, &fails);
    }
  else
    {
      errors = 0;
    }

  if (errors)
    {
      print_log_msg (1, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_LOADDB, LOADDB_MSG_ERROR_COUNT), errors);
    }
  else if (ldr_init_ret == NO_ERROR && !args->syntax_check)
    {
      /* now do it for real if there were no errors and we aren't doing a simple syntax check */
      ldr_start ();
      object_file.close ();

      object_file.open (args->object_file, std::fstream::in | std::fstream::binary);

      if (object_file.is_open ())
	{
	  if (client_type == DB_CLIENT_TYPE_ADMIN_LOADDB_COMPAT_UNDER_11_2)
	    {
	      if (db_get_client_type () == DB_CLIENT_TYPE_ADMIN_LOADDB_COMPAT_UNDER_11_4)
		{
		  if (args->verbose)
		    {
		      print_log_msg (1, "\n");
		      print_log_msg (1,
				     "%s", msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_LOADDB,
							   LOADDB_MSG_COMPAT_UNDER_11_4));
		    }
		}
	      else
		{
		  assert (db_get_client_type () == DB_CLIENT_TYPE_ADMIN_LOADDB_COMPAT_UNDER_11_2);
		}
	    }

	  print_log_msg ((int) args->verbose,
			 "%s", msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_LOADDB, LOADDB_MSG_INSERTING));

	  /* make sure signals are caught */
	  util_arm_signal_handlers (ldr_signal_handler, ldr_signal_handler);

	  /* register function to call after aborting or committing. From here on ldr_abort () stops the parse. */
	  ldr_register_post_interrupt_handler ();

	  if (!args->table_name.empty ())
	    {
	      ldr_Driver->get_class_installer ().install_class (args->table_name.c_str ());
	    }

	  if (!is_emptyfile && !ldr_Driver->is_stopped ())
	    {
	      ldr_Driver->parse (object_file);
	    }

	  if (ldr_Driver->is_stopped ())
	    {
	      /* We have had an interrupt, the transaction should have been already been aborted or committed by
	       * the loader. If Total_objects_loaded is -1 an error occurred during rollback or commit. */
	      if (Total_objects_loaded != -1)
		{
		  print_log_msg (1,
				 msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_LOADDB,
						 LOADDB_MSG_OBJECT_COUNT), Total_objects_loaded);
		}
	      ldr_stats (&errors, &objects, &defaults, &lastcommit, &fails);
	      if (lastcommit > 0)
		{
		  print_log_msg (1,
				 msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_LOADDB,
						 LOADDB_MSG_LAST_COMMITTED_LINE), lastcommit);
		}

	      *interrupted = true;
	    }
	  else
	    {
	      ldr_stats (&errors, &objects, &defaults, &lastcommit, &fails);

	      if (errors)
		{
		  if (lastcommit > 0)
		    {
		      print_log_msg (1,
				     msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_LOADDB,
						     LOADDB_MSG_LAST_COMMITTED_LINE), lastcommit);
		    }

		  util_log_write_errstr ("%s\n", db_error_string (3));
		  /*
		   * don't allow the transaction to be committed at
		   * this point, note that if we ever move to a scheme
		   * where we write directly to the heap without the
		   * transaction context, we will have to unwind the
		   * changes made if errors are detected !
		   */
		  db_abort_transaction ();
		}
	      else
		{
		  print_log_msg (1,
				 msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_LOADDB,
						 LOADDB_MSG_INSERT_AND_FAIL_COUNT), objects, fails);

		  if (defaults)
		    {
		      print_log_msg (1,
				     msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_LOADDB,
						     LOADDB_MSG_DEFAULT_COUNT), defaults);
		    }
		  print_log_msg ((int) args->verbose, "%s",
				 msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_LOADDB, LOADDB_MSG_COMMITTING));

		  /* commit the transaction and then update statistics */
		  if (db_commit_transaction () != NO_ERROR)
		    {
		      /* rolled back: the rows after the last periodic commit are gone */
		      print_log_msg (1, "%s\n", db_error_string (3));
		      util_log_write_errstr ("%s\n", db_error_string (3));
		      if (lastcommit > 0)
			{
			  print_log_msg (1,
					 msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_LOADDB,
							 LOADDB_MSG_LAST_COMMITTED_LINE), lastcommit);
			}
		      db_abort_transaction ();
		      *status = 3;
		    }
		  else if (!args->disable_statistics)
		    {
		      if (args->verbose)
			{
			  print_log_msg (1,
					 "%s", msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_LOADDB,
							       LOADDB_MSG_UPDATING_STATISTICS));
			}
		      if (!ldr_update_statistics ())
			{
			  /*
			   * would it be faster to update statistics
			   * before the first commit and just have a
			   * single commit ?
			   */
			  print_log_msg ((int) args->verbose,
					 "%s", msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_LOADDB,
							       LOADDB_MSG_COMMITTING));
			  /* the rows are committed: a failure here loses only the statistics */
			  (void) db_commit_transaction ();
			}
		    }
		}
	    }
	}
    }

  if (ldr_Load_interrupted != LDR_NO_INTERRUPT)
    {
      /* interrupted after the last row was loaded */
      *interrupted = true;
    }
  if (errors > 0 || *interrupted == true)
    {
      *status = 3;
    }

exit:

  /* ldr_final () forgets the classes. A class without a loaded row is checked as well, as in CS mode: a file with only
   * its %class line checks a table that was loaded with --no-fk-check. */
  for (CLASS_TABLE *table = Classes; table != NULL; table = table->next)
    {
      const char *class_name = sm_get_ch_name (table->class_);
      if (class_name == NULL)
	{
	  /* its foreign keys cannot be checked: do not end as a success */
	  fprintf (stderr, "%s\n", db_error_string (3));
	  *status = 3;
	  continue;
	}
      loaded_classes.emplace_back (class_name);
    }

  ldr_final ();
  /* the statements of the index and trigger files that follow are checked as any other */
  locator_Dont_check_foreign_key = false;
  locator_set_flush_ignored_handler (NULL);
  ldr_Reserved_mops.clear ();

  if (ldr_Driver != NULL)
    {
      delete ldr_Driver;
      ldr_Driver = NULL;
      cubthread::get_entry ().m_loaddb_driver = NULL;
    }
  if (object_file.is_open ())
    {
      object_file.close ();
    }
}

/*
 * ldr_register_post_interrupt_handler - registers a post interrupt callback
 * function.
 *    return: void return, sets ldr_post_interrupt_handler
 */
void static
ldr_register_post_interrupt_handler ()
{
  ldr_post_interrupt_handler = &ldr_get_num_of_inserted_objects;
}

/*
 * ldr_register_post_commit_handler - registers a post commit callback
 * function.
 *    return: void return, sets ldr_post_commit_handler
 */
static void
ldr_register_post_commit_handler ()
{
  ldr_post_commit_handler = &ldr_report_num_of_commits;
}

/*
 * ldr_stats - This is used to access the statistics maintained during loading.
 *    return: void
 *    errors(out): return error count
 *    objects(out): return object count
 *    defaults(out): return default object count
 *    lastcommit(out):
 *    fails(out): return fail count
 */
static void
ldr_stats (int *errors, int64_t *objects, int *defaults, int64_t *lastcommit, int *fails)
{
  if (errors != NULL)
    {
      *errors = ldr_Current_context->err_total;
    }

  if (objects != NULL)
    {
      *objects = ldr_stored_objects ();
    }

  if (defaults != NULL)
    {
      *defaults = ldr_Current_context->default_count;
    }

  if (lastcommit != NULL)
    {
      *lastcommit = Last_committed_line;
    }
  if (fails != NULL)
    {
      *fails = Total_fails;
    }
}

/*
 * ldr_update_statistics - update statistics
 *    return: NO_ERROR if successful, error code otherwise
 * Note:
 *    This can be called after loading has finished but BEFORE ldr_final
 *    to update the statistics for the classes that were involved
 *    in the load.
 */
static int
ldr_update_statistics (void)
{
  int err = NO_ERROR;
  const char *class_name = NULL;

  for (CLASS_TABLE *table = Classes; table != NULL && !err; table = table->next)
    {
      if (ldr_Current_context->args->verbose)
	{
	  class_name = sm_get_ch_name (table->class_);
	  if (class_name == NULL)
	    {
	      err = er_errid ();
	      assert (err != NO_ERROR);
	      break;
	    }

	  fprintf (stdout, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_LOADDB, LOADDB_MSG_CLASS_TITLE),
		   class_name);
	  fflush (stdout);
	}
      err = sm_update_statistics (table->class_, STATS_WITH_SAMPLING);
    }
  return err;
}

/*
 * ldr_abort - abort the transaction and, in the loading walk, stop the load
 *    return: void
 * Note:
 *    This returns to the caller, which has to return to the parser without loading, counting or
 *    reporting anything more. The grammar ends the parse there. The syntax-checking walk goes on.
 */
static void
ldr_abort (void)
{
  if (ldr_Driver->is_stopped ())
    {
      /* a caller on the way back to the parser: the transaction is over, and it may have been committed */
      return;
    }

  db_abort_transaction ();

  if (ldr_post_interrupt_handler != NULL)
    {
      (*ldr_post_interrupt_handler) (-1);

      /* an invalid context takes no attribute and no value, so what is left of the line is ignored */
      ldr_Current_context->valid = false;
      ldr_Driver->stop ();
    }
}

static void
ldr_act_set_skip_current_class (char *class_name, size_t size)
{
  skip_current_class = ldr_is_ignore_class (class_name, size);

  if (skip_current_class && !ldr_Current_context->validation_only)
    {
      print_log_msg (1, "Class %s is ignored.\n", class_name);
    }
}

static bool
ldr_is_ignore_class (const char *class_name, size_t size)
{
  if (class_name == NULL)
    {
      return false;
    }

  if (IS_OLD_GLO_CLASS (class_name))
    {
      return true;
    }

  for (std::string &ignore_class : ldr_Current_context->args->ignore_classes)
    {
      if (intl_identifier_ncasecmp (ignore_class.c_str (), class_name, (int) MAX (ignore_class.size (), size)) == 0)
	{
	  return true;
	}
    }

  return false;
}

static void
ldr_process_object_ref (object_ref_type *ref, int type, bool is_element)
{
  bool ignore_class = false;
  const char *class_name;
  DB_OBJECT *ref_class = NULL;

  if (ref->class_id && ref->class_id->val)
    {
      ldr_act_set_ref_class_id (ldr_Current_context, atoi (ref->class_id->val));
    }
  else
    {
      ldr_act_set_ref_class (ldr_Current_context, ref->class_name->val);
    }

  if (ref->instance_number && ref->instance_number->val)
    {
      ldr_act_set_instance_id (ldr_Current_context, atoi (ref->instance_number->val));
    }
  else
    {
      /* ldr_act_set_instance_id(ldr_Current_context, 0); *//* right?? */
    }

  ref_class = ldr_act_get_ref_class (ldr_Current_context);
  if (ref_class != NULL)
    {
      class_name = db_get_class_name (ref_class);
      ignore_class = ldr_is_ignore_class (class_name, ((class_name) ? strlen (class_name) : 0));
    }

  if (type == LDR_OID)
    {
      ldr_act_value (ldr_Current_context, ref->instance_number->val,
		     ((ref->instance_number->val == NULL) ? 0 : ref->instance_number->size),
		     (ignore_class) ? LDR_NULL : LDR_OID, is_element);
    }
  else
    {
      /* right ?? */
      if (ref->class_name)
	{
	  ldr_act_value (ldr_Current_context, ref->class_name->val, ref->class_name->size,
			 (ignore_class) ? LDR_NULL : LDR_CLASS_OID, is_element);
	}
      else
	{
	  ldr_act_value (ldr_Current_context, ref->class_id->val, ((ref->class_id->val == NULL) ? 0 : ref->class_id->size),
			 (ignore_class) ? LDR_NULL : LDR_CLASS_OID, is_element);
	}
    }

  delete ref;
}

static int
ldr_act_add_class_all_attrs (const char *class_name)
{
  int err = NO_ERROR;
  SM_CLASS *class_;
  DB_OBJECT *class_mop;

  RETURN_IF_NOT_VALID_WITH (ldr_Current_context, ER_FAILED);

  if (ldr_Current_context->validation_only)
    {
      assert (ldr_Current_context->cls == NULL);

      class_mop = ldr_find_class (class_name);
      if (class_mop == NULL)
	{
	  display_error_line (0);
	  fprintf (stderr, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_LOADDB, LOADDB_MSG_UNKNOWN_CLASS),
		   class_name);
	  err = er_filter_errid (false);
	  goto error_exit;
	}
    }
  else
    {
      class_mop = ldr_Current_context->cls;
    }

  CHECK_ERR (err, au_fetch_class (class_mop, &class_, AU_FETCH_READ, AU_SELECT));

  for (SM_ATTRIBUTE *att = class_->ordered_attributes; att != NULL; att = att->order_link)
    {
      ldr_act_add_attr (ldr_Current_context, att->header.name, strlen (att->header.name));
      if (ldr_Driver->is_stopped ())
	{
	  /* the abort may have freed the class that att belongs to */
	  return ER_FAILED;
	}
    }

  return NO_ERROR;

error_exit:
  if (err != NO_ERROR)
    {
      CHECK_CONTEXT_VALIDITY (ldr_Current_context, true);
      ldr_abort ();
    }

  return ER_FAILED;
}

static int
ldr_json_elem (LDR_CONTEXT *context, const char *str, size_t len, DB_VALUE *val)
{
  JSON_DOC *document = NULL;
  int error_code = NO_ERROR;

  error_code = db_json_get_json_from_str (str, document, len);
  if (error_code != NO_ERROR)
    {
      assert (document == NULL);
      return error_code;
    }

  db_make_json (val, document, true);
  return NO_ERROR;
}

/*
 * ldr_signal_handler - signal handler registered via util_arm_signal_handlers
 *    return: void
 *
 * Note: The signal can come at any point, so the handler only sets a flag. check_commit () reports it.
 */
static void
ldr_signal_handler (void)
{
  ldr_Load_interrupted = ldr_Interrupt_type;
}

/*
 * ldr_report_num_of_commits - report number of commits
 *    return: void
 *    num_committed(in): number of commits
 *
 * Note:
 *    registered as a callback function the loader will call this function
 *    to report the number of insertion that have taken place if the '-vc',
 *    verbose commit parameter was specified.
 */
static void
ldr_report_num_of_commits (int64_t num_committed)
{
  print_log_msg (ldr_Current_context->args->verbose_commit,
		 msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_LOADDB, LOADDB_MSG_COMMITTED_INSTANCES),
		 (ldr_Current_context->class_name ? ldr_Current_context->class_name : ""), num_committed);
}

/*
 * ldr_get_num_of_inserted_objects - set of object inserted value to
 * Total_objects_loaded global variable
 *    return: void
 *    num_objects(in): number of inserted object to set
 */
static void
ldr_get_num_of_inserted_objects (int64_t num_objects)
{
  Total_objects_loaded = num_objects;
}
