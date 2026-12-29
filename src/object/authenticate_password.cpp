/*
 *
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
 * authenticate_password.cpp -
 */
#include <cctype>
#include <cstring>
#include <random>

#include "authenticate_password.hpp"

#include "authenticate.h"
#include "db.h"
#include "dbtype.h"
#include "encryption.h" /* crypt_seed () */
#include "crypt_opfunc.h" /* crypt_sha_two () */
#include "object_accessor.h"
#include "schema_manager.h" /* sm_find_class */
#include "system_parameter.h" /* PRM_ID_ENABLE_ACCOUNT_POLICY */

// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

/*
 * Password Encoding
 */

/*
 * Password encoding is a bit kludgey to support older databases where the
 * password was stored in an unencoded format.  Since we don't want
 * to invalidate existing databases unless absolutely necessary, we
 * need a way to recognize if the password in the database is encoded or not.
 *
 * The kludge is to store encoded passwords with a special prefix character
 * that could not normally be typed as part of a password.  This will
 * be the binary char \001 or Control-A.  The prefix could be used
 * in the future to identify other encoding schemes in case we find
 * a better way to store passwords.
 *
 * If the password string has this prefix character, we can assume that it
 * has been encoded, otherwise it is assumed to be an older unencoded password.
 *
 */

/*
 * encrypt_password -  Encrypts a password string using DES
 *   return: none
 *   pass(in): string to encrypt
 *   add_prefix(in): non-zero to add the prefix char
 *   dest(out): destination buffer
 */
void
encrypt_password (const char *pass, int add_prefix, char *dest)
{
  if (pass == NULL)
    {
      strcpy (dest, "");
    }
  else
    {
      crypt_seed (PASSWORD_ENCRYPTION_SEED);
      if (!add_prefix)
	{
	  crypt_encrypt_printable (pass, dest, AU_MAX_PASSWORD_BUF);
	}
      else
	{
	  crypt_encrypt_printable (pass, dest + 1, AU_MAX_PASSWORD_BUF);
	  dest[0] = ENCODE_PREFIX_DES;
	}
    }
}

/*
 * encrypt_password_sha1 -  hashing a password string using SHA1
 *   return: none
 *   pass(in): string to encrypt
 *   add_prefix(in): non-zero to add the prefix char
 *   dest(out): destination buffer
 */
void
encrypt_password_sha1 (const char *pass, int add_prefix, char *dest)
{
  if (pass == NULL)
    {
      strcpy (dest, "");
    }
  else
    {
      if (!add_prefix)
	{
	  crypt_encrypt_sha1_printable (pass, dest, AU_MAX_PASSWORD_BUF);
	}
      else
	{
	  crypt_encrypt_sha1_printable (pass, dest + 1, AU_MAX_PASSWORD_BUF);
	  dest[0] = ENCODE_PREFIX_SHA1;
	}
    }
}

/*
 * encrypt_password_sha2_512 -  hashing a password string using SHA2 512
 *   return: none
 *   pass(in): string to encrypt
 *   dest(out): destination buffer
 */
void
encrypt_password_sha2_512 (const char *pass, char *dest)
{
  int error_status = NO_ERROR;
  char *result_strp = NULL;
  int result_len = 0;

  if (pass == NULL)
    {
      strcpy (dest, "");
    }
  else
    {
      /* pass is a plaintext password: no context reuse, so that the digest context is
       * cleansed as soon as the hash is done. */
      error_status = crypt_sha_two (NULL, pass, strlen (pass), 512, &result_strp, &result_len, false);
      if (error_status == NO_ERROR)
	{
	  assert (result_strp != NULL);
	  assert (result_len == ENCRYPT_SHA2_512_HEX_SIZE);

	  memcpy (dest + 1, result_strp, result_len);
	  dest[result_len + 1] = '\0';	/* null termination for match_password () */
	  dest[0] = ENCODE_PREFIX_SHA2_512;

	  db_private_free_and_init (NULL, result_strp);
	}
      else
	{
	  strcpy (dest, "");
	}
    }
}

