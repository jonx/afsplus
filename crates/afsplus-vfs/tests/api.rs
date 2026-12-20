use afsplus_block::{MemoryBackend, TraceBackend, TraceEvent};
use afsplus_check::check_device;
use afsplus_core::{mkfs, mount, MkfsParams, MountMode, MountOptions};
use afsplus_format::ident::{Identification, RO_COMPAT_ORPHAN_DIRECTORY};
use afsplus_format::{Timespec, OBJECT_ROOT};
use afsplus_vfs::{AccessMode, Capabilities, NodeKind, Vfs, VfsError};

const BS: usize = 4096;

fn ts(seconds: i64) -> Timespec {
    Timespec {
        seconds,
        nanoseconds: 0,
    }
}

fn formatted() -> MemoryBackend {
    formatted_with_shared_extents(true)
}

fn formatted_with_shared_extents(shared_extents: bool) -> MemoryBackend {
    formatted_with_options(shared_extents, 8)
}

fn formatted_with_options(shared_extents: bool, log_slots: u16) -> MemoryBackend {
    let mut dev = MemoryBackend::new(BS, 8192);
    mkfs(
        &mut dev,
        &MkfsParams {
            uuid: [94u8; 16],
            label: "VfsApi".into(),
            region_size: 4096,
            reclaim_caps: Default::default(),
            log_slots,
            shared_extents,
            data_policy: false,
            name_policy: afsplus_core::NamePolicy::Sensitive,
            timestamp: ts(0),
        },
    )
    .unwrap();
    dev
}

#[test]
fn logged_data_fsync_is_visible_before_checkpoint_and_recovers_on_remount() {
    let base = {
        let mut volume = mount(formatted()).unwrap();
        volume
            .create_file_in_root("database", b"old", ts(1))
            .unwrap();
        volume.into_device()
    };
    let mut vfs = Vfs::mount(TraceBackend::new(base), MountOptions::default()).unwrap();
    assert!(vfs.capabilities().contains(Capabilities::LOGGED_DATA_FSYNC));
    let object = vfs.lookup(OBJECT_ROOT, "database").unwrap();
    let handle = vfs.open_file(object, AccessMode::ReadWrite).unwrap();

    vfs.write(handle, 0, b"new durable bytes", ts(2)).unwrap();
    assert_eq!(vfs.stat(object).unwrap().size, 17);
    let mut visible = [0u8; 17];
    assert_eq!(vfs.read(handle, 0, &mut visible).unwrap(), visible.len());
    assert_eq!(&visible, b"new durable bytes");
    vfs.fsync(handle).unwrap();

    let traced = vfs.into_volume().into_device();
    assert_eq!(traced.stats().flushes, 2, "data and record barriers");
    assert!(
        traced
            .events()
            .iter()
            .all(|event| !matches!(event, TraceEvent::Write { lba: 1 | 2 })),
        "fsync must not publish a checkpoint"
    );

    let mut recovered = Vfs::mount(traced.into_inner(), MountOptions::default()).unwrap();
    let object = recovered.lookup(OBJECT_ROOT, "database").unwrap();
    let handle = recovered.open_file(object, AccessMode::ReadOnly).unwrap();
    let mut durable = [0u8; 17];
    assert_eq!(recovered.read(handle, 0, &mut durable).unwrap(), 17);
    assert_eq!(&durable, b"new durable bytes");
    let mut device = recovered.into_volume().into_device();
    let report = check_device(&mut device);
    assert!(report.is_clean(), "{:?}", report.errors);
}

#[test]
fn volumes_without_the_data_log_capability_keep_checkpoint_fsync_semantics() {
    let base = {
        let mut volume = mount(formatted_with_options(true, 0)).unwrap();
        volume.create_file_in_root("legacy", b"old", ts(1)).unwrap();
        volume.into_device()
    };
    let mut vfs = Vfs::mount(TraceBackend::new(base), MountOptions::default()).unwrap();
    assert!(!vfs.capabilities().contains(Capabilities::LOGGED_DATA_FSYNC));
    let object = vfs.lookup(OBJECT_ROOT, "legacy").unwrap();
    let handle = vfs.open_file(object, AccessMode::ReadWrite).unwrap();
    vfs.write(handle, 0, b"checkpoint", ts(2)).unwrap();
    vfs.fsync(handle).unwrap();
    assert_eq!(vfs.stat(object).unwrap().size, 10);
    let traced = vfs.into_volume().into_device();
    assert!(traced
        .events()
        .iter()
        .any(|event| matches!(event, TraceEvent::Write { lba: 1 | 2 })));
}

