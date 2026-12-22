//! init: the first user program, and the shell.
//!
//! A line is a pipeline: commands separated by `|`, each a list of words.
//! The first command may read from a file (`< file`), the last may write to
//! one (`> file`, `>> file` to append), and a trailing `&` runs the whole
//! pipeline in the background. A word that isn't a builtin is a program: a
//! path, or a name in /bin.
//!
//! Each pipeline runs as its own process group. While it runs in the
//! foreground the console sends Ctrl+C to that group (SIGINT); at the
//! prompt, Ctrl+C just abandons the line.
//!
//! Variables: `NAME=value` sets one, `$NAME` or `${NAME}` is replaced by
//! its value before the line is split into words (`$?` by the last exit
//! code), and `NAME=value cmd` sets it for that command only. Every
//! variable is in the environment of the programs the shell starts; there
//! is no separate `export` step, though `export NAME=value` works too, and
//! `export` alone lists them. `unset NAME` removes one.
//!
//! The same program is also /bin/sh: `sh -c 'line'` runs one line and exits
//! with the status of its last command (128 + signal if it was killed),
//! which is how C's `system()` and `popen()` run commands. There the
//! commands stay in the caller's process group, and the console's
//! foreground group is left alone. It starts with the caller's environment.

#![no_std]
#![no_main]

extern crate alloc;

use alloc::{format, string::String, vec::Vec};
use ulib::fs::{self, flags, Fd};
use ulib::{print, println, Errno, ExitStatus, Pid};

const HELP: &str = "\
builtins:
  help                this text
  cd [dir]            change directory (default /)
  pwd                 print the working directory
  mem                 memory usage
  uptime              time since boot
  history             recent commands (Up/Down recall them)
  clear               clear the screen
  exec cmd args       replace the shell with a program (for pid 1, the
                      system stops when that program ends)
  export [NAME=value] set a variable (or list them); NAME=value works too
  unset NAME          remove a variable
programs (in /bin; try `ls /bin`):
  echo, cat, ls, mkdir, rm, mv, wc, df, env, ps, kill, sleep, date, hello,
  spin, crash, selftest, lua
running:
  cmd args            run and wait; Ctrl+C interrupts it
  cmd args &          run in the background
  a | b | c           pipe each command's output into the next
  cmd < in > out      read from / write to files; >> appends
  $NAME, ${NAME}, $?  a variable's value; the last exit code
  NAME=value cmd      run cmd with a variable set for it only";

const HISTORY_SIZE: usize = 100;
const CTRL_C: u8 = 3;

#[no_mangle]
fn main() -> i32 {
    let args: Vec<&str> = ulib::args().collect();
    if args.get(1) == Some(&"-c") {
        // The line is one argument (from C), or, typed at this shell, which
        // has no quoting, the rest of the words.
        return match args.len() {
            0..=2 => {
                println!("sh: -c needs a command");
                2
            }
            _ => {
                let mut sh = Shell::new(false);
                run_line(&mut sh, &args[2..].join(" "))
            }
        };
    }
    println!("\x1b[96mWelcome to Kern.\x1b[0m Type 'help' for commands.\n");
    let mut sh = Shell::new(true);
    loop {
        let line = read_line(&prompt(), &sh.history);
        let line = line.trim();
        if !line.is_empty() && sh.history.last().map_or(true, |last| last != line) {
            if sh.history.len() == HISTORY_SIZE {
                sh.history.remove(0);
            }
            sh.history.push(String::from(line));
        }
        let line = sh.expand(line);
        match parse(&line) {
            Ok(Some(pipeline)) => sh.status = run(&mut sh, &pipeline),
            Ok(None) => {}
            Err(why) => {
                println!("syntax error: {}", why);
                sh.status = 2;
            }
        }
        while let Some((pid, status)) = ulib::try_wait() {
            println!("[{}] done ({})", pid, status);
        }
    }
}

/// `sh -c line`: the exit code for how the line's last command ended.
fn run_line(sh: &mut Shell, line: &str) -> i32 {
    let line = sh.expand(line);
    match parse(&line) {
        Ok(Some(pipeline)) => run(sh, &pipeline),
        Ok(None) => 0,
        Err(why) => {
            println!("sh: syntax error: {}", why);
            2
        }
    }
}

