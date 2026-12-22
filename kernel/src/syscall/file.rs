//! File system calls. File operations may block (console input, a sleeping
//! lock), so no spinlock is held across them: the open file is looked up,
//! the descriptor table unlocked, then the file used.

use super::{check_user, copy_from_user, copy_out, copy_to_user, user_path, Errno, SysResult};
use super::{EFAULT, EINTR, EINVAL, ENOTDIR, ENOTTY, ERANGE};
use crate::fs::{self, Kind, OpenFile, MAX_NAME};
use crate::task::{self, Process};
use alloc::sync::Arc;

/// Bytes moved per step. The console's lock keeps interrupts off, so device
/// writes go in small pieces; files take bigger ones.
const DEVICE_CHUNK: usize = 256;
const FILE_CHUNK: usize = 4096;

fn process() -> Result<Arc<Process>, Errno> {
    task::current_process().ok_or(EFAULT)
}

fn file(fd: u64) -> Result<Arc<OpenFile>, Errno> {
    Ok(process()?.files.lock().get(fd)?)
}

fn cwd() -> Result<alloc::string::String, Errno> {
    Ok(process()?.cwd.lock().clone())
}

fn chunk_for(file: &OpenFile) -> usize {
    if file.inode.kind() == Kind::File { FILE_CHUNK } else { DEVICE_CHUNK }
}

pub fn read(fd: u64, buf: u64, len: u64) -> SysResult {
    let file = file(fd)?;
    // Check before blocking, so input is never consumed and then lost.
    check_user(buf, len, true)?;
    let mut chunk = [0u8; FILE_CHUNK];
    let step = chunk_for(&file).min(FILE_CHUNK);
    let mut done = 0;
    while done < len {
        let want = (len - done).min(step as u64) as usize;
        let n = match file.read(&mut chunk[..want]) {
            Ok(n) => n,
            Err(_) if done > 0 => break,
            Err(e) => return Err(e.into()),
        };
        copy_to_user(buf + done, &chunk[..n])?;
        done += n as u64;
        // Devices return what they have; files are read until full or EOF.
        if n < want || file.inode.kind() != Kind::File {
            break;
        }
    }
    Ok(done)
}

pub fn write(fd: u64, buf: u64, len: u64) -> SysResult {
    let file = file(fd)?;
    check_user(buf, len, false)?;
    let mut chunk = [0u8; FILE_CHUNK];
    let step = chunk_for(&file);
    let mut done = 0;
    while done < len {
        let n = (len - done).min(step as u64) as usize;
        copy_from_user(&mut chunk[..n], buf + done)?;
        match file.write(&chunk[..n]) {
            Ok(written) => done += written as u64,
            Err(_) if done > 0 => break,
            Err(e) => return Err(e.into()),
        }
    }
    Ok(done)
}

pub fn open(path: u64, len: u64, flags: u64) -> SysResult {
    let path = user_path(path, len)?;
    let file = fs::open(&cwd()?, &path, flags)?;
    Ok(process()?.files.lock().insert(file, flags & fs::flags::CLOSE_ON_SPAWN != 0)?)
}

pub fn close(fd: u64) -> SysResult {
    let closed = process()?.files.lock().close(fd)?;
    drop(closed); // outside the table's lock
    Ok(0)
}

pub fn lseek(fd: u64, offset: i64, whence: u64) -> SysResult {
    Ok(file(fd)?.seek(offset, whence)?)
}

/// How a kind is numbered in Stat and readdir entries.
fn kind_code(kind: Kind) -> u8 {
    match kind {
        Kind::File => 1,
        Kind::Dir => 2,
        Kind::Device => 3,
        Kind::Pipe => 4,
    }
}

/// `struct Stat { kind: u64 (1 file, 2 directory, 3 device, 4 pipe),
/// size: u64, mtime: u64 (Unix seconds, 0 if unknown) }`
fn put_stat(inode: &Arc<dyn fs::Inode>, ptr: u64) -> SysResult {
    let mut out = [0u8; 24];
    out[..8].copy_from_slice(&(kind_code(inode.kind()) as u64).to_le_bytes());
    out[8..16].copy_from_slice(&inode.size().to_le_bytes());
    out[16..].copy_from_slice(&inode.mtime().to_le_bytes());
    copy_to_user(ptr, &out)?;
    Ok(0)
}

pub fn stat(path: u64, len: u64, ptr: u64) -> SysResult {
    let path = user_path(path, len)?;
    put_stat(&fs::lookup(&cwd()?, &path)?, ptr)
}

