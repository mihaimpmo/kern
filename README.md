# Kern

A small monolithic x86-64 kernel written in Rust. It boots on real PCs (UEFI or legacy BIOS) through the [Limine](https://github.com/limine-bootloader/limine) bootloader, runs programs in user mode with memory protection, and switches between them preemptively.

```
[ ok ] GDT, TSS and IDT loaded
[ ok ] memory: 2001 MiB usable, 1995 MiB free
[ ok ] x APIC, 1 I/O APIC(s), 4 CPU(s) found
[ ok ] timer: 1000 Hz (APIC bus ~1001 MHz)
[ ok ] scheduler and system calls ready
[ ok ] 4 CPU(s) online
[ ok ] PS/2 keyboard
[ ok ] PCI: 7 function(s)
[ ok ] nvme0n1: NVMe 1b36:0010, 64 MiB
[ ok ] filesystem: 23 file(s) from the initramfs
[ ok ] nvme0n1: Kern filesystem mounted at /disk
[ ok ] started init (pid 1)

kern:/> hello &
[2] started in background
kern:/> crash
[kernel] process 3 killed: Page fault at 0x400012 (address 0xffffffff80000000)
[3] killed by SIGSEGV
kern:/> ls /bin | wc -l
22
kern:/> lua
Lua 5.4.7  Copyright (C) 1994-2024 Lua.org, PUC-Rio
> print(6*7)
42
```

## What it has

| Area | Implementation |
|---|---|
| Boot | Limine protocol (base revision 5), one hybrid ISO for UEFI + BIOS |
| CPU setup | GDT, TSS, IDT, 256 interrupt stubs, separate stacks (IST) for double fault / NMI / machine check |
| Hardening | SMEP, SMAP and UMIP when the CPU has them; user memory is only touched through checked copies |
| Physical memory | Free-list frame allocator built from the firmware memory map |
| Virtual memory | 4-level paging, one address space per process, shared kernel half, NX |
| Kernel heap | Grows on demand (`Vec`, `Box`, `String` all work in the kernel) |
| Kernel stacks | 32 KiB each, with an unmapped guard page below to catch overflows; unused ones are freed, with a TLB shootdown across CPUs |
| Interrupts | Local APIC (xAPIC and x2APIC) + I/O APIC, routes taken from ACPI MADT |
| Timer | APIC timer calibrated against the PIT, 1000 Hz |
| Multi-core | All CPUs run the kernel (Limine MP request), per-CPU GDT/TSS/idle task, panics stop every CPU |
| Scheduler | Preemptive round-robin, 10 ms time slices, a ready queue per CPU with work stealing, wake-up IPIs to idle CPUs, sleep, wait queues |
| User mode | Ring 3 processes loaded from ELF files, `syscall`/`sysret`, arguments (argv) |
| Floating point | SSE in user programs, register state saved per task |
| Files | VFS with an in-memory root (`/bin` from an initramfs, `/tmp`, `/dev`), file descriptors, working directory, redirection, rename |
| Storage | PCI enumeration, NVMe driver, write-through block cache; **KFS**, Kern's own on-disk filesystem, mounted at `/disk` |
| User memory | Demand-paged regions: `brk`, `mmap`/`munmap`/`mprotect`, 8 MiB stack; `Vec`/`String`/`Box` in user programs |
| Syscalls | 49: processes (spawn with argv, environment and file actions, exec, wait for a child, any child or a process group, kill, process groups), threads (with interrupting one's blocking call), signals (sigaction, sigprocmask, sigsuspend), memory (brk, mmap, ...), files (open, read, write, lseek, stat, readdir, mkdir, unlink, rename, chdir, dup2, pipe, poll, statfs, console modes, ...), time |
| Threads | Several threads per process sharing memory, files and handlers, run in parallel on all CPUs; per-thread FS base for thread-local storage; `exit` ends every thread; munmap/mprotect shoot down stale TLB entries on CPUs running the other threads. futexes with timeouts; `ulib::thread::spawn`/`join` and a futex-based `ulib::sync::Mutex` |
| Signals | Handlers on the user stack (Linux-style `sigaction`, `sigreturn`) with a `siginfo_t` (sender, child status, fault address), blocking masks, `sigsuspend`, SIGCHLD; `kill`, process groups, Ctrl+C interrupts the foreground job; CPU faults raise SIGSEGV/SIGILL/SIGFPE, which a handler can catch |
| Pipes | 64 KiB pipes with EOF and EPIPE, close-on-spawn descriptors; `poll` on pipes and the console |
| Clock | Date and time from the CMOS real-time clock |
| Drivers | Framebuffer text console (with ANSI colours), PS/2 keyboard with a terminal-style line discipline (canonical mode with echo, backspace, Ctrl+U and Ctrl+D, or raw), buffered serial port |
| C programs | musl 1.2.5 ported to Kern: its system-call layer is replaced by a translation onto Kern's calls (`libc/`), so stdio, malloc, files, directories, signals, time, thread-local storage, POSIX threads (mutexes, condition variables, semaphores, timed waits, cancellation), environment variables, `posix_spawn`, `waitpid`, `system()`, `popen()`, `poll`/`select`, `siginfo` and termios (canonical/raw, echo) work in C; `chello` and `ctest` are built with it |
| Ported software | **Lua 5.4.7** (`/bin/lua`), built unchanged from its release; its interactive prompt and a test script (`/lib/lua/test.lua`: files, `os.date`, `io.popen`, `os.execute`, garbage collection, ...) run on Kern |
| User space | `ulib` (mini standard library); a shell (`init`, also `/bin/sh` for `sh -c`) with pipelines, redirection, job control, history and variables (`$NAME`, `$?`, `NAME=value cmd`, passed to programs as their environment); `ls`, `cat`, `echo`, `wc`, `mkdir`, `rm`, `ps`, `kill`, `sleep`, `date`, `env`; demo programs |

## Project layout

```
kern/
├── Makefile            builds everything into kern.iso
├── limine.conf         boot menu; loads the kernel and the initramfs
├── kernel/
│   ├── build.rs        generates interrupt stubs, passes linker script
│   ├── linker.ld       kernel placed at 0xffffffff80000000
│   └── src/
│       ├── main.rs     kmain: boot sequence
│       ├── boot.rs     Limine requests/responses
│       ├── console.rs  framebuffer + serial console, kprintln!
│       ├── acpi.rs     finds the MADT (CPUs, interrupt controllers)
│       ├── syscall/    syscall entry (assembly), dispatch, file/process/memory calls
│       ├── fs/         VFS, tmpfs, KFS (on disk), pipes, devices, initramfs
│       ├── sync.rs     SpinLock, IrqGuard
│       ├── arch/       cpu, gdt, idt, interrupts, apic, percpu, smp
│       ├── mm/         pmm (frames), vmm (page tables), uspace (process memory), heap, kstack
│       ├── task/       scheduler, context switch, ELF loader
│       └── drivers/    keyboard, serial, rtc, pci, nvme, block (cache)
├── user/
│   ├── linker.ld       user programs start at 0x400000
│   ├── ulib/           syscalls, print!/println!, args, heap allocator, _start, panic handler
│   ├── init/           the shell
│   ├── ls/ cat/ wc/ ...   utilities: ls cat echo wc mkdir rm mv df ps kill sleep date env
│   ├── hello/          prints with pauses (run several with `hello &`)
│   ├── spin/           hogs the CPU to show preemption
│   ├── crash/          writes to kernel memory to show protection
│   ├── selftest/       kernel checks run by `make test`
│   ├── c/              C programs (built with musl): chello, ctest
│   └── lua/            Lua scripts, installed in /lib/lua (test.lua: Lua's checks)
├── libc/overlay/       Kern's replacement for musl's system-call layer
├── tools/kfs.py        KFS disk images: mkfs, check, ls, cat, put
└── tests/run.py        boots the test ISOs in QEMU and checks the results
```

## Building

You need Linux (WSL works on Windows), plus:

```sh
# Rust, with the standard library source
rustup component add rust-src
# Debian/Ubuntu
sudo apt install build-essential git xorriso curl
# optional, to test in a VM
sudo apt install qemu-system-x86 ovmf
```

Then:

```sh
make            # -> kern.iso
make run        # test in QEMU, legacy BIOS (with disk.img as an NVMe SSD at /disk)
make run-uefi   # test in QEMU, UEFI
make test       # automated tests in QEMU (needs python3)
```

The first build also downloads musl and Lua (each checked against a pinned SHA-256, with Debian's identical copy as a fallback source) into `musl/` and `lua/`, and builds musl with Kern's overlay and Lua against it; `make distclean` removes them.

The Makefile sets `RUSTC_BOOTSTRAP=1` so a stable Rust toolchain can rebuild `core`/`alloc` for the bare-metal targets. With a nightly toolchain that variable is unnecessary. The kernel is built for `x86_64-unknown-none`; user programs for `user/x86_64-kern-user.json`, the same target with SSE floating point enabled.

## The disk

`make run` attaches `disk.img` (created on first use, 64 MiB) as an NVMe SSD; Kern mounts it at `/disk`, and whatever you put there survives a reboot. Delete `disk.img` to start over. `tools/kfs.py` works with images from the host:

```sh
python3 tools/kfs.py mkfs my.img 128        # a new 128 MiB disk
python3 tools/kfs.py put my.img notes.txt /notes.txt
python3 tools/kfs.py ls my.img /
python3 tools/kfs.py cat my.img /notes.txt
python3 tools/kfs.py check my.img           # verify the whole structure
```

KFS uses 4 KiB blocks, a superblock, inode and block bitmaps, 128-byte inodes (12 direct, one indirect and one double-indirect block pointer: files up to ~4 GiB) and directories of 256-byte entries (names up to 248 bytes). The full format is in the header of `tools/kfs.py`. Every write reaches the disk before the call returns; there is no journal yet, so a crash in the middle of an operation can leak blocks, which `kfs.py check` reports.

### Prebuilt ISOs

GitHub Actions (`.github/workflows/build.yml`) builds `kern.iso` and runs `make test` on every push. Each push to `main` that passes becomes a release with the ISO attached; the newest is always at [releases/latest/download/kern.iso](https://github.com/mihaimpmo/Kern/releases/latest/download/kern.iso). Pushes to other branches keep their ISO as a workflow artifact.

## Booting on a real computer

1. Write `kern.iso` to a USB stick. It erases the stick.
   - Windows: **Rufus**, and when asked choose **"Write in DD Image mode"**. balenaEtcher also works.
   - Linux: `sudo dd if=kern.iso of=/dev/sdX bs=4M status=progress && sync`
2. In the firmware setup, **turn off Secure Boot**. Limine isn't signed with Microsoft's key.
3. Boot from the USB stick. On Lenovo IdeaPads: press **F12** at power-on, or use the **Novo** button, then choose the USB drive.

Nothing is written to the internal disk. The kernel does drive NVMe SSDs, but it only mounts (and writes to) a disk that already holds a Kern filesystem, recognised by the magic in its first block. It never formats anything, so a disk with Windows or Linux on it is left alone.

### What to expect on real hardware

- **Keyboard:** laptop built-in keyboards are PS/2 internally and work. A USB keyboard usually won't, since there is no USB driver yet. Some firmwares emulate USB keyboards as PS/2 in BIOS (CSM) mode.
- **Screen:** the console runs at the resolution the firmware chose; text is scaled up on screens ≥1600 px wide.
- **CPU:** every core runs (up to 64).
- **Untested path:** if the firmware leaves the CPU in x2APIC mode (common on recent machines), the kernel uses the x2APIC MSR interface. QEMU here couldn't emulate that mode, so this is the first thing to suspect if the boot stops right after the "memory" line.
- If anything goes wrong, the kernel prints a red `KERNEL PANIC` with the file, line and register dump. A photo of that screen is enough to debug it.

## Extending it

**Add a user program:** copy `user/hello`, then add it to `members` in `user/Cargo.toml` and `PROGRAMS` in the Makefile. It ends up in `/bin`, and the shell can run it by name, with arguments (`ulib::args()`).

**Add a C program:** put it in `user/c/NAME.c` and add `NAME` to `C_PROGRAMS` in the Makefile. It is built with `musl/install/bin/musl-gcc -static`. Start other programs with `posix_spawn`, `system()` or `popen()`; `fork` doesn't work (Kern starts programs with `spawn`, and has no copy-on-write address spaces to clone). Also missing: sockets, memory-mapped files, sessions (`setsid` gives a new process group), a `ucontext_t` for handlers (the third argument is Kern's register block), and asynchronous thread cancellation of a thread that never makes a system call (cancellation acts at cancellation points and interrupts blocking calls). Each Linux call musl makes is translated in `libc/overlay/src/kern/syscall.c`; anything missing there fails with ENOSYS.

**Port C software:** add a download rule with a pinned checksum and a build rule with `$(MUSL_GCC)` and `$(C_ARCH)` to the Makefile, as for Lua, and its name to `PORTS`.

**Add a system call:** add a number in `syscall_dispatch` (`kernel/src/syscall/mod.rs`) and a handler in `file.rs`, `process.rs` or `memory.rs` next to it, plus a wrapper in `user/ulib`. Only touch user memory through `copy_from_user` / `copy_to_user`; with SMAP on, anything else faults. Add a check for it to `user/selftest` and run `make test`.

**Add a kernel thread:** `task::spawn_kernel("name", function, arg)`.

**Add an interrupt:** pick a vector in `arch/interrupts.rs`, handle it in `interrupt_dispatch`, and route the device's IRQ with `apic::route_isa_irq` (or MSI for PCI devices).

### Suggested next steps, roughly in order

1. **SMP, part 3:** split the scheduler lock, so the per-CPU queues stop sharing one lock.
2. **PCI enumeration** through ACPI MCFG; it's the gateway to every modern device.
3. **Storage, part 2:** interrupt-driven NVMe with several commands in flight, AHCI for SATA disks, partitions (GPT), a journal for KFS, and FAT32 for exchanging files.
4. **USB:** xHCI + HID keyboard.
5. Reclaim bootloader memory, a buddy allocator for contiguous frames (needed for DMA).
6. **C library, part 4:** more ported software (sbase-style utilities, a text editor, which raw console mode now allows), sockets once there is a network driver, and quoting in the shell.

## Design notes

- **Monolithic:** drivers run inside the kernel, as in Linux.
- **Address space:** user space is `0x0`–`0x7fff_ffff_ffff`; the kernel half (`0xffff_8000_...` and up) is shared by all processes and not accessible from ring 3.
- **Locking:** `SpinLock` disables interrupts while held, so interrupt handlers can't deadlock against the code they interrupted. The scheduler is one spinlock over a ready queue per CPU, held across the context switch and released by the task that resumes.
- **Process exit:** a process can't free the stack it's running on, so exit marks it a zombie and the scheduler frees its memory on the next switch. The exit status (code, or the signal that killed it) is kept until the parent collects it with `wait`.
