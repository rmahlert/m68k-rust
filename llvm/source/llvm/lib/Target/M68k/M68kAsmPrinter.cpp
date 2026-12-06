//===-- M68kAsmPrinter.cpp - M68k LLVM Assembly Printer ---------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
///
/// \file
/// This file contains a printer that converts from our internal representation
/// of machine-dependent LLVM code to GAS-format M68k assembly language.
///
//===----------------------------------------------------------------------===//

// TODO Conform to Motorola ASM syntax

#include "M68kAsmPrinter.h"

#include "M68k.h"
#include "M68kMachineFunction.h"
#include "M68kSubtarget.h"
#include "MCTargetDesc/M68kInstPrinter.h"
#include "TargetInfo/M68kTargetInfo.h"

#include "llvm/BinaryFormat/Dwarf.h"
#include "llvm/CodeGen/MachineFrameInfo.h"
#include "llvm/MC/TargetRegistry.h"
#include "llvm/Support/MathExtras.h"

using namespace llvm;

#define DEBUG_TYPE "m68k-asm-printer"

bool M68kAsmPrinter::runOnMachineFunction(MachineFunction &MF) {
  MMFI = MF.getInfo<M68kMachineFunctionInfo>();
  MCInstLowering = std::make_unique<M68kMCInstLower>(MF, *this);
  AsmPrinter::runOnMachineFunction(MF);
  return true;
}

void M68kAsmPrinter::printOperand(const MachineInstr *MI, int OpNum,
                                  raw_ostream &OS) {
  const MachineOperand &MO = MI->getOperand(OpNum);
  switch (MO.getType()) {
  case MachineOperand::MO_Register: {
    Register Reg = MO.getReg();
    if (Reg.isValid())
      OS << "%" << M68kInstPrinter::getRegisterName(Reg);
    break;
  }
  case MachineOperand::MO_Immediate:
    OS << '#' << MO.getImm();
    break;
  case MachineOperand::MO_MachineBasicBlock:
    MO.getMBB()->getSymbol()->print(OS, MAI);
    break;
  case MachineOperand::MO_GlobalAddress:
    PrintSymbolOperand(MO, OS);
    break;
  case MachineOperand::MO_BlockAddress:
    GetBlockAddressSymbol(MO.getBlockAddress())->print(OS, MAI);
    break;
  case MachineOperand::MO_ConstantPoolIndex: {
    const DataLayout &DL = getDataLayout();
    OS << DL.getInternalSymbolPrefix() << "CPI" << getFunctionNumber() << '_'
       << MO.getIndex();
    break;
  }
  default:
    llvm_unreachable("not implemented");
  }
}

bool M68kAsmPrinter::PrintAsmOperand(const MachineInstr *MI, unsigned OpNo,
                                     const char *ExtraCode, raw_ostream &OS) {
  // Print the operand if there is no operand modifier.
  if (!ExtraCode || !ExtraCode[0]) {
    printOperand(MI, OpNo, OS);
    return false;
  }

  // Fallback to the default implementation.
  return AsmPrinter::PrintAsmOperand(MI, OpNo, ExtraCode, OS);
}

void M68kAsmPrinter::printDisp(const MachineInstr *MI, unsigned opNum,
                               raw_ostream &O) {
  // Print immediate displacement without the '#' predix
  const MachineOperand &Op = MI->getOperand(opNum);
  if (Op.isImm()) {
    O << Op.getImm();
    return;
  }
  // Displacement is relocatable, so we're pretty permissive about what
  // can be put here.
  printOperand(MI, opNum, O);
}

void M68kAsmPrinter::printScale(const MachineInstr *MI, unsigned opNum,
                                raw_ostream &O) {
  const MachineOperand &Op = MI->getOperand(opNum);
  // Scale has to be an immediate.
  unsigned Scale = Op.getImm();
  // We only print it out when it's larger than 1
  if (Scale > 1)
    O << "*" << Scale;
}