#[test]
fn full_intent_log_falls_back_to_a_checkpoint_without_exposing_a_limit() {
    let base = {
        let mut volume = mount(formatted()).unwrap();
        volume.create_file_in_root("counter", &[0], ts(1)).unwrap();
        volume.into_device()
    };
    let mut vfs = Vfs::mount(TraceBackend::new(base), MountOptions::default()).unwrap();
    let object = vfs.lookup(OBJECT_ROOT, "counter").unwrap();
    let handle = vfs.open_file(object, AccessMode::ReadWrite).unwrap();

    for value in 1u8..=9 {
        vfs.write(handle, 0, &[value], ts(i64::from(value) + 1))
            .unwrap();
        vfs.fsync(handle).unwrap();
    }
    let mut current = [0u8; 1];
    assert_eq!(vfs.read(handle, 0, &mut current).unwrap(), 1);
    assert_eq!(current, [9]);

    let traced = vfs.into_volume().into_device();
    assert!(traced
        .events()
        .iter()
        .any(|event| matches!(event, TraceEvent::Write { lba: 1 | 2 })));
    let mut recovered = Vfs::mount(traced.into_inner(), MountOptions::default()).unwrap();
    let object = recovered.lookup(OBJECT_ROOT, "counter").unwrap();
    let handle = recovered.open_file(object, AccessMode::ReadOnly).unwrap();
    assert_eq!(recovered.read(handle, 0, &mut current).unwrap(), 1);
    assert_eq!(current, [9]);
}

#[test]
fn clone_capabilities_are_volume_gated_and_filesystem_neutral() {
    let mut vfs = Vfs::mount(formatted(), MountOptions::default()).unwrap();
    let capabilities = vfs.capabilities();
    assert!(capabilities.contains(Capabilities::CLONE_FILE));
    assert!(capabilities.contains(Capabilities::CLONE_RANGE));

    let source = vfs.create_file(OBJECT_ROOT, "source", ts(1)).unwrap();
    let source_handle = vfs.open_file(source, AccessMode::ReadWrite).unwrap();
    let source_bytes = vec![0x37u8; 2 * BS];
    vfs.write(source_handle, 0, &source_bytes, ts(2)).unwrap();
    let clone = vfs.clone_file(source, OBJECT_ROOT, "clone", ts(3)).unwrap();
    let clone_handle = vfs.open_file(clone, AccessMode::ReadWrite).unwrap();
    let replacement = vec![0x81u8; BS];
    let replacement_file = vfs.create_file(OBJECT_ROOT, "replacement", ts(4)).unwrap();
    let replacement_handle = vfs
        .open_file(replacement_file, AccessMode::ReadWrite)
        .unwrap();
    vfs.write(replacement_handle, 0, &replacement, ts(5))
        .unwrap();
    vfs.clone_range(
        replacement_handle,
        0,
        clone_handle,
        BS as u64,
        BS as u64,
        ts(6),
    )
    .unwrap();

    let mut clone_bytes = vec![0u8; 2 * BS];
    assert_eq!(
        vfs.read(clone_handle, 0, &mut clone_bytes).unwrap(),
        clone_bytes.len()
    );
    let mut expected = source_bytes.clone();
    expected[BS..].copy_from_slice(&replacement);
    assert_eq!(clone_bytes, expected);
    let mut original = vec![0u8; 2 * BS];
    vfs.read(source_handle, 0, &mut original).unwrap();
    assert_eq!(
        original, source_bytes,
        "range clone must not modify its source"
    );

    let mut dev = vfs.into_volume().into_device();
    let report = check_device(&mut dev);
    assert!(report.is_clean(), "{:?}", report.errors);

    let mut unsupported = Vfs::mount(
        formatted_with_shared_extents(false),
        MountOptions::default(),
    )
    .unwrap();
    assert!(!unsupported
        .capabilities()
        .contains(Capabilities::CLONE_FILE));
    assert!(!unsupported
        .capabilities()
        .contains(Capabilities::CLONE_RANGE));
    let plain = unsupported
        .create_file(OBJECT_ROOT, "plain", ts(1))
        .unwrap();
    assert!(matches!(
        unsupported.clone_file(plain, OBJECT_ROOT, "copy", ts(2)),
        Err(VfsError::NotSupported)
    ));
}