/// The shell's state.
struct Shell {
    history: Vec<String>,
    /// Variables, as NAME=value: the environment of every program started.
    vars: Vec<String>,
    /// The last pipeline's exit code, for `$?`.
    status: i32,
    /// Job control: each pipeline in its own process group, which gets the
    /// console's Ctrl+C (the interactive shell; not `sh -c`).
    jobs: bool,
}

impl Shell {
    fn new(jobs: bool) -> Shell {
        let vars = ulib::env().filter(|v| assignment(v).is_some()).map(String::from).collect();
        Shell { history: Vec::new(), vars, status: 0, jobs }
    }

    fn get(&self, name: &str) -> Option<&str> {
        self.vars.iter().find_map(|v| v.strip_prefix(name)?.strip_prefix('='))
    }

    fn set(&mut self, var: &str) {
        let Some((name, _)) = assignment(var) else { return };
        self.unset(name);
        self.vars.push(String::from(var));
    }

    fn unset(&mut self, name: &str) {
        self.vars.retain(|v| assignment(v).map_or(true, |(n, _)| n != name));
    }

    /// Replace `$NAME`, `${NAME}` and `$?`; an unknown variable is empty,
    /// and a `$` that starts none of those stays.
    fn expand(&self, line: &str) -> String {
        let mut out = String::new();
        let mut rest = line;
        while let Some(at) = rest.find('$') {
            out.push_str(&rest[..at]);
            let after = &rest[at + 1..];
            let (name, len) = if after.starts_with('?') {
                ("?", 1)
            } else if let Some(braced) = after.strip_prefix('{') {
                match braced.find('}') {
                    Some(end) if is_name(&braced[..end]) => (&braced[..end], end + 2),
                    _ => ("", 0),
                }
            } else {
                let end = after.find(|c: char| !(c.is_ascii_alphanumeric() || c == '_')).unwrap_or(after.len());
                if is_name(&after[..end]) { (&after[..end], end) } else { ("", 0) }
            };
            if len == 0 {
                out.push('$');
            } else if name == "?" {
                out.push_str(&format!("{}", self.status));
            } else {
                out.push_str(self.get(name).unwrap_or(""));
            }
            rest = &after[len..];
        }
        out.push_str(rest);
        out
    }
}

/// A variable name: letters, digits and `_`, not starting with a digit.
fn is_name(s: &str) -> bool {
    !s.is_empty() && !s.starts_with(|c: char| c.is_ascii_digit()) && s.chars().all(|c| c.is_ascii_alphanumeric() || c == '_')
}

/// NAME=value: (NAME, value).
fn assignment(word: &str) -> Option<(&str, &str)> {
    let (name, value) = word.split_once('=')?;
    is_name(name).then_some((name, value))
}

fn prompt() -> String {
    let mut buf = [0u8; 256];
    let cwd = fs::getcwd(&mut buf).unwrap_or("?");
    format!("\x1b[92mkern\x1b[0m:\x1b[94m{}\x1b[0m> ", cwd)
}

// ---------------------------------------------------------------- input

/// Where we are inside an ANSI escape sequence sent by the keyboard driver.
enum Escape {
    None,
    Esc,
    Csi,
}

/// Read a command line, edited here: the console is put in raw mode (keys
/// as they arrive, not shown) meanwhile, and back to what programs expect
/// (canonical, with echo) after.
fn read_line(prompt: &str, history: &[String]) -> String {
    let old = ulib::tty_mode(ulib::STDIN, Some(0));
    let line = edit_line(prompt, history);
    if old.is_ok() {
        let _ = ulib::tty_mode(ulib::STDIN, Some(ulib::TTY_CANONICAL | ulib::TTY_ECHO));
    }
    line
}

