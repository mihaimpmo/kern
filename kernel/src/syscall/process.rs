//! Process system calls: spawn, exec, threads, wait, and process
//! information.

use super::{check_user, copy_from_user, copy_out, copy_to_user, user_bytes, user_path, Errno, SysResult, SyscallFrame};
use super::{E2BIG, EAGAIN, ECHILD, EFAULT, EINTR, EINVAL, ENOMEM, ENOTDIR, EPERM, ESRCH};
use crate::fs::{self, Kind};
use crate::mm::vmm::USER_END;
use crate::arch::smp;
use crate::drivers::{keyboard, rtc};
use crate::mm::pmm;
use crate::task::{self, exec, signal, Inherit, KillError, KillTarget, SpawnError, ThreadError, WaitError, WaitFor};
use core::sync::atomic::Ordering;
use alloc::{format, string::String, vec, vec::Vec};
use core::fmt::Write;

impl From<SpawnError> for Errno {
    fn from(e: SpawnError) -> Errno {
        match e {
            SpawnError::Fs(e) => e.into(),
            SpawnError::Load(e) => e.into(),
            SpawnError::Interrupted => EINTR,
        }
    }
}

/// Start the program at `path` (a bare name means /bin/name) with `argc`
/// arguments; it inherits our file descriptors and working directory, as
/// changed by `count` file actions at `actions` (see `apply_actions`).
pub fn spawn(path: u64, path_len: u64, argv: u64, argc: u64, actions: u64, count: u64) -> SysResult {
    let path = user_path(path, path_len)?;
    let args = user_args(argv, argc)?;
    let args: Vec<&[u8]> = args.iter().map(|a| a.as_slice()).collect();

    let me = task::current_process().ok_or(EFAULT)?;
    let mut inherit = Inherit::new(me.files.lock().copy_all(), me.cwd.lock().clone(), me.pgid.load(Ordering::Relaxed));
    drop(me);
    apply_actions(&mut inherit, actions, count)?;
    drop(inherit.files.take_close_on_spawn());
    match task::spawn_program(&path, &args, Some(task::current_pid()), inherit) {
        Ok(pid) => Ok(pid),
        Err(e @ SpawnError::Load(why)) => {
            kprintln!("\x1b[91m[kernel] cannot start {}: {}\x1b[0m", path, why);
            Err(e.into())
        }
        Err(e) => Err(e.into()),
    }
}

/// Spawn file actions, posix_spawn's: records of five u64s, (kind, fd,
/// arg, path, path_len), applied in order to what the child inherits.
const ACTION_CLOSE: u64 = 1; // close fd (not an error if it isn't open)
const ACTION_DUP2: u64 = 2; // fd = dup2(arg); arg == fd clears close-on-spawn
const ACTION_OPEN: u64 = 3; // fd = open(path, flags: arg)
const ACTION_CHDIR: u64 = 4; // chdir(path)
const ACTION_SETPGID: u64 = 5; // process group arg (0: a new one, the child's pid)
const ACTION_SIGMASK: u64 = 6; // start with signal mask arg (default: nothing blocked)
const ACTION_SIGIGNORE: u64 = 7; // start ignoring the signals in arg (default: none)
const ACTION_ENV: u64 = 8; // add path (NAME=value) to the environment (default: empty)
const ACTION_BYTES: usize = 40;
const MAX_ACTIONS: u64 = 64 + exec::MAX_ENV as u64;

fn apply_actions(inherit: &mut Inherit, actions: u64, count: u64) -> Result<(), Errno> {
    if count == 0 {
        return Ok(());
    }
    if count > MAX_ACTIONS {
        return Err(E2BIG);
    }
    let mut raw = vec![0u8; count as usize * ACTION_BYTES];
    copy_from_user(&mut raw, actions)?;
    for record in raw.chunks_exact(ACTION_BYTES) {
        let word = |i: usize| u64::from_le_bytes(record[i * 8..i * 8 + 8].try_into().unwrap());
        let (kind, fd, arg) = (word(0), word(1), word(2));
        let path = || user_path(word(3), word(4));
        // Files replaced or closed here are the parent's too, so dropping
        // them closes nothing; no locks are held anyway.
        match kind {
            ACTION_CLOSE => drop(inherit.files.close(fd)),
            ACTION_DUP2 if fd == arg => inherit.files.set_close_on_spawn(fd, false)?,
            ACTION_DUP2 => {
                let file = inherit.files.get(arg)?;
                drop(inherit.files.insert_at(fd, file)?);
            }
            ACTION_OPEN => {
                let file = fs::open(&inherit.cwd, &path()?, arg)?;
                drop(inherit.files.insert_at(fd, file)?);
                inherit.files.set_close_on_spawn(fd, arg & fs::flags::CLOSE_ON_SPAWN != 0)?;
            }
            ACTION_CHDIR => {
                let target = fs::canonical(&inherit.cwd, &path()?)?;
                if fs::lookup("/", &target)?.kind() != Kind::Dir {
                    return Err(ENOTDIR);
                }
                inherit.cwd = target;
            }
            ACTION_SETPGID => inherit.pgid = arg,
            ACTION_SIGMASK => inherit.blocked = arg,
            ACTION_SIGIGNORE if arg >> signal::MAX != 0 => return Err(EINVAL),
            ACTION_SIGIGNORE => inherit.ignored = arg,
            ACTION_ENV => inherit.env.push(user_bytes(word(3), word(4), exec::MAX_ENV_BYTES, E2BIG)?),
            _ => return Err(EINVAL),
        }
    }
    Ok(())
}

