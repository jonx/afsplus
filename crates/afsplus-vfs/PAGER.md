# AFS+ pager backend

The `experimental-pager` feature exposes a Rust handler for storage-side
tests. Protocol version 1 takes a VFS mount, 4096-byte pages and explicit
limits for retained opens, resident pages and one writeback. Reads in flight
count against the page budget. A usable file requires the existing orphan
directory and logged data-update features. The protocol is local to this
crate and introduces no on-disk bit, DOS packet or advertised capability.

## Ownership and ordering

One task owns the mount for the lifetime of the handler. Every ordinary
operation on these objects must go through the same handler. Calls take
stable resident buffers. A kernel fault would queue work to this task and
sleep outside filesystem locks. The fault path must never enter the handler
or FFI directly.

Each view owns an independent VFS open on a particular object in this mount.
It survives closing the original handle, renaming, replacement and unlink.
The final close follows normal VFS orphan cleanup. A view cannot be used
on a different mount. Detach refuses outstanding views and poisoned mounts.

The cache key is the file identity and page offset. Preparing a read reserves
a slot and fills it from the visible VFS state with zeros beyond EOF. Only
the matching ticket can publish it. Cancellation, closing the initiating
view, ordinary writes and truncation invalidate outstanding reads. A new
load of the same offset receives a distinct ticket identity.

All aliases borrow the same bytes. An ordinary read overlays resident pages
on its VFS result. An ordinary write first updates the VFS, then copies the
accepted byte intervals into resident pages. This preserves unrelated dirty
bytes even across a page boundary. Truncation removes pages beyond EOF and
zeros the discarded suffix of a surviving page. Growth cannot reveal that
suffix. Only clean pages are evictable. The last writer must resolve all
dirty and published pages before release.

## Range durability

A sync covers one contiguous, page-aligned interval of resident dirty pages,
clipped to the file size. The handler rejects gaps, mixed clean and dirty
intervals and requests beyond the negotiated ceiling of at most 16 MiB.
It stages a stable image, checkpoints the ordinary delayed window (ADR-121)
and publishes the range in one COW transaction, even for an inode that
opts into in-place writes. The edit has an explicit block budget and at
most 64 local extent records. The delayed window and any space reclamation
are separate transactions. A clean or already published range needs only
the window checkpoint and the final device barrier.

Pre-publication failure leaves the pages dirty. Failure of the extra device
barrier after a successful transaction leaves the pages published so the
barrier can be retried. Lost windows or uncertain checkpoint publication
seal the handler for remount. The handler cannot recover an uncertain
session or release its views automatically.

## Integration limits

Rust borrows serialize these tests. A production kernel must revoke writable
translations and drain in-flight stores before ordinary I/O, eviction,
truncation and writeback. It must coordinate cache invalidation, pinning,
fault cancellation and failed-mount recovery across tasks. Native support
also requires routing every file mutation and sync through this protocol,
including aliases and namespace operations. This backend supplies no kernel
mappings and enables no shared mmap.

Run the focused checks from the workspace root with
`cargo test -p afsplus-vfs --features experimental-pager --test pager`.
The two-page crash fixture checks every full-write subset of each unflushed
tail and representative torn writes in the block-device model. It requires a
clean image and complete old or new contents after remount.
