// SPDX-License-Identifier: BSD-2-Clause
// Copyright (c) 2026 John Knipper
//! Small writes on a volume that is nearly full and has almost nothing
//! deleted to give back: they must not each pay a chain of checkpoints. A
//! 32 GiB volume that fell below a thirty-second free made 170 commits a
//! second under a browser, and creating a 256 KiB cache file took minutes.
use afsplus_block::MemoryBackend;
use afsplus_core::volume::SnapshotWorkLimits;
use afsplus_core::{mkfs_with_options, MkfsOptions, MkfsParams, MountOptions, NamePolicy};
use afsplus_format::{Timespec, OBJECT_ROOT};
use afsplus_vfs::{AccessMode, Durability, Vfs};

const BLOCK: usize = 4096;
const BLOCKS: u64 = 131_072;

fn at(millis: i64) -> Timespec {
    Timespec {
        seconds: 1_000 + millis / 1_000,
        nanoseconds: (millis % 1_000) as u32 * 1_000_000,
    }
}

fn volume(snapshots: bool) -> Vfs<MemoryBackend> {
    let mut dev = MemoryBackend::new(BLOCK, BLOCKS);
    mkfs_with_options(
        &mut dev,
        &MkfsParams {
            uuid: [0x98; 16],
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
            persistent_snapshots: snapshots,
        },
    )
    .unwrap();
    let mut vfs = if snapshots {
        Vfs::mount_with_snapshot_limits(
            dev,
            MountOptions::default(),
            SnapshotWorkLimits {
                max_edit_records: 4096,
                max_views: 8,
                reclaim_records: 64,
            },
        )
        .unwrap()
    } else {
        Vfs::mount(dev, MountOptions::default()).unwrap()
    };
    vfs.set_durability(Durability::DELAYED).unwrap();
    vfs
}

fn fill(vfs: &mut Vfs<MemoryBackend>, name: &str, blocks: u64) {
    let id = vfs.create_file(OBJECT_ROOT, name, at(0)).unwrap();
    let handle = vfs.open_file(id, AccessMode::ReadWrite).unwrap();
    let chunk = vec![7u8; 64 * BLOCK];
    let mut done = 0;
    while done < blocks {
        let size = (blocks - done).min(64);
        vfs.write(
            handle,
            done * BLOCK as u64,
            &chunk[..size as usize * BLOCK],
            at(0),
        )
        .unwrap();
        done += size;
    }
    vfs.close(handle).unwrap();
}

#[test]
fn small_writes_below_the_low_water_mark_do_not_commit_each() {
    for snapshots in [false, true] {
        let mut vfs = volume(snapshots);
        let room = BLOCKS / 32 - 1_000;
        let available = vfs.statfs().available_blocks;
        fill(&mut vfs, "ballast", available - room);
        vfs.sync_filesystem().unwrap();
        assert!(vfs.statfs().available_blocks < BLOCKS / 32);

        let id = vfs.create_file(OBJECT_ROOT, "cache", at(1)).unwrap();
        let handle = vfs.open_file(id, AccessMode::ReadWrite).unwrap();
        let start = vfs.generation();
        for index in 0..500u64 {
            vfs.write(handle, index * 512, &[1; 512], at(2 + index as i64))
                .unwrap();
        }
        let commits = vfs.generation() - start;
        vfs.close(handle).unwrap();
        assert!(
            commits <= 40,
            "snapshots={snapshots}: {commits} commits for 500 small writes"
        );
    }
}

/// The mark still does its work: under writes that never stop, a deleted
/// file's space comes back before the volume runs short.
#[test]
fn deleted_space_still_returns_under_steady_writes() {
    for snapshots in [false, true] {
        let mut vfs = volume(snapshots);
        let available = vfs.statfs().available_blocks;
        fill(&mut vfs, "ballast", available - 60_000);
        for round in 0..12u64 {
            fill(&mut vfs, "work", 40_000);
            vfs.unlink_file(OBJECT_ROOT, "work", at(round as i64))
                .unwrap();
        }
    }
}
