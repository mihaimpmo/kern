//! env: print the environment, one NAME=value per line.

#![no_std]
#![no_main]

use ulib::println;

#[no_mangle]
fn main() -> i32 {
    if ulib::args().len() > 1 {
        println!("usage: env");
        return 2;
    }
    for var in ulib::env() {
        println!("{}", var);
    }
    0
}