#[test]
fn handle_api_covers_the_mountable_alpha_operation_slice() {
    let mut vfs = Vfs::mount(formatted(), MountOptions::default()).unwrap();
    assert!(vfs.capabilities().contains(Capabilities::IO_64BIT));
    assert!(vfs.capabilities().contains(Capabilities::PAGED_DIRECTORIES));
    let stats = vfs.statfs();
    assert_eq!(stats.block_size, BS as u32);
    assert_eq!(stats.total_blocks, 8192);
    assert_eq!(stats.emergency_headroom_blocks, 64);
    assert_eq!(stats.free_blocks - stats.available_blocks, 64);
    assert!(stats.case_sensitive);
    assert_eq!(stats.unicode_version, [16, 0, 0]);

    let directory = vfs.create_directory(OBJECT_ROOT, "work", ts(1)).unwrap();
    let object = vfs.create_file(directory, "draft", ts(2)).unwrap();
    let handle = vfs.open_file(object, AccessMode::ReadWrite).unwrap();
    assert_eq!(vfs.write(handle, 0, b"hello", ts(3)).unwrap(), 5);
    assert_eq!(vfs.write(handle, 8193, b"tail", ts(4)).unwrap(), 4);

    let mut head = [0u8; 5];
    assert_eq!(vfs.read(handle, 0, &mut head).unwrap(), 5);
    assert_eq!(&head, b"hello");
    let mut sparse = [0xAA; 8];
    assert_eq!(vfs.read(handle, 8189, &mut sparse).unwrap(), 8);
    assert_eq!(&sparse[..4], &[0; 4]);
    assert_eq!(&sparse[4..], b"tail");
    vfs.fsync(handle).unwrap();
    vfs.truncate(handle, 5, ts(5)).unwrap();
    vfs.close(handle).unwrap();
    assert!(matches!(
        vfs.read(handle, 0, &mut head),
        Err(VfsError::Stale)
    ));

    vfs.rename(directory, "draft", OBJECT_ROOT, "final", false, ts(6))
        .unwrap();
    assert_eq!(vfs.lookup(OBJECT_ROOT, "final").unwrap(), object);
    assert_eq!(vfs.stat(object).unwrap().kind, NodeKind::File);

    let root = vfs.open_directory(OBJECT_ROOT).unwrap();
    let page = vfs.read_directory(root, 0, 1).unwrap();
    assert_eq!(page.entries.len(), 1);
    assert!(!page.eof);
    let tail = vfs.read_directory(root, page.next_cookie, 16).unwrap();
    assert_eq!(tail.entries.len(), 1);
    assert!(tail.eof);
    vfs.close(root).unwrap();

    vfs.link_file(object, directory, "linked", ts(7)).unwrap();
    vfs.unlink_file(OBJECT_ROOT, "final", ts(8)).unwrap();
    assert_eq!(vfs.lookup(directory, "linked").unwrap(), object);
    vfs.sync_filesystem().unwrap();

    let mut dev = vfs.into_volume().into_device();
    let report = check_device(&mut dev);
    assert!(report.is_clean(), "{:?}", report.errors);
}

#[test]
fn near_full_fragmented_unlink_uses_bounded_orphan_progress() {
    const REGIONS: u64 = 160;
    const REGION_BLOCKS: u32 = 16;
    let mut dev = MemoryBackend::new(BS, REGIONS * u64::from(REGION_BLOCKS));
    mkfs(
        &mut dev,
        &MkfsParams {
            uuid: [0x51; 16],
            label: "VfsHeadroom".into(),
            region_size: REGION_BLOCKS,
            reclaim_caps: Default::default(),
            log_slots: 0,
            shared_extents: true,
            data_policy: false,
            name_policy: afsplus_core::NamePolicy::Sensitive,
            timestamp: ts(0),
        },
    )
    .unwrap();
    let mut volume = mount(dev).unwrap();
    volume.set_reclaim_batch_blocks(1);
    for index in 0..180 {
        volume
            .create_file_in_root(&format!("namespace-{index:03}"), b"", ts(1))
            .unwrap();
    }
    let object = volume
        .create_file_in_root("fragmented", b"", ts(1))
        .unwrap();
    let available = volume.available_blocks();
    volume
        .preallocate_file(object, 0, (available - 16) * BS as u64, ts(2))
        .unwrap();
    assert!(volume.free_blocks() >= volume.emergency_headroom_blocks());

    let before_unlink = volume.generation();
    let mut vfs = Vfs::new(volume);
    vfs.set_orphan_cleanup_extent_budget(8);
    vfs.unlink_file(OBJECT_ROOT, "fragmented", ts(3)).unwrap();
    assert!(matches!(
        vfs.lookup(OBJECT_ROOT, "fragmented"),
        Err(VfsError::NotFound)
    ));
    assert_eq!(vfs.pending_orphans().unwrap(), 1);

    let volume = vfs.into_volume();
    // An unlink is no longer two commits. It now drives bounded orphan cleanup
    // and bounded reclaim in the same call, because without that the space of
    // a deleted file never came back at all and a volume filled up for good.
    // What this test exists to pin is the BOUND, and the bound still holds:
    // the retired-block assertion below is unchanged, and the commit count is
    // a small fixed number rather than a function of the file's size. That is
    // the whole difference between bounded and unbounded here.
    let unlink_commits = volume.generation() - before_unlink;
    assert!(
        (2..=9).contains(&unlink_commits),
        "an unlink and its maintenance must stay a small fixed number of commits, not {unlink_commits}"
    );
    let unlink_stats = volume.last_commit_stats().unwrap();
    assert!(unlink_stats.alloc.blocks_retired < 32);

    let mut vfs = Vfs::new(volume);
    vfs.set_orphan_cleanup_extent_budget(8);
    let mut cleanup_calls = 0;
    while vfs.pending_orphans().unwrap() != 0 {
        vfs.resume_one_orphan(ts(4 + cleanup_calls)).unwrap();
        cleanup_calls += 1;
        assert!(cleanup_calls < 64, "orphan cleanup did not converge");
    }
    assert!(
        cleanup_calls > 1,
        "fragmented cleanup was not actually batched"
    );

    let mut dev = vfs.into_volume().into_device();
    let report = check_device(&mut dev);
    assert!(report.is_clean(), "{:?}", report.errors);
}

