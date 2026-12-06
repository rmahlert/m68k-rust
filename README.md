# m68k Rust

Patches that make Rust work on m68k Linux (`m68k-unknown-linux-gnu`).

Upstream Rust lists this target at Tier 3: it ships no toolchain or standard library for it, and code built with an
unpatched toolchain disagrees with GCC and glibc about how values are laid out and returned. Most of the
disagreement comes from two features of the m68k ABI:
- GCC and glibc align 32-bit and 64-bit values to 2 bytes, not to their size;
- functions return pointers in `%a0` but integers in `%d0`.

These patches fix LLVM's M68k backend, rustc, the standard library, and three crates from crates.io.

## Contents

Every folder holds `patches/` and `source/`. `source/` has the files the patches change, with the patches applied, at
their upstream paths, so the code can be read without applying anything.

| Folder | Applies to | What changes |
|---|---|---|
| `llvm/` | the LLVM in rustc's source tarball (`src/llvm-project`, commit `08ec928a5bd1`) | 41 patches, nearly all to the M68k backend: calling convention, stack frames and their unwind information, large-model PIC, instruction selection. `SERIES` gives the order and checksums; `manifest.json` lists the files each patch changes. `source/` holds the whole patched backend, `llvm/lib/Target/M68k/`, and the 4 files outside it that the series changes or creates |
| `rust/` | rustc nightly `6905905bb` (2026-11-19) | 01: the m68k data layout (64-bit integers and doubles 2-aligned, as GCC aligns them). 02: C struct returns in the registers GCC uses. 03: the standard library's futex calls use the syscall that matches glibc's `timespec`. 04: the unwinder reads libgcc's integer results from `%d0`. 05: the standard library's own copy of `libc` gets the `in6_addr` fix from `crates/` |
| `crates/` | crates.io releases | libc 0.2.191, rustix 1.1.5 and 1.1.6, radium 0.7.0: see `crates/README.md` |

## Building a toolchain

1. Download rustc's source tarball of nightly 2026-11-20 and check it:
   `https://static.rust-lang.org/dist/2026-11-20/rustc-nightly-src.tar.xz`, sha256
   `4f1bdfac54fc017aa6454f2a1ef2ed040ad3f9d5e9c3c3c8e3eb5d8a511495c7`.
2. Unpack it, and apply the LLVM patches in `src/llvm-project`:
   ```
   cd rustc-nightly-src/src/llvm-project
   (cd /path/to/m68k-rust/llvm && sha256sum -c SERIES)
   while read sum p; do git apply -p1 "/path/to/m68k-rust/llvm/$p"; done < /path/to/m68k-rust/llvm/SERIES
   ```
3. Apply the rust patches, in order, at the top of the tarball:
   ```
   cd rustc-nightly-src
   for p in /path/to/m68k-rust/rust/patches/*.patch; do git apply -p1 "$p"; done
   ```
4. Patch 05 changes a vendored crate, so update its recorded checksum, or cargo refuses the change:
   ```
   python3 -c 'import hashlib, json; d = "library/vendor/libc-0.2.191/"; j = json.load(open(d + ".cargo-checksum.json")); j["files"]["src/unix/mod.rs"] = hashlib.sha256(open(d + "src/unix/mod.rs", "rb").read()).hexdigest(); json.dump(j, open(d + ".cargo-checksum.json", "w"))'
   ```
5. Build with `./x.py`, with LLVM built from the patched `src/llvm-project` (`download-ci-llvm = false`) and
   `m68k-unknown-linux-gnu` among the targets. Linking needs an `m68k-linux-gnu` GCC cross toolchain and glibc.

We build programs for this target with `-C code-model=large`, which uses the large-model PIC support in the LLVM
series.

## Using the crate fixes

Unpack the crate from crates.io, apply its patches, and point your project at the patched copy:

```
curl -L https://static.crates.io/crates/libc/libc-0.2.191.crate | tar -xz
cd libc-0.2.191 && for p in /path/to/m68k-rust/crates/libc-0.2.191/patches/*.patch; do patch -p1 < "$p"; done
```

```toml
# your project's Cargo.toml
[patch.crates-io]
libc = { path = "/path/to/libc-0.2.191" }
```

## License

Each folder is under the license of the project it patches, and carries that project's license files:
- `llvm/`: Apache-2.0 WITH LLVM-exception (`LICENSE.TXT`);
- `rust/`: MIT OR Apache-2.0 (`LICENSE-MIT`, `LICENSE-APACHE`, `COPYRIGHT`);
- `crates/`: each crate's own license (libc: MIT OR Apache-2.0; rustix: Apache-2.0 WITH LLVM-exception OR Apache-2.0
  OR MIT; radium: MIT).

The patches are offered under the same terms as the files they change. They have not been submitted to the upstream
projects.
