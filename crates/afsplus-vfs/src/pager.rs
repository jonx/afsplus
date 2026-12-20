// SPDX-License-Identifier: BSD-2-Clause
#![doc = include_str!("../PAGER.md")]

use super::*;
use std::sync::Arc;

pub const VERSION: u32 = 1;
pub const PAGE_SIZE: usize = 4096;
const PAGE: u64 = PAGE_SIZE as u64;
pub const MAX_WRITEBACK: usize = 16 * 1024 * 1024;

/// Independent mount and request limits. Counts include pending reads.
#[derive(Clone, Copy, Debug)]
pub struct Limits {
    pub pages: usize,
    pub views: usize,
    pub writeback_bytes: usize,
}

/// Negotiation precedes transfer of the VFS to the handler.
pub struct Contract(Limits);

impl Contract {
    pub fn negotiate(version: u32, page_size: usize, limits: Limits) -> Result<Self, VfsError> {
        if version != VERSION || page_size != PAGE_SIZE {
            return Err(VfsError::NotSupported);
        }
        if limits.views == 0
            || limits.pages == 0
            || limits.writeback_bytes < PAGE_SIZE
            || limits.writeback_bytes > MAX_WRITEBACK
            || !limits.writeback_bytes.is_multiple_of(PAGE_SIZE)
        {
            return Err(VfsError::Invalid);
        }
        Ok(Self(limits))
    }

    pub fn attach<D: BlockDevice>(self, fs: Vfs<D>) -> Pager<D> {
        Pager {
            fs,
            limits: self.0,
            identity: Arc::new(()),
            views: BTreeMap::new(),
            pages: BTreeMap::new(),
            uncertain: false,
        }
    }
}

/// No path lookups. Each view holds a separate VFS open on the same inode.
#[derive(Debug)]
pub struct View {
    mount: Arc<()>,
    handle: Handle,
}

#[derive(Debug)]
pub struct Ticket {
    key: (ObjectId, u64),
    epoch: Arc<()>,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum State {
    Loading,
    Clean,
    Dirty,
    /// The data transaction returned success but the extra sync failed.
    Published,
}

struct Page {
    bytes: Box<[u8]>,
    state: State,
    // Pin the identity until the last outstanding ticket disappears. This
    // also prevents ABA when an offset or a mount identifier is reused.
    pending: Option<(Handle, Arc<()>)>,
}

pub struct Pager<D: BlockDevice> {
    fs: Vfs<D>,
    limits: Limits,
    identity: Arc<()>,
    views: BTreeMap<Handle, ObjectId>,
    pages: BTreeMap<(ObjectId, u64), Page>,
    uncertain: bool,
}

impl<D: BlockDevice> Pager<D> {
    /// A failed ordinary operation can lose an entire delayed window. Sealing
    /// the session prevents a stale page from being written to a reused ID.
    fn finish<T>(&mut self, result: Result<T, VfsError>) -> Result<T, VfsError> {
        if matches!(
            result,
            Err(VfsError::WindowLost(_) | VfsError::PublicationUncertain { .. })
        ) || self.fs.volume.publication_state_uncertain()
        {
            self.uncertain = true;
            if result.is_ok() {
                return Err(VfsError::Busy);
            }
        }
        result
    }

    fn ready(&self) -> Result<(), VfsError> {
        if self.requires_remount() {
            Err(VfsError::Busy)
        } else {
            Ok(())
        }
    }

    pub fn requires_remount(&self) -> bool {
        self.uncertain || self.fs.volume.publication_state_uncertain()
    }

    pub fn can_detach(&self) -> bool {
        !self.requires_remount() && self.views.is_empty()
    }

    /// Refuse dismount while the pager owns any handle. The caller retains
    /// the session and its dirty bytes on refusal.
    pub fn detach(self) -> Result<Vfs<D>, Box<Self>> {
        if self.can_detach() {
            Ok(self.fs)
        } else {
            Err(Box::new(self))
        }
    }

    fn file(&self, handle: Handle) -> Result<(ObjectId, AccessMode), VfsError> {
        self.ready()?;
        match self.fs.handles.get(&handle).copied() {
            Some(OpenHandle::File { object_id, access }) => Ok((object_id, access)),
            Some(OpenHandle::Directory { .. }) => Err(VfsError::IsDirectory),
            None => Err(VfsError::Stale),
        }
    }