#[test]
fn open_unlinked_file_keeps_identity_until_the_last_handle_closes() {
    let mut vfs = Vfs::mount(formatted(), MountOptions::default()).unwrap();
    assert!(vfs.capabilities().contains(Capabilities::OPEN_UNLINKED));
    let object = vfs.create_file(OBJECT_ROOT, "live", ts(1)).unwrap();
    let writer = vfs.open_file(object, AccessMode::ReadWrite).unwrap();
    let reader = vfs.open_file(object, AccessMode::ReadOnly).unwrap();
    vfs.write(writer, 0, b"before", ts(2)).unwrap();
    vfs.fsync(writer).unwrap();

    vfs.unlink_file(OBJECT_ROOT, "live", ts(3)).unwrap();
    assert!(matches!(
        vfs.lookup(OBJECT_ROOT, "live"),
        Err(VfsError::NotFound)
    ));
    assert!(matches!(vfs.stat(object), Err(VfsError::NotFound)));
    assert!(matches!(
        vfs.open_file(object, AccessMode::ReadOnly),
        Err(VfsError::NotFound)
    ));

    let replacement = vfs.create_file(OBJECT_ROOT, "live", ts(4)).unwrap();
    assert_ne!(replacement, object);
    vfs.write(writer, 0, b"after!", ts(5)).unwrap();
    vfs.fsync(writer).unwrap();
    let mut content = [0u8; 6];
    assert_eq!(vfs.read(reader, 0, &mut content).unwrap(), content.len());
    assert_eq!(&content, b"after!");
    vfs.truncate(writer, 3, ts(6)).unwrap();
    vfs.close(writer).unwrap();
    content.fill(0);
    assert_eq!(vfs.read(reader, 0, &mut content).unwrap(), 3);
    assert_eq!(&content[..3], b"aft");

    vfs.close(reader).unwrap();
    assert_eq!(vfs.lookup(OBJECT_ROOT, "live").unwrap(), replacement);
    let mut volume = vfs.into_volume();
    assert!(volume.visible_metadata(object).unwrap().is_none());

    let mut dev = volume.into_device();
    let report = check_device(&mut dev);
    assert!(report.is_clean(), "{:?}", report.errors);
    let mut remounted = Vfs::mount(dev, MountOptions::default()).unwrap();
    assert_eq!(remounted.lookup(OBJECT_ROOT, "live").unwrap(), replacement);
    assert!(matches!(remounted.stat(object), Err(VfsError::NotFound)));
}

