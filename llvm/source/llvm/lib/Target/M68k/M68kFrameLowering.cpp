//===-- M68kFrameLowering.cpp - M68k Frame Information ----------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains the M68k implementation of TargetFrameLowering class.
///
//===----------------------------------------------------------------------===//

#include "M68kFrameLowering.h"

#include "M68kInstrBuilder.h"
#include "M68kInstrInfo.h"
#include "M68kMachineFunction.h"
#include "M68kSubtarget.h"

#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallSet.h"
#include "llvm/ADT/SmallString.h"
#include "llvm/ADT/bit.h"
#include "llvm/BinaryFormat/Dwarf.h"
#include "llvm/CodeGen/LiveRegUnits.h"
#include "llvm/CodeGen/MachineFrameInfo.h"
#include "llvm/CodeGen/MachineFunction.h"
#include "llvm/CodeGen/MachineInstrBuilder.h"
#include "llvm/CodeGen/MachineMemOperand.h"
#include "llvm/CodeGen/MachineModuleInfo.h"
#include "llvm/CodeGen/MachineRegisterInfo.h"
#include "llvm/CodeGen/RegisterScavenging.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/Function.h"
#include "llvm/Support/Alignment.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/ErrorHandling.h"
#include "llvm/Support/LEB128.h"
#include "llvm/Support/MathExtras.h"
#include "llvm/Target/TargetMachine.h"
#include "llvm/Target/TargetOptions.h"
#include <iterator>

using namespace llvm;

#define DEBUG_TYPE "m68k-frame"

M68kFrameLowering::M68kFrameLowering(const M68kSubtarget &STI, Align Alignment)
    : TargetFrameLowering(StackGrowsDown, Alignment, -4), STI(STI),
      TII(*STI.getInstrInfo()), TRI(STI.getRegisterInfo()) {
  SlotSize = STI.getSlotSize();
  StackPtr = TRI->getStackRegister();
}

bool M68kFrameLowering::hasFPImpl(const MachineFunction &MF) const {
  const MachineFrameInfo &MFI = MF.getFrameInfo();
  const TargetRegisterInfo *TRI = STI.getRegisterInfo();

  return MF.getTarget().Options.DisableFramePointerElim(MF) ||
         MFI.hasVarSizedObjects() || MFI.isFrameAddressTaken() ||
         TRI->hasStackRealignment(MF);
}

// FIXME Make sure no other factors prevent us from reserving call frame
bool M68kFrameLowering::hasReservedCallFrame(const MachineFunction &MF) const {
  return !MF.getFrameInfo().hasVarSizedObjects() &&
         !MF.getInfo<M68kMachineFunctionInfo>()->getHasPushSequences();
}

bool M68kFrameLowering::canSimplifyCallFramePseudos(
    const MachineFunction &MF) const {
  return hasReservedCallFrame(MF) ||
         (hasFP(MF) && !TRI->hasStackRealignment(MF)) ||
         TRI->hasBasePointer(MF);
}

bool M68kFrameLowering::needsFrameIndexResolution(
    const MachineFunction &MF) const {
  return MF.getFrameInfo().hasStackObjects() ||
         MF.getInfo<M68kMachineFunctionInfo>()->getHasPushSequences();
}

// NOTE: this only has a subset of the full frame index logic. In
// particular, the FI < 0 and AfterFPPop logic is handled in
// M68kRegisterInfo::eliminateFrameIndex, but not here. Possibly
// (probably?) it should be moved into here.
StackOffset
M68kFrameLowering::getFrameIndexReference(const MachineFunction &MF, int FI,
                                          Register &FrameReg) const {
  const MachineFrameInfo &MFI = MF.getFrameInfo();

  // We can't calculate offset from frame pointer if the stack is realigned,
  // so enforce usage of stack/base pointer.  The base pointer is used when we
  // have dynamic allocas in addition to dynamic realignment.
  if (TRI->hasBasePointer(MF))
    FrameReg = TRI->getBaseRegister();
  else if (TRI->hasStackRealignment(MF))
    FrameReg = TRI->getStackRegister();
  else
    FrameReg = TRI->getFrameRegister(MF);

  // Offset will hold the offset from the stack pointer at function entry to the
  // object.
  // We need to factor in additional offsets applied during the prologue to the
  // frame, base, and stack pointer depending on which is used.
  int Offset = MFI.getObjectOffset(FI) - getOffsetOfLocalArea();
  const M68kMachineFunctionInfo *MMFI = MF.getInfo<M68kMachineFunctionInfo>();
  uint64_t StackSize = MFI.getStackSize();
  bool HasFP = hasFP(MF);

  // TODO: Support tail calls
  if (TRI->hasBasePointer(MF)) {
    assert(HasFP && "VLAs and dynamic stack realign, but no FP?!");
    if (FI < 0) {
      // Skip the saved FP.
      return StackOffset::getFixed(Offset + SlotSize);
    }

    assert((-(Offset + StackSize)) % MFI.getObjectAlign(FI).value() == 0);
    return StackOffset::getFixed(Offset + StackSize);
  }
  if (TRI->hasStackRealignment(MF)) {
    if (FI < 0) {
      // Skip the saved FP.
      return StackOffset::getFixed(Offset + SlotSize);
    }

    assert((-(Offset + StackSize)) % MFI.getObjectAlign(FI).value() == 0);
    return StackOffset::getFixed(Offset + StackSize);
  }

  if (!HasFP)
    return StackOffset::getFixed(Offset + StackSize);

  // Skip the saved FP.
  Offset += SlotSize;

  // Skip the RETADDR move area
  int TailCallReturnAddrDelta = MMFI->getTCReturnAddrDelta();
  if (TailCallReturnAddrDelta < 0)
    Offset -= TailCallReturnAddrDelta;

  return StackOffset::getFixed(Offset);
}

