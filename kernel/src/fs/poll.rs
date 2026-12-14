//! Waiting for any of several files to become ready (`poll`).
//!
//! Files say whether they could be read or written now without blocking
//! (`Inode::poll`). Whatever can change that for a file that blocks (a pipe
//! gaining data or room or losing its other end, a key press) calls
//! `changed()`, which wakes every poller to look again. One queue for the
//! whole system is cheap enough with this few blocking file kinds, and
//! can't miss a wake-up: a poller checks the files after reading the change
//! count and only sleeps if the count hasn't moved since, checked under the
//! lock it sleeps with.

use crate::sync::SpinLock;
use crate::task::WaitQueue;

/// Linux's poll event bits.
pub const POLLIN: u16 = 0x1;
pub const POLLOUT: u16 = 0x4;
pub const POLLERR: u16 = 0x8;
pub const POLLHUP: u16 = 0x10;
pub const POLLNVAL: u16 = 0x20;

/// Bumped by every change; pollers sleep on `POLLERS` with it locked.
pub static CHANGES: SpinLock<u64> = SpinLock::new(0);
pub static POLLERS: WaitQueue = WaitQueue::new();

/// Whether `changed()` has run since the count was `seen`.
pub fn changed_since(count: &u64, seen: u64) -> bool {
    *count != seen
}

/// Some file's readiness may have changed. Safe from interrupt handlers;
/// don't call it with the scheduler lock held.
pub fn changed() {
    *CHANGES.lock() += 1;
    POLLERS.wake_all();
}