#[test]
fn atomic_replace_preserves_an_open_target_without_exposing_it() {
    let mut vfs = Vfs::mount(formatted(), MountOptions::default()).unwrap();
    let target = vfs.create_file(OBJECT_ROOT, "target", ts(1)).unwrap();
    let target_handle = vfs.open_file(target, AccessMode::ReadWrite).unwrap();
    vfs.write(target_handle, 0, b"old target", ts(2)).unwrap();
    vfs.fsync(target_handle).unwrap();
    let source = vfs.create_file(OBJECT_ROOT, "incoming", ts(3)).unwrap();
    let source_handle = vfs.open_file(source, AccessMode::ReadWrite).unwrap();
    vfs.write(source_handle, 0, b"new source", ts(4)).unwrap();
    vfs.fsync(source_handle).unwrap();
    vfs.close(source_handle).unwrap();

    vfs.rename(OBJECT_ROOT, "incoming", OBJECT_ROOT, "target", true, ts(5))
        .unwrap();
    assert_eq!(vfs.lookup(OBJECT_ROOT, "target").unwrap(), source);
    assert!(matches!(
        vfs.lookup(OBJECT_ROOT, "incoming"),
        Err(VfsError::NotFound)
    ));
    assert!(matches!(vfs.stat(target), Err(VfsError::NotFound)));
    let mut old = [0u8; 10];
    assert_eq!(vfs.read(target_handle, 0, &mut old).unwrap(), old.len());
    assert_eq!(&old, b"old target");
    vfs.write(target_handle, 0, b"still old!", ts(6)).unwrap();
    vfs.fsync(target_handle).unwrap();
    vfs.close(target_handle).unwrap();

    let mut dev = vfs.into_volume().into_device();
    let report = check_device(&mut dev);
    assert!(report.is_clean(), "{:?}", report.errors);
    let mut remounted = Vfs::mount(dev, MountOptions::default()).unwrap();
    assert_eq!(remounted.lookup(OBJECT_ROOT, "target").unwrap(), source);
    assert!(matches!(remounted.stat(target), Err(VfsError::NotFound)));
}

#[test]
fn hard_links_only_enter_orphan_state_on_the_final_open_unlink() {
    let mut vfs = Vfs::mount(formatted(), MountOptions::default()).unwrap();
    let object = vfs.create_file(OBJECT_ROOT, "first", ts(1)).unwrap();
    let handle = vfs.open_file(object, AccessMode::ReadWrite).unwrap();
    vfs.write(handle, 0, b"linked", ts(2)).unwrap();
    vfs.fsync(handle).unwrap();
    vfs.link_file(object, OBJECT_ROOT, "second", ts(3)).unwrap();

    vfs.unlink_file(OBJECT_ROOT, "first", ts(4)).unwrap();
    assert_eq!(vfs.lookup(OBJECT_ROOT, "second").unwrap(), object);
    assert_eq!(vfs.pending_orphans().unwrap(), 0);
    vfs.unlink_file(OBJECT_ROOT, "second", ts(5)).unwrap();
    assert_eq!(vfs.pending_orphans().unwrap(), 1);
    let mut content = [0u8; 6];
    assert_eq!(vfs.read(handle, 0, &mut content).unwrap(), 6);
    assert_eq!(&content, b"linked");
    vfs.close(handle).unwrap();
    assert_eq!(vfs.pending_orphans().unwrap(), 0);

    let mut dev = vfs.into_volume().into_device();
    let report = check_device(&mut dev);
    assert!(report.is_clean(), "{:?}", report.errors);
}

#[test]
fn legacy_volume_without_orphan_feature_keeps_immediate_delete_contract() {
    let mut dev = formatted();
    let mut ident = Identification::decode(&dev.peek(0)).unwrap();
    ident.features.ro_compat &= !RO_COMPAT_ORPHAN_DIRECTORY;
    dev.apply_raw(0, &ident.encode(BS).unwrap());
    let mut vfs = Vfs::mount(dev, MountOptions::default()).unwrap();
    assert!(!vfs.capabilities().contains(Capabilities::OPEN_UNLINKED));
    let object = vfs.create_file(OBJECT_ROOT, "legacy", ts(1)).unwrap();
    let handle = vfs.open_file(object, AccessMode::ReadOnly).unwrap();
    vfs.unlink_file(OBJECT_ROOT, "legacy", ts(2)).unwrap();
    let mut byte = [0u8; 1];
    assert!(matches!(
        vfs.read(handle, 0, &mut byte),
        Err(VfsError::NotFound)
    ));
}

#[test]
fn no_changes_vfs_remains_readable_and_issues_no_writes_or_flushes() {
    let dev = {
        let mut volume = mount(formatted()).unwrap();
        volume
            .create_file_in_root("existing", b"content", ts(1))
            .unwrap();
        volume.into_device()
    };
    let traced = TraceBackend::new(dev);
    let mut vfs = Vfs::mount(
        traced,
        MountOptions {
            mode: MountMode::NoChanges,
            ..Default::default()
        },
    )
    .unwrap();
    let object = vfs.lookup(OBJECT_ROOT, "existing").unwrap();
    assert!(matches!(
        vfs.open_file(object, AccessMode::ReadWrite),
        Err(VfsError::ReadOnly)
    ));
    let handle = vfs.open_file(object, AccessMode::ReadOnly).unwrap();
    let mut data = [0u8; 7];
    assert_eq!(vfs.read(handle, 0, &mut data).unwrap(), data.len());
    assert_eq!(&data, b"content");
    vfs.fsync(handle).unwrap();
    vfs.close(handle).unwrap();
    vfs.sync_filesystem().unwrap();

    let traced = vfs.into_volume().into_device();
    assert_eq!(traced.stats().writes, 0);
    assert_eq!(traced.stats().flushes, 0);
}

