# External Storage And LOB Backends

This reference covers the external storage API used by LOB-related paths. The storage module owns URI dispatch and backend
file operations; object-level LOB locator behavior lives in `src/object/lob_locator.cpp`.

## Files

| File | Role |
|------|------|
| `es.c/h` | Public external storage API and backend dispatch |
| `es_common.c/h` | URI type parsing, type strings, name hashing, unique number generation |
| `es_posix.c/h` | POSIX/local filesystem backend and local-file helpers |
| `es_owfs.c/h` | OWFS backend or disabled-OWFS stubs where included in the target |
| `es_list.h` | Small intrusive list helpers used by OWFS state |

## Mode Boundaries

External storage crosses server, standalone, and client builds.

- `es.c`, `es_common.c`, `es_posix.c`, `file_io.c`, `oid.c`, `storage_common.c`, and `tde.c` are in CS/SA/server lists.
- `es.c` includes `network_interface_cl.h` when not in `SERVER_MODE`; client paths can forward requests instead of
  calling server backends directly.
- CS and server targets append `es_owfs.c` only on UNIX; SA lists it directly. Windows dispatch in `es.c` reports OWFS
  unsupported without calling the backend.
- Where built without `CUBRID_OWFS`, OWFS operations report `ER_ES_GENERAL` through stubs. The void finalizer sets
  the error rather than returning it. See [es_owfs.c](../es_owfs.c) and [cs/CMakeLists.txt](../../../cs/CMakeLists.txt).

## URI Types

`es_common.c` maps URI prefixes to `ES_TYPE`:

- `ES_POSIX`
- `ES_OWFS`
- `ES_LOCAL`
- `ES_NONE`

Use `es_get_type()` and `es_get_type_string()` rather than open-coding prefix checks.

## Public API

Declared in `es.h`:

- `es_init()`, `es_final()`
- `es_create_file()`
- `es_write_file()`, `es_read_file()`
- `es_delete_file()`
- `es_copy_file()`, `es_copy_file_with_prefix()`
- `es_rename_file()`, `es_move_file_with_prefix()`, `es_restore_file()`
- `es_get_file_size()`

These functions dispatch by URI/backend and mode. Preserve URI buffer size assumptions: `ES_URI` is bounded by
`ES_MAX_URI_LEN`.

`es_create_file()` selects the initialized backend; `es_copy_file()` requires the source type to match that backend.
`es_copy_file_with_prefix()`, `es_move_file_with_prefix()` and `es_restore_file()` support only `ES_POSIX` in server/SA
mode. CS calls return `ER_FAILED`. See the dispatch and mode guards in [es.c](../es.c).

## POSIX Backend

Start at:

- `es_posix_init()`, `es_posix_final()`
- `xes_posix_create_file()`
- `xes_posix_write_file()`, `xes_posix_read_file()`
- `xes_posix_delete_file()`
- `xes_posix_copy_file()`, `xes_posix_copy_file_with_prefix()`
- `xes_posix_rename_file()`, `xes_posix_move_file_with_prefix()`, `xes_posix_restore_file()`
- `xes_posix_get_file_size()`
- `es_local_read_file()`, `es_local_get_file_size()`

POSIX paths use generated names, hashed directory components, absolute-path conversion, and platform-specific open flags.
Check path length and directory-creation error paths carefully.

### Directory layout

Under the lob base path (prefixes are defined in `es_posix.h`):

| Path | Contents |
|------|----------|
| `ces_temp_NNN/ces_temp.<key>` | Files created by `xes_posix_create_file()` and not yet referenced by a committed record. Removed as whole directories at boot, shutdown and deletedb (`fileio_lob_remove_matching_dir (ES_POSIX_TEMP_DIR_PREFIX)`). |
| `<hpgid>_<volid>_<fileid>_<attrid>/ces_NNN/<meta>.<key>` | Files written through the server heap path (`elo_copy_with_prefix()`). The directory is created with the LOB attribute and removed when the attribute or table is dropped or the table is truncated. |
| `ces_NNN/<meta>.<key>` | Permanent files: migrated from older versions, or committed through the client object template path (`xes_posix_rename_file()`, `xes_posix_copy_file()`). Never swept. |

Rules:

- The key (text after the last `.` of the file name) identifies a file in the transaction's lob locator tree. Moving or
  renaming a file within a transaction keeps its key; long meta names are truncated so the whole name fits in
  `NAME_MAX`, but the key never is.
- Relocating renames never replace an existing file; renaming a file to its own path is a no-op.
- Directory names are built by `es_make_lob_dir_name()`. `fileio_lob_remove_matching_dir()` treats a keyword ending in
  `_` as a prefix that must be followed by decimal digits only (table-level keyword `<hpgid>_<volid>_<fileid>_` +
  attrid, transient prefix `ces_temp_` + `NNN`), and any other keyword as an exact name. Other directories in the lob
  base path are never removed.
- `deletedb` never removes permanent LOB directories (it sweeps at most the transient `ces_temp_NNN` ones), because the
  lob base path may be shared (e.g. `copydb --delete-source` without a new lob path).
- Base-level `ces_NNN` directories are never swept. A file the client path moved there by a transaction that did not
  commit before a crash stays as an orphan; sweeping them would also remove committed and migrated files.
- Heap writes relocate LOB files before the record layout is decided, because the relocated locator is longer than the
  transient one.

## OWFS Backend

When enabled, start at:

- `es_owfs_init()`, `es_owfs_final()`
- `es_owfs_create_file()`
- `es_owfs_write_file()`, `es_owfs_read_file()`
- `es_owfs_delete_file()`
- `es_owfs_copy_file()`, `es_owfs_rename_file()`
- `es_owfs_get_file_size()`

OWFS maintains backend connection handles behind a mutex and parses path tokens into MDS/service/owner/file fields.

## Transactional LOB lifetime

[elo.c](../../object/elo.c), [lob_locator.cpp](../../object/lob_locator.cpp), and the transaction locator state track
transactional creates, deletes, and renames through commit, abort, and savepoint rollback. The raw `es_*` operations
do not provide that transaction protocol. At server commit, `LOB_PERMANENT_DELETED` cleanup notifies vacuum; standalone
deletes the file directly. Preserve the locator states and rollback name restoration in
`tx_lob_locator_clear()` in [transaction_transient.cpp](../../transaction/transaction_transient.cpp): a partial rollback
moves each file back to its exact savepoint locator with `es_restore_file()`, and drops `LOB_TRANSIENT_DELETED` and
`LOB_NOT_FOUND` entries added after the savepoint without deleting their files. When `elo_copy()` binds a deleted
out-of-transaction file to a row again, the server keeps its entry as a stored `LOB_NOT_FOUND` state (reported to
callers as not found, no file action at commit or rollback) so that a partial rollback can restore the deletion.

## Gotchas

- External storage is not purely server-side. Check `SERVER_MODE`, `SA_MODE`, and `CS_MODE` paths before changing API
  behavior.
- Local files (`ES_LOCAL`) are read-only helper paths in `es_posix.c`; do not assume they support full POSIX backend
  semantics.
- URI creation/copy/rename operations must keep locator strings valid for object-layer LOB code.
- Where OWFS is built, keep its disabled-backend stubs in sync with declarations.