// Fold an already allocated immediate-index store, not an address-mode DAG
// guess. Failure leaves the original constant, LEA and indexed store intact.
void M68kFrameLowering::processFunctionBeforeFrameIndicesReplaced(
    MachineFunction &MF, RegScavenger *) const {
  const auto &MFI = MF.getFrameInfo();
  const auto &MRI = MF.getRegInfo();
  const auto &F = MF.getFunction();
  if (MF.size() != 1 || !MRI.tracksLiveness() || F.getSubprogram() ||
      F.hasFnAttribute(Attribute::OptimizeNone) ||
      F.getCallingConv() != CallingConv::C || F.hasFnAttribute(Attribute::Naked) ||
      MF.shouldSplitStack() || MFI.hasCalls() || MFI.hasTailCall() ||
      MFI.hasVarSizedObjects() || MFI.hasOpaqueSPAdjustment() ||
      TRI->hasBasePointer(MF) || TRI->hasStackRealignment(MF) ||
      MF.getInfo<M68kMachineFunctionInfo>()->getTCReturnAddrDelta() ||
      MFI.getStackSize() > INT32_MAX || (hasFP(MF) && MFI.getStackSize() > 32768))
    return;
  auto &BB = MF.front();
  // PEI starts with the block call-frame size and adjusts it inside call
  // sequences. Only the ordinary zero-SPAdj protocol is handled here.
  if (BB.getCallFrameSize() || !BB.isReturnBlock() || BB.isEHPad() ||
      llvm::any_of(BB, [&](const MachineInstr &MI) {
        return MI.isCall() || MI.isInlineAsm() || MI.isDebugInstr() ||
               TII.isFrameInstr(MI) || MI.isBundled();
      }))
    return;

  Register Frame = TRI->getFrameRegister(MF);
  const BitVector Reserved = TRI->getReservedRegs(MF);
  LiveRegUnits Live(*TRI);
  Live.addLiveOuts(BB);
  for (auto I = BB.end(); I != BB.begin();) {
    MachineInstr &S = *--I;
    auto Fold = [&]() {
      if (S.getOpcode() != M68k::MOV32fi || S.getNumOperands() != 5 ||
          I == BB.begin() || std::prev(I) == BB.begin())
        return;
      MachineInstr &A = *std::prev(I), &K = *std::prev(I, 2);
      if (A.getOpcode() != M68k::LEA32p || K.getOpcode() != M68k::MOVI32ri ||
          A.getNumOperands() != 3 || K.getNumOperands() != 3 ||
          !A.getOperand(2).isFI() || !A.getOperand(1).isImm() ||
          !K.getOperand(1).isImm() || !S.getOperand(0).isImm() ||
          !S.getOperand(3).isImm() || A.getOperand(2).getTargetFlags() ||
          A.getOperand(1).getTargetFlags() || K.getOperand(1).getTargetFlags() ||
          S.getOperand(0).getTargetFlags() || S.getOperand(3).getTargetFlags())
        return;
      // Never discard an instruction with an attached location, label or
      // special operand. Preserve the store itself (including all its MMOs).
      for (const MachineInstr *MI : {&K, &A, &S})
        if (MI->getFlags() || MI->peekDebugInstrNum() || MI->getDebugLoc() ||
            MI->getPreInstrSymbol() || MI->getPostInstrSymbol() ||
            MI->getPCSections() || MI->getHeapAllocMarker() || MI->getMMRAMetadata() ||
            MI->getDeactivationSymbol() || MI->getCFIType())
          return;
      if (!K.memoperands_empty() || !A.memoperands_empty() || !S.hasOneMemOperand())
        return;
      const auto &Mem = **S.memoperands_begin();
      if (!Mem.isStore() || Mem.isLoad() || Mem.isAtomic() || Mem.isVolatile() ||
          Mem.getSize() != LocationSize::precise(4))
        return;
      auto PlainReg = [](const MachineOperand &MO, bool Def) {
        return MO.isReg() && MO.getReg().isPhysical() && MO.isDef() == Def &&
               !MO.isImplicit() && !MO.getSubReg() && !MO.isUndef() &&
               !MO.isInternalRead() && !MO.isTied();
      };
      auto CCRDef = [](const MachineOperand &MO) {
        return MO.isReg() && MO.isImplicit() && MO.isDef() &&
               MO.getReg() == M68k::CCR;
      };
      if (!PlainReg(A.getOperand(0), true) || !PlainReg(K.getOperand(0), true) ||
          !PlainReg(S.getOperand(1), false) || !PlainReg(S.getOperand(2), false) ||
          !CCRDef(K.getOperand(2)) || !K.getOperand(2).isDead() ||
          !CCRDef(S.getOperand(4)))
        return;
      Register Addr = A.getOperand(0).getReg(), Idx = K.getOperand(0).getReg();
      if (!M68k::AR32RegClass.contains(Addr) || !M68k::DR32RegClass.contains(Idx) ||
          Reserved.test(Addr.id()) || Reserved.test(Idx.id()) ||
          S.getOperand(1).getReg() != Addr || S.getOperand(2).getReg() != Idx ||
          !Live.available(Addr) || !Live.available(Idx))
        return;

      int FI = A.getOperand(2).getIndex();
      if (FI < 0 || FI >= MFI.getObjectIndexEnd() || MFI.isDeadObjectIndex(FI) ||
          MFI.getStackID(FI) != TargetStackID::Default || MFI.getObjectSize(FI) < 4)
        return;
      int64_t Raw = MFI.getObjectOffset(FI), L = A.getOperand(1).getImm(),
              D = S.getOperand(0).getImm(), Index = K.getOperand(1).getImm();
      if (!isInt<32>(Raw) || !isInt<16>(L) || !isInt<8>(D) || !isInt<32>(Index))
        return;
      // Wide signed arithmetic; bound the intermediates used in the ordinary
      // getFrameIndexReference path as well as both final encoded addresses.
      int64_t Origin = Raw - int64_t(getOffsetOfLocalArea());
      int64_t Base = Origin + (hasFP(MF) ? int64_t(SlotSize) : int64_t(MFI.getStackSize()));
      int64_t Addend = L + D + Index;
      int64_t Dest = Base + Addend;
      if (!isInt<32>(Origin) || !isInt<32>(Base) || !isInt<16>(Base + L) ||
          !isInt<16>(Dest) || Addend < 0 || Addend > MFI.getObjectSize(FI) - 4)
        return;

      S.removeOperand(2);
      S.setDesc(TII.get(M68k::MOV32pi));
      S.getOperand(0).setImm(Dest);
      S.getOperand(1).ChangeToRegister(Frame, /*isDef=*/false);
      A.eraseFromParent();
      K.eraseFromParent();
    };
    Fold();
    Live.stepBackward(S);
  }
}

/// Return a caller-saved register that isn't live
/// when it reaches the "return" instruction. We can then pop a stack object
/// to this register without worry about clobbering it.
static unsigned findDeadCallerSavedReg(MachineBasicBlock &MBB,
                                       MachineBasicBlock::iterator &MBBI,
                                       const M68kRegisterInfo *TRI) {
  const MachineFunction *MF = MBB.getParent();
  if (MF->callsEHReturn())
    return 0;

  const TargetRegisterClass &AvailableRegs = *TRI->getRegsForTailCall(*MF);

  if (MBBI == MBB.end())
    return 0;

  switch (MBBI->getOpcode()) {
  default:
    return 0;
  case TargetOpcode::PATCHABLE_RET:
  case M68k::RET: {
    SmallSet<uint16_t, 8> Uses;

    for (unsigned i = 0, e = MBBI->getNumOperands(); i != e; ++i) {
      MachineOperand &MO = MBBI->getOperand(i);
      if (!MO.isReg() || MO.isDef())
        continue;
      Register Reg = MO.getReg();
      if (!Reg)
        continue;
      for (MCRegAliasIterator AI(Reg, TRI, true); AI.isValid(); ++AI)
        Uses.insert(*AI);
    }

    for (auto CS : AvailableRegs)
      if (!Uses.count(CS))
        return CS;
  }
  }

  return 0;
}

static bool isRegLiveIn(MachineBasicBlock &MBB, unsigned Reg) {
  return llvm::any_of(MBB.liveins(),
                      [Reg](MachineBasicBlock::RegisterMaskPair RegMask) {
                        return RegMask.PhysReg == Reg;
                      });
}