#[test]
fn persistent_data_policy_is_exposed_and_survives_remount() {
    let mut dev = MemoryBackend::new(BS, 8192);
    mkfs(
        &mut dev,
        &MkfsParams {
            uuid: [95u8; 16],
            label: "PolicyApi".into(),
            region_size: 4096,
            reclaim_caps: Default::default(),
            log_slots: 0,
            shared_extents: false,
            data_policy: true,
            name_policy: afsplus_core::NamePolicy::Sensitive,
            timestamp: ts(0),
        },
    )
    .unwrap();
    let mut vfs = Vfs::mount(dev, MountOptions::default()).unwrap();
    assert!(vfs.capabilities().contains(Capabilities::DATA_POLICY));

    let object = vfs.create_file(OBJECT_ROOT, "database", ts(1)).unwrap();
    let handle = vfs.open_file(object, AccessMode::ReadWrite).unwrap();
    assert!(!vfs.data_policy(handle).unwrap());
    vfs.set_data_policy(handle, true, ts(2)).unwrap();
    assert!(vfs.data_policy(handle).unwrap());
    vfs.close(handle).unwrap();

    // A read-only handle cannot change the policy.
    let read_only = vfs.open_file(object, AccessMode::ReadOnly).unwrap();
    assert!(matches!(
        vfs.set_data_policy(read_only, false, ts(3)),
        Err(VfsError::ReadOnly)
    ));
    assert!(vfs.data_policy(read_only).unwrap());
    vfs.close(read_only).unwrap();

    // The opt-in is on disk: a fresh mount still reports it.
    let dev = vfs.into_volume().into_device();
    let mut vfs = Vfs::mount(dev, MountOptions::default()).unwrap();
    let handle = vfs.open_file(object, AccessMode::ReadOnly).unwrap();
    assert!(vfs.data_policy(handle).unwrap());
}

#[test]
fn data_policy_capability_is_absent_without_the_feature() {
    let base = {
        let mut volume = mount(formatted()).unwrap();
        volume.create_file_in_root("plain", b"old", ts(1)).unwrap();
        volume.into_device()
    };
    let mut vfs = Vfs::mount(TraceBackend::new(base), MountOptions::default()).unwrap();
    assert!(!vfs.capabilities().contains(Capabilities::DATA_POLICY));
    let object = vfs.lookup(OBJECT_ROOT, "plain").unwrap();
    let handle = vfs.open_file(object, AccessMode::ReadWrite).unwrap();

    // Leave a durable intent record pending, then prove the refused call has
    // zero side effects: it must not publish the data window into a
    // checkpoint and clear the log behind the caller's back.
    vfs.write(handle, 0, b"durable", ts(2)).unwrap();
    vfs.fsync(handle).unwrap();
    assert!(matches!(
        vfs.set_data_policy(handle, true, ts(3)),
        Err(VfsError::NotSupported)
    ));

    let traced = vfs.into_volume().into_device();
    assert!(
        traced
            .events()
            .iter()
            .all(|event| !matches!(event, TraceEvent::Write { lba: 1 | 2 })),
        "the unsupported policy request published the intent window"
    );
}

#[test]
fn symlink_vfs_preserves_targets_beside_logged_writes_and_unlinks_without_orphans() {
    let mut vfs = Vfs::mount(formatted(), MountOptions::default()).unwrap();
    assert!(vfs.capabilities().contains(Capabilities::SYMLINKS));
    let file = vfs.create_file(OBJECT_ROOT, "ordinary", ts(1)).unwrap();
    let handle = vfs.open_file(file, AccessMode::ReadWrite).unwrap();
    vfs.write(handle, 0, b"durable", ts(2)).unwrap();
    let target = "../outside/./SYS:Tools";
    let link = vfs
        .create_symlink(OBJECT_ROOT, "link", target, ts(3))
        .unwrap();
    assert_eq!(vfs.stat(link).unwrap().kind, NodeKind::Symlink);
    assert!(vfs.open_file(link, AccessMode::ReadOnly).is_err());
    let mut short = [0x55; 2];
    assert_eq!(vfs.read_link(link, &mut short).unwrap(), target.len());
    assert_eq!(short, [0x55; 2]);
    vfs.close(handle).unwrap();
    let mut vfs = Vfs::mount(vfs.into_volume().into_device(), MountOptions::default()).unwrap();
    let mut target_bytes = [0; 64];
    assert_eq!(
        vfs.read_link(link, &mut target_bytes).unwrap(),
        target.len()
    );
    assert_eq!(&target_bytes[..target.len()], target.as_bytes());
    let handle = vfs.open_file(file, AccessMode::ReadOnly).unwrap();
    let mut bytes = [0; 7];
    assert_eq!(vfs.read(handle, 0, &mut bytes).unwrap(), 7);
    assert_eq!(&bytes, b"durable");
    vfs.close(handle).unwrap();
    vfs.unlink_file(OBJECT_ROOT, "link", ts(4)).unwrap();
    assert!(matches!(vfs.stat(link), Err(VfsError::NotFound)));
    let mut dev = vfs.into_volume().into_device();
    let report = check_device(&mut dev);
    assert!(report.errors.is_empty(), "{:?}", report.errors);
    assert!(report.warnings.is_empty(), "{:?}", report.warnings);
}

