//! DOS notification semantics of the adapter's bounded watch table.

use afsplus_aros::{ArosAdapter, ArosConfig, ArosError, LockAccess, OpenMode, WatchId};
use afsplus_block::MemoryBackend;
use afsplus_core::{mkfs, MkfsParams, MountOptions};
use afsplus_format::Timespec;
use afsplus_vfs::Vfs;

fn timestamp(seconds: i64) -> Timespec {
    Timespec {
        seconds,
        nanoseconds: 0,
    }
}

fn adapter(max_watches: usize) -> ArosAdapter<MemoryBackend> {
    let mut device = MemoryBackend::new(4096, 8192);
    mkfs(
        &mut device,
        &MkfsParams {
            uuid: [0xC8; 16],
            label: "Notify".into(),
            region_size: 4096,
            reclaim_caps: Default::default(),
            log_slots: 8,
            shared_extents: true,
            data_policy: false,
            name_policy: afsplus_core::NamePolicy::Insensitive,
            timestamp: timestamp(0),
        },
    )
    .unwrap();
    ArosAdapter::new(
        Vfs::mount(device, MountOptions::default()).unwrap(),
        ArosConfig {
            max_watches,
            ..ArosConfig::default()
        },
    )
}

fn drain(adapter: &mut ArosAdapter<MemoryBackend>) -> Vec<WatchId> {
    let mut ids = [0; 8];
    let count = adapter.drain_watches(&mut ids);
    ids[..count].to_vec()
}

#[test]
fn watches_fire_once_per_drain_for_names_directories_and_future_names() {
    let mut adapter = adapter(8);
    let drawer = adapter
        .create_directory(None, b"Prefs", timestamp(1))
        .unwrap();
    // 1: a file that does not exist yet, spelled in another case.
    let future = adapter.add_watch(Some(drawer), b"SETTINGS").unwrap();
    // 2: the directory itself, through its lock.
    let directory = adapter.add_watch(Some(drawer), b"").unwrap();
    // 3: an unrelated name that must stay silent.
    let silent = adapter.add_watch(None, b"elsewhere").unwrap();
    assert_eq!((future, directory, silent), (1, 2, 3));
    assert_eq!(drain(&mut adapter), Vec::<WatchId>::new());

    // Creation fires the name watch and the containing-directory watch.
    let file = adapter
        .open(Some(drawer), b"settings", OpenMode::NewFile, timestamp(2))
        .unwrap();
    assert_eq!(drain(&mut adapter), vec![1, 2]);
    // Writes coalesce and are reported when the handle closes, as DOS does.
    adapter.write(file, b"a", timestamp(3)).unwrap();
    adapter.write(file, b"b", timestamp(4)).unwrap();
    assert_eq!(drain(&mut adapter), Vec::<WatchId>::new());
    adapter.close(file).unwrap();
    assert_eq!(drain(&mut adapter), vec![1, 2]);
    assert_eq!(drain(&mut adapter), Vec::<WatchId>::new());

    // A read-only open and close changes nothing and fires nothing.
    let reader = adapter
        .open(Some(drawer), b"settings", OpenMode::OldFile, timestamp(5))
        .unwrap();
    adapter.close(reader).unwrap();
    assert_eq!(drain(&mut adapter), Vec::<WatchId>::new());

    // Metadata, rename away and delete each fire; many changes between two
    // drains are one event per watch.
    adapter
        .set_protection(Some(drawer), b"settings", 0x10, timestamp(6))
        .unwrap();
    adapter
        .rename(Some(drawer), b"settings", None, b"moved", timestamp(7))
        .unwrap();
    assert_eq!(drain(&mut adapter), vec![1, 2]);
    adapter.delete_object(None, b"moved", timestamp(8)).unwrap();
    // "moved" lives in the root: neither the old name nor Prefs changed.
    assert_eq!(drain(&mut adapter), Vec::<WatchId>::new());

    // A small drain buffer leaves the rest pending instead of losing it.
    adapter
        .make_soft_link(Some(drawer), b"settings", b"x", timestamp(9))
        .unwrap();
    let mut one = [0; 1];
    assert_eq!(adapter.drain_watches(&mut one), 1);
    assert_eq!(one, [1]);
    assert_eq!(drain(&mut adapter), vec![2]);

    // Removal discards a pending event; an unknown identifier is an error.
    adapter
        .delete_object(Some(drawer), b"settings", timestamp(10))
        .unwrap();
    adapter.remove_watch(future).unwrap();
    assert_eq!(drain(&mut adapter), vec![2]);
    assert_eq!(adapter.remove_watch(future), Err(ArosError::ObjectNotFound));

    // The silent watch never fired: events are matched, not broadcast.
    let file = adapter
        .open(None, b"elsewhere", OpenMode::NewFile, timestamp(11))
        .unwrap();
    adapter.close(file).unwrap();
    assert_eq!(drain(&mut adapter), vec![3]);
    adapter.free_lock(drawer).unwrap();
}

