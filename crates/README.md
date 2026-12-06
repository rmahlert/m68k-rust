# Crate fixes for m68k-unknown-linux-gnu

These patches make crates.io crates build or behave correctly on m68k Linux.

Each crate folder holds `patches/`, `source/` (the changed files with the patches applied) and the crate's license
files. To apply, run `patch -p1 <` each patch, in name order, in the unpacked crate. The checksums identify the
crates.io packages the patches were made against.

| Crate (crates.io package sha256) | Patch | What it fixes |
|---|---|---|
| libc 0.2.191 (`65cd87c9…`) | `0001-in6_addr-align-2.patch` | `in6_addr` alignment 4 → 2: glibc's union of `u8`/`u16`/`u32` is 2-aligned on m68k |
| | `0002-sockaddr_storage-126.patch` | `sockaddr_storage` is 126 bytes, glibc's historical Linux/m68k ABI |
| | `0003-stat-pads.patch` | `stat`'s `__pad1` and `__pad2` are glibc's `unsigned short`, 2 bytes, not 4 |
| | `0004-syscall-numbers.patch` | 43 `SYS_*` constants held the kernel's entry-point column, not the syscall numbers; `SYS_futex` was 422 (`futex_time64`) |
| rustix 1.1.5 (`891efaba…`), 1.1.6 (`e5e76742…`) | `rustix-1.1.5.patch`, `rustix-1.1.6.patch` (the same text) | (a) ioctl: m68k uses the generic encoding; (b) `getauxval` returns `c_ulong`: glibc returns it in `%d0`, and declaring a pointer made rustix read `%a0`; (c) m68k joins the 32-bit `time_t` (`fix_y2038`) list, so `timespec` matches glibc's |
| radium 0.7.0 (`dc33ff2d…`) | `radium-0.7.0.patch` | build script: m68k has no 64-bit atomics |

What went wrong without them:
- `getauxval`: coreutils' multicall binary could not name any utility, because `linux_execfn()` returned `""`.
- `fix_y2038`: `utimensat` and `clock_settime` failed with EINVAL or stored 1970 times, and `clock_gettime` was off
  by 2³².
- The libc syscall numbers: any crate calling `libc::syscall` with one of the 43 constants made the wrong system call.
