//===-- M68kRegisterInfo.cpp - CPU0 Register Information --------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the CPU0 implementation of the TargetRegisterInfo class.
///
//===----------------------------------------------------------------------===//

#include "M68kRegisterInfo.h"

#include "M68k.h"
#include "M68kMachineFunction.h"
#include "M68kSubtarget.h"

#include "MCTargetDesc/M68kBaseInfo.h"
#include "MCTargetDesc/M68kMCTargetDesc.h"

#include "llvm/CodeGen/MachineFrameInfo.h"
#include "llvm/CodeGen/MachineInstrBuilder.h"
#include "llvm/CodeGen/MachineRegisterInfo.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/InlineAsm.h"
#include "llvm/IR/Type.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/Debug.h"
#include "llvm/Support/ErrorHandling.h"
#include "llvm/Support/MathExtras.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/TargetParser/M68kTargetParser.h"

#define GET_REGINFO_TARGET_DESC
#include "M68kGenRegisterInfo.inc"

#define DEBUG_TYPE "m68k-reg-info"

using namespace llvm;

static cl::opt<bool> EnableBasePointer(
    "m68k-use-base-pointer", cl::Hidden, cl::init(true),
    cl::desc("Enable use of a base pointer for complex stack frames"));

// Pin the vtable to this file.
void M68kRegisterInfo::anchor() {}

M68kRegisterInfo::M68kRegisterInfo(const M68kSubtarget &ST)
    : M68kGenRegisterInfo(M68k::usesGNUFrameColumns(ST.getTargetTriple())
                              ? M68k::PC
                              : M68k::A0,
                          /*DwarfFlavour=*/ST.getTargetTriple().isOSLinux(),
                          /*EHFlavour=*/M68k::usesGNUFrameColumns(
                              ST.getTargetTriple()),
                          M68k::PC),
      Subtarget(ST) {
  StackPtr = M68k::SP;
  FramePtr = M68k::A6;
  GlobalBasePtr = M68k::A5;
  BasePtr = M68k::A4;
}

//===----------------------------------------------------------------------===//
// Callee Saved Registers methods
//===----------------------------------------------------------------------===//

const MCPhysReg *
M68kRegisterInfo::getCalleeSavedRegs(const MachineFunction *MF) const {
  return CSR_STD_SaveList;
}

const uint32_t *
M68kRegisterInfo::getCallPreservedMask(const MachineFunction &MF,
                                       CallingConv::ID) const {
  return CSR_STD_RegMask;
}

const TargetRegisterClass *
M68kRegisterInfo::getRegsForTailCall(const MachineFunction &MF) const {
  return &M68k::XR32_TCRegClass;
}

unsigned
M68kRegisterInfo::getMatchingMegaReg(unsigned Reg,
                                     const TargetRegisterClass *RC) const {
  for (MCPhysReg Super : superregs(Reg))
    if (RC->contains(Super))
      return Super;
  return 0;
}

const TargetRegisterClass *
M68kRegisterInfo::getMaximalPhysRegClass(unsigned reg, MVT VT) const {
  assert(Register::isPhysicalRegister(reg) &&
         "reg must be a physical register");

  // Pick the most sub register class of the right type that contains
  // this physreg.
  const TargetRegisterClass *BestRC = nullptr;
  for (const TargetRegisterClass &RC : regclasses()) {
    if ((VT == MVT::Other || isTypeLegalForClass(RC, VT)) && RC.contains(reg) &&
        (!BestRC ||
         (BestRC->hasSubClass(&RC) && RC.getNumRegs() > BestRC->getNumRegs())))
      BestRC = &RC;
  }

  assert(BestRC && "Couldn't find the register class");
  return BestRC;
}

int M68kRegisterInfo::getRegisterOrder(unsigned Reg,
                                       const TargetRegisterClass &TRC) const {
  for (unsigned i = 0; i < TRC.getNumRegs(); ++i) {
    if (regsOverlap(Reg, TRC.getRegister(i))) {
      return i;
    }
  }
  return -1;
}

int M68kRegisterInfo::getSpillRegisterOrder(unsigned Reg) const {
  int Result = getRegisterOrder(Reg, *getRegClass(M68k::SPILLRegClassID));
  assert(Result >= 0 && "Can not determine spill order");
  return Result;
}

