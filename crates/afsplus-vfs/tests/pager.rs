// SPDX-License-Identifier: BSD-2-Clause
#![cfg(feature = "experimental-pager")]

use afsplus_block::{BlockDevice, MemoryBackend};
use afsplus_check::check_device;
use afsplus_core::{mkfs, MkfsParams, MountOptions, NamePolicy};
use afsplus_format::{Timespec, OBJECT_ROOT as ROOT};
use afsplus_vfs::pager::{Contract, Limits, Pager, State, View, PAGE_SIZE as P, VERSION};
use afsplus_vfs::{AccessMode, Durability, Handle, Vfs, VfsError};

const NOW: Timespec = Timespec {
    seconds: 123,
    nanoseconds: 0,
};
const LIMITS: Limits = Limits {
    pages: 2,
    views: 2,
    writeback_bytes: P * 2,
};

fn mount<D: BlockDevice>(dev: D) -> Vfs<D> {
    let mut fs = Vfs::mount(dev, MountOptions::default()).unwrap();
    fs.set_durability(Durability::DELAYED).unwrap();
    fs
}

fn start<D: BlockDevice>(fs: Vfs<D>) -> Pager<D> {
    Contract::negotiate(VERSION, P, LIMITS).unwrap().attach(fs)
}

fn formatted() -> MemoryBackend {
    let mut dev = MemoryBackend::new(P, 8192);
    mkfs(
        &mut dev,
        &MkfsParams {
            uuid: [0x27; 16],
            label: "Pager".into(),
            region_size: 4096,
            reclaim_caps: Default::default(),
            log_slots: 8,
            shared_extents: true,
            data_policy: true,
            name_policy: NamePolicy::Sensitive,
            timestamp: NOW,
        },
    )
    .unwrap();
    let mut fs = mount(dev);
    let id = fs.create_file(ROOT, "work", NOW).unwrap();
    let h = fs.open_file(id, AccessMode::ReadWrite).unwrap();
    fs.write(h, 0, &vec![0x4d; P + 19], NOW).unwrap();
    fs.sync_filesystem().unwrap();
    fs.set_data_policy(h, true, NOW).unwrap();
    fs.close(h).unwrap();
    fs.into_volume().into_device()
}

fn open<D: BlockDevice>(fs: &mut Vfs<D>, mode: AccessMode) -> Handle {
    let id = fs.lookup(ROOT, "work").unwrap();
    fs.open_file(id, mode).unwrap()
}

fn publish<D: BlockDevice>(m: &mut Pager<D>, v: &View, off: u64) {
    let t = m.prepare(v, off).unwrap();
    m.complete(&t, true).unwrap();
}

fn disk_bytes(mut dev: MemoryBackend) -> Vec<u8> {
    let report = check_device(&mut dev);
    assert!(report.is_clean(), "{:?}", report.errors);
    let mut fs = mount(dev);
    let h = open(&mut fs, AccessMode::ReadOnly);
    let mut bytes = vec![0; 3 * P];
    let n = fs.read(h, 0, &mut bytes).unwrap();
    bytes.truncate(n);
    bytes
}

#[test]
fn negotiation_ownership_and_admission() {
    assert!(matches!(
        Contract::negotiate(0, P, LIMITS),
        Err(VfsError::NotSupported)
    ));
    assert!(matches!(
        Contract::negotiate(VERSION + 1, P, LIMITS),
        Err(VfsError::NotSupported)
    ));
    assert!(matches!(
        Contract::negotiate(VERSION, P * 2, LIMITS),
        Err(VfsError::NotSupported)
    ));
    let mut fs = mount(formatted());
    let ro = open(&mut fs, AccessMode::ReadOnly);
    let wo = open(&mut fs, AccessMode::WriteOnly);
    let mut m = start(fs);
    assert!(matches!(m.retain(ro, true), Err(VfsError::ReadOnly)));
    assert!(matches!(m.retain(wo, false), Err(VfsError::ReadOnly)));
    let v = m.retain(ro, false).unwrap();
    let w = m.retain(ro, false).unwrap();
    assert!(matches!(m.retain(ro, false), Err(VfsError::Limit(_))));
    assert!(matches!(m.prepare(&v, 1), Err(VfsError::Invalid)));
    assert!(matches!(
        m.prepare(&v, 2 * P as u64),
        Err(VfsError::Invalid)
    ));
    let pending = m.prepare(&v, 0).unwrap();
    assert_eq!(m.page(&w, 0), Err(VfsError::Busy));
    m.complete(&pending, false).unwrap();
    publish(&mut m, &w, 0);
    assert_eq!(m.complete(&pending, true), Err(VfsError::Stale));
    assert_eq!(m.store(&v, 0, b"A"), Err(VfsError::ReadOnly));
    assert_eq!(m.sync(&v, 0, P, NOW), Err(VfsError::ReadOnly));
    let mut m = m.detach().err().unwrap();
    m.release(&v).unwrap();
    assert_eq!(m.page(&v, 0), Err(VfsError::Stale));
    m.release(&w).unwrap();
    assert!(m.can_detach());
}