/// The defect this guards: on macOS the host keeps one directory handle on
/// the root of the mount for the life of the mount, and a directory cursor
/// is bound to the generation it was made in. So the first write anywhere on
/// the volume made the next read of the root fail, which the FUSE adapter
/// reported as ESTALE, and the top level of the volume became unlistable in
/// Finder and in the shell while every subdirectory still worked, a
/// subdirectory being opened afresh by each `ls`.
#[test]
fn a_directory_walk_continues_across_a_commit_between_its_pages() {
    let mut vfs = Vfs::mount(formatted(), MountOptions::default()).unwrap();
    let names = ["alpha", "bravo", "charlie", "delta", "echo"];
    for (index, name) in names.iter().enumerate() {
        vfs.create_file(OBJECT_ROOT, name, ts(index as i64 + 1))
            .unwrap();
    }
    vfs.sync_filesystem().unwrap();

    let root = vfs.open_directory(OBJECT_ROOT).unwrap();
    let first = vfs.read_directory(root, 0, 2).unwrap();
    assert_eq!(first.entries.len(), 2);

    // A commit anywhere on the volume, which is what `ls` used to be unable
    // to survive. It is in a different directory from the walk on purpose:
    // the walk's own directory is not touched, and the cursor still dies.
    let elsewhere = vfs.create_directory(OBJECT_ROOT, "zulu", ts(90)).unwrap();
    vfs.create_file(elsewhere, "written", ts(91)).unwrap();
    vfs.sync_filesystem().unwrap();

    let mut seen: Vec<String> = first
        .entries
        .iter()
        .map(|entry| String::from_utf8(entry.name.clone()).unwrap())
        .collect();
    let mut cookie = first.next_cookie;
    loop {
        let page = vfs.read_directory(root, cookie, 2).unwrap();
        for entry in &page.entries {
            seen.push(String::from_utf8(entry.name.clone()).unwrap());
        }
        if page.eof {
            break;
        }
        cookie = page.next_cookie;
    }

    // Every name that existed when the walk started comes back exactly once.
    // "zulu" was created mid-walk and orders after the entries already
    // handed out, so it may or may not appear; nothing else may move.
    let mut without_new: Vec<&String> = seen.iter().filter(|n| *n != "zulu").collect();
    without_new.sort();
    assert_eq!(
        without_new,
        ["alpha", "bravo", "charlie", "delta", "echo"]
            .iter()
            .map(|n| n.to_string())
            .collect::<Vec<_>>()
            .iter()
            .collect::<Vec<_>>()
    );
    let mut unique = seen.clone();
    unique.sort();
    unique.dedup();
    assert_eq!(unique.len(), seen.len(), "an entry was returned twice");

    // And the symptom itself: the handle is still usable from its start.
    let rewound = vfs.read_directory(root, 0, 16).unwrap();
    assert!(rewound.entries.len() >= names.len());
    vfs.close(root).unwrap();
}

