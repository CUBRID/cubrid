# System metadata upgrade scripts

`cubrid upgradedb` brings a database's system metadata (system catalog,
`information_schema`, …) up to the running binary's version, in place. The target
version is `SYSTEM_METADATA_VERSION` (`src/object/system_metadata_version.h`).

Scripts carry catalog **class** changes (DDL), and owner or privilege changes of an existing
catalog vclass. The catalog vclasses (`db_*`, `information_schema.*`) are rebuilt from
the running binary once the scripts have run; an existing vclass keeps its owner and
privileges.

upgradedb boots the database before its scripts run, so the catalog is still the old
version's while it boots, logs in and truncates the catalog classes. On that path the
server reads only columns the first upgradable version (sysmeta version 11500) already has.
A boot step that reads a column added later is skipped at the boot of upgradedb
(`skip_to_check_ct_classes_for_rebuild`) and run again from
`upgradedb_rebuild_catalog ()` after the scripts, so a missing column fails the upgrade
instead of the first use. The serial cache is not built until the scripts have run, so a
script must not create or read a serial value (AUTO_INCREMENT in CTAS or INSERT,
`NEXT_VALUE`/`CURRENT_VALUE`, a query that reads `current_val` of `db_serial`). Before
adding a script that needs one, make `serial_initialize_cache_pool ()` build the hash map
at the boot of upgradedb, and make the serial paths return an error instead of asserting
while the `_db_serial` layout is not loaded.

Two kinds of script live here:

| | Versioned | Internal (debug builds only) |
|---|---|---|
| File | `v<NNNNN>_to_v<NNNNN>.sql` | `internal/cbrd<NNNNN>.sql` |
| Run by | `cubrid upgradedb <db>` | `cubrid upgradedb --apply-script-list <list> <db>` |
| Role | released upgrade step | dev staging, later folded into a versioned script |

## Filename rules

- **Versioned** `v<NNNNN>_to_v<NNNNN>.sql` — both numbers are minor releases
  (`major * 1000 + minor * 100`, e.g. `v11500_to_v12000.sql`). The chain must start at
  11500, be contiguous, and end at the minor line of `SYSTEM_METADATA_VERSION`
  (`v12000` for 12001); `SYSTEM_METADATA_VERSION` must not exceed the `VERSION` file's
  release number. The build fails otherwise.
- `upgradedb_process_versioned_scripts ()` still reads `v<N>_to_v<N+1>`: change it to
  this naming before changing `SYSTEM_METADATA_VERSION` (a `static_assert` in `util_sa.c`
  holds it at 11500 until then).
- **Internal** `cbrd<NNNNN>.sql` — ticket number only, no free-form topic. If one
  ticket needs several, suffix them `cbrd<NNNNN>_<seq>.sql`. Apply order comes from
  the script-list file, not the filename.

## Workflow A — add an internal script (during development)

When a PR changes system metadata:

1. Make the metadata change as usual.
2. Add `internal/cbrd<NNNNN>.sql` that applies the same change to an existing
   database. Skip if the change was only to a vclass's query, not its owner or privileges.
3. On a debug build, list it in a script-list file and run
   `cubrid upgradedb --apply-script-list <list> <db>`.
4. Check the upgraded metadata matches a freshly created database.
5. Commit the script with the PR.

## Workflow B — consolidate into a versioned script (before feature merge / release)

1. Fold the accumulated internal scripts, in order, into one `v<N>_to_v<M>.sql`
   (`N` = the minor line of the current `SYSTEM_METADATA_VERSION`, `M` = the new
   release's minor line). A patch release adds no versioned script: its number keeps
   the chain ending at its minor line.
2. Set `SYSTEM_METADATA_VERSION` to the new release's number, in the same commit — the
   build fails while the two disagree. The `VERSION` file must already hold that release:
   the build also fails while `SYSTEM_METADATA_VERSION` is above it.
3. Rebuild.
4. Verify: a version-`N` database is refused at boot, `cubrid upgradedb` takes it
   to the new version, and its metadata converges with a freshly created database.
5. Remove the internal scripts the versioned script now covers.