/// `argc` (pointer, length) pairs at `argv`, copied in.
fn user_args(argv: u64, argc: u64) -> Result<Vec<Vec<u8>>, Errno> {
    user_strings(argv, argc, exec::MAX_ARGS)
}

/// `count` (pointer, length) pairs at `at`, at most `max` of them.
fn user_strings(at: u64, count: u64, max: usize) -> Result<Vec<Vec<u8>>, Errno> {
    let (argv, argc) = (at, count);
    if argc > max as u64 {
        return Err(E2BIG);
    }
    if argc == 0 {
        return Ok(Vec::new());
    }
    let mut pairs = vec![0u8; argc as usize * 16];
    copy_from_user(&mut pairs, argv)?;
    let mut args = Vec::with_capacity(argc as usize);
    for pair in pairs.chunks_exact(16) {
        let ptr = u64::from_le_bytes(pair[..8].try_into().unwrap());
        let len = u64::from_le_bytes(pair[8..].try_into().unwrap());
        args.push(user_bytes(ptr, len, exec::MAX_ARG_BYTES, E2BIG)?);
    }
    Ok(args)
}

/// Replace our program with the one at `path` (resolved like `spawn`'s).
/// On success the system call "returns" into the new program's entry point,
/// with every register zeroed; on failure the old program gets the error.
///
/// The new program's environment is `envc` (pointer, length) pairs at
/// `envp`, NAME=value strings.
pub fn exec(f: &mut SyscallFrame, path: u64, path_len: u64, argv: u64, argc: u64, envp: u64, envc: u64) -> SysResult {
    let path = user_path(path, path_len)?;
    let args = user_args(argv, argc)?;
    let args: Vec<&[u8]> = args.iter().map(|a| a.as_slice()).collect();
    let env = user_strings(envp, envc, exec::MAX_ENV)?;
    let env: Vec<&[u8]> = env.iter().map(|a| a.as_slice()).collect();
    let (entry, stack) = match task::exec_current(&path, &args, &env) {
        Ok(start) => start,
        Err(e @ SpawnError::Load(why)) => {
            kprintln!("\x1b[91m[kernel] cannot exec {}: {}\x1b[0m", path, why);
            return Err(e.into());
        }
        Err(e) => return Err(e.into()),
    };
    *f = SyscallFrame {
        r15: 0, r14: 0, r13: 0, r12: 0, rbp: 0, rbx: 0, r9: 0, r8: 0, r10: 0, rdx: 0, rsi: 0, rdi: 0,
        r11: 0, rcx: 0, rax: 0,
        rip: entry, cs: f.cs, rflags: 0x202, rsp: stack, ss: f.ss,
    };
    Ok(0)
}

/// A new thread in this process; see `task::spawn_thread`.
pub fn thread_create(rip: u64, rsp: u64, arg: u64, tls: u64, exit_word: u64) -> SysResult {
    // Entering user mode at a non-canonical address would fault in ring 0.
    if rip >= USER_END || rsp >= USER_END || tls >= USER_END || exit_word % 4 != 0 {
        return Err(EINVAL);
    }
    task::spawn_thread(rip, rsp, arg, tls, exit_word).map_err(|e| match e {
        ThreadError::NoMemory => ENOMEM,
        ThreadError::Exiting => EAGAIN,
    })
}

/// Point FS at this thread's thread-local storage.
pub fn set_fs_base(addr: u64) -> SysResult {
    if addr >= USER_END {
        return Err(EINVAL);
    }
    task::set_fs_base(addr);
    Ok(0)
}

/// For `wait`: return 0 instead of blocking.
const WNOHANG: u64 = 1;