/// Line editing: echo typed keys, handle backspace, Up/Down for history,
/// stop at Enter.
fn edit_line(prompt: &str, history: &[String]) -> String {
    print!("{}", prompt);
    let mut line = String::new();
    // Position in the history; history.len() means the line being typed,
    // which is kept in `draft` while browsing older entries.
    let mut pos = history.len();
    let mut draft = String::new();
    let mut escape = Escape::None;
    let mut keys = [0u8; 16];
    loop {
        let n = ulib::read(ulib::STDIN, &mut keys).unwrap_or(0);
        for &c in &keys[..n] {
            match escape {
                Escape::Esc if c == b'[' => {
                    escape = Escape::Csi;
                    continue;
                }
                Escape::Esc => escape = Escape::None, // lone Esc: handle `c` normally
                Escape::Csi => {
                    escape = Escape::None;
                    let target = match c {
                        b'A' if pos > 0 => pos - 1,
                        b'B' if pos < history.len() => pos + 1,
                        _ => continue, // other keys (left/right) are ignored
                    };
                    if pos == history.len() {
                        draft = line.clone();
                    }
                    pos = target;
                    line = if pos == history.len() { draft.clone() } else { history[pos].clone() };
                    // Redraw the whole line: back to column 0, clear, prompt, text.
                    print!("\r\x1b[K{}{}", prompt, line);
                    continue;
                }
                Escape::None => {}
            }
            match c {
                b'\n' | b'\r' => {
                    println!();
                    return line;
                }
                CTRL_C => {
                    // Nothing runs in the foreground at the prompt, so the
                    // key arrives here: abandon the line.
                    println!("^C");
                    return String::new();
                }
                0x08 | 0x7f => {
                    if line.pop().is_some() {
                        print!("\x08 \x08");
                    }
                }
                0x1b => escape = Escape::Esc,
                0x20..=0x7e => {
                    line.push(c as char);
                    print!("{}", c as char);
                }
                _ => {}
            }
        }
    }
}

// --------------------------------------------------------------- parsing

struct Pipeline<'a> {
    /// The words of each command, in order.
    commands: Vec<Vec<&'a str>>,
    stdin: Option<&'a str>,
    /// File, and whether to append.
    stdout: Option<(&'a str, bool)>,
    background: bool,
}

/// None for an empty line.
fn parse(line: &str) -> Result<Option<Pipeline<'_>>, &'static str> {
    let mut p = Pipeline { commands: Vec::new(), stdin: None, stdout: None, background: false };
    for (i, part) in line.split('|').enumerate() {
        if i > 0 && p.stdout.is_some() {
            return Err("only the last command can write to a file");
        }
        if p.background {
            return Err("& must come last");
        }
        let mut words = Vec::new();
        let mut tokens = part.split_ascii_whitespace().peekable();
        while let Some(token) = tokens.next() {
            // `> file` and `>file` both work.
            let (op, rest) = if let Some(rest) = token.strip_prefix(">>") {
                (">>", rest)
            } else if let Some(rest) = token.strip_prefix('>') {
                (">", rest)
            } else if let Some(rest) = token.strip_prefix('<') {
                ("<", rest)
            } else if token == "&" {
                if tokens.peek().is_some() {
                    return Err("& must come last");
                }
                p.background = true;
                continue;
            } else {
                words.push(token);
                continue;
            };
            let file = if rest.is_empty() { tokens.next().ok_or("missing file name after redirection")? } else { rest };
            if op == "<" {
                if i > 0 {
                    return Err("only the first command can read from a file");
                }
                p.stdin = Some(file);
            } else {
                p.stdout = Some((file, op == ">>"));
            }
        }
        if words.len() > ulib::MAX_ARGS {
            return Err("too many words");
        }
        p.commands.push(words);
    }
    if p.commands.iter().all(|c| c.is_empty()) && p.stdin.is_none() && p.stdout.is_none() && !p.background {
        return Ok(None);
    }
    if p.commands.iter().any(|c| c.is_empty()) {
        return Err("empty command");
    }
    Ok(Some(p))
}

// --------------------------------------------------------------- running

/// Points fds 0/1 elsewhere while it lives; puts them back when dropped.
/// Builtins print through fd 1 like programs do, and a spawned child gets
/// its own copy of the descriptors, so this works for both.
struct FdSwap {
    saved: Vec<(Fd, Fd)>, // (target fd, saved original)
}

impl FdSwap {
    fn new() -> FdSwap {
        FdSwap { saved: Vec::new() }
    }

    /// Make `target` refer to `fd`'s open file.
    fn point(&mut self, target: Fd, fd: Fd) -> Result<(), Errno> {
        // Close-on-spawn: the saved copy must not leak into children.
        let saved = fs::dup(target, flags::CLOSE_ON_SPAWN)?;
        let _ = fs::dup2(fd, target);
        self.saved.push((target, saved));
        Ok(())
    }
}

impl Drop for FdSwap {
    fn drop(&mut self) {
        for &(target, saved) in self.saved.iter().rev() {
            let _ = fs::dup2(saved, target);
            let _ = fs::close(saved);
        }
    }
}