void
encrypt_salt_generate (char *salt, int salt_size)
{
  char master_salt[ENCRYPT_SALT_SIZE + 1];
  assert (salt != NULL && salt_size > (ENCRYPT_SALT_SIZE * 2));

  if (crypt_generate_random_bytes (master_salt, ENCRYPT_SALT_SIZE) != NO_ERROR)
    {
      // fallback to generate salt using random_device
      int i = 0;
      size_t copy_size;
      uint64_t random_val;
      thread_local std::mt19937_64 engine (std::random_device{}());

      while (i < ENCRYPT_SALT_SIZE)
	{
	  random_val = engine();
	  copy_size = (ENCRYPT_SALT_SIZE - i) < (int)sizeof (uint64_t) ? (ENCRYPT_SALT_SIZE - i) : sizeof (uint64_t);
	  memcpy (master_salt + i, &random_val, copy_size);
	  i += copy_size;
	}
    }

  str_to_hex_prealloced (master_salt, ENCRYPT_SALT_SIZE, salt, salt_size, HEX_UPPERCASE);
  assert (strlen (salt) == ENCRYPT_SALT_SIZE_HEX);
}

/*
 * encrypt_password_sha2_512_salt -  hashing a password string using SHA2 512 with salt
 *   return: none
 *   name(in): user name
 *   salt(in): salt string to encrypt
 *   pass(in): string to encrypt
 *   dest(out): destination buffer
 *
 *   Notice: If salt is null, pass is the user's raw input and a new salt is generated;
 *           otherwise, pass is the user's raw input or formatted as ENCODE_PREFIX_SHA2_512.
 */
void
encrypt_password_sha2_512_salt (const char *name, const char *salt, const char *pass, char *dest)
{
  char sha512[AU_MAX_PASSWORD_BUF + 4];
  char salt_in[ENCRYPT_SALT_SIZE_HEX + 1];
  char buf[ENCRYPT_SALT_SIZE_HEX + AU_MAX_PASSWORD_BUF + 4];	// salt, hash and user name

  assert (name != NULL && strlen (name) > 0);

  if (pass == NULL)
    {
      strcpy (dest, "");
      return;
    }

  if (salt == NULL)
    {
      encrypt_password_sha2_512 (pass, sha512);
      encrypt_salt_generate (salt_in, sizeof (salt_in));
      salt = salt_in;
    }
  else
    {
      assert (IS_ENCODED_SHA2_512 (pass) && strlen (pass + 1) == ENCRYPT_SHA2_512_HEX_SIZE);
      strcpy (sha512, pass);
    }

  if (sha512[0] == '\0')
    {
      strcpy (dest, "");
      return;
    }

  assert (strlen (salt) == ENCRYPT_SALT_SIZE_HEX);
  snprintf (buf, sizeof (buf), "%s%s%s", salt, sha512 + 1, name);
  encrypt_password_sha2_512 (buf, sha512);
  if (sha512[0] == '\0')
    {
      strcpy (dest, "");
      return;
    }

  dest[0] = ENCODE_PREFIX_SHA2_512_SALT; // set the prefix to SHA2_512_SALT
  dest++;
  memcpy (dest, salt, ENCRYPT_SALT_SIZE_HEX);
  strcpy (dest + ENCRYPT_SALT_SIZE_HEX, sha512 + 1);
}

/*
 * match_password -  This compares two passwords to see if they match.
 *   return: non-zero if the passwords match
 *   name(in): user name(uppercase only)
 *   user(in): user supplied password
 *   database(in): stored database password
 *
 * Note: Either the user or database password can be encrypted or unencrypted.
 *       The database password will only be unencrypted if this is a very
 *       old database.  The user password will be unencrypted if we're logging
 *       in to an active session.
 */