#[test]
fn delayed_write_racing_pagein_and_partial_merge() {
    let mut fs = mount(formatted());
    let source = open(&mut fs, AccessMode::ReadWrite);
    let mut m = start(fs);
    let a = m.retain(source, true).unwrap();
    let independent = m.open(ROOT, "work", AccessMode::ReadWrite).unwrap();
    let b = m.retain(independent, false).unwrap();
    assert_eq!(m.object_id(&a), m.object_id(&b));
    m.close(source).unwrap();
    assert!(matches!(m.retain(source, true), Err(VfsError::Stale)));
    let old = m.prepare(&a, 0).unwrap();
    m.write(independent, 1, b"B", NOW).unwrap();
    let fresh = m.prepare(&b, 0).unwrap();
    assert_eq!(m.complete(&old, true), Err(VfsError::Stale));
    m.complete(&fresh, true).unwrap();
    publish(&mut m, &a, P as u64);
    assert_eq!(m.page(&a, 0).unwrap()[1], b'B');
    assert!(m.page(&a, P as u64).unwrap()[19..].iter().all(|b| *b == 0));
    m.store(&a, 0, b"A").unwrap();
    m.store(&a, P as u64 + 1, b"C").unwrap();
    m.write(independent, P as u64 - 1, b"YZ", NOW).unwrap();
    let mut expected = vec![0x4d; P + 19];
    expected[..2].copy_from_slice(b"AB");
    expected[P - 1..P + 2].copy_from_slice(b"YZC");
    let mut observed = vec![0; P + 19];
    assert_eq!(
        m.read(independent, 0, &mut observed).unwrap(),
        observed.len()
    );
    assert_eq!(observed, expected);
    assert_eq!(m.page(&b, 0).unwrap(), &expected[..P]);
    assert_eq!(m.page(&b, P as u64).unwrap()[..19], expected[P..]);
    assert_eq!(m.evict(&b, 0), Err(VfsError::Busy));
    assert_eq!(m.release(&a), Err(VfsError::Busy));
    assert!(matches!(m.sync(&a, 0, 3 * P, NOW), Err(VfsError::Limit(_))));
    m.sync(&a, 0, 2 * P, NOW).unwrap();
    assert_eq!(m.state(&a, 0), Ok(State::Clean));
    m.evict(&b, 0).unwrap();
    publish(&mut m, &a, 0);
    assert_eq!(m.page(&b, 0).unwrap(), &expected[..P]);
    m.release(&a).unwrap();
    m.release(&b).unwrap();
    m.close(independent).unwrap();
    let fs = m.detach().ok().unwrap();
    assert_eq!(disk_bytes(fs.into_volume().into_device()), expected);
}

