// SPDX-License-Identifier: BSD-2-Clause
// Copyright (c) 2026 John Knipper
//! Space of deleted files on a volume formatted for snapshots: idle time and
//! a write that needs room get it back from the lifetime ledger, however
//! many live files the ledger lists; a snapshot keeps what it shows.
use afsplus_block::MemoryBackend;
use afsplus_core::volume::SnapshotWorkLimits;
use afsplus_core::{mkfs_with_options, MkfsOptions, MkfsParams, MountOptions, NamePolicy};
use afsplus_format::{Timespec, OBJECT_ROOT};
use afsplus_vfs::{AccessMode, Durability, Vfs};

const BLOCK: usize = 4096;

fn limits() -> SnapshotWorkLimits {
    SnapshotWorkLimits {
        max_edit_records: 4096,
        max_views: 8,
        reclaim_records: 64,
    }
}

fn mounted(blocks: u64) -> Vfs<MemoryBackend> {
    let mut dev = MemoryBackend::new(BLOCK, blocks);
    mkfs_with_options(
        &mut dev,
        &MkfsParams {
            uuid: [0x97; 16],
            label: "DATA".into(),
            region_size: 32_768,
            reclaim_caps: Default::default(),
            log_slots: 8,
            shared_extents: true,
            data_policy: true,
            name_policy: NamePolicy::Insensitive,
            timestamp: Timespec::default(),
        },
        MkfsOptions {
            persistent_snapshots: true,
        },
    )
    .unwrap();
    mount(dev)
}

fn mount(dev: MemoryBackend) -> Vfs<MemoryBackend> {
    let mut vfs = Vfs::mount_with_snapshot_limits(dev, MountOptions::default(), limits()).unwrap();
    vfs.set_durability(Durability::DELAYED).unwrap();
    vfs
}

fn at(seconds: i64) -> Timespec {
    Timespec {
        seconds,
        nanoseconds: 0,
    }
}

fn file(vfs: &mut Vfs<MemoryBackend>, name: &str, blocks: usize, now: Timespec) -> bool {
    let id = vfs.create_file(OBJECT_ROOT, name, now).unwrap();
    let handle = vfs.open_file(id, AccessMode::ReadWrite).unwrap();
    let chunk = vec![7u8; 64 * BLOCK];
    let mut done = 0;
    let mut fits = true;
    while done < blocks * BLOCK && fits {
        let size = chunk.len().min(blocks * BLOCK - done);
        fits = matches!(vfs.write(handle, done as u64, &chunk[..size], now), Ok(n) if n == size);
        done += size;
    }
    vfs.close(handle).unwrap();
    fits
}

/// `count` small files, every second one deleted again, so that the live
/// ones do not merge into few ledger records.
fn many_small(vfs: &mut Vfs<MemoryBackend>, count: usize) {
    for index in 0..count {
        assert!(file(vfs, &format!("s{index}"), 1, at(1)));
    }
    for index in (0..count).step_by(2) {
        vfs.unlink_file(OBJECT_ROOT, &format!("s{index}"), at(1))
            .unwrap();
    }
}

/// Idle ticks until the mount has had nothing to do for a second.
fn rest(vfs: &mut Vfs<MemoryBackend>, start: i64) {
    let mut quiet = 0;
    for tick in 0..20_000 {
        let now = Timespec {
            seconds: start + 10 + tick / 20,
            nanoseconds: (tick % 20) as u32 * 50_000_000,
        };
        quiet = if vfs.commit_if_due(now).unwrap() {
            0
        } else {
            quiet + 1
        };
        if quiet == 20 {
            return;
        }
    }
    panic!("the mount never comes to rest");
}

#[test]
fn idle_time_returns_deleted_space_from_the_ledger() {
    let mut vfs = mounted(65_536);
    many_small(&mut vfs, 6_000);
    rest(&mut vfs, 100);
    assert!(file(&mut vfs, "big", 20_000, at(1_000)));
    rest(&mut vfs, 1_000);
    let with = vfs.statfs().available_blocks;
    vfs.unlink_file(OBJECT_ROOT, "big", at(2_000)).unwrap();
    rest(&mut vfs, 2_000);
    let after = vfs.statfs().available_blocks;
    assert!(
        after >= with + 20_000 - 4_096,
        "only {} blocks of 20000 came back",
        after.saturating_sub(with)
    );
    // At rest: no more commits.
    let generation = vfs.generation();
    for second in 0..60 {
        assert!(!vfs.commit_if_due(at(3_000 + second)).unwrap());
    }
    assert_eq!(vfs.generation(), generation);
}

#[test]
fn a_write_finds_space_only_the_ledger_has() {
    let mut vfs = mounted(40_960);
    many_small(&mut vfs, 6_000);
    assert!(file(&mut vfs, "old", 24_000, at(1)));
    rest(&mut vfs, 10);
    vfs.unlink_file(OBJECT_ROOT, "old", at(500)).unwrap();
    // No idle time in between.
    assert!(
        file(&mut vfs, "new", 24_000, at(500)),
        "full with 24000 dead blocks"
    );
    rest(&mut vfs, 500);
}

#[test]
fn a_snapshot_keeps_its_files_and_the_mount_rests() {
    let mut vfs = mounted(65_536);
    many_small(&mut vfs, 1_000);
    assert!(file(&mut vfs, "kept", 10_000, at(5)));
    rest(&mut vfs, 10);
    let id = vfs.snapshot_create(at(200)).unwrap();
    vfs.unlink_file(OBJECT_ROOT, "kept", at(300)).unwrap();
    rest(&mut vfs, 300);
    let held = vfs.statfs().available_blocks;
    let generation = vfs.generation();
    for second in 0..60 {
        assert!(!vfs.commit_if_due(at(1_000 + second)).unwrap());
    }
    assert_eq!(vfs.generation(), generation, "commits on an idle volume");
    vfs.snapshot_delete(id, at(2_000)).unwrap();
    // Deleting the snapshot is a change like any other: idle time follows.
    rest(&mut vfs, 2_000);
    assert!(vfs.statfs().available_blocks >= held + 9_000);
}