pub fn fstat(fd: u64, ptr: u64) -> SysResult {
    put_stat(&file(fd)?.inode, ptr)
}

/// One directory entry per call: a kind byte (as in Stat) then the name.
/// The buffer must hold the longest possible entry, 1 + MAX_NAME bytes, so
/// an entry is never consumed without being delivered.
pub fn readdir(fd: u64, buf: u64, len: u64) -> SysResult {
    if len < 1 + MAX_NAME as u64 {
        return Err(EINVAL);
    }
    let file = file(fd)?;
    if file.inode.kind() != Kind::Dir {
        return Err(ENOTDIR);
    }
    check_user(buf, len, true)?;
    match file.next_entry()? {
        None => Ok(0),
        Some((name, kind)) => {
            let mut out = alloc::vec::Vec::with_capacity(1 + name.len());
            out.push(kind_code(kind));
            out.extend_from_slice(name.as_bytes());
            copy_out(&out, buf, len)
        }
    }
}

pub fn mkdir(path: u64, len: u64) -> SysResult {
    let path = user_path(path, len)?;
    fs::mkdir(&cwd()?, &path)?;
    Ok(0)
}

pub fn unlink(path: u64, len: u64) -> SysResult {
    let path = user_path(path, len)?;
    fs::unlink(&cwd()?, &path)?;
    Ok(0)
}

pub fn chdir(path: u64, len: u64) -> SysResult {
    let path = user_path(path, len)?;
    let process = process()?;
    let target = fs::canonical(&process.cwd.lock().clone(), &path)?;
    if fs::lookup("/", &target)?.kind() != Kind::Dir {
        return Err(ENOTDIR);
    }
    *process.cwd.lock() = target;
    Ok(0)
}

pub fn getcwd(buf: u64, len: u64) -> SysResult {
    let cwd = cwd()?;
    if (cwd.len() as u64) > len {
        return Err(ERANGE);
    }
    copy_out(cwd.as_bytes(), buf, len)
}

/// `flags` is 0 or CLOSE_ON_SPAWN (like F_DUPFD_CLOEXEC).
pub fn dup(fd: u64, flags: u64) -> SysResult {
    if flags & !fs::flags::CLOSE_ON_SPAWN != 0 {
        return Err(EINVAL);
    }
    let process = process()?;
    let mut files = process.files.lock();
    let file = files.get(fd)?;
    Ok(files.insert(file, flags != 0)?)
}

pub fn dup2(fd: u64, new_fd: u64) -> SysResult {
    let process = process()?;
    let replaced = {
        let mut files = process.files.lock();
        let file = files.get(fd)?;
        if fd == new_fd {
            return Ok(new_fd);
        }
        files.insert_at(new_fd, file)?
    };
    drop(replaced); // closed outside the table's lock
    Ok(new_fd)
}

/// A new pipe: `fds[0]` reads, `fds[1]` writes. `flags` may be
/// CLOSE_ON_SPAWN (O_CLOEXEC) for both ends.
pub fn pipe(fds: u64, flags: u64) -> SysResult {
    if flags & !fs::flags::CLOSE_ON_SPAWN != 0 {
        return Err(EINVAL);
    }
    let cloexec = flags != 0;
    check_user(fds, 16, true)?;
    let (read_end, write_end) = fs::pipe::new();
    let process = process()?;
    let (r, w) = {
        let mut files = process.files.lock();
        let r = files.insert(OpenFile::new(read_end, true, false, false), cloexec)?;
        match files.insert(OpenFile::new(write_end, false, true, false), cloexec) {
            Ok(w) => (r, w),
            Err(e) => {
                let _ = files.close(r);
                return Err(e.into());
            }
        }
    };
    let mut out = [0u8; 16];
    out[..8].copy_from_slice(&r.to_le_bytes());
    out[8..].copy_from_slice(&w.to_le_bytes());
    copy_to_user(fds, &out)?;
    Ok(0)
}

pub fn rename(old: u64, old_len: u64, new: u64, new_len: u64) -> SysResult {
    let (old, new) = (user_path(old, old_len)?, user_path(new, new_len)?);
    fs::rename(&cwd()?, &old, &new)?;
    Ok(0)
}