/// The stored POSIX projection: a mode written through the VFS comes back
/// from `stat`, survives a remount, and leaves the Amiga-only bits of the
/// protection word alone. Owner and group are stored beside it.
#[test]
fn a_posix_mode_and_owner_are_stored_and_read_back() {
    let mut vfs = Vfs::mount(formatted(), MountOptions::default()).unwrap();
    let object = vfs.create_file(OBJECT_ROOT, "script", ts(1)).unwrap();

    // An AmigaDOS-only bit set first: SCRIPT, which POSIX cannot express.
    let script_bit = 1u32 << 6;
    vfs.set_protection(object, script_bit, ts(2)).unwrap();

    for mode in [0o644u16, 0o600, 0o755, 0o444, 0o4755, 0o2750, 0o000] {
        vfs.set_posix_mode(object, mode, ts(3)).unwrap();
        let stat = vfs.stat(object).unwrap();
        assert_eq!(stat.mode, mode, "mode {mode:#o} did not come back");
        assert_eq!(
            stat.protection as u32 & script_bit,
            script_bit,
            "the SCRIPT bit was lost by chmod {mode:#o}"
        );
    }

    vfs.set_owner(object, Some(501), Some(20), ts(4)).unwrap();
    let stat = vfs.stat(object).unwrap();
    assert_eq!((stat.owner_uid, stat.owner_gid), (501, 20));

    // Half a chown leaves the other half alone.
    vfs.set_owner(object, None, Some(80), ts(5)).unwrap();
    let stat = vfs.stat(object).unwrap();
    assert_eq!((stat.owner_uid, stat.owner_gid), (501, 80));
    vfs.set_owner(object, Some(0), None, ts(6)).unwrap();
    let stat = vfs.stat(object).unwrap();
    assert_eq!((stat.owner_uid, stat.owner_gid), (0, 80), "root is a value");

    vfs.sync_filesystem().unwrap();
    let mode_before = vfs.stat(object).unwrap().mode;
    let device = vfs.into_volume().into_device();
    let mut vfs = Vfs::mount(device, MountOptions::default()).unwrap();
    let stat = vfs.stat(object).unwrap();
    assert_eq!(stat.mode, mode_before, "the mode did not survive a remount");
    assert_eq!((stat.owner_uid, stat.owner_gid), (0, 80));
}

/// Sticky has no carrier, so it is refused by a value a caller can act on,
/// and refused WITHOUT changing the mode it was bundled with.
#[test]
fn the_sticky_bit_is_refused_and_changes_nothing() {
    let mut vfs = Vfs::mount(formatted(), MountOptions::default()).unwrap();
    let object = vfs.create_file(OBJECT_ROOT, "f", ts(1)).unwrap();
    vfs.set_posix_mode(object, 0o755, ts(2)).unwrap();

    assert_eq!(
        vfs.set_posix_mode(object, 0o1777, ts(3)),
        Err(VfsError::NotSupported)
    );
    assert_eq!(
        vfs.stat(object).unwrap().mode,
        0o755,
        "a refused chmod must leave the mode as it was"
    );
    assert_eq!(
        vfs.set_posix_mode(object, 0o10000, ts(4)),
        Err(VfsError::Invalid),
        "a mode outside the permission bits is a different refusal"
    );
}

#[test]
fn single_entry_walks_only_resume_from_delivered_names() {
    let mut vfs = Vfs::mount(formatted(), MountOptions::default()).unwrap();
    let dir = vfs.create_directory(OBJECT_ROOT, "sub", ts(1)).unwrap();
    for name in ["alpha", "bravo", "charlie", "delta"] {
        vfs.create_file(OBJECT_ROOT, name, ts(2)).unwrap();
    }
    for name in ["one", "two", "three"] {
        vfs.create_file(dir, name, ts(3)).unwrap();
    }
    vfs.sync_filesystem().unwrap();
    let root = vfs.open_directory(OBJECT_ROOT).unwrap();
    let sub = vfs.open_directory(dir).unwrap();
    let first = vfs.read_directory(root, 0, 1).unwrap();
    assert_eq!(first.entries[0].name, b"alpha");
    assert_eq!(first.next_cookie, 1);
    assert!(!first.eof);
    let zero = vfs.read_directory(root, 1, 0).unwrap();
    assert!(zero.entries.is_empty() && !zero.eof);
    assert_eq!(zero.next_cookie, 1);
    // Same generation and ordinal in another directory.
    assert_eq!(
        vfs.read_directory(sub, 1, 1).unwrap().entries[0].name,
        b"three"
    );
    assert_eq!(vfs.read_directory(root, 0, 1).unwrap(), first);
    vfs.unlink_file(OBJECT_ROOT, "bravo", ts(4)).unwrap();
    vfs.create_file(OBJECT_ROOT, "beta", ts(5)).unwrap();
    vfs.sync_filesystem().unwrap();
    let second = vfs.read_directory(root, first.next_cookie, 1).unwrap();
    assert_eq!(second.entries[0].name, b"beta");
    assert_eq!(second.next_cookie, 2);
    assert_eq!(
        vfs.read_directory(root, 2, 1).unwrap().entries[0].name,
        b"charlie"
    );
    let last = vfs.read_directory(root, 4, 1).unwrap();
    assert_eq!(last.entries[0].name, b"sub");
    assert!(last.eof);
    assert_eq!(vfs.read_directory(root, 0, 1).unwrap(), first);
}