bool
match_password (const char *name, const char *user, const char *database)
{
  char buf1[AU_MAX_PASSWORD_BUF + 4];
  char buf2[AU_MAX_PASSWORD_BUF + 4];

  if (user == NULL || database == NULL)
    {
      return false;
    }

  /* get both passwords into an encrypted format */
  /* if database's password was encrypted with DES, then, user's password should be encrypted with DES, */
  if (IS_ENCODED_DES (database))
    {
      /* DB: DES */
      strcpy (buf2, database);
      if (IS_USER_ENCRYPTED_PASSWORD (user))
	{
	  /* USER : DES */
	  strcpy (buf1, Au_user_password_des_oldstyle);
	}
      else
	{
	  /* USER : PLAINTEXT -> DES */
	  encrypt_password (user, 1, buf1);
	}
    }
  else if (IS_ENCODED_SHA1 (database))
    {
      /* DB: SHA1 */
      strcpy (buf2, database);
      if (IS_USER_ENCRYPTED_PASSWORD (user))
	{
	  /* USER:SHA1 */
	  strcpy (buf1, Au_user_password_sha1);
	}
      else
	{
	  /* USER:PLAINTEXT -> SHA1 */
	  encrypt_password_sha1 (user, 1, buf1);
	}
    }
  else if (IS_ENCODED_SHA2_512 (database))
    {
      /* DB: SHA2 */
      strcpy (buf2, database);
      if (IS_USER_ENCRYPTED_PASSWORD (user))
	{
	  /* USER:SHA2 */
	  strcpy (buf1, Au_user_password_sha2_512);
	}
      else
	{
	  /* USER:PLAINTEXT -> SHA2 */
	  encrypt_password_sha2_512 (user, buf1);
	}
    }
  else if (IS_ENCODED_SHA2_512_SALT (database))
    {
      /* DB: SHA2 with salt */
      char salt[ENCRYPT_SALT_SIZE_HEX + 1];

      strcpy (buf2, database);

      if (strlen (database + 1) != (ENCRYPT_SALT_SIZE_HEX + ENCRYPT_SHA2_512_HEX_SIZE))
	{
	  assert (false);
	  return false;
	}

      memcpy (salt, database + 1, ENCRYPT_SALT_SIZE_HEX);
      salt[ENCRYPT_SALT_SIZE_HEX] = '\0';

      /* Distinguish execution paths using pointer comparison:
       * start() passes pre-hashed Au_user_password_sha2_512, whereas login() passes raw input. */
      if (IS_USER_ENCRYPTED_PASSWORD (user))
	{
	  encrypt_password_sha2_512_salt (name, salt, user, buf1);
	}
      else
	{
	  char user_sha512[AU_MAX_PASSWORD_BUF + 4];
	  encrypt_password_sha2_512 (user, user_sha512);
	  if (user_sha512[0] == '\0')
	    {
	      return false;
	    }
	  encrypt_password_sha2_512_salt (name, salt, user_sha512, buf1);
	}
    }
  else
    {
      /* DB:PLAINTEXT -> SHA2 */
      encrypt_password_sha2_512 (database, buf2);
      if (IS_USER_ENCRYPTED_PASSWORD (user))
	{
	  /* USER : SHA2 */
	  strcpy (buf1, Au_user_password_sha2_512);
	}
      else
	{
	  /* USER : PLAINTEXT -> SHA2 */
	  encrypt_password_sha2_512 (user, buf1);
	}
    }

  return strcmp (buf1, buf2) == 0;
}

/*
 * Password complexity rules of the account policy (enable_account_policy=yes), after the KISA guideline:
 *   1. at least 2 of the 4 character kinds (uppercase, lowercase, digit, special) with at least 10 characters,
 *      or at least 3 kinds with at least 8 characters;
 *   2. not containing the user name (case-insensitive) when the name has AU_PASSWORD_POLICY_MIN_USER_NAME_LEN or
 *      more characters; a shorter name ("a", "u1") is part of too many passwords to tell anything, and a password
 *      equal to it is already too short for rule 1;
 *   3. no key repeated AU_PASSWORD_POLICY_MAX_REPEAT or more times in a row ("aaaa", "1111", "aAaA", "1!1!");
 *   4. no AU_PASSWORD_POLICY_MAX_SEQUENCE or more keys that follow one another in alphabet, digit or keyboard
 *      order, forward or backward ("abcd", "1234", "qwer", "4321", "QwEr", "!2#4", "90-=");
 *   5. only the letters A-Z and a-z, the digits 0-9 and the 21 special characters of
 *      AU_PASSWORD_POLICY_SPECIAL_CHARS; a space, a quote or a non-ASCII character is rejected.
 * Rules 3 and 4 compare keys, not characters: a character and the one typed with Shift on the same key of a US
 * keyboard ('a' and 'A', '1' and '!', '-' and '_') are the same key, so a repetition or a sequence cannot slip
 * through by mixing them.
 */
