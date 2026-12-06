//@ revisions: gnu bare
//@ add-minicore
//@ needs-llvm-components: m68k
//@[gnu] compile-flags: --target m68k-unknown-linux-gnu
//@[bare] compile-flags: --target m68k-unknown-none-elf
//@ compile-flags: -Cno-prepopulate-passes -Copt-level=1

#![feature(no_core)]
#![no_core]
#![crate_type = "lib"]
#![allow(improper_ctypes, improper_ctypes_definitions)]

extern crate minicore;

#[repr(C)]
pub struct Bytes<const N: usize>([u8; N]);
#[repr(C)]
pub struct Pair(u32, u32);
#[repr(C)]
pub struct Triple(u32, u32, u32);
#[repr(C)]
pub struct Float(f32);
#[repr(C, packed)]
pub struct PackedDouble(f64);
#[repr(C)]
pub struct Nested([Float; 1]);
#[repr(C)]
pub struct TwoFloats(f32, f32);
#[repr(C)]
pub struct WithEmpty([u8; 0], Float);
#[repr(C)]
pub struct Empty {}
#[repr(C)]
pub union FloatUnion { f: f32 }
#[repr(C)]
pub struct Ptr(*const u8);
#[repr(transparent)]
pub struct TransparentPtr(*const u8);
#[repr(C)]
pub struct BlockMember([u8; 3], u8);
#[repr(C)]
pub union BlockUnion { a: [u8; 3], i: u32 }
#[repr(C, packed)]
pub struct PackedFive(u8, f32);
#[repr(C, align(8))]
pub struct PaddedFloat(f32);

macro_rules! forward {
    ($name:ident, $foreign:ident, $ty:ty) => {
        #[no_mangle]
        pub extern "C" fn $name() -> $ty {
            extern "C" { fn $foreign() -> $ty; }
            unsafe { $foreign() }
        }
    };
}

// gnu-DAG: i8 @one()
// gnu-DAG: i16 @two()
// gnu-DAG: i32 @four()
// gnu-DAG: i64 @eight()
// gnu-DAG: void @three(ptr {{[^)]*}}sret(
// gnu-DAG: i64 @pair()
// gnu-DAG: call {{[^@]*}}i64 @get_pair()
// gnu-DAG: void @triple(ptr {{[^)]*}}sret(
// gnu-DAG: call void @get_triple(ptr {{[^)]*}}sret(
// bare-DAG: void @pair(ptr {{[^)]*}}sret(
// bare-DAG: void @triple(ptr {{[^)]*}}sret(
forward!(one, get_one, Bytes<1>);
forward!(two, get_two, Bytes<2>);
forward!(four, get_four, Bytes<4>);
forward!(eight, get_eight, Bytes<8>);
forward!(three, get_three, Bytes<3>);
forward!(pair, get_pair, Pair);
forward!(triple, get_triple, Triple);

// Keep scalar float IR at the boundary; LLVM selects the hard/soft result registers.
// gnu-DAG: float @single()
// gnu-DAG: double @packed_double()
// gnu-DAG: float @nested()
// gnu-DAG: float @with_empty()
// gnu-DAG: i64 @two_floats()
// gnu-DAG: i64 @padded_float()
// gnu-DAG: i32 @float_union()
// gnu-DAG: i32 @ptr_record()
// gnu-DAG: ptr @transparent_ptr()
// gnu-DAG: void @packed_five(ptr {{[^)]*}}sret(
// gnu-DAG: void @block_member(ptr {{[^)]*}}sret(
// gnu-DAG: void @block_union(ptr {{[^)]*}}sret(
// gnu-DAG: void @empty(ptr {{[^)]*}}sret(
// gnu-DAG: void @unit()
forward!(single, get_single, Float);
forward!(packed_double, get_packed_double, PackedDouble);
forward!(nested, get_nested, Nested);
forward!(with_empty, get_with_empty, WithEmpty);
forward!(two_floats, get_two_floats, TwoFloats);
forward!(padded_float, get_padded_float, PaddedFloat);
forward!(float_union, get_float_union, FloatUnion);
forward!(ptr_record, get_ptr_record, Ptr);
forward!(transparent_ptr, get_transparent_ptr, TransparentPtr);
forward!(packed_five, get_packed_five, PackedFive);
forward!(block_member, get_block_member, BlockMember);
forward!(block_union, get_block_union, BlockUnion);
forward!(empty, get_empty, Empty);
forward!(unit, get_unit, ());

// Rustic classification is a separate path even on the exact GNU target.
// gnu-DAG: { i32, i32 } @rust_pair(
#[no_mangle]
pub fn rust_pair(x: u32, y: u32) -> Pair {
    Pair(x, y)
}
