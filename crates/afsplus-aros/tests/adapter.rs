use afsplus_aros::{
    ArosAdapter, ArosConfig, ArosError, EntryType, LockAccess, NameEncoding, OpenMode, SeekMode,
};
use afsplus_block::MemoryBackend;
use afsplus_check::check_device;
use afsplus_core::{mkfs, MkfsParams, MountMode, MountOptions};
use afsplus_format::Timespec;
use afsplus_vfs::Vfs;

const BLOCK_SIZE: usize = 4096;

fn timestamp(seconds: i64) -> Timespec {
    Timespec {
        seconds,
        nanoseconds: 0,
    }
}

fn formatted() -> MemoryBackend {
    let mut device = MemoryBackend::new(BLOCK_SIZE, 8192);
    mkfs(
        &mut device,
        &MkfsParams {
            uuid: [0xA2; 16],
            label: "ArosAdapter".into(),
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
    device
}

#[test]
fn dos_semantics_cover_the_mountable_alpha_operation_slice() {
    let vfs = Vfs::mount(formatted(), MountOptions::default()).unwrap();
    let mut adapter = ArosAdapter::new(vfs, ArosConfig::default());

    let work = adapter
        .create_directory(None, b"work", timestamp(1))
        .unwrap();
    let draft = adapter
        .open(Some(work), b"draft", OpenMode::NewFile, timestamp(2))
        .unwrap();
    assert_eq!(adapter.write(draft, b"hello", timestamp(3)).unwrap(), 5);
    assert_eq!(adapter.seek(draft, 8192, SeekMode::Beginning).unwrap(), 5);
    assert_eq!(adapter.write(draft, b"tail", timestamp(4)).unwrap(), 4);
    assert_eq!(adapter.seek(draft, 0, SeekMode::Beginning).unwrap(), 8196);
    let mut visible_before_fsync = [0u8; 5];
    assert_eq!(adapter.read(draft, &mut visible_before_fsync).unwrap(), 5);
    assert_eq!(&visible_before_fsync, b"hello");
    adapter.fsync(draft).unwrap();
    assert_eq!(
        adapter
            .set_file_size(draft, 5, SeekMode::Beginning, timestamp(5))
            .unwrap(),
        5
    );
    let parent = adapter.parent_of_file(draft).unwrap();
    assert!(adapter.same_lock(Some(work), Some(parent)).unwrap());
    adapter.free_lock(parent).unwrap();
    // MODE_NEWFILE holds the object exclusively, so DupLockFromFH is refused
    // exactly as dos.library documents; a shared handle yields the lock.
    assert_eq!(adapter.lock_from_file(draft), Err(ArosError::ObjectInUse));
    adapter.close(draft).unwrap();
    let reopened = adapter
        .open(Some(work), b"draft", OpenMode::OldFile, timestamp(5))
        .unwrap();
    let draft_lock = adapter.lock_from_file(reopened).unwrap();
    assert_eq!(adapter.examine_lock(draft_lock).unwrap().name, b"draft");
    adapter.free_lock(draft_lock).unwrap();
    adapter.close(reopened).unwrap();

    adapter
        .rename(Some(work), b"draft", None, b"final", timestamp(6))
        .unwrap();
    let final_lock = adapter.locate(None, b"final", LockAccess::Shared).unwrap();
    adapter
        .make_hard_link(Some(work), b"linked", final_lock, timestamp(7))
        .unwrap();
    assert_eq!(
        adapter.delete_object(None, b"final", timestamp(8)),
        Err(ArosError::ObjectInUse)
    );
    adapter.free_lock(final_lock).unwrap();
    adapter.delete_object(None, b"final", timestamp(8)).unwrap();

    let linked = adapter
        .open(Some(work), b"linked", OpenMode::OldFile, timestamp(9))
        .unwrap();
    let mut contents = [0u8; 8];
    assert_eq!(adapter.read(linked, &mut contents).unwrap(), 5);
    assert_eq!(&contents[..5], b"hello");
    assert_eq!(adapter.file_size(linked).unwrap(), 5);
    adapter.close(linked).unwrap();

    let info = adapter.examine_lock(work).unwrap();
    assert_eq!(info.entry_type, EntryType::Directory);
    let entry = adapter.examine_next(work).unwrap();
    assert_eq!(entry.name, b"linked");
    assert_eq!(entry.entry_type, EntryType::File);
    assert_eq!(adapter.examine_next(work), Err(ArosError::NoMoreEntries));
    adapter.rewind_directory(work).unwrap();

    let disk = adapter.disk_info();
    assert!(!disk.write_protected);
    assert!(disk.in_use);
    assert_eq!(disk.bytes_per_block, BLOCK_SIZE as u32);
    adapter.flush().unwrap();
    adapter.free_lock(work).unwrap();

    let vfs = adapter.into_vfs().unwrap();
    let device = vfs.into_volume().into_device();
    let remounted = Vfs::mount(device, MountOptions::default()).unwrap();
    let mut adapter = ArosAdapter::new(remounted, ArosConfig::default());
    let work = adapter.locate(None, b"work", LockAccess::Shared).unwrap();
    let linked = adapter
        .open(Some(work), b"linked", OpenMode::OldFile, timestamp(10))
        .unwrap();
    let mut contents = [0u8; 5];
    assert_eq!(adapter.read(linked, &mut contents).unwrap(), 5);
    assert_eq!(&contents, b"hello");
    adapter.close(linked).unwrap();
    adapter.free_lock(work).unwrap();

    let mut device = adapter.into_vfs().unwrap().into_volume().into_device();
    let report = check_device(&mut device);
    assert!(report.is_clean(), "{:?}", report.errors);
}

/// Every spelling a listing returns must find its own file, whatever wrote it.
#[test]
fn a_latin1_mount_lists_every_name_and_finds_it_again() {
    let mut vfs = Vfs::mount(formatted(), MountOptions::default()).unwrap();
    let root = vfs.root_object();
    let cases: [(&str, &[u8]); 5] = [
        ("plain", b"plain"),
        ("\u{e9}t\u{e9}", b"\xe9t\xe9"),
        // The spelling of macOS: the accent is a character of its own.
        ("cafe\u{301}", b"caf\xe9"),
        ("\u{20ac}uro", "\u{20ac}uro".as_bytes()),
        // Its ISO-8859-1 bytes would read as a UTF-8 e-acute.
        ("\u{c3}\u{a9}", "\u{c3}\u{a9}".as_bytes()),
    ];
    for (stored, _) in cases {
        vfs.create_file(root, stored, timestamp(1)).unwrap();
    }
    let mut adapter = ArosAdapter::new(
        vfs,
        ArosConfig {
            name_encoding: NameEncoding::Latin1,
            ..ArosConfig::default()
        },
    );
    let lock = adapter.locate(None, b"", LockAccess::Shared).unwrap();
    let mut listed = Vec::new();
    while let Ok(info) = adapter.examine_next(lock) {
        listed.push((info.name, info.object_id));
    }
    assert_eq!(listed.len(), cases.len());
    for (stored, expected) in cases {
        let (_, object) = listed
            .iter()
            .find(|(name, _)| name == expected)
            .unwrap_or_else(|| panic!("{stored} not listed as {expected:x?}"));
        for spelling in [expected, stored.as_bytes()] {
            let found = adapter.locate(None, spelling, LockAccess::Shared).unwrap();
            assert_eq!(adapter.examine_lock(found).unwrap().object_id, *object);
            adapter.free_lock(found).unwrap();
        }
    }
    adapter.free_lock(lock).unwrap();
}

#[test]
fn latin1_names_round_trip_and_lock_conflicts_are_explicit() {
    let vfs = Vfs::mount(formatted(), MountOptions::default()).unwrap();
    let mut adapter = ArosAdapter::new(
        vfs,
        ArosConfig {
            name_encoding: NameEncoding::Latin1,
            ..ArosConfig::default()
        },
    );
    let file = adapter
        .open(None, b"caf\xe9", OpenMode::NewFile, timestamp(1))
        .unwrap();
    adapter.close(file).unwrap();
    let folded = adapter
        .locate(None, b"CAF\xc9", LockAccess::Shared)
        .unwrap();
    adapter.free_lock(folded).unwrap();
    // MODE_NEWFILE follows DOS semantics and truncates an existing folded
    // match; it must not create a second directory entry.
    let reopened = adapter
        .open(None, b"CAF\xc9", OpenMode::NewFile, timestamp(1))
        .unwrap();
    adapter.close(reopened).unwrap();
    let shared = adapter
        .locate(None, b"caf\xe9", LockAccess::Shared)
        .unwrap();
    assert_eq!(
        adapter.locate(None, b"caf\xe9", LockAccess::Exclusive),
        Err(ArosError::ObjectInUse)
    );
    adapter.free_lock(shared).unwrap();
    let exclusive = adapter
        .locate(None, b"caf\xe9", LockAccess::Exclusive)
        .unwrap();
    adapter.free_lock(exclusive).unwrap();

    let root = adapter.locate(None, b"", LockAccess::Shared).unwrap();
    assert_eq!(adapter.examine_next(root).unwrap().name, b"caf\xe9");
    adapter.free_lock(root).unwrap();

    let directory = adapter
        .create_directory(None, b"directory", timestamp(2))
        .unwrap();
    let child = adapter
        .create_directory(Some(directory), b"child", timestamp(3))
        .unwrap();
    adapter.free_lock(directory).unwrap();
    let exclusive_parent = adapter
        .parent_lock_with_access(child, LockAccess::Exclusive)
        .unwrap()
        .unwrap();
    assert_eq!(
        adapter.locate(None, b"directory", LockAccess::Shared),
        Err(ArosError::ObjectInUse)
    );
    adapter.free_lock(exclusive_parent).unwrap();
    adapter.free_lock(child).unwrap();
}

#[test]
fn read_only_mount_and_invalid_offsets_map_to_dos_errors() {
    let vfs = Vfs::mount(
        formatted(),
        MountOptions {
            mode: MountMode::ReadOnly,
            ..Default::default()
        },
    )
    .unwrap();
    let mut adapter = ArosAdapter::new(vfs, ArosConfig::default());
    assert_eq!(
        adapter.open(None, b"new", OpenMode::NewFile, timestamp(1)),
        Err(ArosError::DiskWriteProtected)
    );
    assert!(adapter.disk_info().write_protected);
    assert_eq!(
        adapter.set_owner(None, b"", 501, 20, timestamp(2)),
        Err(ArosError::DiskWriteProtected)
    );

    let writable = Vfs::mount(formatted(), MountOptions::default()).unwrap();
    let mut adapter = ArosAdapter::new(writable, ArosConfig::default());
    let file = adapter
        .open(None, b"file", OpenMode::NewFile, timestamp(1))
        .unwrap();
    assert_eq!(
        adapter.seek(file, -1, SeekMode::Beginning),
        Err(ArosError::SeekError)
    );
    assert_eq!(
        adapter.locate(None, b"bad/name", LockAccess::Shared),
        Err(ArosError::InvalidComponentName)
    );
    assert_eq!(ArosError::NoMoreEntries.io_error(), 232);
}

/// The parent cache is pruned to what live locks reach: a lock held deep in
/// the tree still names every ancestor after hundreds of other objects were
/// locked, freed and deleted around it.
#[test]
fn a_held_lock_names_its_ancestors_after_the_parent_cache_is_pruned() {
    let vfs = Vfs::mount(formatted(), MountOptions::default()).unwrap();
    let mut adapter = ArosAdapter::new(vfs, ArosConfig::default());
    let a = adapter.create_directory(None, b"a", timestamp(1)).unwrap();
    let b = adapter
        .create_directory(Some(a), b"b", timestamp(1))
        .unwrap();
    let c = adapter
        .create_directory(Some(b), b"c", timestamp(1))
        .unwrap();
    adapter.free_lock(a).unwrap();
    adapter.free_lock(b).unwrap();

    for index in 0..300u32 {
        let name = format!("n{index}").into_bytes();
        let file = adapter
            .open(None, &name, OpenMode::NewFile, timestamp(2))
            .unwrap();
        adapter.close(file).unwrap();
        let lock = adapter.locate(None, &name, LockAccess::Shared).unwrap();
        adapter.free_lock(lock).unwrap();
        adapter.delete_object(None, &name, timestamp(3)).unwrap();
    }

    let mut names = Vec::new();
    let mut current = c;
    while let Some(parent) = adapter.parent_lock(current).unwrap() {
        names.push(adapter.examine_lock(parent).unwrap().name);
        adapter.free_lock(current).unwrap();
        current = parent;
    }
    adapter.free_lock(current).unwrap();
    assert_eq!(names, [b"b".to_vec(), b"a".to_vec(), b"AFS+".to_vec()]);
}

#[test]
fn examine_reports_the_stored_spelling_on_a_case_insensitive_volume() {
    let vfs = Vfs::mount(formatted(), MountOptions::default()).unwrap();
    let mut adapter = ArosAdapter::new(vfs, ArosConfig::default());

    let file = adapter
        .open(None, b"CaseTest", OpenMode::NewFile, timestamp(1))
        .unwrap();
    adapter.close(file).unwrap();

    let lock = adapter
        .locate(None, b"CASETEST", LockAccess::Shared)
        .unwrap();
    assert_eq!(adapter.examine_lock(lock).unwrap().name, b"CaseTest");
    adapter.free_lock(lock).unwrap();

    let reopened = adapter
        .open(None, b"casetest", OpenMode::OldFile, timestamp(2))
        .unwrap();
    assert_eq!(adapter.examine_file(reopened).unwrap().name, b"CaseTest");
    let from_file = adapter.lock_from_file(reopened).unwrap();
    assert_eq!(adapter.examine_lock(from_file).unwrap().name, b"CaseTest");
    adapter.free_lock(from_file).unwrap();
    adapter.close(reopened).unwrap();

    let dir = adapter
        .create_directory(None, b"Work", timestamp(3))
        .unwrap();
    adapter.free_lock(dir).unwrap();
    let inner_lock = adapter.locate(None, b"work", LockAccess::Shared).unwrap();
    let inner = adapter
        .open(Some(inner_lock), b"Draft", OpenMode::NewFile, timestamp(4))
        .unwrap();
    adapter.close(inner).unwrap();
    let draft = adapter
        .locate(Some(inner_lock), b"DRAFT", LockAccess::Shared)
        .unwrap();
    assert_eq!(adapter.examine_lock(draft).unwrap().name, b"Draft");
    let parent = adapter.parent_lock(draft).unwrap().unwrap();
    assert_eq!(adapter.examine_lock(parent).unwrap().name, b"Work");
}

#[test]
fn locate_path_keeps_the_stored_spelling_at_every_step() {
    let vfs = Vfs::mount(formatted(), MountOptions::default()).unwrap();
    let mut adapter = ArosAdapter::new(vfs, ArosConfig::default());
    let dir = adapter
        .create_directory(None, b"FSQual", timestamp(1))
        .unwrap();
    adapter.free_lock(dir).unwrap();
    let file = adapter
        .open(None, b"FSQual/CaseTest", OpenMode::NewFile, timestamp(2))
        .unwrap_or_else(|_| {
            let d = adapter.locate(None, b"fsqual", LockAccess::Shared).unwrap();
            let f = adapter
                .open(Some(d), b"CaseTest", OpenMode::NewFile, timestamp(2))
                .unwrap();
            adapter.free_lock(d).unwrap();
            f
        });
    adapter.close(file).unwrap();
    let lock = adapter
        .locate_path(None, b"AFSQ:fsqual/CASETEST", LockAccess::Shared)
        .unwrap();
    assert_eq!(adapter.examine_lock(lock).unwrap().name, b"CaseTest");
    let parent = adapter.parent_lock(lock).unwrap().unwrap();
    assert_eq!(adapter.examine_lock(parent).unwrap().name, b"FSQual");
}

#[test]
fn owner_metadata_is_persistent_and_visible_through_dos_examine() {
    let vfs = Vfs::mount(formatted(), MountOptions::default()).unwrap();
    let mut adapter = ArosAdapter::new(vfs, ArosConfig::default());
    let file = adapter
        .open(None, b"owned", OpenMode::NewFile, timestamp(1))
        .unwrap();
    adapter.close(file).unwrap();
    adapter
        .set_owner(None, b"owned", 501, 70000, timestamp(2))
        .unwrap();
    let lock = adapter.locate(None, b"owned", LockAccess::Shared).unwrap();
    let info = adapter.examine_lock(lock).unwrap();
    assert_eq!((info.owner_uid, info.owner_gid), (501, 70000));
    adapter
        .set_owner(Some(lock), b"", 0, 20, timestamp(3))
        .unwrap();
    let info = adapter.examine_lock(lock).unwrap();
    assert_eq!((info.owner_uid, info.owner_gid), (0, 20));
    adapter.free_lock(lock).unwrap();
    adapter.flush().unwrap();
    let device = adapter.into_vfs().unwrap().into_volume().into_device();
    let vfs = Vfs::mount(device, MountOptions::default()).unwrap();
    let mut adapter = ArosAdapter::new(vfs, ArosConfig::default());
    let lock = adapter.locate(None, b"owned", LockAccess::Shared).unwrap();
    let info = adapter.examine_lock(lock).unwrap();
    assert_eq!((info.owner_uid, info.owner_gid), (0, 20));
}

#[test]
fn a_delete_by_another_program_does_not_end_a_walk() {
    // The walk starts on a drawer the window changed, and on a committed one.
    for synced in [false, true] {
        let mut vfs = Vfs::mount(formatted(), MountOptions::default()).unwrap();
        vfs.set_durability(afsplus_vfs::Durability::DELAYED)
            .unwrap();
        let mut adapter = ArosAdapter::new(vfs, ArosConfig::default());
        let drawer = adapter
            .create_directory(None, b"drawer", timestamp(1))
            .unwrap();
        for name in [&b"a"[..], b"b", b"c"] {
            let file = adapter
                .open(Some(drawer), name, OpenMode::NewFile, timestamp(1))
                .unwrap();
            adapter.write(file, name, timestamp(1)).unwrap();
            adapter.close(file).unwrap();
        }
        if synced {
            adapter.flush().unwrap();
        }
        assert_eq!(adapter.examine_next(drawer).unwrap().name, b"a");
        adapter
            .delete_object(Some(drawer), b"b", timestamp(2))
            .unwrap();
        assert_eq!(adapter.examine_next(drawer).unwrap().name, b"c");
        assert_eq!(adapter.examine_next(drawer), Err(ArosError::NoMoreEntries));
    }
}