uint64_t
M68kFrameLowering::calculateMaxStackAlign(const MachineFunction &MF) const {
  const MachineFrameInfo &MFI = MF.getFrameInfo();
  uint64_t MaxAlign = MFI.getMaxAlign().value(); // Desired stack alignment.
  unsigned StackAlign = getStackAlignment();     // ABI alignment
  if (MF.getFunction().hasFnAttribute("stackrealign")) {
    if (MFI.hasCalls())
      MaxAlign = (StackAlign > MaxAlign) ? StackAlign : MaxAlign;
    else if (MaxAlign < SlotSize)
      MaxAlign = SlotSize;
  }
  return MaxAlign;
}

void M68kFrameLowering::BuildStackAlignAND(MachineBasicBlock &MBB,
                                           MachineBasicBlock::iterator MBBI,
                                           const DebugLoc &DL, unsigned Reg,
                                           uint64_t MaxAlign) const {
  assert(Reg == StackPtr && "stack realignment must operate on SP");
  // No data register is implicitly free at function entry: even D0/D1
  // can hold arguments. Use a temporary word below the allocated frame.
  // The CFA is already FP-based; restore the exact align_down(old SP)
  // rather than aligning the decremented SP.
  BuildStackAdjustment(MBB, MBBI, DL, -4, /*InEpilogue=*/false)
      .setMIFlag(MachineInstr::FrameSetup);
  BuildMI(MBB, MBBI, DL, TII.get(M68k::MOV32ja))
      .addReg(Reg).addReg(Reg).setMIFlag(MachineInstr::FrameSetup);
  BuildMI(MBB, MBBI, DL, TII.get(M68k::ADD32ji))
      .addReg(Reg).addImm(4).setMIFlag(MachineInstr::FrameSetup);
  BuildMI(MBB, MBBI, DL, TII.get(M68k::AND32ji))
      .addReg(Reg).addImm(-MaxAlign).setMIFlag(MachineInstr::FrameSetup);
  BuildMI(MBB, MBBI, DL, TII.get(M68k::MOV32aj), Reg)
      .addReg(Reg).setMIFlag(MachineInstr::FrameSetup);
}

MachineBasicBlock::iterator M68kFrameLowering::eliminateCallFramePseudoInstr(
    MachineFunction &MF, MachineBasicBlock &MBB,
    MachineBasicBlock::iterator I) const {
  bool ReserveCallFrame = hasReservedCallFrame(MF);
  unsigned Opcode = I->getOpcode();
  bool IsDestroy = Opcode == TII.getCallFrameDestroyOpcode();
  DebugLoc DL = I->getDebugLoc();
  uint64_t Amount = I->getOperand(0).getImm();
  uint64_t InternalAmt = (IsDestroy || Amount) ? I->getOperand(1).getImm() : 0;
  I = MBB.erase(I);

  if (!ReserveCallFrame) {
    // If the stack pointer can be changed after prologue, turn the
    // adjcallstackup instruction into a 'sub %SP, <amt>' and the
    // adjcallstackdown instruction into 'add %SP, <amt>'

    // We need to keep the stack aligned properly.  To do this, we round the
    // amount of space needed for the outgoing arguments up to the next
    // alignment boundary.
    unsigned StackAlign = getStackAlignment();
    Amount = alignTo(Amount, StackAlign);

    bool DwarfCFI = MF.needsFrameMoves();

    // If we have any exception handlers in this function, and we adjust
    // the SP before calls, we may need to indicate this to the unwinder
    // using GNU_ARGS_SIZE. Note that this may be necessary even when
    // Amount == 0, because the preceding function may have set a non-0
    // GNU_ARGS_SIZE.
    // TODO: We don't need to reset this between subsequent functions,
    // if it didn't change.
    bool HasDwarfEHHandlers = !MF.getLandingPads().empty();

    if (HasDwarfEHHandlers && !IsDestroy &&
        MF.getInfo<M68kMachineFunctionInfo>()->getHasPushSequences()) {
      BuildCFI(MBB, I, DL,
               MCCFIInstruction::createGnuArgsSize(nullptr, Amount));
    }

    if (Amount == 0)
      return I;

    // Factor out the amount that gets handled inside the sequence
    // (Pushes of argument for frame setup, callee pops for frame destroy)
    Amount -= InternalAmt;

    // TODO: This is needed only if we require precise CFA.
    // If this is a callee-pop calling convention, emit a CFA adjust for
    // the amount the callee popped.
    if (IsDestroy && InternalAmt && DwarfCFI && !hasFP(MF))
      BuildCFI(MBB, I, DL,
               MCCFIInstruction::createAdjustCfaOffset(nullptr, -InternalAmt));

    // Add Amount to SP to destroy a frame, or subtract to setup.
    int64_t StackAdjustment = IsDestroy ? Amount : -Amount;
    int64_t CfaAdjustment = -StackAdjustment;

    if (StackAdjustment) {
      // Merge with any previous or following adjustment instruction. Note: the
      // instructions merged with here do not have CFI, so their stack
      // adjustments do not feed into CfaAdjustment.
      StackAdjustment += mergeSPUpdates(MBB, I, true);
      StackAdjustment += mergeSPUpdates(MBB, I, false);

      if (StackAdjustment) {
        BuildStackAdjustment(MBB, I, DL, StackAdjustment, false);
      }
    }

    if (DwarfCFI && !hasFP(MF)) {
      // If we don't have FP, but need to generate unwind information,
      // we need to set the correct CFA offset after the stack adjustment.
      // How much we adjust the CFA offset depends on whether we're emitting
      // CFI only for EH purposes or for debugging. EH only requires the CFA
      // offset to be correct at each call site, while for debugging we want
      // it to be more precise.

      // TODO: When not using precise CFA, we also need to adjust for the
      // InternalAmt here.
      if (CfaAdjustment) {
        BuildCFI(
            MBB, I, DL,
            MCCFIInstruction::createAdjustCfaOffset(nullptr, CfaAdjustment));
      }
    }

    return I;
  }

  if (IsDestroy && InternalAmt) {
    // If we are performing frame pointer elimination and if the callee pops
    // something off the stack pointer, add it back.  We do this until we have
    // more advanced stack pointer tracking ability.
    // We are not tracking the stack pointer adjustment by the callee, so make
    // sure we restore the stack pointer immediately after the call, there may
    // be spill code inserted between the CALL and ADJCALLSTACKUP instructions.
    MachineBasicBlock::iterator CI = I;
    MachineBasicBlock::iterator B = MBB.begin();
    while (CI != B && !std::prev(CI)->isCall())
      --CI;
    BuildStackAdjustment(MBB, CI, DL, -InternalAmt, /*InEpilogue=*/false);
  }

  return I;
}

