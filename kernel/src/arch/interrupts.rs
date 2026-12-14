//! Common interrupt entry path and dispatch.

use super::{apic, cpu, percpu};
use crate::mm::uspace::FaultResult;
use crate::task::{self, signal, ExitStatus};
use crate::{drivers::keyboard, drivers::serial};
use core::arch::global_asm;
use core::sync::atomic::{AtomicU64, Ordering};

pub const VECTOR_TIMER: u64 = 0x20;
pub const VECTOR_KEYBOARD: u64 = 0x21;
pub const VECTOR_TLB_SHOOTDOWN: u64 = 0xF0;
pub const VECTOR_RESCHEDULE: u64 = 0xF1;
pub const VECTOR_LEGACY_PIC_BASE: u64 = 0xE0; // masked 8259 PIC, remapped out of the way
pub const VECTOR_SPURIOUS: u64 = 0xFF;

global_asm!(include_str!(concat!(env!("OUT_DIR"), "/isr_stubs.s")));

// Every stub pushes [error code], vector, then jumps here.
// Stack at entry: vector, error, rip, cs, rflags, rsp, ss.
global_asm!(
    r#"
.section .text
.global isr_common
isr_common:
    // User mode can set RFLAGS.AC (popfq), and an interrupt doesn't clear
    // it, unlike `syscall` (FMASK): with SMAP that would leave user memory
    // open to the kernel for the whole handler. iretq restores the old
    // value, so clearing it is safe whatever was interrupted.
    cmp byte ptr [rip + KERN_SMAP], 0
    je 2f
    clac
2:
    test qword ptr [rsp + 24], 3     // came from user mode?
    jz 3f
    swapgs
3:
    push rax
    push rbx
    push rcx
    push rdx
    push rsi
    push rdi
    push rbp
    push r8
    push r9
    push r10
    push r11
    push r12
    push r13
    push r14
    push r15
    cld
    mov rdi, rsp
    call interrupt_dispatch
    pop r15
    pop r14
    pop r13
    pop r12
    pop r11
    pop r10
    pop r9
    pop r8
    pop rbp
    pop rdi
    pop rsi
    pop rdx
    pop rcx
    pop rbx
    pop rax
    test qword ptr [rsp + 24], 3
    jz 4f
    swapgs
4:
    add rsp, 16                      // drop vector + error code
    iretq
"#
);

#[repr(C)]
#[derive(Debug)]
pub struct InterruptFrame {
    pub r15: u64,
    pub r14: u64,
    pub r13: u64,
    pub r12: u64,
    pub r11: u64,
    pub r10: u64,
    pub r9: u64,
    pub r8: u64,
    pub rbp: u64,
    pub rdi: u64,
    pub rsi: u64,
    pub rdx: u64,
    pub rcx: u64,
    pub rbx: u64,
    pub rax: u64,
    pub vector: u64,
    pub error: u64,
    pub rip: u64,
    pub cs: u64,
    pub rflags: u64,
    pub rsp: u64,
    pub ss: u64,
}

impl InterruptFrame {
    pub fn from_user(&self) -> bool {
        self.cs & 3 == 3
    }
}

const EXCEPTIONS: [&str; 32] = [
    "Divide error", "Debug", "NMI", "Breakpoint", "Overflow", "Bound range exceeded",
    "Invalid opcode", "Device not available", "Double fault", "Coprocessor segment overrun",
    "Invalid TSS", "Segment not present", "Stack-segment fault", "General protection fault",
    "Page fault", "Reserved", "x87 floating-point error", "Alignment check", "Machine check",
    "SIMD floating-point error", "Virtualization exception", "Control protection exception",
    "Reserved", "Reserved", "Reserved", "Reserved", "Reserved", "Reserved",
    "Hypervisor injection exception", "VMM communication exception", "Security exception", "Reserved",
];

#[no_mangle]
extern "C" fn interrupt_dispatch(frame: &mut InterruptFrame) {
    if frame.vector != 2 && cpu::user_access_open() {
        // An NMI can land inside a copy_from_user; nothing else may.
        panic!("interrupt {:#x} entered with user access open (RFLAGS.AC)", frame.vector);
    }
    match frame.vector {
        0..=31 => exception(frame),
        VECTOR_TIMER => {
            apic::eoi();
            if percpu::index() == 0 {
                // Machine-wide chores, done by one CPU.
                serial::poll();
                report_nmis();
            }
            task::timer_tick();
        }
        VECTOR_KEYBOARD => {
            keyboard::handle_interrupt();
            apic::eoi();
        }
        VECTOR_TLB_SHOOTDOWN => {
            super::tlb::handle_ipi();
            apic::eoi();
        }
        VECTOR_RESCHEDULE => {
            apic::eoi();
            task::reschedule_ipi();
        }
        VECTOR_SPURIOUS => {} // spurious: no EOI
        v if (VECTOR_LEGACY_PIC_BASE..VECTOR_LEGACY_PIC_BASE + 16).contains(&v) => {} // stray 8259 IRQ
        v => {
            kprintln!("[irq] unexpected vector {:#x}", v);
            apic::eoi();
        }
    }
    // About to return to user mode: act on signals sent meanwhile (from
    // another CPU, Ctrl+C, a fault just now, ...). This is what stops a
    // process that never makes a system call.
    if frame.from_user() {
        crate::syscall::deliver_from_interrupt(frame);
    }
}