#define AU_PASSWORD_POLICY_MIN_LEN_2_KINDS      10
#define AU_PASSWORD_POLICY_MIN_LEN_3_KINDS      8
#define AU_PASSWORD_POLICY_MAX_REPEAT           4
#define AU_PASSWORD_POLICY_MAX_SEQUENCE         4
#define AU_PASSWORD_POLICY_MIN_USER_NAME_LEN    3
#define AU_PASSWORD_POLICY_SPECIAL_CHARS        "!@#$%^&*()-_=+{}:?.,~"

/*
 * the special characters typed with Shift, and the unshifted key of each at the same index; named arrays, not macros,
 * so that au_password_key () searches and subtracts the same array (two equal string literals need not share storage)
 */
static const char au_password_shifted_chars[] = "!@#$%^&*()_+{}:?~";
static const char au_password_shifted_keys[] = "1234567890-=[];/`";
static_assert (sizeof (au_password_shifted_chars) == sizeof (au_password_shifted_keys),
	       "every shifted character needs its unshifted key");

/* rows of unshifted keys the sequence rule looks in; each is also checked reversed */
static const char *au_password_sequences[] =
{
  "abcdefghijklmnopqrstuvwxyz",
  "0123456789",
  "`1234567890-=",
  "qwertyuiop[]",
  "asdfghjkl;",
  "zxcvbnm,./"
};

/*
 * au_password_key - the unshifted key a password character is typed with on a US keyboard
 *   return: the lowercase letter of a letter, the unshifted key of a shifted special character, else c itself
 *   c(in): password character
 */
static char
au_password_key (unsigned char c)
{
  const char *shifted;

  if (c >= 'A' && c <= 'Z')
    {
      return (char) (c + ('a' - 'A'));
    }

  shifted = (c != '\0') ? strchr (au_password_shifted_chars, c) : NULL;
  if (shifted != NULL)
    {
      return au_password_shifted_keys[shifted - au_password_shifted_chars];
    }

  return (char) c;
}

/*
 * au_password_has_sequence - whether len keys of str follow one another in a row of
 *                            au_password_sequences, forward or backward
 *   return: true if they do
 *   str(in): keys to check, not NUL-terminated
 *   len(in): number of keys; AU_PASSWORD_POLICY_MAX_SEQUENCE
 */
static bool
au_password_has_sequence (const char *str, int len)
{
  char forward[AU_PASSWORD_POLICY_MAX_SEQUENCE + 1];
  char backward[AU_PASSWORD_POLICY_MAX_SEQUENCE + 1];

  assert (len == AU_PASSWORD_POLICY_MAX_SEQUENCE);

  for (int i = 0; i < len; i++)
    {
      forward[i] = str[i];
      backward[i] = str[len - 1 - i];
    }
  forward[len] = backward[len] = '\0';

  for (const char *row : au_password_sequences)
    {
      if (strstr (row, forward) != NULL || strstr (row, backward) != NULL)
	{
	  return true;
	}
    }

  return false;
}

/*
 * au_password_satisfies_policy - whether a plain text password satisfies every rule of the account policy
 *   return: true if it does
 *   user_name(in): name of the user whose password it is; NULL skips the user name rule
 *   password(in): plain text password, not empty and at most AU_MAX_PASSWORD_BUF bytes
 */