    fn ordinary(&self, handle: Handle) -> Result<ObjectId, VfsError> {
        if self.views.contains_key(&handle) {
            return Err(VfsError::Stale);
        }
        Ok(self.file(handle)?.0)
    }

    fn backing(&self, view: &View, writable: bool) -> Result<ObjectId, VfsError> {
        if !Arc::ptr_eq(&view.mount, &self.identity) || !self.views.contains_key(&view.handle) {
            return Err(VfsError::Stale);
        }
        let (id, access) = self.file(view.handle)?;
        if writable && !access.can_write() {
            return Err(VfsError::ReadOnly);
        }
        Ok(id)
    }

    fn size(&mut self, id: ObjectId) -> Result<u64, VfsError> {
        self.fs.ordinary_access(id)?;
        Ok(self
            .fs
            .volume
            .visible_metadata(id)?
            .ok_or(VfsError::Stale)?
            .size_bytes)
    }

    /// Open a named alias while the mount belongs to the handler.
    pub fn open(
        &mut self,
        parent: ObjectId,
        name: &str,
        access: AccessMode,
    ) -> Result<Handle, VfsError> {
        self.ready()?;
        let id = self.fs.lookup(parent, name)?;
        self.fs.open_file(id, access)
    }

    pub fn object_id(&self, view: &View) -> Result<ObjectId, VfsError> {
        self.backing(view, false)
    }

    pub fn retain(&mut self, source: Handle, writable: bool) -> Result<View, VfsError> {
        let id = self.ordinary(source)?;
        let (_, access) = self.file(source)?;
        if !access.can_read() || (writable && !access.can_write()) {
            return Err(VfsError::ReadOnly);
        }
        if self.views.len() >= self.limits.views {
            return Err(VfsError::Limit("pager view budget exhausted"));
        }
        // Open-unlinked semantics are mandatory: an unlinked object may
        // never be looked up again by name or recycled under a live view.
        if !self.fs.logged_data_fsync_enabled()
            || self.fs.volume.ident().features.ro_compat & RO_COMPAT_ORPHAN_DIRECTORY == 0
        {
            return Err(VfsError::NotSupported);
        }
        self.size(id)?;
        let access = if writable {
            AccessMode::ReadWrite
        } else {
            AccessMode::ReadOnly
        };
        let handle = self.fs.insert_handle(OpenHandle::File {
            object_id: id,
            access,
        })?;
        self.views.insert(handle, id);
        Ok(View {
            mount: self.identity.clone(),
            handle,
        })
    }

    pub fn release(&mut self, view: &View) -> Result<(), VfsError> {
        let id = self.backing(view, false)?;
        let mut last = true;
        let mut another_writer = false;
        for (&handle, &object) in &self.views {
            if object == id && handle != view.handle {
                last = false;
                another_writer |= self.file(handle)?.1.can_write();
            }
        }
        if !another_writer
            && self
                .pages
                .range((id, 0)..=(id, u64::MAX))
                .any(|(_, page)| matches!(page.state, State::Dirty | State::Published))
        {
            return Err(VfsError::Busy);
        }
        self.pages.retain(|(object, _), page| {
            *object != id || (!last && page.pending.as_ref().is_none_or(|(h, _)| *h != view.handle))
        });
        self.views.remove(&view.handle);
        let result = self.fs.close(view.handle);
        self.finish(result)
    }

    pub fn close(&mut self, source: Handle) -> Result<(), VfsError> {
        self.ordinary(source)?;
        let result = self.fs.close(source);
        self.finish(result)
    }

    pub fn rename(
        &mut self,
        from: (ObjectId, &str),
        to: (ObjectId, &str),
        replace: bool,
        now: Timespec,
    ) -> Result<(), VfsError> {
        self.ready()?;
        let result = self.fs.rename(from.0, from.1, to.0, to.1, replace, now);
        self.finish(result)
    }

    pub fn unlink(&mut self, parent: ObjectId, name: &str, now: Timespec) -> Result<(), VfsError> {
        self.ready()?;
        let result = self.fs.unlink_file(parent, name, now);
        self.finish(result)
    }

