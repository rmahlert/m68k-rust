//===-- M68kCallingConv.h - M68k Custom CC Routines -------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the custom routines for the M68k Calling Convention
/// that aren't done by tablegen.
///
//===----------------------------------------------------------------------===//

#ifndef LLVM_LIB_TARGET_M68K_M68KCALLINGCONV_H
#define LLVM_LIB_TARGET_M68K_M68KCALLINGCONV_H

#include "MCTargetDesc/M68kMCTargetDesc.h"

#include "llvm/CodeGen/CallingConvLower.h"
#include "llvm/CodeGen/MachineFunction.h"
#include "llvm/IR/CallingConv.h"
#include "llvm/IR/Function.h"
#include <cstdint>

namespace llvm {

/// Custom state to propagate llvm type info to register CC assigner
struct M68kCCState : public CCState {
  ArrayRef<Type *> ArgTypeList;
  // Populated only during fixed SelectionDAG Fast formal assignment on the
  // word-aligned GNU/Linux ABI. Calls and other analyses leave this empty.
  ArrayRef<ISD::InputArg> IncomingFastFormals;

  M68kCCState(ArrayRef<Type *> ArgTypes, CallingConv::ID CC, bool IsVarArg,
              MachineFunction &MF, SmallVectorImpl<CCValAssign> &Locs,
              LLVMContext &C)
      : CCState(CC, IsVarArg, MF, Locs, C), ArgTypeList(ArgTypes) {}
};

// Called by CC_M68k_Fast only, after its normal register assignment declined.
// Inspect the original IR argument, not just the legalized i32 piece: it may
// instead be part of an aggregate, a pointer, or a promoted/split argument.
inline bool isWordAlignedFastInput(unsigned ValNo, MVT ValVT, MVT LocVT,
                                   CCValAssign::LocInfo Info, CCState &State) {
  const auto &CC = static_cast<const M68kCCState &>(State);
  if (ValNo >= CC.IncomingFastFormals.size() || ValVT != MVT::i32 ||
      LocVT != MVT::i32 || Info != CCValAssign::Full)
    return false;
  const auto &In = CC.IncomingFastFormals[ValNo];
  const auto &F = State.getMachineFunction().getFunction();
  if (!In.isOrigArg() || In.getOrigArgIndex() >= F.arg_size() || In.PartOffset ||
      In.ArgVT != MVT::i32 || !In.OrigTy || !In.OrigTy->isIntegerTy(32) ||
      F.getArg(In.getOrigArgIndex())->getType() != In.OrigTy ||
      F.getAttributes().hasParamAttrs(In.getOrigArgIndex()))
    return false;
  const auto &A = In.Flags;
  if (A.isByVal() || A.isByRef() || A.isInAlloca() || A.isPreallocated() ||
      A.isSExt() || A.isZExt() || A.isNoExt() || A.isInReg() || A.isSRet() ||
      A.isNest() || A.isReturned() || A.isSplit() || A.isSplitEnd() ||
      A.isInConsecutiveRegs() || A.isInConsecutiveRegsLast() || A.isPointer() ||
      A.isVarArg() || A.isSwiftSelf() || A.isSwiftAsync() || A.isSwiftError() ||
      A.isCFGuardTarget() || A.isHva() || A.isHvaStart() || A.isSecArgPass() ||
      A.isCopyElisionCandidate() || A.getNonZeroMemAlign() > Align(2) ||
      A.getNonZeroOrigAlign() > Align(2))
    return false;

  // This target state allocates positive offsets. Both rules return Cursor
  // and end at Cursor+4. Reject nonaligned cursors and offsets outside the
  // signed range used by LowerMemArgument, without modifying State.
  uint64_t Cursor = State.getStackSize();
  return Cursor % 4 == 0 && Cursor <= INT32_MAX - 4;
}

/// NOTE this function is used to select registers for formal arguments and call
/// FIXME: Handling on pointer arguments is not complete
inline bool CC_M68k_Any_AssignToReg(unsigned &ValNo, MVT &ValVT, MVT &LocVT,
                                    CCValAssign::LocInfo &LocInfo,
                                    ISD::ArgFlagsTy &ArgFlags, CCState &State) {
  const M68kCCState &CCInfo = static_cast<M68kCCState &>(State);

  static const MCPhysReg DataRegList[] = {M68k::D0, M68k::D1, M68k::A0,
                                          M68k::A1};

  // Address registers have %a register priority
  static const MCPhysReg AddrRegList[] = {
      M68k::A0,
      M68k::A1,
      M68k::D0,
      M68k::D1,
  };

  const auto &ArgTypes = CCInfo.ArgTypeList;
  auto I = ArgTypes.begin(), End = ArgTypes.end();
  int No = ValNo;
  while (No > 0 && I != End) {
    No -= (*I)->isIntegerTy(64) ? 2 : 1;
    ++I;
  }

  bool IsPtr = I != End && (*I)->isPointerTy();

  unsigned Reg =
      IsPtr ? State.AllocateReg(AddrRegList) : State.AllocateReg(DataRegList);

  if (Reg) {
    State.addLoc(CCValAssign::getReg(ValNo, ValVT, Reg, LocVT, LocInfo));
    return true;
  }

  return false;
}

} // namespace llvm

#endif // LLVM_LIB_TARGET_M68K_M68KCALLINGCONV_H