#[test]
fn watch_table_is_bounded() {
    let mut adapter = adapter(2);
    assert_eq!(adapter.add_watch(None, b"a").unwrap(), 1);
    assert_eq!(adapter.add_watch(None, b"b").unwrap(), 2);
    assert_eq!(adapter.add_watch(None, b"c"), Err(ArosError::NoFreeStore));
    adapter.remove_watch(1).unwrap();
    assert_eq!(adapter.add_watch(None, b"c").unwrap(), 3);
    let root = adapter.locate(None, b"", LockAccess::Shared).unwrap();
    adapter.remove_watch(2).unwrap();
    assert_eq!(
        adapter.add_watch(None, b"bad/name"),
        Err(ArosError::InvalidComponentName)
    );
    // Root watch: fires for entries created in the root.
    assert_eq!(adapter.add_watch(Some(root), b"").unwrap(), 4);
    adapter
        .create_directory(None, b"new", timestamp(1))
        .map(|lock| adapter.free_lock(lock).unwrap())
        .unwrap();
    let mut ids = [0; 4];
    assert_eq!(adapter.drain_watches(&mut ids), 1);
    assert_eq!(ids[0], 4);
}

#[test]
fn moved_drawer_keeps_its_locks_and_notifies_both_parents() {
    let mut fs = adapter(8);
    let from = fs.create_directory(None, b"From", timestamp(1)).unwrap();
    let to = fs.create_directory(None, b"To", timestamp(2)).unwrap();
    let held = fs
        .create_directory(Some(from), b"Project", timestamp(3))
        .unwrap();
    let other = fs
        .locate(Some(from), b"project", LockAccess::Shared)
        .unwrap();
    let old_parent = fs.add_watch(None, b"From").unwrap();
    let new_parent = fs.add_watch(None, b"To").unwrap();
    let old_name = fs.add_watch(Some(from), b"Project").unwrap();
    let new_name = fs.add_watch(Some(to), b"Renamed").unwrap();
    fs.rename(Some(from), b"PROJECT", Some(to), b"Renamed", timestamp(4))
        .unwrap();
    assert_eq!(drain(&mut fs), [old_parent, new_parent, old_name, new_name]);
    // NameFromLock duplicates, examines and walks up from the held lock.
    let copy = fs.locate(Some(held), b"", LockAccess::Shared).unwrap();
    for lock in [held, other, copy] {
        assert_eq!(fs.examine_lock(lock).unwrap().name, b"Renamed");
        let parent = fs.parent_lock(lock).unwrap().unwrap();
        assert!(fs.same_lock(Some(parent), Some(to)).unwrap());
        fs.free_lock(parent).unwrap();
    }
    let file = fs
        .open(Some(held), b"file", OpenMode::NewFile, timestamp(5))
        .unwrap();
    fs.close(file).unwrap();
    assert_eq!(drain(&mut fs), [new_name]);
}

#[test]
fn close_after_move_reports_the_new_entry_without_moving_another_hard_link() {
    let mut fs = adapter(8);
    let from = fs.create_directory(None, b"From", timestamp(1)).unwrap();
    let to = fs.create_directory(None, b"To", timestamp(2)).unwrap();
    let file = fs
        .open(Some(from), b"Draft", OpenMode::ReadWrite, timestamp(3))
        .unwrap();
    let held = fs.lock_from_file(file).unwrap();
    fs.make_hard_link(Some(from), b"Alias", held, timestamp(4))
        .unwrap();
    let alias = fs
        .open(Some(from), b"Alias", OpenMode::OldFile, timestamp(5))
        .unwrap();
    let old_parent = fs.add_watch(Some(from), b"").unwrap();
    let new_parent = fs.add_watch(Some(to), b"").unwrap();
    fs.rename(Some(from), b"draft", Some(to), b"Final", timestamp(6))
        .unwrap();
    assert_eq!(drain(&mut fs), [old_parent, new_parent]);
    assert_eq!(fs.examine_file(file).unwrap().name, b"Final");
    assert_eq!(fs.examine_lock(held).unwrap().name, b"Final");
    let parent = fs.parent_of_file(file).unwrap();
    assert!(fs.same_lock(Some(parent), Some(to)).unwrap());
    assert_eq!(fs.examine_file(alias).unwrap().name, b"Alias");
    let alias_parent = fs.parent_of_file(alias).unwrap();
    assert!(fs.same_lock(Some(alias_parent), Some(from)).unwrap());
    fs.write(file, b"new", timestamp(7)).unwrap();
    fs.close(file).unwrap();
    assert_eq!(drain(&mut fs), [new_parent]);
    fs.close(alias).unwrap();
    assert!(drain(&mut fs).is_empty());
}

