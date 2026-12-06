//===-- M68kTargetParser.h - M68k target conventions ------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_TARGETPARSER_M68KTARGETPARSER_H
#define LLVM_TARGETPARSER_M68KTARGETPARSER_H

#include "llvm/TargetParser/Triple.h"

namespace llvm::M68k {

// Keep private vendor/OS/environment spellings out even if Triple parses
// them as Unknown and defaults the object format to ELF. Accept the short
// spellings as well as the normalized ones passed by llc and llvm-mc.
inline bool usesBareELFFrameColumns(const Triple &TT) {
  if (TT.getArch() != Triple::m68k || !TT.isOSBinFormatELF())
    return false;
  StringRef S = TT.getTriple();
  return S == "m68k" || S == "m68k-unknown-unknown" ||
         S == "m68k-unknown-elf" || S == "m68k-unknown-unknown-elf" ||
         S == "m68k-none-elf" || S == "m68k-unknown-none-elf";
}

inline bool usesGNUFrameColumns(const Triple &TT) {
  return TT.isOSLinux() || usesBareELFFrameColumns(TT);
}

} // namespace llvm::M68k

#endif // LLVM_TARGETPARSER_M68KTARGETPARSER_H