/// Emit a series of instructions to increment / decrement the stack pointer by
/// a constant value.
void M68kFrameLowering::emitSPUpdate(MachineBasicBlock &MBB,
                                     MachineBasicBlock::iterator &MBBI,
                                     int64_t NumBytes, bool InEpilogue) const {
  bool IsSub = NumBytes < 0;
  uint64_t Offset = IsSub ? -NumBytes : NumBytes;

  uint64_t Chunk = (1LL << 31) - 1;
  DebugLoc DL = MBB.findDebugLoc(MBBI);

  while (Offset) {
    if (Offset > Chunk) {
      // Rather than emit a long series of instructions for large offsets,
      // load the offset into a register and do one sub/add
      Register Reg;

      if (IsSub && !isRegLiveIn(MBB, M68k::D0))
        Reg = M68k::D0;
      else
        Reg = findDeadCallerSavedReg(MBB, MBBI, TRI);

      if (Reg) {
        unsigned Opc = M68k::MOV32ri;
        BuildMI(MBB, MBBI, DL, TII.get(Opc), Reg).addImm(Offset);
        Opc = IsSub ? M68k::SUB32ar : M68k::ADD32ar;
        MachineInstr *MI = BuildMI(MBB, MBBI, DL, TII.get(Opc), StackPtr)
                               .addReg(StackPtr)
                               .addReg(Reg);
        // ??? still no CCR
        MI->getOperand(3).setIsDead(); // The CCR implicit def is dead.
        Offset = 0;
        continue;
      }
    }

    uint64_t ThisVal = std::min(Offset, Chunk);

    MachineInstrBuilder MI = BuildStackAdjustment(
        MBB, MBBI, DL, IsSub ? -ThisVal : ThisVal, InEpilogue);
    if (IsSub)
      MI.setMIFlag(MachineInstr::FrameSetup);
    else
      MI.setMIFlag(MachineInstr::FrameDestroy);

    Offset -= ThisVal;
  }
}

int M68kFrameLowering::mergeSPUpdates(MachineBasicBlock &MBB,
                                      MachineBasicBlock::iterator &MBBI,
                                      bool MergeWithPrevious) const {
  if ((MergeWithPrevious && MBBI == MBB.begin()) ||
      (!MergeWithPrevious && MBBI == MBB.end()))
    return 0;

  MachineBasicBlock::iterator PI = MergeWithPrevious ? std::prev(MBBI) : MBBI;
  MachineBasicBlock::iterator NI =
      MergeWithPrevious ? nullptr : std::next(MBBI);
  unsigned Opc = PI->getOpcode();
  int Offset = 0;

  if (!MergeWithPrevious && NI != MBB.end() &&
      NI->getOpcode() == TargetOpcode::CFI_INSTRUCTION) {
    // Don't merge with the next instruction if it has CFI.
    return Offset;
  }

  if (Opc == M68k::ADD32ai && PI->getOperand(0).getReg() == StackPtr) {
    assert(PI->getOperand(1).getReg() == StackPtr);
    Offset += PI->getOperand(2).getImm();
    MBB.erase(PI);
    if (!MergeWithPrevious)
      MBBI = NI;
  } else if (Opc == M68k::SUB32ai && PI->getOperand(0).getReg() == StackPtr) {
    assert(PI->getOperand(1).getReg() == StackPtr);
    Offset -= PI->getOperand(2).getImm();
    MBB.erase(PI);
    if (!MergeWithPrevious)
      MBBI = NI;
  }

  return Offset;
}

MachineInstrBuilder M68kFrameLowering::BuildStackAdjustment(
    MachineBasicBlock &MBB, MachineBasicBlock::iterator MBBI,
    const DebugLoc &DL, int64_t Offset, bool InEpilogue) const {
  assert(Offset != 0 && "zero offset stack adjustment requested");

  // TODO can `lea` be used to adjust stack?

  bool IsSub = Offset < 0;
  uint64_t AbsOffset = IsSub ? -Offset : Offset;
  unsigned Opc = IsSub ? M68k::SUB32ai : M68k::ADD32ai;

  MachineInstrBuilder MI = BuildMI(MBB, MBBI, DL, TII.get(Opc), StackPtr)
                               .addReg(StackPtr)
                               .addImm(AbsOffset);
  // FIXME Update CCR as well. For now we just
  // conservatively say CCR implicit def is dead
  MI->getOperand(3).setIsDead();
  return MI;
}

void M68kFrameLowering::BuildCFI(MachineBasicBlock &MBB,
                                 MachineBasicBlock::iterator MBBI,
                                 const DebugLoc &DL,
                                 const MCCFIInstruction &CFIInst) const {
  MachineFunction &MF = *MBB.getParent();
  unsigned CFIIndex = MF.addFrameInst(CFIInst);
  BuildMI(MBB, MBBI, DL, TII.get(TargetOpcode::CFI_INSTRUCTION))
      .addCFIIndex(CFIIndex);
}

void M68kFrameLowering::emitPrologueCalleeSavedFrameMoves(
    MachineBasicBlock &MBB, MachineBasicBlock::iterator MBBI,
    const DebugLoc &DL) const {
  MachineFunction &MF = *MBB.getParent();
  MachineFrameInfo &MFI = MF.getFrameInfo();
  const MCRegisterInfo *MRI = MF.getContext().getRegisterInfo();

  // Add callee saved registers to move list.
  const auto &CSI = MFI.getCalleeSavedInfo();
  if (CSI.empty())
    return;

  // Calculate offsets.
  for (const auto &I : CSI) {
    int64_t Offset = MFI.getObjectOffset(I.getFrameIdx());
    MCRegister Reg = I.getReg();

    unsigned DwarfReg = MRI->getDwarfRegNum(Reg, true);
    BuildCFI(MBB, MBBI, DL,
             MCCFIInstruction::createOffset(nullptr, DwarfReg, Offset));
  }
}