/// NMIs received so far, and how many of them have been reported.
static NMI_COUNT: AtomicU64 = AtomicU64::new(0);
static NMI_REPORTED: AtomicU64 = AtomicU64::new(0);

/// An NMI can arrive while any lock is held (it ignores IF), so the handler
/// only counts it; the timer interrupt, which never runs inside a locked
/// section, prints the message.
fn report_nmis() {
    let count = NMI_COUNT.load(Ordering::Relaxed);
    if count != NMI_REPORTED.load(Ordering::Relaxed) {
        NMI_REPORTED.store(count, Ordering::Relaxed);
        kprintln!("\x1b[93m[kernel] NMI received ({} so far), ignored\x1b[0m", count);
    }
}

fn exception(frame: &mut InterruptFrame) {
    let name = EXCEPTIONS[frame.vector as usize];
    let cr2 = cpu::read_cr2();

    match frame.vector {
        // Either another CPU is stopping the system, or a hardware NMI that
        // the running code didn't cause, so never kill it for this.
        2 if crate::power::halting() => cpu::halt_forever(),
        2 => {
            NMI_COUNT.fetch_add(1, Ordering::Relaxed);
            return;
        }
        // Hardware error or a broken kernel: stop, whichever mode we came from.
        8 | 18 => panic!("{} at {:#x} (error {:#x})\n{:#x?}", name, frame.rip, frame.error, frame),
        _ => {}
    }

    if frame.from_user() {
        let mut out_of_memory = false;
        if frame.vector == 14 && frame.error & PF_PRESENT == 0 {
            // Untouched memory the process may use: map it and retry.
            let (write, exec) = (frame.error & PF_WRITE != 0, frame.error & PF_FETCH != 0);
            match task::user_page_fault(cr2, write, exec) {
                FaultResult::Handled => return,
                FaultResult::NoMemory => out_of_memory = true,
                FaultResult::Denied => {}
            }
        }
        // A user program faulted. If it has a handler for the signal, that
        // runs on the way back; otherwise the process ends, and the rest of
        // the system keeps running.
        let sig = fault_signal(frame.vector);
        if !out_of_memory && task::raise_fault(sig, fault_info(frame, cr2)) {
            return;
        }
        let pid = task::current_pid();
        if out_of_memory {
            kprintln!("\x1b[91m[kernel] process {} killed: out of memory at {:#x}\x1b[0m", pid, cr2);
        } else if frame.vector == 14 {
            kprintln!(
                "\x1b[91m[kernel] process {} killed: {} at {:#x} (address {:#x})\x1b[0m",
                pid, name, frame.rip, cr2
            );
        } else {
            kprintln!("\x1b[91m[kernel] process {} killed: {} at {:#x}\x1b[0m", pid, name, frame.rip);
        }
        task::exit_current(ExitStatus::Killed(sig));
    }

    if frame.vector == 14 {
        panic!(
            "{} in kernel at {:#x}\n  address {:#x}, error {:#x} ({})\n{:#x?}",
            name, frame.rip, cr2, frame.error, page_fault_reason(frame.error), frame
        );
    }
    panic!("{} in kernel at {:#x} (error {:#x})\n{:#x?}", name, frame.rip, frame.error, frame);
}

/// The signal a CPU fault in user mode kills the process with.
/// The handler's `siginfo_t` for a fault: the address and why.
fn fault_info(frame: &InterruptFrame, cr2: u64) -> signal::Info {
    let (code, addr) = match frame.vector {
        14 if frame.error & PF_PRESENT != 0 => (signal::SEGV_ACCERR, cr2),
        14 => (signal::SEGV_MAPERR, cr2),
        0 => (signal::FPE_INTDIV, frame.rip),
        6 => (signal::ILL_ILLOPN, frame.rip),
        _ => (signal::SI_KERNEL, frame.rip),
    };
    signal::Info { code, addr, ..Default::default() }
}

fn fault_signal(vector: u64) -> u8 {
    match vector {
        0 | 16 | 19 => signal::SIGFPE, // divide error, x87 / SIMD floating point
        1 | 3 => signal::SIGTRAP,      // debug, breakpoint
        6 => signal::SIGILL,           // invalid opcode
        17 => signal::SIGBUS,          // alignment check
        _ => signal::SIGSEGV,          // page fault, general protection, ...
    }
}

// Page-fault error code bits.
const PF_PRESENT: u64 = 1 << 0;
const PF_WRITE: u64 = 1 << 1;
const PF_FETCH: u64 = 1 << 4;

fn page_fault_reason(err: u64) -> &'static str {
    match (err & PF_PRESENT != 0, err & PF_WRITE != 0, err & PF_FETCH != 0) {
        (_, _, true) => "instruction fetch",
        (false, false, _) => "read of unmapped page",
        (false, true, _) => "write to unmapped page",
        (true, true, _) => "write to read-only page",
        (true, false, _) => "protection violation on read",
    }
}
