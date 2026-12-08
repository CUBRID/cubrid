# src/storage/ - Buffer Pool, Heap, B-tree, Disk

Mostly server/standalone storage code. A small client subset is also compiled into `cubridcs`: `byte_order.c`,
`es.c`, `es_common.c`, `es_posix.c`, `file_io.c`, `oid.c`, `statistics_cl.c`, `storage_common.c`, and `tde.c`
(plus `es_owfs.c` on UNIX builds). Core managers such as B-tree, heap, page buffer, disk/file manager, slotted
pages, overflow files, OOS, catalog, and server statistics are `SERVER_MODE` / `SA_MODE` only.

For project-wide style, error handling, and memory rules, follow [the root AGENTS.md](../../AGENTS.md) and
[src/AGENTS.md](../AGENTS.md); for build commands and CI policy, read [docs/build.md](../../docs/build.md) and
[docs/pull-requests.md](../../docs/pull-requests.md). This file adds storage-specific navigation and safety
rules.

## Reference Docs

| Topic | Read This |
|-------|-----------|
| Shared identifiers, OID helpers, record descriptors | [docs/storage-foundations.md](docs/storage-foundations.md) |
| Page buffer, raw I/O, double-write buffer, TDE | [docs/buffer-io-durability.md](docs/buffer-io-durability.md) |
| Volumes, sectors, files, VFID lifecycle | [docs/disk-file-space.md](docs/disk-file-space.md) |
| Heap files, slotted pages, overflow records | [docs/heap-record-pages.md](docs/heap-record-pages.md) |
| B-tree indexes, range scans, bulk load | [docs/btree-indexes.md](docs/btree-indexes.md) |
| System catalog, catalog classes, statistics, compactdb | [docs/catalog-statistics-maintenance.md](docs/catalog-statistics-maintenance.md) |
| External storage / LOB backends | [docs/external-storage-lob.md](docs/external-storage-lob.md) |

## Key Files

| File | Role |
|------|------|
| `storage_common.h`, `oid.c/h`, `record_descriptor.cpp/hpp` | Core storage identifiers and record descriptors |
| `page_buffer.c/h` | Buffer pool: fix/unfix, latches, dirty pages, flushing |
| `file_io.c/h`, `double_write_buffer.cpp/hpp`, `tde.c/h` | Raw volume I/O, torn-write protection, page/log encryption |
| `file_io_backup.c/h` | Backup and restore of database volumes; `SERVER_MODE` / `SA_MODE` only (built into `cubrid` and `cubridsa`) |
| `disk_manager.c/h`, `file_manager.c/h` | Volumes/sectors and logical file allocation |
| `heap_file.c/h`, `bestspace.cpp/hpp` | Heap lifecycle, scans, MVCC versions, class representation cache, free-space search |
| `slotted_page.c/h`, `overflow_file.c/h` | Page slot layout and multipage record storage |
| `btree.c/h`, `btree_lock.cpp/hpp` | B+tree search, range scan, mutation, MVCC index records, writer waits |
| `btree_load.c/h`, `btree_sort*`, `btree_unique.cpp/hpp` | Bulk index build, dedicated index sorting, unique stats |
| `external_sort.c/h` | General external sorting for query and other callers |
| `system_catalog.c/h`, `catalog_class.c/h`, `statistics*.c/h`, `compactdb_sr.c` | Catalog persistence, optimizer statistics, compaction |
| `es*.c/h`, `es_list.h` | External storage URI API and POSIX/OWFS backends |
| `oos_file.cpp/hpp`, `heap_oos.cpp/hpp`, `heap_oos_value_ref.cpp/hpp`, `heap_pending_record.cpp/hpp`, `oos_util.cpp/hpp` | Out-of-row overflow storage (OOS): variable-length column values kept outside the heap record in the heap's `FILE_OOS` file, with their own recovery indexes (`RVOOS_*`) and vacuum path |
| `oos_log.hpp` | OOS diagnostic logging (`oos_log` namespace); not WAL |

## Where To Look

