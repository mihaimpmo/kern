//! Building a new process image: ELF segments, a stack, and the System V
//! process-entry block on top of the stack.
//!
//! At entry `rsp` is 16-byte aligned and points at:
//!
//!   argc
//!   argv[0] .. argv[argc - 1], NULL     pointers to NUL-terminated strings
//!   envp[0] .. envp[envc - 1], NULL     the environment, NAME=value
//!   auxiliary vector: (type, value) pairs, then AT_NULL, 0
//!   ...the strings themselves, near the top of the stack
//!
//! The auxiliary vector has AT_PAGESZ and AT_ENTRY, and AT_PHDR, AT_PHENT
//! and AT_PHNUM when a segment loads the program headers (as a static C
//! program linked the usual way has).

use super::elf::{self, Loaded};
use crate::mm::uspace::{MemError, Prot, UserSpace, STACK_BOTTOM, STACK_TOP};
use alloc::vec::Vec;

/// Most arguments a program can be started with, and their total size.
pub const MAX_ARGS: usize = 64;
pub const MAX_ARG_BYTES: usize = 4096;
/// The same for its environment.
pub const MAX_ENV: usize = 256;
pub const MAX_ENV_BYTES: usize = 16384;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum LoadError {
    NoMemory,
    ArgsTooLong,
    /// The file is not a static x86-64 executable we can load; says why.
    BadElf(&'static str),
}

impl core::fmt::Display for LoadError {
    fn fmt(&self, f: &mut core::fmt::Formatter) -> core::fmt::Result {
        match self {
            LoadError::NoMemory => f.write_str("out of memory"),
            LoadError::ArgsTooLong => f.write_str("argument list too long"),
            LoadError::BadElf(why) => f.write_str(why),
        }
    }
}

pub struct Image {
    pub space: UserSpace,
    pub entry: u64,
    pub stack: u64,
}

pub fn load(elf_image: &[u8], args: &[&[u8]], env: &[&[u8]]) -> Result<Image, LoadError> {
    let bytes = |list: &[&[u8]]| list.iter().map(|a| a.len() + 1).sum::<usize>();
    if args.len() > MAX_ARGS || bytes(args) > MAX_ARG_BYTES || env.len() > MAX_ENV || bytes(env) > MAX_ENV_BYTES {
        return Err(LoadError::ArgsTooLong);
    }
    let mut space = UserSpace::new().ok_or(LoadError::NoMemory)?;
    let program = elf::load(&mut space, elf_image)?;
    space.set_heap_start(program.end);
    space.add_region(STACK_BOTTOM, STACK_TOP, Prot::RW).map_err(|_| LoadError::NoMemory)?;
    let stack = write_entry_block(&mut space, args, env, &program).map_err(|_| LoadError::NoMemory)?;
    Ok(Image { space, entry: program.entry, stack })
}

const AT_NULL: u64 = 0;
const AT_PHDR: u64 = 3;
const AT_PHENT: u64 = 4;
const AT_PHNUM: u64 = 5;
const AT_PAGESZ: u64 = 6;
const AT_ENTRY: u64 = 9;

fn write_entry_block(space: &mut UserSpace, args: &[&[u8]], env: &[&[u8]], program: &Loaded) -> Result<u64, MemError> {
    // Strings first, from the top down.
    let mut sp = STACK_TOP;
    let mut place = |strings: &[&[u8]]| -> Result<Vec<u64>, MemError> {
        let mut pointers = Vec::with_capacity(strings.len());
        for s in strings.iter().rev() {
            sp -= s.len() as u64 + 1;
            space.load(sp, s)?;
            space.load(sp + s.len() as u64, &[0])?;
            pointers.push(sp);
        }
        pointers.reverse();
        Ok(pointers)
    };
    let env_pointers = place(env)?;
    let arg_pointers = place(args)?;

    // argc, argv[], NULL, envp[], NULL, auxiliary vector.
    let mut block: Vec<u64> = Vec::with_capacity(args.len() + env.len() + 16);
    block.push(args.len() as u64);
    block.extend_from_slice(&arg_pointers);
    block.push(0);
    block.extend_from_slice(&env_pointers);
    block.push(0);
    block.extend_from_slice(&[AT_PAGESZ, crate::mm::PAGE_SIZE, AT_ENTRY, program.entry]);
    if let Some((at, count, size)) = program.phdr {
        block.extend_from_slice(&[AT_PHDR, at, AT_PHNUM, count, AT_PHENT, size]);
    }
    block.extend_from_slice(&[AT_NULL, 0]);

    sp = (sp - block.len() as u64 * 8) & !0xf;
    let bytes: Vec<u8> = block.iter().flat_map(|w| w.to_le_bytes()).collect();
    space.load(sp, &bytes)?;
    Ok(sp)
}