void M68kAsmPrinter::printAbsMem(const MachineInstr *MI, unsigned OpNum,
                                 raw_ostream &O) {
  const MachineOperand &MO = MI->getOperand(OpNum);
  if (MO.isImm())
    O << format("$%0" PRIx64, (uint64_t)MO.getImm());
  else
    PrintAsmMemoryOperand(MI, OpNum, nullptr, O);
}

bool M68kAsmPrinter::PrintAsmMemoryOperand(const MachineInstr *MI,
                                           unsigned OpNo, const char *ExtraCode,
                                           raw_ostream &OS) {
  const MachineOperand &MO = MI->getOperand(OpNo);
  switch (MO.getType()) {
  case MachineOperand::MO_Immediate:
    // Immediate value that goes here is the addressing mode kind we set
    // in M68kDAGToDAGISel::SelectInlineAsmMemoryOperand.
    using namespace M68k;
    // Skip the addressing mode kind operand.
    ++OpNo;
    // Decode MemAddrModeKind.
    switch (static_cast<MemAddrModeKind>(MO.getImm())) {
    case MemAddrModeKind::j:
      printARIMem(MI, OpNo, OS);
      break;
    case MemAddrModeKind::o:
      printARIPIMem(MI, OpNo, OS);
      break;
    case MemAddrModeKind::e:
      printARIPDMem(MI, OpNo, OS);
      break;
    case MemAddrModeKind::p:
      printARIDMem(MI, OpNo, OS);
      break;
    case MemAddrModeKind::f:
    case MemAddrModeKind::F:
      printARIIMem(MI, OpNo, OS);
      break;
    case MemAddrModeKind::k:
      printPCIMem(MI, 0, OpNo, OS);
      break;
    case MemAddrModeKind::q:
      printPCDMem(MI, 0, OpNo, OS);
      break;
    case MemAddrModeKind::b:
      printAbsMem(MI, OpNo, OS);
      break;
    default:
      llvm_unreachable("Unrecognized memory addressing mode");
    }
    return false;
  case MachineOperand::MO_GlobalAddress:
    PrintSymbolOperand(MO, OS);
    return false;
  case MachineOperand::MO_BlockAddress:
    GetBlockAddressSymbol(MO.getBlockAddress())->print(OS, MAI);
    return false;
  case MachineOperand::MO_Register:
    // This is a special case where it is treated as a memory reference, with
    // the register holding the address value. Thus, we print it as ARI here.
    if (M68kII::isAddressRegister(MO.getReg())) {
      printARIMem(MI, OpNo, OS);
      return false;
    }
    break;
  default:
    break;
  }
  return AsmPrinter::PrintAsmMemoryOperand(MI, OpNo, ExtraCode, OS);
}