static bool
au_password_satisfies_policy (const char *user_name, const char *password)
{
  char keys[AU_MAX_PASSWORD_BUF + 1];
  int len, kinds, i, run;
  bool has_upper = false, has_lower = false, has_digit = false, has_special = false;

  len = (int) strlen (password);

  for (i = 0; i < len; i++)
    {
      unsigned char c = (unsigned char) password[i];

      if (c >= 'A' && c <= 'Z')
	{
	  has_upper = true;
	}
      else if (c >= 'a' && c <= 'z')
	{
	  has_lower = true;
	}
      else if (c >= '0' && c <= '9')
	{
	  has_digit = true;
	}
      else if (strchr (AU_PASSWORD_POLICY_SPECIAL_CHARS, c) != NULL)
	{
	  has_special = true;
	}
      else
	{
	  /* 5. a character outside the allowed set */
	  return false;
	}
      keys[i] = au_password_key (c);
    }
  keys[len] = '\0';

  /* 1. character kinds and length */
  kinds = (int) has_upper + (int) has_lower + (int) has_digit + (int) has_special;
  if (kinds < 2 || (kinds == 2 && len < AU_PASSWORD_POLICY_MIN_LEN_2_KINDS)
      || (kinds >= 3 && len < AU_PASSWORD_POLICY_MIN_LEN_3_KINDS))
    {
      return false;
    }

  /* 2. user name */
  if (user_name != NULL && strlen (user_name) >= AU_PASSWORD_POLICY_MIN_USER_NAME_LEN)
    {
      int name_len = (int) strlen (user_name);

      for (i = 0; i + name_len <= len; i++)
	{
	  if (strncasecmp (password + i, user_name, name_len) == 0)
	    {
	      return false;
	    }
	}
    }

  /* 3. the same key repeated; run is the length of the run of one key that ends at i */
  for (i = 1, run = 1; i < len; i++)
    {
      run = (keys[i] == keys[i - 1]) ? run + 1 : 1;
      if (run == AU_PASSWORD_POLICY_MAX_REPEAT)
	{
	  return false;
	}
    }

  /* 4. alphabet, digit or keyboard sequence */
  for (i = 0; i <= (len - AU_PASSWORD_POLICY_MAX_SEQUENCE); i++)
    {
      if (au_password_has_sequence (keys + i, AU_PASSWORD_POLICY_MAX_SEQUENCE))
	{
	  return false;
	}
    }

  return true;
}

/*
 * au_check_password_policy - check a plain text password against the account policy
 *   return: NO_ERROR, or ER_AU_PASSWORD_NOT_ALLOWED (set with er_set) whichever rule it breaks; the error does not
 *           tell which rule, so it gives no hint for guessing a password
 *   user_name(in): name of the user whose password it is; NULL skips the user name rule
 *   password(in): plain text password; NULL or an empty one is refused, since the policy does not let a user be
 *                 without a password
 *
 * The caller calls it only when enable_account_policy is on.
 */
int
au_check_password_policy (const char *user_name, const char *password)
{
  assert (prm_get_bool_value (PRM_ID_ENABLE_ACCOUNT_POLICY));
  if (password == NULL || password[0] == '\0')
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_AU_PASSWORD_NOT_ALLOWED, 0);
      return ER_AU_PASSWORD_NOT_ALLOWED;
    }

  if (strlen (password) > AU_MAX_PASSWORD_BUF)
    {
      /* au_set_password_internal () rejects it as too long */
      return NO_ERROR;
    }

  if (!au_password_satisfies_policy (user_name, password))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_AU_PASSWORD_NOT_ALLOWED, 0);
      return ER_AU_PASSWORD_NOT_ALLOWED;
    }

  return NO_ERROR;
}

/*
 * au_set_password_internal -  Set the password string for a user.
 *                             This should be using encrypted strings.
 *   return:error code
 *   user(in):  user object
 *   password(in): new password
 *   encode(in): flag to enable encryption of the string in the database
 *   encrypt_prefix(in): If encode flag is 0, then we assume that the given password have been encrypted. So, All I have
 *                       to do is add prefix(SHA2) to given password.
 *                       If encode flag is 1, then we should encrypt password with sha2 and add prefix (SHA2) to it.
 *                       So, I don't care what encrypt_prefix value is.
 */