    /// Stage a positioned read. A write to this page or a truncate invalidates
    /// publication even if the operation leaves the file size unchanged.
    pub fn prepare(&mut self, view: &View, offset: u64) -> Result<Ticket, VfsError> {
        let id = self.backing(view, false)?;
        let size = self.size(id)?;
        if !offset.is_multiple_of(PAGE) || offset >= size {
            return Err(VfsError::Invalid);
        }
        let key = (id, offset);
        if self.pages.contains_key(&key) {
            return Err(VfsError::Busy);
        }
        if self.pages.len() >= self.limits.pages {
            return Err(VfsError::Limit("pager page budget exhausted"));
        }
        let mut bytes = Vec::new();
        bytes
            .try_reserve_exact(PAGE_SIZE)
            .map_err(|_| VfsError::Limit("pager page allocation"))?;
        bytes.resize(PAGE_SIZE, 0);
        let mut bytes = bytes.into_boxed_slice();
        let wanted = (size - offset).min(PAGE) as usize;
        if self.fs.read(view.handle, offset, &mut bytes)? != wanted {
            return Err(VfsError::Io("short page read".into()));
        }
        let epoch = Arc::new(());
        self.pages.insert(
            key,
            Page {
                bytes,
                state: State::Loading,
                pending: Some((view.handle, epoch.clone())),
            },
        );
        Ok(Ticket { key, epoch })
    }

    pub fn complete(&mut self, ticket: &Ticket, publish: bool) -> Result<(), VfsError> {
        self.ready()?;
        let page = self.pages.get_mut(&ticket.key).ok_or(VfsError::Stale)?;
        if !page
            .pending
            .as_ref()
            .is_some_and(|(_, epoch)| Arc::ptr_eq(epoch, &ticket.epoch))
        {
            return Err(VfsError::Stale);
        }
        if publish {
            page.pending = None;
            page.state = State::Clean;
        } else {
            self.pages.remove(&ticket.key);
        }
        Ok(())
    }

    /// The caller must revoke external aliases before reclaiming a page.
    pub fn evict(&mut self, view: &View, offset: u64) -> Result<(), VfsError> {
        let id = self.backing(view, false)?;
        if self.state(view, offset)? != State::Clean {
            return Err(VfsError::Busy);
        }
        self.pages.remove(&(id, offset));
        Ok(())
    }

    /// The borrow prevents a concurrent mutation of the resident backing.
    pub fn page(&self, view: &View, offset: u64) -> Result<&[u8], VfsError> {
        let id = self.backing(view, false)?;
        let p = self.pages.get(&(id, offset)).ok_or(VfsError::Stale)?;
        if p.state == State::Loading {
            return Err(VfsError::Busy);
        }
        Ok(&p.bytes)
    }

    pub fn state(&self, view: &View, offset: u64) -> Result<State, VfsError> {
        let id = self.backing(view, false)?;
        Ok(self.pages.get(&(id, offset)).ok_or(VfsError::Stale)?.state)
    }

    /// Handler-side model of a store under the kernel's exclusive lease.
    pub fn store(&mut self, view: &View, offset: u64, bytes: &[u8]) -> Result<(), VfsError> {
        let id = self.backing(view, true)?;
        let start = (offset % PAGE) as usize;
        if bytes.is_empty()
            || bytes.len() > PAGE_SIZE - start
            || offset
                .checked_add(bytes.len() as u64)
                .ok_or(VfsError::Invalid)?
                > self.size(id)?
        {
            return Err(VfsError::Invalid);
        }
        let p = self
            .pages
            .get_mut(&(id, offset - start as u64))
            .ok_or(VfsError::Stale)?;
        if p.state == State::Loading {
            return Err(VfsError::Busy);
        }
        p.bytes[start..start + bytes.len()].copy_from_slice(bytes);
        p.state = State::Dirty;
        Ok(())
    }

    /// Overlay resident bytes on the file read, including unflushed stores.
    pub fn read(
        &mut self,
        source: Handle,
        offset: u64,
        output: &mut [u8],
    ) -> Result<usize, VfsError> {
        let id = self.ordinary(source)?;
        let n = self.fs.read(source, offset, output)?;
        self.overlaps(id, offset, n, |p, from, to| {
            output[to].copy_from_slice(&p.bytes[from])
        });
        Ok(n)
    }

    fn overlaps(
        &mut self,
        id: ObjectId,
        offset: u64,
        n: usize,
        mut visit: impl FnMut(&mut Page, std::ops::Range<usize>, std::ops::Range<usize>),
    ) {
        let end = offset + n as u64;
        for (&(_, base), page) in self
            .pages
            .range_mut((id, offset - offset % PAGE)..(id, end))
        {
            if page.state == State::Loading {
                continue;
            }
            let start = offset.max(base);
            let stop = end.min(base.saturating_add(PAGE));
            visit(
                page,
                (start - base) as usize..(stop - base) as usize,
                (start - offset) as usize..(stop - offset) as usize,
            );
        }
    }