// PEI is finished. Limit the extension to one straight-line frame; neither a
// landing pad in layout order nor another predecessor can inherit this row.
// Unsupported shapes are still emitted normally, with the previous CFI.
static bool hasCanonicalRealignedFrame(const MachineInstr &Ret,
                                       const MachineInstr &Unlink) {
  const MachineBasicBlock &BB = *Ret.getParent();
  const MachineFunction &MF = *BB.getParent();
  const MachineFrameInfo &Frame = MF.getFrameInfo();
  const auto &F = MF.getFunction();
  const auto *Info = MF.getInfo<M68kMachineFunctionInfo>();
  const auto &ST = MF.getSubtarget<M68kSubtarget>();
  const auto *TRI = ST.getRegisterInfo();
  if (MF.size() != 1 || !BB.pred_empty() || !BB.succ_empty() ||
      BB.hasAddressTaken() || BB.isEHPad() || &BB.back() != &Ret ||
      F.hasPersonalityFn() || F.hasGC() || F.hasFnAttribute("split-stack") ||
      F.hasFnAttribute(Attribute::Naked) ||
      F.hasFnAttribute(Attribute::ReturnsTwice) || F.isVarArg() ||
      MF.getTarget().getExceptionModel() != ExceptionHandling::DwarfCFI ||
      MF.callsEHReturn() || MF.callsUnwindInit() || MF.exposesReturnsTwice() ||
      Frame.hasFunctionContextIndex() || Frame.hasOpaqueSPAdjustment() ||
      Frame.hasTailCall() || Frame.hasStackMap() || Frame.hasPatchPoint() ||
      Info->getBytesToPopOnReturn() || Info->getCalleeSavedFrameSize() ||
      !TRI->hasStackRealignment(MF) || TRI->hasBasePointer(MF) ||
      TRI->getFrameRegister(MF) != M68k::A6 ||
      TRI->getDwarfRegNum(M68k::A6, true) != 14 ||
      TRI->getDwarfRegNum(M68k::SP, true) != 15 ||
      TRI->getDwarfRegNum(M68k::PC, true) != 24)
    return false;

  // LINK.W uses WA6 as an input operand (not an explicit def of A6).
  // Require the actual entry save and the exact active DWARF prologue, not
  // just a request for stack realignment or empty callee-saved metadata.
  const MachineInstr &Link = BB.front();
  if (Link.getOpcode() != M68k::LINK16 || Link.isBundled() ||
      !Link.getFlag(MachineInstr::FrameSetup) ||
      Link.getOperand(0).getReg() != M68k::WA6 ||
      !isInt<16>(Link.getOperand(1).getImm()) ||
      Link.getOperand(1).getImm() > 0 || Unlink.isBundled() || Ret.isBundled())
    return false;
  const MachineInstr *I = Link.getNextNode();
  const auto &CFIs = MF.getFrameInstructions();
  auto NextCFI = [&]() -> const MCCFIInstruction * {
    if (!I || !I->isCFIInstruction() || I->isBundled())
      return nullptr;
    unsigned Index = I->getOperand(0).getCFIIndex();
    I = I->getNextNode();
    return Index < CFIs.size() ? &CFIs[Index] : nullptr;
  };
  const auto *CFA = NextCFI(), *Saved = NextCFI(), *Base = NextCFI();
  if (!CFA || CFA->getOperation() != MCCFIInstruction::OpDefCfaOffset ||
      CFA->getOffset() != 8 || !Saved ||
      Saved->getOperation() != MCCFIInstruction::OpOffset ||
      Saved->getRegister() != 14 || Saved->getOffset() != -8 || !Base ||
      Base->getOperation() != MCCFIInstruction::OpDefCfaRegister ||
      Base->getRegister() != 14)
    return false;

  // SP may change under that row; the CFA/return slot are anchored to A6.
  // Do not accept another frame operation, CFI/opaque pseudo or preserved
  // register clobber (including a call regmask) before the final UNLK.
  for (; I != &Unlink; I = I->getNextNode()) {
    if (!I || I->isBundled())
      return false;
    // The generic printer emits no code or unwind directives for these.
    if (I->isDebugInstr() || I->getOpcode() == TargetOpcode::KILL ||
        I->getOpcode() == TargetOpcode::IMPLICIT_DEF ||
        I->getOpcode() == TargetOpcode::FAKE_USE)
      continue;
    // All real MOVEM opcodes are generated as MOVM{16,32}... in
    // M68kInstrData.td. Their register set is an immediate, not reg defs.
    if (ST.getInstrInfo()->getName(I->getOpcode()).starts_with("MOVM") ||
        I->isCFIInstruction() || I->isPseudo() || I->isTerminator() ||
        I->isInlineAsm() || I->getFlag(MachineInstr::FrameDestroy) ||
        I->getOpcode() == M68k::LINK16 || I->getOpcode() == M68k::LINK32 ||
        I->getOpcode() == M68k::UNLK)
      return false;
    for (const MCPhysReg *R = TRI->getCalleeSavedRegs(&MF); *R; ++R)
      if (I->modifiesRegister(*R, TRI))
        return false;
  }
  return true;
}