BitVector M68kRegisterInfo::getReservedRegs(const MachineFunction &MF) const {
  const M68kFrameLowering *TFI = getFrameLowering(MF);

  BitVector Reserved(getNumRegs());

  // Set a register's and its sub-registers and aliases as reserved.
  auto setBitVector = [&Reserved, this](unsigned Reg) {
    for (MCRegAliasIterator I(Reg, this, /* self */ true); I.isValid(); ++I) {
      Reserved.set(*I);
    }
    for (MCPhysReg I : subregs_inclusive(Reg)) {
      Reserved.set(I);
    }
  };

  // Registers reserved by users
  for (size_t Reg = 0, Total = getNumRegs(); Reg != Total; ++Reg) {
    if (MF.getSubtarget<M68kSubtarget>().isRegisterReservedByUser(Reg))
      setBitVector(Reg);
  }

  setBitVector(M68k::PC);
  setBitVector(M68k::SP);

  if (TFI->hasFP(MF)) {
    setBitVector(FramePtr);
  }

  // Set the base-pointer register and its aliases as reserved if needed.
  if (hasBasePointer(MF)) {
    CallingConv::ID CC = MF.getFunction().getCallingConv();
    const uint32_t *RegMask = getCallPreservedMask(MF, CC);
    if (MachineOperand::clobbersPhysReg(RegMask, getBaseRegister()))
      report_fatal_error("Stack realignment in presence of dynamic allocas is "
                         "not supported with"
                         "this calling convention.");

    setBitVector(getBaseRegister());
  }

  return Reserved;
}

unsigned M68kRegisterInfo::getFrameIndexDispBits(const MachineInstr &MI,
                                                 unsigned FIOperandNum) {
  if (FIOperandNum == 0 || FIOperandNum >= MI.getNumOperands() ||
      !MI.getOperand(FIOperandNum).isFI() ||
      !MI.getOperand(FIOperandNum - 1).isImm())
    return 0;

  if (MI.isInlineAsm()) {
    // M68kDAGToDAGISel::SelectInlineAsmMemoryOperand emits each memory
    // operand group as: flag word, MemAddrModeKind, disp, base[, index].
    int FlagIdx = MI.findInlineAsmFlagIdx(FIOperandNum);
    if (FlagIdx < 0 || unsigned(FlagIdx) + 3 != FIOperandNum ||
        !MI.getOperand(FlagIdx + 1).isImm())
      return 0;
    const InlineAsm::Flag F(MI.getOperand(FlagIdx).getImm());
    if (!F.isMemKind())
      return 0;
    switch (static_cast<M68k::MemAddrModeKind>(
        MI.getOperand(FlagIdx + 1).getImm())) {
    case M68k::MemAddrModeKind::p:
      return F.getNumOperandRegisters() == 3 ? 16 : 0;
    case M68k::MemAddrModeKind::f:
    case M68k::MemAddrModeKind::F:
      return F.getNumOperandRegisters() == 4 ? 8 : 0;
    default:
      return 0;
    }
  }

  // The FI must be the base sub-operand, immediately preceded by the
  // displacement sub-operand, of one memory operand of the instruction.
  const MCInstrDesc &Desc = MI.getDesc();
  if (FIOperandNum >= Desc.getNumOperands())
    return 0;
  ArrayRef<MCOperandInfo> Info = Desc.operands();
  const unsigned DispIdx = FIOperandNum - 1;
  if (Info[DispIdx].OperandType != MCOI::OPERAND_MEMORY ||
      Info[DispIdx].RegClass != -1 ||
      Info[FIOperandNum].OperandType != MCOI::OPERAND_MEMORY ||
      (Info[FIOperandNum].RegClass != M68k::AR32RegClassID &&
       Info[FIOperandNum].RegClass != M68k::AR32_TCRegClassID))
    return 0;

  // Walk the TableGen (logical) operands to the one that starts with the
  // displacement and identify it by its MI operand count: MxARID* is
  // (disp, base) and MxARII* is (disp, base, index).
  const unsigned Opc = MI.getOpcode();
  for (unsigned L = 0, Start = 0; Start <= DispIdx; ++L) {
    unsigned Size = M68k::getLogicalOperandSize(Opc, L);
    if (Size == 0 || Start + Size > Desc.getNumOperands())
      return 0;
    if (DispIdx < Start + Size) {
      if (Start != DispIdx)
        return 0;
      if (Size == 2)
        return 16;
      if (Size == 3 && Info[DispIdx + 2].OperandType == MCOI::OPERAND_MEMORY &&
          Info[DispIdx + 2].RegClass == M68k::XR32RegClassID)
        return 8;
      return 0;
    }
    Start += Size;
  }
  return 0;
}