    pub fn write(
        &mut self,
        source: Handle,
        offset: u64,
        bytes: &[u8],
        now: Timespec,
    ) -> Result<usize, VfsError> {
        let id = self.ordinary(source)?;
        offset
            .checked_add(bytes.len() as u64)
            .ok_or(VfsError::Invalid)?;
        let result = self.fs.write(source, offset, bytes, now);
        let n = self.finish(result)?;
        if n != 0 {
            self.pages
                .retain(|(object, _), p| *object != id || p.state != State::Loading);
            self.overlaps(id, offset, n, |p, to, from| {
                p.bytes[to].copy_from_slice(&bytes[from])
            });
        }
        Ok(n)
    }

    /// Service the normal delayed-commit clock without writing dirty mapped pages.
    pub fn commit_if_due(&mut self, now: Timespec) -> Result<bool, VfsError> {
        self.ready()?;
        let result = self.fs.commit_if_due(now);
        self.finish(result)
    }

    pub fn truncate(&mut self, source: Handle, size: u64, now: Timespec) -> Result<(), VfsError> {
        let id = self.ordinary(source)?;
        let result = self.fs.truncate(source, size, now);
        self.finish(result)?;
        self.pages.retain(|(object, base), p| {
            if *object != id {
                return true;
            }
            if *base >= size || p.state == State::Loading {
                return false;
            }
            let keep = (size - *base).min(PAGE) as usize;
            p.bytes[keep..].fill(0);
            true
        });
        Ok(())
    }

    /// One admitted dirty interval, including the short final page. Refuse
    /// gaps rather than materialising holes or silently splitting a commit.
    pub fn sync(
        &mut self,
        view: &View,
        offset: u64,
        length: usize,
        now: Timespec,
    ) -> Result<(), VfsError> {
        let id = self.backing(view, true)?;
        if !offset.is_multiple_of(PAGE) || length == 0 || !length.is_multiple_of(PAGE_SIZE) {
            return Err(VfsError::Invalid);
        }
        if length > self.limits.writeback_bytes {
            return Err(VfsError::Limit("pager writeback budget exhausted"));
        }
        let end = offset.checked_add(length as u64).ok_or(VfsError::Invalid)?;
        let size = self.size(id)?;
        if end - PAGE >= size {
            return Err(VfsError::Invalid);
        }
        let mut dirty = false;
        for base in (offset..end).step_by(PAGE_SIZE) {
            let state = self.state(view, base)?;
            if state == State::Loading {
                return Err(VfsError::Busy);
            }
            dirty |= state == State::Dirty;
        }
        let mut stable = Vec::new();
        if dirty {
            let count = (end.min(size) - offset) as usize;
            stable
                .try_reserve_exact(count)
                .map_err(|_| VfsError::Limit("pager staging allocation"))?;
            for base in (offset..end).step_by(PAGE_SIZE) {
                if self.state(view, base)? != State::Dirty {
                    return Err(VfsError::NotSupported);
                }
                let n = (size - base).min(PAGE) as usize;
                stable.extend_from_slice(&self.page(view, base)?[..n]);
            }
        }
        let result = self.fs.checkpoint_data_window(now);
        self.finish(result)?;
        if dirty {
            let result = self.fs.keep_room(stable.len() as u64, now);
            self.finish(result)?;
            let block = u64::from(self.fs.statfs().block_size);
            let budget = FileEditLimits {
                max_blocks: (self.limits.writeback_bytes as u64 + offset % block).div_ceil(block),
                max_records: 64,
            };
            if self.size(id)? != size {
                return Err(VfsError::Stale);
            }
            if let Err(error) = self
                .fs
                .volume
                .write_file_at_atomic_cow(id, offset, &stable, now, budget)
            {
                if self.fs.volume.publication_state_uncertain() {
                    self.uncertain = true;
                    return Err(VfsError::PublicationUncertain {
                        object_id: id,
                        detail: error.to_string(),
                    });
                }
                return Err(error.into());
            }
            for (_, p) in self.pages.range_mut((id, offset)..(id, end)) {
                p.state = State::Published;
            }
        }
        self.fs.volume.sync()?;
        for (_, p) in self.pages.range_mut((id, offset)..(id, end)) {
            p.state = State::Clean;
        }
        Ok(())
    }
}