// Match the final instructions, not the RET pseudo. Nonzero-pop RET can
// also expand to RTS, but has intervening return-address/stack adjustments.
static bool isPlainUnlinkedReturn(const MachineInstr &MI) {
  if (MI.getOpcode() != M68k::RTS)
    return false;
  const MachineInstr *Prev = MI.getPrevNode();
  if (!Prev || Prev->getOpcode() != M68k::UNLK ||
      !Prev->getFlag(MachineInstr::FrameDestroy) ||
      Prev->getOperand(0).getReg() != M68k::A6)
    return false;

  const MachineFunction &MF = *MI.getParent()->getParent();
  const Function &F = MF.getFunction();
  const Triple &TT = MF.getTarget().getTargetTriple();
  const MachineFrameInfo &Frame = MF.getFrameInfo();
  const auto *Info = MF.getInfo<M68kMachineFunctionInfo>();
  // LINK/UNLK handle A6 separately from CSI. Do not inherit stale spill
  // rules (notably expressions using A6) after restoring that register.
  if (!TT.isOSLinux() || F.getCallingConv() != CallingConv::C ||
      F.getUWTableKind() != UWTableKind::Async || MF.hasInlineAsm() ||
      !Frame.isCalleeSavedInfoValid() || !Frame.getCalleeSavedInfo().empty() ||
      Frame.hasVarSizedObjects() || Info->getRestoreBasePointer() ||
      Info->getTCReturnAddrDelta())
    return false;
  if (!Frame.shouldRealignStack())
    return TT.getEnvironment() == Triple::GNU; // Existing plain-frame lane.
  return (TT.getEnvironment() == Triple::GNU ||
          TT.getEnvironment() == Triple::UnknownEnvironment) &&
         hasCanonicalRealignedFrame(MI, *Prev);
}

void M68kAsmPrinter::emitInstruction(const MachineInstr *MI) {
  M68k_MC::verifyInstructionPredicates(MI->getOpcode(),
                                       getSubtargetInfo().getFeatureBits());

  switch (MI->getOpcode()) {
  default: {
    if (MI->isPseudo()) {
      LLVM_DEBUG(dbgs() << "Pseudo opcode(" << MI->getOpcode()
                        << ") found in EmitInstruction()\n");
      llvm_unreachable("Cannot proceed");
    }
    break;
  }
  case M68k::TAILJMPj:
  case M68k::TAILJMPq:
    // Lower these as normal, but add some comments.
    OutStreamer->AddComment("TAILCALL");
    break;
  }

  MCInst TmpInst0;
  MCInstLowering->Lower(MI, TmpInst0);
  const bool ReturnRow = isPlainUnlinkedReturn(*MI) &&
                         OutStreamer->hasUnfinishedDwarfFrameInfo();
  if (ReturnRow) {
    // One instruction, in one open FDE. Save the *actual* incoming row;
    // a landing pad can follow this return in physical layout. Emit after
    // machine CFI fixup, without changing its view of any block boundary.
    OutStreamer->emitCFIRememberState({});
    // GNU m68k columns A7=15, A6=14; both operands are one-byte ULEBs.
    // Emit def_cfa as an escape: the frozen MC object writer does not
    // stack its running CFAOffset when encoding remember/restore. A local
    // change must not alter how a later relative directive is encoded.
    static constexpr char ReturnCFA[] = {dwarf::DW_CFA_def_cfa, 15, 4};
    OutStreamer->emitCFIEscape(StringRef(ReturnCFA, sizeof(ReturnCFA)));
    OutStreamer->emitCFISameValue(14);
    // PC (column 24) retains its CIE rule, memory at CFA-4.
  }
  OutStreamer->emitInstruction(TmpInst0, getSubtargetInfo());
  if (ReturnRow)
    OutStreamer->emitCFIRestoreState({});
}

void M68kAsmPrinter::emitFunctionBodyStart() {}

void M68kAsmPrinter::emitFunctionBodyEnd() {}

void M68kAsmPrinter::emitEndOfAsmFile(Module &M) {}

char M68kAsmPrinter::ID = 0;

INITIALIZE_PASS(M68kAsmPrinter, "m68k-asm-printer", "M68k Assembly Printer",
                false, false)

extern "C" LLVM_EXTERNAL_VISIBILITY void LLVMInitializeM68kAsmPrinter() {
  RegisterAsmPrinter<M68kAsmPrinter> X(getTheM68kTarget());
}