| Task | Start Here |
|------|------------|
| Buffer pool pin/leak/latch issue | `page_buffer.c`: `pgbuf_fix*()`, `pgbuf_unfix*()`, `pgbuf_set_dirty*()` |
| Flush/WAL/page LSA issue | `page_buffer.c`, `file_io.h`, `double_write_buffer.cpp`, `tde.c` |
| Volume/sector space issue | `disk_manager.c`: `disk_reserve_sectors()`, `disk_check()` |
| Logical file allocation issue | `file_manager.c`: `file_create*()`, `file_alloc*()`, `file_dealloc()` |
| Heap scan visibility issue | `heap_file.c`: `heap_next()`, `heap_get_visible_version*()`, `heap_scancache_*()` |
| Heap insert/update/delete or free-space search | `heap_file.c`: `heap_insert_logical()`, `heap_update_logical()`, `heap_delete_logical()`; `bestspace.cpp` |
| Slotted page corruption | `slotted_page.c`: `spage_insert()`, `spage_update()`, `spage_delete()`, `spage_check()` |
| Overflow record issue | `overflow_file.c`, plus `heap_ovf_*()` in `heap_file.c` |
| Index lookup/range scan issue | `btree.c`: `btree_find_key()`, `btree_keyval_search()`, `btree_range_scan()` |
| Index insert/delete/MVCC issue | `btree.c`: `btree_insert()`, `btree_mvcc_delete()`, `btree_physical_delete()` |
| Bulk index build | `btree_load.c`, `btree_sort.c`, `btree_sort_merge.cpp`, `btree_sort_radix.cpp` |
| Catalog/statistics inconsistency | `system_catalog.c`, `catalog_class.c`, `statistics_sr.c`, `statistics_cl.c` |
| External storage / LOB path issue | `es.c`, `es_posix.c`, `es_owfs.c`, `src/object/lob_locator.cpp` |
| OOS file, chunk insert/read/delete, OOS recovery | `oos_file.cpp`: `oos_create_file()`, `oos_insert()`, `oos_read()`, `oos_delete()`, `oos_rv_*()` |
| Heap record with OOS values | `heap_oos.cpp`: `heap_oos_finalize_record()`, `heap_oos_delete_unreferenced()`; `heap_oos_value_ref.cpp`, `heap_pending_record.cpp` |
| OOS reclamation by vacuum | `src/query/vacuum_oos.cpp`: `vacuum_heap_oos_log_reclaim_intent()`, `vacuum_oos_reclaim_notified_chains()` |
| OOS unit tests | `unit_tests/oos/`; read [unit_tests/oos/AGENTS.md](../../unit_tests/oos/AGENTS.md) first |

## Core Model

| Type | Meaning |
|------|---------|
| `VPID` | Physical page address: volume + page |
| `VFID` | Logical file identifier: volume + file |
| `HFID` | Heap file identifier: `VFID` + header page |
| `BTID` | B-tree identifier: `VFID` + root page |
| `OID` | Object address: volume + page + slot |
| `EHID` | Extendible hash identifier: `VFID` + directory/root page |
| `RECDES` | Record buffer descriptor used by heap, B-tree, catalog, and slotted page code |
| `PAGE_PTR` | Buffer-pool page pointer; access pages through `pgbuf_*`, not raw disk I/O |

## Buffer Pool Protocol

See [page fix examples and durability rules](docs/buffer-io-durability.md#page-fix-protocol).

- Check fix results before accessing a page. Use a read latch for reads and a write latch for mutation.
- Match ordinary fixes with `pgbuf_unfix*()` or `pgbuf_set_dirty(..., FREE)`.
- Mark modified pages dirty before unfixing. Dirty marking does not generate recovery records.
- Use `pgbuf_unfix_and_init()` when the pointer should be nulled after release.
- Match ordered fixes through `PGBUF_WATCHER` with ordered unfix helpers. Ordered fixing can release and refix held
  pages; check `page_was_unfixed`, re-read page contents, and revalidate decisions based on them.

## Storage Rules

- Permanent heap/B-tree/catalog page edits go through the buffer pool. `file_io.c` is the low-level volume I/O layer.
- Page latches protect physical consistency. Transaction locks protect logical consistency. Do not substitute one for
  the other.
- Respect latch ordering. Parent/ancestor pages are generally fixed before child pages; heap/overflow ordered fixes carry
  group/rank state through `PGBUF_WATCHER`.
- When changing on-disk descriptors or page layouts, check disk compatibility, recovery records, TDE flags, and
  check/dump code in the same subsystem. A heap record-format, insert, update, delete, or vacuum change must also
  cover the OOS path.
- Storage tightens the exception rule in [src/AGENTS.md](../AGENTS.md): catch exceptions from throwing STL operations
  at the call site and translate them there into an `er_set (...)` and an error-code return.

## Gotchas

- `btree.c`, `heap_file.c`, and `page_buffer.c` are intentionally huge; use the reference docs and `rg` for function
  anchors instead of trying to read them top-to-bottom.
- The client target does not build core storage managers. If a header says `#error Belongs to server module`, keep that
  boundary.
- `statistics_cl.c` is client-side, `statistics_sr.c` is server-side, and standalone builds both.
- `es.c` crosses modes: client/SA paths may go through `network_interface_cl.h`, while server paths call backend
  functions directly.
- `LOG_LSA` is owned by transaction/WAL, but storage pages carry page LSA fields. Flush code must preserve the WAL rule.