#[test]
fn retained_handle_tracks_replaced_or_unlinked_object_after_close() {
    for replace in [false, true] {
        let mut fs = mount(formatted());
        let h = open(&mut fs, AccessMode::ReadWrite);
        let other = fs.create_file(ROOT, "other", NOW).unwrap();
        let other_handle = fs.open_file(other, AccessMode::ReadWrite).unwrap();
        fs.write(other_handle, 0, b"other", NOW).unwrap();
        fs.close(other_handle).unwrap();
        let mut m = start(fs);
        let v = m.retain(h, true).unwrap();
        m.close(h).unwrap();
        m.rename((ROOT, "work"), (ROOT, "renamed"), false, NOW)
            .unwrap();
        if replace {
            m.rename((ROOT, "other"), (ROOT, "renamed"), true, NOW)
                .unwrap();
        } else {
            m.unlink(ROOT, "renamed", NOW).unwrap();
        }
        publish(&mut m, &v, 0);
        assert!(m.page(&v, 0).unwrap().iter().all(|b| *b == 0x4d));
        m.store(&v, 0, b"retained").unwrap();
        m.sync(&v, 0, P, NOW).unwrap();
        m.release(&v).unwrap();
        let mut fs = m.detach().ok().unwrap();
        assert_eq!(fs.pending_orphans().unwrap(), 0);
        assert_eq!(fs.lookup(ROOT, "work"), Err(VfsError::NotFound));
        let name = if replace { "renamed" } else { "other" };
        let id = fs.lookup(ROOT, name).unwrap();
        assert_eq!(id, other);
        let h = fs.open_file(id, AccessMode::ReadOnly).unwrap();
        let mut bytes = [0; 32];
        assert_eq!(fs.read(h, 0, &mut bytes).unwrap(), 5);
        assert_eq!(&bytes[..5], b"other");
    }
}

#[test]
fn truncate_invalidates_pending_load_and_discards_tail_before_regrowth() {
    let mut fs = mount(formatted());
    let h = open(&mut fs, AccessMode::ReadWrite);
    let mut m = start(fs);
    let v = m.retain(h, true).unwrap();
    publish(&mut m, &v, 0);
    m.store(&v, 0, b"X").unwrap();
    m.store(&v, 12, b"Y").unwrap();
    let pending = m.prepare(&v, P as u64).unwrap();
    m.truncate(h, 12, NOW).unwrap();
    assert_eq!(m.complete(&pending, true), Err(VfsError::Stale));
    assert_eq!(m.sync(&v, 0, 2 * P, NOW), Err(VfsError::Invalid));
    assert_eq!(m.store(&v, 12, b"Z"), Err(VfsError::Invalid));
    m.truncate(h, P as u64 + 1, NOW).unwrap();
    assert_eq!(m.page(&v, 0).unwrap()[0], b'X');
    assert!(m.page(&v, 0).unwrap()[12..].iter().all(|x| *x == 0));
    publish(&mut m, &v, P as u64);
    assert!(m.page(&v, P as u64).unwrap().iter().all(|x| *x == 0));
    assert_eq!(m.sync(&v, 0, 2 * P, NOW), Err(VfsError::NotSupported));
    m.sync(&v, 0, P, NOW).unwrap();
    m.release(&v).unwrap();
    m.close(h).unwrap();
    let mut expected = vec![0; P + 1];
    expected[..12].fill(0x4d);
    expected[0] = b'X';
    assert_eq!(
        disk_bytes(m.detach().ok().unwrap().into_volume().into_device()),
        expected
    );
}

fn dirty<D: BlockDevice>(dev: D) -> (Pager<D>, View) {
    let mut fs = mount(dev);
    let h = open(&mut fs, AccessMode::ReadWrite);
    assert!(fs.data_policy(h).unwrap());
    let mut m = start(fs);
    let v = m.retain(h, true).unwrap();
    m.close(h).unwrap();
    publish(&mut m, &v, 0);
    publish(&mut m, &v, P as u64);
    m.store(&v, 0, b"a").unwrap();
    m.store(&v, P as u64, b"z").unwrap();
    (m, v)
}