void M68kFrameLowering::emitPrologue(MachineFunction &MF,
                                     MachineBasicBlock &MBB) const {
  assert(&STI == &MF.getSubtarget<M68kSubtarget>() &&
         "MF used frame lowering for wrong subtarget");

  MachineBasicBlock::iterator MBBI = MBB.begin();
  MachineFrameInfo &MFI = MF.getFrameInfo();
  M68kMachineFunctionInfo *MMFI = MF.getInfo<M68kMachineFunctionInfo>();
  uint64_t MaxAlign = calculateMaxStackAlign(MF); // Desired stack alignment.
  uint64_t StackSize = MFI.getStackSize(); // Number of bytes to allocate.
  bool HasFP = hasFP(MF);
  bool NeedsDwarfCFI = MF.needsFrameMoves();
  Register FramePtr = TRI->getFrameRegister(MF);
  const unsigned MachineFramePtr = FramePtr;
  unsigned BasePtr = TRI->getBaseRegister();

  // Debug location must be unknown since the first debug location is used
  // to determine the end of the prologue.
  DebugLoc DL;

  // Add RETADDR move area to callee saved frame size.
  int TailCallReturnAddrDelta = MMFI->getTCReturnAddrDelta();

  // This path changes the address register of the ordinary PEI spill only.
  // Do not continue with the old save-after-definition order for a different
  // frame protocol. In particular the SjLj stash is not the incoming BP.
  const bool UseBP = TRI->hasBasePointer(MF);
  if (UseBP && (!HasFP || !TRI->hasStackRealignment(MF) ||
                TailCallReturnAddrDelta || MMFI->getRestoreBasePointer() ||
                MMFI->getCalleeSavedFrameSize() || MF.shouldSplitStack() ||
                MFI.hasTailCall() || !MFI.getSavePoints().empty() ||
                !MFI.getRestorePoints().empty() || &MBB != &MF.front() ||
                MF.getFunction().getCallingConv() == CallingConv::M68k_INTR))
    report_fatal_error("unsupported M68k base-pointer save protocol");
  if (UseBP && (StackSize < SlotSize || StackSize > INT32_MAX ||
                MaxAlign > INT32_MAX))
    report_fatal_error("M68k base-pointer frame size out of range");

  if (TailCallReturnAddrDelta < 0) {
    MMFI->setCalleeSavedFrameSize(MMFI->getCalleeSavedFrameSize() -
                                  TailCallReturnAddrDelta);
  }

  // Insert stack pointer adjustment for later moving of return addr.  Only
  // applies to tail call optimized functions where the callee argument stack
  // size is bigger than the callers.
  if (TailCallReturnAddrDelta < 0) {
    BuildStackAdjustment(MBB, MBBI, DL, TailCallReturnAddrDelta,
                         /*InEpilogue=*/false)
        .setMIFlag(MachineInstr::FrameSetup);
  }

  // Mapping for machine moves:
  //
  //   DST: VirtualFP AND
  //        SRC: VirtualFP              => DW_CFA_def_cfa_offset
  //        ELSE                        => DW_CFA_def_cfa
  //
  //   SRC: VirtualFP AND
  //        DST: Register               => DW_CFA_def_cfa_register
  //
  //   ELSE
  //        OFFSET < 0                  => DW_CFA_offset_extended_sf
  //        REG < 64                    => DW_CFA_offset + Reg
  //        ELSE                        => DW_CFA_offset_extended

  uint64_t NumBytes = 0, LinkBytes = 0;
  // The CFA is above the frame; register saves are below the CFA.
  const int Slot = SlotSize;

  if (HasFP) {
    // Calculate required stack adjustment.
    uint64_t FrameSize = StackSize - SlotSize;
    // If required, include space for extra hidden slot for stashing base
    // pointer.
    if (MMFI->getRestoreBasePointer())
      FrameSize += SlotSize;

    NumBytes = FrameSize - MMFI->getCalleeSavedFrameSize();

    // Callee-saved registers are pushed on stack before the stack is realigned.
    if (TRI->hasStackRealignment(MF))
      NumBytes = alignTo(NumBytes, MaxAlign);

    if (UseBP && !isInt<16>(-int64_t(NumBytes)))
      report_fatal_error("M68k base-pointer frame exceeds LINK.W range");

    // Get the offset of the stack slot for the FP register, which is
    // guaranteed to be the last slot by processFunctionBeforeFrameFinalized.
    // Update the frame offset adjustment.
    MFI.setOffsetAdjustment(-NumBytes);

    LinkBytes = NumBytes;
    // LINK.W takes a signed 16-bit displacement. A larger frame uses LINK.L
    // on 68020+, otherwise LINK.W #0 plus an explicit SP adjustment below.
    // Either way FP = entry SP - 4 and SP = FP - NumBytes afterwards.
    if (NumBytes > uint64_t(INT32_MAX))
      report_fatal_error("M68k frame exceeds the 32-bit LINK displacement");
    const bool LongLink = !isInt<16>(-int64_t(NumBytes));
    const bool SplitLink = LongLink && !STI.atLeastM68020();
    BuildMI(MBB, MBBI, DL,
            TII.get(LongLink && !SplitLink ? M68k::LINK32 : M68k::LINK16))
        .addReg(M68k::WA6, RegState::Kill)
        .addImm(SplitLink ? 0 : -int64_t(NumBytes))
        .setMIFlag(MachineInstr::FrameSetup);

    if (NeedsDwarfCFI) {
      // Mark the place where FP was saved.
      // Define the current CFA rule to use the provided offset.
      assert(StackSize);
      BuildCFI(MBB, MBBI, DL,
               MCCFIInstruction::cfiDefCfaOffset(nullptr, 2 * Slot));

      // Change the rule for the FramePtr to be an "offset" rule.
      int DwarfFramePtr = TRI->getDwarfRegNum(MachineFramePtr, true);
      assert(DwarfFramePtr > 0);
      BuildCFI(MBB, MBBI, DL,
               MCCFIInstruction::createOffset(nullptr, DwarfFramePtr,
                                              -2 * Slot));
    }

    if (NeedsDwarfCFI) {
      // Mark effective beginning of when frame pointer becomes valid.
      // Define the current CFA to use the FP register.
      unsigned DwarfFramePtr = TRI->getDwarfRegNum(MachineFramePtr, true);
      BuildCFI(MBB, MBBI, DL,
               MCCFIInstruction::createDefCfaRegister(nullptr, DwarfFramePtr));
    }

    // LINK.W #0 has saved FP and made the CFA FP-based, exactly as LINK.L
    // would, so allocating the frame after it needs no CFI of its own. Use
    // the prologue's (empty) debug location, as for the LINK itself.
    if (SplitLink)
      BuildStackAdjustment(MBB, MBBI, DL, -int64_t(NumBytes),
                           /*InEpilogue=*/false)
          .setMIFlag(MachineInstr::FrameSetup);

    // Mark the FramePtr as live-in in every block. Don't do this again for
    // funclet prologues.
    for (MachineBasicBlock &EveryMBB : MF)
      EveryMBB.addLiveIn(MachineFramePtr);
  } else {
    NumBytes = StackSize - MMFI->getCalleeSavedFrameSize();
  }

  // Skip the callee-saved push instructions.
  bool PushedRegs = false;
  int CfaOffset = Slot; // Entry CFA = SP + the return address slot.

  while (MBBI != MBB.end() && MBBI->getFlag(MachineInstr::FrameSetup) &&
         MBBI->getOpcode() == M68k::PUSH32r) {
    PushedRegs = true;
    ++MBBI;

    if (!HasFP && NeedsDwarfCFI) {
      // Mark callee-saved push instruction.
      // Define the current CFA rule to use the provided offset.
      assert(StackSize);
      CfaOffset += Slot;
      BuildCFI(MBB, MBBI, DL,
               MCCFIInstruction::cfiDefCfaOffset(nullptr, CfaOffset));
    }
  }

  // Realign stack after we pushed callee-saved registers (so that we'll be
  // able to calculate their offsets from the frame pointer).
  if (TRI->hasStackRealignment(MF)) {
    assert(HasFP && "There should be a frame pointer if stack is realigned.");
    BuildStackAlignAND(MBB, MBBI, DL, StackPtr, MaxAlign);
  }

  // If there is an SUB32ri of SP immediately before this instruction, merge
  // the two. This can be the case when tail call elimination is enabled and
  // the callee has more arguments then the caller.
  // Only the SP-based path re-emits the merged amount. With a frame pointer
  // the only SP update that can precede this point is the allocation after
  // LINK.W #0, which must not be absorbed into the unused NumBytes.
  if (!HasFP)
    NumBytes -= mergeSPUpdates(MBB, MBBI, true);

  // Adjust stack pointer: ESP -= numbytes.
  if (!HasFP)
    emitSPUpdate(MBB, MBBI, -(int64_t)NumBytes, /*InEpilogue=*/false);

  int64_t BPSaveDisp = 0;
  if (UseBP) {
    // spillCalleeSavedRegisters and restoreCalleeSavedRegisters emit one
    // displacement MOVEM each, with the same mask and nonfixed starting FI.
    if (PushedRegs || MBBI == MBB.end() || MBBI->isBundled() ||
        MBBI->getOpcode() != M68k::MOVM32pm ||
        !MBBI->getFlag(MachineInstr::FrameSetup) ||
        !MBBI->getOperand(0).isImm() || MBBI->getOperand(0).getImm() != 0 ||
        !MBBI->getOperand(1).isFI() || !MBBI->getOperand(2).isImm())
      report_fatal_error("expected M68k base-pointer callee-save MOVEM");
    int FI = MBBI->getOperand(1).getIndex();
    int64_t Mask = MBBI->getOperand(2).getImm();
    const unsigned BPBit = 1u << TRI->getSpillRegisterOrder(BasePtr);
    const unsigned NeverSaved = (1u << TRI->getSpillRegisterOrder(FramePtr)) |
                                (1u << TRI->getSpillRegisterOrder(StackPtr));
    if (!isUInt<16>(Mask) || !(Mask & BPBit) || (Mask & NeverSaved) ||
        !MBBI->readsRegister(BasePtr, TRI) || FI < 0 ||
        FI >= MFI.getObjectIndexEnd() || MFI.isDeadObjectIndex(FI) ||
        !MFI.isCalleeSavedObjectIndex(FI))
      report_fatal_error("invalid M68k base-pointer callee-save mask or slot");

    // Use the same final-layout origin as getFrameIndexReference for FI >= 0.
    // Bound the raw offset BEFORE its legacy int conversion on the reload path.
    const int64_t Local = getOffsetOfLocalArea();
    const int64_t Raw = MFI.getObjectOffset(FI);
    if (Raw < Local - int64_t(StackSize) || Raw > Local)
      report_fatal_error("M68k base-pointer save outside final frame");
    BPSaveDisp = Raw - Local + int64_t(StackSize);
    const unsigned TransferBytes = SlotSize * llvm::popcount(unsigned(Mask));
    if (!isInt<16>(BPSaveDisp) ||
        uint64_t(BPSaveDisp) + TransferBytes > LinkBytes)
      report_fatal_error("M68k base-pointer MOVEM outside allocated LINK frame");

    // Every ordinary return must still read the same transfer through the
    // live BP, before UNLK. Do not rebase the reload on the dynamic SP.
    for (MachineBasicBlock &B : MF) {
      if (B.isEHFuncletEntry() || B.isEHScopeReturnBlock())
        report_fatal_error("unsupported M68k base-pointer funclet");
      if (!B.isReturnBlock())
        continue;
      auto Ret = B.getFirstTerminator();
      if (Ret == B.begin() || Ret == B.end() ||
          (Ret->getOpcode() != M68k::RET && Ret->getOpcode() != M68k::RTS))
        report_fatal_error("unsupported M68k base-pointer return");
      if (Ret->getOpcode() == M68k::RET && Ret->getOperand(0).getImm() != 0)
        report_fatal_error("unsupported M68k base-pointer callee-pop return");
      auto R = std::prev(Ret);
      if (R->isBundled() || R->getOpcode() != M68k::MOVM32mp ||
          !R->getFlag(MachineInstr::FrameDestroy) ||
          !R->getOperand(0).isImm() || R->getOperand(0).getImm() != Mask ||
          !R->getOperand(1).isImm() || R->getOperand(1).getImm() != 0 ||
          !R->getOperand(2).isFI() || R->getOperand(2).getIndex() != FI ||
          !R->definesRegister(BasePtr, TRI))
        report_fatal_error("unpaired M68k base-pointer restore");
    }

    // The aligned SP is precisely the value BP is about to acquire. Keep the
    // whole store, its implicit uses/kills, all MMOs and the hardware order.
    BuildMI(MBB, std::next(MBBI), DL, TII.get(M68k::MOV32aa), BasePtr)
        .addReg(StackPtr)
        .setMIFlag(MachineInstr::FrameSetup);
  }

  if (((!HasFP && NumBytes) || PushedRegs) && NeedsDwarfCFI) {
    // Mark end of stack pointer adjustment.
    if (!HasFP && NumBytes) {
      // Define the current CFA rule to use the provided offset.
      assert(StackSize);
      BuildCFI(MBB, MBBI, DL,
               MCCFIInstruction::cfiDefCfaOffset(nullptr, StackSize + Slot));
    }

    // Emit DWARF info specifying the offsets of the callee-saved registers.
    if (PushedRegs)
      emitPrologueCalleeSavedFrameMoves(MBB, MBBI, DL);
  }

  // PEI has assigned final frame offsets, but the frame indices are still
  // present. The ordinary SP-based save is one displacement MOVEM, not a
  // sequence of pushes. Its FI identifies the start of the whole transfer;
  // the hardware mask, not the order of CSI entries, assigns individual slots.
  if (NeedsDwarfCFI && (!HasFP || STI.getTargetTriple().isOSLinux()) &&
      !PushedRegs && MBBI != MBB.end() &&
      MBBI->getFlag(MachineInstr::FrameSetup) &&
      MBBI->getOpcode() == M68k::MOVM32pm && MBBI->getOperand(1).isFI()) {
    int FI = MBBI->getOperand(1).getIndex();
    int64_t Offset = MFI.getObjectOffset(FI) + MBBI->getOperand(0).getImm();
    // FI elimination uses FP for fixed slots, and the aligned SP (or BP)
    // for a non-fixed slot in a realigned frame. Mirror that choice here.
    bool AlignedBase = HasFP && FI >= 0 && TRI->hasStackRealignment(MF);
    if (HasFP) {
      Register FrameReg;
      Offset = getFrameIndexReference(MF, FI, FrameReg).getFixed() +
               MBBI->getOperand(0).getImm();
      if (!AlignedBase)
        Offset -= 2 * Slot; // CFA = FP + saved FP + return address.
    }
    unsigned Mask = MBBI->getOperand(2).getImm();
    auto AfterSave = std::next(MBBI);
    for (unsigned Bit = 0; Mask; ++Bit, Mask >>= 1) {
      if (!(Mask & 1))
        continue;
      MCRegister Reg = M68kII::getMaskedSpillRegister(Bit);
      int DwarfReg = TRI->getDwarfRegNum(Reg, /*isEH=*/true);
      if (AlignedBase) {
        // Saved at alignDown(FP - LINK allocation, MaxAlign) + Offset.
        // The gap introduced by AND is not a constant CFA displacement.
        SmallString<32> Expr, CFI;
        uint8_t B[16];
        Expr.push_back(dwarf::DW_OP_breg0 +
                       TRI->getDwarfRegNum(MachineFramePtr, /*isEH=*/true));
        Expr.append(B, B + encodeSLEB128(-int64_t(LinkBytes), B));
        Expr.push_back(dwarf::DW_OP_consts);
        Expr.append(B, B + encodeSLEB128(-int64_t(MaxAlign), B));
        Expr.push_back(dwarf::DW_OP_and);
        if (Offset >= 0) {
          Expr.push_back(dwarf::DW_OP_plus_uconst);
          Expr.append(B, B + encodeULEB128(Offset, B));
        } else {
          Expr.push_back(dwarf::DW_OP_consts);
          Expr.append(B, B + encodeSLEB128(Offset, B));
          Expr.push_back(dwarf::DW_OP_plus);
        }
        CFI.push_back(dwarf::DW_CFA_expression);
        CFI.append(B, B + encodeULEB128(DwarfReg, B));
        CFI.append(B, B + encodeULEB128(Expr.size(), B));
        CFI.append(Expr);
        BuildCFI(MBB, AfterSave, DL,
                 MCCFIInstruction::createEscape(nullptr, CFI.str()));
      } else
        BuildCFI(MBB, AfterSave, DL,
                 MCCFIInstruction::createOffset(nullptr, DwarfReg, Offset));
      Offset += SlotSize;
    }
  }

  // Leave the FI intact until the prologue CFI has consumed it. Its rule
  // begins immediately after the store, before the BP definition above.
  if (UseBP) {
    MBBI->getOperand(0).ChangeToImmediate(BPSaveDisp);
    MBBI->getOperand(1).ChangeToRegister(StackPtr, /*isDef=*/false);
  }

  // TODO Interrupt handlers
  // M68k Interrupt handling function cannot assume anything about the
  // direction flag (DF in CCR register). Clear this flag by creating "cld"
  // instruction in each prologue of interrupt handler function. The "cld"
  // instruction should only in these cases:
  // 1. The interrupt handling function uses any of the "rep" instructions.
  // 2. Interrupt handling function calls another function.
}