int
au_set_password_internal (MOP user, const char *password, int encode, char encrypt_prefix)
{
  int error = NO_ERROR;
  DB_VALUE value;
  MOP pass, pclass;
  int save, len;
  bool is_new_pass = false;
  char pbuf[AU_MAX_PASSWORD_BUF + 4];

  /* check if the current user has permission to change the password */
  AU_SAVE_AND_DISABLE (save);
  if (!ws_is_same_object (Au_user, user) && !au_is_dba_group_member (Au_user))
    {
      error = ER_AU_UPDATE_FAILURE;
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error, 0);
      goto end;
    }

  /* convert empty password strings to NULL passwords */
  if (password != NULL)
    {
      len = strlen (password);
      if (len == 0)
	{
	  password = NULL;
	}
      /*
       * check for large passwords, only do this
       * if the encode flag is on !
       */
      else if (len > AU_MAX_PASSWORD_CHARS && encode)
	{
	  error = ER_AU_PASSWORD_OVERFLOW;
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error, 0);
	  goto end;
	}
    }

  /*
   * with the account policy on, a password cannot be removed (NULL or empty), and a plain text password must
   * satisfy the policy; an encoded one (unloaddb output) cannot be checked
   */
  if ((password == NULL || encode) && prm_get_bool_value (PRM_ID_ENABLE_ACCOUNT_POLICY))
    {
      DB_VALUE nm_value;
      const char *user_name = NULL;

      db_make_null (&nm_value);
      if (password != NULL)
	{
	  error = obj_get (user, "name", &nm_value);
	  if (error != NO_ERROR)
	    {
	      goto end;
	    }
	  if (DB_IS_STRING (&nm_value) && !DB_IS_NULL (&nm_value))
	    {
	      user_name = db_get_string (&nm_value);
	    }
	}

      error = au_check_password_policy (user_name, password);
      db_value_clear (&nm_value);
      if (error != NO_ERROR)
	{
	  goto end;
	}
    }

  /* get the existing password object from the user */
  error = obj_get (user, "password", &value);
  if (error != NO_ERROR)
    {
      goto end;
    }

  /* create a new password object and link it to the user */
  pass = (DB_IS_NULL (&value)) ? NULL : db_get_object (&value);
  if (pass == NULL)
    {
      is_new_pass = true;
      pclass = sm_find_class (AU_PASSWORD_CLASS_NAME);
      if (pclass == NULL)
	{
	  ASSERT_ERROR_AND_SET (error);
	  goto end;
	}

      pass = obj_create (pclass);
      if (pass == NULL)
	{
	  ASSERT_ERROR_AND_SET (error);
	  goto end;
	}

      db_make_object (&value, pass);
      error = obj_set (user, "password", &value);
      if (error != NO_ERROR)
	{
	  goto end;
	}
    }

  /* encrypt the password or attach the prefix depending on the encode flag */
  if (password == NULL)
    {
      db_make_null (&value);
    }
  else if (encode)
    {
      DB_VALUE nm_value;
      error = obj_get (user, "name", &nm_value);
      if (error != NO_ERROR)
	{
	  goto end;
	}

      if (DB_IS_STRING (&nm_value) && !DB_IS_NULL (&nm_value) && db_get_string (&nm_value) != NULL)
	{
	  encrypt_password_sha2_512_salt (db_get_string (&nm_value), NULL, password, pbuf);
	}
      else
	{
	  assert_release (false);
	  error = ER_AU_INVALID_USER_NAME;
	  goto end;
	}

      db_value_clear (&nm_value);
      db_make_string (&value, pbuf);
    }
  else
    {
      strcpy (pbuf + 1, password);
      pbuf[0] = encrypt_prefix;
      db_make_string (&value, pbuf);
    }

  /* store the prepared password value into the password object */
  error = obj_set (pass, "password", &value);
  if (error != NO_ERROR)
    {
      goto end;
    }

  /* update timestamps of the password object */
  error = db_put_obj_timestamps (pass, is_new_pass);
  if (error != NO_ERROR)
    {
      goto end;
    }

  /* update timestamps of the user object */
  error = db_put_obj_timestamps (user, false);
  if (error != NO_ERROR)
    {
      goto end;
    }

end:
  AU_RESTORE (save);
  return error;
}