/// Collect child `pid` once it ends (-1: any child, 0: any in our process
/// group, -g: any in group g); returns its pid, or 0 with WNOHANG if none
/// has ended yet.
pub fn wait(pid: u64, code_ptr: u64, flags: u64) -> SysResult {
    if flags & !WNOHANG != 0 {
        return Err(EINVAL);
    }
    let which = match pid as i64 {
        -1 => WaitFor::Any,
        0 => WaitFor::Group(0),
        p if p < 0 => WaitFor::Group(p.unsigned_abs()),
        p => WaitFor::Child(p as u64),
    };
    // Check first: once the child is collected its exit code can't be put back.
    check_user(code_ptr, 8, true)?;
    let ended = task::wait(which, flags & WNOHANG == 0).map_err(|e| match e {
        WaitError::NotChild => ECHILD,
        WaitError::Interrupted => EINTR,
    })?;
    match ended {
        Some((pid, status)) => {
            copy_to_user(code_ptr, &status.encode().to_le_bytes())?;
            Ok(pid)
        }
        None => Ok(0),
    }
}

pub fn try_wait(code_ptr: u64) -> SysResult {
    check_user(code_ptr, 8, true)?;
    match task::try_wait_any() {
        Some((pid, status)) => {
            copy_to_user(code_ptr, &status.encode().to_le_bytes())?;
            Ok(pid)
        }
        None => Ok(0),
    }
}

pub fn sysinfo(buf: u64) -> SysResult {
    let (free, total) = pmm::stats();
    let (shootdowns, remote_flushes, user_shootdowns) = crate::arch::tlb::stats();
    let fields = [
        total,
        free,
        task::uptime_ms(),
        task::list().len() as u64,
        smp::online() as u64,
        crate::mm::kstack::mapped(),
        shootdowns,
        remote_flushes,
        user_shootdowns,
    ];
    let mut out = [0u8; 72];
    for (i, v) in fields.iter().enumerate() {
        out[i * 8..i * 8 + 8].copy_from_slice(&v.to_le_bytes());
    }
    copy_to_user(buf, &out)?;
    Ok(0)
}

pub fn ps(buf: u64, len: u64) -> SysResult {
    let mut text = String::new();
    let _ = writeln!(text, "  PID  PPID  STATE     CPU  NAME");
    for t in task::list() {
        // A thread other than the first shows its process instead.
        let ppid = match t.parent {
            _ if t.tgid != t.pid => format!("t{}", t.tgid),
            Some(p) => format!("{}", p),
            None => String::from("-"),
        };
        let cpu = t.cpu.map_or(String::from("-"), |c| format!("{}", c));
        let state = format!("{:?}", t.state);
        let _ = writeln!(text, "{:>5} {:>5}  {:<9} {:>3}  {}", t.pid, ppid, state, cpu, t.name);
    }
    copy_out(text.as_bytes(), buf, len)
}

/// `pid` > 0: that process; < 0: the process group -pid; 0: our own group.
pub fn kill(pid: u64, sig: u64) -> SysResult {
    if sig == 0 || sig > signal::MAX as u64 {
        return Err(EINVAL);
    }
    let pid = pid as i64;
    let target = match pid {
        0 => KillTarget::Group(task::current_process().ok_or(EFAULT)?.pgid.load(Ordering::Relaxed)),
        p if p < 0 => KillTarget::Group(p.unsigned_abs()),
        p => KillTarget::Process(p as u64),
    };
    task::kill(target, sig as u8, Some(task::current_pid())).map_err(kill_errno)?;
    Ok(0)
}

fn kill_errno(e: KillError) -> super::Errno {
    match e {
        KillError::NotFound => ESRCH,
        KillError::Init => EPERM,
    }
}

/// Move process `pid` (0: ourselves) into group `pgid` (0: a new group
/// named after `pid`).
pub fn setpgid(pid: u64, pgid: u64) -> SysResult {
    let pid = if pid == 0 { task::current_pid() } else { pid };
    let pgid = if pgid == 0 { pid } else { pgid };
    task::set_process_group(pid, pgid).map_err(kill_errno)?;
    Ok(0)
}

/// Which process group Ctrl+C interrupts (0: none).
pub fn set_foreground(pgid: u64) -> SysResult {
    keyboard::set_foreground(pgid);
    Ok(0)
}

/// Milliseconds since 1970-01-01 UTC (0 if the clock couldn't be read).
pub fn time_ms() -> SysResult {
    Ok(rtc::now_ms(task::uptime_ms()))
}

/// `thread_interrupt(tid)`: see `task::interrupt_thread`.
pub fn interrupt_thread(tid: u64) -> SysResult {
    task::interrupt_thread(tid).map(|()| 0).map_err(|_| ESRCH)
}