static bool isTailCallOpcode(unsigned Opc) {
  return Opc == M68k::TCRETURNj || Opc == M68k::TCRETURNq;
}

void M68kFrameLowering::emitEpilogue(MachineFunction &MF,
                                     MachineBasicBlock &MBB) const {
  const MachineFrameInfo &MFI = MF.getFrameInfo();
  M68kMachineFunctionInfo *MMFI = MF.getInfo<M68kMachineFunctionInfo>();
  MachineBasicBlock::iterator MBBI = MBB.getFirstTerminator();
  std::optional<unsigned> RetOpcode;
  if (MBBI != MBB.end())
    RetOpcode = MBBI->getOpcode();
  DebugLoc DL;
  if (MBBI != MBB.end())
    DL = MBBI->getDebugLoc();
  Register FramePtr = TRI->getFrameRegister(MF);
  unsigned MachineFramePtr = FramePtr;

  // Get the number of bytes to allocate from the FrameInfo.
  uint64_t StackSize = MFI.getStackSize();
  uint64_t MaxAlign = calculateMaxStackAlign(MF);
  unsigned CSSize = MMFI->getCalleeSavedFrameSize();
  uint64_t NumBytes = 0;

  if (hasFP(MF)) {
    // Calculate required stack adjustment.
    uint64_t FrameSize = StackSize - SlotSize;
    NumBytes = FrameSize - CSSize;

    // Callee-saved registers were pushed on stack before the stack was
    // realigned.
    if (TRI->hasStackRealignment(MF))
      NumBytes = alignTo(FrameSize, MaxAlign);

  } else {
    NumBytes = StackSize - CSSize;
  }

  // Skip the callee-saved pop instructions.
  while (MBBI != MBB.begin()) {
    MachineBasicBlock::iterator PI = std::prev(MBBI);
    unsigned Opc = PI->getOpcode();

    if ((Opc != M68k::POP32r || !PI->getFlag(MachineInstr::FrameDestroy)) &&
        Opc != M68k::DBG_VALUE && !PI->isTerminator())
      break;

    --MBBI;
  }
  MachineBasicBlock::iterator FirstCSPop = MBBI;

  if (MBBI != MBB.end())
    DL = MBBI->getDebugLoc();

  // If there is an ADD32ri or SUB32ri of SP immediately before this
  // instruction, merge the two instructions.
  if (NumBytes || MFI.hasVarSizedObjects())
    NumBytes += mergeSPUpdates(MBB, MBBI, true);

  // If dynamic alloca is used, then reset SP to point to the last callee-saved
  // slot before popping them off! Same applies for the case, when stack was
  // realigned. Don't do this if this was a funclet epilogue, since the funclets
  // will not do realignment or dynamic stack allocation.
  if ((TRI->hasStackRealignment(MF) || MFI.hasVarSizedObjects())) {
    if (TRI->hasStackRealignment(MF))
      MBBI = FirstCSPop;
    uint64_t LEAAmount = -CSSize;

    // 'move %FramePtr, SP' will not be recognized as an epilogue sequence.
    // However, we may use this sequence if we have a frame pointer because the
    // effects of the prologue can safely be undone.
    if (LEAAmount != 0) {
      unsigned Opc = M68k::LEA32p;
      M68k::addRegIndirectWithDisp(
          BuildMI(MBB, MBBI, DL, TII.get(Opc), StackPtr), FramePtr, false,
          LEAAmount);
      --MBBI;
    } else {
      BuildMI(MBB, MBBI, DL, TII.get(M68k::UNLK))
          .addReg(MachineFramePtr, RegState::Kill)
          .setMIFlag(MachineInstr::FrameDestroy);
      --MBBI;
    }
  } else if (hasFP(MF)) {
    BuildMI(MBB, MBBI, DL, TII.get(M68k::UNLK))
        .addReg(MachineFramePtr, RegState::Kill)
        .setMIFlag(MachineInstr::FrameDestroy);
  } else if (NumBytes) {
    // Adjust stack pointer back: SP += numbytes.
    emitSPUpdate(MBB, MBBI, NumBytes, /*InEpilogue=*/true);
    --MBBI;
  }

  if (!RetOpcode || !isTailCallOpcode(*RetOpcode)) {
    // Add the return addr area delta back since we are not tail calling.
    int Offset = -1 * MMFI->getTCReturnAddrDelta();
    assert(Offset >= 0 && "TCDelta should never be positive");
    if (Offset) {
      MBBI = MBB.getFirstTerminator();

      // Check for possible merge with preceding ADD instruction.
      Offset += mergeSPUpdates(MBB, MBBI, true);
      emitSPUpdate(MBB, MBBI, Offset, /*InEpilogue=*/true);
    }
  }
}