bool M68kRegisterInfo::eliminateFrameIndex(MachineBasicBlock::iterator II,
                                           int SPAdj, unsigned FIOperandNum,
                                           RegScavenger *RS) const {
  MachineInstr &MI = *II;
  MachineBasicBlock &MBB = *MI.getParent();
  MachineFunction &MF = *MBB.getParent();
  const M68kFrameLowering *TFI = getFrameLowering(MF);

  // We have either (i,An,Rn) or (i,An) EA form
  // NOTE Base contains the FI and we need to backtrace a bit to get Disp
  MachineOperand &Disp = MI.getOperand(FIOperandNum - 1);
  MachineOperand &Base = MI.getOperand(FIOperandNum);

  // Classify the operand while the FI is still in place. The width of the
  // field decides whether the final displacement can be encoded directly.
  const unsigned DispBits = getFrameIndexDispBits(MI, FIOperandNum);
  if (!DispBits)
    report_fatal_error("M68k frame index is not the base of a (d16,An) or "
                       "(d8,An,Xn) memory operand");

  int64_t Imm = Disp.getImm();
  int FIndex = (int)(Base.getIndex());

  // FIXME tail call: implement jmp from mem
  bool AfterFPPop = false;

  unsigned BasePtr;
  if (hasBasePointer(MF))
    BasePtr = (FIndex < 0 ? FramePtr : getBaseRegister());
  else if (hasStackRealignment(MF))
    BasePtr = (FIndex < 0 ? FramePtr : StackPtr);
  else if (AfterFPPop)
    BasePtr = StackPtr;
  else
    BasePtr = (TFI->hasFP(MF) ? FramePtr : StackPtr);

  Base.ChangeToRegister(BasePtr, false);

  // Now add the frame object offset to the offset from FP.
  int64_t FIOffset;
  Register IgnoredFrameReg;
  if (AfterFPPop) {
    // Tail call jmp happens after FP is popped.
    const MachineFrameInfo &MFI = MF.getFrameInfo();
    FIOffset = MFI.getObjectOffset(FIndex) - TFI->getOffsetOfLocalArea();
  } else {
    FIOffset =
        TFI->getFrameIndexReference(MF, FIndex, IgnoredFrameReg).getFixed();
  }

  if (BasePtr == StackPtr)
    FIOffset += SPAdj;

  // A non-null RS means the register scavenger is spilling to or reloading
  // from its emergency slot, and it always passes SPAdj = 0. That is exact
  // only if the call frame pseudos were already eliminated, which they are
  // unless the frame both realigns and has a moving SP but no base pointer.
  if (RS && BasePtr == StackPtr && !TFI->canSimplifyCallFramePseudos(MF))
    report_fatal_error("M68k register scavenger emergency spill slot cannot "
                       "be addressed from a moving SP");

  // Every frame access, including the FP0 boundary pseudos (whose companion
  // word accesses at +4 are separate frame references checked here as well),
  // gets the same treatment: encode the displacement if it fits the field.
  const int64_t Offset = FIOffset + Imm;
  if (isIntN(DispBits, Offset)) {
    Disp.ChangeToImmediate(Offset);
    return false;
  }

  // Otherwise compute BasePtr + Offset in a scratch address register and
  // address the operand as (0,Scratch) or (0,Scratch,Xn). The scratch is a
  // virtual register, allocated after elimination by the register scavenger
  // (requiresFrameIndexScavenging); M68kFrameLowering reserves an emergency
  // spill slot, within d16 of its base, for frames where this can happen.
  //
  // The scavenger's own emergency spill or reload cannot be materialized
  // again (it would need another scratch register).
  if (RS)
    report_fatal_error(Twine("M68k register scavenger emergency spill slot "
                             "displacement ") +
                       Twine(Offset) + " exceeds signed d" + Twine(DispBits) +
                       " range");
  if (!isInt<32>(Offset))
    report_fatal_error(Twine("M68k frame displacement ") + Twine(Offset) +
                       " exceeds the 32-bit address space");

  // Neither instruction may change CCR, in the model or on the hardware: a
  // frame access can sit between a CCR producer and its user (spills and
  // reloads are MOVEM precisely because MOVEM preserves CCR).
  const TargetInstrInfo &TII = *MF.getSubtarget().getInstrInfo();
  const DebugLoc &DL = MI.getDebugLoc();
  const unsigned Flags =
      MI.getFlags() & (MachineInstr::FrameSetup | MachineInstr::FrameDestroy);
  Register Scratch = MF.getRegInfo().createVirtualRegister(&M68k::AR32RegClass);
  // move.l #Offset, Scratch  -- MOVEA.L #imm,An, which leaves CCR unchanged.
  // MOV32ai shares the MxMove definition (Defs = [CCR]) with MOVE, which does
  // set CCR, so build this instance without implicit operands: it must not
  // appear to clobber a live CCR. (LEA abs.L is CCR-free in the model, but
  // prints as "lea $hex, An", which llvm-mc rejects without
  // -motorola-integers and GNU as reads as a symbol named "$hex".)
  MachineInstr *Load =
      MF.CreateMachineInstr(TII.get(M68k::MOV32ai), DL, /*NoImplicit=*/true);
  MBB.insert(II, Load);
  MachineInstrBuilder(MF, Load)
      .addReg(Scratch, RegState::Define)
      .addImm(Offset)
      .setMIFlags(Flags);
  // lea (0,BasePtr,Scratch.l), Scratch  -- Scratch = BasePtr + Offset. LEA
  // has no implicit operands; the printed index has no size suffix, which
  // both llvm-mc and GNU as read as .L.
  BuildMI(MBB, II, DL, TII.get(M68k::LEA32f), Scratch)
      .addImm(0)
      .addReg(BasePtr)
      .addReg(Scratch, RegState::Kill)
      .setMIFlags(Flags);
  Disp.ChangeToImmediate(0);
  Base.ChangeToRegister(Scratch, /*isDef=*/false, /*isImp=*/false,
                        /*isKill=*/true);
  return false;
}