#[test]
fn cow_even_for_private_in_place_opt_in_and_fault_retry() {
    use afsplus_block::{FaultBackend, FaultPlan, RecordedOp, RecordingBackend};
    let base = formatted();
    let (mut m, v) = dirty(RecordingBackend::new(base.clone()));
    m.sync(&v, 0, P * 2, NOW).unwrap();
    m.release(&v).unwrap();
    let volume = m.detach().ok().unwrap().into_volume();
    assert_eq!(
        volume
            .last_commit_stats()
            .unwrap()
            .data_blocks_overwritten_in_place,
        0
    );
    let (image, log) = volume.into_device().into_parts();
    let flushes = log
        .iter()
        .filter(|op| matches!(op, RecordedOp::Flush))
        .count();
    let old = vec![0x4d; P + 19];
    let mut new = old.clone();
    new[0] = b'a';
    new[P] = b'z';
    assert_eq!(disk_bytes(image), new);
    assert!(flushes >= 3);
    let mut checked = 0;
    for cut in 0..=log.len() {
        afsplus_block::for_each_crash_state(&base, &log, cut, |state| {
            let bytes = disk_bytes(state.image);
            assert!(bytes == old || bytes == new, "{}", state.description);
            checked += 1;
        });
    }
    eprintln!("checked {checked} cuts");
    let (mut m, v) = dirty(FaultBackend::new(
        base.clone(),
        FaultPlan {
            fail_flush_index: Some(flushes as u64 - 2),
            ..Default::default()
        },
    ));
    assert!(matches!(
        m.sync(&v, 0, 2 * P, NOW),
        Err(VfsError::PublicationUncertain { .. })
    ));
    assert_eq!(m.sync(&v, 0, 2 * P, NOW), Err(VfsError::Busy));
    assert_eq!(m.store(&v, 1, b"x"), Err(VfsError::Busy));
    assert!(m.requires_remount());
    assert!(!m.can_detach());
    for (plan, expected_state) in [
        (
            FaultPlan {
                fail_write_index: Some(0),
                ..Default::default()
            },
            State::Dirty,
        ),
        (
            FaultPlan {
                fail_flush_index: Some(flushes as u64 - 1),
                ..Default::default()
            },
            State::Published,
        ),
    ] {
        let (mut m, v) = dirty(FaultBackend::new(base.clone(), plan));
        assert!(m.sync(&v, 0, 2 * P, NOW).is_err());
        assert_eq!(m.state(&v, 0), Ok(expected_state));
        assert_eq!(m.release(&v), Err(VfsError::Busy));
        m.sync(&v, 0, 2 * P, NOW).unwrap();
        m.release(&v).unwrap();
        let image = m
            .detach()
            .ok()
            .unwrap()
            .into_volume()
            .into_device()
            .into_inner();
        assert_eq!(disk_bytes(image), new);
    }
}

#[test]
fn lost_delayed_window_prevents_replaying_dirty_pages() {
    use afsplus_block::{FaultBackend, FaultPlan};
    let (mut m, v) = dirty(FaultBackend::new(
        formatted(),
        FaultPlan {
            fail_flush_index: Some(0),
            ..Default::default()
        },
    ));
    let h = m.open(ROOT, "work", AccessMode::ReadWrite).unwrap();
    m.write(h, 1, b"w", NOW).unwrap();
    assert_eq!(&m.page(&v, 0).unwrap()[..2], b"aw");
    assert!(matches!(
        m.sync(&v, 0, 2 * P, NOW),
        Err(VfsError::WindowLost(_))
    ));
    assert!(m.requires_remount());
    assert_eq!(m.sync(&v, 0, 2 * P, NOW), Err(VfsError::Busy));
    assert_eq!(m.read(h, 0, &mut [0; 1]), Err(VfsError::Busy));
}

#[test]
fn mount_identity_and_budget_cover_pending_reads() {
    let image = formatted();
    let mut fs = mount(image.clone());
    let h = open(&mut fs, AccessMode::ReadOnly);
    let mut m = Contract::negotiate(VERSION, P, Limits { pages: 1, ..LIMITS })
        .unwrap()
        .attach(fs);
    let v = m.retain(h, false).unwrap();
    let w = m.retain(h, false).unwrap();
    let t = m.prepare(&v, 0).unwrap();
    assert!(matches!(m.prepare(&w, P as u64), Err(VfsError::Limit(_))));
    m.release(&v).unwrap();
    publish(&mut m, &w, P as u64);
    assert_eq!(m.complete(&t, true), Err(VfsError::Stale));
    let mut fs = mount(image);
    let h = open(&mut fs, AccessMode::ReadOnly);
    let mut other = start(fs);
    let ov = other.retain(h, false).unwrap();
    let ot = other.prepare(&ov, 0).unwrap();
    assert_eq!(other.complete(&t, true), Err(VfsError::Stale));
    other.complete(&ot, true).unwrap();
    assert_eq!(other.page(&v, 0), Err(VfsError::Stale));
}