// M68kRegisterInfo::eliminateFrameIndex puts the address of a frame
// reference whose displacement does not fit its field into a scavenged
// address register. When none is free the scavenger spills one to an
// emergency slot, which must itself be addressable with a plain d16. Reserve
// the slots only if some reference may not fit, so that the layout of every
// other frame is unchanged.
void M68kFrameLowering::processFunctionBeforeFrameFinalized(
    MachineFunction &MF, RegScavenger *RS) const {
  if (!RS)
    return;

  // The narrowest displacement field among the frame references, the
  // largest displacement they already carry, and the most frame references
  // in one instruction (each may need its own scratch register at once).
  unsigned MinDispBits = 16;
  uint64_t MaxImm = 0;
  unsigned MaxRefs = 0;
  for (const MachineBasicBlock &MBB : MF) {
    for (const MachineInstr &MI : MBB) {
      if (MI.isDebugInstr())
        continue;
      unsigned Refs = 0;
      for (unsigned I = 0, E = MI.getNumOperands(); I != E; ++I) {
        if (!MI.getOperand(I).isFI())
          continue;
        ++Refs;
        // Unrecognised forms are diagnosed by eliminateFrameIndex.
        if (unsigned Bits = M68kRegisterInfo::getFrameIndexDispBits(MI, I)) {
          int64_t Imm = MI.getOperand(I - 1).getImm();
          uint64_t AbsImm = Imm < 0 ? 0 - uint64_t(Imm) : uint64_t(Imm);
          MinDispBits = std::min(MinDispBits, Bits);
          MaxImm = std::max(MaxImm, AbsImm);
        }
      }
      MaxRefs = std::max(MaxRefs, Refs);
    }
  }
  if (!MaxRefs)
    return;

  // Bound |FI offset + displacement| for every reference, whichever of SP,
  // FP or BP it ends up based on: objects lie inside the frame, incoming
  // arguments above it, and without a reserved call frame SP may also be
  // displaced by an outgoing argument area. Pad for the saved FP and return
  // address, the slots added below and realignment.
  MachineFrameInfo &MFI = MF.getFrameInfo();
  int64_t ArgEnd = 0;
  for (int FI = MFI.getObjectIndexBegin(); FI != 0; ++FI)
    if (!MFI.isDeadObjectIndex(FI))
      ArgEnd = std::max(ArgEnd, MFI.getObjectOffset(FI) +
                                    int64_t(MFI.getObjectSize(FI)));
  uint64_t Bound = MFI.estimateStackSize(MF) + uint64_t(ArgEnd) +
                   MFI.getMaxCallFrameSize() + MaxImm +
                   MFI.getMaxAlign().value() + (MaxRefs + 4) * SlotSize;
  if (Bound <= (uint64_t(1) << (MinDispBits - 1)) - 1)
    return;

  const TargetRegisterClass &RC = M68k::AR32RegClass;
  for (unsigned I = 0; I != MaxRefs; ++I)
    RS->addScavengingFrameIndex(MFI.CreateSpillStackObject(
        TRI->getSpillSize(RC), TRI->getSpillAlign(RC)));
}