bool M68kRegisterInfo::requiresRegisterScavenging(
    const MachineFunction &MF) const {
  // eliminateFrameIndex may need a scratch address register; see there.
  return true;
}

bool M68kRegisterInfo::requiresFrameIndexScavenging(
    const MachineFunction &MF) const {
  return true;
}

bool M68kRegisterInfo::trackLivenessAfterRegAlloc(
    const MachineFunction &MF) const {
  return true;
}

static bool CantUseSP(const MachineFrameInfo &MFI) {
  return MFI.hasVarSizedObjects() || MFI.hasOpaqueSPAdjustment();
}

bool M68kRegisterInfo::hasBasePointer(const MachineFunction &MF) const {
  const MachineFrameInfo &MFI = MF.getFrameInfo();

  if (!EnableBasePointer)
    return false;

  // When we need stack realignment, we can't address the stack from the frame
  // pointer.  When we have dynamic allocas or stack-adjusting inline asm, we
  // can't address variables from the stack pointer.  MS inline asm can
  // reference locals while also adjusting the stack pointer.  When we can't
  // use both the SP and the FP, we need a separate base pointer register.
  bool CantUseFP = hasStackRealignment(MF);
  return CantUseFP && CantUseSP(MFI);
}

bool M68kRegisterInfo::canRealignStack(const MachineFunction &MF) const {
  if (!TargetRegisterInfo::canRealignStack(MF))
    return false;

  const MachineFrameInfo &MFI = MF.getFrameInfo();
  const MachineRegisterInfo *MRI = &MF.getRegInfo();

  // Stack realignment requires a frame pointer.  If we already started
  // register allocation with frame pointer elimination, it is too late now.
  if (!MRI->canReserveReg(FramePtr))
    return false;

  // If a base pointer is necessary. Check that it isn't too late to reserve it.
  if (CantUseSP(MFI))
    return MRI->canReserveReg(BasePtr);

  return true;
}

Register M68kRegisterInfo::getFrameRegister(const MachineFunction &MF) const {
  const TargetFrameLowering *TFI = MF.getSubtarget().getFrameLowering();
  return TFI->hasFP(MF) ? FramePtr : StackPtr;
}

const TargetRegisterClass *M68kRegisterInfo::intRegClass(unsigned size) const {
  return &M68k::DR32RegClass;
}