#[test]
fn subtree_follows_directory_and_reports_relative_changes_or_rescan() {
    let mut fs = adapter(3);
    let src = fs.create_directory(None, b"src", timestamp(1)).unwrap();
    let lib = fs
        .create_directory(Some(src), b"lib", timestamp(2))
        .unwrap();
    let dst = fs.create_directory(None, b"dst", timestamp(3)).unwrap();
    let all = fs.add_subtree_watch(None, b"").unwrap();
    let from = fs.add_subtree_watch(None, b"SRC").unwrap();
    let to = fs.add_subtree_watch(Some(dst), b"").unwrap();
    assert_eq!(fs.add_watch(None, b"unused"), Err(ArosError::NoFreeStore));
    let f = fs
        .open(Some(lib), b"x", OpenMode::NewFile, timestamp(4))
        .unwrap();
    assert_eq!(drain(&mut fs), [all, from]);
    assert_eq!(fs.watch_relative(from).unwrap(), b"lib/x");
    assert_eq!(fs.watch_relative(all).unwrap(), b"src/lib/x");
    fs.write(f, b"data", timestamp(5)).unwrap();
    fs.close(f).unwrap();
    assert_eq!(drain(&mut fs), [all, from]);
    assert_eq!(fs.watch_relative(from).unwrap(), b"lib/x");
    fs.rename(Some(lib), b"X", Some(dst), b"y", timestamp(6))
        .unwrap();
    assert_eq!(drain(&mut fs), [all, from, to]);
    assert_eq!(fs.watch_relative(from).unwrap(), b"lib/x");
    assert_eq!(fs.watch_relative(to).unwrap(), b"y");
    assert_eq!(fs.watch_relative(all).unwrap(), b"");
    fs.rename(None, b"dst", None, b"moved", timestamp(7))
        .unwrap();
    assert_eq!(drain(&mut fs), [all, to]);
    assert_eq!(fs.watch_relative(to).unwrap(), b"");
    fs.delete_object(Some(dst), b"Y", timestamp(8)).unwrap();
    assert_eq!(drain(&mut fs), [all, to]);
    assert_eq!(fs.watch_relative(to).unwrap(), b"y");
    assert_eq!(fs.watch_relative(all).unwrap(), b"moved/y");
}

#[test]
fn subtree_overlong_path_forces_rescan_without_truncating() {
    let mut fs = adapter(1);
    let all = fs.add_subtree_watch(None, b"").unwrap();
    let mut base = None;
    for _ in 0..12 {
        base = Some(
            fs.create_directory(base, &[b'a'; 96], timestamp(1))
                .unwrap(),
        );
        assert_eq!(drain(&mut fs), [all]);
    }
    assert_eq!(fs.watch_relative(all).unwrap(), b"");
}

#[test]
fn deleted_tree_invalidates_once_and_does_not_follow_replacements() {
    let mut fs = adapter(2);
    assert_eq!(
        fs.add_subtree_watch(None, b"absent"),
        Err(ArosError::ObjectNotFound)
    );
    let file = fs
        .open(None, b"file", OpenMode::NewFile, timestamp(0))
        .unwrap();
    fs.close(file).unwrap();
    assert_eq!(
        fs.add_subtree_watch(None, b"file"),
        Err(ArosError::ObjectWrongType)
    );
    let root = fs.create_directory(None, b"project", timestamp(1)).unwrap();
    let watch = fs.add_subtree_watch(Some(root), b"").unwrap();
    fs.free_lock(root).unwrap();
    fs.delete_object(None, b"project", timestamp(2)).unwrap();
    assert_eq!(drain(&mut fs), [watch]);
    assert!(fs.watch_relative(watch).unwrap().is_empty());
    let replacement = fs.create_directory(None, b"project", timestamp(3)).unwrap();
    fs.create_directory(Some(replacement), b"src", timestamp(4))
        .unwrap();
    assert!(drain(&mut fs).is_empty());
}

#[test]
fn a_full_watch_table_survives_partial_drains_and_rearms_after_reads() {
    let count = ArosConfig::default().max_watches;
    let mut fs = adapter(count);
    let root = fs.locate(None, b"", LockAccess::Shared).unwrap();
    let ids: Vec<_> = (0..count)
        .map(|_| fs.add_watch(Some(root), b"").unwrap())
        .collect();
    let file = fs
        .open(None, b"saved", OpenMode::NewFile, timestamp(1))
        .unwrap();
    assert_eq!(fs.drain_watches(&mut []), 0);
    for id in ids.chunks(8) {
        assert_eq!(drain(&mut fs), id);
    }
    fs.rewind_directory(root).unwrap();
    assert_eq!(fs.examine_next(root).unwrap().name, b"saved");
    assert!(drain(&mut fs).is_empty());
    fs.write(file, b"data", timestamp(2)).unwrap();
    assert!(drain(&mut fs).is_empty());
    fs.close(file).unwrap();
    fs.remove_watch(ids[0]).unwrap();
    for id in ids[1..].chunks(8) {
        assert_eq!(drain(&mut fs), id);
    }
    assert!(drain(&mut fs).is_empty());
    fs.free_lock(root).unwrap();
}
