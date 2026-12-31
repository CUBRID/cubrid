/*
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


/* Logical replication-key metadata. This wire format is intentionally incompatible with older logs. */
#ifndef _REPLICATION_KEY_H_
#define _REPLICATION_KEY_H_

struct tp_domain;

typedef struct repl_key_column REPL_KEY_COLUMN;
struct repl_key_column
{
  int id;
  const char *name;
  struct tp_domain *domain;
  int descending;
  int not_null;
};

extern int repl_key_pack (const char *name, int type, int count, const REPL_KEY_COLUMN * columns,
			  char **data, int *length);

typedef struct repl_layout_column REPL_LAYOUT_COLUMN;
struct repl_layout_column
{
  const char *name;
  struct tp_domain *domain;
  int is_fixed;
  int location;
};

extern int repl_layout_pack (int fixed_length, int n_variable, int count, const REPL_LAYOUT_COLUMN * columns,
			     char **data, int *length);
extern bool repl_key_unpack_log (const char *data, int length, const char **class_name, const char **key,
				 int *key_length, const char **metadata, int *metadata_length);

/* A row log carries only the digest of the descriptor the master used; the slave digests its own descriptor
 * and compares the two. */
#define REPL_KEY_DIGEST_SIZE 8
/* An INSERT or UPDATE row log also carries, after the RK digest, the digest of the column layout its row image was
 * written in, so that the slave reads the image only in the same layout (CBRD-28300). A DELETE, an OOS item (an OOS
 * record does not depend on the column layout) and a _db_serial write-back or issue log end at the RK digest.
 * The bytes the RK digest is made of changed with the same issue, so both nodes must run a build that has it. */
#define REPL_LAYOUT_DIGEST_SIZE 8
#define REPL_ROW_METADATA_SIZE (REPL_KEY_DIGEST_SIZE + REPL_LAYOUT_DIGEST_SIZE)
#define REPL_METADATA_LENGTH_IS_VALID(length) \
  ((length) == REPL_KEY_DIGEST_SIZE || (length) == REPL_ROW_METADATA_SIZE)
/* the layout digest in a row log's metadata, or NULL when the log ends at the RK digest */
#define REPL_METADATA_LAYOUT_DIGEST(metadata, length) \
  ((length) == REPL_ROW_METADATA_SIZE ? (const char *) (metadata) + REPL_KEY_DIGEST_SIZE : (const char *) NULL)
extern void repl_key_digest (const char *data, int length, char *digest);
extern bool repl_key_matches_digest (const char *digest, int digest_length, const char *data, int length);
extern void repl_key_describe_digest (const char *digest, int digest_length, char *output, int capacity);

#if !defined (SERVER_MODE)
struct db_object;
extern int repl_key_from_class (struct db_object *class_obj, char **data, int *length);
#endif
#endif /* _REPLICATION_KEY_H_ */