/// Open the pipeline's redirection files: (stdin, stdout). Close-on-spawn,
/// so only the command they're meant for gets them (as fd 0 or 1).
fn open_redirections(p: &Pipeline) -> Result<(Option<Fd>, Option<Fd>), String> {
    let stdin = match p.stdin {
        Some(path) => Some(fs::open(path, flags::READ_ONLY | flags::CLOSE_ON_SPAWN).map_err(|e| format!("{}: {}", path, e))?),
        None => None,
    };
    let stdout = match p.stdout {
        Some((path, append)) => {
            let mode = flags::WRITE_ONLY | flags::CREATE | flags::CLOSE_ON_SPAWN | if append { flags::APPEND } else { flags::TRUNCATE };
            match fs::open(path, mode) {
                Ok(fd) => Some(fd),
                Err(e) => {
                    if let Some(fd) = stdin {
                        let _ = fs::close(fd);
                    }
                    return Err(format!("{}: {}", path, e));
                }
            }
        }
        None => None,
    };
    Ok((stdin, stdout))
}

/// Run a pipeline; returns the exit code of its last command, as `sh -c`
/// reports it. With `jobs` (the interactive shell) the pipeline gets a
/// process group of its own, and the console's Ctrl+C while it runs.
fn run(sh: &mut Shell, p: &Pipeline) -> i32 {
    // Only assignments: they set the shell's variables.
    if p.commands.len() == 1 && p.commands[0].iter().all(|w| assignment(w).is_some()) {
        if p.stdin.is_some() || p.stdout.is_some() || p.background {
            println!("an assignment can't be redirected or run in the background");
            return 2;
        }
        for word in &p.commands[0] {
            sh.set(word);
        }
        return 0;
    }
    let (stdin, stdout) = match open_redirections(p) {
        Ok(fds) => fds,
        Err(why) => {
            println!("{}", why);
            return 1;
        }
    };
    let code = if p.commands.len() == 1 && is_builtin(p.commands[0][0]) {
        let mut swap = FdSwap::new();
        let ok = stdin.map_or(Ok(()), |fd| swap.point(ulib::STDIN, fd)).and(stdout.map_or(Ok(()), |fd| swap.point(ulib::STDOUT, fd)));
        let code = if ok.is_ok() { builtin(sh, &p.commands[0]) } else { 1 };
        drop(swap);
        code
    } else if let Some(name) = p.commands.iter().map(|c| c[0]).find(|&w| is_builtin(w)) {
        println!("{}: a builtin can't be part of a pipeline", name);
        2
    } else {
        run_programs(sh, p, stdin, stdout)
    };
    for fd in [stdin, stdout].into_iter().flatten() {
        let _ = fs::close(fd);
    }
    code
}

fn is_builtin(word: &str) -> bool {
    matches!(word, "help" | "cd" | "pwd" | "mem" | "uptime" | "history" | "clear" | "init" | "exec" | "export" | "unset")
}

/// Run a builtin; returns its exit code.
fn builtin(sh: &mut Shell, words: &[&str]) -> i32 {
    let args = &words[1..];
    match words[0] {
        "help" => println!("{}", HELP),
        "cd" => {
            let dir = args.first().copied().unwrap_or("/");
            if let Err(e) = fs::chdir(dir) {
                println!("cd: {}: {}", dir, e);
                return 1;
            }
        }
        "pwd" => {
            let mut buf = [0u8; 4096];
            println!("{}", fs::getcwd(&mut buf).unwrap_or("?"));
        }
        "clear" => print!("\x1b[2J\x1b[H"),
        "uptime" => {
            let ms = ulib::uptime_ms();
            println!("up {}.{:03} s", ms / 1000, ms % 1000);
        }
        "mem" => {
            let info = ulib::sysinfo();
            let used = info.total_memory - info.free_memory;
            println!(
                "memory: {} MiB used / {} MiB total ({} MiB free), {} CPU(s)",
                used >> 20,
                info.total_memory >> 20,
                info.free_memory >> 20,
                info.cpus
            );
        }
        "history" => {
            for (i, line) in sh.history.iter().enumerate() {
                println!("{:>4}  {}", i + 1, line);
            }
        }
        "init" => println!("init is already running"),
        "exec" => match args.split_first() {
            Some((program, rest)) => {
                let env: Vec<&str> = sh.vars.iter().map(String::as_str).collect();
                println!("exec: {}: {}", program, ulib::exec_env(program, rest, &env));
                return 127;
            }
            None => {
                println!("usage: exec <program> [args...]");
                return 2;
            }
        },
        "export" if args.is_empty() => {
            for var in &sh.vars {
                println!("{}", var);
            }
        }
        "export" => {
            for &arg in args {
                if assignment(arg).is_some() {
                    sh.set(arg);
                } else if !is_name(arg) {
                    println!("export: {}: not NAME=value", arg);
                    return 1;
                }
                // `export NAME` for a variable that is set: they all are.
            }
        }
        "unset" => {
            for &name in args {
                sh.unset(name);
            }
        }
        other => {
            println!("{}: not a builtin", other);
            return 1;
        }
    }
    0
}