bool M68kFrameLowering::allocateScavengingFrameIndexesNearIncomingSP(
    const MachineFunction &MF) const {
  // Keep the emergency slots next to the register that will address them.
  // Only a frame-pointer frame without realignment addresses every object
  // from FP; otherwise objects other than incoming arguments are SP or BP
  // relative (see M68kRegisterInfo::eliminateFrameIndex).
  return hasFP(MF) && !TRI->hasStackRealignment(MF);
}

void M68kFrameLowering::determineCalleeSaves(MachineFunction &MF,
                                             BitVector &SavedRegs,
                                             RegScavenger *RS) const {
  TargetFrameLowering::determineCalleeSaves(MF, SavedRegs, RS);

  MachineFrameInfo &MFI = MF.getFrameInfo();

  M68kMachineFunctionInfo *M68kFI = MF.getInfo<M68kMachineFunctionInfo>();
  int64_t TailCallReturnAddrDelta = M68kFI->getTCReturnAddrDelta();

  if (TailCallReturnAddrDelta < 0) {
    // create RETURNADDR area
    //   arg
    //   arg
    //   RETADDR
    //   { ...
    //     RETADDR area
    //     ...
    //   }
    //   [FP]
    MFI.CreateFixedObject(-TailCallReturnAddrDelta,
                          TailCallReturnAddrDelta - SlotSize, true);
  }

  // Spill the BasePtr if it's used.
  if (TRI->hasBasePointer(MF)) {
    SavedRegs.set(TRI->getBaseRegister());
  }
}

bool M68kFrameLowering::assignCalleeSavedSpillSlots(
    MachineFunction &MF, const TargetRegisterInfo *TRI,
    std::vector<CalleeSavedInfo> &CSI) const {
  MachineFrameInfo &MFI = MF.getFrameInfo();
  M68kMachineFunctionInfo *M68kFI = MF.getInfo<M68kMachineFunctionInfo>();

  int SpillSlotOffset = getOffsetOfLocalArea() + M68kFI->getTCReturnAddrDelta();

  if (hasFP(MF)) {
    // emitPrologue always spills frame register the first thing.
    SpillSlotOffset -= SlotSize;
    MFI.CreateFixedSpillStackObject(SlotSize, SpillSlotOffset);

    // Since emitPrologue and emitEpilogue will handle spilling and restoring of
    // the frame register, we can delete it from CSI list and not have to worry
    // about avoiding it later.
    Register FPReg = TRI->getFrameRegister(MF);
    for (unsigned i = 0, e = CSI.size(); i < e; ++i) {
      if (TRI->regsOverlap(CSI[i].getReg(), FPReg)) {
        CSI.erase(CSI.begin() + i);
        break;
      }
    }
  }

  // The rest is fine
  return false;
}

bool M68kFrameLowering::spillCalleeSavedRegisters(
    MachineBasicBlock &MBB, MachineBasicBlock::iterator MI,
    ArrayRef<CalleeSavedInfo> CSI, const TargetRegisterInfo *TRI) const {
  auto &MRI = *static_cast<const M68kRegisterInfo *>(TRI);
  auto DL = MBB.findDebugLoc(MI);

  int FI = 0;
  unsigned Mask = 0;
  for (const auto &Info : CSI) {
    FI = std::max(FI, Info.getFrameIdx());
    MCRegister Reg = Info.getReg();
    unsigned Shift = MRI.getSpillRegisterOrder(Reg);
    Mask |= 1 << Shift;
  }

  auto I =
      M68k::addFrameReference(BuildMI(MBB, MI, DL, TII.get(M68k::MOVM32pm)), FI)
          .addImm(Mask)
          .setMIFlag(MachineInstr::FrameSetup);

  // Append implicit registers and mem locations
  const MachineFunction &MF = *MBB.getParent();
  const MachineRegisterInfo &RI = MF.getRegInfo();
  for (const auto &Info : CSI) {
    MCRegister Reg = Info.getReg();
    bool IsLiveIn = RI.isLiveIn(Reg);
    if (!IsLiveIn)
      MBB.addLiveIn(Reg);
    I.addReg(Reg, IsLiveIn ? RegState::Implicit : RegState::ImplicitKill);
    M68k::addMemOperand(I, Info.getFrameIdx(), 0);
  }

  return true;
}

bool M68kFrameLowering::restoreCalleeSavedRegisters(
    MachineBasicBlock &MBB, MachineBasicBlock::iterator MI,
    MutableArrayRef<CalleeSavedInfo> CSI, const TargetRegisterInfo *TRI) const {
  auto &MRI = *static_cast<const M68kRegisterInfo *>(TRI);
  auto DL = MBB.findDebugLoc(MI);

  int FI = 0;
  unsigned Mask = 0;
  for (const auto &Info : CSI) {
    FI = std::max(FI, Info.getFrameIdx());
    MCRegister Reg = Info.getReg();
    unsigned Shift = MRI.getSpillRegisterOrder(Reg);
    Mask |= 1 << Shift;
  }

  auto I = M68k::addFrameReference(
               BuildMI(MBB, MI, DL, TII.get(M68k::MOVM32mp)).addImm(Mask), FI)
               .setMIFlag(MachineInstr::FrameDestroy);

  // Append implicit registers and mem locations
  for (const auto &Info : CSI) {
    I.addReg(Info.getReg(), RegState::ImplicitDefine);
    M68k::addMemOperand(I, Info.getFrameIdx(), 0);
  }

  return true;
}