/// `[block_size, total_blocks, free_blocks, total_inodes, free_inodes]` of
/// the filesystem `path` is on (devices and pipes report the root's).
pub fn statfs(path: u64, len: u64, ptr: u64) -> SysResult {
    let path = user_path(path, len)?;
    let inode = fs::lookup(&cwd()?, &path)?;
    let stats = match inode.fs_stats() {
        Some(stats) => stats,
        None => fs::lookup("/", "/")?.fs_stats().ok_or(EINVAL)?,
    };
    let fields = [stats.block_size, stats.total_blocks, stats.free_blocks, stats.total_inodes, stats.free_inodes];
    let mut out = [0u8; 40];
    for (i, v) in fields.iter().enumerate() {
        out[i * 8..i * 8 + 8].copy_from_slice(&v.to_le_bytes());
    }
    copy_to_user(ptr, &out)?;
    Ok(0)
}

/// Most descriptors one `poll` may watch.
const MAX_POLL_FDS: u64 = 1024;

/// `poll(fds, n, timeout_ms)`: Linux's, on `n` `struct pollfd { i32 fd;
/// i16 events; i16 revents; }` at `fds`. Waits until one of the files is
/// ready for what its entry asks, for at most `timeout_ms` (negative: no
/// limit; 0: just look), and returns how many entries have `revents` set.
/// POLLERR, POLLHUP and POLLNVAL (a descriptor that isn't open) are always
/// reported; entries with a negative fd are skipped.
pub fn poll(fds: u64, n: u64, timeout_ms: u64) -> SysResult {
    use fs::poll::{changed_since, POLLERR, POLLHUP, POLLIN, POLLNVAL, POLLOUT};
    const POLLRDNORM: u16 = 0x40;
    const POLLWRNORM: u16 = 0x100;
    if n > MAX_POLL_FDS {
        return Err(EINVAL);
    }
    let mut raw = alloc::vec![0u8; n as usize * 8];
    if n > 0 {
        copy_from_user(&mut raw, fds)?;
        check_user(fds, n * 8, true)?;
    }
    // Each entry's file: None for a skipped one, Some(Err) for a bad fd.
    let files: alloc::vec::Vec<Option<Result<Arc<OpenFile>, ()>>> = {
        let process = process()?;
        let table = process.files.lock();
        raw.chunks_exact(8)
            .map(|e| {
                let fd = i32::from_le_bytes(e[..4].try_into().unwrap());
                (fd >= 0).then(|| table.get(fd as u64).map_err(drop))
            })
            .collect()
    };
    let timeout = timeout_ms as i64;
    let deadline = (timeout > 0).then(|| task::uptime_ms().saturating_add(timeout as u64));
    let mut last_look = timeout == 0;
    loop {
        let seen = *fs::poll::CHANGES.lock();
        let mut ready = 0;
        for (entry, file) in raw.chunks_exact_mut(8).zip(&files) {
            let events = u16::from_le_bytes(entry[4..6].try_into().unwrap());
            let revents = match file {
                None => 0,
                Some(Err(())) => POLLNVAL,
                Some(Ok(file)) => {
                    let mut now = file.inode.poll();
                    if now & POLLIN != 0 {
                        now |= POLLRDNORM;
                    }
                    if now & POLLOUT != 0 {
                        now |= POLLWRNORM;
                    }
                    now & (events | POLLERR | POLLHUP)
                }
            };
            entry[6..8].copy_from_slice(&revents.to_le_bytes());
            ready += (revents != 0) as u64;
        }
        if ready > 0 || last_look {
            copy_to_user(fds, &raw)?;
            return Ok(ready);
        }
        let guard = fs::poll::CHANGES.lock();
        if changed_since(&guard, seen) {
            continue;
        }
        let woken = match deadline {
            None => fs::poll::POLLERS.wait_interruptible(guard).map(drop).map_err(|_| task::Cut::Interrupted),
            Some(at) => fs::poll::POLLERS.wait_until(guard, at).map(drop),
        };
        match woken {
            Ok(()) => {}
            Err(task::Cut::Interrupted) => return Err(EINTR),
            Err(task::Cut::TimedOut) => last_look = true,
        }
    }
}

/// The console's mode (`keyboard::mode`), through a descriptor for it.
pub fn tty_mode(fd: u64, mode: u64) -> SysResult {
    let file = process()?.files.lock().get(fd)?;
    if file.inode.as_any().downcast_ref::<fs::dev::Console>().is_none() {
        return Err(ENOTTY);
    }
    let new = (mode != u64::MAX).then_some(mode).map(|m| u32::try_from(m).map_err(|_| EINVAL)).transpose()?;
    crate::drivers::keyboard::mode(new).map(u64::from).map_err(|()| EINVAL)
}