/// Start every command of the pipeline, connected by pipes (in one new
/// process group, with `jobs`); then wait for them unless it runs in the
/// background. Returns the last command's exit code.
fn run_programs(sh: &Shell, p: &Pipeline, stdin: Option<Fd>, stdout: Option<Fd>) -> i32 {
    let jobs = sh.jobs;
    let mut pids: Vec<Pid> = Vec::new();
    let mut input = stdin; // what the next command reads from
    let mut owned_input = false; // whether `input` is a pipe end we must close
    let mut not_started = false; // the last command couldn't be started
    let last = p.commands.len() - 1;
    for (i, words) in p.commands.iter().enumerate() {
        let (next_input, output) = if i < last {
            match fs::pipe(flags::CLOSE_ON_SPAWN) {
                Ok((r, w)) => (Some(r), Some(w)),
                Err(e) => {
                    println!("pipe: {}", e);
                    break;
                }
            }
        } else {
            (None, stdout)
        };
        let mut swap = FdSwap::new();
        let mut ok = true;
        if let Some(fd) = input {
            ok &= swap.point(ulib::STDIN, fd).is_ok();
        }
        if let Some(fd) = output {
            ok &= swap.point(ulib::STDOUT, fd).is_ok();
        }
        // Leading NAME=value words are for this command only.
        let own = words.iter().take_while(|w| assignment(w).is_some()).count();
        let (assigned, words) = words.split_at(own);
        let mut env: Vec<&str> = sh
            .vars
            .iter()
            .map(String::as_str)
            .filter(|v| !assigned.iter().any(|a| assignment(a).map(|x| x.0) == assignment(v).map(|x| x.0)))
            .collect();
        env.extend_from_slice(assigned);
        let spawned = match words.first() {
            None => Err(Errno::EINVAL),
            Some(_) if !ok => Err(Errno::EMFILE),
            Some(&name) => ulib::spawn_env(name, &words[1..], &env),
        };
        let name = words.first().copied().unwrap_or("");
        drop(swap);
        // The child has its own copies; ours would keep the pipes open.
        if owned_input {
            let _ = fs::close(input.unwrap());
        }
        if i < last {
            let _ = fs::close(output.unwrap());
        }
        input = next_input;
        owned_input = next_input.is_some();
        let mut last_failed = false;
        match spawned {
            Ok(pid) => {
                if jobs {
                    let _ = ulib::setpgid(pid, pids.first().copied().unwrap_or(pid));
                }
                pids.push(pid);
            }
            Err(Errno::EINVAL) if name.is_empty() => {
                println!("an assignment does nothing in a pipeline");
                last_failed = true;
            }
            Err(Errno::ENOENT) => {
                println!("{}: command not found (try 'help' or 'ls /bin')", name);
                last_failed = true;
            }
            Err(e) => {
                println!("{}: could not start: {}", name, e);
                last_failed = true;
            }
        }
        if i == last && last_failed {
            not_started = true;
        }
    }
    if owned_input {
        let _ = fs::close(input.unwrap());
    }
    let Some(&group) = pids.first() else { return 127 };
    if p.background {
        if jobs {
            println!("[{}] started in background", group);
        }
        return 0;
    }
    if jobs {
        ulib::set_foreground(group);
    }
    let mut last_status = None;
    for &pid in &pids {
        last_status = ulib::wait(pid).ok();
    }
    if jobs {
        ulib::set_foreground(0);
        match last_status {
            Some(ExitStatus::Exited(0)) | None => {}
            Some(ExitStatus::Killed(sig)) if sig == ulib::signal::SIGINT => println!("^C"),
            Some(status) => println!("[{}] {}", pids[pids.len() - 1], status),
        }
    }
    match last_status {
        _ if not_started => 127,
        Some(ExitStatus::Exited(code)) => code,
        Some(ExitStatus::Killed(sig)) => 128 + sig as i32,
        None => 1,
    }
}
